// Copyright Takatoshi Kondo 2022
//
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE_1_0.txt or copy at
// http://www.boost.org/LICENSE_1_0.txt)

#include <fstream>
#include <iostream>
#include <iomanip>
#include <algorithm>
#include <thread>
#include <stdexcept>

#include <boost/program_options.hpp>
#include <boost/format.hpp>
#include <boost/asio/signal_set.hpp>

#include <async_mqtt/all.hpp>

#if defined(ASYNC_MQTT_USE_TLS)
#include <async_mqtt/asio_bind/predefined_layer/mqtts.hpp>
#endif // defined(ASYNC_MQTT_USE_TLS)

#if defined(ASYNC_MQTT_USE_WS)
#include <async_mqtt/asio_bind/predefined_layer/ws.hpp>
#include <boost/beast/http/field.hpp>
namespace bs = boost::beast;
#endif // defined(ASYNC_MQTT_USE_WS)

#if defined(ASYNC_MQTT_USE_TLS) && defined(ASYNC_MQTT_USE_WS)
#include <async_mqtt/asio_bind/predefined_layer/wss.hpp>
#endif // defined(ASYNC_MQTT_USE_TLS) && defined(ASYNC_MQTT_USE_WS)

#include <broker/endpoint_variant.hpp>
#include <coro_broker/broker.hpp>
#include <broker/constant.hpp>
#include <broker/fixed_core_map.hpp>

namespace am = async_mqtt;
namespace as = boost::asio;

#if defined(ASYNC_MQTT_USE_TLS)

// Convert ASN1_STRING to UTF-8 std::string.
// This works on OpenSSL 1.1.x, 3.x, and 4.x without deprecated functions.
inline
std::string asn1_string_to_utf8(ASN1_STRING const* asn1) {
    std::string ret;
    if (!asn1) return ret;
    unsigned char* utf8 = nullptr;
    int len = ASN1_STRING_to_UTF8(&utf8, asn1);
    if (len > 0) {
        ret.assign(
            reinterpret_cast<char const*>(utf8),
            std::min(static_cast<std::size_t>(len), am::max_cn_size)
        );
    }
    OPENSSL_free(utf8);
    return ret;
}

// Get the first entry of the subject DN that matches obj.
// Return empty string if not found.
inline
std::string get_subject_field(X509* cert, ASN1_OBJECT const* obj) {
    X509_NAME const* name = X509_get_subject_name(cert);
    int idx = X509_NAME_get_index_by_OBJ(name, obj, -1);
    if (idx < 0) return std::string{};
    X509_NAME_ENTRY const* entry = X509_NAME_get_entry(name, idx);
    if (!entry) return std::string{};
    return asn1_string_to_utf8(X509_NAME_ENTRY_get_data(entry));
}

inline
bool verify_certificate(
    std::string const& verify_field,
    bool preverified,
    as::ssl::verify_context& ctx,
    std::shared_ptr<std::optional<std::string>> const& username) {
    if (!preverified) return false;
    int error = X509_STORE_CTX_get_error(ctx.native_handle());
    if (error != X509_V_OK) {
        int depth = X509_STORE_CTX_get_error_depth(ctx.native_handle());
        ASYNC_MQTT_LOG("mqtt_broker", error)
            << "Certificate validation failed, depth: " << depth
            << ", message: " << X509_verify_cert_error_string(error);
        return false;
    }

    X509* cert = X509_STORE_CTX_get_current_cert(ctx.native_handle());

    std::string verify_field_value;
    auto obj = std::unique_ptr<
        ASN1_OBJECT,
        decltype(&ASN1_OBJECT_free)
    >(
        OBJ_txt2obj(verify_field.c_str(), 0),
        &ASN1_OBJECT_free
    );
    if (obj) { // return nullptr if error
        // Empty if field is not found
        verify_field_value = get_subject_field(cert, obj.get());
        ASYNC_MQTT_LOG("mqtt_broker", info) << "[clicrt] " << verify_field << ":" << verify_field_value;
        *username = verify_field_value;
    }
    return true;
}

