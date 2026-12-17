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
#include <scylladb/alternator/detail/config.h>
#include <scylladb/alternator/detail/zlib_compression.h>

#include <gtest/gtest.h>

#include <optional>
#include <sstream>
#include <string>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

using namespace scylladb::alternator;
using namespace std::chrono_literals;

namespace {

template <typename T>
std::string Str(const T& value) {
    std::ostringstream out;
    out << value;
    return out.str();
}

AlternatorBuilder Builder() {
    return AlternatorConfig::builder().seed_hosts({"node1"});
}

class IdentityDecoder final : public ResponseDecoder {
public:
    [[nodiscard]] std::vector<std::string> accepted_encodings() const override { return {"x-identity"}; }
    [[nodiscard]] std::string decode(std::string body, const std::string&) const override { return body; }
};

class CopyCompressor final : public RequestCompressor {
public:
    [[nodiscard]] std::string content_encoding() const override { return "x-copy"; }
    [[nodiscard]] bool compress(std::istream&, std::uint64_t, std::ostream&) const override { return false; }
};

} // namespace

TEST(Config, DefaultUserAgentUsesProjectVersion) {
    const detail::Config config;

    EXPECT_EQ(
        config.user_agent,
        std::string("scylladb-alternator-client-cpp/") + SCYLLADB_ALTERNATOR_CLIENT_CPP_VERSION);
    EXPECT_NE(config.user_agent, "scylladb-alternator-client-cpp/devel");
}

TEST(Config, DetailAndBuilderDefaultsAgree) {
    const detail::Config settings;
    const auto config = Builder().build();
    EXPECT_EQ(config.region(), settings.region);
    EXPECT_EQ(config.port(), settings.port);
    EXPECT_EQ(config.scheme(), settings.scheme);
    EXPECT_EQ(config.user_agent(), settings.user_agent);
    EXPECT_EQ(config.connect_timeout(), settings.connect_timeout);
    EXPECT_EQ(config.request_timeout(), settings.request_timeout);
    EXPECT_EQ(config.max_connections(), settings.max_connections);
}

// The defaults documented on the AlternatorBuilder and sub-builder setters.
TEST(AlternatorConfig, DefaultsMatchTheirDocumentation) {
    const auto config = Builder().build();
    EXPECT_EQ(config.scheme(), Scheme::Http);
    EXPECT_EQ(config.port(), 8080);
    EXPECT_EQ(config.region(), "");
    EXPECT_EQ(config.routing_scope(), RoutingScope::from_cluster());
    EXPECT_EQ(config.connect_timeout(), 1s);
    EXPECT_EQ(config.request_timeout(), 10s);
    EXPECT_EQ(config.auth(), Auth::none());
    EXPECT_FALSE(config.auth().is_signed());
    EXPECT_EQ(config.retry_policy(), RetryPolicy::sdk_default());
    EXPECT_EQ(config.max_connections(), 100U);
    EXPECT_EQ(config.header_optimization(), HeaderOptimization::enabled());
    EXPECT_EQ(config.request_compression(), RequestCompression::disabled());
    EXPECT_EQ(config.response_compression(), ResponseCompression::disabled());
    EXPECT_EQ(config.key_route_affinity(), KeyRouteAffinityConfig::disabled());
    EXPECT_EQ(config.node_health(), NodeHealthConfig::enabled());

    const auto discovery = config.discovery();
    EXPECT_EQ(discovery, DiscoveryConfig::enabled());
    EXPECT_TRUE(discovery.is_enabled());
    EXPECT_EQ(discovery.active_interval(), 1s);
    EXPECT_EQ(discovery.idle_interval(), 1min);
    EXPECT_EQ(discovery.timeout(), 1s);
    EXPECT_TRUE(discovery.reuse_connections());

    const auto tls = config.tls();
    EXPECT_EQ(tls, TlsConfig::defaults());
    EXPECT_EQ(tls.trust(), TlsTrust::system());
    EXPECT_TRUE(tls.trust().verifies_peer());
    EXPECT_EQ(tls.client_identity(), TlsClientIdentity::none());
    EXPECT_FALSE(tls.client_identity().is_set());
    EXPECT_EQ(tls.session_cache(), TlsSessionCache::enabled());
    EXPECT_EQ(tls.session_cache().size(), 1024U);
    EXPECT_EQ(tls.session_cache().timeout(), 24h);

    const auto health = NodeHealthConfig::enabled();
    EXPECT_TRUE(health.is_enabled());
    EXPECT_EQ(health.consecutive_server_error_threshold(), 3U);
    EXPECT_EQ(health.quarantine_success_threshold(), 3U);
    EXPECT_EQ(health.down_node_probe_period(), 30s);
    EXPECT_EQ(health.quarantine_traffic_interval(), 10U);

    const auto affinity = KeyRouteAffinityConfig::builder().build();
    EXPECT_TRUE(affinity.is_enabled());
    EXPECT_EQ(affinity.type(), KeyRouteAffinityType::Rmw);
    EXPECT_TRUE(affinity.partition_keys().empty());
    EXPECT_EQ(affinity.partition_key_discovery_attempts(), 3U);
    EXPECT_EQ(affinity.partition_key_discovery_initial_backoff(), 100ms);
}

TEST(AlternatorConfig, ValueGettersShareTheConfiguration) {
    const auto config = Builder().key_route_affinity(
        KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw).partition_key("orders", "id").build()).build();
    EXPECT_EQ(&config.key_route_affinity().partition_keys(), &config.key_route_affinity().partition_keys());
    EXPECT_EQ(&config.tls().trust(), &config.tls().trust());
    EXPECT_EQ(&config.auth(), &config.auth());
}

TEST(AlternatorConfig, HeaderOptimizationMustKeepRequiredHeaders) {
    class Policy final : public HeaderOptimizationPolicy {
    public:
        explicit Policy(std::vector<std::string> headers) : headers_(std::move(headers)) {}
        [[nodiscard]] std::vector<std::string> allowed_headers(const HeaderOptimizationContext&) const override {
            return headers_;
        }

    private:
        std::vector<std::string> headers_;
    };
    const auto custom = [](std::vector<std::string> headers) {
        return HeaderOptimization::custom(std::make_shared<const Policy>(std::move(headers)));
    };
    EXPECT_NO_THROW((void)Builder().header_optimization(custom({"host", "x-amz-target", "content-length"})).build());
    EXPECT_THROW((void)Builder().header_optimization(custom({"Host", "X-Amz-Target"})).build(), std::invalid_argument);
    EXPECT_THROW((void)Builder().header_optimization(custom({})).build(), std::invalid_argument);
    // Response compression needs Accept-Encoding.
    const auto decoder = ResponseCompression::custom({std::make_shared<IdentityDecoder>()});
    EXPECT_THROW((void)Builder().header_optimization(custom({"Host", "X-Amz-Target", "Content-Length"}))
                     .response_compression(decoder).build(), std::invalid_argument);
    EXPECT_NO_THROW((void)Builder().header_optimization(
        custom({"Host", "X-Amz-Target", "Content-Length", "Accept-Encoding"})).response_compression(decoder).build());
    EXPECT_NO_THROW((void)Builder().header_optimization(HeaderOptimization::enabled()).response_compression(decoder)
                        .build());
    EXPECT_NO_THROW((void)Builder().header_optimization(HeaderOptimization::disabled()).response_compression(decoder)
                        .build());
}

TEST(AlternatorConfig, BuilderAndToBuilderKeepIndependentSnapshots) {
    const auto scope = RoutingScope::from_rack("dc1", "rack1")
        .with_fallback(RoutingScope::from_datacenter("dc1"))
        .with_fallback(RoutingScope::from_cluster());
    const auto discovery = DiscoveryConfig::builder().active_interval(500ms).idle_interval(30s).build();
    auto builder = AlternatorConfig::builder();
    const auto original = builder.seed_hosts({"node1", "node2"})
        .port(8043).scheme(Scheme::Https).region("eu-central-1")
        .routing_scope(scope).discovery(discovery).build();
    builder.seed_hosts({"different"}).port(9000);
    const auto copy = builder;
    builder.port(9001);
    EXPECT_EQ(copy.build().port(), 9000);
    const auto updated = original.to_builder().seed_hosts({"other"}).discovery(DiscoveryConfig::disabled()).build();
    EXPECT_EQ(original.seed_hosts(), (std::vector<std::string>{"node1", "node2"}));
    EXPECT_EQ(original.port(), 8043);
    EXPECT_EQ(original.region(), "eu-central-1");
    EXPECT_EQ(original.scheme(), Scheme::Https);
    EXPECT_EQ(original.discovery().active_interval(), 500ms);
    EXPECT_EQ(original.discovery().idle_interval(), 30s);
    EXPECT_EQ(original.routing_scope(), scope);
    EXPECT_EQ(updated.routing_scope(), scope);
    EXPECT_TRUE(original.discovery().is_enabled());
    EXPECT_FALSE(updated.discovery().is_enabled());
    EXPECT_EQ(updated.seed_hosts(), (std::vector<std::string>{"other"}));
}

