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

#include <cstdint>
#include <memory>
#include <vector>

#include <scylladb/alternator/uri.h>

namespace scylladb::alternator {

namespace detail {
class GoRandom;
} // namespace detail

class NodesSource {
public:
    virtual ~NodesSource() = default;

    [[nodiscard]] virtual std::vector<Url> active_nodes() const = 0;
    // Active membership for affinity hashing and batch voting. A source with a
    // separate affinity domain also supplies query_plan_nodes_for_hash().
    [[nodiscard]] virtual std::vector<Url> active_key_route_affinity_nodes() const {
        return active_nodes();
    }
    [[nodiscard]] virtual std::vector<Url> query_plan_nodes() const {
        return active_nodes();
    }
    // Candidates for this hash, including eligible quarantined affinity nodes.
    // The default preserves existing sources' ordinary query-plan behavior;
    // override it alongside the active-affinity getter for a separate domain.
    [[nodiscard]] virtual std::vector<Url> query_plan_nodes_for_hash(std::int64_t hash) const {
        (void)hash;
        return query_plan_nodes();
    }
    [[nodiscard]] virtual std::vector<Url> down_nodes() const = 0;
};

class QueryPlan {
public:
    explicit QueryPlan(std::vector<Url> nodes);
    ~QueryPlan();
    QueryPlan(QueryPlan&&) noexcept;
    QueryPlan& operator=(QueryPlan&&) noexcept;

    static QueryPlan with_seed(std::vector<Url> nodes, std::int64_t seed);
    static QueryPlan with_sorted_seed(std::vector<Url> nodes, std::int64_t seed);
    static QueryPlan with_preferred_node(std::vector<Url> nodes, Url preferred_node);
    static QueryPlan with_preferred_nodes(std::vector<Url> nodes, std::vector<Url> preferred_nodes);
    static QueryPlan from_ordered_nodes(std::vector<Url> nodes);
    static QueryPlan from_nodes_source(const NodesSource& source);

    [[nodiscard]] Url next();

private:
    QueryPlan(std::vector<Url> nodes,
              std::uint64_t seed,
              bool deterministic_order,
              bool sort_nodes,
              std::vector<Url> preferred_nodes);

    [[nodiscard]] Url pick_and_remove(std::vector<Url>& nodes);
    void prepare();

    std::vector<Url> nodes_;
    std::int64_t seed_ = 0;
    std::unique_ptr<detail::GoRandom> go_rng_;
    bool deterministic_order_ = false;
    bool sort_nodes_ = false;
    bool prepared_ = false;
    std::vector<Url> preferred_nodes_;
};

Url first_node_with_seed(std::vector<Url> nodes, std::int64_t seed);
std::vector<Url> sort_and_dedupe_nodes(std::vector<Url> nodes);

} // namespace scylladb::alternator
