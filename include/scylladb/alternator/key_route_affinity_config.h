/*
 * Copyright ScyllaDB, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <scylladb/alternator/config_error.h>
#include <scylladb/alternator/detail/owned.h>

namespace scylladb::alternator {

enum class KeyRouteAffinityType {
    // Route only read-modify-write operations by partition key.
    Rmw,
    // Route every write by partition key.
    AnyWrite,
};

std::ostream& operator<<(std::ostream& out, KeyRouteAffinityType type);

namespace detail {
struct KeyRouteAffinityConfig;
struct KeyRouteAffinityBuilderSettings;
struct ConfigAccess;
} // namespace detail

class KeyRouteAffinityConfigBuilder;

// Immutable, validated key-route affinity settings; cheap to copy.
class KeyRouteAffinityConfig {
public:
    // The given type with default partition key discovery and no known keys.
    static KeyRouteAffinityConfig enabled(KeyRouteAffinityType type);
    static KeyRouteAffinityConfig disabled();
    static KeyRouteAffinityConfigBuilder builder();
    // A builder starting from this value; from the defaults for a disabled one.
    [[nodiscard]] KeyRouteAffinityConfigBuilder to_builder() const;

    [[nodiscard]] bool is_enabled() const;
    // The remaining getters return unset, or no partition keys, on a disabled
    // value.
    [[nodiscard]] std::optional<KeyRouteAffinityType> type() const;
    [[nodiscard]] const std::map<std::string, std::string>& partition_keys() const;
    [[nodiscard]] std::optional<std::uint32_t> partition_key_discovery_attempts() const;
    [[nodiscard]] std::optional<std::chrono::milliseconds> partition_key_discovery_initial_backoff() const;

    friend bool operator==(const KeyRouteAffinityConfig& lhs, const KeyRouteAffinityConfig& rhs);
    friend bool operator!=(const KeyRouteAffinityConfig& lhs, const KeyRouteAffinityConfig& rhs) {
        return !(lhs == rhs);
    }

private:
    friend class KeyRouteAffinityConfigBuilder;
    friend struct detail::ConfigAccess;
    explicit KeyRouteAffinityConfig(std::shared_ptr<const detail::KeyRouteAffinityConfig> settings);
    std::shared_ptr<const detail::KeyRouteAffinityConfig> settings_;
};

std::ostream& operator<<(std::ostream& out, const KeyRouteAffinityConfig& config);

// Builds an enabled KeyRouteAffinityConfig; use KeyRouteAffinityConfig::disabled() to turn affinity off.
class KeyRouteAffinityConfigBuilder {
public:
    KeyRouteAffinityConfigBuilder(const KeyRouteAffinityConfigBuilder& other);
    KeyRouteAffinityConfigBuilder(KeyRouteAffinityConfigBuilder&& other);
    KeyRouteAffinityConfigBuilder& operator=(const KeyRouteAffinityConfigBuilder& other);
    KeyRouteAffinityConfigBuilder& operator=(KeyRouteAffinityConfigBuilder&& other);
    ~KeyRouteAffinityConfigBuilder();

    // Default KeyRouteAffinityType::Rmw.
    KeyRouteAffinityConfigBuilder& type(KeyRouteAffinityType value);
    // The partition key attribute of a table, so the client need not ask
    // DescribeTable for it. Default none.
    KeyRouteAffinityConfigBuilder& partition_key(std::string table, std::string key);
    // How often, and with what initial (doubling) backoff, the client asks
    // DescribeTable for a table's partition key that was not given. Default 3
    // attempts from 100 milliseconds.
    KeyRouteAffinityConfigBuilder& partition_key_discovery(std::uint32_t attempts,
                                                           std::chrono::milliseconds initial_backoff);
    // Rejects empty table or key names, two different keys for one table, a
    // zero attempt count and a negative backoff.
    [[nodiscard]] KeyRouteAffinityConfig build() const;

private:
    friend class KeyRouteAffinityConfig;
    explicit KeyRouteAffinityConfigBuilder(detail::KeyRouteAffinityBuilderSettings settings);
    detail::Owned<detail::KeyRouteAffinityBuilderSettings> settings_;
};

} // namespace scylladb::alternator
