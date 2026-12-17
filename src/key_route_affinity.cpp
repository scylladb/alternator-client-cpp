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

#include <scylladb/alternator/key_route_affinity.h>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace scylladb::alternator {

PartitionKeyMetadata::PartitionKeyMetadata(std::map<std::string, std::string> partition_key_by_table)
    : partition_key_by_table_(std::move(partition_key_by_table)) {}

void PartitionKeyMetadata::set_partition_key_name(const std::string& table_name, std::string partition_key_name) {
    std::lock_guard<std::mutex> lock(mutex_);
    partition_key_by_table_[table_name] = std::move(partition_key_name);
}

std::string PartitionKeyMetadata::partition_key_name(const std::string& table_name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = partition_key_by_table_.find(table_name);
    if (it == partition_key_by_table_.end()) {
        return {};
    }
    return it->second;
}

std::map<std::string, std::string> PartitionKeyMetadata::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return partition_key_by_table_;
}

AttributeValue AttributeValue::from_string(std::string value) {
    AttributeValue out;
    out.type = AttributeValueType::String;
    out.text = std::move(value);
    return out;
}

AttributeValue AttributeValue::from_number(std::string value) {
    AttributeValue out;
    out.type = AttributeValueType::Number;
    out.text = std::move(value);
    return out;
}

AttributeValue AttributeValue::from_binary(std::vector<std::uint8_t> value) {
    AttributeValue out;
    out.type = AttributeValueType::Binary;
    out.binary = std::move(value);
    return out;
}

std::int64_t AttributeValue::hash() const {
    if (type == AttributeValueType::Binary) {
        return hash_binary_attribute_value(binary);
    }
    return hash_attribute_value(type, text);
}

BatchWriteOperation BatchWriteOperation::put_item(std::string table_name, AttributeMap item) {
    return BatchWriteOperation{std::move(table_name), std::move(item)};
}

BatchWriteOperation BatchWriteOperation::delete_item(std::string table_name, AttributeMap key) {
    return BatchWriteOperation{std::move(table_name), std::move(key)};
}

bool does_write_need_read_before_write(WriteOperationKind kind, const WriteOperationOptions& options) {
    switch (kind) {
    case WriteOperationKind::PutItem:
        return options.has_expected ||
               options.has_condition_expression ||
               options.return_values == ReturnValues::AllOld;

    case WriteOperationKind::DeleteItem:
        return options.has_expected ||
               options.has_condition_expression ||
               options.return_values == ReturnValues::AllOld;

    case WriteOperationKind::UpdateItem:
        if (options.has_update_expression || options.has_condition_expression || options.has_expected) {
            return true;
        }
        switch (options.return_values) {
        case ReturnValues::NotSet:
        case ReturnValues::None:
        case ReturnValues::UpdatedNew:
            break;
        case ReturnValues::AllOld:
        case ReturnValues::UpdatedOld:
        case ReturnValues::AllNew:
            return true;
        }
        for (const auto& update : options.attribute_updates) {
            if (update.action == AttributeAction::Add) {
                return true;
            }
            if (update.action == AttributeAction::Delete && update.has_value) {
                return true;
            }
        }
        return false;
    }
    return false;
}

bool should_use_key_route_affinity(std::optional<KeyRouteAffinityType> mode,
                               WriteOperationKind kind,
                               const WriteOperationOptions& options) {
    if (!mode) {
        return false;
    }
    switch (*mode) {
    case KeyRouteAffinityType::Rmw:
        return does_write_need_read_before_write(kind, options);
    case KeyRouteAffinityType::AnyWrite:
        return true;
    }
    return false;
}

std::int64_t hash_partition_key(const AttributeMap& values,
                              const std::string& table_name,
                              const PartitionKeyMetadata& metadata) {
    const auto key_name = metadata.partition_key_name(table_name);
    if (key_name.empty()) {
        throw std::invalid_argument("partition key information not found for table " + table_name);
    }
    const auto it = values.find(key_name);
    if (it == values.end()) {
        throw std::invalid_argument("value for partition key " + key_name + " not found");
    }
    return it->second.hash();
}

