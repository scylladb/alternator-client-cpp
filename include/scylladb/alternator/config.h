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
#include <string>
#include <vector>
#include <utility>

namespace Aws::Auth {
class AWSCredentialsProvider;
}
namespace Aws::Client {
class RetryStrategy;
}

#include <scylladb/alternator/key_route_affinity.h>
#include <scylladb/alternator/node_health.h>
#include <scylladb/alternator/routing_scope.h>

#ifndef SCYLLADB_ALTERNATOR_CLIENT_CPP_VERSION
#define SCYLLADB_ALTERNATOR_CLIENT_CPP_VERSION "devel"
#endif

namespace scylladb::alternator {

struct Credentials {
    std::string access_key_id;
    std::string secret_access_key;
};

class HttpContentEncodingDecoder {
public:
    virtual ~HttpContentEncodingDecoder() = default;

    [[nodiscard]] virtual std::vector<std::string> AcceptedResponseEncodings() const = 0;
    [[nodiscard]] virtual std::string Decode(std::string body, const std::string& content_encoding) const = 0;
};

class HttpRequestCompressor {
public:
    virtual ~HttpRequestCompressor() = default;

    [[nodiscard]] virtual std::string ContentEncoding() const = 0;
    // Returns false to leave the request uncompressed, for example when
    // input_size is below an implementation-defined minimum.
    [[nodiscard]] virtual bool Compress(std::istream& input, std::uint64_t input_size, std::ostream& output) const = 0;
};

class ZlibContentEncodingDecoder final : public HttpContentEncodingDecoder {
public:
    explicit ZlibContentEncodingDecoder(std::vector<std::string> accepted_response_encodings = {"gzip", "deflate"});

    [[nodiscard]] std::vector<std::string> AcceptedResponseEncodings() const override;
    [[nodiscard]] std::string Decode(std::string body, const std::string& content_encoding) const override;

private:
    std::vector<std::string> accepted_response_encodings_;
};

class ZlibRequestCompressor final : public HttpRequestCompressor {
public:
    explicit ZlibRequestCompressor(std::uint64_t min_size_bytes = 1024, int level = -1, std::string encoding = "gzip");

    [[nodiscard]] std::string ContentEncoding() const override;
    [[nodiscard]] bool Compress(std::istream& input, std::uint64_t input_size, std::ostream& output) const override;

private:
    std::uint64_t min_size_bytes_ = 0;
    int level_ = -1;
    std::string encoding_;
};

struct HeaderOptimizationContext {
    bool credentials_configured = false;
    bool user_agent_configured = false;
};

class HeaderOptimization {
public:
    virtual ~HeaderOptimization() = default;

    [[nodiscard]] virtual std::vector<std::string> AllowedHeaders(const HeaderOptimizationContext& context) const = 0;
};

class DefaultHeaderOptimization final : public HeaderOptimization {
public:
    [[nodiscard]] std::vector<std::string> AllowedHeaders(const HeaderOptimizationContext& context) const override;
};

class HeaderAllowlistOptimization final : public HeaderOptimization {
public:
    explicit HeaderAllowlistOptimization(std::vector<std::string> allowed_headers);

