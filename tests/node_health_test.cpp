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

#include <gtest/gtest.h>

#include <stdexcept>

using namespace scylladb::alternator;

TEST(NodeHealthStore, ConnectionFailureMarksNodeDownImmediately) {
    Url node("http", "node1.local", 8080);
    NodeHealthStore store(NodeHealthConfig::enabled(), {node});

    ASSERT_EQ(store.active_nodes(), std::vector<Url>({node}));

    store.report_node_result(node, NodeHealthObservation::ConnectionFailure);

    EXPECT_TRUE(store.active_nodes().empty());
    EXPECT_TRUE(store.quarantined_nodes().empty());
    EXPECT_EQ(store.down_nodes(), std::vector<Url>({node}));
    ASSERT_TRUE(store.node_status(node).has_value());
    EXPECT_EQ(store.node_status(node)->state, NodeHealthState::Down);
}

TEST(NodeHealthStore, ConsecutiveServerErrorsMarkNodeDown) {
    Url node("http", "node1.local", 8080);
    const auto cfg = NodeHealthConfig::builder().consecutive_server_error_threshold(2).build();
    NodeHealthStore store(cfg, {node});

    store.report_node_result(node, NodeHealthObservation::ServerError);
    EXPECT_EQ(store.active_nodes(), std::vector<Url>({node}));
    ASSERT_TRUE(store.node_status(node).has_value());
    EXPECT_EQ(store.node_status(node)->consecutive_server_errors, 1U);

    store.report_node_result(node, NodeHealthObservation::ServerError);
    EXPECT_TRUE(store.active_nodes().empty());
    EXPECT_EQ(store.down_nodes(), std::vector<Url>({node}));
    ASSERT_TRUE(store.node_status(node).has_value());
    EXPECT_EQ(store.node_status(node)->state, NodeHealthState::Down);
    EXPECT_EQ(store.node_status(node)->consecutive_server_errors, 2U);
}

TEST(NodeHealthStore, DownNodeSuccessMovesToQuarantine) {
    Url node("http", "node1.local", 8080);
    const auto cfg = NodeHealthConfig::builder().quarantine_success_threshold(2).build();
    NodeHealthStore store(cfg, {node});

    store.report_node_result(node, NodeHealthObservation::ConnectionFailure);
    ASSERT_EQ(store.down_nodes(), std::vector<Url>({node}));

    auto responsive = store.probe_down_nodes([](const Url&, const NodeHealthStatus& status) {
        return status.state == NodeHealthState::Down
                   ? NodeHealthObservation::Success
                   : NodeHealthObservation::ConnectionFailure;
    });

    EXPECT_EQ(responsive, std::vector<Url>({node}));
    EXPECT_TRUE(store.active_nodes().empty());
    EXPECT_EQ(store.quarantined_nodes(), std::vector<Url>({node}));
    EXPECT_TRUE(store.down_nodes().empty());
    ASSERT_TRUE(store.node_status(node).has_value());
    EXPECT_EQ(store.node_status(node)->state, NodeHealthState::Quarantined);
    EXPECT_EQ(store.node_status(node)->consecutive_successes, 1U);
}

TEST(NodeHealthStore, DiscoverySuccessResetsErrorsWithoutAdvancingRecovery) {
    Url node("http", "node1.local", 8080);
    const auto cfg = NodeHealthConfig::builder().consecutive_server_error_threshold(2).quarantine_success_threshold(2).build();
    NodeHealthStore store(cfg, {node});

    store.report_node_result(node, NodeHealthObservation::ServerError);
    store.report_discovery_success(node);
    store.report_node_result(node, NodeHealthObservation::ServerError);
    EXPECT_EQ(store.active_nodes(), std::vector<Url>({node}));

    store.report_node_result(node, NodeHealthObservation::ConnectionFailure);
    store.report_discovery_success(node);
    EXPECT_EQ(store.down_nodes(), std::vector<Url>({node}));

    store.report_node_result(node, NodeHealthObservation::Success);
    store.report_discovery_success(node);
    store.report_discovery_success(node);
    EXPECT_EQ(store.quarantined_nodes(), std::vector<Url>({node}));

    store.report_node_result(node, NodeHealthObservation::Success);
    EXPECT_EQ(store.active_nodes(), std::vector<Url>({node}));
}