namespace {

std::vector<Url> DrainPlan(QueryPlan plan) {
    std::vector<Url> out;
    for (auto node = plan.next(); !node.empty(); node = plan.next()) {
        out.push_back(std::move(node));
    }
    return out;
}

void AppendMissingNodes(std::vector<Url>& out, std::vector<Url> nodes) {
    for (auto& node : nodes) {
        if (!node.empty() && std::find(out.begin(), out.end(), node) == out.end()) {
            out.push_back(std::move(node));
        }
    }
}

std::vector<Url> NodesMissingFrom(std::vector<Url> nodes, const std::vector<Url>& present) {
    std::vector<Url> out;
    for (auto& node : nodes) {
        if (!node.empty() &&
            std::find(present.begin(), present.end(), node) == present.end() &&
            std::find(out.begin(), out.end(), node) == out.end()) {
            out.push_back(std::move(node));
        }
    }
    return out;
}

std::vector<std::int64_t> BatchWriteHashes(const std::vector<BatchWriteOperation>& operations,
                                           const PartitionKeyMetadata& metadata) {
    std::vector<std::int64_t> hashes;
    for (const auto& operation : operations) {
        const auto key_name = metadata.partition_key_name(operation.table_name);
        if (key_name.empty()) {
            continue;
        }
        const auto value = operation.values.find(key_name);
        if (value == operation.values.end()) {
            continue;
        }
        hashes.push_back(value->second.hash());
    }
    return hashes;
}

std::vector<Url> QueryPlanNodesForHashes(const NodesSource& nodes, const std::vector<std::int64_t>& hashes) {
    std::vector<Url> out;
    for (const auto hash : hashes) {
        AppendMissingNodes(out, nodes.query_plan_nodes_for_hash(hash));
    }
    return out;
}

std::vector<Url> AffinityNodes(const NodesSource& nodes,
                               const std::vector<BatchWriteOperation>& operations,
                               const PartitionKeyMetadata& metadata) {
    auto active_nodes = nodes.active_key_route_affinity_nodes();
    if (!active_nodes.empty()) {
        return sort_and_dedupe_nodes(std::move(active_nodes));
    }
    auto candidates = QueryPlanNodesForHashes(nodes, BatchWriteHashes(operations, metadata));
    if (candidates.empty()) {
        candidates = nodes.query_plan_nodes();
    }
    return candidates;
}

std::vector<Url> SelectBatchWritePreferredNodesForCandidates(const std::vector<Url>& candidate_nodes,
                                                             const std::vector<BatchWriteOperation>& operations,
                                                             const PartitionKeyMetadata& metadata) {
    if (candidate_nodes.empty()) {
        throw std::invalid_argument("batch write request does not have candidate nodes");
    }

    std::map<Url, int> votes;
    for (const auto& operation : operations) {
        const auto key_name = metadata.partition_key_name(operation.table_name);
        if (key_name.empty()) {
            continue;
        }
        const auto value = operation.values.find(key_name);
        if (value == operation.values.end()) {
            continue;
        }

        const auto node = first_node_with_seed(candidate_nodes, value->second.hash());
        if (!node.empty()) {
            ++votes[node];
        }
    }

    if (votes.empty()) {
        throw std::invalid_argument("batch write request does not have usable preferred nodes");
    }

    std::vector<Url> preferred_nodes;
    preferred_nodes.reserve(votes.size());
    for (const auto& [node, count] : votes) {
        if (count > 0) {
            preferred_nodes.push_back(node);
        }
    }

    std::sort(preferred_nodes.begin(), preferred_nodes.end(), [&](const Url& lhs, const Url& rhs) {
        const auto lhs_votes = votes.at(lhs);
        const auto rhs_votes = votes.at(rhs);
        if (lhs_votes != rhs_votes) {
            return lhs_votes > rhs_votes;
        }
        return lhs.to_string() < rhs.to_string();
    });
    return preferred_nodes;
}

} // namespace

QueryPlan query_plan_for_partition_key(const NodesSource& nodes,
                                   const AttributeMap& values,
                                   const std::string& table_name,
                                   const PartitionKeyMetadata& metadata) {
    const auto seed = hash_partition_key(values, table_name, metadata);
    auto active_nodes = nodes.active_key_route_affinity_nodes();
    auto query_plan_nodes = nodes.query_plan_nodes_for_hash(seed);
    if (active_nodes.empty()) {
        if (query_plan_nodes.empty()) {
            query_plan_nodes = nodes.query_plan_nodes();
        }
        return QueryPlan::with_sorted_seed(std::move(query_plan_nodes), seed);
    }

    active_nodes = sort_and_dedupe_nodes(std::move(active_nodes));
    auto ordered_nodes = NodesMissingFrom(std::move(query_plan_nodes), active_nodes);
    AppendMissingNodes(ordered_nodes, DrainPlan(QueryPlan::with_sorted_seed(std::move(active_nodes), seed)));
    return QueryPlan::from_ordered_nodes(std::move(ordered_nodes));
}

std::vector<Url> select_batch_write_preferred_nodes(const NodesSource& nodes,
                                                const std::vector<BatchWriteOperation>& operations,
                                                const PartitionKeyMetadata& metadata) {
    return SelectBatchWritePreferredNodesForCandidates(
        AffinityNodes(nodes, operations, metadata), operations, metadata);
}

QueryPlan query_plan_for_batch_write(const NodesSource& nodes,
                                 const std::vector<BatchWriteOperation>& operations,
                                 const PartitionKeyMetadata& metadata) {
    auto active_nodes = nodes.active_key_route_affinity_nodes();
    auto query_plan_nodes = QueryPlanNodesForHashes(nodes, BatchWriteHashes(operations, metadata));
    if (active_nodes.empty()) {
        if (query_plan_nodes.empty()) {
            query_plan_nodes = nodes.query_plan_nodes();
        }
        auto candidate_nodes = std::move(query_plan_nodes);
        return QueryPlan::with_preferred_nodes(
            candidate_nodes,
            SelectBatchWritePreferredNodesForCandidates(candidate_nodes, operations, metadata));
    }

    active_nodes = sort_and_dedupe_nodes(std::move(active_nodes));
    auto ordered_nodes = NodesMissingFrom(std::move(query_plan_nodes), active_nodes);
    AppendMissingNodes(ordered_nodes, SelectBatchWritePreferredNodesForCandidates(active_nodes, operations, metadata));
    AppendMissingNodes(ordered_nodes, active_nodes);
    return QueryPlan::from_ordered_nodes(std::move(ordered_nodes));
}

} // namespace scylladb::alternator