    [[nodiscard]] std::vector<std::string> AllowedHeaders(const HeaderOptimizationContext& context) const override;

private:
    std::vector<std::string> allowed_headers_;
};

enum class CompressionAlgorithm { Gzip, Deflate };
enum class ResponseCompressionAlgorithm { Gzip, Deflate };

class CompressionLevel {
public:
    explicit CompressionLevel(int value = -1);
    static CompressionLevel fast() { return CompressionLevel(1); }
    static CompressionLevel best() { return CompressionLevel(9); }
    static CompressionLevel none() { return CompressionLevel(0); }
    [[nodiscard]] int value() const { return value_; }

private:
    int value_;
};

class RequestCompression {
public:
    static RequestCompression enabled(CompressionAlgorithm algorithm, CompressionLevel level, std::uint64_t threshold);
    static RequestCompression disabled() { return RequestCompression(nullptr); }
    [[nodiscard]] bool is_enabled() const { return bool(compressor_); }

private:
    friend class AlternatorBuilder;
    friend class AlternatorConfig;
    explicit RequestCompression(std::shared_ptr<HttpRequestCompressor> compressor)
        : compressor_(std::move(compressor)) {}
    std::shared_ptr<HttpRequestCompressor> compressor_;
};

class ResponseCompression {
public:
    static ResponseCompression enabled(ResponseCompressionAlgorithm algorithm);
    static ResponseCompression enabled_many(std::vector<ResponseCompressionAlgorithm> algorithms);
    static ResponseCompression enabled_all();
    static ResponseCompression disabled() { return ResponseCompression({}); }
    [[nodiscard]] bool is_enabled() const { return !decoders_.empty(); }

private:
    friend class AlternatorBuilder;
    friend class AlternatorConfig;
    explicit ResponseCompression(std::vector<std::shared_ptr<HttpContentEncodingDecoder>> decoders)
        : decoders_(std::move(decoders)) {}
    std::vector<std::shared_ptr<HttpContentEncodingDecoder>> decoders_;
};

namespace detail {

struct Config {
    std::vector<std::string> seed_hosts;
    bool without_discovery = false;
    bool anonymous_credentials = false;
    bool preserve_signatures = false;
    bool require_auth = false;
    bool explicit_no_auth = false;
    std::shared_ptr<Aws::Auth::AWSCredentialsProvider> credentials_provider;
    std::shared_ptr<Aws::Client::RetryStrategy> retry_strategy;
    std::string transport_id;
    std::uint16_t port = 8080;
    std::string scheme = "http";
    detail::RoutingScopePtr routing_scope = detail::NewClusterScope();
    // The AWS SDK requires a non-empty region for client configuration,
    // signing scope, and diagnostics. Alternator routing ignores this value,
    // so the default is only a placeholder. Set it to the deployment or
    // Scylla Cloud region when SDK logs, traces, or metrics should show a
    // meaningful region.
    std::string aws_region = "default-alb-region";
    Credentials credentials;

    std::chrono::milliseconds nodes_list_update_period{std::chrono::seconds(1)};
    std::chrono::milliseconds idle_nodes_list_update_period{std::chrono::minutes(1)};
    std::chrono::milliseconds http_client_timeout{0};
    std::chrono::milliseconds connect_timeout{1000};
    std::chrono::milliseconds discovery_timeout{1000};

    bool verify_ssl = true;
    std::string ca_file;
    std::string client_certificate_file;
    std::string client_private_key_file;
    bool tls_session_cache_enabled = true;
    std::uint32_t tls_session_cache_size = 1024;
    std::chrono::seconds tls_session_timeout{86400};

    unsigned max_connections = 100;
    bool reuse_discovery_connections = true;
    std::shared_ptr<HttpRequestCompressor> request_compressor;
    std::vector<std::shared_ptr<HttpContentEncodingDecoder>> content_encoding_decoders;
    std::string user_agent = "scylladb-alternator-client-cpp/" SCYLLADB_ALTERNATOR_CLIENT_CPP_VERSION;
    std::shared_ptr<HeaderOptimization> header_optimization;

