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

#include <scylladb/alternator/detail/zlib_compression.h>
#include <scylladb/alternator/http_client.h>
#include <scylladb/alternator/detail/http_client.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>

#include <gtest/gtest.h>
#include "tls_test_server.h"
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
#include <zlib.h>

#include <array>
#endif
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace scylladb::alternator;

namespace {

class LocalHttpServer {
public:
    explicit LocalHttpServer(
        std::string body = "[\"node1.local\"]",
        std::string content_encoding = {},
        int address_family = AF_INET,
        std::chrono::milliseconds response_delay = {})
        : body_(std::move(body))
        , content_encoding_(std::move(content_encoding)) {
        fd_ = socket(address_family, SOCK_STREAM, 0);
        if (fd_ < 0) {
            throw std::runtime_error("socket failed");
        }

        int yes = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        if (address_family == AF_INET6) {
            sockaddr_in6 addr{};
            addr.sin6_family = AF_INET6;
            addr.sin6_addr = in6addr_loopback;
            addr.sin6_port = 0;
            if (bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                throw std::runtime_error("IPv6 bind failed");
            }
            socklen_t len = sizeof(addr);
            if (getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
                throw std::runtime_error("IPv6 getsockname failed");
            }
            port_ = ntohs(addr.sin6_port);
        } else {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            if (bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                throw std::runtime_error("bind failed");
            }
            socklen_t len = sizeof(addr);
            if (getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
                throw std::runtime_error("getsockname failed");
            }
            port_ = ntohs(addr.sin_port);
        }
        if (listen(fd_, 1) != 0) {
            throw std::runtime_error("listen failed");
        }

        worker_ = std::thread([this, response_delay] {
            int client = accept(fd_, nullptr, nullptr);
            if (client < 0) {
                return;
            }

            char buffer[1024];
            const auto n = recv(client, buffer, sizeof(buffer), 0);
            if (n > 0) {
                request_.assign(buffer, static_cast<std::size_t>(n));
            }
            std::this_thread::sleep_for(response_delay);

            std::ostringstream response;
            response << "HTTP/1.1 200 OK\r\n";
            if (!content_encoding_.empty()) {
                response << "Content-Encoding: " << content_encoding_ << "\r\n";
            }
            response << "Content-Length: " << body_.size() << "\r\n"
                     << "Connection: close\r\n"
                     << "\r\n"
                     << body_;
            const auto response_text = response.str();
            send(client, response_text.data(), response_text.size(), MSG_NOSIGNAL);
            close(client);
        });
    }

    ~LocalHttpServer() {
        if (fd_ >= 0) {
            close(fd_);
        }
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    [[nodiscard]] std::uint16_t Port() const {
        return port_;
    }

    [[nodiscard]] const std::string& Request() const {
        return request_;
    }

private:
    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::string body_;
    std::string content_encoding_;
    std::string request_;
    std::thread worker_;
};

class CountingHttpServer {
public:
    CountingHttpServer(int expected_requests, bool keep_alive)
        : CountingHttpServer(std::vector<int>(static_cast<std::size_t>(expected_requests), 200), keep_alive) {}

    CountingHttpServer(std::vector<int> response_statuses, bool keep_alive)
        : expected_requests_(static_cast<int>(response_statuses.size()))
        , keep_alive_(keep_alive) {
        response_statuses_ = std::move(response_statuses);
        fd_ = socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            throw std::runtime_error("socket failed");
        }

        int yes = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            throw std::runtime_error("bind failed");
        }
        if (listen(fd_, expected_requests_) != 0) {
            throw std::runtime_error("listen failed");
        }

        socklen_t len = sizeof(addr);
        if (getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            throw std::runtime_error("getsockname failed");
        }
        port_ = ntohs(addr.sin_port);

