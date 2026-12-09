// Copyright Dino Menges 2026
//
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE_1_0.txt or copy at
// http://www.boost.org/LICENSE_1_0.txt)

#include "../common/test_main.hpp"
#include "../common/global_fixture.hpp"

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include <boost/asio.hpp>

#include <async_mqtt/all.hpp>
#include <broker/endpoint_variant.hpp>
#include <broker/broker.hpp>

BOOST_AUTO_TEST_SUITE(st_peer_reset)

namespace am = async_mqtt;
namespace as = boost::asio;
using namespace std::chrono_literals;

namespace {

// Small socket buffers make writes of large payloads stall until the peer reads,
// so that further writes queue up behind them.
constexpr int small_buffer_size = 4096;
constexpr std::size_t payload_size = 64 * 1024;
constexpr std::size_t num_of_publishes = 8;

as::ip::tcp::endpoint loopback_endpoint() {
    return as::ip::tcp::endpoint{as::ip::address_v4::loopback(), 0};
}

as::ip::tcp::socket connect_small_buffer_peer(
    as::io_context& ioc,
    as::ip::tcp::endpoint const& ep
) {
    as::ip::tcp::socket peer{ioc};
    peer.open(as::ip::tcp::v4());
    peer.set_option(as::socket_base::receive_buffer_size{small_buffer_size});
    peer.connect(ep);
    return peer;
}

template <typename Packet>
void write_packet(as::ip::tcp::socket& s, Packet const& p) {
    as::write(s, p.const_buffer_sequence());
}

// Closes with a RST instead of a FIN
void reset(as::ip::tcp::socket& s) {
    s.set_option(as::socket_base::linger{true, 0});
    s.close();
}

// Waits until ioc.run() returns because no work is left
bool ran_out_of_work(as::io_context& ioc, std::future<void>& runner) {
    if (runner.wait_for(5s) == std::future_status::ready) {
        return true;
    }
    ioc.stop();
    runner.wait();
    return false;
}

} // anonymous namespace

// A server endpoint without a pending receive queues sends behind a stalled one, then
// the peer resets the connection. Every send must complete so that a close chained to
// the last one runs.
BOOST_AUTO_TEST_CASE(ep_queued_sends) {
    as::io_context ioc;
    as::ip::tcp::acceptor ac{ioc, loopback_endpoint()};
    auto peer = connect_small_buffer_peer(ioc, ac.local_endpoint());

    using ep_t = am::endpoint<am::role::server, am::protocol::mqtt>;
    auto ep = ep_t{am::protocol_version::v5, ioc.get_executor()};
    ac.accept(ep.lowest_layer());
    ep.lowest_layer().set_option(as::socket_base::send_buffer_size{small_buffer_size});
    ep.underlying_accepted();

    write_packet(peer, am::v5::connect_packet{true, 0, "cid1"});

    std::size_t completed = 0;
    bool closed = false;
    ep.async_recv(
        [&](am::error_code const& ec, std::optional<am::packet_variant>) {
            BOOST_TEST(!ec);
            ep.async_send(
                am::v5::connack_packet{false, am::connect_reason_code::success},
                [&](am::error_code const& ec) {
                    BOOST_TEST(!ec);
                    for (std::size_t i = 0; i != num_of_publishes; ++i) {
                        ep.async_send(
                            am::v5::publish_packet{
                                "topic1",
                                std::string(payload_size, 'x'),
                                am::qos::at_most_once
                            },
                            [&](am::error_code const&) {
                                if (++completed == num_of_publishes) {
                                    ep.async_close([&] { closed = true; });
                                }
                            }
                        );
                    }
                }
            );
        }
    );

    auto runner = std::async(std::launch::async, [&] { ioc.run(); });
    std::this_thread::sleep_for(200ms);
    reset(peer);

    BOOST_TEST(ran_out_of_work(ioc, runner));
    BOOST_TEST(completed == num_of_publishes);
    BOOST_TEST(closed);
}

// A client receives a large amount of forwarded messages without reading them, then
// unsubscribes, disconnects and resets the connection. The broker must clean up the
// connection so that no work is left.
BOOST_AUTO_TEST_CASE(broker_disconnect) {
    as::io_context ioc;
    using epv_t = am::basic_endpoint_variant<am::role::server, 2, am::protocol::mqtt>;
    am::broker<epv_t> brk{ioc.get_executor()};

    as::ip::tcp::acceptor ac{ioc, loopback_endpoint()};
    auto peer = connect_small_buffer_peer(ioc, ac.local_endpoint());

    using ep_t = am::basic_endpoint<am::role::server, 2, am::protocol::mqtt>;
    auto epsp = std::make_shared<ep_t>(am::protocol_version::undetermined, ioc.get_executor());
    ac.accept(epsp->lowest_layer());
    epsp->lowest_layer().set_option(as::socket_base::send_buffer_size{small_buffer_size});
    epsp->underlying_accepted();
    std::weak_ptr<ep_t> wp{epsp};
    brk.handle_accept(epv_t{am::force_move(epsp)});
    ac.close();

    auto runner = std::async(std::launch::async, [&] { ioc.run(); });

    write_packet(peer, am::v5::connect_packet{true, 0, "cid1"});
    write_packet(peer, am::v5::subscribe_packet{1, {{"topic1", am::qos::at_most_once}}});
    for (std::size_t i = 0; i != num_of_publishes; ++i) {
        write_packet(
            peer,
            am::v5::publish_packet{
                "topic1",
                std::string(payload_size, 'x'),
                am::qos::at_most_once
            }
        );
    }
    write_packet(peer, am::v5::unsubscribe_packet{2, {"topic1"}});
    write_packet(peer, am::v5::disconnect_packet{am::disconnect_reason_code::normal_disconnection});
    std::this_thread::sleep_for(200ms);
    reset(peer);

    BOOST_TEST(ran_out_of_work(ioc, runner));
    BOOST_TEST(wp.expired());
}

BOOST_AUTO_TEST_SUITE_END()
