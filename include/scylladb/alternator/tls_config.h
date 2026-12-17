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

#include <scylladb/alternator/config_error.h>
#include <scylladb/alternator/detail/owned.h>

namespace scylladb::alternator {

namespace detail {
struct TlsConfig;
struct TlsTrustSettings;
struct TlsClientIdentitySettings;
struct TlsSessionCacheSettings;
struct ConfigAccess;
} // namespace detail

class TlsConfigBuilder;
class TlsSessionCacheBuilder;

// The oldest TLS protocol version a connection may use.
enum class TlsVersion { Tls1_2, Tls1_3 };

// Writes "tls1.2" or "tls1.3".
std::ostream& operator<<(std::ostream& out, TlsVersion version);

// How the server certificate is verified; cheap to copy.
//
// The host name is not checked: the client connects to the IP addresses
// discovery returns, which certificates issued for DNS names do not list. Any
// certificate that chains to a trusted CA is accepted for any node.
//
// Files are opened by libcurl for every new connection, not by the
// configuration: a replaced file is picked up without building a new client,
// and a missing or unreadable one fails those connections.
class TlsTrust {
public:
    enum class Kind { System, CaFile, CaPem, Insecure };

    // Verifies the certificate chain against the system CA store.
    static TlsTrust system();
    // Verifies against the PEM CA bundle at path. Rejects an empty path.
    static TlsTrust ca_file(std::string path);
    // Verifies against a PEM CA bundle held in memory. Rejects text without a
    // PEM block, and any text with libcurl older than 7.77, which cannot take it.
    static TlsTrust ca_pem(std::string pem);
    // Verifies nothing. For tests only.
    static TlsTrust insecure();

    [[nodiscard]] Kind kind() const;
    // False for insecure().
    [[nodiscard]] bool verifies_peer() const;
    // The path given to ca_file(); empty for any other kind.
    [[nodiscard]] const std::string& ca_file() const;
    // The text given to ca_pem(); empty for any other kind.
    [[nodiscard]] const std::string& ca_pem() const;

    friend bool operator==(const TlsTrust& lhs, const TlsTrust& rhs);
    friend bool operator!=(const TlsTrust& lhs, const TlsTrust& rhs) { return !(lhs == rhs); }

private:
    explicit TlsTrust(std::shared_ptr<const detail::TlsTrustSettings> settings);
    std::shared_ptr<const detail::TlsTrustSettings> settings_;
};

// Writes "system", "ca_file{<path>}", "ca_pem" or "insecure"; never PEM text.
std::ostream& operator<<(std::ostream& out, const TlsTrust& trust);

// The client certificate presented for mutual TLS; cheap to copy. Files are
// opened as described for TlsTrust. A private key held in memory is an
// ordinary string, not wiped when released, and libcurl keeps its own copy.
class TlsClientIdentity {
public:
    enum class Kind { None, Files, Pem };

    // Presents no client certificate.
    static TlsClientIdentity none();
    // The PEM client certificate and private key at these paths. Rejects an
    // empty path.
    static TlsClientIdentity files(std::string certificate_file, std::string private_key_file);
    // The PEM client certificate and private key held in memory. Rejects text
    // without a PEM block, and any text with libcurl older than 7.77.
    static TlsClientIdentity pem(std::string certificate_pem, std::string private_key_pem);

    [[nodiscard]] Kind kind() const;
    [[nodiscard]] bool is_set() const { return kind() != Kind::None; }
    // The paths given to files(); empty for any other kind.
    [[nodiscard]] const std::string& certificate_file() const;
    [[nodiscard]] const std::string& private_key_file() const;
    // The text given to pem(); empty for any other kind.
    [[nodiscard]] const std::string& certificate_pem() const;
    [[nodiscard]] const std::string& private_key_pem() const;

    friend bool operator==(const TlsClientIdentity& lhs, const TlsClientIdentity& rhs);
    friend bool operator!=(const TlsClientIdentity& lhs, const TlsClientIdentity& rhs) { return !(lhs == rhs); }

private:
    explicit TlsClientIdentity(std::shared_ptr<const detail::TlsClientIdentitySettings> settings);
    std::shared_ptr<const detail::TlsClientIdentitySettings> settings_;
};

// Writes "none", "files{certificate=<path>, private_key=<path>}" or "pem";
// never PEM text.
std::ostream& operator<<(std::ostream& out, const TlsClientIdentity& identity);

// TLS session resumption for connections to Alternator; cheap to copy.
class TlsSessionCache {
public:
    // Caches up to 1024 sessions for 24 hours.
    static TlsSessionCache enabled();
    static TlsSessionCache disabled();
    static TlsSessionCacheBuilder builder();
    // A builder starting from this value; from the defaults for a disabled one.
    [[nodiscard]] TlsSessionCacheBuilder to_builder() const;

