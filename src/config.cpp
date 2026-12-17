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

#include "http_compression.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <fstream>
#include <ostream>
#include <set>
#include <string_view>
#include <stdexcept>
#include <string>
#include <utility>

namespace scylladb::alternator {

namespace {

class StandardHeaderPolicy final : public HeaderOptimizationPolicy {
public:
    [[nodiscard]] std::vector<std::string> allowed_headers(const HeaderOptimizationContext& context) const override {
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
};

class AllowlistHeaderPolicy final : public HeaderOptimizationPolicy {
public:
    explicit AllowlistHeaderPolicy(std::vector<std::string> headers) : headers_(std::move(headers)) {}

    [[nodiscard]] std::vector<std::string> allowed_headers(const HeaderOptimizationContext&) const override {
        return headers_;
    }

private:
    std::vector<std::string> headers_;
};

bool IsDigits(const std::string& value) {
    return std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
}

bool IsValidHostname(const std::string& host) {
    if (host.empty() || host.size() > 253) {
        return false;
    }
    bool all_numeric = true;
    std::size_t start = 0;
    while (true) {
        const auto end = std::min(host.find('.', start), host.size());
        const auto label = host.substr(start, end - start);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') {
            return false;
        }
        const bool valid_chars = std::all_of(label.begin(), label.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                   c == '_';
        });
        if (!valid_chars) {
            return false;
        }
        all_numeric = all_numeric && IsDigits(label);
        if (end == host.size()) {
            break;
        }
        start = end + 1;
    }
    if (all_numeric) {
        // A dotted-numeric name is an IPv4 literal; reject malformed ones such as 999.1.1.1.
        in_addr ipv4{};
        return inet_pton(AF_INET, host.c_str(), &ipv4) == 1;
    }
    return true;
}

bool IsBracketed(const std::string& host) {
    return host.size() > 1 && host.front() == '[' && host.back() == ']';
}

bool IsValidSeedHost(const std::string& host) {
    if (host.find('\0') != std::string::npos) {
        return false;
    }
    const bool bracketed = IsBracketed(host);
    const auto address = bracketed ? host.substr(1, host.size() - 2) : host;
    if (bracketed || address.find(':') != std::string::npos) {
        in6_addr ipv6{};
        return inet_pton(AF_INET6, address.c_str(), &ipv6) == 1;
    }
    return IsValidHostname(address);
}

// A seed host in a form that compares equal for the same host: hostnames
// lowercased, IPv6 literals in their shortest text. host is valid and unbracketed.
std::string CanonicalSeedHost(const std::string& host) {
    if (host.find(':') != std::string::npos) {
        in6_addr ipv6{};
        char text[INET6_ADDRSTRLEN] = {};
        if (inet_pton(AF_INET6, host.c_str(), &ipv6) == 1 && inet_ntop(AF_INET6, &ipv6, text, sizeof(text))) {
            return text;
        }
    }
    std::string result = host;
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return result;
}

const char* CompressionEncoding(CompressionAlgorithm algorithm) {
    return algorithm == CompressionAlgorithm::Gzip ? "gzip" : "deflate";
}

// Whether value holds a control character other than tab, which could end
// an HTTP header line or the request line.
bool HasControlCharacter(const std::string& value) {
    return std::any_of(value.begin(), value.end(),
                       [](unsigned char c) { return (c < 0x20 && c != '\t') || c == 0x7f; });
}

// An RFC 9110 token, the syntax of an HTTP header name.
bool IsHttpToken(const std::string& value) {
    static constexpr std::string_view kTokenSymbols = "!#$%&'*+-.^_`|~";
    return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return std::isalnum(c) || (c != 0 && kTokenSymbols.find(static_cast<char>(c)) != std::string_view::npos);
    });
}

