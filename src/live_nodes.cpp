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

#include <scylladb/alternator/live_nodes.h>

#include <algorithm>
#include <cctype>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <utility>

namespace scylladb::alternator {
namespace {

class HttpStatusError final : public std::runtime_error {
public:
    HttpStatusError(const Url& endpoint, long status_code)
        : std::runtime_error("non-200 response from " + endpoint.ToString())
        , status_code(status_code) {}

    long status_code = 0;
};

class InvalidHttpResponseError final : public std::runtime_error {
public:
    explicit InvalidHttpResponseError(const std::string& message)
        : std::runtime_error(message) {}
};

std::vector<std::string> ParseJsonStringArray(const std::string& body) {
    std::vector<std::string> out;
    std::size_t pos = 0;

    auto skip_ws = [&] {
        while (pos < body.size() && std::isspace(static_cast<unsigned char>(body[pos])) != 0) {
            ++pos;
        }
    };

    auto expect = [&](char ch) {
        skip_ws();
        if (pos >= body.size() || body[pos] != ch) {
            throw std::runtime_error("invalid /localnodes JSON response");
        }
        ++pos;
    };

    expect('[');
    skip_ws();
    if (pos < body.size() && body[pos] == ']') {
        ++pos;
        skip_ws();
        if (pos != body.size()) {
            throw std::runtime_error("invalid trailing data in /localnodes JSON response");
        }
        return out;
    }

    while (true) {
        expect('"');
        std::string value;
        while (pos < body.size()) {
            const char ch = body[pos++];
            if (ch == '"') {
                break;
            }
            if (ch != '\\') {
                value.push_back(ch);
                continue;
            }
            if (pos >= body.size()) {
                throw std::runtime_error("invalid escape in /localnodes JSON response");
            }
            const char escaped = body[pos++];
            switch (escaped) {
            case '"':
            case '\\':
            case '/':
                value.push_back(escaped);
                break;
            case 'b':
                value.push_back('\b');
                break;
            case 'f':
                value.push_back('\f');
                break;
            case 'n':
                value.push_back('\n');
                break;
            case 'r':
                value.push_back('\r');
                break;
            case 't':
                value.push_back('\t');
                break;
            default:
                throw std::runtime_error("unsupported escape in /localnodes JSON response");
            }
        }
        out.push_back(std::move(value));

        skip_ws();
        if (pos >= body.size()) {
            throw std::runtime_error("unterminated /localnodes JSON response");
        }
        if (body[pos] == ']') {
            ++pos;
            break;
        }
        expect(',');
    }

    skip_ws();
    if (pos != body.size()) {
        throw std::runtime_error("invalid trailing data in /localnodes JSON response");
    }
    return out;
}

std::vector<Url> ToUrls(const std::vector<std::string>& nodes, const detail::Config& config) {
    std::vector<Url> urls;
    urls.reserve(nodes.size());
    for (const auto& node : nodes) {
        urls.emplace_back(config.scheme, node, config.port);
    }
    return SortAndDedupeNodes(std::move(urls));
}

void AppendUniqueNodes(std::vector<Url>& out, std::vector<Url> nodes) {
    for (auto& node : nodes) {
        if (!node.Empty() && std::find(out.begin(), out.end(), node) == out.end()) {
            out.push_back(std::move(node));
        }
    }
}

std::vector<Url> KeepNodesPresentIn(std::vector<Url> nodes, const std::vector<Url>& allowed_nodes) {
    // Health-store and membership snapshots are both sorted and unique.
    std::vector<Url> present;
    std::set_intersection(nodes.begin(), nodes.end(), allowed_nodes.begin(), allowed_nodes.end(),
                          std::back_inserter(present));
    return present;
}

std::vector<Url> MergeNodes(std::vector<Url> first, std::vector<Url> second) {
    AppendUniqueNodes(first, std::move(second));
    return SortAndDedupeNodes(std::move(first));
}

std::pair<std::string, bool> DiscoveryOperation(const detail::RoutingScope& scope) {
    const bool cluster_scope = scope.IsCluster();
    return {scope.LocalNodesQuery(), cluster_scope};
}

bool QuarantinedNodeIsFirstForHash(const Url& node,
                                   const std::vector<Url>& active_nodes,
                                   std::int64_t hash) {
    auto candidate_nodes = active_nodes;
    candidate_nodes.push_back(node);
    return FirstNodeWithSeed(std::move(candidate_nodes), hash) == node;
}

} // namespace

AlternatorLiveNodes::AlternatorLiveNodes(const AlternatorConfig& config, std::shared_ptr<HttpClient> http_client)
    : AlternatorLiveNodes(config.seed_hosts(), config.discovery_settings(), std::move(http_client)) {}

AlternatorLiveNodes::AlternatorLiveNodes(std::vector<std::string> initial_nodes,
                                         detail::Config config,
                                         std::shared_ptr<HttpClient> http_client)
    : config_(std::move(config))
    , http_client_(std::move(http_client))
    , health_store_(nullptr) {
    detail::ValidateConfig(config_);
    if (initial_nodes.empty()) {
        throw std::invalid_argument("initial_nodes cannot be empty");
    }
    if (config_.without_discovery) {
        initial_nodes.resize(1);
        config_.node_health.disabled = true;
        config_.key_route_affinity.mode = KeyRouteAffinityType::None;
    }
    if (config_.key_route_affinity.mode != KeyRouteAffinityType::None) {
        AppendAffinityScopes(config_.routing_scope);
    }
    if (!http_client_) {
        http_client_ = NewDefaultHttpClient(config_);
    }

    for (const auto& node : initial_nodes) {
        initial_nodes_.emplace_back(config_.scheme, node, config_.port);
    }
    initial_nodes_ = SortAndDedupeNodes(std::move(initial_nodes_));
    live_nodes_ = initial_nodes_;
    known_affinity_nodes_ = initial_nodes_;
    health_store_ = std::make_unique<NodeHealthStore>(config_.node_health, initial_nodes_);
    const auto now = std::chrono::steady_clock::now();
    last_activity_ = std::chrono::steady_clock::time_point::min();
    if (config_.idle_nodes_list_update_period > std::chrono::milliseconds::zero()) {
        next_update_ = now + config_.idle_nodes_list_update_period;
    } else {
        next_update_ = std::chrono::steady_clock::time_point::max();
    }
}

void AlternatorLiveNodes::AppendAffinityScopes(detail::RoutingScopePtr scope) {
    for (; scope; scope = scope->Fallback()) {
        auto affinity_scope = scope;
        if (const auto* rack = dynamic_cast<const detail::RackScope*>(scope.get())) {
            affinity_scope = detail::NewDCScope(rack->Datacenter());
            affinity_has_rack_ = true;
        }
        const bool fixed_scope = dynamic_cast<const detail::DatacenterScope*>(affinity_scope.get()) != nullptr ||
            dynamic_cast<const detail::ClusterScope*>(affinity_scope.get()) != nullptr;
        std::optional<ScopeOperation> operation;
        if (fixed_scope) {
            operation = DiscoveryOperation(*affinity_scope);
        }
        affinity_scopes_.push_back({scope, std::move(affinity_scope), std::move(operation), fixed_scope});
        if (!fixed_scope) {
            // Do not evaluate an opaque query or fallback until discovery needs it.
            return;
        }
    }
}

void AlternatorLiveNodes::ResolveAffinityFallback(std::size_t index, detail::RoutingScopePtr fallback) {
    AppendAffinityScopes(std::move(fallback));
    affinity_scopes_[index].fallback_resolved = true;
}

AlternatorLiveNodes::~AlternatorLiveNodes() {
    Stop();
}

Url AlternatorLiveNodes::NextNode() {
    if (config_.without_discovery) { return initial_nodes_.front(); }
    MarkActivity();

    auto candidates = GetActiveNodes();
    if (candidates.empty()) {
        std::vector<Url> down_nodes;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            down_nodes = KeepNodesPresentIn(health_store_->GetDownNodes(),
                live_nodes_.empty() ? initial_nodes_ : live_nodes_);
        }
        ProbeDownCandidates(down_nodes);
        candidates = GetActiveNodes();
    }