TEST(AlternatorConfig, GettersReturnEverySetting) {
    const auto health = NodeHealthConfig::builder().quarantine_traffic_interval(7).build();
    const auto optimization = HeaderOptimization::allowlist({"Host", "X-Amz-Target", "Content-Length"});
    const auto discovery = DiscoveryConfig::builder().timeout(33ms).reuse_connections(false).build();
    const auto tls = TlsConfig::builder().trust(TlsTrust::ca_file("ca.pem"))
        .client_identity(TlsClientIdentity::files("cert.pem", "key.pem"))
        .session_cache(TlsSessionCache::builder().size(16).timeout(60s).build()).build();
    const auto config = Builder()
        .connect_timeout(11ms).request_timeout(22ms).discovery(discovery).auth(Auth::none()).tls(tls)
        .max_connections(5).user_agent("agent").header_optimization(optimization).node_health(health).build();
    EXPECT_EQ(config.connect_timeout(), 11ms);
    EXPECT_EQ(config.request_timeout(), 22ms);
    EXPECT_EQ(config.discovery(), discovery);
    EXPECT_EQ(config.discovery().timeout(), 33ms);
    EXPECT_FALSE(config.discovery().reuse_connections());
    EXPECT_EQ(config.auth(), Auth::none());
    EXPECT_EQ(config.tls(), tls);
    EXPECT_TRUE(config.tls().trust().verifies_peer());
    EXPECT_FALSE(Builder().tls(TlsConfig::builder().trust(TlsTrust::insecure()).build()).build()
        .tls().trust().verifies_peer());
    EXPECT_EQ(config.tls().trust().kind(), TlsTrust::Kind::CaFile);
    EXPECT_EQ(config.tls().trust().ca_file(), "ca.pem");
    EXPECT_EQ(config.tls().trust().ca_pem(), "");
    EXPECT_EQ(config.tls().client_identity().kind(), TlsClientIdentity::Kind::Files);
    EXPECT_EQ(config.tls().client_identity().certificate_file(), "cert.pem");
    EXPECT_EQ(config.tls().client_identity().private_key_file(), "key.pem");
    EXPECT_EQ(config.tls().client_identity().private_key_pem(), "");
    EXPECT_EQ(config.tls().session_cache().size(), 16U);
    EXPECT_EQ(config.tls().session_cache().timeout(), 60s);
    EXPECT_EQ(config.max_connections(), 5U);
    EXPECT_EQ(config.user_agent(), "agent");
    EXPECT_EQ(config.header_optimization(), optimization);
    EXPECT_EQ(config.node_health(), health);
    EXPECT_FALSE(Builder().header_optimization(HeaderOptimization::disabled()).build().header_optimization().is_enabled());
    EXPECT_FALSE(Builder().tls(TlsConfig::builder().session_cache(TlsSessionCache::disabled()).build()).build()
        .tls().session_cache().is_enabled());
}

TEST(AlternatorConfig, DisabledValuesReturnNoSettings) {
    const auto cache = TlsSessionCache::disabled();
    EXPECT_FALSE(cache.is_enabled());
    EXPECT_EQ(cache.size(), std::nullopt);
    EXPECT_EQ(cache.timeout(), std::nullopt);

    const auto discovery = DiscoveryConfig::disabled();
    EXPECT_FALSE(discovery.is_enabled());
    EXPECT_EQ(discovery.active_interval(), std::nullopt);
    EXPECT_EQ(discovery.idle_interval(), std::nullopt);
    EXPECT_EQ(discovery.timeout(), std::nullopt);
    EXPECT_FALSE(discovery.reuse_connections());

    const auto health = NodeHealthConfig::disabled();
    EXPECT_FALSE(health.is_enabled());
    EXPECT_EQ(health.consecutive_server_error_threshold(), std::nullopt);
    EXPECT_EQ(health.quarantine_success_threshold(), std::nullopt);
    EXPECT_EQ(health.down_node_probe_period(), std::nullopt);
    EXPECT_EQ(health.quarantine_traffic_interval(), std::nullopt);

    const auto affinity = KeyRouteAffinityConfig::disabled();
    EXPECT_FALSE(affinity.is_enabled());
    EXPECT_EQ(affinity.type(), std::nullopt);
    EXPECT_TRUE(affinity.partition_keys().empty());
    EXPECT_EQ(affinity.partition_key_discovery_attempts(), std::nullopt);
    EXPECT_EQ(affinity.partition_key_discovery_initial_backoff(), std::nullopt);

    EXPECT_FALSE(RequestCompression::disabled().custom_compressor());
    EXPECT_TRUE(ResponseCompression::disabled().custom_decoders().empty());
    EXPECT_FALSE(HeaderOptimization::disabled().custom_policy());
    EXPECT_FALSE(detail::ConfigAccess::compressor(RequestCompression::disabled()));
    EXPECT_TRUE(detail::ConfigAccess::decoders(ResponseCompression::disabled()).empty());
    EXPECT_FALSE(detail::ConfigAccess::policy(HeaderOptimization::disabled()));
}

TEST(AlternatorConfig, FactoriesRejectNull) {
    EXPECT_THROW((void)HeaderOptimization::custom(nullptr), ConfigError);
    EXPECT_THROW((void)RequestCompression::custom(nullptr), ConfigError);
    EXPECT_THROW((void)ResponseCompression::custom({nullptr}), ConfigError);
    EXPECT_THROW((void)ResponseCompression::custom({std::make_shared<IdentityDecoder>(), nullptr}), ConfigError);
    EXPECT_THROW((void)RetryPolicy::per_client(nullptr), ConfigError);
    EXPECT_THROW((void)ResponseCompression::custom({}), ConfigError);
    EXPECT_THROW((void)ResponseCompression::enabled(std::vector<CompressionAlgorithm>{}), ConfigError);
    try {
        (void)RequestCompression::custom(nullptr);
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.field(), "request_compression");
    }
}

TEST(AlternatorConfig, RejectsInvalidTransportAndDiscoverySettings) {
    EXPECT_THROW((void)AlternatorConfig::builder().build(), std::invalid_argument);
    EXPECT_THROW((void)Builder().port(0).build(), std::invalid_argument);
    EXPECT_NO_THROW((void)Builder().region("").build());
    for (const auto* region : {"us/east", "us east", "us-east-1\r\nX-Injected: 1", "us.east"}) {
        EXPECT_THROW((void)Builder().region(region).build(), ConfigError) << region;
    }
    EXPECT_EQ(Builder().region("eu-central_1").build().region(), "eu-central_1");
    EXPECT_THROW((void)DiscoveryConfig::builder().active_interval(0ms).build(), std::invalid_argument);
    EXPECT_THROW((void)DiscoveryConfig::builder().idle_interval(-1ms).build(), std::invalid_argument);
    EXPECT_THROW((void)DiscoveryConfig::builder().timeout(0ms).build(), std::invalid_argument);
    EXPECT_THROW((void)Builder().connect_timeout(-1ms).build(), std::invalid_argument);
    EXPECT_THROW((void)Builder().connect_timeout(0ms).build(), std::invalid_argument);
    EXPECT_THROW((void)Builder().request_timeout(-1ms).build(), std::invalid_argument);
    EXPECT_THROW((void)Builder().request_timeout(0ms).build(), std::invalid_argument);
    EXPECT_EQ(Builder().request_timeout(5s).build().request_timeout(), 5s);
    EXPECT_EQ(Builder().request_timeout(5s).request_timeout(std::nullopt).build().request_timeout(), std::nullopt);
    EXPECT_NO_THROW((void)Builder().connect_timeout(1ms).build());
    EXPECT_THROW((void)Builder().max_connections(0).build(), std::invalid_argument);
    EXPECT_THROW((void)TlsSessionCache::builder().size(0).build(), std::invalid_argument);
    EXPECT_THROW((void)TlsSessionCache::builder().size(1).timeout(0s).build(), std::invalid_argument);
    EXPECT_EQ(TlsSessionCache::builder().size(1).timeout(1500ms).build().timeout(), 1500ms);
    EXPECT_THROW((void)Auth::static_credentials("", ""), std::invalid_argument);
}

TEST(AlternatorConfig, TlsFactoriesRejectIncompleteSettings) {
    EXPECT_THROW((void)TlsClientIdentity::files("cert.pem", ""), ConfigError);
    EXPECT_THROW((void)TlsClientIdentity::files("", "key.pem"), ConfigError);
    EXPECT_THROW((void)TlsTrust::ca_file(""), ConfigError);
    EXPECT_NO_THROW((void)TlsClientIdentity::files("cert.pem", "key.pem"));
}

// Files are read by libcurl when it connects, so build() accepts a path that
// does not exist yet.
TEST(AlternatorConfig, TlsFilesAreNotReadByBuild) {
    const auto tls = TlsConfig::builder().trust(TlsTrust::ca_file("/nonexistent/alternator-ca.pem"))
        .client_identity(TlsClientIdentity::files("/nonexistent/cert.pem", "/nonexistent/key.pem")).build();
    EXPECT_EQ(tls.trust().ca_file(), "/nonexistent/alternator-ca.pem");
    EXPECT_NO_THROW((void)Builder().scheme(Scheme::Https).tls(tls).build());
}

TEST(AlternatorConfig, TlsSettingsAreAcceptedAndKeptForPlainHttp) {
    const auto tls = TlsConfig::builder().trust(TlsTrust::ca_file("ca.pem"))
        .client_identity(TlsClientIdentity::files("cert.pem", "key.pem")).build();
    const auto http = Builder().scheme(Scheme::Http).tls(tls).build();
    EXPECT_EQ(http.tls(), tls);
    EXPECT_EQ(http.to_builder().scheme(Scheme::Https).build().tls(), tls);
}

