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

#include "curl_tls.h"

#include <chrono>

#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL

#include <scylladb/alternator/detail/config.h>

#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_OPENSSL
#include <openssl/ssl.h>
#endif

#include <string>

namespace scylladb::alternator::detail {
namespace {

#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_OPENSSL
bool CurlUsesOpenSslBackend() {
    const auto* info = curl_version_info(CURLVERSION_NOW);
    if (info == nullptr || info->ssl_version == nullptr) {
        return false;
    }
    const std::string ssl_version = info->ssl_version;
    return ssl_version.find("OpenSSL") != std::string::npos ||
           ssl_version.find("LibreSSL") != std::string::npos ||
           ssl_version.find("BoringSSL") != std::string::npos;
}

CURLcode ConfigureSslContext(CURL*, void* ssl_context, void* userdata) {
    const auto* config = static_cast<const Config*>(userdata);
    if (config == nullptr || ssl_context == nullptr) {
        return CURLE_OK;
    }

    auto* ctx = static_cast<SSL_CTX*>(ssl_context);
    const auto& cache = config->tls.session_cache;
    if (!cache.is_enabled()) {
        SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
        return CURLE_OK;
    }

    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT);
    SSL_CTX_sess_set_cache_size(ctx, static_cast<long>(*cache.size()));
    SSL_CTX_set_timeout(ctx, static_cast<long>(std::chrono::ceil<std::chrono::seconds>(*cache.timeout()).count()));
    return CURLE_OK;
}
#endif

} // namespace

bool CurlSupportsPemBlobs() {
#if LIBCURL_VERSION_NUM >= 0x074d00
    const auto* info = curl_version_info(CURLVERSION_NOW);
    return info != nullptr && info->version_num >= 0x074d00;
#else
    return false;
#endif
}

void ApplyClientTlsOptions(CURL* curl, const Config& config) {
    // Discovery returns node IP addresses, and certificates are usually issued
    // for DNS names, so the host name check would reject them. The certificate
    // chain is still verified unless TlsTrust::insecure() turns it off.
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_SSLVERSION,
                     config.tls.min_version == TlsVersion::Tls1_3 ? CURL_SSLVERSION_TLSv1_3 : CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(curl, CURLOPT_SSL_SESSIONID_CACHE, config.tls.session_cache.is_enabled() ? 1L : 0L);
    const auto& identity = config.tls.client_identity;
    if (identity.kind() == TlsClientIdentity::Kind::Files) {
        curl_easy_setopt(curl, CURLOPT_SSLCERT, identity.certificate_file().c_str());
        curl_easy_setopt(curl, CURLOPT_SSLKEY, identity.private_key_file().c_str());
    }
#if LIBCURL_VERSION_NUM >= 0x074d00
    // TlsTrust::ca_pem() and TlsClientIdentity::pem() reject PEM text when
    // the runtime libcurl cannot take it. CURL_BLOB_COPY: curl keeps its own copy.
    const auto set_blob = [curl](CURLoption option, const std::string& pem) {
        curl_blob blob{const_cast<char*>(pem.data()), pem.size(), CURL_BLOB_COPY};
        curl_easy_setopt(curl, option, &blob);
    };
    if (config.tls.trust.kind() == TlsTrust::Kind::CaPem) {
        set_blob(CURLOPT_CAINFO_BLOB, config.tls.trust.ca_pem());
    }
    if (identity.kind() == TlsClientIdentity::Kind::Pem) {
        set_blob(CURLOPT_SSLCERT_BLOB, identity.certificate_pem());
        curl_easy_setopt(curl, CURLOPT_SSLCERTTYPE, "PEM");
        set_blob(CURLOPT_SSLKEY_BLOB, identity.private_key_pem());
        curl_easy_setopt(curl, CURLOPT_SSLKEYTYPE, "PEM");
    }
#endif
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_OPENSSL
    static const bool openssl_backend = CurlUsesOpenSslBackend();
    if (openssl_backend) {
        curl_easy_setopt(curl, CURLOPT_SSL_CTX_FUNCTION, &ConfigureSslContext);
        curl_easy_setopt(curl, CURLOPT_SSL_CTX_DATA, &config);
    }
#endif
}

} // namespace scylladb::alternator::detail

#else

#include <scylladb/alternator/detail/tls_config.h>

namespace scylladb::alternator::detail {

bool CurlSupportsPemBlobs() {
    return false;
}

} // namespace scylladb::alternator::detail

#endif
