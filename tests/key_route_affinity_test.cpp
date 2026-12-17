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

#include <gtest/gtest.h>

#include <algorithm>
#include <set>
#include <string>

using namespace scylladb::alternator;

namespace {

class StaticNodes final : public NodesSource {
public:
    StaticNodes(std::vector<Url> active_nodes,
                std::vector<Url> down_nodes = {},
                std::vector<Url> query_plan_nodes = {},
                std::vector<Url> active_affinity_nodes = {})
        : active_nodes_(std::move(active_nodes))
        , down_nodes_(std::move(down_nodes))
        , query_plan_nodes_(std::move(query_plan_nodes))
        , active_affinity_nodes_(std::move(active_affinity_nodes)) {}

    std::vector<Url> active_nodes() const override {
        return active_nodes_;
    }

    std::vector<Url> query_plan_nodes() const override {
        if (!query_plan_nodes_.empty()) {
            return query_plan_nodes_;
        }
        return active_nodes_;
    }

    std::vector<Url> active_key_route_affinity_nodes() const override {
        if (!active_affinity_nodes_.empty()) {
            return active_affinity_nodes_;
        }
        return active_nodes_;
    }

    std::vector<Url> query_plan_nodes_for_hash(std::int64_t hash) const override {
        (void)hash;
        if (!active_affinity_nodes_.empty()) {
            return active_affinity_nodes_;
        }
        return query_plan_nodes();
    }

    std::vector<Url> down_nodes() const override {
        return down_nodes_;
    }

private:
    std::vector<Url> active_nodes_;
    std::vector<Url> down_nodes_;
    std::vector<Url> query_plan_nodes_;
    std::vector<Url> active_affinity_nodes_;
};

std::vector<Url> BatchWriteTestNodes() {
    return {
        {"http", "node2.example.com", 8000},
        {"http", "node10.example.com", 8000},
        {"http", "node1.example.com", 8000},
        {"http", "node3.example.com", 8000},
    };
}

std::vector<Url> BatchWriteSortedTestNodes() {
    auto nodes = BatchWriteTestNodes();
    std::sort(nodes.begin(), nodes.end());
    return nodes;
}

Url NodeForValue(const AttributeValue& value) {
    return first_node_with_seed(BatchWriteTestNodes(), value.hash());
}

std::vector<std::string> StringKeysForNode(const Url& target, int count) {
    std::vector<std::string> keys;
    for (int i = 0; i < 10000 && static_cast<int>(keys.size()) < count; ++i) {
        auto key = target.host + "-key-" + std::to_string(i);
        if (NodeForValue(AttributeValue::from_string(key)) == target) {
            keys.push_back(std::move(key));
        }
    }
    EXPECT_EQ(keys.size(), static_cast<std::size_t>(count));
    return keys;
}

AttributeMap KeyWithId(const std::string& id) {
    return {{"id", AttributeValue::from_string(id)}};
}

AttributeMap ItemWithId(const std::string& id, const std::string& payload) {
    return {
        {"id", AttributeValue::from_string(id)},
        {"data", AttributeValue::from_string("payload")},
        {"payload", AttributeValue::from_string(payload)},
    };
}

std::vector<std::string> PlanHosts(QueryPlan plan) {
    std::vector<std::string> hosts;
    for (auto node = plan.next(); !node.empty(); node = plan.next()) {
        hosts.push_back(node.host);
    }
    return hosts;
}

std::vector<std::string> SortedHostsExcept(const std::set<std::string>& excluded) {
    std::vector<std::string> hosts;
    for (const auto& node : BatchWriteSortedTestNodes()) {
        if (excluded.find(node.host) == excluded.end()) {
            hosts.push_back(node.host);
        }
    }
    return hosts;
}

PartitionKeyMetadata Metadata(std::map<std::string, std::string> partition_key_by_table) {
    return PartitionKeyMetadata(std::move(partition_key_by_table));
}

} // namespace

TEST(QueryPlan, PreferredNodesComeFirstThenSortedRemaining) {
    const auto nodes = BatchWriteTestNodes();
    const auto preferred = std::vector<Url>{BatchWriteSortedTestNodes()[3], BatchWriteSortedTestNodes()[1]};
    QueryPlan plan = QueryPlan::with_preferred_nodes(nodes, preferred);

    auto hosts = PlanHosts(std::move(plan));
    std::vector<std::string> want{preferred[0].host, preferred[1].host};
    auto rest = SortedHostsExcept({preferred[0].host, preferred[1].host});
    want.insert(want.end(), rest.begin(), rest.end());
    EXPECT_EQ(hosts, want);
}