    const auto quarantined_nodes = GetQuarantinedOrdinaryNodes();
    if (ShouldTryQuarantinedNode(candidates.empty(), quarantined_nodes)) {
        auto quarantined = NextQuarantinedNode(quarantined_nodes);
        if (!quarantined.Empty()) {
            return quarantined;
        }
    }

    if (candidates.empty()) {
        return {};
    }

    const auto idx = next_node_index_.fetch_add(1, std::memory_order_relaxed) % candidates.size();
    return candidates[idx];
}

std::vector<Url> AlternatorLiveNodes::GetNodes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (live_nodes_.empty()) {
        return initial_nodes_;
    }
    return live_nodes_;
}

std::vector<Url> AlternatorLiveNodes::GetActiveNodes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return KeepNodesPresentIn(health_store_->GetActiveNodes(),
        live_nodes_.empty() ? initial_nodes_ : live_nodes_);
}

std::vector<Url> AlternatorLiveNodes::GetActiveKeyRouteAffinityNodes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return KeepNodesPresentIn(health_store_->GetActiveNodes(),
        known_affinity_nodes_.empty() ? initial_nodes_ : known_affinity_nodes_);
}

std::vector<Url> AlternatorLiveNodes::GetQueryPlanNodes() const {
    auto candidates = GetActiveNodes();
    const auto quarantined_nodes = GetQuarantinedOrdinaryNodes();
    if (ShouldTryQuarantinedNode(candidates.empty(), quarantined_nodes)) {
        auto quarantined = NextQuarantinedNode(quarantined_nodes);
        if (!quarantined.Empty()) {
            candidates.push_back(std::move(quarantined));
        }
    }
    return SortAndDedupeNodes(std::move(candidates));
}

