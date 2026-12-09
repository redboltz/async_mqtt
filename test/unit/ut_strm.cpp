// Copyright Takatoshi Kondo 2022
//
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE_1_0.txt or copy at
// http://www.boost.org/LICENSE_1_0.txt)

#include "../common/test_main.hpp"
#include "../common/global_fixture.hpp"

#include <chrono>
#include <thread>

#include <boost/asio.hpp>

#include <async_mqtt/asio_bind/impl/stream.hpp>
#include <async_mqtt/util/scope_guard.hpp>
#include <async_mqtt/protocol/impl/buffer_to_packet_variant.ipp>

#include "stub_socket.hpp"

BOOST_AUTO_TEST_SUITE(ut_strm)

namespace am = async_mqtt;
namespace as = boost::asio;

// packet_id is hard coded in this test case for just testing.
// but users need to get packet_id via ep->acquire_unique_packet_id(...)
// see other test cases.

// v3_1_1

BOOST_AUTO_TEST_CASE(write_cont) {
    auto version = am::protocol_version::v3_1_1;
    as::io_context ioc;
    auto guard{as::make_work_guard(ioc.get_executor())};

    using strm_t = am::stream<async_mqtt::stub_socket>;
    {
        strm_t s{
            // for stub_socket args
            version,
            ioc.get_executor()
        };
        auto sg =
            am::shared_scope_guard(
                [&] {
                    guard.reset();
                }
            );

        auto p = am::v3_1_1::pingreq_packet();
        s.async_write_packet(p, [sg](am::error_code const&, std::size_t){});
        s.async_write_packet(p, [sg](am::error_code const&, std::size_t){});
        s.async_write_packet(p, [sg](am::error_code const&, std::size_t){});
        s.async_write_packet(p, [sg](am::error_code const&, std::size_t){});
        s.async_write_packet(p, [sg](am::error_code const&, std::size_t){});
        s.async_write_packet(p, [sg](am::error_code const&, std::size_t){});
        s.async_write_packet(p, [sg](am::error_code const&, std::size_t){});
        s.async_write_packet(p, [sg](am::error_code const&, std::size_t){});
    }
    ioc.run();
}

BOOST_AUTO_TEST_CASE(write_cont_after_peer_reset) {
    as::io_context ioc;
    as::ip::tcp::acceptor ac{ioc, as::ip::tcp::endpoint{as::ip::address_v4::loopback(), 0}};
    as::ip::tcp::socket peer{ioc};
    peer.connect(ac.local_endpoint());

    using strm_t = am::stream<as::ip::tcp::socket>;
    strm_t s{ioc.get_executor()};
    ac.accept(s.next_layer());

    // Reset the connection from the peer side
    peer.set_option(as::socket_base::linger{true, 0});
    peer.close();
    std::this_thread::sleep_for(std::chrono::milliseconds{100});

    constexpr std::size_t num = 5;
    std::size_t completed = 0;
    auto p = am::v3_1_1::pingreq_packet();
    for (std::size_t i = 0; i != num; ++i) {
        s.async_write_packet(
            p,
            [&](am::error_code const&, std::size_t) {
                ++completed;
            }
        );
    }
    ioc.run_for(std::chrono::seconds{5});
    BOOST_TEST(completed == num);
}

BOOST_AUTO_TEST_SUITE_END()
