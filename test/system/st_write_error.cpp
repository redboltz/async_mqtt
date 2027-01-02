// Copyright Dino Menges 2026
// Copyright Takatoshi Kondo 2026
//
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE_1_0.txt or copy at
// http://www.boost.org/LICENSE_1_0.txt)

#include "../common/test_main.hpp"
#include "../common/global_fixture.hpp"

#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio.hpp>

#include <async_mqtt/all.hpp>
#if defined(ASYNC_MQTT_USE_TLS)
#include <async_mqtt/asio_bind/predefined_layer/mqtts.hpp>
#endif // defined(ASYNC_MQTT_USE_TLS)
#if defined(ASYNC_MQTT_USE_WS)
#include <async_mqtt/asio_bind/predefined_layer/ws.hpp>
#endif // defined(ASYNC_MQTT_USE_WS)
#if defined(ASYNC_MQTT_USE_TLS) && defined(ASYNC_MQTT_USE_WS)
#include <async_mqtt/asio_bind/predefined_layer/wss.hpp>
#endif // defined(ASYNC_MQTT_USE_TLS) && defined(ASYNC_MQTT_USE_WS)
#include <broker/endpoint_variant.hpp>
#include <broker/broker.hpp>

// Tests for write errors on real sockets.
//
// After a write fails, the byte stream is no longer usable.
// - stream:   queued writes complete with an error. They never hang.
// - endpoint: closed from the top layer (e.g. wss: WebSocket, TLS, then TCP).
//
// All tests run on mqtt (TCP), mqtts (TLS), ws (WebSocket), and
// wss (WebSocket on TLS) if they are enabled.

BOOST_AUTO_TEST_SUITE(st_write_error)

namespace am = async_mqtt;
namespace as = boost::asio;
using namespace std::chrono_literals;

namespace {

// Small socket buffers make writes of large payloads stall until the peer reads,
// so that further writes queue up behind them.
constexpr int small_buffer_size = 4096;
constexpr std::size_t payload_size = 64 * 1024;
constexpr std::size_t num_of_publishes = 8;

// For the test that requires a write to stall certainly.
// Some platforms (e.g. macOS) accept much more bytes than the socket buffer
// sizes set by the test. The payload must be larger than that.
constexpr std::size_t stall_payload_size = 64 * 1024 * 1024;

// The interval of emitting the cancel until the stalled send completes.
constexpr auto cancel_interval = 50ms;

// Closing the TLS layer waits for the shutdown timeout at most.
// wss has two layers to wait for.
constexpr auto wait_limit = 20s;

as::ip::tcp::endpoint loopback_endpoint() {
    return as::ip::tcp::endpoint{as::ip::address_v4::loopback(), 0};
}

// The peer side of the connection.
// It is a plain Boost.Asio (Boost.Beast) object, not async_mqtt.
// It never reads after the handshake.

struct mqtt_layer {
    using protocol = am::protocol::mqtt;

    struct peer {
        explicit peer(as::io_context& ioc): s{ioc} {}
        auto& lowest() { return s; }
        void handshake() {}
        template <typename Packet>
        void write(Packet const& p) {
            as::write(s, p.const_buffer_sequence());
        }
        as::ip::tcp::socket s;
    };

    template <typename T, typename... Args>
    static T make(Args&&... args) {
        return T{std::forward<Args>(args)...};
    }

    // server side handshake
    static void accept(protocol&) {}
};

#if defined(ASYNC_MQTT_USE_TLS)

as::ssl::context& server_ctx() {
    static as::ssl::context ctx =
        [] {
            as::ssl::context ctx{as::ssl::context::tlsv12};
            ctx.use_certificate_chain_file("server.crt.pem");
            ctx.use_private_key_file("server.key.pem", as::ssl::context::pem);
            return ctx;
        } ();
    return ctx;
}

as::ssl::context& peer_ctx() {
    static as::ssl::context ctx =
        [] {
            as::ssl::context ctx{as::ssl::context::tlsv12};
            ctx.set_verify_mode(as::ssl::verify_none);
            return ctx;
        } ();
    return ctx;
}

struct mqtts_layer {
    using protocol = am::protocol::mqtts;

    struct peer {
        explicit peer(as::io_context& ioc): s{ioc, peer_ctx()} {}
        auto& lowest() { return s.lowest_layer(); }
        void handshake() {
            s.handshake(as::ssl::stream_base::client);
        }
        template <typename Packet>
        void write(Packet const& p) {
            as::write(s, p.const_buffer_sequence());
        }
        as::ssl::stream<as::ip::tcp::socket> s;
    };

    template <typename T, typename... Args>
    static T make(Args&&... args) {
        return T{std::forward<Args>(args)..., server_ctx()};
    }

