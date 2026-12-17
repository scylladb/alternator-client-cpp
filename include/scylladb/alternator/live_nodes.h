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

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <scylladb/alternator/http_client.h>
#include <scylladb/alternator/node_health.h>
#include <scylladb/alternator/query_plan.h>

namespace scylladb::alternator {

class AlternatorLiveNodes;

namespace detail {
struct Config;
struct LiveNodesAccess;
} // namespace detail

class AlternatorLiveNodes final : public NodesSource {
public:
    // Discovers nodes from config.seed_hosts(). Nothing runs in the background
    // until start(); without it, refresh with update_live_nodes().
    explicit AlternatorLiveNodes(const AlternatorConfig& config,
                                 std::shared_ptr<HttpClient> http_client = nullptr);
    ~AlternatorLiveNodes();

    AlternatorLiveNodes(const AlternatorLiveNodes&) = delete;
    AlternatorLiveNodes& operator=(const AlternatorLiveNodes&) = delete;

    [[nodiscard]] Url next_node();
    [[nodiscard]] std::vector<Url> live_nodes() const;
    [[nodiscard]] std::vector<Url> known_affinity_nodes() const;
    [[nodiscard]] std::vector<Url> active_nodes() const override;
    [[nodiscard]] std::vector<Url> active_key_route_affinity_nodes() const override;
    [[nodiscard]] std::vector<Url> query_plan_nodes() const override;
    [[nodiscard]] std::vector<Url> query_plan_nodes_for_hash(std::int64_t hash) const override;
    [[nodiscard]] std::vector<Url> quarantined_nodes() const;
    [[nodiscard]] std::vector<Url> down_nodes() const override;

    // Manual and background refreshes execute serially through reconciliation.
    void update_live_nodes();
    void start();
    // Waits for the background thread, including a refresh queued behind a manual
    // refresh. In-flight discovery is not cancelled by stop().
    void stop();

    void report_node_result(const Url& node, NodeHealthObservation observation);
    std::vector<Url> probe_down_nodes();

    void check_if_rack_and_datacenter_set_correctly();
    [[nodiscard]] bool check_if_rack_datacenter_feature_is_supported();

private:
    friend struct detail::LiveNodesAccess;
    AlternatorLiveNodes(std::vector<std::string> initial_nodes, detail::Config config,
                        std::shared_ptr<HttpClient> http_client);

    using ScopeOperation = std::pair<std::string, bool>;
    struct ScopeOccurrence {
        detail::RoutingScopePtr original;
        detail::RoutingScopePtr affinity;
        std::optional<ScopeOperation> operation;
        bool fallback_resolved;
    };
    struct DiscoveryOutcome {
        std::vector<Url> nodes;
        std::exception_ptr error;
    };
    struct DiscoveryResults {
        // Only the proven common prefix of ordinary and canonical occurrences.
        std::vector<std::vector<Url>> ordinary_nodes;
        // Unknown custom paths become canonical only after ordinary rack discovery.
        std::vector<detail::RoutingScopePtr> ordinary_scopes;
        std::map<ScopeOperation, DiscoveryOutcome> operations;
        std::map<std::pair<Url, bool>, DiscoveryOutcome> endpoints;
    };

    void append_affinity_scopes(detail::RoutingScopePtr scope);
    void resolve_affinity_fallback(std::size_t index, detail::RoutingScopePtr fallback);
    [[nodiscard]] std::vector<Url> fetch_live_nodes(DiscoveryResults& results);
    [[nodiscard]] std::vector<Url> affinity_nodes_for_scope(std::size_t index, DiscoveryResults& results);
    [[nodiscard]] std::vector<Url> nodes_for_scope(const detail::RoutingScope& scope,
                                                  DiscoveryResults* results = nullptr,
                                                  bool reuse_endpoints = false);
    [[nodiscard]] std::vector<Url> discovery_nodes_for_scope(bool cluster_scope) const;
    [[nodiscard]] std::vector<Url> read_discovery_endpoint(const Url& endpoint, DiscoveryResults& results,
                                                       bool cluster_scope, bool reuse, bool& reused);
    [[nodiscard]] std::vector<Url> nodes_from_endpoint(const Url& endpoint) const;
    [[nodiscard]] std::vector<Url> quarantined_key_route_affinity_nodes() const;
    [[nodiscard]] std::vector<Url> quarantined_ordinary_nodes() const;
    std::vector<Url> probe_down_candidates(const std::vector<Url>& candidates);
    [[nodiscard]] Url next_known_node();
    [[nodiscard]] bool should_try_quarantined_node(bool active_nodes_empty,
                                                const std::vector<Url>& quarantined_nodes) const;
    [[nodiscard]] Url next_quarantined_node(const std::vector<Url>& quarantined_nodes) const;
    [[nodiscard]] Url sticky_quarantined_node_for_hash(std::int64_t hash, const std::vector<Url>& active_nodes) const;
    void remove_quarantine_hash_assignments_for_node(const Url& node);
    void mark_activity();
    [[nodiscard]] std::chrono::milliseconds refresh_interval_for_now(std::chrono::steady_clock::time_point now) const;
    void schedule_next_refresh(std::chrono::steady_clock::time_point now);
    void background_loop();

    std::unique_ptr<detail::Config> config_;
    std::vector<ScopeOccurrence> affinity_scopes_;
    bool affinity_has_rack_ = false;
    std::shared_ptr<HttpClient> http_client_;
    std::vector<Url> initial_nodes_;

    std::mutex refresh_mutex_;
    mutable std::mutex mutex_;
    std::vector<Url> live_nodes_;
    std::vector<Url> known_affinity_nodes_;
    bool has_affinity_snapshot_ = false;
    mutable std::map<std::int64_t, Url> quarantine_by_hash_;
    std::unique_ptr<NodeHealthStore> health_store_;
    std::atomic<std::uint64_t> next_node_index_{0};
    mutable std::atomic<std::uint64_t> quarantine_plan_index_{0};
    mutable std::atomic<std::uint64_t> quarantine_node_index_{0};
    std::chrono::steady_clock::time_point next_update_;
    std::chrono::steady_clock::time_point last_activity_;

    std::mutex background_mutex_;
    std::condition_variable background_cv_;
    bool background_started_ = false;
    bool stopping_ = false;
    std::thread background_thread_;
};

} // namespace scylladb::alternator
