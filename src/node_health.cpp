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

#include <scylladb/alternator/node_health.h>
#include <scylladb/alternator/detail/config.h>

#include <algorithm>
#include <utility>

namespace scylladb::alternator {

NodeHealthStore::NodeHealthStore(NodeHealthConfig config, std::vector<Url> initial_nodes)
    : config_(detail::ConfigAccess::settings_ptr(config)) {
    for (const auto& node : initial_nodes) {
        add_node(node);
    }
}

std::vector<Url> NodeHealthStore::active_nodes() const {
    if (config_->disabled) {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<Url> nodes;
        nodes.reserve(statuses_.size());
        for (const auto& [node, _] : statuses_) {
            nodes.push_back(node);
        }
        std::sort(nodes.begin(), nodes.end());
        return nodes;
    }
    return nodes_by_state(NodeHealthState::Active);
}

std::vector<Url> NodeHealthStore::quarantined_nodes() const {
    if (config_->disabled) {
        return {};
    }
    return nodes_by_state(NodeHealthState::Quarantined);
}

std::vector<Url> NodeHealthStore::down_nodes() const {
    if (config_->disabled) {
        return {};
    }
    return nodes_by_state(NodeHealthState::Down);
}

std::optional<NodeHealthStatus> NodeHealthStore::node_status(const Url& node) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = statuses_.find(node);
    if (it == statuses_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void NodeHealthStore::add_node(const Url& node) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (statuses_.find(node) != statuses_.end()) {
        return;
    }
    statuses_.emplace(node, NodeHealthStatus{
        NodeHealthState::Active,
        0,
        config_->quarantine_success_threshold,
        std::chrono::steady_clock::now()});
}

void NodeHealthStore::remove_node(const Url& node) {
    std::lock_guard<std::mutex> lock(mutex_);
    statuses_.erase(node);
}

void NodeHealthStore::report_node_result(const Url& node, NodeHealthObservation observation) {
    if (config_->disabled) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = statuses_.find(node);
    if (it == statuses_.end()) {
        return;
    }

    switch (observation) {
    case NodeHealthObservation::Success:
        it->second.consecutive_server_errors = 0;
        if (it->second.state == NodeHealthState::Down) {
            it->second.state = NodeHealthState::Quarantined;
            it->second.consecutive_successes = 1;
        } else if (it->second.state == NodeHealthState::Quarantined) {
            ++it->second.consecutive_successes;
            if (it->second.consecutive_successes >= config_->quarantine_success_threshold) {
                it->second.state = NodeHealthState::Active;
                it->second.consecutive_successes = config_->quarantine_success_threshold;
            }
        } else {
            it->second.consecutive_successes = config_->quarantine_success_threshold;
        }
        break;
    case NodeHealthObservation::ServerError:
        ++it->second.consecutive_server_errors;
        it->second.consecutive_successes = 0;
        if (it->second.consecutive_server_errors >= config_->consecutive_server_error_threshold) {
            it->second.state = NodeHealthState::Down;
        }
        break;
    case NodeHealthObservation::ConnectionFailure:
        it->second.state = NodeHealthState::Down;
        it->second.consecutive_server_errors = config_->consecutive_server_error_threshold;
        it->second.consecutive_successes = 0;
        break;
    }
    it->second.updated = std::chrono::steady_clock::now();
}

void NodeHealthStore::report_discovery_success(const Url& node) {
    if (config_->disabled) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = statuses_.find(node);
    if (it != statuses_.end()) {
        it->second.consecutive_server_errors = 0;
        it->second.updated = std::chrono::steady_clock::now();
    }
}

std::vector<Url> NodeHealthStore::probe_down_nodes(const DownProbe& probe) {
    return probe_down_candidates(probe, down_nodes());
}

std::vector<Url> NodeHealthStore::probe_down_candidates(const DownProbe& probe, const std::vector<Url>& candidates) {
    if (config_->disabled || !probe) {
        return {};
    }

    std::vector<Url> responsive;
    for (const auto& node : candidates) {
        auto status = node_status(node);
        if (!status) {
            continue;
        }
        const auto observation = probe(node, *status);
        report_node_result(node, observation);
        if (observation == NodeHealthObservation::Success) {
            responsive.push_back(node);
        }
    }
    return responsive;
}

std::vector<Url> NodeHealthStore::nodes_by_state(NodeHealthState state) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Url> nodes;
    for (const auto& [node, status] : statuses_) {
        if (status.state == state) {
            nodes.push_back(node);
        }
    }
    std::sort(nodes.begin(), nodes.end());
    return nodes;
}

} // namespace scylladb::alternator