    static void accept(protocol& nl) {
        nl.handshake(as::ssl::stream_base::server);
    }
};

#endif // defined(ASYNC_MQTT_USE_TLS)

#if defined(ASYNC_MQTT_USE_WS)

namespace bs = boost::beast;

struct ws_layer {
    using protocol = am::protocol::ws;

    struct peer {
        explicit peer(as::io_context& ioc): s{ioc} {}
        auto& lowest() { return s.next_layer(); }
        void handshake() {
            s.handshake("localhost", "/");
            s.binary(true);
        }
        template <typename Packet>
        void write(Packet const& p) {
            s.write(p.const_buffer_sequence());
        }
        bs::websocket::stream<as::ip::tcp::socket> s;
    };

    template <typename T, typename... Args>
    static T make(Args&&... args) {
        return T{std::forward<Args>(args)...};
    }

    static void accept(protocol& nl) {
        nl.accept();
        nl.binary(true);
    }
};

#endif // defined(ASYNC_MQTT_USE_WS)

#if defined(ASYNC_MQTT_USE_TLS) && defined(ASYNC_MQTT_USE_WS)

struct wss_layer {
    using protocol = am::protocol::wss;

    struct peer {
        explicit peer(as::io_context& ioc): s{ioc, peer_ctx()} {}
        auto& lowest() { return s.next_layer().lowest_layer(); }
        void handshake() {
            s.next_layer().handshake(as::ssl::stream_base::client);
            s.handshake("localhost", "/");
            s.binary(true);
        }
        template <typename Packet>
        void write(Packet const& p) {
            s.write(p.const_buffer_sequence());
        }
        bs::websocket::stream<as::ssl::stream<as::ip::tcp::socket>> s;
    };

    template <typename T, typename... Args>
    static T make(Args&&... args) {
        return T{std::forward<Args>(args)..., server_ctx()};
    }

