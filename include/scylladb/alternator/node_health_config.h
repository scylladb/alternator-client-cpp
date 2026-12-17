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
#include <memory>
#include <optional>

#include <scylladb/alternator/config_error.h>
#include <scylladb/alternator/detail/owned.h>

namespace scylladb::alternator {

namespace detail {
struct NodeHealthConfig;
struct ConfigAccess;
} // namespace detail

class NodeHealthConfigBuilder;

// Immutable, validated node health tracking settings; cheap to copy.
class NodeHealthConfig {
public:
    // Tracks node health with the default thresholds.
    static NodeHealthConfig enabled();
    static NodeHealthConfig disabled();
    static NodeHealthConfigBuilder builder();
    // A builder starting from this value; from the defaults for a disabled one.
    [[nodiscard]] NodeHealthConfigBuilder to_builder() const;

    [[nodiscard]] bool is_enabled() const;
    // The remaining getters return unset on a disabled value.
    // Consecutive HTTP 5xx responses that mark a node down.
    [[nodiscard]] std::optional<std::uint32_t> consecutive_server_error_threshold() const;
    // Consecutive non-5xx responses that promote a quarantined node to active.
    [[nodiscard]] std::optional<std::uint32_t> quarantine_success_threshold() const;
    // Period of background GET /localnodes probes of down nodes; also unset
    // when background probing is off.
    [[nodiscard]] std::optional<std::chrono::milliseconds> down_node_probe_period() const;
    // A quarantined node joins routing once every this many attempts.
    [[nodiscard]] std::optional<std::uint32_t> quarantine_traffic_interval() const;

    friend bool operator==(const NodeHealthConfig& lhs, const NodeHealthConfig& rhs);
    friend bool operator!=(const NodeHealthConfig& lhs, const NodeHealthConfig& rhs) { return !(lhs == rhs); }

private:
    friend class NodeHealthConfigBuilder;
    friend struct detail::ConfigAccess;
    explicit NodeHealthConfig(std::shared_ptr<const detail::NodeHealthConfig> settings);
    std::shared_ptr<const detail::NodeHealthConfig> settings_;
};

std::ostream& operator<<(std::ostream& out, const NodeHealthConfig& config);

// Builds an enabled NodeHealthConfig; use NodeHealthConfig::disabled() to turn tracking off.
class NodeHealthConfigBuilder {
public:
    NodeHealthConfigBuilder(const NodeHealthConfigBuilder& other);
    NodeHealthConfigBuilder(NodeHealthConfigBuilder&& other);
    NodeHealthConfigBuilder& operator=(const NodeHealthConfigBuilder& other);
    NodeHealthConfigBuilder& operator=(NodeHealthConfigBuilder&& other);
    ~NodeHealthConfigBuilder();

    // Default 3.
    NodeHealthConfigBuilder& consecutive_server_error_threshold(std::uint32_t value);
    // Default 3.
    NodeHealthConfigBuilder& quarantine_success_threshold(std::uint32_t value);
    // Default 30 seconds; std::nullopt turns background probing off.
    NodeHealthConfigBuilder& down_node_probe_period(std::optional<std::chrono::milliseconds> value);
    // Default 10; 1 routes to a quarantined node on every attempt.
    NodeHealthConfigBuilder& quarantine_traffic_interval(std::uint32_t value);
    // Rejects zero thresholds, a zero traffic interval and a non-positive
    // probe period.
    [[nodiscard]] NodeHealthConfig build() const;

private:
    friend class NodeHealthConfig;
    explicit NodeHealthConfigBuilder(detail::NodeHealthConfig settings);
    detail::Owned<detail::NodeHealthConfig> settings_;
};

} // namespace scylladb::alternator