std::vector<Url> AlternatorLiveNodes::GetQueryPlanNodesForHash(std::int64_t hash) const {
    std::vector<Url> candidates;
    auto active_nodes = SortAndDedupeNodes(GetActiveKeyRouteAffinityNodes());
    auto quarantined = StickyQuarantinedNodeForHash(hash, active_nodes);
    if (!quarantined.Empty()) {
        candidates.push_back(std::move(quarantined));
    }
    AppendUniqueNodes(candidates, std::move(active_nodes));
    return candidates;
}

std::vector<Url> AlternatorLiveNodes::GetQuarantinedNodes() const {
    return health_store_->GetQuarantinedNodes();
}

std::vector<Url> AlternatorLiveNodes::GetDownNodes() const {
    return health_store_->GetDownNodes();
}

void AlternatorLiveNodes::UpdateLiveNodes() {
    if (config_.without_discovery) { return; }
    std::lock_guard<std::mutex> refresh_lock(refresh_mutex_);

    DiscoveryResults results;
    auto new_nodes = FetchLiveNodes(results);
    if (new_nodes.empty()) {
        ProbeDownNodes();
        return;
    }

    if (!affinity_has_rack_ && std::any_of(results.ordinary_scopes.begin(), results.ordinary_scopes.end(),
            [](const auto& scope) { return dynamic_cast<const detail::RackScope*>(scope.get()) != nullptr; })) {
        for (std::size_t i = 0; i + 1 < results.ordinary_scopes.size(); ++i) {
            if (!affinity_scopes_[i].fallback_resolved) {
                ResolveAffinityFallback(i, results.ordinary_scopes[i + 1]);
            }
        }
    }

    new_nodes = SortAndDedupeNodes(std::move(new_nodes));
    auto new_known_affinity_nodes = new_nodes;
    if (affinity_has_rack_) {
        if (has_affinity_snapshot_) {
            new_known_affinity_nodes = GetKnownAffinityNodes();
        }
        for (std::size_t i = 0; i < affinity_scopes_.size(); ++i) {
            const auto scope = affinity_scopes_[i].original;
            try {
                auto affinity_nodes = GetAffinityNodesForScope(i, results);
                if (!affinity_nodes.empty()) {
                    new_known_affinity_nodes = std::move(affinity_nodes);
                    has_affinity_snapshot_ = true;
                    break;
                }
            } catch (...) {
                // Keep an established affinity snapshot, or current ordinary nodes before one exists,
                // and continue through explicit fallbacks.
            }
            if (!affinity_scopes_[i].fallback_resolved) {
                try {
                    ResolveAffinityFallback(i, scope->Fallback());
                } catch (...) {
                    // Leave the unresolved occurrence available for the next refresh.
                    break;
                }
            }
        }
    }
    new_known_affinity_nodes = SortAndDedupeNodes(std::move(new_known_affinity_nodes));

    std::vector<Url> old_nodes;
    std::vector<Url> old_known_affinity_nodes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old_nodes = live_nodes_;
        old_known_affinity_nodes = known_affinity_nodes_;
    }

    const auto old_all_nodes = MergeNodes(old_nodes, old_known_affinity_nodes);
    const auto new_all_nodes = MergeNodes(new_nodes, new_known_affinity_nodes);
    std::vector<Url> removed_known_affinity_nodes;
    for (const auto& node : old_known_affinity_nodes) {
        if (std::find(new_known_affinity_nodes.begin(), new_known_affinity_nodes.end(), node) ==
            new_known_affinity_nodes.end()) {
            removed_known_affinity_nodes.push_back(node);
        }
    }
    for (const auto& node : new_all_nodes) {
        health_store_->AddNode(node);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        live_nodes_ = std::move(new_nodes);
        known_affinity_nodes_ = std::move(new_known_affinity_nodes);
    }
    for (const auto& node : old_all_nodes) {
        if (std::find(new_all_nodes.begin(), new_all_nodes.end(), node) == new_all_nodes.end()) {
            health_store_->RemoveNode(node);
        }
    }
    for (const auto& node : removed_known_affinity_nodes) {
        RemoveQuarantineHashAssignmentsForNode(node);
    }

    ProbeDownNodes();
}

