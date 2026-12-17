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
#include <string>

#include <scylladb/alternator/detail/config_issues.h>
#include <scylladb/alternator/tls_config.h>

namespace scylladb::alternator::detail {

// Storage behind TlsTrust. Not part of the stable API.
struct TlsTrustSettings {
    alternator::TlsTrust::Kind kind = alternator::TlsTrust::Kind::System;
    // The CA file path or PEM text; empty for the other kinds.
    std::string value;
};

// Storage behind TlsClientIdentity.
struct TlsClientIdentitySettings {
    alternator::TlsClientIdentity::Kind kind = alternator::TlsClientIdentity::Kind::None;
    // Paths for Kind::Files, PEM text for Kind::Pem; empty for Kind::None.
    std::string certificate;
    std::string private_key;
};

// Storage behind TlsSessionCache and TlsSessionCacheBuilder.
struct TlsSessionCacheSettings {
    bool enabled = true;
    std::uint32_t size = 1024;
    std::chrono::milliseconds timeout = std::chrono::hours(24);
};

// Storage behind TlsConfig.
struct TlsConfig {
    alternator::TlsTrust trust = alternator::TlsTrust::system();
    alternator::TlsClientIdentity client_identity = alternator::TlsClientIdentity::none();
    TlsVersion min_version = TlsVersion::Tls1_2;
    alternator::TlsSessionCache session_cache = alternator::TlsSessionCache::enabled();
};

bool operator==(const TlsConfig& lhs, const TlsConfig& rhs);

// Adds an issue for a min_version that is not a TlsVersion; TlsTrust and
// TlsClientIdentity check themselves.
void ValidateTlsConfig(const TlsConfig& config, ConfigIssues& issues);

// Whether the libcurl in use accepts in-memory PEM for the CA bundle and
// client identity (libcurl 7.77 or newer).
bool CurlSupportsPemBlobs();

} // namespace scylladb::alternator::detail
