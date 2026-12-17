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

#include <scylladb/alternator/query_plan.h>

#include <algorithm>
#include <chrono>
#include <utility>

#include <scylladb/alternator/detail/go_random.h>

namespace scylladb::alternator {
namespace {

std::uint64_t SeedFromClock() {
    return static_cast<std::uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
}

bool PopNode(std::vector<Url>& nodes, const Url& target, Url& out) {
    auto it = std::find(nodes.begin(), nodes.end(), target);
    if (it == nodes.end()) {
        return false;
    }
    out = *it;
    nodes.erase(it);
    return true;
}

std::vector<Url> DedupePreservingOrder(std::vector<Url> nodes) {
    std::vector<Url> out;
    out.reserve(nodes.size());
    for (auto& node : nodes) {
        if (node.empty()) {
            continue;
        }
        if (std::find(out.begin(), out.end(), node) == out.end()) {
            out.push_back(std::move(node));
        }
    }
    return out;
}

} // namespace

QueryPlan::QueryPlan(std::vector<Url> nodes)
    : QueryPlan(std::move(nodes), SeedFromClock(), false, false, {}) {}

QueryPlan::~QueryPlan() = default;
QueryPlan::QueryPlan(QueryPlan&&) noexcept = default;
QueryPlan& QueryPlan::operator=(QueryPlan&&) noexcept = default;

QueryPlan QueryPlan::with_seed(std::vector<Url> nodes, std::int64_t seed) {
    return QueryPlan(std::move(nodes),
                     static_cast<std::uint64_t>(seed),
                     false,
                     false,
                     {});
}

QueryPlan QueryPlan::with_sorted_seed(std::vector<Url> nodes, std::int64_t seed) {
    return QueryPlan(std::move(nodes),
                     static_cast<std::uint64_t>(seed),
                     false,
                     true,
                     {});
}

QueryPlan QueryPlan::with_preferred_node(std::vector<Url> nodes, Url preferred_node) {
    std::vector<Url> preferred_nodes;
    if (!preferred_node.empty()) {
        preferred_nodes.push_back(std::move(preferred_node));
    }
    return with_preferred_nodes(std::move(nodes), std::move(preferred_nodes));
}

QueryPlan QueryPlan::with_preferred_nodes(std::vector<Url> nodes, std::vector<Url> preferred_nodes) {
    return QueryPlan(std::move(nodes),
                     0,
                     true,
                     true,
                     std::move(preferred_nodes));
}

QueryPlan QueryPlan::from_ordered_nodes(std::vector<Url> nodes) {
    return QueryPlan(DedupePreservingOrder(std::move(nodes)),
                     0,
                     true,
                     false,
                     {});
}

QueryPlan QueryPlan::from_nodes_source(const NodesSource& source) {
    return QueryPlan(source.query_plan_nodes());
}

QueryPlan::QueryPlan(std::vector<Url> nodes,
                     std::uint64_t seed,
                     bool deterministic_order,
                     bool sort_nodes,
                     std::vector<Url> preferred_nodes)
    : nodes_(std::move(nodes))
    , seed_(static_cast<std::int64_t>(seed))
    , deterministic_order_(deterministic_order)
    , sort_nodes_(sort_nodes)
    , preferred_nodes_(std::move(preferred_nodes)) {}

Url QueryPlan::next() {
    prepare();

    while (!preferred_nodes_.empty()) {
        auto preferred_node = preferred_nodes_.front();
        preferred_nodes_.erase(preferred_nodes_.begin());
        if (preferred_node.empty()) {
            continue;
        }
        Url out;
        if (PopNode(nodes_, preferred_node, out)) {
            return out;
        }
    }

    if (!nodes_.empty()) {
        return pick_and_remove(nodes_);
    }
    return {};
}

Url QueryPlan::pick_and_remove(std::vector<Url>& nodes) {
    if (deterministic_order_) {
        Url out = nodes.front();
        nodes.erase(nodes.begin());
        return out;
    }

    if (!go_rng_) {
        go_rng_ = std::make_unique<detail::GoRandom>(seed_);
    }
    const auto idx = static_cast<std::size_t>(go_rng_->Int31n(static_cast<std::int32_t>(nodes.size())));
    Url out = nodes[idx];
    nodes[idx] = nodes.back();
    nodes.pop_back();
    return out;
}

void QueryPlan::prepare() {
    if (prepared_) {
        return;
    }
    prepared_ = true;
    if (sort_nodes_) {
        std::sort(nodes_.begin(), nodes_.end());
    }
}

Url first_node_with_seed(std::vector<Url> nodes, std::int64_t seed) {
    nodes = sort_and_dedupe_nodes(std::move(nodes));
    if (nodes.empty()) {
        return {};
    }
    detail::GoRandom rng(seed);
    return nodes[static_cast<std::size_t>(rng.Int31n(static_cast<std::int32_t>(nodes.size())))];
}

std::vector<Url> sort_and_dedupe_nodes(std::vector<Url> nodes) {
    std::sort(nodes.begin(), nodes.end());
    nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
    return nodes;
}

} // namespace scylladb::alternator
