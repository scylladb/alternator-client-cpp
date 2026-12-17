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

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <scylladb/alternator/config.h>
#include <scylladb/alternator/detail/discovery_config.h>
#include <scylladb/alternator/detail/key_route_affinity_config.h>
#include <scylladb/alternator/detail/node_health_config.h>
#include <scylladb/alternator/detail/routing_scope.h>
#include <scylladb/alternator/detail/config_issues.h>
#include <scylladb/alternator/detail/tls_config.h>

namespace scylladb::alternator::detail {

// Storage behind AlternatorConfig and the settings consumed by discovery and
// the transport. Field names match the AlternatorBuilder setters. Not part of
// the stable API.
struct Config {
    std::vector<std::string> seed_hosts;
    Scheme scheme = Scheme::Http;
    // AlternatorBuilder::build() sets it to the scheme's default unless port_set.
    std::uint16_t port = 8080;
    bool port_set = false;
    // Alternator ignores it; signed requests carry it in their credential
    // scope.
    std::string region;
    RoutingScopePtr routing_scope = NewClusterScope();
    DiscoveryConfig discovery;
    std::chrono::milliseconds connect_timeout{1000};
    // Unset means none. The discovery client gets discovery.timeout here.
    std::optional<std::chrono::milliseconds> request_timeout{std::chrono::seconds(10)};

    Auth auth = Auth::none();
    RetryPolicy retry_policy = RetryPolicy::sdk_default();
    TlsConfig tls;

    std::uint32_t max_connections = 100;
    std::string user_agent = "scylladb-alternator-client-cpp/" SCYLLADB_ALTERNATOR_CLIENT_CPP_VERSION;
    // Disabled here so that tests building a Config directly send every SDK
    // header; AlternatorConfig::builder() starts from enabled().
    HeaderOptimization header_optimization = HeaderOptimization::disabled();
    RequestCompression request_compression = RequestCompression::disabled();
    ResponseCompression response_compression = ResponseCompression::disabled();
    KeyRouteAffinityConfig key_route_affinity;
    // Disabled whenever discovery is. AlternatorBuilder::build() sets it from
    // discovery unless node_health_set.
    NodeHealthConfig node_health;
    bool node_health_set = false;
};

// Storage behind Auth; empty for Auth::none().
struct AuthSettings {
    std::string access_key_id;
    std::string secret_access_key;
    std::string session_token;
};

// Storage behind HeaderOptimization.
struct HeaderOptimizationSettings {
    alternator::HeaderOptimization::Kind kind = alternator::HeaderOptimization::Kind::Disabled;
    // Null for Kind::Disabled.
    std::shared_ptr<const HeaderOptimizationPolicy> policy;
    // The headers given to allowlist(); empty for the other kinds.
    std::vector<std::string> allowlist;
};

// Storage behind RequestCompression and RequestCompressionBuilder, which
// ignores kind and compressor.
struct RequestCompressionSettings {
    alternator::RequestCompression::Kind kind = alternator::RequestCompression::Kind::Disabled;
    CompressionAlgorithm algorithm = CompressionAlgorithm::Gzip;
    CompressionLevel level = CompressionLevel::default_level();
    std::uint64_t min_size = 1024;
    // Null for Kind::Disabled.
    std::shared_ptr<const RequestCompressor> compressor;
};

// Storage behind ResponseCompression.
struct ResponseCompressionSettings {
    alternator::ResponseCompression::Kind kind = alternator::ResponseCompression::Kind::Disabled;
    // The algorithms given to enabled(), without duplicates; empty for the
    // other kinds.
    std::vector<CompressionAlgorithm> algorithms;
    // Empty for Kind::Disabled.
    std::vector<std::shared_ptr<const ResponseDecoder>> decoders;
};

// Compares the settings AlternatorConfig exposes, configured_port() and
// configured_node_health() included.
bool operator==(const Config& lhs, const Config& rhs);

enum class ConfigUse {
    // Everything AlternatorBuilder::build() accepts and AlternatorClient needs.
    Client,
    // Settings detail::NewLiveNodes() reads: no seed host, authentication,
    // region or header checks, and zero intervals allowed to turn background
    // refreshes off.
    Discovery,
};

// The only place an AlternatorConfig is validated. Throws one ConfigError
// holding every rejected setting.
void ValidateConfig(const Config& config, ConfigUse use);

const char* SchemeName(Scheme scheme);
std::uint16_t DefaultPort(Scheme scheme);

// The library's only way into the private parts of the public configuration
// types, which all befriend it. Not part of the stable API.
struct ConfigAccess {
    // The storage behind a value type with a settings_ member.
    template <typename T>
    static const auto& settings(const T& value) {
        return *value.settings_;
    }
    template <typename T>
    static const auto& settings_ptr(const T& value) {
        return value.settings_;
    }
    // Calls a private constructor.
    template <typename T, typename... Args>
    static T make(Args&&... args) {
        return T(std::forward<Args>(args)...);
    }

    static std::shared_ptr<Aws::Client::RetryStrategy> new_retry_strategy(const RetryPolicy& policy) {
        return policy.new_strategy();
    }
    // The codecs and header policy a value uses, built-in ones included.
    static const std::shared_ptr<const HeaderOptimizationPolicy>& policy(const HeaderOptimization& value) {
        return value.settings_->policy;
    }
    static const std::shared_ptr<const RequestCompressor>& compressor(const RequestCompression& value) {
        return value.settings_->compressor;
    }
    static const std::vector<std::shared_ptr<const ResponseDecoder>>& decoders(const ResponseCompression& value) {
        return value.settings_->decoders;
    }

    static RoutingScopePtr routing_scope(const alternator::RoutingScope& scope) { return scope.internal(); }
    static alternator::RoutingScope routing_scope(const RoutingScopePtr& scope) {
        return alternator::RoutingScope::from_internal(scope);
    }

    // The settings a /localnodes client uses: discovery.timeout bounds each request.
    static Config discovery_settings(const AlternatorConfig& config);
};

} // namespace scylladb::alternator::detail