        worker_ = std::thread([this] {
            while (request_count_.load() < expected_requests_) {
                int client = accept(fd_, nullptr, nullptr);
                if (client < 0) {
                    return;
                }
                ++accept_count_;

                while (request_count_.load() < expected_requests_) {
                    auto request = ReadRequest(client);
                    if (request.empty()) {
                        break;
                    }
                    requests_.push_back(std::move(request));
                    const auto response_index = request_count_.fetch_add(1);

                    const std::string body = "[\"node1.local\"]";
                    const bool keep_connection =
                        keep_alive_ && request_count_.load() < expected_requests_;
                    const auto status_code = response_statuses_.at(static_cast<std::size_t>(response_index));
                    std::ostringstream response;
                    response << "HTTP/1.1 " << status_code << " " << ReasonPhrase(status_code) << "\r\n"
                             << "Content-Length: " << body.size() << "\r\n"
                             << "Connection: " << (keep_connection ? "keep-alive" : "close") << "\r\n"
                             << "\r\n"
                             << body;
                    const auto response_text = response.str();
                    send(client, response_text.data(), response_text.size(), 0);
                    if (!keep_connection) {
                        break;
                    }
                }
                close(client);
            }
        });
    }

    ~CountingHttpServer() {
        if (fd_ >= 0) {
            close(fd_);
        }
        Wait();
    }

    void Wait() {
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    [[nodiscard]] std::uint16_t Port() const {
        return port_;
    }

    [[nodiscard]] int AcceptCount() const {
        return accept_count_.load();
    }

    [[nodiscard]] const std::vector<std::string>& Requests() const {
        return requests_;
    }

private:
    static std::string ReasonPhrase(int status_code) {
        switch (status_code) {
        case 200:
            return "OK";
        case 400:
            return "Bad Request";
        case 500:
            return "Internal Server Error";
        case 503:
            return "Service Unavailable";
        default:
            return "Status";
        }
    }

    static std::string ReadRequest(int client) {
        std::string request;
        char buffer[1024];
        while (request.find("\r\n\r\n") == std::string::npos) {
            const auto n = recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                return {};
            }
            request.append(buffer, static_cast<std::size_t>(n));
        }
        return request;
    }

    int fd_ = -1;
    int expected_requests_ = 0;
    bool keep_alive_ = false;
    std::vector<int> response_statuses_;
    std::uint16_t port_ = 0;
    std::atomic<int> accept_count_{0};
    std::atomic<int> request_count_{0};
    std::vector<std::string> requests_;
    std::thread worker_;
};

#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
std::string CompressBody(const std::string& body, int window_bits) {
    if (body.size() > std::numeric_limits<uInt>::max()) {
        throw std::runtime_error("body too large to compress");
    }

    z_stream stream{};
    const auto init_code = deflateInit2(
        &stream,
        Z_BEST_SPEED,
        Z_DEFLATED,
        window_bits,
        8,
        Z_DEFAULT_STRATEGY);
    if (init_code != Z_OK) {
        throw std::runtime_error("deflateInit2 failed");
    }

    struct DeflateGuard {
        z_stream* stream;
        ~DeflateGuard() {
            deflateEnd(stream);
        }
    } guard{&stream};

    auto* input = reinterpret_cast<const Bytef*>(body.data());
    stream.next_in = const_cast<Bytef*>(input);
    stream.avail_in = static_cast<uInt>(body.size());

    std::array<char, 8192> buffer{};
    std::string output;
    while (true) {
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(buffer.size());

        const auto code = deflate(&stream, Z_FINISH);
        const auto produced = buffer.size() - stream.avail_out;
        output.append(buffer.data(), produced);

        if (code == Z_STREAM_END) {
            return output;
        }
        if (code != Z_OK) {
            throw std::runtime_error("deflate failed");
        }
    }
}
#endif

class TestContentEncodingDecoder final : public ResponseDecoder {
public:
    explicit TestContentEncodingDecoder(std::vector<std::string> accepted_encodings = {"br"})
        : accepted_encodings_(std::move(accepted_encodings)) {}

    std::vector<std::string> accepted_encodings() const override {
        return accepted_encodings_;
    }

    std::string decode(std::string body, const std::string& content_encoding) const override {
        return content_encoding + ":" + body;
    }

private:
    std::vector<std::string> accepted_encodings_;
};

} // namespace

bool LocalhostHasAddressFamily(int family) {
    addrinfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* raw = nullptr;
    if (getaddrinfo("localhost", nullptr, &hints, &raw) != 0) {
        return false;
    }
    freeaddrinfo(raw);
    return true;
}

