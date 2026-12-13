// Copyright Takatoshi Kondo 2026
//
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE_1_0.txt or copy at
// http://www.boost.org/LICENSE_1_0.txt)

// GHSA-54hv-cwr9-fvp4
//
// A session is identified by the pair of username and client_id.
// Two sessions that have the same client_id but different usernames are
// different sessions, so their subscriptions (both non shared and shared)
// must be independent. One session must not overwrite or erase the
// subscriptions of the other, and the broker must not keep a reference to a
// destroyed session.

#include "../common/test_main.hpp"
#include "../common/global_fixture.hpp"

#include <chrono>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <boost/asio.hpp>

#include <async_mqtt/asio_bind/endpoint.hpp>
#include <async_mqtt/protocol/packet/packet_helper.hpp>
#include <broker/endpoint_variant.hpp>
#include <broker/broker.hpp>

#include "cpp20coro_stub_socket.hpp"

BOOST_AUTO_TEST_SUITE(ut_broker_session_identity)

namespace am = async_mqtt;
namespace as = boost::asio;

namespace {

using ep_t = am::endpoint<am::role::server, am::cpp20coro_stub_socket>;
using epsp_t = std::shared_ptr<ep_t>;
using epv_t = am::endpoint_variant<am::role::server, am::cpp20coro_stub_socket>;
using brk_t = am::broker<epv_t>;

// Both the anonymous user and the unauthenticated user can login and are
// allowed to subscribe and publish all topics.
// This is the same as the casual use part of the shipped auth.json.
void setup_security(brk_t& brk) {
    std::stringstream input{R"(
        {
            "authentication": [
                {
                    "name": "anonymous",
                    "method": "anonymous"
                }
                ,
                {
                    "name": "unauthenticated",
                    "method": "unauthenticated"
                }
            ],
            "authorization": [
                {
                    "topic": "#",
                    "allow": {
                        "sub": ["anonymous", "unauthenticated"],
                        "pub": ["anonymous", "unauthenticated"]
                    }
                }
            ]
        }
    )"};
    am::security sec;
    sec.load_json(input);
    brk.set_security(am::force_move(sec));
}

template <typename Executor>
epsp_t accept(brk_t& brk, Executor const& exe) {
    auto ep =
        std::make_shared<ep_t>(
            am::protocol_version::undetermined, // for broker decided by connect packet
            // for cpp20coro_stub_socket args
            am::protocol_version::v5,           // for emulated client so should already be known
            exe
        );
    ep->underlying_accepted();
    brk.handle_accept(epv_t{ep});
    return ep;
}

// If user_name is nullopt, then login as the anonymous user.
// Otherwise login is failed and falled back to the unauthenticated user
// because no users are registered.
as::awaitable<void> connect(
    epsp_t ep,
    std::string client_id,
    std::optional<std::string> user_name = std::nullopt
) {
    std::optional<std::string> password;
    if (user_name) password.emplace("pass");
    co_await ep->next_layer().emulate_recv(
        am::v5::connect_packet{
            true,   // clean_start
            0,      // keep_alive (no timer, so a stuck scenario ends ioc.run())
            am::force_move(client_id),
            am::force_move(user_name),
            am::force_move(password)
        },
        as::deferred
    );
    auto exp_packet = am::v5::connack_packet{
        false,   // session_present
        am::connect_reason_code::success,
        {
            am::property::topic_alias_maximum{am::topic_alias_max},
            am::property::receive_maximum{am::receive_maximum_max},
        }
    };
    auto b2c_packet = co_await ep->next_layer().wait_response(as::deferred);
    BOOST_TEST(*b2c_packet == exp_packet);
}

as::awaitable<void> subscribe(epsp_t ep, std::vector<std::string> topic_filters) {
    std::vector<am::topic_subopts> entries;
    std::vector<am::suback_reason_code> exp_codes;
    for (auto& tf : topic_filters) {
        entries.emplace_back(am::force_move(tf), am::qos::at_most_once);
        exp_codes.emplace_back(am::suback_reason_code::granted_qos_0);
    }
    co_await ep->next_layer().emulate_recv(
        am::v5::subscribe_packet{
            0x1234, // packet_id
            am::force_move(entries)
        },
        as::deferred
    );
    auto exp_packet = am::v5::suback_packet{
        0x1234, // packet_id
        am::force_move(exp_codes)
    };
    auto b2c_packet = co_await ep->next_layer().wait_response(as::deferred);
    BOOST_TEST(*b2c_packet == exp_packet);
}

as::awaitable<void> unsubscribe(epsp_t ep, std::vector<std::string> topic_filters) {
    std::vector<am::topic_sharename> entries;
    std::vector<am::unsuback_reason_code> exp_codes;
    for (auto& tf : topic_filters) {
        entries.emplace_back(am::force_move(tf));
        exp_codes.emplace_back(am::unsuback_reason_code::success);
    }
    co_await ep->next_layer().emulate_recv(
        am::v5::unsubscribe_packet{
            0x1234, // packet_id
            am::force_move(entries)
        },
        as::deferred
    );
    auto exp_packet = am::v5::unsuback_packet{
        0x1234, // packet_id
        am::force_move(exp_codes)
    };
    auto b2c_packet = co_await ep->next_layer().wait_response(as::deferred);
    BOOST_TEST(*b2c_packet == exp_packet);
}

// QoS0 publish. The broker sends nothing back to the publisher.
as::awaitable<void> publish(epsp_t ep, std::string topic, std::string payload) {
    co_await ep->next_layer().emulate_recv(
        am::v5::publish_packet{
            am::force_move(topic),
            am::force_move(payload),
            am::qos::at_most_once
        },
        as::deferred
    );
}

// Check that the next packet that ep receives from the broker is the publish.
as::awaitable<void> recv_publish(epsp_t ep, std::string topic, std::string payload) {
    auto exp_packet = am::v5::publish_packet{
        am::force_move(topic),
        am::force_move(payload),
        am::qos::at_most_once
    };
    auto b2c_packet = co_await ep->next_layer().wait_response(as::deferred);
    BOOST_TEST(*b2c_packet == exp_packet);
}

as::awaitable<void> close(epsp_t ep) {
    co_await ep->next_layer().emulate_close(as::deferred);
    auto [ec, b2c_close] = co_await ep->next_layer().wait_response(as::as_tuple(as::deferred));
    BOOST_TEST(ec == am::errc::connection_reset);
}

// Run the scenario and check that it has been finished.
// If an expected packet is not delivered, the scenario never finishes
// and it is detected by the timeout.
template <typename Scenario>
void run(Scenario scenario) {
    as::io_context ioc;
    bool finished = false;
    as::co_spawn(
        ioc.get_executor(),
        [&]() -> as::awaitable<void> {
            try {
                auto exe = co_await as::this_coro::executor;
                brk_t brk{exe};
                setup_security(brk);
                co_await scenario(brk, exe);
                finished = true;
            }
            catch (...) {
                BOOST_TEST(false);
            }
            co_return;
        },
        as::detached
    );
    // If the scenario is stuck, pending receive operations keep ioc running.
    ioc.run_for(std::chrono::seconds(10));
    BOOST_TEST(finished);
}

} // namespace