    static void accept(protocol& nl) {
        nl.next_layer().handshake(as::ssl::stream_base::server);
        nl.accept();
        nl.binary(true);
    }
};

#endif // defined(ASYNC_MQTT_USE_TLS) && defined(ASYNC_MQTT_USE_WS)

// Connect peer to ac, accept it by target (stream or endpoint), and
// do the handshake of all layers on both sides.
template <typename Layer, typename Target>
void connect_and_accept(
    as::ip::tcp::acceptor& ac,
    typename Layer::peer& peer,
    Target& target
) {
    peer.lowest().open(as::ip::tcp::v4());
    peer.lowest().set_option(as::socket_base::receive_buffer_size{small_buffer_size});
    peer.lowest().connect(ac.local_endpoint());
    ac.accept(target.lowest_layer());
    target.lowest_layer().set_option(as::socket_base::send_buffer_size{small_buffer_size});
    std::thread th{
        [&] {
            peer.handshake();
        }
    };
    Layer::accept(target.next_layer());
    th.join();
}

// Closes with a RST instead of a FIN
template <typename Peer>
void reset(Peer& peer) {
    peer.lowest().set_option(as::socket_base::linger{true, 0});
    peer.lowest().close();
}

// Waits until ioc.run() returns because no work is left
bool ran_out_of_work(as::io_context& ioc, std::future<void>& runner) {
    if (runner.wait_for(wait_limit) == std::future_status::ready) {
        return true;
    }
    ioc.stop();
    runner.wait();
    return false;
}

// Receive CONNECT and send CONNACK, then call next.
template <typename Endpoint, typename Next>
void establish(Endpoint& ep, Next next) {
    ep.async_recv(
        [&ep, next]
        (am::error_code const& ec, std::optional<am::packet_variant>) mutable {
            BOOST_TEST(!ec);
            ep.async_send(
                am::v5::connack_packet{false, am::connect_reason_code::success},
                [next]
                (am::error_code const& ec) mutable {
                    BOOST_TEST(!ec);
                    next();
                }
            );
        }
    );
}

auto large_publish(std::size_t size = payload_size) {
    return am::v5::publish_packet{
        "topic1",
        std::string(size, 'x'),
        am::qos::at_most_once
    };
}

// stream:
// Writes are queued after the peer has reset the connection.
// All of them must complete. Then the stream can be closed.
template <typename Layer>
void strm_queued_writes() {
    as::io_context ioc;
    as::ip::tcp::acceptor ac{ioc, loopback_endpoint()};
    typename Layer::peer peer{ioc};

    using strm_t = am::stream<typename Layer::protocol>;
    auto s = Layer::template make<strm_t>(ioc.get_executor());
    connect_and_accept<Layer>(ac, peer, s);

    reset(peer);
    std::this_thread::sleep_for(100ms);

    constexpr std::size_t num = 5;
    std::size_t completed = 0;
    std::size_t failed = 0;
    bool closed = false;
    auto p = am::v3_1_1::pingreq_packet();
    for (std::size_t i = 0; i != num; ++i) {
        s.async_write_packet(
            p,
            [&](am::error_code const& ec, std::size_t) {
                if (ec) ++failed;
                if (++completed == num) {
                    s.async_close(
                        [&](am::error_code const&) {
                            closed = true;
                        }
                    );
                }
            }
        );
    }
    ioc.run_for(wait_limit);
    BOOST_TEST(completed == num);
    // The first write could succeed depending on the layer and the timing.
    // But once a write fails, all of the following writes must fail.
    BOOST_TEST(failed >= num - 1);
    BOOST_TEST(closed);
    BOOST_TEST(!s.lowest_layer().is_open());
}

// endpoint:
// A server endpoint without a pending receive queues sends behind a stalled one, then
// the peer resets the connection.
// Every send must complete with an error, and the endpoint must be closed
// without calling async_close() explicitly.
template <typename Layer>
void ep_queued_sends() {
    as::io_context ioc;
    as::ip::tcp::acceptor ac{ioc, loopback_endpoint()};
    typename Layer::peer peer{ioc};

    using ep_t = am::endpoint<am::role::server, typename Layer::protocol>;
    auto ep = Layer::template make<ep_t>(am::protocol_version::v5, ioc.get_executor());
    connect_and_accept<Layer>(ac, peer, ep);
    ep.underlying_accepted();

    peer.write(am::v5::connect_packet{true, 0, "cid1"});

    std::size_t completed = 0;
    std::size_t failed = 0;
    std::size_t open_on_error = 0;
    bool closed = false;
    establish(
        ep,
        [&] {
            for (std::size_t i = 0; i != num_of_publishes; ++i) {
                ep.async_send(
                    large_publish(),
                    [&](am::error_code const& ec) {
                        if (ec) {
                            ++failed;
                            // already closed from the top layer
                            if (ep.lowest_layer().is_open()) ++open_on_error;
                        }
                        if (++completed == num_of_publishes) {
                            // close for already closed endpoint must complete
                            ep.async_close([&] { closed = true; });
                        }
                    }
                );
            }
        }
    );

    auto runner = std::async(std::launch::async, [&] { ioc.run(); });
    std::this_thread::sleep_for(200ms);
    reset(peer);

    BOOST_TEST(ran_out_of_work(ioc, runner));
    BOOST_TEST(completed == num_of_publishes);
    BOOST_TEST(failed > 0U);
    BOOST_TEST(open_on_error == 0U);
    BOOST_TEST(closed);
    BOOST_TEST(!ep.lowest_layer().is_open());
}

// endpoint:
// A stalled send is cancelled. The connection itself is alive.
// The cancelled send could have written a part of the packet, so the endpoint
// must be closed from the top layer. Sends queued behind it must complete
// with an error.
template <typename Layer>
void ep_cancel_send() {
    as::io_context ioc;
    as::ip::tcp::acceptor ac{ioc, loopback_endpoint()};
    typename Layer::peer peer{ioc};

    using ep_t = am::endpoint<am::role::server, typename Layer::protocol>;
    auto ep = Layer::template make<ep_t>(am::protocol_version::v5, ioc.get_executor());
    connect_and_accept<Layer>(ac, peer, ep);
    ep.underlying_accepted();

    peer.write(am::v5::connect_packet{true, 0, "cid1"});

    as::cancellation_signal sig;
    am::error_code cancelled_ec;
    bool cancelled_done = false;
    bool open_on_cancelled = true;
    std::size_t queued_completed = 0;
    std::size_t queued_failed = 0;
    constexpr std::size_t num_of_queued = 3;
    establish(
        ep,
        [&] {
            // stalls because the peer doesn't read
            ep.async_send(
                large_publish(stall_payload_size),
                as::bind_cancellation_slot(
                    sig.slot(),
                    [&](am::error_code const& ec) {
                        cancelled_ec = ec;
                        cancelled_done = true;
                        open_on_cancelled = ep.lowest_layer().is_open();
                    }
                )
            );
            // queued behind the stalled one
            for (std::size_t i = 0; i != num_of_queued; ++i) {
                ep.async_send(
                    large_publish(),
                    [&](am::error_code const& ec) {
                        ++queued_completed;
                        if (ec) ++queued_failed;
                    }
                );
            }
        }
    );

    auto runner = std::async(std::launch::async, [&] { ioc.run(); });
    std::this_thread::sleep_for(200ms);
    // A cancel that is emitted while the send is not waiting for the socket is
    // ignored. e.g.) The WebSocket layer writes a message as multiple frames.
    // If the cancel is emitted between the frames that are written without
    // stalling, nothing is cancelled.
    // So the cancel is emitted repeatedly until the send completes.
    as::steady_timer tim_cancel{ioc};
    std::function<void()> emit_cancel =
        [&] {
            if (cancelled_done) return;
            sig.emit(as::cancellation_type::terminal);
            tim_cancel.expires_after(cancel_interval);
            tim_cancel.async_wait(
                [&](am::error_code const&) {
                    emit_cancel();
                }
            );
        };
    as::post(
        ioc,
        [&] {
            BOOST_TEST(!cancelled_done);
            BOOST_TEST(queued_completed == 0U);
            emit_cancel();
        }
    );

    BOOST_TEST(ran_out_of_work(ioc, runner));
    BOOST_TEST(cancelled_done);
    BOOST_TEST(cancelled_ec == as::error::operation_aborted);
    BOOST_TEST(!open_on_cancelled);
    BOOST_TEST(queued_completed == num_of_queued);
    BOOST_TEST(queued_failed == num_of_queued);
    BOOST_TEST(!ep.lowest_layer().is_open());
}

} // anonymous namespace

