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

#include <scylladb/alternator/config.h>

#include <gtest/gtest.h>

#include <string>
#include <stdexcept>
#include <type_traits>

using namespace scylladb::alternator;

TEST(Config, DefaultUserAgentUsesProjectVersion) {
    const detail::Config config;

    EXPECT_EQ(
        config.user_agent,
        std::string("scylladb-alternator-client-cpp/") + SCYLLADB_ALTERNATOR_CLIENT_CPP_VERSION);
    EXPECT_NE(config.user_agent, "scylladb-alternator-client-cpp/devel");
}

TEST(Config, UserAgentCanBeCleared) {
    detail::Config config;

    config.user_agent.clear();

    EXPECT_TRUE(config.user_agent.empty());
}

TEST(AlternatorConfig, BuilderAndToBuilderKeepIndependentSnapshots) {
    const auto scope = RoutingScope::from_rack("dc1", "rack1")
        .with_fallback(RoutingScope::from_datacenter("dc1"))
        .with_fallback(RoutingScope::from_cluster());
    auto builder = AlternatorConfig::builder();
    const auto original = builder.seed_hosts({"node1", "node2"})
        .port(8043).scheme("https").region("eu-central-1")
        .routing_scope(scope).active_interval(std::chrono::milliseconds{500})
        .idle_interval(std::chrono::seconds{30}).build();
    builder.set_seed_hosts({"different"}).set_port(9000);
    const auto updated = original.to_builder().set_seed_hosts({"other"})
        .set_without_discovery(true).build();
    EXPECT_EQ(original.seed_hosts(), (std::vector<std::string>{"node1", "node2"}));
    EXPECT_EQ(original.port(), 8043);
    EXPECT_EQ(original.region(), "eu-central-1");
    EXPECT_EQ(original.scheme(), "https");
    EXPECT_EQ(original.active_interval(), std::chrono::milliseconds{500});
    EXPECT_EQ(original.idle_interval(), std::chrono::seconds{30});
    EXPECT_EQ(original.routing_scope(), scope);
    EXPECT_EQ(updated.routing_scope(), scope);
    EXPECT_FALSE(original.without_discovery());
    EXPECT_TRUE(updated.without_discovery());
    EXPECT_EQ(updated.seed_hosts(), (std::vector<std::string>{"other"}));
}

TEST(AlternatorConfig, MatchesRustDefaultsAndExplicitAuthModes) {
    const auto config = AlternatorConfig::builder().build();
    EXPECT_EQ(config.region(), "us-east-1");
    EXPECT_TRUE(config.optimize_headers());
    EXPECT_FALSE(config.requires_auth());
    EXPECT_FALSE(config.credentials_provider());
    EXPECT_FALSE(config.key_route_affinity().is_enabled());
    EXPECT_EQ(config.routing_scope(), RoutingScope::from_cluster());
    EXPECT_THROW(AlternatorConfig::builder().allow_no_auth().require_auth(), std::invalid_argument);
    EXPECT_THROW(AlternatorConfig::builder().require_auth().allow_no_auth(), std::invalid_argument);
}

TEST(AlternatorConfig, RejectsInvalidTransportAndDiscoverySettings) {
    EXPECT_THROW((void)AlternatorConfig::builder().port(0).build(), std::invalid_argument);
    EXPECT_THROW((void)AlternatorConfig::builder().scheme("ftp").build(), std::invalid_argument);
    EXPECT_THROW((void)AlternatorConfig::builder().region("").build(), std::invalid_argument);
    EXPECT_THROW((void)AlternatorConfig::builder().active_interval(std::chrono::milliseconds{0}).build(), std::invalid_argument);
    EXPECT_THROW((void)AlternatorConfig::builder().idle_interval(std::chrono::milliseconds{-1}).build(), std::invalid_argument);
    EXPECT_THROW((void)AlternatorConfig::builder().discovery_timeout(std::chrono::milliseconds{0}).build(), std::invalid_argument);
}