    NodeHealthStoreConfig node_health;
    KeyRouteAffinityConfig key_route_affinity;
};

} // namespace detail

class AlternatorBuilder;
class AlternatorClient;

// Declarative configuration. Each client constructed from it owns independent
// discovery state. Use to_builder() to derive a different configuration.
class AlternatorConfig {
public:
    static AlternatorBuilder builder();
    [[nodiscard]] AlternatorBuilder to_builder() const;
    [[nodiscard]] const std::vector<std::string>& seed_hosts() const { return settings_.seed_hosts; }
    [[nodiscard]] const std::string& scheme() const { return settings_.scheme; }
    [[nodiscard]] std::uint16_t port() const { return settings_.port; }
    [[nodiscard]] const std::string& region() const { return settings_.aws_region; }
    [[nodiscard]] std::chrono::milliseconds active_interval() const { return settings_.nodes_list_update_period; }
    [[nodiscard]] std::chrono::milliseconds idle_interval() const { return settings_.idle_nodes_list_update_period; }
    [[nodiscard]] std::chrono::milliseconds discovery_timeout() const { return settings_.discovery_timeout; }
    [[nodiscard]] bool without_discovery() const { return settings_.without_discovery; }
    [[nodiscard]] bool requires_auth() const { return settings_.require_auth; }
    [[nodiscard]] std::shared_ptr<Aws::Auth::AWSCredentialsProvider> credentials_provider() const {
        return settings_.credentials_provider;
    }
    [[nodiscard]] const std::string& user_agent() const { return settings_.user_agent; }
    [[nodiscard]] RequestCompression request_compression() const {
        return RequestCompression(settings_.request_compressor);
    }
    [[nodiscard]] ResponseCompression response_compression() const {
        return ResponseCompression(settings_.content_encoding_decoders);
    }
    [[nodiscard]] KeyRouteAffinityConfig key_route_affinity() const {
        return KeyRouteAffinityConfig(settings_.key_route_affinity);
    }
    [[nodiscard]] const RoutingScope& routing_scope() const { return routing_scope_; }
    [[nodiscard]] bool optimize_headers() const { return bool(settings_.header_optimization); }

private:
    friend class AlternatorBuilder;
    friend class AlternatorClient;
    friend class AlternatorLiveNodes;
    [[nodiscard]] detail::Config discovery_settings() const;
    AlternatorConfig() = default;
    detail::Config settings_;
    RoutingScope routing_scope_ = RoutingScope::from_cluster();
};

class AlternatorBuilder {
public:
    AlternatorBuilder();
    [[nodiscard]] AlternatorConfig build() const;
    AlternatorBuilder& seed_hosts(std::vector<std::string> value) { return set_seed_hosts(std::move(value)); }
    AlternatorBuilder& set_seed_hosts(std::vector<std::string> value) {
        config_.settings_.seed_hosts = std::move(value);
        return *this;
    }
    AlternatorBuilder& scheme(std::string value) { return set_scheme(std::move(value)); }
    AlternatorBuilder& set_scheme(std::string value) {
        config_.settings_.scheme = std::move(value);
        return *this;
    }
    AlternatorBuilder& port(std::uint16_t value) { return set_port(std::move(value)); }
    AlternatorBuilder& set_port(std::uint16_t value) {
        config_.settings_.port = std::move(value);
        return *this;
    }
    AlternatorBuilder& region(std::string value) { return set_region(std::move(value)); }
    AlternatorBuilder& set_region(std::string value) {
        config_.settings_.aws_region = std::move(value);
        return *this;
    }
    AlternatorBuilder& active_interval(std::chrono::milliseconds value) {
        return set_active_interval(std::move(value));
    }
    AlternatorBuilder& set_active_interval(std::chrono::milliseconds value) {
        config_.settings_.nodes_list_update_period = std::move(value);
        return *this;
    }
    AlternatorBuilder& idle_interval(std::chrono::milliseconds value) { return set_idle_interval(std::move(value)); }
    AlternatorBuilder& set_idle_interval(std::chrono::milliseconds value) {
        config_.settings_.idle_nodes_list_update_period = std::move(value);
        return *this;
    }
    AlternatorBuilder& discovery_timeout(std::chrono::milliseconds value) {
        return set_discovery_timeout(std::move(value));
    }
    AlternatorBuilder& set_discovery_timeout(std::chrono::milliseconds value) {
        config_.settings_.discovery_timeout = std::move(value);
        return *this;
    }
    AlternatorBuilder& credentials_provider(std::shared_ptr<Aws::Auth::AWSCredentialsProvider> value) {
        return set_credentials_provider(std::move(value));
    }
    AlternatorBuilder& set_credentials_provider(std::shared_ptr<Aws::Auth::AWSCredentialsProvider> value) {
        config_.settings_.credentials_provider = std::move(value);
        return *this;
    }
    AlternatorBuilder& user_agent(std::string value) { return set_user_agent(std::move(value)); }
    AlternatorBuilder& set_user_agent(std::string value) {
        config_.settings_.user_agent = std::move(value);
        return *this;
    }
    AlternatorBuilder& request_compression(std::shared_ptr<HttpRequestCompressor> value) {
        return set_request_compression(std::move(value));
    }
    AlternatorBuilder& set_request_compression(std::shared_ptr<HttpRequestCompressor> value) {
        config_.settings_.request_compressor = std::move(value);
        return *this;
    }
    AlternatorBuilder& response_compression(std::vector<std::shared_ptr<HttpContentEncodingDecoder>> value) {
        return set_response_compression(std::move(value));
    }
    AlternatorBuilder& set_response_compression(std::vector<std::shared_ptr<HttpContentEncodingDecoder>> value) {
        config_.settings_.content_encoding_decoders = std::move(value);
        return *this;
    }
    AlternatorBuilder& key_route_affinity(KeyRouteAffinityConfig value) {
        return set_key_route_affinity(std::move(value));
    }
    AlternatorBuilder& set_key_route_affinity(KeyRouteAffinityConfig value) {
        config_.settings_.key_route_affinity = std::move(value.settings_);
        return *this;
    }
    AlternatorBuilder& retry_config(std::shared_ptr<Aws::Client::RetryStrategy> value) {
        return set_retry_config(std::move(value));
    }
    AlternatorBuilder& set_retry_config(std::shared_ptr<Aws::Client::RetryStrategy> value) {
        config_.settings_.retry_strategy = std::move(value);
        return *this;
    }
    AlternatorBuilder& connect_timeout(std::chrono::milliseconds value) {
        return set_connect_timeout(std::move(value));
    }
    AlternatorBuilder& set_connect_timeout(std::chrono::milliseconds value) {
        config_.settings_.connect_timeout = std::move(value);
        return *this;
    }
    AlternatorBuilder& timeout_config(std::chrono::milliseconds value) { return set_timeout_config(std::move(value)); }
    AlternatorBuilder& set_timeout_config(std::chrono::milliseconds value) {
        config_.settings_.http_client_timeout = std::move(value);
        return *this;
    }
    AlternatorBuilder& verify_ssl(bool value) { return set_verify_ssl(std::move(value)); }
    AlternatorBuilder& set_verify_ssl(bool value) {
        config_.settings_.verify_ssl = std::move(value);
        return *this;
    }
    AlternatorBuilder& ca_file(std::string value) { return set_ca_file(std::move(value)); }
    AlternatorBuilder& set_ca_file(std::string value) {
        config_.settings_.ca_file = std::move(value);
        return *this;
    }
    AlternatorBuilder& client_certificate_file(std::string value) {
        return set_client_certificate_file(std::move(value));
    }
    AlternatorBuilder& set_client_certificate_file(std::string value) {
        config_.settings_.client_certificate_file = std::move(value);
        return *this;
    }
    AlternatorBuilder& client_private_key_file(std::string value) {
        return set_client_private_key_file(std::move(value));
    }
    AlternatorBuilder& set_client_private_key_file(std::string value) {
        config_.settings_.client_private_key_file = std::move(value);
        return *this;
    }
    AlternatorBuilder& max_connections(unsigned value) { return set_max_connections(std::move(value)); }
    AlternatorBuilder& set_max_connections(unsigned value) {
        config_.settings_.max_connections = std::move(value);
        return *this;
    }
    AlternatorBuilder& reuse_discovery_connections(bool value) {
        return set_reuse_discovery_connections(std::move(value));
    }
    AlternatorBuilder& set_reuse_discovery_connections(bool value) {
        config_.settings_.reuse_discovery_connections = std::move(value);
        return *this;
    }
    AlternatorBuilder& node_health(NodeHealthStoreConfig value) { return set_node_health(std::move(value)); }
    AlternatorBuilder& set_node_health(NodeHealthStoreConfig value) {
        config_.settings_.node_health = std::move(value);
        return *this;
    }
    AlternatorBuilder& request_compression(RequestCompression value) {
        return set_request_compression(std::move(value));
    }
    AlternatorBuilder& set_request_compression(RequestCompression value) {
        return request_compression(std::move(value.compressor_));
    }
    AlternatorBuilder& response_compression(ResponseCompression value) {
        return set_response_compression(std::move(value));
    }
    AlternatorBuilder& set_response_compression(ResponseCompression value) {
        return response_compression(std::move(value.decoders_));
    }
    AlternatorBuilder& routing_scope(RoutingScope value);
    AlternatorBuilder& set_routing_scope(RoutingScope value) { return routing_scope(std::move(value)); }
    AlternatorBuilder& optimize_headers(bool value);
    AlternatorBuilder& set_optimize_headers(bool value) { return optimize_headers(value); }
    AlternatorBuilder& without_user_agent() { return user_agent({}); }
    AlternatorBuilder& set_without_user_agent() { return without_user_agent(); }
    AlternatorBuilder& without_discovery() { return set_without_discovery(true); }
    AlternatorBuilder& set_without_discovery(bool value) {
        config_.settings_.without_discovery = value;
        return *this;
    }
    AlternatorBuilder& require_auth() { return set_require_auth(true); }
    AlternatorBuilder& set_require_auth(bool value);
    AlternatorBuilder& allow_no_auth();
    AlternatorBuilder& set_allow_no_auth() { return allow_no_auth(); }

private:
    friend class AlternatorConfig;
    explicit AlternatorBuilder(AlternatorConfig config) : config_(std::move(config)) {}
    AlternatorConfig config_;
};

namespace detail {
void ValidateConfig(const Config& config);
} // namespace detail

} // namespace scylladb::alternator