void AlternatorLiveNodes::Start() {
    if (config_.without_discovery) { return; }
    std::lock_guard<std::mutex> lock(background_mutex_);
    if (background_started_) {
        return;
    }
    stopping_ = false;
    background_started_ = true;
    background_thread_ = std::thread(&AlternatorLiveNodes::BackgroundLoop, this);
}

void AlternatorLiveNodes::Stop() {
    {
        std::lock_guard<std::mutex> lock(background_mutex_);
        if (!background_started_) {
            return;
        }
        stopping_ = true;
    }
    background_cv_.notify_all();
    if (background_thread_.joinable()) {
        background_thread_.join();
    }
    std::lock_guard<std::mutex> lock(background_mutex_);
    background_started_ = false;
    stopping_ = false;
}

void AlternatorLiveNodes::ReportNodeResult(const Url& node, NodeHealthObservation observation) {
    MarkActivity();
    health_store_->ReportNodeResult(node, observation);
    auto status = health_store_->GetNodeStatus(node);
    if (!status || status->state != NodeHealthState::Quarantined) {
        RemoveQuarantineHashAssignmentsForNode(node);
    }
}

std::vector<Url> AlternatorLiveNodes::ProbeDownNodes() {
    return ProbeDownCandidates(health_store_->GetDownNodes());
}