    [[nodiscard]] bool is_enabled() const;
    // Unset on a disabled value.
    [[nodiscard]] std::optional<std::uint32_t> size() const;
    [[nodiscard]] std::optional<std::chrono::milliseconds> timeout() const;

    friend bool operator==(const TlsSessionCache& lhs, const TlsSessionCache& rhs);
    friend bool operator!=(const TlsSessionCache& lhs, const TlsSessionCache& rhs) { return !(lhs == rhs); }

private:
    friend class TlsSessionCacheBuilder;
    explicit TlsSessionCache(std::shared_ptr<const detail::TlsSessionCacheSettings> settings);
    std::shared_ptr<const detail::TlsSessionCacheSettings> settings_;
};

std::ostream& operator<<(std::ostream& out, const TlsSessionCache& cache);

// Builds an enabled TlsSessionCache; use TlsSessionCache::disabled() to turn caching off.
class TlsSessionCacheBuilder {
public:
    TlsSessionCacheBuilder(const TlsSessionCacheBuilder& other);
    TlsSessionCacheBuilder(TlsSessionCacheBuilder&& other);
    TlsSessionCacheBuilder& operator=(const TlsSessionCacheBuilder& other);
    TlsSessionCacheBuilder& operator=(TlsSessionCacheBuilder&& other);
    ~TlsSessionCacheBuilder();

    // Most sessions kept. Default 1024.
    TlsSessionCacheBuilder& size(std::uint32_t value);
    // Session lifetime. Default 24 hours. OpenSSL counts lifetimes in whole
    // seconds and gets the timeout rounded up to one.
    TlsSessionCacheBuilder& timeout(std::chrono::milliseconds value);
    // Rejects a zero size and a non-positive timeout.
    [[nodiscard]] TlsSessionCache build() const;

private:
    friend class TlsSessionCache;
    explicit TlsSessionCacheBuilder(detail::TlsSessionCacheSettings settings);
    detail::Owned<detail::TlsSessionCacheSettings> settings_;
};

// Immutable, validated TLS settings for discovery and DynamoDB requests alike;
// cheap to copy. They take effect only with Scheme::Https and are ignored for
// plain HTTP, so one TlsConfig can be kept while switching schemes. TLS has no
// off switch: the scheme selects it.
class TlsConfig {
public:
    // TlsTrust::system(), TlsClientIdentity::none(), TLS 1.2 or newer and
    // TlsSessionCache::enabled().
    static TlsConfig defaults();
    static TlsConfigBuilder builder();
    // A builder starting from this value.
    [[nodiscard]] TlsConfigBuilder to_builder() const;

    [[nodiscard]] const TlsTrust& trust() const;
    [[nodiscard]] const TlsClientIdentity& client_identity() const;
    [[nodiscard]] TlsVersion min_version() const;
    [[nodiscard]] const TlsSessionCache& session_cache() const;

    friend bool operator==(const TlsConfig& lhs, const TlsConfig& rhs);
    friend bool operator!=(const TlsConfig& lhs, const TlsConfig& rhs) { return !(lhs == rhs); }

private:
    friend class TlsConfigBuilder;
    friend struct detail::ConfigAccess;
    explicit TlsConfig(std::shared_ptr<const detail::TlsConfig> settings);
    std::shared_ptr<const detail::TlsConfig> settings_;
};

std::ostream& operator<<(std::ostream& out, const TlsConfig& config);

class TlsConfigBuilder {
public:
    TlsConfigBuilder(const TlsConfigBuilder& other);
    TlsConfigBuilder(TlsConfigBuilder&& other);
    TlsConfigBuilder& operator=(const TlsConfigBuilder& other);
    TlsConfigBuilder& operator=(TlsConfigBuilder&& other);
    ~TlsConfigBuilder();

    // Default TlsTrust::system().
    TlsConfigBuilder& trust(TlsTrust value);
    // Default TlsClientIdentity::none().
    TlsConfigBuilder& client_identity(TlsClientIdentity value);
    // Default TlsVersion::Tls1_2.
    TlsConfigBuilder& min_version(TlsVersion value);
    // Default TlsSessionCache::enabled(): 1024 sessions for 24 hours.
    TlsConfigBuilder& session_cache(TlsSessionCache value);
    // Rejects a min_version that is not a TlsVersion.
    [[nodiscard]] TlsConfig build() const;

private:
    friend class TlsConfig;
    explicit TlsConfigBuilder(detail::TlsConfig settings);
    detail::Owned<detail::TlsConfig> settings_;
};

} // namespace scylladb::alternator