// The later subscription of the session that has the same client_id but a
// different username must not overwrite the existing one.
// After the later session is destroyed, publishing to the topic must not
// refer the destroyed session.
BOOST_AUTO_TEST_CASE(non_shared_overwrite) {
    run(
        [](brk_t& brk, auto exe) -> as::awaitable<void> {
            auto ep_a = accept(brk, exe);
            auto ep_b = accept(brk, exe);
            auto ep_p = accept(brk, exe);

            co_await connect(ep_a, "cid1");            // anonymous
            co_await connect(ep_b, "cid1", "unknown"); // unauthenticated
            co_await connect(ep_p, "pub");

            co_await subscribe(ep_a, {"topic1"});
            co_await subscribe(ep_b, {"topic1"});

            // both sessions are subscribed
            co_await publish(ep_p, "topic1", "payload1");
            co_await recv_publish(ep_a, "topic1", "payload1");
            co_await recv_publish(ep_b, "topic1", "payload1");

            // session b is destroyed (clean_start and no session expiry)
            co_await close(ep_b);

            // session a is still subscribed. session b must not be referred.
            co_await publish(ep_p, "topic1", "payload2");
            co_await recv_publish(ep_a, "topic1", "payload2");

            co_await close(ep_a);

            // no subscribers
            co_await publish(ep_p, "topic1", "payload3");
            co_await close(ep_p);
        }
    );
}