inline
std::shared_ptr<as::ssl::context> init_ctx(
    std::string const& certificate_filename,
    std::string const& key_filename,
    std::optional<std::string> const& verify_file
) {
    auto ctx = std::make_shared<as::ssl::context>(as::ssl::context::tlsv12);
    ctx->set_options(
        as::ssl::context::default_workarounds |
        as::ssl::context::single_dh_use);
    boost::system::error_code ec;
    ctx->use_certificate_chain_file(certificate_filename, ec);
    if (ec) {
        auto message = "Failed to load certificate file: " + ec.message();
        ASYNC_MQTT_LOG("mqtt_broker", error) << message;
        throw std::runtime_error(message);
    }

    ctx->use_private_key_file(key_filename, as::ssl::context::pem, ec);
    if (ec) {
        auto message = "Failed to load private key file: " + ec.message();
        ASYNC_MQTT_LOG("mqtt_broker", error) << message;
        throw std::runtime_error(message);
    }

    if (verify_file) {
        ctx->load_verify_file(*verify_file);
    }
    return ctx;
}

#endif // defined(ASYNC_MQTT_USE_TLS)

inline
as::awaitable<void>
coro_broker(
    boost::program_options::variables_map const& vm
) {
    try {
        as::io_context accept_ioc;

        using epv_type = am::basic_endpoint_variant<
            am::role::server,
            2,
            am::protocol::mqtt
#if defined(ASYNC_MQTT_USE_WS)
            ,
            am::protocol::ws
#endif // defined(ASYNC_MQTT_USE_WS)
#if defined(ASYNC_MQTT_USE_TLS)
            ,
            am::protocol::mqtts
#if defined(ASYNC_MQTT_USE_WS)
            ,
            am::protocol::wss
#endif // defined(ASYNC_MQTT_USE_WS)
#endif // defined(ASYNC_MQTT_USE_TLS)
        >;

        am::broker<
            epv_type
        > brk{vm["recycling_allocator"].as<bool>()};

        auto num_of_iocs =
            [&] () -> std::size_t {
                if (vm.count("iocs")) {
                    return vm["iocs"].as<std::size_t>();
                }
                return 1;
            } ();

        std::size_t num_of_cores = std::thread::hardware_concurrency();

        if (num_of_iocs == 0) {
            num_of_iocs = num_of_cores;
            ASYNC_MQTT_LOG("mqtt_broker", info)
                << "iocs set to auto decide (0). Automatically set to " << num_of_iocs;
        }

        auto threads_per_ioc =
            [&] () -> std::size_t {
                if (vm.count("threads_per_ioc")) {
                    return vm["threads_per_ioc"].as<std::size_t>();
                }
                return 1;
            } ();
        if (threads_per_ioc == 0) {
            threads_per_ioc = std::min(std::size_t(std::thread::hardware_concurrency()), std::size_t(4));
            ASYNC_MQTT_LOG("mqtt_broker", info)
                << "threads_per_ioc set to auto decide (0). Automatically set to "
                << threads_per_ioc;
        }

        ASYNC_MQTT_LOG("mqtt_broker", info)
            << "iocs:" << num_of_iocs
            << " threads_per_ioc:" << threads_per_ioc
            << " total threads:" << num_of_iocs * threads_per_ioc;

        auto set_auth =
            [&] {
                if (vm.count("auth_file")) {
                    std::string auth_file = vm["auth_file"].as<std::string>();
                    if (!auth_file.empty()) {
                        ASYNC_MQTT_LOG("mqtt_broker", info)
                            << "auth_file:" << auth_file;

                        std::ifstream input(auth_file);

                        if (input) {
                            am::security security;
                            security.load_json(input);
                            brk.set_security(am::force_move(security));
                        }
                        else {
                            ASYNC_MQTT_LOG("mqtt_broker", warning)
                                << "Authorization file '"
                                << auth_file
                                << "' not found,  broker doesn't use authorization file.";
                        }
                    }
                }
            };
        set_auth();

        int concurrency_hint = boost::numeric_cast<int>(threads_per_ioc);
        if (concurrency_hint == 1) {
            concurrency_hint = BOOST_ASIO_CONCURRENCY_HINT_UNSAFE_IO;
        }
        std::mutex mtx_con_iocs;
        std::vector<std::shared_ptr<as::io_context>> con_iocs;
        con_iocs.reserve(num_of_iocs);
        for (std::size_t i = 0; i != num_of_iocs; ++i) {
            con_iocs.emplace_back(std::make_shared<as::io_context>(concurrency_hint));
        }
        BOOST_ASSERT(!con_iocs.empty());

        std::vector<
            as::executor_work_guard<
                as::io_context::executor_type
            >
        > guard_con_iocs;
        guard_con_iocs.reserve(con_iocs.size());
        for (auto& con_ioc : con_iocs) {
            guard_con_iocs.emplace_back(con_ioc->get_executor());
        }

        auto con_iocs_it = con_iocs.begin();

        auto con_ioc_getter =
            [&mtx_con_iocs, &con_iocs, &con_iocs_it]() -> as::io_context& {
                std::lock_guard<std::mutex> g{mtx_con_iocs};
                auto& ret = **con_iocs_it;
                ++con_iocs_it;
                if (con_iocs_it == con_iocs.end()) con_iocs_it = con_iocs.begin();
                return ret;
            };

        // mqtt (MQTT on TCP)
        std::optional<as::ip::tcp::endpoint> mqtt_endpoint;
        std::optional<as::ip::tcp::acceptor> mqtt_ac;
        std::function<void()> mqtt_async_accept;
        auto apply_socket_opts =
            [&](auto& lowest_layer) {
                if (vm.count("tcp_no_delay")) {
                    lowest_layer.set_option(as::ip::tcp::no_delay(vm["tcp_no_delay"].as<bool>()));
                }
                if (vm.count("recv_buf_size")) {
                    lowest_layer.set_option(
                        as::socket_base::receive_buffer_size(
                            boost::numeric_cast<int>(vm["recv_buf_size"].as<std::size_t>())
                        )
                    );
                }
                if (vm.count("send_buf_size")) {
                    lowest_layer.set_option(
                        as::socket_base::send_buffer_size(
                            boost::numeric_cast<int>(vm["send_buf_size"].as<std::size_t>())
                        )
                    );
                }
            };

        if (vm.count("tcp.port")) {
            mqtt_endpoint.emplace(as::ip::tcp::v4(), vm["tcp.port"].as<std::uint16_t>());
            mqtt_ac.emplace(accept_ioc, *mqtt_endpoint);
            as::co_spawn(
                accept_ioc.get_executor(),
                [&] () -> as::awaitable<void> {
                    while (true) {
                        auto epsp = std::make_shared<
                            am::basic_endpoint<
                                am::role::server,
                                2,
                                am::protocol::mqtt
                            >
                        >(
                            am::protocol_version::undetermined,
                            as::make_strand(con_ioc_getter().get_executor())
                        );
                        epsp->set_bulk_write(vm["bulk_write"].as<bool>());
                        epsp->set_read_buffer_size(vm["read_buf_size"].as<std::size_t>());
                        auto& lowest_layer = epsp->lowest_layer();
                        auto [ec] = co_await mqtt_ac->async_accept(
                            lowest_layer,
                            as::as_tuple(as::deferred)
                        );
                        if (ec) {
                            ASYNC_MQTT_LOG("mqtt_broker", error)
                                << "TCP accept error:" << ec.message();
                        }
                        else {
                            apply_socket_opts(lowest_layer);
                            epsp->underlying_accepted();
                            auto exe = epsp->get_executor();
                            as::co_spawn(
                                exe,
                                brk.handle_accept(epv_type{force_move(epsp)}),
                                as::detached
                            );
                        }
                    }
                },
                as::detached
            );
        }

#if defined(ASYNC_MQTT_USE_WS)
        // ws (MQTT on WebSocket)
        std::optional<as::ip::tcp::endpoint> ws_endpoint;
        std::optional<as::ip::tcp::acceptor> ws_ac;
        std::function<void()> ws_async_accept;
        if (vm.count("ws.port")) {
            ws_endpoint.emplace(as::ip::tcp::v4(), vm["ws.port"].as<std::uint16_t>());
            ws_ac.emplace(accept_ioc, *ws_endpoint);
            as::co_spawn(
                accept_ioc.get_executor(),
                [&] () -> as::awaitable<void> {
                    while (true) {
                        auto epsp = std::make_shared<
                            am::basic_endpoint<
                                am::role::server,
                                2,
                               am::protocol::ws
                            >
                        >(
                            am::protocol_version::undetermined,
                            as::make_strand(con_ioc_getter().get_executor())
                        );
                        epsp->set_bulk_write(vm["bulk_write"].as<bool>());
                        epsp->set_read_buffer_size(vm["read_buf_size"].as<std::size_t>());
                        auto& lowest_layer = epsp->lowest_layer();
                        auto [ec] = co_await ws_ac->async_accept(
                            lowest_layer,
                            as::as_tuple(as::deferred)
                        );
                        if (ec) {
                            ASYNC_MQTT_LOG("mqtt_broker", error)
                                << "TCP accept error:" << ec.message();
                        }
                        else {
                            apply_socket_opts(lowest_layer);
                            auto& ws_layer = epsp->next_layer();
                            boost::asio::streambuf sb;
                            bs::http::request<bs::http::string_body> request;
                            auto [ec, _] = co_await bs::http::async_read(
                                ws_layer.next_layer(),
                                sb,
                                request,
                                as::as_tuple(as::deferred)
                            );
                            if (ec) {
                                ASYNC_MQTT_LOG("mqtt_broker", error)
                                    << "HTTP upgrade error:" << ec.message();
                            }
                            else if (bs::websocket::is_upgrade(request)) {
                                for (
                                    auto it = request.find(bs::http::field::sec_websocket_protocol);
                                    it != request.end();
                                    ++it
                                ) {
                                    if (it->value() == "mqtt") {
                                        ws_layer.set_option(
                                            bs::websocket::stream_base::decorator(
                                                [
                                                    name = it->name(),  // enum
                                                    value = it->value() // string_view
                                                ]
                                                (bs::websocket::response_type& res) {
                                                    res.set(name, value);
                                                }
                                            )
                                        );
                                        break;
                                    }
                                }
                                auto [ec] = co_await ws_layer.async_accept(
                                    request,
                                    as::as_tuple(as::deferred)
                                );
                                if (ec) {
                                    ASYNC_MQTT_LOG("mqtt_broker", error)
                                        << "WS accept error:" << ec.message();
                                }
                                else {
                                    epsp->underlying_accepted();
                                    as::co_spawn(
                                        epsp->get_executor(),
                                        brk.handle_accept(epv_type{force_move(epsp)}),
                                        as::detached
                                    );
                                }
                            }
                            else {
                                ASYNC_MQTT_LOG("mqtt_broker", error)
                                    << "HTTP upgrade error: non upgrade request received";
                            }
                        }
                    }
                },
                as::detached
            );
        }

#endif // defined(ASYNC_MQTT_USE_WS)

#if defined(ASYNC_MQTT_USE_TLS)
        // mqtts (MQTT on TLS TCP)
        std::optional<as::ip::tcp::endpoint> mqtts_endpoint;
        std::optional<as::ip::tcp::acceptor> mqtts_ac;
        std::function<void()> mqtts_async_accept;
        std::optional<as::steady_timer> mqtts_timer;
        mqtts_timer.emplace(accept_ioc);
        auto mqtts_verify_field_obj =
            std::unique_ptr<ASN1_OBJECT, decltype(&ASN1_OBJECT_free)>(
                OBJ_txt2obj(vm["verify_field"].as<std::string>().c_str(), 0),
                &ASN1_OBJECT_free
            );
        if (!mqtts_verify_field_obj) {
            throw std::runtime_error(
                "An invalid verify field was specified: " +
                vm["verify_field"].as<std::string>()
            );
        }
        if (vm.count("tls.port")) {
            mqtts_endpoint.emplace(as::ip::tcp::v4(), vm["tls.port"].as<std::uint16_t>());
            mqtts_ac.emplace(accept_ioc, *mqtts_endpoint);
            as::co_spawn(
                accept_ioc.get_executor(),
                [&] () -> as::awaitable<void> {
                    while (true) {
                        std::optional<std::string> verify_file;
                        if (vm.count("verify_file")) {
                            verify_file = vm["verify_file"].as<std::string>();
                        }
                        auto mqtts_ctx = init_ctx(
                            vm["certificate"].as<std::string>(),
                            vm["private_key"].as<std::string>(),
                            verify_file
                        );
                        // shared_ptr for username
                        auto username = std::make_shared<std::optional<std::string>>();
                        mqtts_ctx->set_verify_mode(as::ssl::verify_peer);
                        mqtts_ctx->set_verify_callback(
                            [username, &vm] // copy capture socket shared_ptr
                            (bool preverified, boost::asio::ssl::verify_context& ctx) {
                                // user can set username in the callback
                                return
                                    verify_certificate(
                                        vm["verify_field"].as<std::string>(),
                                        preverified,
                                        ctx,
                                        username
                                    );
                            }
                        );
                        auto epsp = std::make_shared<
                            am::basic_endpoint<
                                am::role::server,
                                2,
                                am::protocol::mqtts
                            >
                        >(
                            am::protocol_version::undetermined,
                            as::make_strand(con_ioc_getter().get_executor()),
                            *mqtts_ctx
                        );
                        epsp->set_bulk_write(vm["bulk_write"].as<bool>());
                        epsp->set_read_buffer_size(vm["read_buf_size"].as<std::size_t>());
                        auto& lowest_layer = epsp->lowest_layer();
                        auto [ec] = co_await mqtts_ac->async_accept(
                            lowest_layer,
                            as::as_tuple(as::deferred)
                        );
                        if (ec) {
                            ASYNC_MQTT_LOG("mqtt_broker", error)
                                << "TCP accept error:" << ec.message();
                        }
                        else {
                            // TBD insert underlying timeout here
                            apply_socket_opts(lowest_layer);
                            auto [ec] = co_await epsp->next_layer().async_handshake(
                                as::ssl::stream_base::server,
                                as::as_tuple(as::deferred)
                            );
                            if (ec) {
                                ASYNC_MQTT_LOG("mqtt_broker", error)
                                    << "TLS handshake error:" << ec.message();
                            }
                            else {
                                epsp->underlying_accepted();
                                as::co_spawn(
                                    epsp->get_executor(),
                                    brk.handle_accept(epv_type{force_move(epsp)}, *username),
                                    as::detached
                                );
                            }
                        }
                    }
                },
                as::detached
            );
        }

#if defined(ASYNC_MQTT_USE_WS)
        // wss (MQTT on WebScoket TLS TCP)
        std::optional<as::ip::tcp::endpoint> wss_endpoint;
        std::optional<as::ip::tcp::acceptor> wss_ac;
        std::function<void()> wss_async_accept;
        std::optional<as::steady_timer> wss_timer;
        wss_timer.emplace(accept_ioc);
        auto wss_verify_field_obj =
            std::unique_ptr<ASN1_OBJECT, decltype(&ASN1_OBJECT_free)>(
                OBJ_txt2obj(vm["verify_field"].as<std::string>().c_str(), 0),
                &ASN1_OBJECT_free
            );
        if (!wss_verify_field_obj) {
            throw std::runtime_error(
                "An invalid verify field was specified: " +
                vm["verify_field"].as<std::string>()
            );
        }
        if (vm.count("wss.port")) {
            wss_endpoint.emplace(as::ip::tcp::v4(), vm["wss.port"].as<std::uint16_t>());
            wss_ac.emplace(accept_ioc, *wss_endpoint);
            as::co_spawn(
                accept_ioc.get_executor(),
                [&] () -> as::awaitable<void> {
                    while (true) {
                        std::optional<std::string> verify_file;
                        if (vm.count("verify_file")) {
                            verify_file = vm["verify_file"].as<std::string>();
                        }
                        auto wss_ctx = init_ctx(
                            vm["certificate"].as<std::string>(),
                            vm["private_key"].as<std::string>(),
                            verify_file
                        );
                        // shared_ptr for username
                        auto username = std::make_shared<std::optional<std::string>>();
                        wss_ctx->set_verify_mode(as::ssl::verify_peer);
                        wss_ctx->set_verify_callback(
                            [username, &vm]
                            (bool preverified, boost::asio::ssl::verify_context& ctx) {
                                // user can set username in the callback
                                return
                                    verify_certificate(
                                        vm["verify_field"].as<std::string>(),
                                        preverified,
                                        ctx,
                                        username
                                    );
                            }
                        );
                        auto epsp = std::make_shared<
                            am::basic_endpoint<
                                am::role::server,
                                2,
                                am::protocol::wss
                            >
                        >(
                            am::protocol_version::undetermined,
                            as::make_strand(con_ioc_getter().get_executor()),
                            *wss_ctx
                        );
                        epsp->set_bulk_write(vm["bulk_write"].as<bool>());
                        epsp->set_read_buffer_size(vm["read_buf_size"].as<std::size_t>());
                        auto& lowest_layer = epsp->lowest_layer();
                        auto [ec] = co_await wss_ac->async_accept(
                            lowest_layer,
                            as::as_tuple(as::deferred)
                        );
                        if (ec) {
                            ASYNC_MQTT_LOG("mqtt_broker", error)
                                << "TCP accept error:" << ec.message();
                        }
                        else {
                            // TBD insert underlying timeout here
                            apply_socket_opts(lowest_layer);
                            auto [ec] = co_await epsp->next_layer().next_layer().async_handshake(
                                as::ssl::stream_base::server,
                                as::as_tuple(as::deferred)
                            );
                            if (ec) {
                                ASYNC_MQTT_LOG("mqtt_broker", error)
                                    << "TLS handshake error:" << ec.message();
                            }
                            else {
                                auto& ws_layer = epsp->next_layer();
                                ws_layer.binary(true);
                                boost::asio::streambuf sb;
                                bs::http::request<bs::http::string_body> request;
                                auto [ec, _] = co_await bs::http::async_read(
                                    ws_layer.next_layer(),
                                    sb,
                                    request,
                                    as::as_tuple(as::deferred)
                                );
                                if (ec) {
                                    ASYNC_MQTT_LOG("mqtt_broker", error)
                                        << "HTTP upgrade error:" << ec.message();
                                }
                                else if (bs::websocket::is_upgrade(request)) {
                                    for (
                                        auto it = request.find(bs::http::field::sec_websocket_protocol);
                                        it != request.end();
                                        ++it
                                    ) {
                                        if (it->value() == "mqtt") {
                                            ws_layer.set_option(
                                                bs::websocket::stream_base::decorator(
                                                    [
                                                        name = it->name(),  // enum
                                                        value = it->value() // string_view
                                                    ]
                                                    (bs::websocket::response_type& res) {
                                                        res.set(name, value);
                                                    }
                                                )
                                            );
                                            break;
                                        }
                                    }
                                    auto [ec] = co_await ws_layer.async_accept(
                                        request,
                                        as::as_tuple(as::deferred)
                                    );
                                    if (ec) {
                                        ASYNC_MQTT_LOG("mqtt_broker", error)
                                            << "WS accept error:" << ec.message();
                                    }
                                    else {
                                        epsp->underlying_accepted();
                                        as::co_spawn(
                                            epsp->get_executor(),
                                            brk.handle_accept(epv_type{force_move(epsp)}, *username),
                                            as::detached
                                        );
                                    }
                                }
                                else {
                                    ASYNC_MQTT_LOG("mqtt_broker", error)
                                        << "HTTP upgrade error: non upgrade request received";
                                }
                            }
                        }
                    }
                },
                as::detached
            );
        }

#endif // defined(ASYNC_MQTT_USE_WS)
#endif // defined(ASYNC_MQTT_USE_TLS)

        std::thread th_accept {
            [&accept_ioc] {
                try {
                    accept_ioc.run();
                }
                catch (std::exception const& e) {
                    ASYNC_MQTT_LOG("mqtt_broker", error)
                        << "th_accept exception:" << e.what();
                }
                ASYNC_MQTT_LOG("mqtt_broker", trace) << "accept_ioc.run() finished";
            }
        };

        std::vector<std::thread> ts;
        ts.reserve(num_of_iocs * threads_per_ioc);
        auto fixed_core_map = vm["fixed_core_map"].as<bool>();
        std::size_t ioc_index = 0;
        for (auto& con_ioc : con_iocs) {
            for (std::size_t i = 0; i != threads_per_ioc; ++i) {
                ts.emplace_back(
                    [&con_ioc, ioc_index, num_of_cores, fixed_core_map] {
                        try {
                            if (fixed_core_map) {
                                am::map_core_to_this_thread(ioc_index % num_of_cores);
                            }
                            con_ioc->run();
                        }
                        catch (std::exception const& e) {
                            ASYNC_MQTT_LOG("mqtt_broker", error)
                                << "th con exception:" << e.what();
                        }
                        ASYNC_MQTT_LOG("mqtt_broker", trace) << "con_ioc->run() finished";
                    }
                );
            }
            ++ioc_index;
        }

        as::io_context ioc_signal;
        as::signal_set signals{
            ioc_signal,
            SIGINT,
            SIGTERM
#if !defined(_WIN32)
            ,
            SIGUSR1
#endif // !defined(_WIN32)
        };
        std::function<void(boost::system::error_code const&, int num)> handle_signal
            = [&set_auth, &signals, &handle_signal] (
                boost::system::error_code const& ec,
                int num
            ) {
                if (!ec) {
                    if (num == SIGINT || num == SIGTERM) {
                        ASYNC_MQTT_LOG("mqtt_broker", trace)
                            << "Signal " << num << " received. exit program";
                        exit(-1);
                    }
#if !defined(_WIN32)
                    else if (num == SIGUSR1) {
                        ASYNC_MQTT_LOG("mqtt_broker", trace)
                            << "Signal " << num << " received. Update auth information";
                        set_auth();
                        signals.async_wait(handle_signal);
                    }
#endif // !defined(_WIN32)
                }
              };
        signals.async_wait(handle_signal);
        std::thread th_signal {
            [&] {
                try {
                    ioc_signal.run();
                }
                catch (std::exception const& e) {
                    ASYNC_MQTT_LOG("mqtt_broker", error)
                        << "th_signal exception:" << e.what();
                }
            }
        };

        th_accept.join();
        ASYNC_MQTT_LOG("mqtt_broker", trace) << "th_accept joined";

        for (auto& g : guard_con_iocs) g.reset();
        for (auto& t : ts) t.join();
        ASYNC_MQTT_LOG("mqtt_broker", trace) << "ts joined";

        signals.cancel();
        th_signal.join();
        ASYNC_MQTT_LOG("mqtt_broker", trace) << "th_signal joined";
    }
    catch (std::exception const& e) {
        ASYNC_MQTT_LOG("mqtt_broker", error) << e.what();
    }

    co_return;
}

