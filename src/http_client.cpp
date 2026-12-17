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

#include <scylladb/alternator/http_client.h>
#include <scylladb/alternator/detail/http_client.h>

#include "curl_tls.h"
#include "http_compression.h"

#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL
#include <curl/curl.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cstring>
#include <algorithm>
#include <cerrno>
#include <limits>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace scylladb::alternator {

#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL
namespace {

std::once_flag curl_init_once;

void EnsureCurlInitialized() {
    std::call_once(curl_init_once, [] {
        const auto code = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (code != CURLE_OK) {
            throw std::runtime_error("curl_global_init failed");
        }
    });
}

std::size_t WriteBody(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* body = static_cast<std::string*>(userdata);
    body->append(ptr, size * nmemb);
    return size * nmemb;
}

std::size_t WriteHeader(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    auto* headers = static_cast<std::string*>(userdata);
    headers->append(ptr, size * nmemb);
    return size * nmemb;
}

void SetDuration(CURL* curl, CURLoption option, std::chrono::milliseconds value) {
    if (value > std::chrono::milliseconds::zero()) {
        curl_easy_setopt(curl, option, static_cast<long>(value.count()));
    }
}

void ConfigureCurlForGet(
    CURL* curl,
    const Url& url,
    const detail::Config& config,
    std::string& body,
    std::string& response_headers) {
    curl_easy_reset(curl);

    const auto url_string = url.to_string();
    curl_easy_setopt(curl, CURLOPT_URL, url_string.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &WriteBody);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, &WriteHeader);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response_headers);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXCONNECTS, static_cast<long>(config.max_connections));
    curl_easy_setopt(curl, CURLOPT_FORBID_REUSE, config.discovery.reuse_connections ? 0L : 1L);
    curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, config.discovery.reuse_connections ? 0L : 1L);

    SetDuration(curl, CURLOPT_TIMEOUT_MS, config.request_timeout.value_or(std::chrono::milliseconds::zero()));
    SetDuration(curl, CURLOPT_CONNECTTIMEOUT_MS, config.connect_timeout);

    if (!config.user_agent.empty()) {
        curl_easy_setopt(curl, CURLOPT_USERAGENT, config.user_agent.c_str());
    }

    if (!config.tls.trust.verifies_peer()) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    if (!config.tls.trust.ca_file().empty()) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, config.tls.trust.ca_file().c_str());
    }
    detail::ApplyClientTlsOptions(curl, config);
}

HttpResponse PerformCurlGet(CURL* curl, const Url& url, const detail::Config& config) {
    std::string body;
    std::string response_headers;
    ConfigureCurlForGet(curl, url, config, body, response_headers);

    curl_slist* headers = nullptr;
    headers = curl_slist_append(
        headers,
        config.discovery.reuse_connections ? "Connection: keep-alive" : "Connection: close");
    const auto accept_encoding_value = detail::BuildAcceptEncodingValue(detail::ConfigAccess::decoders(config.response_compression));
    if (!accept_encoding_value.empty()) {
        const auto accept_encoding = "Accept-Encoding: " + accept_encoding_value;
        headers = curl_slist_append(headers, accept_encoding.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

    const auto code = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
    if (headers != nullptr) {
        curl_slist_free_all(headers);
    }
    if (code != CURLE_OK) {
        throw std::runtime_error(curl_easy_strerror(code));
    }

    long status_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status_code);
    body = detail::DecodeHttpResponseBody(
        std::move(body),
        detail::FindHttpHeaderValue(response_headers, "content-encoding"),
        detail::ConfigAccess::decoders(config.response_compression));
    return HttpResponse{status_code, std::move(body)};
}

} // namespace

CurlHttpClient::CurlHttpClient(detail::Config config)
    : config_(std::make_unique<const detail::Config>(std::move(config))) {
    EnsureCurlInitialized();
}

CurlHttpClient::~CurlHttpClient() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (reusable_handle_ != nullptr) {
        curl_easy_cleanup(static_cast<CURL*>(reusable_handle_));
        reusable_handle_ = nullptr;
    }
}

HttpResponse CurlHttpClient::get(const Url& url) const {
    EnsureCurlInitialized();

    if (config_->discovery.reuse_connections) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (reusable_handle_ == nullptr) {
            reusable_handle_ = curl_easy_init();
            if (reusable_handle_ == nullptr) {
                throw std::runtime_error("curl_easy_init failed");
            }
        }
        return PerformCurlGet(static_cast<CURL*>(reusable_handle_), url, *config_);
    }

    CURL* raw = curl_easy_init();
    if (raw == nullptr) {
        throw std::runtime_error("curl_easy_init failed");
    }
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(raw, &curl_easy_cleanup);
    return PerformCurlGet(curl.get(), url, *config_);
}

#else
namespace {

class FdGuard {
public:
    explicit FdGuard(int fd)
        : fd_(fd) {}

    ~FdGuard() {
        if (fd_ >= 0) {
            close(fd_);
        }
    }

    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
    FdGuard(FdGuard&& other) noexcept
        : fd_(std::exchange(other.fd_, -1)) {}

