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
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <scylladb/alternator/node_health_config.h>
#include <scylladb/alternator/uri.h>

namespace scylladb::alternator {

enum class NodeHealthObservation {
    Success,
    ServerError,
    ConnectionFailure,
};

enum class NodeHealthState {
    Active,
    Quarantined,
    Down,
};

struct NodeHealthStatus {
    NodeHealthState state = NodeHealthState::Active;
    std::uint32_t consecutive_server_errors = 0;
    std::uint32_t consecutive_successes = 0;
    std::chrono::steady_clock::time_point updated{};
};

class NodeHealthStore {
public:
    using DownProbe = std::function<NodeHealthObservation(const Url&, const NodeHealthStatus&)>;

    // A disabled config tracks nothing: every node stays active.
    NodeHealthStore(NodeHealthConfig config, std::vector<Url> initial_nodes);

    [[nodiscard]] std::vector<Url> active_nodes() const;
    [[nodiscard]] std::vector<Url> quarantined_nodes() const;
    [[nodiscard]] std::vector<Url> down_nodes() const;
    [[nodiscard]] std::optional<NodeHealthStatus> node_status(const Url& node) const;

    void add_node(const Url& node);
    void remove_node(const Url& node);
    void report_node_result(const Url& node, NodeHealthObservation observation);
    // Reset server errors after discovery contact without advancing routing recovery.
    void report_discovery_success(const Url& node);
    std::vector<Url> probe_down_nodes(const DownProbe& probe);
    std::vector<Url> probe_down_candidates(const DownProbe& probe, const std::vector<Url>& candidates);

private:
    [[nodiscard]] std::vector<Url> nodes_by_state(NodeHealthState state) const;

    std::shared_ptr<const detail::NodeHealthConfig> config_;
    mutable std::mutex mutex_;
    std::map<Url, NodeHealthStatus> statuses_;
};

} // namespace scylladb::alternator