// Letters, digits, '-' and '_': a region goes into the SigV4 credential
// scope, which '/' separates.
bool IsValidRegion(const std::string& region) {
    return std::all_of(region.begin(), region.end(),
                       [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
}

using Code = ConfigError::Code;

// Throws ConfigError for TLS PEM text that libcurl cannot take or that holds
// no PEM block.
void CheckPem(const char* field, const std::string& pem) {
    if (pem.find("-----BEGIN ") == std::string::npos) {
        throw ConfigError(Code::Malformed, field, "tls PEM text must contain a -----BEGIN block");
    }
    if (!detail::CurlSupportsPemBlobs()) {
        throw ConfigError(Code::Unsupported, field, "tls PEM text needs libcurl 7.77 or newer; use files instead");
    }
}

detail::Config BuilderDefaults() {
    detail::Config settings;
    settings.header_optimization = HeaderOptimization::enabled();
    return settings;
}

// The node health settings in effect unless set explicitly.
detail::NodeHealthConfig DefaultNodeHealth(const detail::DiscoveryConfig& discovery) {
    detail::NodeHealthConfig result;
    result.disabled = discovery.disabled;
    return result;
}

bool HasHeader(const std::vector<std::string>& headers, const char* name) {
    return std::any_of(headers.begin(), headers.end(), [name](const std::string& header) {
        return header.size() == std::char_traits<char>::length(name) &&
               std::equal(header.begin(), header.end(), name, [](char lhs, char rhs) {
                   return std::tolower(static_cast<unsigned char>(lhs)) == std::tolower(static_cast<unsigned char>(rhs));
               });
    });
}

// Headers every DynamoDB request needs; HeaderOptimizationPolicy implementations must keep them.
constexpr const char* kRequiredHeaders[] = {"Host", "X-Amz-Target", "Content-Length"};

void ValidateHeaderOptimization(const detail::Config& config, detail::ConfigIssues& issues) {
    const auto& policy = detail::ConfigAccess::policy(config.header_optimization);
    if (!policy) {
        return;
    }
    const auto headers = policy->allowed_headers({config.auth.is_signed(), !config.user_agent.empty()});
    for (const auto& header : headers) {
        if (!IsHttpToken(header)) {
            issues.add(Code::Malformed, "header_optimization",
                       "header_optimization names \"" + header + "\", which is not an HTTP header name");
        }
    }
    for (const char* name : kRequiredHeaders) {
        if (!HasHeader(headers, name)) {
            issues.add(Code::Missing, "header_optimization",
                       std::string("header_optimization must keep the ") + name + " header");
        }
    }
    if (config.response_compression.is_enabled() && !HasHeader(headers, "Accept-Encoding")) {
        issues.add(Code::Conflict, "header_optimization",
                   "header_optimization must keep the Accept-Encoding header while response_compression "
                   "is enabled");
    }
}

// The validated, immutable copy a sub-builder's build() returns.
template <typename T, typename Validate>
std::shared_ptr<const T> snapshot(const T& settings, Validate validate) {
    detail::ConfigIssues issues;
    validate(settings, issues);
    issues.throw_if_any();
    return std::make_shared<const T>(settings);
}

// A getter's value: unset when the setting it belongs to is disabled.
template <typename T>
std::optional<T> IfEnabled(bool enabled, const T& value) {
    return enabled ? std::optional<T>(value) : std::nullopt;
}

template <typename T>
const std::shared_ptr<const T>& DefaultSettings() {
    static const auto settings = std::make_shared<const T>();
    return settings;
}

const std::string& EmptyString() {
    static const std::string empty;
    return empty;
}

template <typename T>
const std::shared_ptr<const T>& DisabledSettings() {
    static const auto settings = [] {
        T result;
        result.disabled = true;
        return std::make_shared<const T>(result);
    }();
    return settings;
}

// Compares two routing scopes and their fallback chains.
bool SameRoutingScope(detail::RoutingScopePtr lhs, detail::RoutingScopePtr rhs) {
    for (; lhs && rhs; lhs = lhs->Fallback(), rhs = rhs->Fallback()) {
        if (lhs->to_string() != rhs->to_string()) {
            return false;
        }
    }
    return !lhs && !rhs;
}

void PrintDuration(std::ostream& out, std::chrono::milliseconds value) {
    out << value.count() << "ms";
}

void PrintDiscovery(std::ostream& out, const detail::DiscoveryConfig& config) {
    if (config.disabled) {
        out << "disabled";
        return;
    }
    out << "{active_interval=";
    PrintDuration(out, config.active_interval);
    out << ", idle_interval=";
    PrintDuration(out, config.idle_interval);
    out << ", timeout=";
    PrintDuration(out, config.timeout);
    out << ", reuse_connections=" << (config.reuse_connections ? "true" : "false") << "}";
}

void PrintTls(std::ostream& out, const detail::TlsConfig& config) {
    out << "{trust=" << config.trust << ", client_identity=" << config.client_identity
        << ", min_version=" << config.min_version << ", session_cache=" << config.session_cache << "}";
}

void PrintNodeHealth(std::ostream& out, const detail::NodeHealthConfig& config) {
    if (config.disabled) {
        out << "disabled";
        return;
    }
    out << "{consecutive_server_error_threshold=" << config.consecutive_server_error_threshold
        << ", quarantine_success_threshold=" << config.quarantine_success_threshold << ", down_node_probe_period=";
    if (config.down_node_probe_period) {
        PrintDuration(out, *config.down_node_probe_period);
    } else {
        out << "none";
    }
    out << ", quarantine_traffic_interval=" << config.quarantine_traffic_interval << "}";
}

void PrintKeyRouteAffinity(std::ostream& out, const detail::KeyRouteAffinityConfig& config) {
    if (!config.type) {
        out << "disabled";
        return;
    }
    out << "{type=" << *config.type << ", partition_keys={";
    const char* separator = "";
    for (const auto& [table, key] : config.partition_keys) {
        out << separator << table << ":" << key;
        separator = ", ";
    }
    out << "}, partition_key_discovery_attempts=" << config.partition_key_discovery_attempts
        << ", partition_key_discovery_initial_backoff=";
    PrintDuration(out, config.partition_key_discovery_initial_backoff);
    out << "}";
}

void PrintRoutingScope(std::ostream& out, detail::RoutingScopePtr scope) {
    const char* separator = "";
    for (; scope; scope = scope->Fallback()) {
        out << separator << scope->to_string();
        separator = " -> ";
    }
}

// Rethrows what a RequestCompressor or ResponseDecoder check rejects as a
// ConfigError for field.
template <typename Check>
void CheckCodec(const char* field, Check check) {
    try {
        check();
    } catch (const ConfigError&) {
        throw;
    } catch (const std::invalid_argument& error) {
        throw ConfigError(Code::Malformed, field, error.what());
    }
}

// Adds what a codec check rejects to issues.
template <typename Check>
void CheckCodec(const char* field, detail::ConfigIssues& issues, Check check) {
    try {
        CheckCodec(field, check);
    } catch (const ConfigError& error) {
        for (const auto& issue : error.issues()) {
            issues.add(issue.code, issue.field, issue.message);
        }
    }
}

std::string JoinMessages(const std::vector<ConfigError::Issue>& issues) {
    std::string result;
    for (const auto& issue : issues) {
        result += (result.empty() ? "" : "; ") + issue.message;
    }
    return result;
}

std::vector<ConfigError::Issue> NonEmpty(std::vector<ConfigError::Issue> issues) {
    if (issues.empty()) {
        issues.push_back({"", ConfigError::Code::Malformed, "invalid configuration"});
    }
    return issues;
}

} // namespace

// ConfigError

ConfigError::ConfigError(std::vector<Issue> issues)
    : std::invalid_argument(JoinMessages(NonEmpty(issues))),
      issues_(std::make_shared<const std::vector<Issue>>(NonEmpty(std::move(issues)))) {}

std::ostream& operator<<(std::ostream& out, ConfigError::Code code) {
    switch (code) {
    case ConfigError::Code::Missing:
        return out << "missing";
    case ConfigError::Code::OutOfRange:
        return out << "out_of_range";
    case ConfigError::Code::Malformed:
        return out << "malformed";
    case ConfigError::Code::Duplicate:
        return out << "duplicate";
    case ConfigError::Code::Conflict:
        return out << "conflict";
    case ConfigError::Code::Unsupported:
        break;
    }
    return out << "unsupported";
}

// Validation and comparison of the detail structs

const char* detail::SchemeName(Scheme scheme) {
    return scheme == Scheme::Https ? "https" : "http";
}

std::uint16_t detail::DefaultPort(Scheme scheme) {
    return scheme == Scheme::Https ? 8043 : 8080;
}

bool detail::operator==(const DiscoveryConfig& lhs, const DiscoveryConfig& rhs) {
    return lhs.disabled == rhs.disabled && lhs.active_interval == rhs.active_interval &&
           lhs.idle_interval == rhs.idle_interval && lhs.timeout == rhs.timeout &&
           lhs.reuse_connections == rhs.reuse_connections;
}

bool detail::operator==(const TlsConfig& lhs, const TlsConfig& rhs) {
    return lhs.trust == rhs.trust && lhs.client_identity == rhs.client_identity &&
           lhs.min_version == rhs.min_version && lhs.session_cache == rhs.session_cache;
}

bool detail::operator==(const NodeHealthConfig& lhs, const NodeHealthConfig& rhs) {
    return lhs.disabled == rhs.disabled &&
           lhs.consecutive_server_error_threshold == rhs.consecutive_server_error_threshold &&
           lhs.quarantine_success_threshold == rhs.quarantine_success_threshold &&
           lhs.down_node_probe_period == rhs.down_node_probe_period &&
           lhs.quarantine_traffic_interval == rhs.quarantine_traffic_interval;
}

bool detail::operator==(const KeyRouteAffinityConfig& lhs, const KeyRouteAffinityConfig& rhs) {
    return lhs.type == rhs.type && lhs.partition_keys == rhs.partition_keys &&
           lhs.partition_key_discovery_attempts == rhs.partition_key_discovery_attempts &&
           lhs.partition_key_discovery_initial_backoff == rhs.partition_key_discovery_initial_backoff;
}

bool detail::operator==(const Config& lhs, const Config& rhs) {
    return lhs.seed_hosts == rhs.seed_hosts && lhs.scheme == rhs.scheme && lhs.port == rhs.port &&
           lhs.region == rhs.region &&
           SameRoutingScope(lhs.routing_scope, rhs.routing_scope) &&
           lhs.discovery == rhs.discovery && lhs.connect_timeout == rhs.connect_timeout &&
           lhs.request_timeout == rhs.request_timeout && lhs.auth == rhs.auth &&
           lhs.retry_policy == rhs.retry_policy && lhs.tls == rhs.tls &&
           lhs.max_connections == rhs.max_connections && lhs.user_agent == rhs.user_agent &&
           lhs.header_optimization == rhs.header_optimization &&
           lhs.request_compression == rhs.request_compression &&
           lhs.response_compression == rhs.response_compression &&
           lhs.key_route_affinity == rhs.key_route_affinity && lhs.node_health == rhs.node_health &&
           lhs.port_set == rhs.port_set && lhs.node_health_set == rhs.node_health_set;
}

void detail::ValidateDiscoveryConfig(const DiscoveryConfig& config, ConfigIssues& issues) {
    if (config.active_interval <= std::chrono::milliseconds::zero()) {
        issues.add(Code::OutOfRange, "discovery.active_interval", "discovery active_interval must be positive");
    }
    if (config.idle_interval <= std::chrono::milliseconds::zero()) {
        issues.add(Code::OutOfRange, "discovery.idle_interval", "discovery idle_interval must be positive");
    } else if (config.idle_interval < config.active_interval) {
        issues.add(Code::Conflict, "discovery.idle_interval",
                   "discovery idle_interval must not be shorter than active_interval");
    }
    if (config.timeout <= std::chrono::milliseconds::zero()) {
        issues.add(Code::OutOfRange, "discovery.timeout", "discovery timeout must be positive");
    }
}

void detail::ValidateTlsConfig(const TlsConfig& config, ConfigIssues& issues) {
    if (config.min_version != TlsVersion::Tls1_2 && config.min_version != TlsVersion::Tls1_3) {
        issues.add(Code::OutOfRange, "tls.min_version", "tls min_version is not a TlsVersion");
    }
}

void detail::ValidateNodeHealthConfig(const NodeHealthConfig& config, ConfigIssues& issues) {
    if (config.consecutive_server_error_threshold == 0) {
        issues.add(Code::OutOfRange, "node_health.consecutive_server_error_threshold",
                   "node_health consecutive_server_error_threshold must be > 0");
    }
    if (config.quarantine_success_threshold == 0) {
        issues.add(Code::OutOfRange, "node_health.quarantine_success_threshold",
                   "node_health quarantine_success_threshold must be > 0");
    }
    if (config.quarantine_traffic_interval == 0) {
        issues.add(Code::OutOfRange, "node_health.quarantine_traffic_interval",
                   "node_health quarantine_traffic_interval must be > 0");
    }
    if (config.down_node_probe_period && *config.down_node_probe_period <= std::chrono::milliseconds::zero()) {
        issues.add(Code::OutOfRange, "node_health.down_node_probe_period",
                   "node_health down_node_probe_period must be > 0; use std::nullopt to turn probing off");
    }
}

void detail::ValidateKeyRouteAffinityConfig(const KeyRouteAffinityConfig& config, ConfigIssues& issues) {
    if (config.partition_key_discovery_attempts == 0) {
        issues.add(Code::OutOfRange, "key_route_affinity.partition_key_discovery",
                   "partition_key_discovery_attempts must be > 0");
    }
    if (config.partition_key_discovery_initial_backoff < std::chrono::milliseconds::zero()) {
        issues.add(Code::OutOfRange, "key_route_affinity.partition_key_discovery",
                   "partition_key_discovery_initial_backoff must be >= 0");
    }
    for (const auto& [table, key] : config.partition_keys) {
        if (table.empty() || key.empty()) {
            issues.add(Code::Missing, "key_route_affinity.partition_key",
                       "partition_key table and key names must not be empty");
            break;
        }
    }
}

void detail::ValidateConfig(const Config& config, ConfigUse use) {
    const bool client = use == ConfigUse::Client;
    ConfigIssues issues;
    // In the order AlternatorBuilder declares the setters.
    if (client) {
        if (config.seed_hosts.empty()) {
            issues.add(Code::Missing, "seed_hosts", "seed_hosts must not be empty");
        }
        std::set<std::string> seen;
        for (const auto& host : config.seed_hosts) {
            if (!IsValidSeedHost(host)) {
                issues.add(Code::Malformed, "seed_hosts",
                           "seed_hosts must contain hostnames or IP addresses without URL user-info, a scheme, "
                           "path or port, not \"" + host + "\"");
            } else if (!seen.insert(CanonicalSeedHost(host)).second) {
                issues.add(Code::Duplicate, "seed_hosts", "seed_hosts lists " + host + " more than once");
            }
        }
    }
    if (config.port == 0) {
        issues.add(Code::OutOfRange, "port", "port must be > 0");
    }
    if (client && !IsValidRegion(config.region)) {
        issues.add(Code::Malformed, "region", "region must contain only letters, digits, '-' and '_'");
    }
    if (!config.routing_scope) {
        issues.add(Code::Missing, "routing_scope", "routing_scope must not be null");
    }
    if (client) {
        ValidateDiscoveryConfig(config.discovery, issues);
        if (config.discovery.disabled && config.seed_hosts.size() > 1) {
            issues.add(Code::Conflict, "seed_hosts", "disabled discovery requires exactly one seed host");
        }
    }
    if (config.connect_timeout <= std::chrono::milliseconds::zero()) {
        issues.add(Code::OutOfRange, "connect_timeout", "connect_timeout must be > 0");
    }
    if (config.request_timeout && *config.request_timeout <= std::chrono::milliseconds::zero()) {
        issues.add(Code::OutOfRange, "request_timeout", "request_timeout must be > 0; use std::nullopt for no timeout");
    }
    ValidateTlsConfig(config.tls, issues);
    if (config.max_connections == 0) {
        issues.add(Code::OutOfRange, "max_connections", "max_connections must be > 0");
    }
    if (HasControlCharacter(config.user_agent)) {
        issues.add(Code::Malformed, "user_agent", "user_agent must not contain control characters other than tab");
    }
    if (client) {
        ValidateHeaderOptimization(config, issues);
    }
    CheckCodec("request_compression", issues, [&] {
        (void)BuildRequestContentEncodingValue(ConfigAccess::compressor(config.request_compression));
    });
    CheckCodec("response_compression", issues, [&] {
        (void)BuildAcceptEncodingValue(ConfigAccess::decoders(config.response_compression));
    });
    ValidateKeyRouteAffinityConfig(config.key_route_affinity, issues);
    if (client && config.discovery.disabled && config.key_route_affinity.type) {
        issues.add(Code::Conflict, "key_route_affinity", "key_route_affinity requires discovery");
    }
    ValidateNodeHealthConfig(config.node_health, issues);
    if (client && config.discovery.disabled && !config.node_health.disabled) {
        issues.add(Code::Conflict, "node_health", "node_health requires discovery; use NodeHealthConfig::disabled()");
    }
    issues.throw_if_any();
}

// Printing

std::ostream& operator<<(std::ostream& out, Scheme scheme) {
    return out << detail::SchemeName(scheme);
}

std::ostream& operator<<(std::ostream& out, TlsVersion version) {
    return out << (version == TlsVersion::Tls1_3 ? "tls1.3" : "tls1.2");
}

std::ostream& operator<<(std::ostream& out, RetryPolicy::Kind kind) {
    switch (kind) {
    case RetryPolicy::Kind::PerClient:
        return out << "per_client";
    case RetryPolicy::Kind::Shared:
        return out << "shared";
    case RetryPolicy::Kind::SdkDefault:
        break;
    }
    return out << "sdk_default";
}

std::ostream& operator<<(std::ostream& out, CompressionAlgorithm algorithm) {
    return out << CompressionEncoding(algorithm);
}

std::ostream& operator<<(std::ostream& out, KeyRouteAffinityType type) {
    return out << (type == KeyRouteAffinityType::Rmw ? "rmw" : "any_write");
}

std::ostream& operator<<(std::ostream& out, const Auth& auth) {
    if (!auth.is_signed()) {
        return out << "none";
    }
    return out << "static_credentials{access_key_id=" << auth.access_key_id() << "}";
}

std::ostream& operator<<(std::ostream& out, const TlsSessionCache& cache) {
    if (!cache.is_enabled()) {
        return out << "disabled";
    }
    out << "{size=" << *cache.size() << ", timeout=";
    PrintDuration(out, *cache.timeout());
    return out << "}";
}

std::ostream& operator<<(std::ostream& out, const DiscoveryConfig& config) {
    PrintDiscovery(out, detail::ConfigAccess::settings(config));
    return out;
}

std::ostream& operator<<(std::ostream& out, const TlsConfig& config) {
    PrintTls(out, detail::ConfigAccess::settings(config));
    return out;
}

std::ostream& operator<<(std::ostream& out, const NodeHealthConfig& config) {
    PrintNodeHealth(out, detail::ConfigAccess::settings(config));
    return out;
}

std::ostream& operator<<(std::ostream& out, const KeyRouteAffinityConfig& config) {
    PrintKeyRouteAffinity(out, detail::ConfigAccess::settings(config));
    return out;
}

std::ostream& operator<<(std::ostream& out, const TlsTrust& trust) {
    switch (trust.kind()) {
    case TlsTrust::Kind::CaFile:
        return out << "ca_file{" << trust.ca_file() << "}";
    case TlsTrust::Kind::CaPem:
        return out << "ca_pem";
    case TlsTrust::Kind::Insecure:
        return out << "insecure";
    case TlsTrust::Kind::System:
        break;
    }
    return out << "system";
}

std::ostream& operator<<(std::ostream& out, const TlsClientIdentity& identity) {
    switch (identity.kind()) {
    case TlsClientIdentity::Kind::Files:
        return out << "files{certificate=" << identity.certificate_file()
                   << ", private_key=" << identity.private_key_file() << "}";
    case TlsClientIdentity::Kind::Pem:
        return out << "pem";
    case TlsClientIdentity::Kind::None:
        break;
    }
    return out << "none";
}

std::ostream& operator<<(std::ostream& out, const HeaderOptimization& optimization) {
    switch (optimization.kind()) {
    case HeaderOptimization::Kind::Enabled:
        return out << "enabled";
    case HeaderOptimization::Kind::Allowlist: {
        const auto headers = *optimization.allowlist();
        out << "allowlist[";
        for (std::size_t i = 0; i < headers.size(); ++i) {
            out << (i ? ", " : "") << headers[i];
        }
        return out << "]";
    }
    case HeaderOptimization::Kind::Custom:
        return out << "custom";
    case HeaderOptimization::Kind::Disabled:
        break;
    }
    return out << "disabled";
}

std::ostream& operator<<(std::ostream& out, const RequestCompression& compression) {
    switch (compression.kind()) {
    case RequestCompression::Kind::Enabled:
        return out << "{algorithm=" << *compression.algorithm() << ", level=" << compression.level()->value()
                   << ", min_size=" << *compression.min_size() << "}";
    case RequestCompression::Kind::Custom:
        return out << "custom";
    case RequestCompression::Kind::Disabled:
        break;
    }
    return out << "disabled";
}

std::ostream& operator<<(std::ostream& out, const ResponseCompression& compression) {
    switch (compression.kind()) {
    case ResponseCompression::Kind::Enabled: {
        const auto algorithms = *compression.algorithms();
        out << "[";
        for (std::size_t i = 0; i < algorithms.size(); ++i) {
            out << (i ? ", " : "") << algorithms[i];
        }
        return out << "]";
    }
    case ResponseCompression::Kind::Custom:
        return out << "custom";
    case ResponseCompression::Kind::Disabled:
        break;
    }
    return out << "disabled";
}

// HeaderOptimization

HeaderOptimization::HeaderOptimization(std::shared_ptr<const detail::HeaderOptimizationSettings> settings)
    : settings_(std::move(settings)) {}

HeaderOptimization HeaderOptimization::enabled() {
    static const auto settings = std::make_shared<const detail::HeaderOptimizationSettings>(
        detail::HeaderOptimizationSettings{Kind::Enabled, std::make_shared<const StandardHeaderPolicy>(), {}});
    return HeaderOptimization(settings);
}

HeaderOptimization HeaderOptimization::disabled() {
    return HeaderOptimization(DefaultSettings<detail::HeaderOptimizationSettings>());
}

HeaderOptimization HeaderOptimization::allowlist(std::vector<std::string> headers) {
    for (const auto& header : headers) {
        if (!IsHttpToken(header)) {
            throw ConfigError(Code::Malformed, "header_optimization",
                              "HeaderOptimization::allowlist names \"" + header +
                                  "\", which is not an HTTP header name");
        }
    }
    for (const char* name : kRequiredHeaders) {
        if (!HasHeader(headers, name)) {
            throw ConfigError(Code::Missing, "header_optimization",
                              std::string("HeaderOptimization::allowlist must include the ") + name + " header");
        }
    }
    auto policy = std::make_shared<const AllowlistHeaderPolicy>(headers);
    return HeaderOptimization(std::make_shared<const detail::HeaderOptimizationSettings>(
        detail::HeaderOptimizationSettings{Kind::Allowlist, std::move(policy), std::move(headers)}));
}

HeaderOptimization HeaderOptimization::custom(std::shared_ptr<const HeaderOptimizationPolicy> policy) {
    if (!policy) {
        throw ConfigError(Code::Missing, "header_optimization",
                          "HeaderOptimization::custom requires a policy; use HeaderOptimization::disabled()");
    }
    return HeaderOptimization(std::make_shared<const detail::HeaderOptimizationSettings>(
        detail::HeaderOptimizationSettings{Kind::Custom, std::move(policy), {}}));
}

HeaderOptimization::Kind HeaderOptimization::kind() const { return settings_->kind; }

std::optional<std::vector<std::string>> HeaderOptimization::allowlist() const {
    return IfEnabled(kind() == Kind::Allowlist, settings_->allowlist);
}

const std::shared_ptr<const HeaderOptimizationPolicy>& HeaderOptimization::custom_policy() const {
    static const std::shared_ptr<const HeaderOptimizationPolicy> none;
    return kind() == Kind::Custom ? settings_->policy : none;
}

bool operator==(const HeaderOptimization& lhs, const HeaderOptimization& rhs) {
    const auto& l = *lhs.settings_;
    const auto& r = *rhs.settings_;
    if (l.kind != r.kind) {
        return false;
    }
    switch (l.kind) {
    case HeaderOptimization::Kind::Allowlist:
        return l.allowlist == r.allowlist;
    case HeaderOptimization::Kind::Custom:
        return l.policy == r.policy;
    case HeaderOptimization::Kind::Enabled:
    case HeaderOptimization::Kind::Disabled:
        break;
    }
    return true;
}

// RequestCompression and ResponseCompression

CompressionLevel::CompressionLevel(int value) : value_(value) {
    if (value < -1 || value > 9) {
        throw ConfigError(Code::OutOfRange, "request_compression.level", "compression level must be between -1 and 9");
    }
}

RequestCompression::RequestCompression(std::shared_ptr<const detail::RequestCompressionSettings> settings)
    : settings_(std::move(settings)) {}

RequestCompression RequestCompression::enabled() {
    return builder().build();
}

RequestCompression RequestCompression::disabled() {
    return RequestCompression(DefaultSettings<detail::RequestCompressionSettings>());
}

RequestCompressionBuilder RequestCompression::builder() {
    return RequestCompressionBuilder(detail::RequestCompressionSettings{});
}

RequestCompressionBuilder RequestCompression::to_builder() const {
    detail::RequestCompressionSettings settings;
    if (kind() == Kind::Enabled) {
        settings.algorithm = settings_->algorithm;
        settings.level = settings_->level;
        settings.min_size = settings_->min_size;
    }
    return RequestCompressionBuilder(std::move(settings));
}

RequestCompression RequestCompression::custom(std::shared_ptr<const RequestCompressor> compressor) {
    if (!compressor) {
        throw ConfigError(Code::Missing, "request_compression",
                          "RequestCompression::custom requires a compressor; use RequestCompression::disabled()");
    }
    detail::RequestCompressionSettings settings;
    settings.kind = Kind::Custom;
    settings.compressor = std::move(compressor);
    return RequestCompression(std::make_shared<const detail::RequestCompressionSettings>(std::move(settings)));
}

RequestCompression::Kind RequestCompression::kind() const { return settings_->kind; }

std::optional<CompressionAlgorithm> RequestCompression::algorithm() const {
    return IfEnabled(kind() == Kind::Enabled, settings_->algorithm);
}

std::optional<CompressionLevel> RequestCompression::level() const {
    return IfEnabled(kind() == Kind::Enabled, settings_->level);
}

std::optional<std::uint64_t> RequestCompression::min_size() const {
    return IfEnabled(kind() == Kind::Enabled, settings_->min_size);
}

const std::shared_ptr<const RequestCompressor>& RequestCompression::custom_compressor() const {
    static const std::shared_ptr<const RequestCompressor> none;
    return kind() == Kind::Custom ? settings_->compressor : none;
}

bool operator==(const RequestCompression& lhs, const RequestCompression& rhs) {
    const auto& l = *lhs.settings_;
    const auto& r = *rhs.settings_;
    if (l.kind != r.kind) {
        return false;
    }
    switch (l.kind) {
    case RequestCompression::Kind::Enabled:
        return l.algorithm == r.algorithm && l.level == r.level && l.min_size == r.min_size;
    case RequestCompression::Kind::Custom:
        return l.compressor == r.compressor;
    case RequestCompression::Kind::Disabled:
        break;
    }
    return true;
}

RequestCompressionBuilder::RequestCompressionBuilder(detail::RequestCompressionSettings settings)
    : settings_(std::move(settings)) {}
RequestCompressionBuilder::RequestCompressionBuilder(const RequestCompressionBuilder& other) = default;
RequestCompressionBuilder::RequestCompressionBuilder(RequestCompressionBuilder&& other) = default;
RequestCompressionBuilder& RequestCompressionBuilder::operator=(const RequestCompressionBuilder& other) = default;
RequestCompressionBuilder& RequestCompressionBuilder::operator=(RequestCompressionBuilder&& other) = default;
RequestCompressionBuilder::~RequestCompressionBuilder() = default;

RequestCompressionBuilder& RequestCompressionBuilder::algorithm(CompressionAlgorithm value) {
    settings_->algorithm = value;
    return *this;
}

RequestCompressionBuilder& RequestCompressionBuilder::level(CompressionLevel value) {
    settings_->level = value;
    return *this;
}

RequestCompressionBuilder& RequestCompressionBuilder::min_size(std::uint64_t value) {
    settings_->min_size = value;
    return *this;
}

RequestCompression RequestCompressionBuilder::build() const {
    auto settings = *settings_;
    settings.kind = RequestCompression::Kind::Enabled;
    CheckCodec("request_compression", [&] {
        settings.compressor = std::make_shared<const detail::ZlibRequestCompressor>(
            settings.min_size, settings.level.value(), CompressionEncoding(settings.algorithm));
    });
    return RequestCompression(std::make_shared<const detail::RequestCompressionSettings>(std::move(settings)));
}

ResponseCompression::ResponseCompression(std::shared_ptr<const detail::ResponseCompressionSettings> settings)
    : settings_(std::move(settings)) {}

ResponseCompression ResponseCompression::enabled() {
    return enabled(std::vector<CompressionAlgorithm>{CompressionAlgorithm::Gzip, CompressionAlgorithm::Deflate});
}

ResponseCompression ResponseCompression::enabled(CompressionAlgorithm algorithm) {
    return enabled(std::vector<CompressionAlgorithm>{algorithm});
}

ResponseCompression ResponseCompression::enabled(std::vector<CompressionAlgorithm> algorithms) {
    if (algorithms.empty()) {
        throw ConfigError(Code::Missing, "response_compression",
                          "ResponseCompression::enabled requires an algorithm; use ResponseCompression::disabled()");
    }
    detail::ResponseCompressionSettings settings;
    settings.kind = Kind::Enabled;
    std::vector<std::string> encodings;
    for (auto algorithm : algorithms) {
        if (std::find(settings.algorithms.begin(), settings.algorithms.end(), algorithm) ==
            settings.algorithms.end()) {
            settings.algorithms.push_back(algorithm);
            encodings.emplace_back(CompressionEncoding(algorithm));
        }
    }
    CheckCodec("response_compression", [&] {
        settings.decoders = {std::make_shared<const detail::ZlibContentEncodingDecoder>(std::move(encodings))};
    });
    return ResponseCompression(std::make_shared<const detail::ResponseCompressionSettings>(std::move(settings)));
}

ResponseCompression ResponseCompression::disabled() {
    return ResponseCompression(DefaultSettings<detail::ResponseCompressionSettings>());
}

ResponseCompression ResponseCompression::custom(std::vector<std::shared_ptr<const ResponseDecoder>> decoders) {
    if (decoders.empty()) {
        throw ConfigError(Code::Missing, "response_compression",
                          "ResponseCompression::custom requires a decoder; use ResponseCompression::disabled()");
    }
    if (std::find(decoders.begin(), decoders.end(), nullptr) != decoders.end()) {
        throw ConfigError(Code::Missing, "response_compression", "ResponseCompression::custom requires non-null decoders");
    }
    detail::ResponseCompressionSettings settings;
    settings.kind = Kind::Custom;
    settings.decoders = std::move(decoders);
    return ResponseCompression(std::make_shared<const detail::ResponseCompressionSettings>(std::move(settings)));
}

ResponseCompression::Kind ResponseCompression::kind() const { return settings_->kind; }

std::optional<std::vector<CompressionAlgorithm>> ResponseCompression::algorithms() const {
    return IfEnabled(kind() == Kind::Enabled, settings_->algorithms);
}

const std::vector<std::shared_ptr<const ResponseDecoder>>& ResponseCompression::custom_decoders() const {
    static const std::vector<std::shared_ptr<const ResponseDecoder>> none;
    return kind() == Kind::Custom ? settings_->decoders : none;
}

bool operator==(const ResponseCompression& lhs, const ResponseCompression& rhs) {
    const auto& l = *lhs.settings_;
    const auto& r = *rhs.settings_;
    if (l.kind != r.kind) {
        return false;
    }
    switch (l.kind) {
    case ResponseCompression::Kind::Enabled:
        return l.algorithms == r.algorithms;
    case ResponseCompression::Kind::Custom:
        return l.decoders == r.decoders;
    case ResponseCompression::Kind::Disabled:
        break;
    }
    return true;
}

// TlsSessionCache

TlsSessionCache::TlsSessionCache(std::shared_ptr<const detail::TlsSessionCacheSettings> settings)
    : settings_(std::move(settings)) {}

TlsSessionCache TlsSessionCache::enabled() {
    return TlsSessionCache(DefaultSettings<detail::TlsSessionCacheSettings>());
}

TlsSessionCache TlsSessionCache::disabled() {
    static const auto settings = [] {
        detail::TlsSessionCacheSettings result;
        result.enabled = false;
        return std::make_shared<const detail::TlsSessionCacheSettings>(result);
    }();
    return TlsSessionCache(settings);
}

TlsSessionCacheBuilder TlsSessionCache::builder() {
    return TlsSessionCacheBuilder(detail::TlsSessionCacheSettings{});
}

TlsSessionCacheBuilder TlsSessionCache::to_builder() const {
    return TlsSessionCacheBuilder(is_enabled() ? *settings_ : detail::TlsSessionCacheSettings{});
}

bool TlsSessionCache::is_enabled() const { return settings_->enabled; }
std::optional<std::uint32_t> TlsSessionCache::size() const { return IfEnabled(is_enabled(), settings_->size); }
std::optional<std::chrono::milliseconds> TlsSessionCache::timeout() const {
    return IfEnabled(is_enabled(), settings_->timeout);
}

bool operator==(const TlsSessionCache& lhs, const TlsSessionCache& rhs) {
    const auto& l = *lhs.settings_;
    const auto& r = *rhs.settings_;
    return l.enabled == r.enabled && (!l.enabled || (l.size == r.size && l.timeout == r.timeout));
}

TlsSessionCacheBuilder::TlsSessionCacheBuilder(detail::TlsSessionCacheSettings settings)
    : settings_(std::move(settings)) {}
TlsSessionCacheBuilder::TlsSessionCacheBuilder(const TlsSessionCacheBuilder& other) = default;
TlsSessionCacheBuilder::TlsSessionCacheBuilder(TlsSessionCacheBuilder&& other) = default;
TlsSessionCacheBuilder& TlsSessionCacheBuilder::operator=(const TlsSessionCacheBuilder& other) = default;
TlsSessionCacheBuilder& TlsSessionCacheBuilder::operator=(TlsSessionCacheBuilder&& other) = default;
TlsSessionCacheBuilder::~TlsSessionCacheBuilder() = default;

TlsSessionCacheBuilder& TlsSessionCacheBuilder::size(std::uint32_t value) {
    settings_->size = value;
    return *this;
}

TlsSessionCacheBuilder& TlsSessionCacheBuilder::timeout(std::chrono::milliseconds value) {
    settings_->timeout = value;
    return *this;
}

TlsSessionCache TlsSessionCacheBuilder::build() const {
    detail::ConfigIssues issues;
    if (settings_->size == 0) {
        issues.add(Code::OutOfRange, "tls.session_cache.size", "tls session cache size must be > 0");
    }
    if (settings_->timeout <= std::chrono::milliseconds::zero()) {
        issues.add(Code::OutOfRange, "tls.session_cache.timeout", "tls session cache timeout must be > 0");
    }
    issues.throw_if_any();
    auto settings = *settings_;
    settings.enabled = true;
    return TlsSessionCache(std::make_shared<const detail::TlsSessionCacheSettings>(settings));
}

Auth::Auth(std::shared_ptr<const detail::AuthSettings> settings) : settings_(std::move(settings)) {}

Auth Auth::none() {
    return Auth(DefaultSettings<detail::AuthSettings>());
}

Auth Auth::static_credentials(std::string access_key_id, std::string secret_access_key, std::string session_token) {
    auto settings = std::make_shared<detail::AuthSettings>();
    settings->access_key_id = std::move(access_key_id);
    settings->secret_access_key = std::move(secret_access_key);
    settings->session_token = std::move(session_token);
    if (settings->access_key_id.empty() || settings->secret_access_key.empty()) {
        throw ConfigError(Code::Missing, "auth",
                          "Auth::static_credentials requires an access key ID and a secret access key");
    }
    if (HasControlCharacter(settings->access_key_id) || HasControlCharacter(settings->secret_access_key) ||
        HasControlCharacter(settings->session_token)) {
        throw ConfigError(Code::Malformed, "auth", "Auth::static_credentials must not contain control characters");
    }
    return Auth(std::move(settings));
}

bool Auth::is_signed() const { return !settings_->access_key_id.empty(); }
const std::string& Auth::access_key_id() const { return settings_->access_key_id; }
const std::string& Auth::secret_access_key() const { return settings_->secret_access_key; }
const std::string& Auth::session_token() const { return settings_->session_token; }

bool operator==(const Auth& lhs, const Auth& rhs) {
    return lhs.settings_ == rhs.settings_ ||
           (lhs.access_key_id() == rhs.access_key_id() && lhs.secret_access_key() == rhs.secret_access_key() &&
            lhs.session_token() == rhs.session_token());
}

RetryPolicy RetryPolicy::per_client(Factory factory) {
    if (!factory) {
        throw ConfigError(Code::Missing, "retry_policy", "RetryPolicy::per_client requires a factory");
    }
    return RetryPolicy(Kind::PerClient, std::make_shared<const Factory>(std::move(factory)));
}

RetryPolicy RetryPolicy::shared(std::shared_ptr<Aws::Client::RetryStrategy> strategy) {
    if (!strategy) {
        throw ConfigError(Code::Missing, "retry_policy",
                          "RetryPolicy::shared requires a strategy; use RetryPolicy::sdk_default()");
    }
    return RetryPolicy(Kind::Shared,
                       std::make_shared<const Factory>([strategy = std::move(strategy)] { return strategy; }));
}

// DiscoveryConfig

DiscoveryConfig::DiscoveryConfig(std::shared_ptr<const detail::DiscoveryConfig> settings)
    : settings_(std::move(settings)) {}

DiscoveryConfig DiscoveryConfig::enabled() {
    return DiscoveryConfig(DefaultSettings<detail::DiscoveryConfig>());
}

DiscoveryConfig DiscoveryConfig::disabled() {
    return DiscoveryConfig(DisabledSettings<detail::DiscoveryConfig>());
}

DiscoveryConfigBuilder DiscoveryConfig::builder() {
    return DiscoveryConfigBuilder(detail::DiscoveryConfig{});
}

DiscoveryConfigBuilder DiscoveryConfig::to_builder() const {
    return DiscoveryConfigBuilder(is_enabled() ? *settings_ : detail::DiscoveryConfig{});
}

bool DiscoveryConfig::is_enabled() const { return !settings_->disabled; }
std::optional<std::chrono::milliseconds> DiscoveryConfig::active_interval() const {
    return IfEnabled(is_enabled(), settings_->active_interval);
}
std::optional<std::chrono::milliseconds> DiscoveryConfig::idle_interval() const {
    return IfEnabled(is_enabled(), settings_->idle_interval);
}
std::optional<std::chrono::milliseconds> DiscoveryConfig::timeout() const {
    return IfEnabled(is_enabled(), settings_->timeout);
}
bool DiscoveryConfig::reuse_connections() const { return is_enabled() && settings_->reuse_connections; }

bool operator==(const DiscoveryConfig& lhs, const DiscoveryConfig& rhs) {
    return *lhs.settings_ == *rhs.settings_;
}

DiscoveryConfigBuilder::DiscoveryConfigBuilder(detail::DiscoveryConfig settings) : settings_(std::move(settings)) {}
DiscoveryConfigBuilder::DiscoveryConfigBuilder(const DiscoveryConfigBuilder& other) = default;
DiscoveryConfigBuilder::DiscoveryConfigBuilder(DiscoveryConfigBuilder&& other) = default;
DiscoveryConfigBuilder& DiscoveryConfigBuilder::operator=(const DiscoveryConfigBuilder& other) = default;
DiscoveryConfigBuilder& DiscoveryConfigBuilder::operator=(DiscoveryConfigBuilder&& other) = default;
DiscoveryConfigBuilder::~DiscoveryConfigBuilder() = default;


DiscoveryConfigBuilder& DiscoveryConfigBuilder::active_interval(std::chrono::milliseconds value) {
    settings_->active_interval = value;
    return *this;
}

DiscoveryConfigBuilder& DiscoveryConfigBuilder::idle_interval(std::chrono::milliseconds value) {
    settings_->idle_interval = value;
    return *this;
}

DiscoveryConfigBuilder& DiscoveryConfigBuilder::timeout(std::chrono::milliseconds value) {
    settings_->timeout = value;
    return *this;
}

DiscoveryConfigBuilder& DiscoveryConfigBuilder::reuse_connections(bool value) {
    settings_->reuse_connections = value;
    return *this;
}

DiscoveryConfig DiscoveryConfigBuilder::build() const {
    return DiscoveryConfig(snapshot(*settings_, detail::ValidateDiscoveryConfig));
}

// TlsTrust and TlsClientIdentity

TlsTrust::TlsTrust(std::shared_ptr<const detail::TlsTrustSettings> settings) : settings_(std::move(settings)) {}

TlsTrust TlsTrust::system() {
    return TlsTrust(DefaultSettings<detail::TlsTrustSettings>());
}

TlsTrust TlsTrust::ca_file(std::string path) {
    if (path.empty()) {
        throw ConfigError(Code::Missing, "tls.trust", "TlsTrust::ca_file requires a path");
    }
    return TlsTrust(std::make_shared<const detail::TlsTrustSettings>(
        detail::TlsTrustSettings{Kind::CaFile, std::move(path)}));
}

TlsTrust TlsTrust::ca_pem(std::string pem) {
    CheckPem("tls.trust", pem);
    return TlsTrust(std::make_shared<const detail::TlsTrustSettings>(
        detail::TlsTrustSettings{Kind::CaPem, std::move(pem)}));
}

TlsTrust TlsTrust::insecure() {
    static const auto settings =
        std::make_shared<const detail::TlsTrustSettings>(detail::TlsTrustSettings{Kind::Insecure, {}});
    return TlsTrust(settings);
}

TlsTrust::Kind TlsTrust::kind() const { return settings_->kind; }
bool TlsTrust::verifies_peer() const { return settings_->kind != Kind::Insecure; }
const std::string& TlsTrust::ca_file() const {
    return settings_->kind == Kind::CaFile ? settings_->value : EmptyString();
}
const std::string& TlsTrust::ca_pem() const {
    return settings_->kind == Kind::CaPem ? settings_->value : EmptyString();
}

bool operator==(const TlsTrust& lhs, const TlsTrust& rhs) {
    return lhs.settings_->kind == rhs.settings_->kind && lhs.settings_->value == rhs.settings_->value;
}

TlsClientIdentity::TlsClientIdentity(std::shared_ptr<const detail::TlsClientIdentitySettings> settings)
    : settings_(std::move(settings)) {}

TlsClientIdentity TlsClientIdentity::none() {
    return TlsClientIdentity(DefaultSettings<detail::TlsClientIdentitySettings>());
}

TlsClientIdentity TlsClientIdentity::files(std::string certificate_file, std::string private_key_file) {
    if (certificate_file.empty() || private_key_file.empty()) {
        throw ConfigError(Code::Missing, "tls.client_identity",
                          "TlsClientIdentity::files requires a certificate file and a private key file");
    }
    auto settings = std::make_shared<detail::TlsClientIdentitySettings>();
    settings->kind = Kind::Files;
    settings->certificate = std::move(certificate_file);
    settings->private_key = std::move(private_key_file);
    return TlsClientIdentity(std::move(settings));
}

TlsClientIdentity TlsClientIdentity::pem(std::string certificate_pem, std::string private_key_pem) {
    auto settings = std::make_shared<detail::TlsClientIdentitySettings>();
    settings->kind = Kind::Pem;
    settings->certificate = std::move(certificate_pem);
    settings->private_key = std::move(private_key_pem);
    CheckPem("tls.client_identity", settings->certificate);
    CheckPem("tls.client_identity", settings->private_key);
    return TlsClientIdentity(std::move(settings));
}

TlsClientIdentity::Kind TlsClientIdentity::kind() const { return settings_->kind; }
const std::string& TlsClientIdentity::certificate_file() const {
    return settings_->kind == Kind::Files ? settings_->certificate : EmptyString();
}
const std::string& TlsClientIdentity::private_key_file() const {
    return settings_->kind == Kind::Files ? settings_->private_key : EmptyString();
}
const std::string& TlsClientIdentity::certificate_pem() const {
    return settings_->kind == Kind::Pem ? settings_->certificate : EmptyString();
}
const std::string& TlsClientIdentity::private_key_pem() const {
    return settings_->kind == Kind::Pem ? settings_->private_key : EmptyString();
}

bool operator==(const TlsClientIdentity& lhs, const TlsClientIdentity& rhs) {
    const auto& l = *lhs.settings_;
    const auto& r = *rhs.settings_;
    return l.kind == r.kind && l.certificate == r.certificate && l.private_key == r.private_key;
}

// TlsConfig

TlsConfig TlsConfig::defaults() {
    return TlsConfig(DefaultSettings<detail::TlsConfig>());
}

TlsConfig::TlsConfig(std::shared_ptr<const detail::TlsConfig> settings) : settings_(std::move(settings)) {}

TlsConfigBuilder TlsConfig::builder() {
    return TlsConfigBuilder(detail::TlsConfig{});
}

TlsConfigBuilder TlsConfig::to_builder() const {
    return TlsConfigBuilder(*settings_);
}

const TlsTrust& TlsConfig::trust() const { return settings_->trust; }
const TlsClientIdentity& TlsConfig::client_identity() const { return settings_->client_identity; }
TlsVersion TlsConfig::min_version() const { return settings_->min_version; }
const TlsSessionCache& TlsConfig::session_cache() const { return settings_->session_cache; }

bool operator==(const TlsConfig& lhs, const TlsConfig& rhs) {
    return *lhs.settings_ == *rhs.settings_;
}

TlsConfigBuilder::TlsConfigBuilder(detail::TlsConfig settings) : settings_(std::move(settings)) {}
TlsConfigBuilder::TlsConfigBuilder(const TlsConfigBuilder& other) = default;
TlsConfigBuilder::TlsConfigBuilder(TlsConfigBuilder&& other) = default;
TlsConfigBuilder& TlsConfigBuilder::operator=(const TlsConfigBuilder& other) = default;
TlsConfigBuilder& TlsConfigBuilder::operator=(TlsConfigBuilder&& other) = default;
TlsConfigBuilder::~TlsConfigBuilder() = default;

TlsConfigBuilder& TlsConfigBuilder::trust(TlsTrust value) {
    settings_->trust = std::move(value);
    return *this;
}

TlsConfigBuilder& TlsConfigBuilder::client_identity(TlsClientIdentity value) {
    settings_->client_identity = std::move(value);
    return *this;
}

TlsConfigBuilder& TlsConfigBuilder::min_version(TlsVersion value) {
    settings_->min_version = value;
    return *this;
}

TlsConfigBuilder& TlsConfigBuilder::session_cache(TlsSessionCache value) {
    settings_->session_cache = std::move(value);
    return *this;
}

TlsConfig TlsConfigBuilder::build() const {
    return TlsConfig(snapshot(*settings_, detail::ValidateTlsConfig));
}

// KeyRouteAffinityConfig

KeyRouteAffinityConfig::KeyRouteAffinityConfig(std::shared_ptr<const detail::KeyRouteAffinityConfig> settings)
    : settings_(std::move(settings)) {}

KeyRouteAffinityConfig KeyRouteAffinityConfig::enabled(KeyRouteAffinityType type) {
    return builder().type(type).build();
}

KeyRouteAffinityConfig KeyRouteAffinityConfig::disabled() {
    return KeyRouteAffinityConfig(DefaultSettings<detail::KeyRouteAffinityConfig>());
}

KeyRouteAffinityConfigBuilder KeyRouteAffinityConfig::builder() {
    return KeyRouteAffinityConfigBuilder(detail::KeyRouteAffinityBuilderSettings{});
}

KeyRouteAffinityConfigBuilder KeyRouteAffinityConfig::to_builder() const {
    detail::KeyRouteAffinityBuilderSettings settings;
    if (is_enabled()) {
        settings.config = *settings_;
        settings.config.partition_keys.clear();
        settings.partition_keys.assign(settings_->partition_keys.begin(), settings_->partition_keys.end());
    }
    return KeyRouteAffinityConfigBuilder(std::move(settings));
}

bool KeyRouteAffinityConfig::is_enabled() const { return settings_->type.has_value(); }
std::optional<KeyRouteAffinityType> KeyRouteAffinityConfig::type() const {
    return settings_->type;
}
const std::map<std::string, std::string>& KeyRouteAffinityConfig::partition_keys() const {
    return settings_->partition_keys;
}
std::optional<std::uint32_t> KeyRouteAffinityConfig::partition_key_discovery_attempts() const {
    return IfEnabled(is_enabled(), settings_->partition_key_discovery_attempts);
}
std::optional<std::chrono::milliseconds> KeyRouteAffinityConfig::partition_key_discovery_initial_backoff() const {
    return IfEnabled(is_enabled(), settings_->partition_key_discovery_initial_backoff);
}

bool operator==(const KeyRouteAffinityConfig& lhs, const KeyRouteAffinityConfig& rhs) {
    return *lhs.settings_ == *rhs.settings_;
}

KeyRouteAffinityConfigBuilder::KeyRouteAffinityConfigBuilder(detail::KeyRouteAffinityBuilderSettings settings)
    : settings_(std::move(settings)) {}
KeyRouteAffinityConfigBuilder::KeyRouteAffinityConfigBuilder(const KeyRouteAffinityConfigBuilder& other) = default;
KeyRouteAffinityConfigBuilder::KeyRouteAffinityConfigBuilder(KeyRouteAffinityConfigBuilder&& other) = default;
KeyRouteAffinityConfigBuilder& KeyRouteAffinityConfigBuilder::operator=(const KeyRouteAffinityConfigBuilder& other) = default;
KeyRouteAffinityConfigBuilder& KeyRouteAffinityConfigBuilder::operator=(KeyRouteAffinityConfigBuilder&& other) = default;
KeyRouteAffinityConfigBuilder::~KeyRouteAffinityConfigBuilder() = default;

KeyRouteAffinityConfigBuilder& KeyRouteAffinityConfigBuilder::type(KeyRouteAffinityType value) {
    settings_->config.type = value;
    return *this;
}

KeyRouteAffinityConfigBuilder& KeyRouteAffinityConfigBuilder::partition_key(std::string table, std::string key) {
    settings_->partition_keys.emplace_back(std::move(table), std::move(key));
    return *this;
}

KeyRouteAffinityConfigBuilder& KeyRouteAffinityConfigBuilder::partition_key_discovery(
    std::uint32_t attempts, std::chrono::milliseconds initial_backoff) {
    auto& settings = settings_->config;
    settings.partition_key_discovery_attempts = attempts;
    settings.partition_key_discovery_initial_backoff = initial_backoff;
    return *this;
}

KeyRouteAffinityConfig KeyRouteAffinityConfigBuilder::build() const {
    auto settings = settings_->config;
    detail::ConfigIssues issues;
    for (const auto& [table, key] : settings_->partition_keys) {
        const auto [it, inserted] = settings.partition_keys.emplace(table, key);
        if (!inserted && it->second != key) {
            issues.add(Code::Conflict, "key_route_affinity.partition_key",
                       "partition_key for table " + table + " is set to both " + it->second + " and " + key);
        }
    }
    detail::ValidateKeyRouteAffinityConfig(settings, issues);
    issues.throw_if_any();
    return KeyRouteAffinityConfig(std::make_shared<const detail::KeyRouteAffinityConfig>(std::move(settings)));
}

// NodeHealthConfig

NodeHealthConfig::NodeHealthConfig(std::shared_ptr<const detail::NodeHealthConfig> settings)
    : settings_(std::move(settings)) {}

NodeHealthConfig NodeHealthConfig::enabled() {
    return NodeHealthConfig(DefaultSettings<detail::NodeHealthConfig>());
}

NodeHealthConfig NodeHealthConfig::disabled() {
    return NodeHealthConfig(DisabledSettings<detail::NodeHealthConfig>());
}

NodeHealthConfigBuilder NodeHealthConfig::builder() {
    return NodeHealthConfigBuilder(detail::NodeHealthConfig{});
}

NodeHealthConfigBuilder NodeHealthConfig::to_builder() const {
    return NodeHealthConfigBuilder(is_enabled() ? *settings_ : detail::NodeHealthConfig{});
}

bool NodeHealthConfig::is_enabled() const { return !settings_->disabled; }
std::optional<std::uint32_t> NodeHealthConfig::consecutive_server_error_threshold() const {
    return IfEnabled(is_enabled(), settings_->consecutive_server_error_threshold);
}
std::optional<std::uint32_t> NodeHealthConfig::quarantine_success_threshold() const {
    return IfEnabled(is_enabled(), settings_->quarantine_success_threshold);
}
std::optional<std::chrono::milliseconds> NodeHealthConfig::down_node_probe_period() const {
    return is_enabled() ? settings_->down_node_probe_period : std::nullopt;
}
std::optional<std::uint32_t> NodeHealthConfig::quarantine_traffic_interval() const {
    return IfEnabled(is_enabled(), settings_->quarantine_traffic_interval);
}

bool operator==(const NodeHealthConfig& lhs, const NodeHealthConfig& rhs) {
    return *lhs.settings_ == *rhs.settings_;
}

NodeHealthConfigBuilder::NodeHealthConfigBuilder(detail::NodeHealthConfig settings) : settings_(std::move(settings)) {}
NodeHealthConfigBuilder::NodeHealthConfigBuilder(const NodeHealthConfigBuilder& other) = default;
NodeHealthConfigBuilder::NodeHealthConfigBuilder(NodeHealthConfigBuilder&& other) = default;
NodeHealthConfigBuilder& NodeHealthConfigBuilder::operator=(const NodeHealthConfigBuilder& other) = default;
NodeHealthConfigBuilder& NodeHealthConfigBuilder::operator=(NodeHealthConfigBuilder&& other) = default;
NodeHealthConfigBuilder::~NodeHealthConfigBuilder() = default;


NodeHealthConfigBuilder& NodeHealthConfigBuilder::consecutive_server_error_threshold(std::uint32_t value) {
    settings_->consecutive_server_error_threshold = value;
    return *this;
}

NodeHealthConfigBuilder& NodeHealthConfigBuilder::quarantine_success_threshold(std::uint32_t value) {
    settings_->quarantine_success_threshold = value;
    return *this;
}

NodeHealthConfigBuilder& NodeHealthConfigBuilder::down_node_probe_period(
    std::optional<std::chrono::milliseconds> value) {
    settings_->down_node_probe_period = value;
    return *this;
}

NodeHealthConfigBuilder& NodeHealthConfigBuilder::quarantine_traffic_interval(std::uint32_t value) {
    settings_->quarantine_traffic_interval = value;
    return *this;
}

NodeHealthConfig NodeHealthConfigBuilder::build() const {
    return NodeHealthConfig(snapshot(*settings_, detail::ValidateNodeHealthConfig));
}

// AlternatorConfig

AlternatorConfig::AlternatorConfig(std::shared_ptr<const detail::Config> settings) : settings_(std::move(settings)) {}

AlternatorBuilder AlternatorConfig::builder() {
    return detail::ConfigAccess::make<AlternatorBuilder>(BuilderDefaults());
}

AlternatorBuilder AlternatorConfig::to_builder() const {
    // port_set and node_health_set travel with the settings, so build()
    // resolves the unset ones again from the new scheme and discovery.
    return detail::ConfigAccess::make<AlternatorBuilder>(*settings_);
}

const std::vector<std::string>& AlternatorConfig::seed_hosts() const { return settings_->seed_hosts; }
Scheme AlternatorConfig::scheme() const { return settings_->scheme; }
std::uint16_t AlternatorConfig::port() const { return settings_->port; }
std::optional<std::uint16_t> AlternatorConfig::configured_port() const {
    return IfEnabled(settings_->port_set, settings_->port);
}
const std::string& AlternatorConfig::region() const { return settings_->region; }
RoutingScope AlternatorConfig::routing_scope() const {
    return detail::ConfigAccess::routing_scope(settings_->routing_scope);
}
// The value-type getters share settings_ rather than copy it.
DiscoveryConfig AlternatorConfig::discovery() const {
    return detail::ConfigAccess::make<DiscoveryConfig>(
        std::shared_ptr<const detail::DiscoveryConfig>(settings_, &settings_->discovery));
}
std::chrono::milliseconds AlternatorConfig::connect_timeout() const { return settings_->connect_timeout; }
std::optional<std::chrono::milliseconds> AlternatorConfig::request_timeout() const {
    return settings_->request_timeout;
}
const Auth& AlternatorConfig::auth() const { return settings_->auth; }
const RetryPolicy& AlternatorConfig::retry_policy() const { return settings_->retry_policy; }
TlsConfig AlternatorConfig::tls() const {
    return detail::ConfigAccess::make<TlsConfig>(std::shared_ptr<const detail::TlsConfig>(settings_, &settings_->tls));
}
std::uint32_t AlternatorConfig::max_connections() const { return settings_->max_connections; }
const std::string& AlternatorConfig::user_agent() const { return settings_->user_agent; }
HeaderOptimization AlternatorConfig::header_optimization() const { return settings_->header_optimization; }
RequestCompression AlternatorConfig::request_compression() const { return settings_->request_compression; }
ResponseCompression AlternatorConfig::response_compression() const { return settings_->response_compression; }
KeyRouteAffinityConfig AlternatorConfig::key_route_affinity() const {
    return detail::ConfigAccess::make<KeyRouteAffinityConfig>(
        std::shared_ptr<const detail::KeyRouteAffinityConfig>(settings_, &settings_->key_route_affinity));
}
NodeHealthConfig AlternatorConfig::node_health() const {
    return detail::ConfigAccess::make<NodeHealthConfig>(
        std::shared_ptr<const detail::NodeHealthConfig>(settings_, &settings_->node_health));
}
std::optional<NodeHealthConfig> AlternatorConfig::configured_node_health() const {
    return IfEnabled(settings_->node_health_set, node_health());
}

bool operator==(const AlternatorConfig& lhs, const AlternatorConfig& rhs) {
    return lhs.settings_ == rhs.settings_ || *lhs.settings_ == *rhs.settings_;
}

detail::Config detail::ConfigAccess::discovery_settings(const AlternatorConfig& config) {
    auto settings = *config.settings_;
    settings.request_timeout = settings.discovery.timeout;
    return settings;
}

std::ostream& operator<<(std::ostream& out, const AlternatorConfig& config) {
    const auto& s = detail::ConfigAccess::settings(config);
    out << "AlternatorConfig{seed_hosts=[";
    for (std::size_t i = 0; i < s.seed_hosts.size(); ++i) {
        out << (i ? "," : "") << s.seed_hosts[i];
    }
    out << "], scheme=" << s.scheme << ", port=" << s.port << (s.port_set ? "" : " (from scheme)")
        << ", region=" << s.region << ", routing_scope=";
    PrintRoutingScope(out, s.routing_scope);
    out << ", discovery=";
    PrintDiscovery(out, s.discovery);
    out << ", connect_timeout=";
    PrintDuration(out, s.connect_timeout);
    out << ", request_timeout=";
    if (s.request_timeout) {
        PrintDuration(out, *s.request_timeout);
    } else {
        out << "none";
    }
    out << ", auth=" << s.auth
        << ", retry_policy=" << s.retry_policy.kind() << ", tls=";
    PrintTls(out, s.tls);
    out << ", max_connections=" << s.max_connections
        << ", user_agent=" << s.user_agent
        << ", header_optimization=" << s.header_optimization
        << ", request_compression=" << s.request_compression
        << ", response_compression=" << s.response_compression
        << ", key_route_affinity=";
    PrintKeyRouteAffinity(out, s.key_route_affinity);
    out << ", node_health=";
    PrintNodeHealth(out, s.node_health);
    if (!s.node_health_set) {
        out << " (from discovery)";
    }
    return out << "}";
}

// AlternatorBuilder

AlternatorBuilder::AlternatorBuilder(detail::Config settings) : settings_(std::move(settings)) {}
AlternatorBuilder::AlternatorBuilder(const AlternatorBuilder& other) = default;
AlternatorBuilder::AlternatorBuilder(AlternatorBuilder&& other) = default;
AlternatorBuilder& AlternatorBuilder::operator=(const AlternatorBuilder& other) = default;
AlternatorBuilder& AlternatorBuilder::operator=(AlternatorBuilder&& other) = default;
AlternatorBuilder::~AlternatorBuilder() = default;

AlternatorConfig AlternatorBuilder::build() const {
    auto result = std::make_shared<detail::Config>(*settings_);
    if (!result->port_set) {
        result->port = detail::DefaultPort(result->scheme);
    }
    if (!result->node_health_set) {
        result->node_health = DefaultNodeHealth(result->discovery);
    }
    for (auto& host : result->seed_hosts) {
        // Only a valid bracketed IPv6 literal is unwrapped; anything else is rejected below.
        if (IsBracketed(host) && IsValidSeedHost(host)) {
            host = host.substr(1, host.size() - 2);
        }
    }
    detail::ValidateConfig(*result, detail::ConfigUse::Client);
    return detail::ConfigAccess::make<AlternatorConfig>(std::shared_ptr<const detail::Config>(std::move(result)));
}

#define SCYLLADB_ALTERNATOR_BUILDER_SETTER(name, type, field) \
    AlternatorBuilder& AlternatorBuilder::name(type value) {  \
        settings_->field = std::move(value);                  \
        return *this;                                         \
    }

SCYLLADB_ALTERNATOR_BUILDER_SETTER(seed_hosts, std::vector<std::string>, seed_hosts)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(region, std::string, region)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(connect_timeout, std::chrono::milliseconds, connect_timeout)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(request_timeout, std::optional<std::chrono::milliseconds>, request_timeout)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(scheme, Scheme, scheme)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(auth, Auth, auth)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(retry_policy, RetryPolicy, retry_policy)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(max_connections, std::uint32_t, max_connections)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(user_agent, std::string, user_agent)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(header_optimization, HeaderOptimization, header_optimization)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(request_compression, RequestCompression, request_compression)
SCYLLADB_ALTERNATOR_BUILDER_SETTER(response_compression, ResponseCompression, response_compression)

#undef SCYLLADB_ALTERNATOR_BUILDER_SETTER

AlternatorBuilder& AlternatorBuilder::seed_host(std::string value) {
    settings_->seed_hosts.push_back(std::move(value));
    return *this;
}

AlternatorBuilder& AlternatorBuilder::port(std::uint16_t value) {
    settings_->port = value;
    settings_->port_set = true;
    return *this;
}

AlternatorBuilder& AlternatorBuilder::reset_port() {
    settings_->port_set = false;
    return *this;
}

AlternatorBuilder& AlternatorBuilder::routing_scope(RoutingScope value) {
    settings_->routing_scope = detail::ConfigAccess::routing_scope(value);
    return *this;
}

AlternatorBuilder& AlternatorBuilder::discovery(DiscoveryConfig value) {
    settings_->discovery = detail::ConfigAccess::settings(value);
    return *this;
}

AlternatorBuilder& AlternatorBuilder::tls(TlsConfig value) {
    settings_->tls = detail::ConfigAccess::settings(value);
    return *this;
}

AlternatorBuilder& AlternatorBuilder::key_route_affinity(KeyRouteAffinityConfig value) {
    settings_->key_route_affinity = detail::ConfigAccess::settings(value);
    return *this;
}

AlternatorBuilder& AlternatorBuilder::node_health(NodeHealthConfig value) {
    settings_->node_health = detail::ConfigAccess::settings(value);
    settings_->node_health_set = true;
    return *this;
}

AlternatorBuilder& AlternatorBuilder::reset_node_health() {
    settings_->node_health_set = false;
    return *this;
}

} // namespace scylladb::alternator