TEST(HttpClient, PerformsPlainHttpGet) {
    LocalHttpServer server;

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    auto client = detail::NewCurlHttpClient(cfg);

    auto response = client.get(Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes", "dc=dc1"));

    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, "[\"node1.local\"]");
    EXPECT_NE(server.Request().find("GET /localnodes?dc=dc1 HTTP/1.1"), std::string::npos);
    EXPECT_EQ(server.Request().find("Accept-Encoding:"), std::string::npos);
}

TEST(HttpClient, TimesOutWhenPeerDoesNotRespond) {
    LocalHttpServer server("[]", {}, AF_INET, std::chrono::milliseconds{500});
    detail::Config cfg;
    cfg.request_timeout = std::chrono::milliseconds{50};
    auto client = detail::NewCurlHttpClient(cfg);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_THROW((void)client.get(Url("http", "127.0.0.1", server.Port())), std::runtime_error);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds{400});
}

TEST(HttpClient, VeryLargeTimeoutsDoNotOverflow) {
    LocalHttpServer server;
    detail::Config cfg;
    cfg.request_timeout = std::chrono::milliseconds::max();
    cfg.connect_timeout = std::chrono::milliseconds::max();
    auto client = detail::NewCurlHttpClient(cfg);
    EXPECT_EQ(client.get(Url("http", "127.0.0.1", server.Port())).status_code, 200);
}

TEST(HttpClient, PerformsPlainHttpGetOverIPv6Literal) {
    LocalHttpServer server("[\"::1\"]", {}, AF_INET6);

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    auto client = detail::NewCurlHttpClient(cfg);
    const auto url = Url("http", "::1", server.Port()).with_path_and_query("/localnodes");

    const auto response = client.get(url);

    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, "[\"::1\"]");
    EXPECT_EQ(url.authority(), "[::1]:" + std::to_string(server.Port()));
    EXPECT_EQ(url.to_string(), "http://[::1]:" + std::to_string(server.Port()) + "/localnodes");
    EXPECT_NE(server.Request().find("Host: [::1]:" + std::to_string(server.Port())), std::string::npos);
}

TEST(HttpClient, DualStackDnsFallsBackToReachableIPv4) {
    if (!LocalhostHasAddressFamily(AF_INET) || !LocalhostHasAddressFamily(AF_INET6)) {
        GTEST_SKIP() << "localhost does not resolve to both IPv4 and IPv6";
    }
    LocalHttpServer server;

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.connect_timeout = std::chrono::milliseconds(500);
    auto client = detail::NewCurlHttpClient(cfg);

    EXPECT_EQ(client.get(Url("http", "localhost", server.Port()).with_path_and_query("/localnodes")).status_code, 200);
}

TEST(HttpClient, DualStackDnsFallsBackToReachableIPv6) {
    if (!LocalhostHasAddressFamily(AF_INET) || !LocalhostHasAddressFamily(AF_INET6)) {
        GTEST_SKIP() << "localhost does not resolve to both IPv4 and IPv6";
    }
    LocalHttpServer server("[\"::1\"]", {}, AF_INET6);

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.connect_timeout = std::chrono::milliseconds(500);
    auto client = detail::NewCurlHttpClient(cfg);

    EXPECT_EQ(client.get(Url("http", "localhost", server.Port()).with_path_and_query("/localnodes")).status_code, 200);
}