std::vector<Url> AlternatorLiveNodes::ProbeDownCandidates(const std::vector<Url>& candidates) {
    return health_store_->ProbeDownCandidates([this](const Url& node, const NodeHealthStatus&) {
        try {
            const auto resp = http_client_->Get(node.WithPathAndQuery("/localnodes"));
            return resp.status_code >= 500 ? NodeHealthObservation::ServerError : NodeHealthObservation::Success;
        } catch (...) {
            return NodeHealthObservation::ConnectionFailure;
        }
    }, candidates);
}

void AlternatorLiveNodes::CheckIfRackAndDatacenterSetCorrectly() {
    auto scope = config_.routing_scope;
    std::vector<std::string> misses;
    while (scope) {
        if (scope->IsCluster()) {
            return;
        }
        auto nodes = GetNodesForScope(*scope);
        if (!nodes.empty()) {
            return;
        }
        misses.push_back(scope->ToString());
        scope = scope->Fallback();
    }

    if (!misses.empty()) {
        std::string message = "routing scope has no nodes:";
        for (const auto& miss : misses) {
            message += " " + miss;
        }
        throw std::runtime_error(message);
    }
}

bool AlternatorLiveNodes::CheckIfRackDatacenterFeatureIsSupported() {
    const auto node = NextKnownNode();
    if (node.Empty()) {
        throw std::runtime_error("no known nodes are available");
    }

    const auto base_uri = node.WithPathAndQuery("/localnodes");
    const auto fake_rack_uri = node.WithPathAndQuery("/localnodes", "rack=fakeRack");

    auto hosts_with_fake_rack = GetNodesFromEndpoint(fake_rack_uri);
    auto hosts_without_rack = GetNodesFromEndpoint(base_uri);
    if (hosts_without_rack.empty()) {
        throw std::runtime_error("host returned empty /localnodes list");
    }
    return hosts_with_fake_rack.size() != hosts_without_rack.size();
}

const detail::Config& AlternatorLiveNodes::GetConfig() const {
    return config_;
}

std::vector<Url> AlternatorLiveNodes::FetchLiveNodes(DiscoveryResults& results) {
    auto scope = config_.routing_scope;
    std::size_t occurrence = 0;
    bool associated = !affinity_scopes_.empty();
    const bool capture_unknown_path = associated && !affinity_has_rack_;
    while (scope) {
        auto nodes = GetNodesForScope(*scope, affinity_scopes_.empty() ? nullptr : &results);
        if (capture_unknown_path) {
            results.ordinary_scopes.push_back(scope);
        }
        if (associated) {
            results.ordinary_nodes.push_back(nodes);
        }
        if (!nodes.empty()) {
            return nodes;
        }
        auto fallback = scope->Fallback();
        if (associated && !capture_unknown_path) {
            if (!affinity_scopes_[occurrence].fallback_resolved) {
                ResolveAffinityFallback(occurrence, fallback);
            } else {
                const auto captured = occurrence + 1 < affinity_scopes_.size()
                    ? affinity_scopes_[occurrence + 1].original : nullptr;
                // A different opaque edge does not replace a captured derived link.
                associated = captured == fallback;
            }
            ++occurrence;
        }
        scope = std::move(fallback);
    }
    return {};
}

std::vector<Url> AlternatorLiveNodes::GetAffinityNodesForScope(std::size_t index, DiscoveryResults& results) {
    const auto& occurrence = affinity_scopes_[index];
    const auto& scope = occurrence.affinity;
    if (occurrence.operation) {
        const auto existing = results.operations.find(*occurrence.operation);
        if (existing != results.operations.end()) {
            if (existing->second.error) {
                std::rethrow_exception(existing->second.error);
            }
            return existing->second.nodes;
        }
    }
    if (occurrence.original == scope && index < results.ordinary_nodes.size()) {
        return results.ordinary_nodes[index];
    }
    return GetNodesForScope(*scope, &results, true);
}

