// Copyright Takatoshi Kondo 2022
//
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE_1_0.txt or copy at
// http://www.boost.org/LICENSE_1_0.txt)

#if !defined(ASYNC_MQTT_IMPL_CLIENT_PUBLISH_IPP)
#define ASYNC_MQTT_IMPL_CLIENT_PUBLISH_IPP

#include <async_mqtt/asio_bind/client.hpp>
#include <async_mqtt/asio_bind/impl/client_impl.hpp>
#include <async_mqtt/util/log.hpp>
#include <async_mqtt/util/inline.hpp>

namespace async_mqtt::detail {

template <protocol_version Version, typename NextLayer>
struct client_impl<Version, NextLayer>::
publish_op {
    this_type_sp cl;
    error_code ec;
    std::optional<typename client_type::publish_packet> packet;
    std::shared_ptr<as::steady_timer> tim = nullptr;

    // Register the element that waits the response before sending the request.
    // The response could be received before the completion handler of the send
    // is invoked.
    void register_response(this_type& a_cl, packet_id_type pid) {
        tim = std::make_shared<as::steady_timer>(a_cl.ep_.get_executor());
        tim->expires_at(std::chrono::steady_clock::time_point::max());
        a_cl.pid_tim_pv_res_col_.get_tim_idx().emplace(pid, tim);
    }

    template <typename Self>
    void operator()(
        Self& self
    ) {
        auto& a_cl{*cl};
        if (ec) {
            self.complete(ec, typename client_type::pubres_type{});
            return;
        }
        auto pid = packet->packet_id();
        auto a_packet{force_move(*packet)};
        // QoS: at_most_once has no response
        if (pid != 0) {
            register_response(a_cl, pid);
        }
        a_cl.ep_.async_send(
            force_move(a_packet),
            as::append(
                force_move(self),
                pid
            )
        );
    }

    template <typename Self>
    void operator()(
        Self& self,
        error_code const& ec,
        packet_id_type pid
    ) {
        auto& a_cl{*cl};
        auto& idx = a_cl.pid_tim_pv_res_col_.get_tim_idx();
        if (ec) {
            if (tim) {
                idx.erase(tim);
            }
            self.complete(ec, typename client_type::pubres_type{});
            return;
        }
        if (pid == 0) {
            // QoS: at_most_once
            self.complete(ec, typename client_type::pubres_type{});
            return;
        }
        auto it = idx.find(tim);
        if (it == idx.end() || it->responded) {
            // The response has already been received, or
            // the element has already been cleared by the receive error.
            // In both cases, waiting the timer is not required.
            auto a_tim{tim};
            (*this)(self, error_code{}, force_move(a_tim));
            return;
        }
        // self contains tim. Copy it before self is moved.
        auto a_tim{tim};
        a_tim->async_wait(
            as::append(
                force_move(self),
                a_tim
            )
        );
    }

    template <typename Self>
    void operator()(
        Self& self,
        error_code /* ec */,
        std::shared_ptr<as::steady_timer> tim
    ) {
        auto& a_cl{*cl};
        auto& idx = a_cl.pid_tim_pv_res_col_.get_tim_idx();
        auto it = idx.find(tim);
        if (it == idx.end()) {
            self.complete(
                make_error_code(as::error::operation_aborted),
                typename client_type::pubres_type{}
            );
        }
        else {
            auto res = it->res;
            idx.erase(it);
            auto ec =
                [&] {
                    if constexpr(Version == protocol_version::v5) {
                        if (res.puback_opt) {
                            return make_error_code(res.puback_opt->code());
                        }
                        else if (res.pubrec_opt) {
                            auto ec = make_error_code(res.pubrec_opt->code());
                            if (ec) return ec;
                            if (res.pubcomp_opt) {
                                return make_error_code(res.pubcomp_opt->code());
                            }
                        }
                        return make_error_code(disconnect_reason_code::protocol_error);
                    }
                    else {
                        return error_code{};
                    }
                }();
            self.complete(ec, force_move(res));
        }
    }
};

template <protocol_version Version, typename NextLayer>
ASYNC_MQTT_HEADER_ONLY_INLINE
void
client_impl<Version, NextLayer>::async_publish_impl(
    this_type_sp impl,
    error_code ec,
    std::optional<typename client_type::publish_packet> packet,
    as::any_completion_handler<
        void(error_code, typename client_type::pubres_type)
    > handler
) {
    BOOST_ASSERT(impl);
    if (packet) {
        ASYNC_MQTT_LOG("mqtt_api", info)
            << ASYNC_MQTT_ADD_VALUE(address, impl.get())
            << *packet;
    }
    auto exe = impl->get_executor();
    as::async_compose<
        as::any_completion_handler<
            void(error_code, typename client_type::pubres_type)
        >,
        void(error_code, typename client_type::pubres_type)
    >(
        publish_op{
            force_move(impl),
            ec,
            force_move(packet)
        },
        handler,
        exe
    );
}

} // namespace async_mqtt::detail

#include <async_mqtt/asio_bind/impl/client_instantiate.hpp>

#endif // ASYNC_MQTT_IMPL_CLIENT_PUBLISH_IPP