TEST(HttpClient, RequestsAndDecodesGzipResponse) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    const std::string body = "[\"node1.local\"]";
    LocalHttpServer server(CompressBody(body, MAX_WBITS + 16), "gzip");

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.response_compression = ResponseCompression::custom({std::make_shared<detail::ZlibContentEncodingDecoder>()});
    auto client = detail::NewCurlHttpClient(cfg);

    auto response = client.get(Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes"));

    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, body);
    EXPECT_NE(server.Request().find("Accept-Encoding: gzip"), std::string::npos);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(HttpClient, ZlibRequestCompressorRoundTripsWithZlibDecoder) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    const std::string body = R"({"TableName":"orders","Limit":10})";
    const detail::ZlibRequestCompressor compressor(0);
    const detail::ZlibContentEncodingDecoder decoder({"gzip"});
    std::istringstream input(body);
    std::ostringstream output;

    EXPECT_EQ(compressor.content_encoding(), "gzip");
    EXPECT_TRUE(compressor.compress(input, body.size(), output));
    EXPECT_EQ(decoder.decode(output.str(), compressor.content_encoding()), body);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(HttpClient, ZlibRequestCompressorSkipsBodiesBelowMinimumSize) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    const std::string body = R"({"TableName":"orders"})";
    const detail::ZlibRequestCompressor compressor(1024);
    std::istringstream input(body);
    std::ostringstream output;

    EXPECT_FALSE(compressor.compress(input, body.size(), output));
    EXPECT_EQ(output.str(), "");
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(HttpClient, CanUseExplicitZlibContentEncodingDecoder) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    const std::string body = "[\"node1.local\"]";
    LocalHttpServer server(CompressBody(body, MAX_WBITS + 16), "gzip");

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.response_compression = ResponseCompression::custom({std::make_shared<detail::ZlibContentEncodingDecoder>()});
    auto client = detail::NewCurlHttpClient(cfg);

    auto response = client.get(Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes"));

    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, body);
    EXPECT_NE(server.Request().find("Accept-Encoding: gzip"), std::string::npos);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(HttpClient, CanAdvertiseZlibContentEncodingSubset) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    const std::string body = "[\"node1.local\"]";
    LocalHttpServer server(CompressBody(body, MAX_WBITS + 16), "gzip");

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.response_compression = ResponseCompression::custom({
        std::make_shared<detail::ZlibContentEncodingDecoder>(std::vector<std::string>{"gzip"}),
    });
    auto client = detail::NewCurlHttpClient(cfg);

    auto response = client.get(Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes"));

    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, body);
    EXPECT_NE(server.Request().find("Accept-Encoding: gzip"), std::string::npos);
    EXPECT_EQ(server.Request().find("deflate"), std::string::npos);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(HttpClient, RequestsAndDecodesDeflateResponse) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    const std::string body = "[\"node1.local\"]";
    LocalHttpServer server(CompressBody(body, MAX_WBITS), "deflate");

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.response_compression = ResponseCompression::custom({std::make_shared<detail::ZlibContentEncodingDecoder>()});
    auto client = detail::NewCurlHttpClient(cfg);

    auto response = client.get(Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes"));

    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, body);
    EXPECT_NE(server.Request().find("Accept-Encoding: gzip, deflate"), std::string::npos);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(HttpClient, CanAdvertiseGzipAndCustomZstdResponseEncodings) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    LocalHttpServer server("encoded-body", "zstd");

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.response_compression = ResponseCompression::custom({
        std::make_shared<detail::ZlibContentEncodingDecoder>(std::vector<std::string>{"gzip"}),
        std::make_shared<TestContentEncodingDecoder>(std::vector<std::string>{"zstd"}),
    });
    auto client = detail::NewCurlHttpClient(cfg);

    auto response = client.get(Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes"));

    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, "zstd:encoded-body");
    EXPECT_NE(server.Request().find("Accept-Encoding: gzip, zstd"), std::string::npos);
    EXPECT_EQ(server.Request().find("deflate"), std::string::npos);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(HttpClient, RejectsUnacceptedResponseEncoding) {
    LocalHttpServer server("encoded", "deflate");

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.response_compression = ResponseCompression::custom(
        {std::make_shared<TestContentEncodingDecoder>(std::vector<std::string>{"gzip"})});
    auto client = detail::NewCurlHttpClient(cfg);

    EXPECT_THROW(
        (void)client.get(Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes")),
        std::runtime_error);
}

TEST(HttpClient, UsesCustomContentEncodingDecoder) {
    LocalHttpServer server("encoded-body", "br");

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.response_compression = ResponseCompression::custom({std::make_shared<TestContentEncodingDecoder>()});
    auto client = detail::NewCurlHttpClient(cfg);

    auto response = client.get(Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes"));

    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, "br:encoded-body");
    EXPECT_NE(server.Request().find("Accept-Encoding: br"), std::string::npos);
}

TEST(HttpClient, RejectsUnsupportedZlibResponseEncoding) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    EXPECT_THROW(
        detail::ZlibContentEncodingDecoder(std::vector<std::string>{"zstd"}),
        std::invalid_argument);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(HttpClient, DoesNotAdvertiseResponseCompressionByDefault) {
    LocalHttpServer server;

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    auto client = detail::NewCurlHttpClient(cfg);

    auto response = client.get(Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes"));

    EXPECT_EQ(response.status_code, 200);
    EXPECT_EQ(response.body, "[\"node1.local\"]");
    EXPECT_EQ(server.Request().find("Accept-Encoding:"), std::string::npos);
}

TEST(HttpClient, ReusesDiscoveryConnectionByDefaultWithCurl) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL
    CountingHttpServer server(2, true);

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.discovery.reuse_connections = true;
    auto client = detail::NewCurlHttpClient(cfg);
    const auto url = Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes");

    EXPECT_EQ(client.get(url).status_code, 200);
    EXPECT_EQ(client.get(url).status_code, 200);
    server.Wait();

    EXPECT_EQ(server.Requests().size(), 2U);
    EXPECT_EQ(server.AcceptCount(), 1);
#else
    GTEST_SKIP() << "libcurl support is not enabled";
#endif
}

TEST(HttpClient, ReusesDiscoveryConnectionAfterRepeatedNonSuccessResponsesWithCurl) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL
    CountingHttpServer server(std::vector<int>{500, 503, 200}, true);

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.discovery.reuse_connections = true;
    auto client = detail::NewCurlHttpClient(cfg);
    const auto url = Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes");

    EXPECT_EQ(client.get(url).status_code, 500);
    EXPECT_EQ(client.get(url).status_code, 503);
    EXPECT_EQ(client.get(url).status_code, 200);
    server.Wait();

    EXPECT_EQ(server.Requests().size(), 3U);
    EXPECT_EQ(server.AcceptCount(), 1);
#else
    GTEST_SKIP() << "libcurl support is not enabled";
#endif
}