// Unsubscribe from the session that has the same client_id but a different
// username must not erase the subscriptions of the other session.
BOOST_AUTO_TEST_CASE(non_shared_unsubscribe) {
    run(
        [](brk_t& brk, auto exe) -> as::awaitable<void> {
            auto ep_a = accept(brk, exe);
            auto ep_b = accept(brk, exe);
            auto ep_p = accept(brk, exe);

            co_await connect(ep_a, "cid1");            // anonymous
            co_await connect(ep_b, "cid1", "unknown"); // unauthenticated
            co_await connect(ep_p, "pub");

            // two topic filters that share a node
            co_await subscribe(ep_a, {"a/b", "a/c"});

            // session b has never subscribed them
            co_await unsubscribe(ep_b, {"a/b", "a/c"});

            // session a is still subscribed
            co_await publish(ep_p, "a/b", "payload1");
            co_await recv_publish(ep_a, "a/b", "payload1");
            co_await publish(ep_p, "a/c", "payload2");
            co_await recv_publish(ep_a, "a/c", "payload2");

            // session a is destroyed. Its subscriptions are erased.
            co_await close(ep_a);

            co_await publish(ep_p, "a/b", "payload3");
            co_await close(ep_b);
            co_await close(ep_p);
        }
    );
}

// Shared subscriptions of the sessions that have the same client_id but
// different usernames are independent targets.
BOOST_AUTO_TEST_CASE(shared) {
    run(
        [](brk_t& brk, auto exe) -> as::awaitable<void> {
            auto ep_a = accept(brk, exe);
            auto ep_b = accept(brk, exe);
            auto ep_p = accept(brk, exe);

            co_await connect(ep_a, "cid1");            // anonymous
            co_await connect(ep_b, "cid1", "unknown"); // unauthenticated
            co_await connect(ep_p, "pub");

            co_await subscribe(ep_a, {"$share/sn1/topic1"});
            co_await subscribe(ep_b, {"$share/sn1/topic1"});

            // Both sessions are the targets of the shared subscription.
            // The target is chosen in the least recently delivered order.
            co_await publish(ep_p, "topic1", "payload1");
            co_await recv_publish(ep_a, "topic1", "payload1");
            co_await publish(ep_p, "topic1", "payload2");
            co_await recv_publish(ep_b, "topic1", "payload2");

            // session b unsubscribes. session a is still a target.
            co_await unsubscribe(ep_b, {"$share/sn1/topic1"});
            co_await publish(ep_p, "topic1", "payload3");
            co_await recv_publish(ep_a, "topic1", "payload3");
            co_await publish(ep_p, "topic1", "payload4");
            co_await recv_publish(ep_a, "topic1", "payload4");

            // session b subscribes again, and then session a is destroyed.
            // session b is still a target.
            co_await subscribe(ep_b, {"$share/sn1/topic1"});
            co_await close(ep_a);
            co_await publish(ep_p, "topic1", "payload5");
            co_await recv_publish(ep_b, "topic1", "payload5");
            co_await publish(ep_p, "topic1", "payload6");
            co_await recv_publish(ep_b, "topic1", "payload6");

            co_await close(ep_b);

            // no subscribers
            co_await publish(ep_p, "topic1", "payload7");
            co_await close(ep_p);
        }
    );
}

// No Local is applied only to the session that published the message.
// The session that has the same client_id but a different username is
// a different session, so the message is delivered to it.
BOOST_AUTO_TEST_CASE(no_local) {
    run(
        [](brk_t& brk, auto exe) -> as::awaitable<void> {
            auto ep_a = accept(brk, exe);
            auto ep_b = accept(brk, exe);

            co_await connect(ep_a, "cid1");            // anonymous
            co_await connect(ep_b, "cid1", "unknown"); // unauthenticated

            auto subscribe_nl =
                [](epsp_t ep) -> as::awaitable<void> {
                    co_await ep->next_layer().emulate_recv(
                        am::v5::subscribe_packet{
                            0x1234, // packet_id
                            {
                                {"topic1", am::qos::at_most_once | am::sub::nl::yes}
                            }
                        },
                        as::deferred
                    );
                    auto exp_packet = am::v5::suback_packet{
                        0x1234, // packet_id
                        {
                            am::suback_reason_code::granted_qos_0
                        }
                    };
                    auto b2c_packet = co_await ep->next_layer().wait_response(as::deferred);
                    BOOST_TEST(*b2c_packet == exp_packet);
                };
            co_await subscribe_nl(ep_a);
            co_await subscribe_nl(ep_b);

            // published by session a. Not delivered to a, delivered to b.
            co_await publish(ep_a, "topic1", "payload1");
            co_await recv_publish(ep_b, "topic1", "payload1");

            // published by session b. Not delivered to b, delivered to a.
            co_await publish(ep_b, "topic1", "payload2");
            co_await recv_publish(ep_a, "topic1", "payload2");

            // If the first publish were delivered to a, this would mismatch.
            co_await close(ep_a);
            co_await close(ep_b);
        }
    );
}

BOOST_AUTO_TEST_SUITE_END()