TEST(AlternatorConfig, DisabledDiscoveryRejectsConflictingSettings) {
    const auto off = DiscoveryConfig::disabled();
    EXPECT_THROW((void)AlternatorConfig::builder().seed_hosts({"a", "b"}).discovery(off).build(),
                 std::invalid_argument);
    EXPECT_THROW((void)Builder().discovery(off).key_route_affinity(KeyRouteAffinityConfig::enabled(KeyRouteAffinityType::Rmw))
                     .build(), std::invalid_argument);
    EXPECT_THROW((void)Builder().discovery(off).node_health(NodeHealthConfig::enabled()).build(), std::invalid_argument);
    EXPECT_THROW((void)Builder().node_health(NodeHealthConfig::builder().quarantine_traffic_interval(2).build())
                     .discovery(off).build(), std::invalid_argument);
    EXPECT_NO_THROW((void)Builder().discovery(off).node_health(NodeHealthConfig::disabled()).build());

    // The default node health is turned off without an error, and comes back
    // when discovery is enabled again.
    const auto config = Builder().discovery(off).build();
    EXPECT_FALSE(config.node_health().is_enabled());
    EXPECT_TRUE(config.to_builder().discovery(DiscoveryConfig::enabled()).build().node_health().is_enabled());
}

TEST(AlternatorConfig, AffinityBuilderCopiesMetadata) {
    auto affinity = KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw)
        .partition_key("orders", "id").partition_key_discovery(5, 7ms).build();
    const auto config = Builder().key_route_affinity(affinity).build();
    EXPECT_TRUE(config.key_route_affinity().is_enabled());
    EXPECT_EQ(config.key_route_affinity(), affinity);
    EXPECT_EQ(config.key_route_affinity().type(), KeyRouteAffinityType::Rmw);
    EXPECT_EQ(config.key_route_affinity().partition_keys().at("orders"), "id");
    EXPECT_EQ(config.key_route_affinity().partition_key_discovery_attempts(), 5U);
    EXPECT_EQ(config.key_route_affinity().partition_key_discovery_initial_backoff(), 7ms);
    const auto simple =
        Builder().key_route_affinity(KeyRouteAffinityConfig::enabled(KeyRouteAffinityType::AnyWrite)).build();
    EXPECT_EQ(simple.key_route_affinity().type(), KeyRouteAffinityType::AnyWrite);
    EXPECT_EQ(KeyRouteAffinityConfig::disabled(), KeyRouteAffinityConfig::disabled());
    static_assert(!std::is_convertible_v<KeyRouteAffinityType, KeyRouteAffinityConfig>);
}

TEST(AlternatorConfig, AffinityBuilderValidatesOnlyInBuild) {
    EXPECT_THROW((void)KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw).partition_key_discovery(0, 0ms).build(),
                 std::invalid_argument);
    EXPECT_THROW((void)KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw).partition_key_discovery(1, -1ms).build(),
                 std::invalid_argument);
    for (const auto& [table, key] : {std::pair{"", "id"}, std::pair{"orders", ""}}) {
        auto builder = KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw);
        EXPECT_NO_THROW(builder.partition_key(table, key));
        EXPECT_THROW((void)builder.build(), std::invalid_argument);
    }
    auto conflicting = KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw);
    EXPECT_NO_THROW(conflicting.partition_key("orders", "id").partition_key("orders", "pk"));
    EXPECT_THROW((void)conflicting.build(), std::invalid_argument);
    EXPECT_NO_THROW((void)KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw).partition_key("orders", "id")
        .partition_key("orders", "id").build());
}

TEST(AlternatorConfig, AffinityBuilderCopiesAreIndependent) {
    auto builder = KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw).partition_key("orders", "id");
    const auto first = builder.build();
    auto copy = builder;
    copy.partition_key("users", "user_id");
    builder.partition_key_discovery(1, 0ms);
    EXPECT_EQ(first.partition_keys().size(), 1U);
    EXPECT_EQ(builder.build().partition_keys().size(), 1U);
    EXPECT_EQ(copy.build().partition_keys().size(), 2U);
    EXPECT_EQ(copy.build().partition_key_discovery_attempts(), 3U);
    auto moved = std::move(copy);
    EXPECT_EQ(moved.build().partition_keys().size(), 2U);
}

TEST(AlternatorConfig, NodeHealthBuilderValidatesAndKeepsSettings) {
    const auto health = NodeHealthConfig::builder().consecutive_server_error_threshold(1)
        .quarantine_success_threshold(2).down_node_probe_period(std::nullopt).quarantine_traffic_interval(4).build();
    EXPECT_TRUE(health.is_enabled());
    EXPECT_EQ(health.consecutive_server_error_threshold(), 1U);
    EXPECT_EQ(health.quarantine_success_threshold(), 2U);
    EXPECT_EQ(health.down_node_probe_period(), std::nullopt);
    EXPECT_EQ(NodeHealthConfig::builder().down_node_probe_period(5s).build().down_node_probe_period(), 5s);
    EXPECT_THROW((void)NodeHealthConfig::builder().down_node_probe_period(0ms).build(), std::invalid_argument);
    EXPECT_THROW((void)NodeHealthConfig::builder().down_node_probe_period(-1ms).build(), std::invalid_argument);
    EXPECT_EQ(health.quarantine_traffic_interval(), 4U);
    const auto config = Builder().node_health(health).build();
    EXPECT_EQ(config.node_health().quarantine_success_threshold(), 2U);
    EXPECT_FALSE(Builder().node_health(NodeHealthConfig::disabled()).build().node_health().is_enabled());
    EXPECT_THROW((void)NodeHealthConfig::builder().consecutive_server_error_threshold(0).build(),
                 std::invalid_argument);
    EXPECT_THROW((void)NodeHealthConfig::builder().quarantine_success_threshold(0).build(), std::invalid_argument);
    EXPECT_THROW((void)NodeHealthConfig::builder().quarantine_traffic_interval(0).build(), std::invalid_argument);
}

TEST(AlternatorConfig, SubBuilderCopiesAreIndependent) {
    auto discovery = DiscoveryConfig::builder().timeout(5ms);
    auto discovery_copy = discovery;
    discovery_copy.timeout(6ms);
    EXPECT_EQ(discovery.build().timeout(), 5ms);
    EXPECT_EQ(discovery_copy.build().timeout(), 6ms);

    auto tls = TlsConfig::builder().trust(TlsTrust::ca_file("a.pem"));
    auto tls_copy = tls;
    tls_copy.trust(TlsTrust::ca_file("b.pem"));
    EXPECT_EQ(tls.build().trust().ca_file(), "a.pem");
    EXPECT_EQ(tls_copy.build().trust().ca_file(), "b.pem");
    auto moved = std::move(tls);
    EXPECT_EQ(moved.build().trust().ca_file(), "a.pem");
}

TEST(AlternatorConfig, RetryPolicyKindAndAllowlistAreReadable) {
    EXPECT_EQ(RetryPolicy::sdk_default().kind(), RetryPolicy::Kind::SdkDefault);
    EXPECT_EQ(RetryPolicy::per_client([] { return nullptr; }).kind(), RetryPolicy::Kind::PerClient);
    std::ostringstream out;
    out << Builder().retry_policy(RetryPolicy::per_client([] { return nullptr; })).build();
    EXPECT_NE(out.str().find("retry_policy=per_client"), std::string::npos) << out.str();

    const std::vector<std::string> headers = {"Host", "X-Amz-Target", "Content-Length", "X-Custom"};
    EXPECT_EQ(HeaderOptimization::allowlist(headers).allowlist(), headers);
    EXPECT_EQ(HeaderOptimization::enabled().allowlist(), std::nullopt);
    EXPECT_EQ(HeaderOptimization::disabled().allowlist(), std::nullopt);
}