TEST(HttpClient, CanDisableDiscoveryConnectionReuseWithCurl) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL
    CountingHttpServer server(2, false);

    detail::Config cfg;
    cfg.scheme = Scheme::Http;
    cfg.discovery.reuse_connections = false;
    auto client = detail::NewCurlHttpClient(cfg);
    const auto url = Url("http", "127.0.0.1", server.Port()).with_path_and_query("/localnodes");

    EXPECT_EQ(client.get(url).status_code, 200);
    EXPECT_EQ(client.get(url).status_code, 200);
    server.Wait();

    EXPECT_EQ(server.Requests().size(), 2U);
    EXPECT_EQ(server.AcceptCount(), 2);
#else
    GTEST_SKIP() << "libcurl support is not enabled";
#endif
}

TEST(HttpClient, VerifiesTlsHostnameWithCustomCa) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL && SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_OPENSSL
    for (const bool matches : {true, false}) {
        LocalTlsServer server;
        detail::Config config;
        config.scheme = Scheme::Https;
        config.tls.trust = TlsTrust::ca_file(server.CaFile());
        config.request_timeout = std::chrono::seconds{5};
        auto client = detail::NewCurlHttpClient(config);
        const auto url = Url("https", matches ? "localhost" : "127.0.0.1", server.Port())
            .with_path_and_query("/localnodes");
        if (matches) {
            EXPECT_EQ(client.get(url).status_code, 200);
        } else {
            EXPECT_THROW(client.get(url), std::runtime_error);
        }
    }
#else
    GTEST_SKIP() << "libcurl and OpenSSL are required";
#endif
}

TEST(HttpClient, ExplicitInsecureTlsSkipsHostnameVerification) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL && SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_OPENSSL
    LocalTlsServer server;
    detail::Config config;
    config.scheme = Scheme::Https;
    config.tls.trust = TlsTrust::insecure();
    config.request_timeout = std::chrono::seconds{5};
    auto client = detail::NewCurlHttpClient(config);
    EXPECT_EQ(client.get(Url("https", "127.0.0.1", server.Port())).status_code, 200);
#else
    GTEST_SKIP() << "libcurl and OpenSSL are required";
#endif
}