std::vector<Url> AlternatorLiveNodes::GetNodesForScope(const detail::RoutingScope& scope,
                                                   DiscoveryResults* results,
                                                   bool reuse_endpoints) {
    const bool cluster_scope = scope.IsCluster();
    const bool cluster_seeds = scope.IsCluster();
    QueryPlan plan(GetDiscoveryNodesForScope(cluster_seeds));
    std::vector<Url> discovered;
    std::exception_ptr last_error;
    std::optional<std::string> query;
    bool uniform_query = true;
    const auto remember = [&](const std::vector<Url>& nodes, std::exception_ptr error = {}) {
        if (results != nullptr && query && uniform_query && cluster_scope == cluster_seeds) {
            results->operations.try_emplace(ScopeOperation{*query, cluster_scope}, DiscoveryOutcome{nodes, error});
        }
    };

    for (Url node = plan.Next(); !node.Empty(); node = plan.Next()) {
        auto endpoint = node.WithPathAndQuery("/localnodes", scope.LocalNodesQuery());
        if (query) {
            uniform_query = uniform_query && *query == endpoint.query;
        } else {
            query = endpoint.query;
        }
        bool reused = false;
        try {
            auto nodes = results != nullptr
                ? ReadDiscoveryEndpoint(endpoint, *results, cluster_scope, reuse_endpoints, reused)
                : GetNodesFromEndpoint(endpoint);
            if (cluster_scope && !reused) {
                health_store_->ReportDiscoverySuccess(node);
            }
            if (nodes.empty()) {
                continue;
            }
            if (!cluster_scope) {
                remember(nodes);
                return nodes;
            }
            discovered.insert(discovered.end(), nodes.begin(), nodes.end());
        } catch (const HttpStatusError& error) {
            if (!reused) {
                if (cluster_scope && error.status_code < 500) {
                    health_store_->ReportDiscoverySuccess(node);
                } else {
                    ReportNodeResult(
                        node,
                        error.status_code >= 500 ? NodeHealthObservation::ServerError : NodeHealthObservation::Success);
                }
            }
            last_error = std::current_exception();
        } catch (const InvalidHttpResponseError&) {
            if (!reused) {
                if (cluster_scope) {
                    health_store_->ReportDiscoverySuccess(node);
                } else {
                    ReportNodeResult(node, NodeHealthObservation::Success);
                }
            }
            last_error = std::current_exception();
        } catch (...) {
            if (!reused) {
                ReportNodeResult(node, NodeHealthObservation::ConnectionFailure);
            }
            last_error = std::current_exception();
        }
    }

    if (!discovered.empty()) {
        discovered = SortAndDedupeNodes(std::move(discovered));
        remember(discovered);
        return discovered;
    }
    if (last_error) {
        remember({}, last_error);
        std::rethrow_exception(last_error);
    }
    remember({});
    return {};
}

std::vector<Url> AlternatorLiveNodes::ReadDiscoveryEndpoint(const Url& endpoint, DiscoveryResults& results,
                                                          bool cluster_scope, bool reuse, bool& reused) {
    const auto key = std::make_pair(endpoint, cluster_scope);
    const auto existing = results.endpoints.find(key);
    if (reuse && existing != results.endpoints.end()) {
        reused = true;
        if (existing->second.error) {
            std::rethrow_exception(existing->second.error);
        }
        return existing->second.nodes;
    }
    try {
        auto nodes = GetNodesFromEndpoint(endpoint);
        results.endpoints.try_emplace(key, DiscoveryOutcome{nodes, {}});
        return nodes;
    } catch (...) {
        results.endpoints.try_emplace(key, DiscoveryOutcome{{}, std::current_exception()});
        throw;
    }
}

