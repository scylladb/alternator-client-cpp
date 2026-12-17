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
#include <iosfwd>
#include <memory>
#include <optional>

#include <scylladb/alternator/config_error.h>
#include <scylladb/alternator/detail/owned.h>

namespace scylladb::alternator {

namespace detail {
struct DiscoveryConfig;
struct ConfigAccess;
} // namespace detail

class DiscoveryConfigBuilder;

// Immutable, validated node discovery settings; cheap to copy.
class DiscoveryConfig {
public:
    // Discovers nodes through /localnodes every second while active and every
    // minute while idle, with a 1 second timeout.
    static DiscoveryConfig enabled();
    // Route every request to the single seed host: no /localnodes requests, no
    // background refreshes and no node health tracking. AlternatorBuilder then
    // rejects several seed hosts, key-route affinity and an enabled node health
    // configuration set with node_health().
    static DiscoveryConfig disabled();
    static DiscoveryConfigBuilder builder();
    // A builder starting from this value; from the defaults for a disabled one.
    [[nodiscard]] DiscoveryConfigBuilder to_builder() const;

    [[nodiscard]] bool is_enabled() const;
    // Unset on a disabled value.
    [[nodiscard]] std::optional<std::chrono::milliseconds> active_interval() const;
    [[nodiscard]] std::optional<std::chrono::milliseconds> idle_interval() const;
    [[nodiscard]] std::optional<std::chrono::milliseconds> timeout() const;
    // False on a disabled value, which opens no /localnodes connections.
    [[nodiscard]] bool reuse_connections() const;

    friend bool operator==(const DiscoveryConfig& lhs, const DiscoveryConfig& rhs);
    friend bool operator!=(const DiscoveryConfig& lhs, const DiscoveryConfig& rhs) { return !(lhs == rhs); }

private:
    friend class DiscoveryConfigBuilder;
    friend struct detail::ConfigAccess;
    explicit DiscoveryConfig(std::shared_ptr<const detail::DiscoveryConfig> settings);
    std::shared_ptr<const detail::DiscoveryConfig> settings_;
};

std::ostream& operator<<(std::ostream& out, const DiscoveryConfig& config);

// Builds an enabled DiscoveryConfig; use DiscoveryConfig::disabled() to turn discovery off.
class DiscoveryConfigBuilder {
public:
    DiscoveryConfigBuilder(const DiscoveryConfigBuilder& other);
    DiscoveryConfigBuilder(DiscoveryConfigBuilder&& other);
    DiscoveryConfigBuilder& operator=(const DiscoveryConfigBuilder& other);
    DiscoveryConfigBuilder& operator=(DiscoveryConfigBuilder&& other);
    ~DiscoveryConfigBuilder();

    // Refresh period while requests are being sent. Default 1 second.
    DiscoveryConfigBuilder& active_interval(std::chrono::milliseconds value);
    // Refresh period once no request was sent for this long. Default 1 minute;
    // must not be shorter than active_interval.
    DiscoveryConfigBuilder& idle_interval(std::chrono::milliseconds value);
    // Timeout for each /localnodes request and partition key lookup. Default 1 second.
    DiscoveryConfigBuilder& timeout(std::chrono::milliseconds value);
    // Keep /localnodes connections open between refreshes. Default true.
    DiscoveryConfigBuilder& reuse_connections(bool value);
    // Rejects non-positive intervals, an idle_interval shorter than
    // active_interval and a non-positive timeout.
    [[nodiscard]] DiscoveryConfig build() const;

private:
    friend class DiscoveryConfig;
    explicit DiscoveryConfigBuilder(detail::DiscoveryConfig settings);
    detail::Owned<detail::DiscoveryConfig> settings_;
};

} // namespace scylladb::alternator