TEST(AlternatorConfig, AffinityBuilderUsesRustNamesAndCopiesMetadata) {
    auto affinity = KeyRouteAffinityConfig::builder().with_type(KeyRouteAffinityType::Rmw)
        .with_pk_info("orders", "id").build();
    const auto config = AlternatorConfig::builder().key_route_affinity(affinity).build();
    EXPECT_TRUE(config.key_route_affinity().is_enabled());
    EXPECT_EQ(config.key_route_affinity().affinity_type(), KeyRouteAffinityType::Rmw);
    EXPECT_EQ(config.key_route_affinity().pk_info_per_table().at("orders"), "id");
    const auto simple = AlternatorConfig::builder().key_route_affinity(KeyRouteAffinityType::AnyWrite).build();
    EXPECT_EQ(simple.key_route_affinity().affinity_type(), KeyRouteAffinityType::AnyWrite);
}

TEST(AlternatorConfig, RoutingFallbacksAppendAndLeaveOriginalUnchanged) {
    const auto first = RoutingScope::from_rack("A", "r1");
    const auto second = RoutingScope::from_rack("A", "r2");
    const auto tail = RoutingScope::from_datacenter("A").with_fallback(RoutingScope::from_cluster());
    EXPECT_EQ(first.with_fallback(second).with_fallback(tail),
        first.with_fallback(second.with_fallback(tail)));
    EXPECT_NE(first, first.with_fallback(second));
    EXPECT_EQ(RoutingScope::from_rack("", "r1"), RoutingScope::from_cluster());
    EXPECT_EQ(RoutingScope::from_rack("A", ""), RoutingScope::from_datacenter("A"));
}

TEST(AlternatorConfig, TemporaryAffinityMetadataOwnsItsStorage) {
    using Metadata = std::map<std::string, std::string>;
    static_assert(std::is_same_v<decltype(std::declval<const KeyRouteAffinityConfig&>().pk_info_per_table()),
                                const Metadata&>);
    static_assert(std::is_same_v<decltype(std::declval<KeyRouteAffinityConfig&&>().pk_info_per_table()), Metadata>);
    static_assert(std::is_same_v<decltype(std::declval<const KeyRouteAffinityConfig&&>().pk_info_per_table()), Metadata>);
    const auto config = AlternatorConfig::builder().key_route_affinity(
        KeyRouteAffinityConfig::builder().with_pk_info("orders", "id").build()).build();
    const auto& metadata = config.key_route_affinity().pk_info_per_table();
    EXPECT_EQ(metadata.at("orders"), "id");
    for (const auto& [table, key] : config.key_route_affinity().pk_info_per_table()) {
        EXPECT_EQ(table, "orders");
        EXPECT_EQ(key, "id");
    }
}

TEST(AlternatorConfig, CompressionConfigurationUsesRustNames) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    const auto config = AlternatorConfig::builder()
        .request_compression(RequestCompression::enabled(CompressionAlgorithm::Deflate, CompressionLevel::fast(), 0))
        .response_compression(ResponseCompression::enabled_many({ResponseCompressionAlgorithm::Gzip,
            ResponseCompressionAlgorithm::Gzip, ResponseCompressionAlgorithm::Deflate}))
        .build();
    EXPECT_TRUE(config.request_compression().is_enabled());
    EXPECT_TRUE(config.response_compression().is_enabled());
    const auto updated = config.to_builder().request_compression(RequestCompression::disabled())
        .response_compression(ResponseCompression::disabled()).build();
    EXPECT_FALSE(updated.request_compression().is_enabled());
    EXPECT_FALSE(updated.response_compression().is_enabled());
#endif
    EXPECT_THROW((void)CompressionLevel(10), std::invalid_argument);
}

TEST(AlternatorConfig, RejectsUrlSyntaxInSeedHosts) {
    for (const auto& host : {"expected.example@other.example", "node\\other", "[node]", "[]", "node%40other",
                             "node:8080", "http://node", "node/path", "node?query", "node#fragment", ""}) {
        EXPECT_THROW((void)AlternatorConfig::builder().seed_hosts({host}).build(), std::invalid_argument) << host;
    }
    EXPECT_NO_THROW((void)AlternatorConfig::builder().seed_hosts({"node.example", "127.0.0.1", "::1", "[::1]"}).build());
    EXPECT_EQ(AlternatorConfig::builder().seed_hosts({"[::1]"}).build().seed_hosts(),
              (std::vector<std::string>{"::1"}));
    for (const auto& host : {std::string("::1\0/path", 9), std::string("[::1\0/path]", 11)}) {
        EXPECT_THROW((void)AlternatorConfig::builder().seed_hosts({host}).build(), std::invalid_argument);
    }
}
