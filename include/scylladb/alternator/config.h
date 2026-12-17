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
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <scylladb/alternator/auth.h>
#include <scylladb/alternator/compression.h>
#include <scylladb/alternator/config_error.h>
#include <scylladb/alternator/detail/owned.h>
#include <scylladb/alternator/discovery_config.h>
#include <scylladb/alternator/header_optimization.h>
#include <scylladb/alternator/key_route_affinity_config.h>
#include <scylladb/alternator/node_health_config.h>
#include <scylladb/alternator/retry_policy.h>
#include <scylladb/alternator/routing_scope.h>
#include <scylladb/alternator/tls_config.h>
#include <scylladb/alternator/version.h>

namespace scylladb::alternator {

enum class Scheme { Http, Https };

// Writes "http" or "https".
std::ostream& operator<<(std::ostream& out, Scheme scheme);

namespace detail {
struct Config;
struct ConfigAccess;
} // namespace detail

class AlternatorBuilder;

// Immutable, validated configuration; cheap to copy. Each client constructed
// from it owns independent discovery state. Use to_builder() to derive a
// different configuration: a port or node health setting that was never set
// keeps following scheme() and discovery(), and one that was set stays as set.
class AlternatorConfig {
public:
    static AlternatorBuilder builder();
    [[nodiscard]] AlternatorBuilder to_builder() const;

    [[nodiscard]] const std::vector<std::string>& seed_hosts() const;
    [[nodiscard]] Scheme scheme() const;
    // The port in effect: the one set, or the scheme's default: 8080 for HTTP,
    // 8043 for HTTPS.
    [[nodiscard]] std::uint16_t port() const;
    // The port set with AlternatorBuilder::port(); unset when the port follows
    // the scheme, which to_builder() keeps.
    [[nodiscard]] std::optional<std::uint16_t> configured_port() const;
    [[nodiscard]] const std::string& region() const;
    [[nodiscard]] RoutingScope routing_scope() const;
    [[nodiscard]] DiscoveryConfig discovery() const;
    [[nodiscard]] std::chrono::milliseconds connect_timeout() const;
    // Unset when DynamoDB calls have no whole-request timeout.
    [[nodiscard]] std::optional<std::chrono::milliseconds> request_timeout() const;

    [[nodiscard]] const Auth& auth() const;
    [[nodiscard]] const RetryPolicy& retry_policy() const;
    [[nodiscard]] TlsConfig tls() const;

    [[nodiscard]] std::uint32_t max_connections() const;
    [[nodiscard]] const std::string& user_agent() const;
    [[nodiscard]] HeaderOptimization header_optimization() const;
    [[nodiscard]] RequestCompression request_compression() const;
    [[nodiscard]] ResponseCompression response_compression() const;
    [[nodiscard]] KeyRouteAffinityConfig key_route_affinity() const;
    // The node health settings in effect; always disabled when discovery is
    // disabled.
    [[nodiscard]] NodeHealthConfig node_health() const;
    // The value set with AlternatorBuilder::node_health(); unset when node
    // health follows discovery, which to_builder() keeps.
    [[nodiscard]] std::optional<NodeHealthConfig> configured_node_health() const;

    // Compares what the getters return. Retry policies, custom compressors,
    // decoders and header policies compare by identity.
    friend bool operator==(const AlternatorConfig& lhs, const AlternatorConfig& rhs);
    friend bool operator!=(const AlternatorConfig& lhs, const AlternatorConfig& rhs) { return !(lhs == rhs); }

private:
    friend struct detail::ConfigAccess;
    explicit AlternatorConfig(std::shared_ptr<const detail::Config> settings);
    std::shared_ptr<const detail::Config> settings_;
};

// Writes every setting on one line for logs, marking a port or node health
// setting that follows the scheme or discovery. Secrets and PEM text are never
// written; custom retry policies, compressors and header policies are shown
// only by kind.
std::ostream& operator<<(std::ostream& out, const AlternatorConfig& config);

class AlternatorBuilder {
public:
    AlternatorBuilder(const AlternatorBuilder& other);
    AlternatorBuilder(AlternatorBuilder&& other);
    AlternatorBuilder& operator=(const AlternatorBuilder& other);
    AlternatorBuilder& operator=(AlternatorBuilder&& other);
    ~AlternatorBuilder();

