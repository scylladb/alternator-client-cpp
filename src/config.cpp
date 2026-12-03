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

#include "http_compression.h"

#include <stdexcept>
#include <algorithm>
#include <arpa/inet.h>
#include <utility>

namespace scylladb::alternator {

std::vector<std::string> DefaultHeaderOptimization::AllowedHeaders(const HeaderOptimizationContext& context) const {
    std::vector<std::string> headers = {
        "Host", "X-Amz-Target", "Content-Length", "Accept-Encoding", "Content-Encoding",
    };
    if (context.credentials_configured) {
        headers.push_back("Authorization");
        headers.push_back("X-Amz-Date");
    }
    if (context.user_agent_configured) {
        headers.push_back("User-Agent");
    }
    return headers;
}

HeaderAllowlistOptimization::HeaderAllowlistOptimization(std::vector<std::string> allowed_headers)
    : allowed_headers_(std::move(allowed_headers)) {}

std::vector<std::string> HeaderAllowlistOptimization::AllowedHeaders(const HeaderOptimizationContext&) const {
    return allowed_headers_;
}

void detail::ValidateConfig(const detail::Config& config) {
    if (config.scheme != "http" && config.scheme != "https") {
        throw std::invalid_argument("scheme must be http or https");
    }
    if (config.port == 0) {
        throw std::invalid_argument("port must be > 0");
    }
    if (!config.routing_scope) {
        throw std::invalid_argument("routing_scope must not be null");
    }
    if (config.max_connections == 0) {
        throw std::invalid_argument("max_connections must be > 0");
    }
    (void)detail::BuildRequestContentEncodingValue(config.request_compressor);
    (void)detail::BuildAcceptEncodingValue(config.content_encoding_decoders);
    if (config.key_route_affinity.partition_key_discovery_attempts == 0) {
        throw std::invalid_argument("partition_key_discovery_attempts must be > 0");
    }
    if (config.key_route_affinity.partition_key_discovery_initial_backoff < std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("partition_key_discovery_initial_backoff must be >= 0");
    }
    if (config.tls_session_cache_enabled) {
        if (config.tls_session_cache_size == 0) {
            throw std::invalid_argument("tls_session_cache_size must be > 0 when TLS session cache is enabled");
        }
        if (config.tls_session_timeout <= std::chrono::seconds::zero()) {
            throw std::invalid_argument("tls_session_timeout must be > 0 when TLS session cache is enabled");
        }
    }
}

AlternatorBuilder AlternatorConfig::builder() {
    return AlternatorBuilder();
}
AlternatorBuilder AlternatorConfig::to_builder() const {
    return AlternatorBuilder(*this);
}

AlternatorBuilder::AlternatorBuilder() {
    config_.settings_.anonymous_credentials = true;
    config_.settings_.aws_region = "us-east-1";
    optimize_headers(true);
}

detail::Config AlternatorConfig::discovery_settings() const {
    auto settings = settings_;
    settings.http_client_timeout = settings.discovery_timeout;
    return settings;
}

AlternatorConfig AlternatorBuilder::build() const {
    detail::ValidateConfig(config_.settings_);
    auto result = config_;
    for (auto& host : result.settings_.seed_hosts) {
        std::string address = host;
        if (address.size() > 1 && address.front() == '[' && address.back() == ']') {
            address = address.substr(1, address.size() - 2);
        }
        in6_addr ipv6{};
        const bool is_ipv6 = host.find(':') != std::string::npos;
        const bool valid_hostname = !host.empty() && std::all_of(host.begin(), host.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        });
        if (host.find('\0') != std::string::npos ||
            (is_ipv6 ? inet_pton(AF_INET6, address.c_str(), &ipv6) != 1 : !valid_hostname)) {
            throw std::invalid_argument("seed_hosts must contain hostnames or IP addresses without URL user-info, a scheme, path or port");
        }
        host = std::move(address);
    }
    if (config_.discovery_timeout() <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("discovery_timeout must be positive");
    }
    if (config_.active_interval() <= std::chrono::milliseconds::zero() ||
        config_.idle_interval() <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("active_interval and idle_interval must be positive");
    }
    if (config_.region().empty()) {
        throw std::invalid_argument("region must not be empty");
    }
    return result;
}

AlternatorBuilder& AlternatorBuilder::routing_scope(RoutingScope value) {
    config_.settings_.routing_scope = value.internal();
    config_.routing_scope_ = std::move(value);
    return *this;
}

AlternatorBuilder& AlternatorBuilder::optimize_headers(bool value) {
    config_.settings_.header_optimization = value ? std::make_shared<DefaultHeaderOptimization>() : nullptr;
    return *this;
}

AlternatorBuilder& AlternatorBuilder::set_require_auth(bool value) {
    if (value && config_.settings_.explicit_no_auth) {
        throw std::invalid_argument("require_auth and allow_no_auth are mutually exclusive");
    }
    config_.settings_.require_auth = value;
    return *this;
}

AlternatorBuilder& AlternatorBuilder::allow_no_auth() {
    if (config_.requires_auth()) {
        throw std::invalid_argument("require_auth and allow_no_auth are mutually exclusive");
    }
    config_.settings_.explicit_no_auth = true;
    return *this;
}

CompressionLevel::CompressionLevel(int value) : value_(value) {
    if (value < -1 || value > 9) {
        throw std::invalid_argument("compression level must be between -1 and 9");
    }
}

RequestCompression RequestCompression::enabled(CompressionAlgorithm algorithm, CompressionLevel level,
                                               std::uint64_t threshold) {
    return RequestCompression(std::make_shared<ZlibRequestCompressor>(
        threshold, level.value(), algorithm == CompressionAlgorithm::Gzip ? "gzip" : "deflate"));
}

ResponseCompression ResponseCompression::enabled(ResponseCompressionAlgorithm algorithm) {
    return enabled_many({algorithm});
}

ResponseCompression ResponseCompression::enabled_many(std::vector<ResponseCompressionAlgorithm> algorithms) {
    if (algorithms.empty()) {
        return enabled_all();
    }
    std::vector<std::string> encodings;
    for (auto algorithm : algorithms) {
        const std::string encoding = algorithm == ResponseCompressionAlgorithm::Gzip ? "gzip" : "deflate";
        if (std::find(encodings.begin(), encodings.end(), encoding) == encodings.end()) {
            encodings.push_back(encoding);
        }
    }
    return ResponseCompression({std::make_shared<ZlibContentEncodingDecoder>(std::move(encodings))});
}

ResponseCompression ResponseCompression::enabled_all() {
    return enabled_many({ResponseCompressionAlgorithm::Gzip, ResponseCompressionAlgorithm::Deflate});
}

} // namespace scylladb::alternator