inline
void
run_broker(boost::program_options::variables_map const& vm) {
    as::io_context broker_ioc;
    as::any_io_executor exe{broker_ioc.get_executor()};
    as::co_spawn(
        exe,
        coro_broker(vm),
        as::detached
    );

    std::thread th_broker {
        [&] {
            try {
                broker_ioc.run();
            }
            catch (std::exception const& e) {
                ASYNC_MQTT_LOG("mqtt_broker", error)
                    << "th_timer exception:" << e.what();
            }
            ASYNC_MQTT_LOG("mqtt_broker", trace) << "broker_ioc.run() finished";
        }
    };
    th_broker.join();
    ASYNC_MQTT_LOG("mqtt_broker", trace) << "th_broker joined";
}

int main(int argc, char *argv[]) {
    try {
        boost::program_options::options_description desc;

        boost::program_options::options_description general_desc("General options");
        general_desc.add_options()
            ("help", "produce help message")
            (
                "cfg",
                boost::program_options::value<std::string>()->default_value("broker.conf"),
                "Load configuration file"
            )
            (
                "silent",
                boost::program_options::value<bool>()->default_value(false),
                "if true, then set options are not output"
            )
            (
                "iocs",
                boost::program_options::value<std::size_t>()->default_value(1),
                "Number of io_context. If set 0 then automatically decided by hardware_concurrency()."
            )
            (
                "threads_per_ioc",
                boost::program_options::value<std::size_t>()->default_value(1),
                "Number of worker threads for each io_context."
            )
            (
                "tcp_no_delay",
                boost::program_options::value<bool>()->default_value(true),
                "Set tcp no_delay option for the sockets"
            )
            (
                "recv_buf_size",
                boost::program_options::value<std::size_t>(),
                "Set receive buffer size of the underlying socket"
            )
            (
                "send_buf_size",
                boost::program_options::value<std::size_t>(),
                "Set send buffer size of the underlying socket"
            )
            (
                "bulk_write",
                boost::program_options::value<bool>()->default_value(false),
                "Set bulk write mode for all connections"
            )
            (
                "read_buf_size",
                boost::program_options::value<std::size_t>()->default_value(65536),
                "Buffer size of internal async_read_some() buffer"
            )
            (
                "recycling_allocator",
                boost::program_options::value<bool>()->default_value(false),
                "Use recyclinc allocator"
            )
            (
                "verbose",
                boost::program_options::value<unsigned int>()->default_value(1),
                "set verbose level, possible values:\n 0 - Fatal\n 1 - Error\n 2 - Warning\n 3 - Info\n 4 - Debug\n 5 - Trace"
            )
            (
                "colored_log",
                boost::program_options::value<bool>()->default_value(true),
                "if set true, log output is colored corresponding to the severity, otherwise not colored"
            )
            (
                "certificate",
                boost::program_options::value<std::string>(),
                "Certificate file for TLS connections"
            )
            (
                "private_key",
                boost::program_options::value<std::string>(),
                "Private key file for TLS connections"
            )
            (
                "verify_file",
                boost::program_options::value<std::string>(),
                "Root certificate used for verification of the client"
            )
            (
                "verify_field",
                boost::program_options::value<std::string>()->default_value("CN"),
                "Field to be used from certificate for authenticating clients"
            )
            (
                "auth_file",
                boost::program_options::value<std::string>(),
                "Authentication file"
            )
            (
                "fixed_core_map",
                boost::program_options::value<bool>()->default_value(false),
                "Use the specific CPU core by ioc."
            )
            ;

        boost::program_options::options_description notls_desc("TCP Server options");
        notls_desc.add_options()
            ("tcp.port", boost::program_options::value<std::uint16_t>(), "default port (TCP)")
        ;
        desc.add(general_desc).add(notls_desc);

        boost::program_options::options_description ws_desc("TCP websocket Server options");
        ws_desc.add_options()
            ("ws.port", boost::program_options::value<std::uint16_t>(), "default port (TCP)")
        ;

        desc.add(ws_desc);

        boost::program_options::options_description tls_desc("TLS Server options");
        tls_desc.add_options()
            ("tls.port", boost::program_options::value<std::uint16_t>(), "default port (TLS)")
        ;

        desc.add(tls_desc);

        boost::program_options::options_description tlsws_desc("TLS Websocket Server options");
        tlsws_desc.add_options()
            ("wss.port", boost::program_options::value<std::uint16_t>(), "default port (TLS)")
        ;
        desc.add(tlsws_desc);

        boost::program_options::variables_map vm;
        boost::program_options::store(boost::program_options::parse_command_line(argc, argv, desc), vm);

        std::string config_file = vm["cfg"].as<std::string>();
        if (!config_file.empty()) {
            std::ifstream input(vm["cfg"].as<std::string>());
            if (input) {
                boost::program_options::store(boost::program_options::parse_config_file(input, desc), vm);
            }
            else {
                std::cerr
                    << "Configuration file '"
                    << config_file
                    << "' not found,  broker doesn't use configuration file."
                    << std::endl;
            }
        }

        boost::program_options::notify(vm);

        if (vm.count("help")) {
            std::cout << desc << std::endl;
            return 1;
        }
        if (!vm["silent"].as<bool>()) {
            std::cout << "Set options:" << std::endl;
            for (auto const& e : vm) {
                std::cout << boost::format("%-28s") % e.first.c_str() << " : ";
                if (auto p = boost::any_cast<std::string>(&e.second.value())) {
                    std::cout << *p;
                }
                else if (auto p = boost::any_cast<std::size_t>(&e.second.value())) {
                    std::cout << *p;
                }
                else if (auto p = boost::any_cast<std::uint32_t>(&e.second.value())) {
                    std::cout << *p;
                }
                else if (auto p = boost::any_cast<std::uint16_t>(&e.second.value())) {
                    std::cout << *p;
                }
                else if (auto p = boost::any_cast<unsigned int>(&e.second.value())) {
                    std::cout << *p;
                }
                else if (auto p = boost::any_cast<bool>(&e.second.value())) {
                    std::cout << std::boolalpha << *p;
                }
                std::cout << std::endl;
            }
        }
#if defined(ASYNC_MQTT_USE_LOG)
        switch (vm["verbose"].as<unsigned int>()) {
        case 5:
            am::setup_log(am::severity_level::trace, vm["colored_log"].as<bool>());
            break;
        case 4:
            am::setup_log(am::severity_level::debug, vm["colored_log"].as<bool>());
            break;
        case 3:
            am::setup_log(am::severity_level::info, vm["colored_log"].as<bool>());
            break;
        case 2:
            am::setup_log(am::severity_level::warning, vm["colored_log"].as<bool>());
            break;
        default:
            am::setup_log(am::severity_level::error, vm["colored_log"].as<bool>());
            break;
        case 0:
            am::setup_log(am::severity_level::fatal, vm["colored_log"].as<bool>());
            break;
        }
#endif // defined(ASYNC_MQTT_USE_LOG)

        run_broker(vm);
    }
    catch(std::exception const& e) {
        std::cerr << e.what() << std::endl;
    }
}