TEST(AlternatorConfig, TlsAcceptsPemAndMinimumVersion) {
    const std::string ca = "-----BEGIN CERTIFICATE-----\nca\n-----END CERTIFICATE-----\n";
    const std::string cert = "-----BEGIN CERTIFICATE-----\ncert\n-----END CERTIFICATE-----\n";
    const std::string key = "-----BEGIN PRIVATE KEY-----\nsecret-key\n-----END PRIVATE KEY-----\n";
    EXPECT_EQ(TlsConfig::defaults().min_version(), TlsVersion::Tls1_2);
    EXPECT_EQ(TlsConfig::builder().min_version(TlsVersion::Tls1_3).build().min_version(), TlsVersion::Tls1_3);
    EXPECT_NE(TlsConfig::builder().min_version(TlsVersion::Tls1_3).build(), TlsConfig::defaults());

    if (detail::CurlSupportsPemBlobs()) {
        const auto tls = TlsConfig::builder().trust(TlsTrust::ca_pem(ca))
            .client_identity(TlsClientIdentity::pem(cert, key)).build();
        EXPECT_EQ(tls.trust().kind(), TlsTrust::Kind::CaPem);
        EXPECT_EQ(tls.trust().ca_pem(), ca);
        EXPECT_TRUE(tls.trust().ca_file().empty());
        EXPECT_EQ(tls.client_identity().kind(), TlsClientIdentity::Kind::Pem);
        EXPECT_EQ(tls.client_identity().certificate_pem(), cert);
        EXPECT_EQ(tls.client_identity().private_key_pem(), key);
        EXPECT_TRUE(tls.client_identity().certificate_file().empty());
        EXPECT_EQ(tls.to_builder().build(), tls);
        EXPECT_NE(tls, TlsConfig::defaults());
        EXPECT_NE(TlsClientIdentity::pem(cert, key), TlsClientIdentity::pem(cert, key + "x"));
        EXPECT_EQ(TlsClientIdentity::pem(cert, key), TlsClientIdentity::pem(cert, key));
        const auto text = Str(tls);
        EXPECT_NE(text.find("trust=ca_pem"), std::string::npos) << text;
        EXPECT_NE(text.find("client_identity=pem"), std::string::npos) << text;
        EXPECT_EQ(text.find("secret-key"), std::string::npos) << text;
    } else {
        EXPECT_THROW((void)TlsTrust::ca_pem(ca), ConfigError);
        EXPECT_THROW((void)TlsClientIdentity::pem(cert, key), ConfigError);
    }

    const auto field_of = [](auto&& make) -> std::string {
        try {
            (void)make();
        } catch (const ConfigError& error) {
            return error.field();
        }
        return "none";
    };
    EXPECT_EQ(field_of([] { return TlsTrust::ca_pem("not pem"); }), "tls.trust");
    EXPECT_EQ(field_of([] { return TlsTrust::ca_file(""); }), "tls.trust");
    EXPECT_EQ(field_of([&] { return TlsClientIdentity::pem(cert, ""); }), "tls.client_identity");
    EXPECT_EQ(field_of([&] { return TlsClientIdentity::pem(cert, "not pem"); }), "tls.client_identity");
    EXPECT_EQ(field_of([] { return TlsClientIdentity::files("cert.pem", ""); }), "tls.client_identity");
}

TEST(AlternatorConfig, SubConfigsRoundTripThroughToBuilder) {
    const auto discovery = DiscoveryConfig::builder().active_interval(2s).idle_interval(3min).timeout(5ms)
        .reuse_connections(false).build();
    EXPECT_EQ(discovery.to_builder().build(), discovery);
    EXPECT_EQ(discovery.to_builder().timeout(6ms).build().idle_interval(), 3min);
    EXPECT_EQ(DiscoveryConfig::disabled().to_builder().build(), DiscoveryConfig::enabled());

    const auto tls = TlsConfig::builder().trust(TlsTrust::ca_file("ca.pem"))
        .client_identity(TlsClientIdentity::files("cert.pem", "key.pem"))
        .session_cache(TlsSessionCache::builder().size(8).build()).build();
    EXPECT_EQ(tls.to_builder().build(), tls);
    EXPECT_EQ(tls.to_builder().trust(TlsTrust::ca_file("other.pem")).build().client_identity().certificate_file(),
              "cert.pem");

    const auto cache = TlsSessionCache::builder().size(8).timeout(1min).build();
    EXPECT_EQ(cache.to_builder().build(), cache);
    EXPECT_EQ(TlsSessionCache::disabled().to_builder().build(), TlsSessionCache::enabled());

    const auto health = NodeHealthConfig::builder().quarantine_traffic_interval(2)
        .down_node_probe_period(std::nullopt).build();
    EXPECT_EQ(health.to_builder().build(), health);
    EXPECT_EQ(NodeHealthConfig::disabled().to_builder().build(), NodeHealthConfig::enabled());

    const auto affinity = KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::AnyWrite)
        .partition_key("orders", "id").partition_key_discovery(5, 7ms).build();
    EXPECT_EQ(affinity.to_builder().build(), affinity);
    const auto more = affinity.to_builder().partition_key("users", "uid").build();
    EXPECT_EQ(more.partition_keys().size(), 2U);
    EXPECT_EQ(more.type(), KeyRouteAffinityType::AnyWrite);
    EXPECT_THROW((void)affinity.to_builder().partition_key("orders", "other").build(), ConfigError);
    EXPECT_EQ(KeyRouteAffinityConfig::disabled().to_builder().build(), KeyRouteAffinityConfig::builder().build());
}

TEST(AlternatorConfig, PortFollowsSchemeUnlessSet) {
    EXPECT_EQ(Builder().build().port(), 8080);
    EXPECT_EQ(Builder().scheme(Scheme::Https).build().port(), 8043);
    EXPECT_EQ(Builder().scheme(Scheme::Https).scheme(Scheme::Http).build().port(), 8080);
    EXPECT_EQ(Builder().port(9000).scheme(Scheme::Https).build().port(), 9000);
    EXPECT_EQ(Builder().scheme(Scheme::Https).port(9000).build().port(), 9000);
    const auto https = Builder().scheme(Scheme::Https).build();
    EXPECT_EQ(https.to_builder().scheme(Scheme::Http).build().port(), 8080);
    const auto pinned = Builder().port(8043).build();
    EXPECT_EQ(pinned.to_builder().scheme(Scheme::Https).build().port(), 8043);
    EXPECT_EQ(pinned.to_builder().scheme(Scheme::Https).port(9000).build().port(), 9000);
}

// to_builder() keeps a set port or node health set, however it compares to
// the value build() would otherwise pick, and leaves the others following
// scheme and discovery. Equality tells them apart.
TEST(AlternatorConfig, ToBuilderKeepsWhatWasSet) {
    const auto implicit_port = Builder().build();
    const auto explicit_port = Builder().port(8080).build();
    EXPECT_EQ(implicit_port.port(), explicit_port.port());
    EXPECT_NE(implicit_port, explicit_port);
    EXPECT_EQ(implicit_port.to_builder().scheme(Scheme::Https).build().port(), 8043);
    EXPECT_EQ(explicit_port.to_builder().scheme(Scheme::Https).build().port(), 8080);
    const auto unpinned = explicit_port.to_builder().reset_port().build();
    EXPECT_EQ(unpinned, implicit_port);
    EXPECT_EQ(unpinned.to_builder().scheme(Scheme::Https).build().port(), 8043);

    const auto off = DiscoveryConfig::disabled();
    const auto implicit_health = Builder().build();
    const auto explicit_health = Builder().node_health(NodeHealthConfig::enabled()).build();
    EXPECT_EQ(implicit_health.node_health(), explicit_health.node_health());
    EXPECT_NE(implicit_health, explicit_health);
    EXPECT_EQ(explicit_health.to_builder().reset_node_health().build(), implicit_health);
    EXPECT_FALSE(implicit_health.to_builder().discovery(off).build().node_health().is_enabled());
    EXPECT_THROW((void)explicit_health.to_builder().discovery(off).build(), ConfigError);

    const auto disabled_health = Builder().discovery(off).node_health(NodeHealthConfig::disabled()).build();
    EXPECT_FALSE(disabled_health.to_builder().discovery(DiscoveryConfig::enabled()).build()
        .node_health().is_enabled());
    EXPECT_TRUE(Builder().discovery(off).build().to_builder().discovery(DiscoveryConfig::enabled()).build()
        .node_health().is_enabled());
}

TEST(AlternatorConfig, BuilderCopiesAndMovesStayIndependent) {
    auto builder = Builder().user_agent("first");
    auto copy = builder;
    copy.user_agent("second");
    EXPECT_EQ(builder.build().user_agent(), "first");
    EXPECT_EQ(copy.build().user_agent(), "second");
    auto moved = std::move(builder);
    EXPECT_EQ(moved.build().user_agent(), "first");
    // A moved-from builder stays usable.
    builder = Builder().user_agent("again");
    EXPECT_EQ(builder.build().user_agent(), "again");
    copy = moved;
    EXPECT_EQ(copy.build().user_agent(), "first");
}

TEST(AlternatorConfig, EqualityComparesEverySetting) {
    const auto config = Builder()
        .scheme(Scheme::Https).region("eu-west-1")
        .routing_scope(RoutingScope::from_datacenter("dc1").with_fallback(RoutingScope::from_cluster()))
        .discovery(DiscoveryConfig::builder().idle_interval(2min).build())
        .tls(TlsConfig::builder().trust(TlsTrust::ca_file("ca.pem")).build())
        .key_route_affinity(KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw)
            .partition_key("orders", "id").build())
        .node_health(NodeHealthConfig::builder().quarantine_traffic_interval(3).build())
        .build();
    EXPECT_EQ(config, config);
    EXPECT_EQ(config.to_builder().build(), config);
    EXPECT_EQ(Builder().build(), Builder().build());
    // A set port or node health differs from the same value followed from
    // scheme or discovery: to_builder() treats them differently.
    EXPECT_NE(Builder().port(8080).build(), Builder().build());
    EXPECT_NE(Builder().node_health(NodeHealthConfig::enabled()).build(), Builder().build());

    const std::vector<AlternatorBuilder> different = {
        config.to_builder().seed_hosts({"node2"}),
        config.to_builder().scheme(Scheme::Http),
        config.to_builder().port(9000),
        config.to_builder().region("eu-west-2"),
        config.to_builder().routing_scope(RoutingScope::from_datacenter("dc1")),
        config.to_builder().discovery(DiscoveryConfig::enabled()),
        config.to_builder().connect_timeout(2s),
        config.to_builder().request_timeout(2s),
        config.to_builder().tls(TlsConfig::defaults()),
        config.to_builder().max_connections(1),
        config.to_builder().user_agent("other"),
        config.to_builder().header_optimization(HeaderOptimization::disabled()),
        config.to_builder().request_compression(RequestCompression::custom(std::make_shared<CopyCompressor>())),
        config.to_builder().response_compression(ResponseCompression::custom({std::make_shared<IdentityDecoder>()})),
        config.to_builder().key_route_affinity(KeyRouteAffinityConfig::enabled(KeyRouteAffinityType::Rmw)),
        config.to_builder().node_health(NodeHealthConfig::enabled()),
        config.to_builder().retry_policy(RetryPolicy::per_client([] { return nullptr; })),
        config.to_builder().auth(Auth::static_credentials("access", "secret")),
    };
    for (std::size_t i = 0; i < different.size(); ++i) {
        EXPECT_NE(different[i].build(), config) << i;
    }
}