TEST(KeyRouteAffinity, ReadBeforeWriteMatchesConditionalWriteHeuristics) {
    WriteOperationOptions no_options;
    EXPECT_FALSE(should_use_key_route_affinity(KeyRouteAffinityType::Rmw,
                                           WriteOperationKind::PutItem,
                                           no_options));
    EXPECT_FALSE(should_use_key_route_affinity(KeyRouteAffinityType::Rmw,
                                           WriteOperationKind::DeleteItem,
                                           no_options));
    EXPECT_FALSE(should_use_key_route_affinity(KeyRouteAffinityType::Rmw,
                                           WriteOperationKind::UpdateItem,
                                           no_options));

    WriteOperationOptions conditional;
    conditional.has_condition_expression = true;
    EXPECT_TRUE(should_use_key_route_affinity(KeyRouteAffinityType::Rmw,
                                          WriteOperationKind::PutItem,
                                          conditional));
    EXPECT_TRUE(should_use_key_route_affinity(KeyRouteAffinityType::Rmw,
                                          WriteOperationKind::DeleteItem,
                                          conditional));
    EXPECT_TRUE(should_use_key_route_affinity(KeyRouteAffinityType::Rmw,
                                          WriteOperationKind::UpdateItem,
                                          conditional));

    WriteOperationOptions add_update;
    add_update.attribute_updates.push_back({AttributeAction::Add, true});
    EXPECT_TRUE(should_use_key_route_affinity(KeyRouteAffinityType::Rmw,
                                          WriteOperationKind::UpdateItem,
                                          add_update));

    WriteOperationOptions delete_without_value;
    delete_without_value.attribute_updates.push_back({AttributeAction::Delete, false});
    EXPECT_FALSE(should_use_key_route_affinity(KeyRouteAffinityType::Rmw,
                                           WriteOperationKind::UpdateItem,
                                           delete_without_value));

    WriteOperationOptions delete_with_value;
    delete_with_value.attribute_updates.push_back({AttributeAction::Delete, true});
    EXPECT_TRUE(should_use_key_route_affinity(KeyRouteAffinityType::Rmw,
                                          WriteOperationKind::UpdateItem,
                                          delete_with_value));

    EXPECT_TRUE(should_use_key_route_affinity(KeyRouteAffinityType::AnyWrite,
                                          WriteOperationKind::PutItem,
                                          no_options));
    EXPECT_FALSE(should_use_key_route_affinity(std::nullopt,
                                           WriteOperationKind::PutItem,
                                           conditional));
}

TEST(KeyRouteAffinity, PartitionKeyPlanUsesSortedSeed) {
    StaticNodes nodes(BatchWriteTestNodes());
    auto metadata = Metadata({{"orders", "id"}});
    auto key = StringKeysForNode(BatchWriteSortedTestNodes()[0], 1)[0];

    auto plan = query_plan_for_partition_key(nodes, KeyWithId(key), "orders", metadata);
    EXPECT_EQ(plan.next(), BatchWriteSortedTestNodes()[0]);
}

TEST(KeyRouteAffinity, AffinityPlansOverrideTheNormalRoutingDomain) {
    const auto active_affinity_nodes = BatchWriteTestNodes();
    const Url local_node("http", "ordinary-only.example.com", 8000);
    const auto remote_node = BatchWriteSortedTestNodes()[2];
    const auto key = StringKeysForNode(remote_node, 1)[0];
    StaticNodes nodes({local_node}, {}, {local_node}, active_affinity_nodes);
    auto metadata = Metadata({{"orders", "id"}});

    auto normal_plan = QueryPlan::from_nodes_source(nodes);
    EXPECT_EQ(normal_plan.next(), local_node);
    EXPECT_TRUE(normal_plan.next().empty());

    auto partition_plan = query_plan_for_partition_key(nodes, KeyWithId(key), "orders", metadata);
    EXPECT_EQ(partition_plan.next(), remote_node);
    auto partition_remaining = PlanHosts(std::move(partition_plan));
    std::sort(partition_remaining.begin(), partition_remaining.end());
    EXPECT_EQ(partition_remaining, SortedHostsExcept({remote_node.host}));

    auto batch_plan = query_plan_for_batch_write(
        nodes,
        {BatchWriteOperation::put_item("orders", ItemWithId(key, "payload"))},
        metadata);
    EXPECT_EQ(batch_plan.next(), remote_node);
    auto batch_remaining = PlanHosts(std::move(batch_plan));
    std::sort(batch_remaining.begin(), batch_remaining.end());
    EXPECT_EQ(batch_remaining, SortedHostsExcept({remote_node.host}));
}

