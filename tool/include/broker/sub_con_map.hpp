// Copyright Takatoshi Kondo 2020
//
// Distributed under the Boost Software License, Version 1.0.
// (See accompanying file LICENSE_1_0.txt or copy at
// http://www.boost.org/LICENSE_1_0.txt)

#if !defined(ASYNC_MQTT_BROKER_SUB_CON_MAP_HPP)
#define ASYNC_MQTT_BROKER_SUB_CON_MAP_HPP

#include <cstddef>
#include <string>

#include <boost/container_hash/hash.hpp>

#include <broker/subscription_map.hpp>
#include <broker/subscription.hpp>

namespace async_mqtt {

/**
 * @brief Identity of the subscriber (session).
 *
 * A session is identified by the pair of username and client_id.
 * Sessions that have the same client_id but different usernames are
 * different sessions, so client_id alone must not be used as the key of
 * the subscriptions. Otherwise one session could overwrite or erase the
 * subscriptions of the other.
 */
struct subscriber_id {
    std::string username;
    std::string client_id;

    friend bool operator==(subscriber_id const& lhs, subscriber_id const& rhs) {
        return lhs.username == rhs.username && lhs.client_id == rhs.client_id;
    }
    friend bool operator!=(subscriber_id const& lhs, subscriber_id const& rhs) {
        return !(lhs == rhs);
    }
};

struct subscriber_id_hash {
    std::size_t operator()(subscriber_id const& v) const {
        std::size_t seed = 0;
        boost::hash_combine(seed, v.username);
        boost::hash_combine(seed, v.client_id);
        return seed;
    }
};

template <typename Sp>
using sub_con_map = multiple_subscription_map<subscriber_id, subscription<Sp>, subscriber_id_hash>;

} // namespace async_mqtt

#endif // ASYNC_MQTT_BROKER_SUB_CON_MAP_HPP