TEST(AlternatorConfig, ValueTypesCompareByValueOrIdentity) {
    EXPECT_EQ(DiscoveryConfig::disabled(), DiscoveryConfig::disabled());
    EXPECT_NE(DiscoveryConfig::disabled(), DiscoveryConfig::enabled());
    EXPECT_EQ(DiscoveryConfig::builder().build(), DiscoveryConfig::enabled());
    EXPECT_NE(DiscoveryConfig::builder().reuse_connections(false).build(), DiscoveryConfig::enabled());

    EXPECT_EQ(TlsConfig::builder().build(), TlsConfig::defaults());
    EXPECT_NE(TlsConfig::builder().trust(TlsTrust::insecure()).build(), TlsConfig::defaults());
    EXPECT_EQ(TlsTrust::ca_file("ca.pem"), TlsTrust::ca_file("ca.pem"));
    EXPECT_NE(TlsTrust::ca_file("ca.pem"), TlsTrust::ca_file("other.pem"));
    EXPECT_NE(TlsTrust::system(), TlsTrust::insecure());
    EXPECT_EQ(TlsClientIdentity::files("c", "k"), TlsClientIdentity::files("c", "k"));
    EXPECT_NE(TlsClientIdentity::files("c", "k"), TlsClientIdentity::none());
    EXPECT_EQ(TlsSessionCache::enabled(), TlsSessionCache::builder().size(1024).timeout(24h).build());
    EXPECT_NE(TlsSessionCache::enabled(), TlsSessionCache::disabled());
    EXPECT_NE(TlsSessionCache::builder().size(1).build(), TlsSessionCache::builder().size(2).build());

    EXPECT_EQ(NodeHealthConfig::builder().build(), NodeHealthConfig::enabled());
    EXPECT_NE(NodeHealthConfig::disabled(), NodeHealthConfig::enabled());
    EXPECT_NE(NodeHealthConfig::builder().consecutive_server_error_threshold(1).build(), NodeHealthConfig::enabled());

    EXPECT_EQ(KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw).build(),
              KeyRouteAffinityConfig::enabled(KeyRouteAffinityType::Rmw));
    EXPECT_NE(KeyRouteAffinityConfig::enabled(KeyRouteAffinityType::Rmw), KeyRouteAffinityConfig::disabled());
    EXPECT_NE(KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw).partition_key("t", "k").build(),
              KeyRouteAffinityConfig::enabled(KeyRouteAffinityType::Rmw));

    EXPECT_EQ(Auth::none(), Auth::none());
    EXPECT_EQ(Auth::static_credentials("a", "s"), Auth::static_credentials("a", "s"));
    EXPECT_NE(Auth::static_credentials("a", "s"), Auth::static_credentials("a", "t"));
    EXPECT_NE(Auth::static_credentials("a", "s"), Auth::static_credentials("a", "s", "token"));
    EXPECT_NE(Auth::static_credentials("a", "s"), Auth::none());
    EXPECT_EQ(HeaderOptimization::enabled(), HeaderOptimization::enabled());
    const std::vector<std::string> headers = {"Host", "X-Amz-Target", "Content-Length"};
    EXPECT_EQ(HeaderOptimization::allowlist(headers), HeaderOptimization::allowlist(headers));
    EXPECT_NE(HeaderOptimization::allowlist(headers), HeaderOptimization::enabled());
    EXPECT_NE(HeaderOptimization::allowlist(headers),
              HeaderOptimization::allowlist({"Host", "X-Amz-Target", "Content-Length", "X-Other"}));
    EXPECT_EQ(RetryPolicy::sdk_default(), RetryPolicy::sdk_default());
    const auto policy = RetryPolicy::per_client([] { return nullptr; });
    EXPECT_EQ(policy, policy);
    EXPECT_NE(policy, RetryPolicy::per_client([] { return nullptr; }));
    EXPECT_EQ(CompressionLevel::best(), CompressionLevel(9));
    EXPECT_NE(CompressionLevel::best(), CompressionLevel::fast());
}

TEST(AlternatorConfig, StreamsEverySettingWithoutSecrets) {
    std::ostringstream out;
    out << Builder().scheme(Scheme::Https).discovery(DiscoveryConfig::disabled())
        .routing_scope(RoutingScope::from_datacenter("dc1").with_fallback(RoutingScope::from_cluster()))
        .auth(Auth::static_credentials("AKID", "very-secret", "session-secret"))
        .tls(TlsConfig::builder().trust(TlsTrust::ca_file("ca.pem")).session_cache(TlsSessionCache::disabled()).build())
        .build();
    const auto text = out.str();
    for (const auto* expected : {"seed_hosts=[node1]", "scheme=https", "port=8043", "region=,",
                                 "routing_scope=Datacenter(dc=dc1) -> Cluster()", "discovery=disabled",
                                 "port=8043 (from scheme)", "request_timeout=10000ms",
                                 "auth=static_credentials{access_key_id=AKID}",
                                 "session_cache=disabled", "header_optimization=enabled",
                                 "request_compression=disabled", "response_compression=disabled",
                                 "key_route_affinity=disabled", "node_health=disabled (from discovery)"}) {
        EXPECT_NE(text.find(expected), std::string::npos) << expected << " in " << text;
    }
    EXPECT_NE(text.find("trust=ca_file{ca.pem}"), std::string::npos) << text;
    EXPECT_EQ(text.find("very-secret"), std::string::npos) << text;
    EXPECT_EQ(text.find("session-secret"), std::string::npos) << text;
    std::ostringstream enabled;
    enabled << Builder().build();
    EXPECT_NE(enabled.str().find("discovery={active_interval=1000ms"), std::string::npos) << enabled.str();
}


TEST(AlternatorConfig, ValueTypesStream) {
    EXPECT_EQ(Str(Scheme::Http), "http");
    EXPECT_EQ(Str(Scheme::Https), "https");
    EXPECT_EQ(Str(CompressionAlgorithm::Gzip), "gzip");
    EXPECT_EQ(Str(CompressionAlgorithm::Deflate), "deflate");
    EXPECT_EQ(Str(KeyRouteAffinityType::Rmw), "rmw");
    EXPECT_EQ(Str(KeyRouteAffinityType::AnyWrite), "any_write");
    EXPECT_EQ(Str(Auth::none()), "none");
    EXPECT_EQ(Str(Auth::static_credentials("AKID", "secret")), "static_credentials{access_key_id=AKID}");
    EXPECT_EQ(Str(TlsSessionCache::disabled()), "disabled");
    EXPECT_EQ(Str(TlsSessionCache::builder().size(8).timeout(2s).build()), "{size=8, timeout=2000ms}");
    EXPECT_EQ(Str(DiscoveryConfig::disabled()), "disabled");
    EXPECT_EQ(Str(DiscoveryConfig::enabled()),
              "{active_interval=1000ms, idle_interval=60000ms, timeout=1000ms, reuse_connections=true}");
    EXPECT_EQ(Str(TlsConfig::defaults()),
              "{trust=system, client_identity=none, min_version=tls1.2, "
              "session_cache={size=1024, timeout=86400000ms}}");
    EXPECT_EQ(Str(TlsTrust::insecure()), "insecure");
    EXPECT_EQ(Str(TlsTrust::ca_file("ca.pem")), "ca_file{ca.pem}");
    EXPECT_EQ(Str(TlsClientIdentity::files("c.pem", "k.pem")), "files{certificate=c.pem, private_key=k.pem}");
    EXPECT_EQ(Str(HeaderOptimization::disabled()), "disabled");
    EXPECT_EQ(Str(HeaderOptimization::enabled()), "enabled");
    EXPECT_EQ(Str(HeaderOptimization::allowlist({"Host", "X-Amz-Target", "Content-Length"})),
              "allowlist[Host, X-Amz-Target, Content-Length]");
    EXPECT_EQ(Str(RequestCompression::disabled()), "disabled");
    EXPECT_EQ(Str(RequestCompression::custom(std::make_shared<CopyCompressor>())), "custom");
    EXPECT_EQ(Str(ResponseCompression::disabled()), "disabled");
    EXPECT_EQ(Str(ResponseCompression::custom({std::make_shared<IdentityDecoder>()})), "custom");
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    EXPECT_EQ(Str(RequestCompression::enabled()), "{algorithm=gzip, level=-1, min_size=1024}");
    EXPECT_EQ(Str(ResponseCompression::enabled()), "[gzip, deflate]");
#endif
    EXPECT_EQ(Str(NodeHealthConfig::disabled()), "disabled");
    EXPECT_EQ(Str(NodeHealthConfig::builder().down_node_probe_period(std::nullopt).build()),
              "{consecutive_server_error_threshold=3, quarantine_success_threshold=3, down_node_probe_period=none, "
              "quarantine_traffic_interval=10}");
    EXPECT_EQ(Str(KeyRouteAffinityConfig::disabled()), "disabled");
    EXPECT_EQ(Str(KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw).partition_key("orders", "id").build()),
              "{type=rmw, partition_keys={orders:id}, partition_key_discovery_attempts=3, "
              "partition_key_discovery_initial_backoff=100ms}");
    EXPECT_EQ(Str(RoutingScope::from_rack("dc1", "r1").with_fallback(RoutingScope::from_cluster())),
              "Rack(dc=dc1, rack=r1) -> Cluster()");
}