std::vector<Url> AlternatorLiveNodes::GetDiscoveryNodesForScope(bool cluster_scope) const {
    if (cluster_scope) {
        auto candidates = initial_nodes_;
        AppendUniqueNodes(candidates, GetNodes());
        return SortAndDedupeNodes(std::move(candidates));
    }
    return GetQueryPlanNodes();
}

std::vector<Url> AlternatorLiveNodes::GetNodesFromEndpoint(const Url& endpoint) const {
    const auto resp = http_client_->Get(endpoint);
    if (resp.status_code != 200) {
        throw HttpStatusError(endpoint, resp.status_code);
    }
    try {
        return ToUrls(ParseJsonStringArray(resp.body), config_);
    } catch (const std::exception& error) {
        throw InvalidHttpResponseError(error.what());
    }
}

std::vector<Url> AlternatorLiveNodes::GetKnownAffinityNodes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (known_affinity_nodes_.empty()) {
        return initial_nodes_;
    }
    return known_affinity_nodes_;
}

std::vector<Url> AlternatorLiveNodes::GetQuarantinedKeyRouteAffinityNodes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return KeepNodesPresentIn(health_store_->GetQuarantinedNodes(),
        known_affinity_nodes_.empty() ? initial_nodes_ : known_affinity_nodes_);
}

std::vector<Url> AlternatorLiveNodes::GetQuarantinedOrdinaryNodes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return KeepNodesPresentIn(health_store_->GetQuarantinedNodes(),
        live_nodes_.empty() ? initial_nodes_ : live_nodes_);
}

Url AlternatorLiveNodes::NextKnownNode() {
    auto nodes = GetNodes();
    if (nodes.empty()) {
        return {};
    }
    const auto idx = next_node_index_.fetch_add(1, std::memory_order_relaxed) % nodes.size();
    return nodes[idx];
}

bool AlternatorLiveNodes::ShouldTryQuarantinedNode(bool active_nodes_empty,
                                                   const std::vector<Url>& quarantined_nodes) const {
    if (quarantined_nodes.empty()) {
        return false;
    }
    if (active_nodes_empty) {
        return true;
    }

    auto interval = config_.node_health.quarantine_traffic_interval;
    if (interval == 0) {
        interval = 1;
    }
    const auto attempt = quarantine_plan_index_.fetch_add(1, std::memory_order_relaxed) + 1;
    return attempt % interval == 0;
}

Url AlternatorLiveNodes::NextQuarantinedNode(const std::vector<Url>& quarantined_nodes) const {
    if (quarantined_nodes.empty()) {
        return {};
    }
    const auto idx = quarantine_node_index_.fetch_add(1, std::memory_order_relaxed) % quarantined_nodes.size();
    return quarantined_nodes[idx];
}

Url AlternatorLiveNodes::StickyQuarantinedNodeForHash(std::int64_t hash, const std::vector<Url>& active_nodes) const {
    auto quarantined_nodes = GetQuarantinedKeyRouteAffinityNodes();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = quarantine_by_hash_.find(hash);
        if (it != quarantine_by_hash_.end()) {
            if (std::find(quarantined_nodes.begin(), quarantined_nodes.end(), it->second) != quarantined_nodes.end()) {
                if (!QuarantinedNodeIsFirstForHash(it->second, active_nodes, hash)) {
                    quarantine_by_hash_.erase(it);
                    return {};
                }
                return it->second;
            }
            quarantine_by_hash_.erase(it);
        }
    }

    if (!ShouldTryQuarantinedNode(active_nodes.empty(), quarantined_nodes)) {
        return {};
    }

    quarantined_nodes = GetQuarantinedKeyRouteAffinityNodes();
    if (quarantined_nodes.empty()) {
        return {};
    }

    const auto idx = quarantine_node_index_.fetch_add(1, std::memory_order_relaxed) % quarantined_nodes.size();
    auto node = quarantined_nodes[idx];
    if (!QuarantinedNodeIsFirstForHash(node, active_nodes, hash)) {
        return {};
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        quarantine_by_hash_[hash] = node;
    }
    return node;
}