    // Validates every setting and throws one ConfigError listing every
    // rejected one; a returned configuration is always accepted by
    // AlternatorClient::from_conf().
    [[nodiscard]] AlternatorConfig build() const;

    // Hostnames or IP addresses, without scheme, port, path or user-info.
    // Required; a bracketed IPv6 literal is stored without its brackets.
    AlternatorBuilder& seed_hosts(std::vector<std::string> value);
    // Appends one host to seed_hosts.
    AlternatorBuilder& seed_host(std::string value);
    // Default Scheme::Http.
    AlternatorBuilder& scheme(Scheme value);
    // By default the port follows the scheme: 8080 for HTTP and 8043 for
    // HTTPS. Rejects zero at build().
    AlternatorBuilder& port(std::uint16_t value);
    // Forgets a port set with port(): the port follows the scheme again.
    AlternatorBuilder& reset_port();
    // Default empty: Alternator ignores the region, and the AWS SDK signs
    // with whatever is set. Letters, digits, '-' and '_' only.
    AlternatorBuilder& region(std::string value);
    // Default RoutingScope::from_cluster().
    AlternatorBuilder& routing_scope(RoutingScope value);
    // Default DiscoveryConfig::enabled(): /localnodes discovery every second
    // while active and every minute while idle, with a 1 second timeout.
    AlternatorBuilder& discovery(DiscoveryConfig value);
    // Connection timeout for discovery and DynamoDB requests. Default 1
    // second; must be positive.
    AlternatorBuilder& connect_timeout(std::chrono::milliseconds value);
    // Whole-request timeout for DynamoDB calls. Default 10 seconds;
    // std::nullopt for none. A set value must be positive.
    AlternatorBuilder& request_timeout(std::optional<std::chrono::milliseconds> value);

    // Default Auth::none(): unsigned requests. Signed requests use fixed
    // credentials; see Auth.
    AlternatorBuilder& auth(Auth value);
    // Default RetryPolicy::sdk_default().
    AlternatorBuilder& retry_policy(RetryPolicy value);
    // Default TlsConfig::defaults(). Ignored with Scheme::Http.
    AlternatorBuilder& tls(TlsConfig value);

    // Connection pool size for DynamoDB requests and cached discovery
    // connections. Default 100.
    AlternatorBuilder& max_connections(std::uint32_t value);
    // Default "scylladb-alternator-client-cpp/<version>"; an empty value sends
    // no User-Agent header. build() rejects control characters other than tab.
    AlternatorBuilder& user_agent(std::string value);
    // Default HeaderOptimization::enabled(). build() rejects a policy that
    // drops Host, X-Amz-Target or Content-Length, or Accept-Encoding while
    // response compression is enabled, and one that names a header that is
    // not an HTTP token.
    AlternatorBuilder& header_optimization(HeaderOptimization value);
    // Default RequestCompression::disabled(). An enabled value is rejected
    // with Auth::static_credentials().
    AlternatorBuilder& request_compression(RequestCompression value);
    // Default ResponseCompression::disabled().
    AlternatorBuilder& response_compression(ResponseCompression value);
    // Default KeyRouteAffinityConfig::disabled(). An enabled value requires
    // discovery.
    AlternatorBuilder& key_route_affinity(KeyRouteAffinityConfig value);
    // By default node health follows discovery: NodeHealthConfig::enabled()
    // with discovery and NodeHealthConfig::disabled() without it. An enabled
    // value set here requires discovery.
    AlternatorBuilder& node_health(NodeHealthConfig value);
    // Forgets a value set with node_health(): node health follows discovery
    // again.
    AlternatorBuilder& reset_node_health();

private:
    friend struct detail::ConfigAccess;
    explicit AlternatorBuilder(detail::Config settings);
    detail::Owned<detail::Config> settings_;
};

} // namespace scylladb::alternator