TEST(AlternatorConfig, RoutingFallbacksAppendAndLeaveOriginalUnchanged) {
    const auto first = RoutingScope::from_rack("A", "r1");
    const auto second = RoutingScope::from_rack("A", "r2");
    const auto tail = RoutingScope::from_datacenter("A").with_fallback(RoutingScope::from_cluster());
    EXPECT_EQ(first.with_fallback(second).with_fallback(tail),
        first.with_fallback(second.with_fallback(tail)));
    EXPECT_NE(first, first.with_fallback(second));
    const auto chain = first.with_fallback(second).with_fallback(tail);
    EXPECT_EQ(Builder().routing_scope(chain).build().routing_scope(), chain);
}

TEST(AlternatorConfig, RoutingScopeRejectsEmptyNamesAndClusterFallbacks) {
    EXPECT_THROW((void)RoutingScope::from_datacenter(""), ConfigError);
    EXPECT_THROW((void)RoutingScope::from_rack("", "r1"), ConfigError);
    EXPECT_THROW((void)RoutingScope::from_rack("A", ""), ConfigError);
    EXPECT_THROW((void)RoutingScope::from_cluster().with_fallback(RoutingScope::from_datacenter("A")), ConfigError);
    const auto ends_in_cluster = RoutingScope::from_datacenter("A").with_fallback(RoutingScope::from_cluster());
    EXPECT_THROW((void)ends_in_cluster.with_fallback(RoutingScope::from_cluster()), ConfigError);
    try {
        (void)RoutingScope::from_datacenter("");
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.field(), "routing_scope");
    }
}

TEST(AlternatorConfig, RoutingScopeGetters) {
    const auto chain = RoutingScope::from_rack("A", "r1")
        .with_fallback(RoutingScope::from_datacenter("A")).with_fallback(RoutingScope::from_cluster());
    EXPECT_EQ(chain.datacenter(), "A");
    EXPECT_EQ(chain.rack(), "r1");
    const auto dc = chain.fallback();
    ASSERT_TRUE(dc.has_value());
    EXPECT_EQ(dc->datacenter(), "A");
    EXPECT_EQ(dc->rack(), "");
    const auto cluster = dc->fallback();
    ASSERT_TRUE(cluster.has_value());
    EXPECT_EQ(*cluster, RoutingScope::from_cluster());
    EXPECT_EQ(cluster->datacenter(), "");
    EXPECT_FALSE(cluster->fallback().has_value());
    EXPECT_EQ(Builder().routing_scope(chain).build().routing_scope().fallback(), dc);
}

TEST(AlternatorConfig, AffinityMetadataIsReturnedByReference) {
    using Metadata = std::map<std::string, std::string>;
    static_assert(std::is_same_v<decltype(std::declval<const KeyRouteAffinityConfig&>().partition_keys()),
                                const Metadata&>);
    const auto affinity = Builder().key_route_affinity(
        KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw).partition_key("orders", "id").build()).build().key_route_affinity();
    EXPECT_EQ(affinity.partition_keys().at("orders"), "id");
}

TEST(AlternatorConfig, CompressionConfiguration) {
    static_assert(std::is_same_v<decltype(RequestCompression::disabled().custom_compressor()),
                                 const std::shared_ptr<const RequestCompressor>&>);
    static_assert(std::is_same_v<decltype(ResponseCompression::disabled().custom_decoders()),
                                 const std::vector<std::shared_ptr<const ResponseDecoder>>&>);
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    const auto config = Builder()
        .request_compression(RequestCompression::builder().algorithm(CompressionAlgorithm::Deflate).level(CompressionLevel::fast()).min_size(0).build())
        .response_compression(ResponseCompression::enabled({CompressionAlgorithm::Gzip,
            CompressionAlgorithm::Gzip, CompressionAlgorithm::Deflate}))
        .build();
    EXPECT_TRUE(config.request_compression().is_enabled());
    EXPECT_EQ(config.request_compression().algorithm(), CompressionAlgorithm::Deflate);
    EXPECT_FALSE(config.request_compression().custom_compressor());
    EXPECT_EQ(detail::ConfigAccess::compressor(config.request_compression())->content_encoding(), "deflate");
    EXPECT_EQ(config.response_compression().algorithms(),
              (std::vector<CompressionAlgorithm>{CompressionAlgorithm::Gzip, CompressionAlgorithm::Deflate}));
    EXPECT_TRUE(config.response_compression().custom_decoders().empty());
    EXPECT_EQ(detail::ConfigAccess::decoders(config.response_compression()).at(0)->accepted_encodings(),
              (std::vector<std::string>{"gzip", "deflate"}));
    const auto updated = config.to_builder().request_compression(RequestCompression::disabled())
        .response_compression(ResponseCompression::disabled()).build();
    EXPECT_FALSE(updated.request_compression().is_enabled());
    EXPECT_FALSE(updated.response_compression().is_enabled());
    auto compressor = std::make_shared<const detail::ZlibRequestCompressor>();
    auto decoder = std::make_shared<const detail::ZlibContentEncodingDecoder>();
    const auto custom = Builder().request_compression(RequestCompression::custom(compressor))
        .response_compression(ResponseCompression::custom({decoder})).build();
    EXPECT_EQ(custom.request_compression().custom_compressor(), compressor);
    EXPECT_EQ(custom.response_compression().custom_decoders(),
              (std::vector<std::shared_ptr<const ResponseDecoder>>{decoder}));
    EXPECT_THROW((void)detail::ZlibRequestCompressor(0, 10), std::invalid_argument);

    const auto defaults = RequestCompression::enabled();
    EXPECT_TRUE(defaults.is_enabled());
    EXPECT_EQ(detail::ConfigAccess::compressor(defaults)->content_encoding(), "gzip");
    EXPECT_EQ(detail::ConfigAccess::compressor(RequestCompression::builder().build())->content_encoding(), "gzip");
    // A body below min_size stays uncompressed.
    std::istringstream small("tiny");
    std::ostringstream ignored;
    EXPECT_FALSE(detail::ConfigAccess::compressor(defaults)->compress(small, 4, ignored));
#endif
    EXPECT_EQ(CompressionLevel::default_level(), CompressionLevel());
    EXPECT_THROW((void)CompressionLevel(10), std::invalid_argument);
}

TEST(AlternatorConfig, RejectsMalformedSeedHosts) {
    for (const auto& host : {"expected.example@other.example", "node\\other", "[node]", "[]", "node%40other",
                             "node:8080", "http://node", "node/path", "node?query", "node#fragment", "",
                             "...", "-", "-node", "node-", "a..b", ".node", "node.", "999.1.1.1", "1.2.3",
                             "256.0.0.1", "[127.0.0.1]"}) {
        EXPECT_THROW((void)AlternatorConfig::builder().seed_hosts({host}).build(), std::invalid_argument) << host;
    }
    EXPECT_THROW((void)AlternatorConfig::builder().seed_hosts({std::string(64, 'a')}).build(), std::invalid_argument);
    EXPECT_NO_THROW((void)AlternatorConfig::builder().seed_hosts({
        "node.example", "127.0.0.1", "::1", "[::2]", "node_1.example", "123abc.example", "a-b", "localhost",
        std::string(63, 'a')}).build());
    for (const auto& hosts : std::vector<std::vector<std::string>>{
             {"node1", "node1"}, {"Node1", "node1"}, {"::1", "[::1]"}, {"::1", "0:0::1"}, {"10.0.0.1", "10.0.0.1"}}) {
        EXPECT_THROW((void)AlternatorConfig::builder().seed_hosts(hosts).build(), ConfigError) << hosts[1];
    }
    EXPECT_EQ(AlternatorConfig::builder().seed_hosts({"[::1]"}).build().seed_hosts(),
              (std::vector<std::string>{"::1"}));
    for (const auto& host : {std::string("::1\0/path", 9), std::string("[::1\0/path]", 11),
                             std::string("node\0x", 6)}) {
        EXPECT_THROW((void)AlternatorConfig::builder().seed_hosts({host}).build(), std::invalid_argument);
    }
}