void AlternatorLiveNodes::RemoveQuarantineHashAssignmentsForNode(const Url& node) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = quarantine_by_hash_.begin(); it != quarantine_by_hash_.end();) {
        if (it->second == node) {
            it = quarantine_by_hash_.erase(it);
        } else {
            ++it;
        }
    }
}

void AlternatorLiveNodes::MarkActivity() {
    const auto now = std::chrono::steady_clock::now();
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_activity_ = now;
        if (config_.nodes_list_update_period > std::chrono::milliseconds::zero()) {
            const auto active_due = now + config_.nodes_list_update_period;
            if (next_update_ > active_due) {
                next_update_ = active_due;
                notify = true;
            } else if (now >= next_update_) {
                notify = true;
            }
        }
    }
    if (notify) {
        background_cv_.notify_all();
    }
}

std::chrono::milliseconds AlternatorLiveNodes::RefreshIntervalForNow(
    std::chrono::steady_clock::time_point now) const {
    const bool has_activity = last_activity_ != std::chrono::steady_clock::time_point::min();
    const bool active_enabled = config_.nodes_list_update_period > std::chrono::milliseconds::zero();
    const bool idle_enabled = config_.idle_nodes_list_update_period > std::chrono::milliseconds::zero();
    const bool recently_active =
        has_activity &&
        (!idle_enabled || now - last_activity_ < config_.idle_nodes_list_update_period);

    if (recently_active && active_enabled) {
        return config_.nodes_list_update_period;
    }
    if (idle_enabled) {
        return config_.idle_nodes_list_update_period;
    }
    return std::chrono::milliseconds::zero();
}

void AlternatorLiveNodes::ScheduleNextRefresh(std::chrono::steady_clock::time_point now) {
    const auto interval = RefreshIntervalForNow(now);
    if (interval <= std::chrono::milliseconds::zero()) {
        next_update_ = std::chrono::steady_clock::time_point::max();
        return;
    }
    next_update_ = now + interval;
}

void AlternatorLiveNodes::BackgroundLoop() {
    std::unique_lock<std::mutex> lock(background_mutex_);
    const auto probe_period = config_.node_health.down_node_probe_period;
    auto next_down_probe = std::chrono::steady_clock::now() + probe_period;

    while (!stopping_) {
        const bool probe_enabled = probe_period > std::chrono::milliseconds::zero();
        std::chrono::steady_clock::time_point next_update;
        {
            std::lock_guard<std::mutex> state_lock(mutex_);
            next_update = next_update_;
        }
        const bool refresh_enabled = next_update != std::chrono::steady_clock::time_point::max();

        if (!refresh_enabled && !probe_enabled) {
            background_cv_.wait(lock, [this] { return stopping_; });
            continue;
        }

        auto wake_at = refresh_enabled ? next_update : next_down_probe;
        if (probe_enabled && (!refresh_enabled || next_down_probe < wake_at)) {
            wake_at = next_down_probe;
        }

        const auto wait_result = background_cv_.wait_until(lock, wake_at);
        if (stopping_) {
            continue;
        }
        if (wait_result == std::cv_status::no_timeout) {
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        bool should_update = false;
        {
            std::lock_guard<std::mutex> state_lock(mutex_);
            should_update = next_update_ != std::chrono::steady_clock::time_point::max() && now >= next_update_;
            if (should_update) {
                ScheduleNextRefresh(now);
            }
        }
        const bool should_probe_down = probe_enabled && now >= next_down_probe;
        if (should_probe_down) {
            next_down_probe = now + probe_period;
        }

        lock.unlock();
        try {
            if (should_update) {
                UpdateLiveNodes();
            }
            if (should_probe_down) {
                ProbeDownNodes();
            }
        } catch (...) {
            // Background refresh is best-effort.
        }
        lock.lock();
    }
}

} // namespace scylladb::alternator