TEST(KeyRouteAffinity, PartitionKeyPlanKeepsActiveAffinityWhenQuarantineIsSampled) {
    const auto active_nodes = BatchWriteTestNodes();
    auto query_plan_nodes = active_nodes;
    const Url quarantined("http", "a-quarantine.example.com", 8000);
    query_plan_nodes.push_back(quarantined);

    StaticNodes nodes(active_nodes, {}, query_plan_nodes);
    auto metadata = Metadata({{"orders", "id"}});
    auto key = StringKeysForNode(BatchWriteSortedTestNodes()[0], 1)[0];
    const auto seed = hash_partition_key(KeyWithId(key), "orders", metadata);

    std::vector<std::string> want{quarantined.host};
    auto active_order = PlanHosts(QueryPlan::with_sorted_seed(active_nodes, seed));
    want.insert(want.end(), active_order.begin(), active_order.end());

    auto hosts = PlanHosts(query_plan_for_partition_key(nodes, KeyWithId(key), "orders", metadata));
    EXPECT_EQ(hosts, want);
}

TEST(KeyRouteAffinity, BatchWriteVotingSelectsPreferredNode) {
    const auto sorted_nodes = BatchWriteSortedTestNodes();
    const auto target = sorted_nodes[0];
    const auto other = sorted_nodes[1];
    const auto target_keys = StringKeysForNode(target, 2);
    const auto other_key = StringKeysForNode(other, 1)[0];

    StaticNodes nodes(BatchWriteTestNodes());
    auto metadata = Metadata({{"audit", "id"}, {"orders", "id"}});
    const std::vector<BatchWriteOperation> operations{
        BatchWriteOperation::put_item("orders", ItemWithId(target_keys[0], "orders-payload")),
        BatchWriteOperation::delete_item("orders", KeyWithId(other_key)),
        BatchWriteOperation::put_item("audit", ItemWithId(target_keys[1], "audit-payload")),
    };

    auto hosts = PlanHosts(query_plan_for_batch_write(nodes, operations, metadata));
    std::vector<std::string> want{target.host};
    auto rest = SortedHostsExcept({target.host});
    want.insert(want.end(), rest.begin(), rest.end());
    EXPECT_EQ(hosts, want);
}

TEST(KeyRouteAffinity, BatchWriteVotingIsStableForEquivalentBatches) {
    const auto sorted_nodes = BatchWriteSortedTestNodes();
    const auto target = sorted_nodes[0];
    const auto other = sorted_nodes[1];
    const auto target_keys = StringKeysForNode(target, 2);
    const auto other_key = StringKeysForNode(other, 1)[0];

    StaticNodes nodes(BatchWriteTestNodes());
    auto metadata = Metadata({{"audit", "id"}, {"orders", "id"}});
    const std::vector<BatchWriteOperation> first{
        BatchWriteOperation::put_item("orders", ItemWithId(target_keys[0], "orders-payload")),
        BatchWriteOperation::delete_item("orders", KeyWithId(other_key)),
        BatchWriteOperation::put_item("audit", ItemWithId(target_keys[1], "audit-payload")),
    };
    const std::vector<BatchWriteOperation> second{
        BatchWriteOperation::put_item("audit", ItemWithId(target_keys[1], "changed-audit-payload")),
        BatchWriteOperation::delete_item("orders", KeyWithId(other_key)),
        BatchWriteOperation::put_item("orders", ItemWithId(target_keys[0], "changed-orders-payload")),
    };

    auto first_preferred = select_batch_write_preferred_nodes(nodes, first, metadata);
    auto second_preferred = select_batch_write_preferred_nodes(nodes, second, metadata);

    const std::vector<Url> want{target, other};
    EXPECT_EQ(first_preferred, want);
    EXPECT_EQ(second_preferred, want);
    EXPECT_EQ(second_preferred, first_preferred);
}