BOOST_AUTO_TEST_CASE(strm_queued_writes_mqtt) {
    strm_queued_writes<mqtt_layer>();
}

BOOST_AUTO_TEST_CASE(ep_queued_sends_mqtt) {
    ep_queued_sends<mqtt_layer>();
}

BOOST_AUTO_TEST_CASE(ep_cancel_send_mqtt) {
    ep_cancel_send<mqtt_layer>();
}

#if defined(ASYNC_MQTT_USE_TLS)

BOOST_AUTO_TEST_CASE(strm_queued_writes_mqtts) {
    strm_queued_writes<mqtts_layer>();
}

BOOST_AUTO_TEST_CASE(ep_queued_sends_mqtts) {
    ep_queued_sends<mqtts_layer>();
}

BOOST_AUTO_TEST_CASE(ep_cancel_send_mqtts) {
    ep_cancel_send<mqtts_layer>();
}

#endif // defined(ASYNC_MQTT_USE_TLS)

#if defined(ASYNC_MQTT_USE_WS)

BOOST_AUTO_TEST_CASE(strm_queued_writes_ws) {
    strm_queued_writes<ws_layer>();
}

BOOST_AUTO_TEST_CASE(ep_queued_sends_ws) {
    ep_queued_sends<ws_layer>();
}

BOOST_AUTO_TEST_CASE(ep_cancel_send_ws) {
    ep_cancel_send<ws_layer>();
}

#endif // defined(ASYNC_MQTT_USE_WS)

#if defined(ASYNC_MQTT_USE_TLS) && defined(ASYNC_MQTT_USE_WS)

BOOST_AUTO_TEST_CASE(strm_queued_writes_wss) {
    strm_queued_writes<wss_layer>();
}

BOOST_AUTO_TEST_CASE(ep_queued_sends_wss) {
    ep_queued_sends<wss_layer>();
}

BOOST_AUTO_TEST_CASE(ep_cancel_send_wss) {
    ep_cancel_send<wss_layer>();
}

#endif // defined(ASYNC_MQTT_USE_TLS) && defined(ASYNC_MQTT_USE_WS)

// broker:
// A client receives a large amount of forwarded messages without reading them, then
// unsubscribes, disconnects and resets the connection. The broker must clean up the
// connection so that no work is left.
BOOST_AUTO_TEST_CASE(broker_disconnect) {
    as::io_context ioc;
    using epv_t = am::basic_endpoint_variant<am::role::server, 2, am::protocol::mqtt>;
    am::broker<epv_t> brk{ioc.get_executor()};

    as::ip::tcp::acceptor ac{ioc, loopback_endpoint()};
    mqtt_layer::peer peer{ioc};

    using ep_t = am::basic_endpoint<am::role::server, 2, am::protocol::mqtt>;
    auto epsp = std::make_shared<ep_t>(am::protocol_version::undetermined, ioc.get_executor());
    connect_and_accept<mqtt_layer>(ac, peer, *epsp);
    epsp->underlying_accepted();
    std::weak_ptr<ep_t> wp{epsp};
    brk.handle_accept(epv_t{am::force_move(epsp)});
    ac.close();

    auto runner = std::async(std::launch::async, [&] { ioc.run(); });

    peer.write(am::v5::connect_packet{true, 0, "cid1"});
    peer.write(am::v5::subscribe_packet{1, {{"topic1", am::qos::at_most_once}}});
    for (std::size_t i = 0; i != num_of_publishes; ++i) {
        peer.write(large_publish());
    }
    peer.write(am::v5::unsubscribe_packet{2, {"topic1"}});
    peer.write(am::v5::disconnect_packet{am::disconnect_reason_code::normal_disconnection});
    std::this_thread::sleep_for(200ms);
    reset(peer);

    BOOST_TEST(ran_out_of_work(ioc, runner));
    BOOST_TEST(wp.expired());
}

BOOST_AUTO_TEST_SUITE_END()