TEST(AlternatorConfig, ErrorsNameTheRejectedField) {
    const auto field_of = [](auto&& build) -> std::string {
        try {
            build();
        } catch (const ConfigError& error) {
            return error.field();
        }
        return "<no error>";
    };
    EXPECT_EQ(field_of([] { (void)AlternatorConfig::builder().build(); }), "seed_hosts");
    EXPECT_EQ(field_of([] { (void)Builder().port(0).build(); }), "port");
    EXPECT_EQ(field_of([] { (void)Builder().region("a/b").build(); }), "region");
    EXPECT_EQ(field_of([] { (void)Builder().user_agent("agent\r\nX-Injected: 1").build(); }), "user_agent");
    EXPECT_EQ(field_of([] { (void)Builder().connect_timeout(0ms).build(); }), "connect_timeout");
    EXPECT_EQ(field_of([] { (void)Builder().request_timeout(0ms).build(); }), "request_timeout");
    EXPECT_EQ(field_of([] { (void)Builder().max_connections(0).build(); }), "max_connections");
    EXPECT_EQ(field_of([] { (void)DiscoveryConfig::builder().timeout(0ms).build(); }), "discovery.timeout");
    EXPECT_EQ(field_of([] { (void)DiscoveryConfig::builder().active_interval(2min).build(); }),
              "discovery.idle_interval");
    EXPECT_EQ(field_of([] { (void)TlsTrust::ca_file(""); }), "tls.trust");
    EXPECT_EQ(field_of([] { (void)TlsClientIdentity::files("cert.pem", ""); }), "tls.client_identity");
    EXPECT_EQ(field_of([] { (void)NodeHealthConfig::builder().quarantine_traffic_interval(0).build(); }),
              "node_health.quarantine_traffic_interval");
    EXPECT_EQ(field_of([] { (void)Builder().discovery(DiscoveryConfig::disabled())
                                .node_health(NodeHealthConfig::enabled()).build(); }),
              "node_health");
    EXPECT_EQ(field_of([] { (void)Auth::static_credentials("", "secret"); }), "auth");
    EXPECT_EQ(field_of([] { (void)CompressionLevel(10); }), "request_compression.level");
    // ConfigError stays catchable as std::invalid_argument.
    EXPECT_THROW((void)Builder().port(0).build(), std::invalid_argument);
}

TEST(AlternatorConfig, DiscoveryIdleIntervalMustNotBeShorterThanActive) {
    EXPECT_THROW((void)DiscoveryConfig::builder().active_interval(2s).idle_interval(1s).build(), ConfigError);
    EXPECT_NO_THROW((void)DiscoveryConfig::builder().active_interval(2s).idle_interval(2s).build());
}

TEST(AlternatorConfig, RejectsHeaderInjection) {
    EXPECT_THROW((void)Builder().user_agent("agent\r\nX-Injected: 1").build(), ConfigError);
    EXPECT_THROW((void)Builder().user_agent("agent\n").build(), ConfigError);
    EXPECT_THROW((void)Builder().user_agent(std::string("agent\0x", 7)).build(), ConfigError);
    EXPECT_THROW((void)Builder().user_agent("agent\x7f").build(), ConfigError);
    EXPECT_EQ(Builder().user_agent("agent\t1.0 (x)").build().user_agent(), "agent\t1.0 (x)");
    EXPECT_EQ(Builder().user_agent("").build().user_agent(), "");

    for (const auto* name : {"X-Bad\r\nX-Injected", "X Bad", "X-Bad:", "", "X-Bad\n"}) {
        EXPECT_THROW((void)HeaderOptimization::allowlist({"Host", "X-Amz-Target", "Content-Length", name}),
                     ConfigError) << name;
    }
    class Policy final : public HeaderOptimizationPolicy {
    public:
        [[nodiscard]] std::vector<std::string> allowed_headers(const HeaderOptimizationContext&) const override {
            return {"Host", "X-Amz-Target", "Content-Length", "X-Bad\r\nX-Injected: 1"};
        }
    };
    EXPECT_THROW((void)Builder().header_optimization(HeaderOptimization::custom(std::make_shared<Policy>())).build(),
                 ConfigError);

    EXPECT_THROW((void)Auth::static_credentials("AKID\r\n", "secret"), ConfigError);
    EXPECT_THROW((void)Auth::static_credentials("AKID", "secret\n"), ConfigError);
    EXPECT_THROW((void)Auth::static_credentials("AKID", "secret", "token\r\nX: 1"), ConfigError);
}

TEST(AlternatorConfig, AuthCopiesShareTheCredentials) {
    const auto auth = Auth::static_credentials("AKID", "secret", "token");
    const auto copy = auth;
    EXPECT_EQ(&copy.secret_access_key(), &auth.secret_access_key());
    const auto config = Builder().auth(auth).build();
    EXPECT_EQ(&config.auth().secret_access_key(), &auth.secret_access_key());
    static_assert(std::is_same_v<decltype(config.auth()), const Auth&>);
    EXPECT_EQ(auth, Auth::static_credentials("AKID", "secret", "token"));
    EXPECT_NE(auth, Auth::static_credentials("AKID", "secret", "other"));
    EXPECT_NE(auth, Auth::static_credentials("AKID", "other", "token"));
}

TEST(AlternatorConfig, CompressionSettingsAreReadableAndCompareByValue) {
    EXPECT_EQ(RequestCompression::disabled().kind(), RequestCompression::Kind::Disabled);
    EXPECT_EQ(RequestCompression::disabled().algorithm(), std::nullopt);
    const auto custom = RequestCompression::custom(std::make_shared<CopyCompressor>());
    EXPECT_EQ(custom.kind(), RequestCompression::Kind::Custom);
    EXPECT_TRUE(custom.is_enabled());
    EXPECT_EQ(custom.algorithm(), std::nullopt);
    EXPECT_EQ(custom.level(), std::nullopt);
    EXPECT_EQ(custom.min_size(), std::nullopt);
    EXPECT_EQ(custom, custom);
    EXPECT_NE(custom, RequestCompression::custom(std::make_shared<CopyCompressor>()));

    const auto decoder = std::make_shared<IdentityDecoder>();
    const auto custom_response = ResponseCompression::custom({decoder});
    EXPECT_EQ(custom_response.kind(), ResponseCompression::Kind::Custom);
    EXPECT_TRUE(custom_response.is_enabled());
    EXPECT_EQ(custom_response.algorithms(), std::nullopt);
    EXPECT_EQ(custom_response, ResponseCompression::custom({decoder}));
    EXPECT_NE(custom_response, ResponseCompression::custom({std::make_shared<IdentityDecoder>()}));
    EXPECT_EQ(ResponseCompression::disabled().kind(), ResponseCompression::Kind::Disabled);
    EXPECT_EQ(ResponseCompression::disabled().algorithms(), std::nullopt);
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    const auto request = RequestCompression::builder().algorithm(CompressionAlgorithm::Deflate)
        .level(CompressionLevel::best()).min_size(10).build();
    EXPECT_EQ(request.kind(), RequestCompression::Kind::Enabled);
    EXPECT_EQ(request.algorithm(), CompressionAlgorithm::Deflate);
    EXPECT_EQ(request.level(), CompressionLevel::best());
    EXPECT_EQ(request.min_size(), 10U);
    EXPECT_EQ(request.to_builder().build(), request);
    EXPECT_EQ(request.to_builder().min_size(11).build().algorithm(), CompressionAlgorithm::Deflate);
    EXPECT_NE(request.to_builder().min_size(11).build(), request);
    EXPECT_NE(request, RequestCompression::enabled());
    EXPECT_EQ(RequestCompression::enabled(), RequestCompression::enabled());
    EXPECT_EQ(RequestCompression::enabled(), RequestCompression::disabled().to_builder().build());
    EXPECT_EQ(RequestCompression::enabled(), custom.to_builder().build());
    EXPECT_EQ(RequestCompression::enabled().algorithm(), CompressionAlgorithm::Gzip);
    EXPECT_EQ(RequestCompression::enabled().level(), CompressionLevel::default_level());
    EXPECT_EQ(RequestCompression::enabled().min_size(), 1024U);

    EXPECT_EQ(ResponseCompression::enabled(), ResponseCompression::enabled());
    EXPECT_EQ(ResponseCompression::enabled().algorithms(),
              (std::vector<CompressionAlgorithm>{CompressionAlgorithm::Gzip, CompressionAlgorithm::Deflate}));
    EXPECT_EQ(ResponseCompression::enabled(CompressionAlgorithm::Deflate).algorithms(),
              std::vector<CompressionAlgorithm>{CompressionAlgorithm::Deflate});
    EXPECT_NE(ResponseCompression::enabled(), ResponseCompression::enabled(CompressionAlgorithm::Gzip));
    EXPECT_EQ(ResponseCompression::enabled({CompressionAlgorithm::Gzip, CompressionAlgorithm::Gzip}),
              ResponseCompression::enabled(CompressionAlgorithm::Gzip));

    // Two configurations written the same way compare equal.
    const auto make = [] {
        return Builder().request_compression(RequestCompression::enabled())
            .response_compression(ResponseCompression::enabled())
            .header_optimization(HeaderOptimization::allowlist(
                {"Host", "X-Amz-Target", "Content-Length", "Accept-Encoding", "Content-Encoding"}))
            .build();
    };
    EXPECT_EQ(make(), make());
#endif
}