TEST(KeyRouteAffinity, BatchWriteVotingKeepsQuarantineOutOfAffinityDomain) {
    const auto active_nodes = BatchWriteTestNodes();
    auto query_plan_nodes = active_nodes;
    const Url quarantined("http", "a-quarantine.example.com", 8000);
    query_plan_nodes.push_back(quarantined);

    const auto target = BatchWriteSortedTestNodes()[0];
    const auto target_key = StringKeysForNode(target, 1)[0];

    StaticNodes nodes(active_nodes, {}, query_plan_nodes);
    auto metadata = Metadata({{"orders", "id"}});
    const std::vector<BatchWriteOperation> operations{
        BatchWriteOperation::put_item("orders", ItemWithId(target_key, "orders-payload")),
    };

    auto preferred = select_batch_write_preferred_nodes(nodes, operations, metadata);
    ASSERT_EQ(preferred.size(), 1U);
    EXPECT_EQ(preferred[0], target);

    auto hosts = PlanHosts(query_plan_for_batch_write(nodes, operations, metadata));
    std::vector<std::string> want{quarantined.host, target.host};
    auto rest = SortedHostsExcept({target.host});
    want.insert(want.end(), rest.begin(), rest.end());
    EXPECT_EQ(hosts, want);
}

TEST(KeyRouteAffinity, BatchWriteVotingOrdersAllVotedNodesBeforeUnvoted) {
    const auto sorted_nodes = BatchWriteSortedTestNodes();
    const auto target = sorted_nodes[3];
    const auto other = sorted_nodes[2];
    const auto target_keys = StringKeysForNode(target, 2);
    const auto other_key = StringKeysForNode(other, 1)[0];

    StaticNodes nodes(BatchWriteTestNodes());
    auto metadata = Metadata({{"orders", "id"}});
    const std::vector<BatchWriteOperation> operations{
        BatchWriteOperation::put_item("orders", ItemWithId(target_keys[0], "target-a")),
        BatchWriteOperation::delete_item("orders", KeyWithId(other_key)),
        BatchWriteOperation::put_item("orders", ItemWithId(target_keys[1], "target-b")),
    };

    auto hosts = PlanHosts(query_plan_for_batch_write(nodes, operations, metadata));
    std::vector<std::string> want{target.host, other.host};
    auto rest = SortedHostsExcept({target.host, other.host});
    want.insert(want.end(), rest.begin(), rest.end());
    EXPECT_EQ(hosts, want);
}

TEST(KeyRouteAffinity, BatchWriteVotingUsesDeterministicTieBreak) {
    const auto sorted_nodes = BatchWriteSortedTestNodes();
    const auto left = sorted_nodes[3];
    const auto right = sorted_nodes[2];
    const auto left_key = StringKeysForNode(left, 1)[0];
    const auto right_key = StringKeysForNode(right, 1)[0];

    StaticNodes nodes(BatchWriteTestNodes());
    auto metadata = Metadata({{"orders", "id"}});
    const std::vector<BatchWriteOperation> operations{
        BatchWriteOperation::put_item("orders", ItemWithId(left_key, "left")),
        BatchWriteOperation::delete_item("orders", KeyWithId(right_key)),
    };

    auto hosts = PlanHosts(query_plan_for_batch_write(nodes, operations, metadata));
    std::vector<std::string> want{right.host, left.host};
    auto rest = SortedHostsExcept({right.host, left.host});
    want.insert(want.end(), rest.begin(), rest.end());
    EXPECT_EQ(hosts, want);
}

TEST(KeyRouteAffinity, BatchWriteVotingSkipsUnusableCandidates) {
    const auto target = BatchWriteSortedTestNodes()[0];
    const auto target_key = StringKeysForNode(target, 1)[0];

    StaticNodes nodes(BatchWriteTestNodes());
    auto metadata = Metadata({{"orders", "id"}});
    const std::vector<BatchWriteOperation> operations{
        BatchWriteOperation::put_item("unknown", ItemWithId("missing-metadata", "ignored")),
        BatchWriteOperation::put_item("orders", {{"not_id", AttributeValue::from_string("missing-key")}}),
        BatchWriteOperation::delete_item("orders", KeyWithId(target_key)),
    };

    auto plan = query_plan_for_batch_write(nodes, operations, metadata);
    EXPECT_EQ(plan.next(), target);
}

TEST(KeyRouteAffinity, BatchWriteSupportsPartitionKeyTypes) {
    StaticNodes nodes(BatchWriteTestNodes());
    auto metadata = Metadata({{"orders", "id"}});

    const std::vector<AttributeValue> values{
        AttributeValue::from_string("string-key"),
        AttributeValue::from_number("42"),
        AttributeValue::from_binary({0x00, 0xff}),
    };

    for (const auto& value : values) {
        const std::vector<BatchWriteOperation> operations{
            BatchWriteOperation::put_item("orders", {{"id", value}}),
        };
        auto plan = query_plan_for_batch_write(nodes, operations, metadata);
        EXPECT_EQ(plan.next(), NodeForValue(value));
    }
}