    FdGuard& operator=(FdGuard&& other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) {
                close(fd_);
            }
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    [[nodiscard]] int get() const {
        return fd_;
    }

private:
    int fd_ = -1;
};

using Deadline = std::chrono::steady_clock::time_point;

Deadline DeadlineAfter(std::chrono::milliseconds timeout) {
    const auto now = std::chrono::steady_clock::now();
    const auto available = std::chrono::duration_cast<std::chrono::milliseconds>(Deadline::max() - now);
    if (timeout <= std::chrono::milliseconds::zero() || timeout >= available) {
        return Deadline::max();
    }
    return now + timeout;
}

void WaitForSocket(int fd, short events, Deadline deadline) {
    for (;;) {
        int timeout = -1;
        if (deadline != Deadline::max()) {
            const auto remaining = deadline - std::chrono::steady_clock::now();
            if (remaining <= Deadline::duration::zero()) {
                throw std::runtime_error("HTTP request timed out");
            }
            const auto milliseconds = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
            timeout = static_cast<int>(std::min<std::int64_t>(milliseconds, std::numeric_limits<int>::max()));
        }
        pollfd ready{fd, events, 0};
        const auto result = poll(&ready, 1, timeout);
        if (result > 0) {
            return;
        }
        if (result < 0 && errno != EINTR) {
            throw std::runtime_error("socket poll failed");
        }
    }
}

std::string ReadAll(int fd, Deadline deadline) {
    std::string data;
    char buffer[4096];
    while (true) {
        WaitForSocket(fd, POLLIN, deadline);
        const auto n = recv(fd, buffer, sizeof(buffer), 0);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            throw std::runtime_error("recv failed");
        }
        data.append(buffer, static_cast<std::size_t>(n));
    }
    return data;
}

void SendAll(int fd, const std::string& data, Deadline deadline) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        WaitForSocket(fd, POLLOUT, deadline);
        const auto n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            throw std::runtime_error("send failed");
        }
        if (n == 0) {
            throw std::runtime_error("send made no progress");
        }
        sent += static_cast<std::size_t>(n);
    }
}

FdGuard ConnectTcp(const Url& url, Deadline request_deadline, std::chrono::milliseconds connect_timeout) {
    const auto deadline = std::min(request_deadline, DeadlineAfter(connect_timeout));
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* raw = nullptr;
    const auto service = std::to_string(url.port);
    const int code = getaddrinfo(url.host.c_str(), service.c_str(), &hints, &raw);
    if (code != 0) {
        throw std::runtime_error(gai_strerror(code));
    }
    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> results(raw, &freeaddrinfo);

    for (auto* it = results.get(); it != nullptr; it = it->ai_next) {
        int fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) {
            continue;
        }
        FdGuard guard(fd);
        if (fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
            continue;
        }
        const auto result = connect(fd, it->ai_addr, it->ai_addrlen);
        if (result == 0) {
            return guard;
        }
        if (errno == EINPROGRESS) {
            WaitForSocket(fd, POLLOUT, deadline);
            int error = 0;
            socklen_t size = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0) {
                return guard;
            }
        }
    }
    throw std::runtime_error("connect failed");
}

HttpResponse ParseHttpResponse(
    const std::string& raw,
    const std::vector<std::shared_ptr<const ResponseDecoder>>& content_encoding_decoders) {
    const auto header_end = raw.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        throw std::runtime_error("invalid HTTP response");
    }

    const auto status_line_end = raw.find("\r\n");
    if (status_line_end == std::string::npos || status_line_end > header_end) {
        throw std::runtime_error("invalid HTTP status line");
    }

    const auto status_line = raw.substr(0, status_line_end);
    std::istringstream status_stream(status_line);
    std::string http_version;
    long status_code = 0;
    status_stream >> http_version >> status_code;
    if (http_version.rfind("HTTP/", 0) != 0 || status_code == 0) {
        throw std::runtime_error("invalid HTTP status line");
    }

    auto body = raw.substr(header_end + 4);
    body = detail::DecodeHttpResponseBody(
        std::move(body),
        detail::FindHttpHeaderValue(raw.substr(0, header_end), "content-encoding"),
        content_encoding_decoders);
    return HttpResponse{status_code, std::move(body)};
}

} // namespace

CurlHttpClient::CurlHttpClient(detail::Config config)
    : config_(std::make_unique<const detail::Config>(std::move(config))) {}

CurlHttpClient::~CurlHttpClient() = default;

HttpResponse CurlHttpClient::get(const Url& url) const {
    if (url.scheme != "http") {
        throw std::runtime_error("alternator_client_cpp was built without libcurl support; https is unavailable");
    }

    const auto path = url.path.empty() ? "/" : url.path;
    const auto target = url.query.empty() ? path : path + "?" + url.query;
    std::ostringstream request;
    request << "GET " << target << " HTTP/1.1\r\n"
            << "Host: " << url.authority() << "\r\n"
            << "Connection: close\r\n";
    const auto accept_encoding_value = detail::BuildAcceptEncodingValue(detail::ConfigAccess::decoders(config_->response_compression));
    if (!accept_encoding_value.empty()) {
        request << "Accept-Encoding: " << accept_encoding_value << "\r\n";
    }
    if (!config_->user_agent.empty()) {
        request << "User-Agent: " << config_->user_agent << "\r\n";
    }
    request << "\r\n";

    const auto deadline = DeadlineAfter(config_->request_timeout.value_or(std::chrono::milliseconds::zero()));
    auto fd = ConnectTcp(url, deadline, config_->connect_timeout);
    SendAll(fd.get(), request.str(), deadline);
    return ParseHttpResponse(
        ReadAll(fd.get(), deadline),
        detail::ConfigAccess::decoders(config_->response_compression));
}

#endif

CurlHttpClient::CurlHttpClient(const AlternatorConfig& config) : CurlHttpClient(detail::ConfigAccess::discovery_settings(config)) {}

std::shared_ptr<HttpClient> make_default_http_client(const AlternatorConfig& config) {
    return std::make_shared<CurlHttpClient>(config);
}

CurlHttpClient detail::HttpClientAccess::NewCurl(Config config) {
    return CurlHttpClient(std::move(config));
}

std::shared_ptr<HttpClient> detail::HttpClientAccess::NewDefault(const Config& config) {
    return std::shared_ptr<CurlHttpClient>(new CurlHttpClient(config));
}

} // namespace scylladb::alternator