// Setters return the builder they were called on, temporary or named.
TEST(AlternatorConfig, BuilderSettersReturnTheBuilder) {
    static_assert(std::is_same_v<decltype(AlternatorConfig::builder().port(1)), AlternatorBuilder&>);
    static_assert(std::is_same_v<decltype(DiscoveryConfig::builder().timeout(1ms)), DiscoveryConfigBuilder&>);
    static_assert(std::is_same_v<decltype(RequestCompression::builder().min_size(1)), RequestCompressionBuilder&>);
    static_assert(std::is_nothrow_destructible_v<AlternatorBuilder>);
    static_assert(std::is_move_constructible_v<AlternatorBuilder>);

    auto builder = AlternatorConfig::builder().seed_hosts({"node1"}).user_agent("chained");
    EXPECT_EQ(builder.build().user_agent(), "chained");
    auto& same = builder.user_agent("again");
    EXPECT_EQ(&same, &builder);
    EXPECT_EQ(DiscoveryConfig::builder().timeout(2s).build().timeout(), 2s);
}

// Builders come only from the static builder() of the type they build.
static_assert(!std::is_default_constructible_v<AlternatorBuilder>);
static_assert(!std::is_default_constructible_v<DiscoveryConfigBuilder>);
static_assert(!std::is_default_constructible_v<TlsConfigBuilder>);
static_assert(!std::is_default_constructible_v<NodeHealthConfigBuilder>);
static_assert(!std::is_default_constructible_v<RequestCompressionBuilder>);
static_assert(!std::is_default_constructible_v<TlsSessionCacheBuilder>);
static_assert(!std::is_default_constructible_v<TlsTrust>);
static_assert(!std::is_default_constructible_v<TlsClientIdentity>);
static_assert(!std::is_default_constructible_v<Auth>);
static_assert(!std::is_constructible_v<KeyRouteAffinityConfigBuilder, KeyRouteAffinityType>);
// Values that can be turned off have no default to guess at.
static_assert(!std::is_default_constructible_v<DiscoveryConfig>);
static_assert(!std::is_default_constructible_v<NodeHealthConfig>);
static_assert(!std::is_default_constructible_v<KeyRouteAffinityConfig>);
static_assert(!std::is_default_constructible_v<HeaderOptimization>);
static_assert(!std::is_default_constructible_v<RequestCompression>);
static_assert(!std::is_default_constructible_v<ResponseCompression>);

TEST(AlternatorConfig, BuildReportsEveryRejectedSetting) {
    try {
        (void)AlternatorConfig::builder()
            .seed_hosts({"node1", "http://node2", "NODE1"})
            .port(0)
            .region("eu/west")
            .connect_timeout(0ms)
            .max_connections(0)
            .discovery(DiscoveryConfig::disabled())
            .key_route_affinity(KeyRouteAffinityConfig::enabled(KeyRouteAffinityType::Rmw))
            .build();
        FAIL() << "build() accepted an invalid configuration";
    } catch (const ConfigError& error) {
        std::vector<std::pair<std::string, ConfigError::Code>> issues;
        for (const auto& issue : error.issues()) {
            issues.emplace_back(issue.field, issue.code);
            EXPECT_NE(std::string(error.what()).find(issue.message), std::string::npos) << error.what();
        }
        using Code = ConfigError::Code;
        EXPECT_EQ(issues, (std::vector<std::pair<std::string, Code>>{
                              {"seed_hosts", Code::Malformed},
                              {"seed_hosts", Code::Duplicate},
                              {"port", Code::OutOfRange},
                              {"region", Code::Malformed},
                              {"seed_hosts", Code::Conflict},
                              {"connect_timeout", Code::OutOfRange},
                              {"max_connections", Code::OutOfRange},
                              {"key_route_affinity", Code::Conflict},
                          }));
        EXPECT_EQ(error.field(), "seed_hosts");
        EXPECT_EQ(error.code(), Code::Malformed);
    }
}

TEST(AlternatorConfig, SubBuildersReportEveryRejectedSetting) {
    try {
        (void)NodeHealthConfig::builder().consecutive_server_error_threshold(0).quarantine_traffic_interval(0).build();
        FAIL() << "build() accepted an invalid node health configuration";
    } catch (const ConfigError& error) {
        ASSERT_EQ(error.issues().size(), 2U);
        EXPECT_EQ(error.issues()[0].field, "node_health.consecutive_server_error_threshold");
        EXPECT_EQ(error.issues()[1].field, "node_health.quarantine_traffic_interval");
    }
    try {
        (void)TlsSessionCache::builder().size(0).timeout(0ms).build();
        FAIL() << "build() accepted an invalid session cache";
    } catch (const ConfigError& error) {
        EXPECT_EQ(error.issues().size(), 2U);
    }
}

TEST(AlternatorConfig, ConfigErrorCodes) {
    const auto code_of = [](auto&& make) -> std::optional<ConfigError::Code> {
        try {
            (void)make();
        } catch (const ConfigError& error) {
            EXPECT_EQ(error.issues().size(), 1U);
            return error.code();
        }
        return std::nullopt;
    };
    using Code = ConfigError::Code;
    EXPECT_EQ(code_of([] { return AlternatorConfig::builder().build(); }), Code::Missing);
    EXPECT_EQ(code_of([] { return Builder().request_timeout(-1ms).build(); }), Code::OutOfRange);
    EXPECT_EQ(code_of([] { return Builder().user_agent("a\nb").build(); }), Code::Malformed);
    EXPECT_EQ(code_of([] { return Builder().seed_host("NODE1").build(); }), Code::Duplicate);
    EXPECT_EQ(code_of([] { return Builder().discovery(DiscoveryConfig::disabled())
                               .node_health(NodeHealthConfig::enabled()).build(); }),
              Code::Conflict);
    EXPECT_EQ(code_of([] { return Auth::static_credentials("", "secret"); }), Code::Missing);
    EXPECT_EQ(code_of([] { return CompressionLevel(10); }), Code::OutOfRange);
    EXPECT_EQ(code_of([] { return RoutingScope::from_cluster().with_fallback(RoutingScope::from_datacenter("dc")); }),
              Code::Conflict);
    EXPECT_EQ(Str(Code::OutOfRange), "out_of_range");
    EXPECT_EQ(Str(Code::Unsupported), "unsupported");

    const ConfigError empty{std::vector<ConfigError::Issue>{}};
    EXPECT_EQ(empty.issues().size(), 1U);
    const ConfigError copy = empty;
    EXPECT_EQ(&copy.issues(), &empty.issues());
}

TEST(AlternatorConfig, SeedHostAppends) {
    const auto config = AlternatorConfig::builder().seed_host("node1").seed_host("[::1]").build();
    EXPECT_EQ(config.seed_hosts(), (std::vector<std::string>{"node1", "::1"}));
    EXPECT_EQ(config.to_builder().seed_host("node3").build().seed_hosts().size(), 3U);
    EXPECT_EQ(Builder().seed_hosts({"node2"}).build().seed_hosts(), std::vector<std::string>{"node2"});
}

TEST(AlternatorConfig, ConfiguredPortAndNodeHealthAreReadable) {
    const auto defaults = Builder().build();
    EXPECT_EQ(defaults.port(), 8080);
    EXPECT_EQ(defaults.configured_port(), std::nullopt);
    EXPECT_EQ(defaults.configured_node_health(), std::nullopt);

    const auto health = NodeHealthConfig::builder().quarantine_traffic_interval(4).build();
    const auto set = Builder().port(8080).node_health(health).build();
    EXPECT_EQ(set.configured_port(), 8080);
    EXPECT_EQ(set.configured_node_health(), health);
    // Same getters otherwise, but the explicit settings survive to_builder().
    EXPECT_NE(set, Builder().node_health(health).build());
    EXPECT_EQ(set.to_builder().scheme(Scheme::Https).build().port(), 8080);
    EXPECT_EQ(defaults.to_builder().scheme(Scheme::Https).build().port(), 8043);
    EXPECT_EQ(set.to_builder().reset_port().reset_node_health().build(), defaults);
}

TEST(AlternatorConfig, ValueKindsNameTheirFactory) {
    EXPECT_EQ(HeaderOptimization::enabled().kind(), HeaderOptimization::Kind::Enabled);
    EXPECT_EQ(HeaderOptimization::disabled().kind(), HeaderOptimization::Kind::Disabled);
    EXPECT_EQ(HeaderOptimization::allowlist({"Host", "X-Amz-Target", "Content-Length"}).kind(),
              HeaderOptimization::Kind::Allowlist);
    EXPECT_EQ(HeaderOptimization::allowlist({"Host", "X-Amz-Target", "Content-Length"}).custom_policy(), nullptr);
    EXPECT_NE(HeaderOptimization::enabled(), HeaderOptimization::disabled());
    EXPECT_EQ(HeaderOptimization::enabled(), Builder().build().header_optimization());
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    EXPECT_EQ(RequestCompression::enabled().kind(), RequestCompression::Kind::Enabled);
    EXPECT_EQ(RequestCompression::enabled().custom_compressor(), nullptr);
    EXPECT_EQ(ResponseCompression::enabled().kind(), ResponseCompression::Kind::Enabled);
    EXPECT_TRUE(ResponseCompression::enabled().custom_decoders().empty());
    EXPECT_NE(ResponseCompression::enabled(), ResponseCompression::disabled());
#endif
}