TEST(NodeHealthStore, QuarantinePromotesToActiveAfterConfiguredSuccesses) {
    Url node("http", "node1.local", 8080);
    const auto cfg = NodeHealthConfig::builder().quarantine_success_threshold(2).build();
    NodeHealthStore store(cfg, {node});

    store.report_node_result(node, NodeHealthObservation::ConnectionFailure);
    store.report_node_result(node, NodeHealthObservation::Success);
    ASSERT_EQ(store.quarantined_nodes(), std::vector<Url>({node}));

    store.report_node_result(node, NodeHealthObservation::Success);

    EXPECT_EQ(store.active_nodes(), std::vector<Url>({node}));
    EXPECT_TRUE(store.quarantined_nodes().empty());
    EXPECT_TRUE(store.down_nodes().empty());
    ASSERT_TRUE(store.node_status(node).has_value());
    EXPECT_EQ(store.node_status(node)->state, NodeHealthState::Active);
    EXPECT_EQ(store.node_status(node)->consecutive_successes, 2U);
}

TEST(NodeHealthStore, QuarantinePromotionRequiresConsecutiveSuccesses) {
    Url node("http", "node1.local", 8080);
    const auto cfg = NodeHealthConfig::builder().consecutive_server_error_threshold(3).quarantine_success_threshold(2).build();
    NodeHealthStore store(cfg, {node});

    store.report_node_result(node, NodeHealthObservation::ConnectionFailure);
    store.report_node_result(node, NodeHealthObservation::Success);
    ASSERT_EQ(store.quarantined_nodes(), std::vector<Url>({node}));

    store.report_node_result(node, NodeHealthObservation::ServerError);
    store.report_node_result(node, NodeHealthObservation::Success);

    EXPECT_TRUE(store.active_nodes().empty());
    EXPECT_EQ(store.quarantined_nodes(), std::vector<Url>({node}));
    ASSERT_TRUE(store.node_status(node).has_value());
    EXPECT_EQ(store.node_status(node)->state, NodeHealthState::Quarantined);
    EXPECT_EQ(store.node_status(node)->consecutive_successes, 1U);

    store.report_node_result(node, NodeHealthObservation::Success);

    EXPECT_EQ(store.active_nodes(), std::vector<Url>({node}));
    EXPECT_TRUE(store.quarantined_nodes().empty());
    ASSERT_TRUE(store.node_status(node).has_value());
    EXPECT_EQ(store.node_status(node)->state, NodeHealthState::Active);
}

TEST(NodeHealthStore, QuarantineFailureReturnsNodeToDown) {
    Url node("http", "node1.local", 8080);
    const auto cfg = NodeHealthConfig::builder().consecutive_server_error_threshold(1).quarantine_success_threshold(2).build();
    NodeHealthStore store(cfg, {node});

    store.report_node_result(node, NodeHealthObservation::ConnectionFailure);
    store.report_node_result(node, NodeHealthObservation::Success);
    ASSERT_EQ(store.quarantined_nodes(), std::vector<Url>({node}));

    store.report_node_result(node, NodeHealthObservation::ServerError);

    EXPECT_TRUE(store.quarantined_nodes().empty());
    EXPECT_EQ(store.down_nodes(), std::vector<Url>({node}));
    ASSERT_TRUE(store.node_status(node).has_value());
    EXPECT_EQ(store.node_status(node)->state, NodeHealthState::Down);
}

TEST(NodeHealthStore, DisabledKeepsAllNodesActive) {
    Url node("http", "node1.local", 8080);
    const auto cfg = NodeHealthConfig::disabled();

    NodeHealthStore store(cfg, {node});
    store.report_node_result(node, NodeHealthObservation::ConnectionFailure);

    EXPECT_EQ(store.active_nodes(), std::vector<Url>({node}));
    EXPECT_TRUE(store.quarantined_nodes().empty());
    EXPECT_TRUE(store.down_nodes().empty());
}

TEST(NodeHealthConfig, RejectsZeroThresholds) {
    EXPECT_THROW((void)NodeHealthConfig::builder().consecutive_server_error_threshold(0).build(), ConfigError);
    EXPECT_THROW((void)NodeHealthConfig::builder().quarantine_success_threshold(0).build(), ConfigError);
    EXPECT_THROW((void)NodeHealthConfig::builder().quarantine_traffic_interval(0).build(), ConfigError);
}
