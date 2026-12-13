// Copyright Takatoshi Kondo 2020
//
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE_1_0.txt or copy at
// http://www.boost.org/LICENSE_1_0.txt)

#if !defined(ASYNC_MQTT_BROKER_SHARED_TARGET_IMPL_HPP)
#define ASYNC_MQTT_BROKER_SHARED_TARGET_IMPL_HPP

#include <optional>

#include <broker/shared_target.hpp>
#include <broker/session_state.hpp>

namespace async_mqtt {

template <typename Sp>
inline void shared_target<Sp>::insert(
    std::string share_name,
    std::string topic_filter,
    subscription<Sp> sub,
    session_state<Sp>& ss
) {
    std::lock_guard<mutex> g{mtx_targets_};
    auto& idx = targets_.template get<tag_cid_sn>();
    auto it = idx.lower_bound(std::make_tuple(ss.get_username(), ss.client_id(), share_name));
    if (it == idx.end() ||
        it->share_name != share_name ||
        it->client_id() != ss.client_id() ||
        it->username() != ss.get_username()
    ) {
        it = idx.emplace_hint(it, force_move(share_name), ss, std::chrono::steady_clock::now());

        // const_cast is appropriate here
        // See https://github.com/boostorg/multi_index/issues/50
        auto& st = const_cast<entry&>(*it);
        bool inserted;
        std::tie(std::ignore, inserted) = st.tf_subs.emplace(force_move(topic_filter), force_move(sub));
        BOOST_ASSERT(inserted);
    }
    else {
        // entry exists

        // const_cast is appropriate here
        // See https://github.com/boostorg/multi_index/issues/50
        auto& st = const_cast<entry&>(*it);
        st.tf_subs.emplace(force_move(topic_filter), force_move(sub)); // ignore overwrite
    }
}

template <typename Sp>
inline void shared_target<Sp>::erase(
    std::string share_name,
    std::string topic_filter,
    session_state<Sp> const& ss
) {
    std::lock_guard<mutex> g{mtx_targets_};
    auto& idx = targets_.template get<tag_cid_sn>();
    auto it = idx.find(std::make_tuple(ss.get_username(), ss.client_id(), share_name));
    if (it == idx.end()) {
        ASYNC_MQTT_LOG("mqtt_broker", warning)
            << "attempt to erase non exist entry"
            << " share_name:" << share_name
            << " topic_filtere:" << topic_filter
            << " username:" << ss.get_username()
            << " client_id:" << ss.client_id();
        return;
    }

    // entry exists

    // const_cast is appropriate here
    // See https://github.com/boostorg/multi_index/issues/50
    auto& st = const_cast<entry&>(*it);
    st.tf_subs.erase(topic_filter);
    if (it->tf_subs.empty()) {
        idx.erase(it);
    }
}

template <typename Sp>
inline void shared_target<Sp>::erase(
    session_state<Sp> const& ss
) {
    std::lock_guard<mutex> g{mtx_targets_};
    auto& idx = targets_.template get<tag_cid_sn>();
    auto r = idx.equal_range(std::make_tuple(ss.get_username(), ss.client_id()));
    idx.erase(r.first, r.second);
}

template <typename Sp>
inline std::optional<std::tuple<session_state_ref<Sp>, subscription<Sp>>> shared_target<Sp>::get_target(
    std::string const& share_name,
    std::string const& topic_filter
) {
    std::lock_guard<mutex> g{mtx_targets_};
    // get share_name matched range ordered by timestamp (ascending)
    auto& idx = targets_.template get<tag_sn_tp>();
    auto r = idx.equal_range(share_name);
    for (; r.first != r.second; ++r.first) {
        auto const& elem = *r.first;
        auto it = elem.tf_subs.find(topic_filter);

        // no share_name/topic_filter matched
        if (it == elem.tf_subs.end()) continue;

        // matched
        // update timestamp (timestamp is key)
        idx.modify(r.first, [](auto& e) { e.tp = std::chrono::steady_clock::now(); });
        return std::make_tuple(elem.ssr, it->second);
    }
    return std::nullopt;
}

template <typename Sp>
inline shared_target<Sp>::entry::entry(
    std::string share_name,
    session_state<Sp>& ss,
    std::chrono::time_point<std::chrono::steady_clock> tp)
    : share_name { force_move(share_name) },
      ssr { ss },
      tp { force_move(tp) }
{}

template <typename Sp>
inline std::string const& shared_target<Sp>::entry::username() const {
    return ssr.get().get_username();
}

template <typename Sp>
inline std::string const& shared_target<Sp>::entry::client_id() const {
    return ssr.get().client_id();
}

} // namespace async_mqtt

#endif // ASYNC_MQTT_BROKER_SHARED_TARGET_IMPL_HPP
