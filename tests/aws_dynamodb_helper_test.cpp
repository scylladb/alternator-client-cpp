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
#include <fstream>
#include <scylladb/alternator/detail/dynamodb_helper.h>
#include <scylladb/alternator/alternator_client.h>

#include <aws/core/Aws.h>
#include <aws/core/client/DefaultRetryStrategy.h>
#include <aws/core/http/HttpClient.h>
#include <aws/core/http/HttpClientFactory.h>
#include <aws/core/http/HttpResponse.h>
#include <aws/core/http/standard/StandardHttpRequest.h>
#include <aws/core/utils/json/JsonSerializer.h>
#include <aws/dynamodb/model/BatchWriteItemRequest.h>
#include <aws/dynamodb/model/DeleteItemRequest.h>
#include <aws/dynamodb/model/DeleteRequest.h>
#include <aws/dynamodb/model/ListTablesRequest.h>
#include <aws/dynamodb/model/PutItemRequest.h>
#include <aws/dynamodb/model/PutRequest.h>
#include <aws/dynamodb/model/UpdateItemRequest.h>
#include <aws/dynamodb/model/WriteRequest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <gtest/gtest.h>
#include "tls_test_server.h"
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
#include <zlib.h>

#include <array>
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cctype>
#include <cstring>
#include <future>
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
#include <limits>
#endif
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <optional>
#include <cstdlib>
#include <utility>
#include <vector>

using namespace scylladb::alternator;

namespace {

class AwsApiGuard {
public:
    explicit AwsApiGuard(Aws::SDKOptions& options)
        : options_(options) {
        Aws::InitAPI(options_);
    }

    ~AwsApiGuard() {
        Aws::ShutdownAPI(options_);
    }

    AwsApiGuard(const AwsApiGuard&) = delete;
    AwsApiGuard& operator=(const AwsApiGuard&) = delete;

private:
    Aws::SDKOptions& options_;
};

class RetryingHttpServer {
public:
    explicit RetryingHttpServer(int attempts)
        : attempts_(attempts) {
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
        if (listen(fd_, attempts_) != 0) {
            throw std::runtime_error("listen failed");
        }

        socklen_t len = sizeof(addr);
        if (getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            throw std::runtime_error("getsockname failed");
        }
        port_ = ntohs(addr.sin_port);

        worker_ = std::thread([this] {
            for (int i = 0; i < attempts_; ++i) {
                int client = accept(fd_, nullptr, nullptr);
                if (client < 0) {
                    return;
                }

                char buffer[4096];
                const auto n = recv(client, buffer, sizeof(buffer), 0);
                if (n > 0) {
                    requests_.emplace_back(buffer, static_cast<std::size_t>(n));
                }

                const std::string body = R"({"__type":"InternalServerError","message":"boom"})";
                const std::string response =
                    "HTTP/1.1 500 Internal Server Error\r\n"
                    "Content-Type: application/x-amz-json-1.0\r\n"
                    "Content-Length: " + std::to_string(body.size()) + "\r\n"
                    "Connection: close\r\n"
                    "\r\n" +
                    body;
                send(client, response.data(), response.size(), 0);
                close(client);
            }
        });
    }

    ~RetryingHttpServer() {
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

    [[nodiscard]] const std::vector<std::string>& Requests() const {
        return requests_;
    }

private:
    int fd_ = -1;
    int attempts_ = 0;
    std::uint16_t port_ = 0;
    std::vector<std::string> requests_;
    std::thread worker_;
};

struct SequencedHttpResponse {
    int status_code = 200;
    std::string reason = "OK";
    std::string body;
    std::chrono::milliseconds delay{0};
    std::vector<std::pair<std::string, std::string>> headers;
};

class KeepAliveSequenceHttpServer {
public:
    explicit KeepAliveSequenceHttpServer(std::vector<SequencedHttpResponse> responses,
                                        bool keep_connections = true,
                                        std::chrono::milliseconds wait_timeout = std::chrono::seconds{5})
        : responses_(std::move(responses))
        , keep_connections_(keep_connections)
        , wait_timeout_(wait_timeout) {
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
        if (listen(fd_, static_cast<int>(responses_.size())) != 0) {
            throw std::runtime_error("listen failed");
        }

        socklen_t len = sizeof(addr);
        if (getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            throw std::runtime_error("getsockname failed");
        }
        port_ = ntohs(addr.sin_port);

        worker_ = std::thread([this] {
            while (request_count_.load() < static_cast<int>(responses_.size())) {
                pollfd ready{fd_, POLLIN, 0};
                if (poll(&ready, 1, static_cast<int>(wait_timeout_.count())) <= 0 ||
                    (ready.revents & POLLIN) == 0) {
                    return;
                }
                int client = accept(fd_, nullptr, nullptr);
                if (client < 0) {
                    return;
                }
                ++accept_count_;
                timeval timeout{};
                timeout.tv_sec = wait_timeout_.count() / 1000;
                timeout.tv_usec = (wait_timeout_.count() % 1000) * 1000;
                if (setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
                    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
                    close(client);
                    return;
                }

                while (request_count_.load() < static_cast<int>(responses_.size())) {
                    auto request = ReadRequest(client);
                    if (request.empty()) {
                        break;
                    }
                    requests_.push_back(std::move(request));
                    const auto response_index = request_count_.fetch_add(1);
                    const bool keep_connection = keep_connections_ &&
                        request_count_.load() < static_cast<int>(responses_.size());
                    SendResponse(
                        client,
                        responses_.at(static_cast<std::size_t>(response_index)),
                        keep_connection);
                    if (!keep_connection) {
                        break;
                    }
                }

                close(client);
            }
        });
    }

    ~KeepAliveSequenceHttpServer() {
        Wait();
        if (fd_ >= 0) {
            close(fd_);
        }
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
    static bool EqualsCaseInsensitive(const std::string& lhs, const std::string& rhs) {
        if (lhs.size() != rhs.size()) {
            return false;
        }

        for (std::size_t i = 0; i < lhs.size(); ++i) {
            const auto left = static_cast<unsigned char>(lhs[i]);
            const auto right = static_cast<unsigned char>(rhs[i]);
            if (std::tolower(left) != std::tolower(right)) {
                return false;
            }
        }

        return true;
    }

    static std::size_t ContentLength(const std::string& request, std::size_t header_end) {
        std::istringstream lines(request.substr(0, header_end));
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            const auto colon = line.find(':');
            if (colon == std::string::npos) {
                continue;
            }
            if (EqualsCaseInsensitive(line.substr(0, colon), "Content-Length")) {
                return static_cast<std::size_t>(std::stoul(line.substr(colon + 1)));
            }
        }

        return 0;
    }

    static std::string ReadRequest(int client) {
        std::string request;
        char buffer[4096];
        auto header_end = std::string::npos;
        while (header_end == std::string::npos) {
            const auto n = recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                return {};
            }
            request.append(buffer, static_cast<std::size_t>(n));
            header_end = request.find("\r\n\r\n");
        }

        header_end += 4;
        const auto content_length = ContentLength(request, header_end);
        while (request.size() < header_end + content_length) {
            const auto n = recv(client, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                return {};
            }
            request.append(buffer, static_cast<std::size_t>(n));
        }

        return request;
    }

    static void SendResponse(int client, const SequencedHttpResponse& response, bool keep_connection) {
        if (response.delay > std::chrono::milliseconds::zero()) {
            std::this_thread::sleep_for(response.delay);
        }
        std::ostringstream text;
        text << "HTTP/1.1 " << response.status_code << " " << response.reason << "\r\n"
             << "Content-Type: application/x-amz-json-1.0\r\n";
        for (const auto& [name, value] : response.headers) {
            text << name << ": " << value << "\r\n";
        }
        text << "Content-Length: " << response.body.size() << "\r\n"
             << "Connection: " << (keep_connection ? "keep-alive" : "close") << "\r\n"
             << "\r\n"
             << response.body;
        const auto response_text = text.str();
        send(client, response_text.data(), response_text.size(), MSG_NOSIGNAL);
    }

    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::vector<SequencedHttpResponse> responses_;
    bool keep_connections_;
    std::chrono::milliseconds wait_timeout_;
    std::vector<std::string> requests_;
    std::atomic<int> accept_count_{0};
    std::atomic<int> request_count_{0};
    std::thread worker_;
};

std::string HostHeader(const std::string& request) {
    const std::string key = "\r\nHost: ";
    auto start = request.find(key);
    if (start == std::string::npos) {
        return {};
    }
    start += key.size();
    const auto end = request.find("\r\n", start);
    if (end == std::string::npos) {
        return {};
    }
    return request.substr(start, end - start);
}

std::string ToLowerAscii(std::string value) {
    for (auto& ch : value) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return value;
}

std::map<std::string, std::string> RequestHeaders(const std::string& request) {
    std::map<std::string, std::string> headers;
    const auto header_end = request.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        return headers;
    }

    std::istringstream lines(request.substr(0, header_end));
    std::string line;
    std::getline(lines, line);
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        auto value = line.substr(colon + 1);
        while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
            value.erase(value.begin());
        }
        headers.emplace(ToLowerAscii(line.substr(0, colon)), std::move(value));
    }
    return headers;
}

void ExpectSignedHeadersPreserved(const Aws::Http::HeaderValueCollection& before,
                                  const std::map<std::string, std::string>& after) {
    const auto authorization = before.find("authorization");
    ASSERT_NE(authorization, before.end());
    const auto received_authorization = after.find("authorization");
    ASSERT_NE(received_authorization, after.end());
    EXPECT_EQ(received_authorization->second, std::string(authorization->second.c_str()));
    const std::string value(authorization->second.c_str());
    const std::string marker = "SignedHeaders=";
    const auto start = value.find(marker);
    ASSERT_NE(start, std::string::npos);
    const auto end = value.find(',', start);
    std::istringstream names(value.substr(start + marker.size(), end - start - marker.size()));
    std::string name;
    while (std::getline(names, name, ';')) {
        const auto original = before.find(name.c_str());
        ASSERT_NE(original, before.end()) << name;
        const auto received = after.find(name);
        ASSERT_NE(received, after.end()) << name;
        EXPECT_EQ(received->second, std::string(original->second.c_str())) << name;
    }
}

std::string RequestBody(const std::string& request) {
    const auto header_end = request.find("\r\n\r\n");
    if (header_end == std::string::npos) {
        return {};
    }
    return request.substr(header_end + 4);
}

std::string ToStdString(const Aws::String& value) {
    return std::string(value.data(), value.size());
}

void ExpectPutItemRequestBody(const std::string& body, const std::string& payload = "created") {
    Aws::Utils::Json::JsonValue json(Aws::String(body.data(), body.size()));
    ASSERT_TRUE(json.WasParseSuccessful()) << json.GetErrorMessage() << "\n" << body;

    const auto root = json.View();
    ASSERT_TRUE(root.ValueExists("TableName")) << body;
    EXPECT_EQ(ToStdString(root.GetString("TableName")), "orders");

    ASSERT_TRUE(root.ValueExists("Item")) << body;
    const auto item = root.GetObject("Item");

    ASSERT_TRUE(item.ValueExists("id")) << body;
    const auto id = item.GetObject("id");
    ASSERT_TRUE(id.ValueExists("S")) << body;
    EXPECT_EQ(ToStdString(id.GetString("S")), "order-123");

    ASSERT_TRUE(item.ValueExists("payload")) << body;
    const auto payload_item = item.GetObject("payload");
    ASSERT_TRUE(payload_item.ValueExists("S")) << body;
    EXPECT_EQ(ToStdString(payload_item.GetString("S")), payload);
}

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

std::string DecompressBody(const std::string& body, int window_bits) {
    if (body.size() > std::numeric_limits<uInt>::max()) {
        throw std::runtime_error("body too large to decompress");
    }

    z_stream stream{};
    const auto init_code = inflateInit2(&stream, window_bits);
    if (init_code != Z_OK) {
        throw std::runtime_error("inflateInit2 failed");
    }

    struct InflateGuard {
        z_stream* stream;
        ~InflateGuard() {
            inflateEnd(stream);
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

        const auto code = inflate(&stream, Z_NO_FLUSH);
        const auto produced = buffer.size() - stream.avail_out;
        output.append(buffer.data(), produced);

        if (code == Z_STREAM_END) {
            return output;
        }
        if (code != Z_OK) {
            throw std::runtime_error("failed to inflate compressed HTTP body");
        }
    }
}

SequencedHttpResponse GzipJsonResponse(const std::string& json) {
    SequencedHttpResponse response;
    response.body = CompressBody(json, MAX_WBITS + 16);
    response.headers = {{"Content-Encoding", "gzip"}};
    return response;
}
#endif

std::string DescribeTableResponse(const std::string& table_name,
                                  const std::string& partition_key_name) {
    return R"({"Table":{"TableName":")" + table_name + R"(","KeySchema":[{"AttributeName":")" +
           partition_key_name + R"(","KeyType":"HASH"},{"AttributeName":"sk","KeyType":"RANGE"}]}})";
}

std::string ResourceNotFoundResponse() {
    return R"({"__type":"com.amazonaws.dynamodb.v20120810#ResourceNotFoundException","message":"not ready"})";
}

bool WaitForPartitionKeyName(const detail::DynamoDBHelper& helper,
                             const std::string& table_name,
                             const std::string& partition_key_name) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (helper.partition_key_name(table_name) == partition_key_name) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

detail::Config DiscoveryTestConfig(std::uint16_t port) {
    detail::Config cfg;
    cfg.port = port;
    cfg.scheme = Scheme::Http;
    cfg.region = "us-east-1";
    cfg.auth = Auth::static_credentials("alternator", "secret");
    cfg.discovery.active_interval = std::chrono::milliseconds{0};
    cfg.discovery.idle_interval = std::chrono::milliseconds{0};
    cfg.node_health.down_node_probe_period = std::nullopt;
    cfg.request_timeout = std::chrono::milliseconds{2000};
    cfg.connect_timeout = std::chrono::milliseconds{1000};
    cfg.key_route_affinity.type = KeyRouteAffinityType::AnyWrite;
    return cfg;
}

Aws::DynamoDB::Model::AttributeValue AwsStringValue(const std::string& value) {
    Aws::DynamoDB::Model::AttributeValue out;
    out.SetS(Aws::String(value.c_str()));
    return out;
}

Aws::DynamoDB::Model::PutItemRequest NewPutItemRequest(std::string payload = "created") {
    Aws::DynamoDB::Model::PutItemRequest request;
    request.SetTableName("orders");
    request.AddItem("id", AwsStringValue("order-123"));
    request.AddItem("payload", AwsStringValue(payload));
    return request;
}

// Keeps only Host: shows which headers the transport adds back on its own.
class HostOnlyHeaderPolicy final : public HeaderOptimizationPolicy {
public:
    [[nodiscard]] std::vector<std::string> allowed_headers(const HeaderOptimizationContext&) const override {
        return {"Host"};
    }
};

class DecliningRequestCompressor final : public RequestCompressor {
public:
    [[nodiscard]] std::string content_encoding() const override {
        return "gzip";
    }

    [[nodiscard]] bool compress(
        std::istream& input,
        std::uint64_t,
        std::ostream& output) const override {
        char buffer[256];
        while (input.read(buffer, static_cast<std::streamsize>(sizeof(buffer))) || input.gcount() > 0) {
        }
        if (input.bad()) {
            throw std::runtime_error("failed to read request body");
        }
        output << "ignored";
        return false;
    }
};

std::string PartitionKeyForHost(const detail::DynamoDBHelper& helper,
                                const std::string& table_name,
                                const std::string& host) {
    for (int i = 0; i < 128; ++i) {
        const auto key = "order-" + std::to_string(i);
        auto plan = helper.NewPartitionKeyQueryPlan({{"id", AttributeValue::from_string(key)}}, table_name);
        if (plan.next().host == host) {
            return key;
        }
    }
    return {};
}

class AffinityRetryDiscovery final : public HttpClient {
public:
    HttpResponse get(const Url& url) const override {
        if (url.query == "dc=A&rack=r1") {
            return {200, R"(["rack.invalid"])"};
        }
        EXPECT_EQ(url.query, "dc=A");
        return {200, replaced.load() ? R"(["replacement.invalid"])" : R"(["localhost","127.0.0.1"])"};
    }

    std::atomic<bool> replaced{false};
};

} // namespace

TEST(AwsDynamoDBHelper, SequenceServerWaitFinishesWithoutExpectedRequests) {
    KeepAliveSequenceHttpServer missing({{200, "OK", "{}"}}, false, std::chrono::milliseconds{50});
    missing.Wait();
    EXPECT_TRUE(missing.Requests().empty());

    KeepAliveSequenceHttpServer idle({{200, "OK", "{}"}}, true, std::chrono::milliseconds{500});
    const int client = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(client, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(idle.Port());
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(connect(client, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    idle.Wait();
    close(client);
    EXPECT_EQ(idle.AcceptCount(), 1);
    EXPECT_TRUE(idle.Requests().empty());
}

TEST(AwsDynamoDBHelper, ConfiguresClientAndInstantiatesRequestHooks) {
    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    detail::Config cfg;
    cfg.port = 8043;
    cfg.scheme = Scheme::Http;
    cfg.region = "us-east-1";
    cfg.auth = Auth::static_credentials("alternator", "secret");
    cfg.user_agent = "test-client/1.0";
    cfg.discovery.active_interval = std::chrono::milliseconds{0};
    cfg.key_route_affinity.type = KeyRouteAffinityType::AnyWrite;
    cfg.key_route_affinity.partition_keys = {{"orders", "id"}};

    detail::DynamoDBHelper helper({"node1.example.com", "node2.example.com"}, cfg);

    auto client_config = helper.NewClientConfiguration();
    EXPECT_EQ(client_config.region, "us-east-1");
    EXPECT_EQ(client_config.endpointOverride, "http://dynamodb.fake.alternator.cluster.node:8043");
    EXPECT_EQ(client_config.userAgent, "test-client/1.0");

    EXPECT_EQ(helper.partition_key_name("orders"), "id");
    EXPECT_TRUE(helper.ShouldUseKeyRouteAffinityForWrite(WriteOperationKind::PutItem, {}));

    auto plan = helper.NewPartitionKeyQueryPlan({{"id", AttributeValue::from_string("order-123")}}, "orders");
    EXPECT_FALSE(plan.next().empty());

    Aws::DynamoDB::Model::PutItemRequest request;
    helper.AttachNodeErrorReporter(request);
    EXPECT_TRUE(static_cast<bool>(request.GetRequestSignedHandler()));
    EXPECT_TRUE(static_cast<bool>(request.GetRequestRetryHandler()));
}

TEST(AwsDynamoDBHelper, PropagatesTransportConfigurationToAwsClientConfig) {
    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    detail::Config cfg;
    cfg.port = 9999;
    cfg.scheme = Scheme::Https;
    cfg.region = "us-west-2";
    cfg.tls.trust = TlsTrust::ca_file("/tmp/test-ca.pem");
    cfg.max_connections = 17;
    cfg.connect_timeout = std::chrono::milliseconds{1234};
    cfg.request_timeout = std::chrono::milliseconds{5678};
    cfg.user_agent = "transport-test/1.0";

    detail::DynamoDBHelper helper({"node1.example.com"}, cfg);

    auto client_config = helper.NewClientConfiguration();
    EXPECT_EQ(client_config.region, "us-west-2");
    EXPECT_EQ(client_config.endpointOverride, "https://dynamodb.fake.alternator.cluster.node:9999");
    EXPECT_TRUE(client_config.verifySSL);
    EXPECT_EQ(client_config.caFile, "/tmp/test-ca.pem");
    EXPECT_EQ(client_config.maxConnections, 17U);
    EXPECT_EQ(client_config.connectTimeoutMs, 1234);
    EXPECT_EQ(client_config.httpRequestTimeoutMs, 5678);
    EXPECT_EQ(client_config.requestTimeoutMs, 5678);
    EXPECT_EQ(client_config.userAgent, "transport-test/1.0");

    cfg.tls.trust = TlsTrust::insecure();
    EXPECT_FALSE(detail::DynamoDBHelper({"node1.example.com"}, cfg).NewClientConfiguration().verifySSL);
}

TEST(AwsDynamoDBHelper, DefaultsToConfiguredSdkConnectionPoolLimit) {
    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    detail::Config cfg;
    detail::DynamoDBHelper helper({"node1.example.com"}, cfg);

    auto client_config = helper.NewClientConfiguration();
    EXPECT_EQ(client_config.maxConnections, cfg.max_connections);
    EXPECT_EQ(client_config.maxConnections, 100U);
}

TEST(AwsDynamoDBHelper, AutoDiscoversPartitionKeyNameWithDescribeTable) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", DescribeTableResponse("orders", "id")},
    });

    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    auto cfg = DiscoveryTestConfig(server.Port());
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    EXPECT_EQ(helper.partition_key_name("orders"), "");

    auto plan = helper.NewPartitionKeyQueryPlan({{"id", AttributeValue::from_string("order-123")}}, "orders");
    EXPECT_FALSE(plan.next().empty());

    EXPECT_TRUE(WaitForPartitionKeyName(helper, "orders", "id"));
    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    EXPECT_NE(server.Requests()[0].find("DescribeTable"), std::string::npos);
}

TEST(AwsDynamoDBHelper, UpdatesPartitionKeyNameOnDemand) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", DescribeTableResponse("orders", "id")},
    });

    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    auto cfg = DiscoveryTestConfig(server.Port());
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    EXPECT_TRUE(helper.UpdatePartitionKeyName("orders"));
    EXPECT_EQ(helper.partition_key_name("orders"), "id");
    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    EXPECT_NE(server.Requests()[0].find("DescribeTable"), std::string::npos);
}

TEST(AwsDynamoDBHelper, PartitionKeyDiscoveryUsesItsOwnRequestTimeout) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", DescribeTableResponse("orders", "id"), std::chrono::milliseconds{300}},
        {200, "OK", "{}", std::chrono::milliseconds{150}},
    });
    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);
    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.discovery.timeout = std::chrono::milliseconds{50};
    cfg.key_route_affinity.partition_key_discovery_attempts = 1;
    detail::ClientTransport transport;
    transport.retry_strategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>("test", 0, 0);
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg, nullptr, std::move(transport));

    EXPECT_FALSE(helper.UpdatePartitionKeyName("orders"));
    EXPECT_TRUE(helper.partition_key_name("orders").empty());
    auto client = helper.NewDynamoDB();
    EXPECT_TRUE(client->ListTables(Aws::DynamoDB::Model::ListTablesRequest{}).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 2U);
    EXPECT_NE(server.Requests()[0].find("DescribeTable"), std::string::npos);
    EXPECT_NE(server.Requests()[1].find("ListTables"), std::string::npos);
}

TEST(AwsDynamoDBHelper, RetriesPartitionKeyDiscoveryAfterTransientFailure) {
    KeepAliveSequenceHttpServer server({
        {400, "Bad Request", ResourceNotFoundResponse()},
        {200, "OK", DescribeTableResponse("orders", "id")},
    });

    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.key_route_affinity.partition_key_discovery_attempts = 2;
    cfg.key_route_affinity.partition_key_discovery_initial_backoff = std::chrono::milliseconds{0};
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    EXPECT_TRUE(helper.UpdatePartitionKeyName("orders"));
    EXPECT_EQ(helper.partition_key_name("orders"), "id");
    server.Wait();

    ASSERT_EQ(server.Requests().size(), 2U);
    EXPECT_NE(server.Requests()[0].find("DescribeTable"), std::string::npos);
    EXPECT_NE(server.Requests()[1].find("DescribeTable"), std::string::npos);
}

TEST(AwsDynamoDBHelper, SuppressesDuplicatePartitionKeyDiscoveryForTable) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", DescribeTableResponse("orders", "id"), std::chrono::milliseconds{200}},
    });

    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    auto cfg = DiscoveryTestConfig(server.Port());
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    for (int i = 0; i < 3; ++i) {
        auto plan = helper.NewPartitionKeyQueryPlan({{"id", AttributeValue::from_string("order-123")}}, "orders");
        EXPECT_FALSE(plan.next().empty());
    }

    EXPECT_TRUE(WaitForPartitionKeyName(helper, "orders", "id"));
    server.Wait();

    EXPECT_EQ(server.Requests().size(), 1U);
}

TEST(AwsDynamoDBHelper, BatchWriteTriggersPartitionKeyDiscovery) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", DescribeTableResponse("orders", "id")},
    });

    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    auto cfg = DiscoveryTestConfig(server.Port());
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    auto plan = helper.NewBatchWriteQueryPlan({
        BatchWriteOperation::put_item("orders", {{"id", AttributeValue::from_string("order-123")}}),
    });
    EXPECT_FALSE(plan.next().empty());

    EXPECT_TRUE(WaitForPartitionKeyName(helper, "orders", "id"));
    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    EXPECT_NE(server.Requests()[0].find("DescribeTable"), std::string::npos);
}

TEST(AwsDynamoDBHelper, TypedPutItemUsesSameCoordinatorForSamePartitionKey) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", "{}"},
        {200, "OK", "{}"},
    });

    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.key_route_affinity.partition_keys = {{"orders", "id"}};
    detail::DynamoDBHelper helper({"127.0.0.1", "localhost"}, cfg);

    const auto partition_key = PartitionKeyForHost(helper, "orders", "127.0.0.1");
    ASSERT_NE(partition_key, "");

    auto expected_plan = helper.NewPartitionKeyQueryPlan({{"id", AttributeValue::from_string(partition_key)}}, "orders");
    const auto expected_host = expected_plan.next().authority();

    Aws::DynamoDB::Model::PutItemRequest request;
    request.SetTableName("orders");
    request.AddItem("id", AwsStringValue(partition_key));
    request.AddItem("payload", AwsStringValue("value"));

    EXPECT_TRUE(helper.PutItem(request).IsSuccess());
    EXPECT_TRUE(helper.PutItem(request).IsSuccess());
    server.Wait();

    ASSERT_EQ(server.Requests().size(), 2U);
    EXPECT_EQ(HostHeader(server.Requests()[0]), expected_host);
    EXPECT_EQ(HostHeader(server.Requests()[1]), expected_host);
    EXPECT_NE(server.Requests()[0].find("PutItem"), std::string::npos);
    EXPECT_NE(server.Requests()[1].find("PutItem"), std::string::npos);
}

TEST(AwsDynamoDBHelper, DiscoveredDatacenterAffinityUsesTransportHooksAndCapturedRetryPlan) {
    class ScopedDiscovery final : public HttpClient {
    public:
        HttpResponse get(const Url& url) const override {
            if (url.query == "dc=A&rack=r1") {
                return {200, R"(["127.0.0.1"])"};
            }
            EXPECT_EQ(url.query, "dc=A");
            return {200, R"(["127.0.0.1","localhost"])"};
        }
    };
    KeepAliveSequenceHttpServer server({
        {200, "OK", "{}"},
        {200, "OK", "{}"},
        {200, "OK", R"({"TableNames":[]})"},
        {200, "OK", "{}"},
        {500, "Internal Server Error", R"({"__type":"InternalServerError","message":"retry"})"},
        {200, "OK", "{}"},
    }, false);
    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.routing_scope = detail::NewRackScope("A", "r1");
    cfg.key_route_affinity.partition_keys = {{"orders", "id"}};
    cfg.node_health.consecutive_server_error_threshold = 1;
    cfg.node_health.quarantine_success_threshold = 2;
    cfg.header_optimization = HeaderOptimization::allowlist({"Host", "X-Amz-Target", "Content-Length"});
    auto prepared_helper = std::make_unique<detail::DynamoDBHelper>(
        std::vector<std::string>{"127.0.0.1"}, cfg, std::make_shared<ScopedDiscovery>());
    prepared_helper->update_live_nodes();
    Aws::SDKOptions sdk_options;
    prepared_helper->ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);
    auto helper = std::move(prepared_helper);
    const auto key = PartitionKeyForHost(*helper, "orders", "localhost");
    EXPECT_FALSE(key.empty());
    const Url peer("http", "localhost", server.Port());
    const Url rack("http", "127.0.0.1", server.Port());
    auto put = NewPutItemRequest();
    put.AddItem("id", AwsStringValue(key));
    EXPECT_TRUE(helper->PutItem(put).IsSuccess());

    Aws::DynamoDB::Model::PutRequest batch_put;
    batch_put.AddItem("id", AwsStringValue(key));
    Aws::DynamoDB::Model::WriteRequest write;
    write.SetPutRequest(batch_put);
    Aws::DynamoDB::Model::BatchWriteItemRequest batch;
    batch.AddRequestItems("orders", {write});
    EXPECT_TRUE(helper->BatchWriteItem(batch).IsSuccess());
    Aws::DynamoDB::Model::ListTablesRequest read;
    EXPECT_TRUE(helper->NewDynamoDB()->ListTables(read).IsSuccess());
    Aws::DynamoDB::Model::PutItemRequest missing_key;
    missing_key.SetTableName("orders");
    EXPECT_TRUE(helper->PutItem(missing_key).IsSuccess());
    EXPECT_TRUE(helper->PutItem(put).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 6U);
    for (std::size_t i = 0; i < server.Requests().size(); ++i) {
        EXPECT_EQ(HostHeader(server.Requests()[i]), (i == 2 || i == 3 || i == 5 ? rack : peer).authority());
        EXPECT_EQ(RequestHeaders(server.Requests()[i]).count("content-type"), 1U);
    }
    const auto active = helper->Nodes()->active_key_route_affinity_nodes();
    EXPECT_EQ(active, std::vector<Url>({rack}));
    helper->report_node_result(peer, NodeHealthObservation::Success);
    EXPECT_EQ(helper->Nodes()->active_key_route_affinity_nodes(), std::vector<Url>({rack}));
    helper->report_node_result(peer, NodeHealthObservation::Success);
    EXPECT_EQ(helper->Nodes()->active_key_route_affinity_nodes(), sort_and_dedupe_nodes({rack, peer}));
}

TEST(AwsDynamoDBHelper, AffinitySdkRetriesKeepCapturedNodesAcrossRefreshForSingleAndBatchWrites) {
    KeepAliveSequenceHttpServer server({
        {503, "Service Unavailable", R"({"__type":"ServiceUnavailable","message":"retry"})"},
        {200, "OK", "{}"},
        {503, "Service Unavailable", R"({"__type":"ServiceUnavailable","message":"retry"})"},
        {200, "OK", "{}"},
    }, false);
    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.routing_scope = detail::NewRackScope("A", "r1");
    cfg.key_route_affinity.partition_keys = {{"orders", "id"}};
    cfg.node_health.disabled = true;
    auto discovery = std::make_shared<AffinityRetryDiscovery>();
    auto prepared = std::make_unique<detail::DynamoDBHelper>(std::vector<std::string>{"127.0.0.1"}, cfg, discovery);
    prepared->update_live_nodes();
    Aws::SDKOptions options;
    prepared->ApplyToSDKOptions(options);
    AwsApiGuard api(options);
    auto helper = std::move(prepared);
    const auto key = PartitionKeyForHost(*helper, "orders", "localhost");
    ASSERT_FALSE(key.empty());
    auto refresh = [&](const Aws::AmazonWebServiceRequest&) {
        discovery->replaced = true;
        helper->update_live_nodes();
    };
    auto put = NewPutItemRequest();
    put.AddItem("id", AwsStringValue(key));
    put.SetRequestRetryHandler(refresh);
    EXPECT_TRUE(helper->PutItem(put).IsSuccess());
    const auto refreshed = helper->Nodes()->active_key_route_affinity_nodes();
    ASSERT_EQ(refreshed.size(), 1U);
    EXPECT_EQ(refreshed.front().host, "replacement.invalid");

    discovery->replaced = false;
    helper->update_live_nodes();
    Aws::DynamoDB::Model::PutRequest item;
    item.AddItem("id", AwsStringValue(key));
    Aws::DynamoDB::Model::WriteRequest write;
    write.SetPutRequest(item);
    Aws::DynamoDB::Model::BatchWriteItemRequest batch;
    batch.AddRequestItems("orders", {write});
    batch.SetRequestRetryHandler(refresh);
    EXPECT_TRUE(helper->BatchWriteItem(batch).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 4U);
    for (std::size_t i = 0; i < server.Requests().size(); ++i) {
        EXPECT_EQ(HostHeader(server.Requests()[i]),
                  Url("http", i % 2 == 0 ? "localhost" : "127.0.0.1", server.Port()).authority());
    }
}

TEST(AwsDynamoDBHelper, AffinityRetryHealthUsesActualAttemptsAndPreservesFallbackReporter) {
    enum class Factory { None, RequestOwner, OtherHelper };
    for (const auto factory : {Factory::None, Factory::RequestOwner, Factory::OtherHelper}) {
        const bool use_transport = factory != Factory::None;
        for (const bool batch_write : {false, true}) {
            for (const int failed_attempts : {1, 2}) {
                SCOPED_TRACE(::testing::Message() << "factory=" << static_cast<int>(factory)
                             << " batch=" << batch_write << " failures=" << failed_attempts);
                std::vector<SequencedHttpResponse> responses;
                for (int i = 0; i < failed_attempts; ++i) {
                    responses.push_back({503, "Service Unavailable",
                        R"({"__type":"ServiceUnavailable","message":"retry"})"});
                }
                responses.push_back({200, "OK", "{}"});
                KeepAliveSequenceHttpServer server(std::move(responses), false);
                auto cfg = DiscoveryTestConfig(server.Port());
                cfg.routing_scope = detail::NewRackScope("A", "r1");
                cfg.key_route_affinity.partition_keys = {{"orders", "id"}};
                cfg.node_health.consecutive_server_error_threshold = 3;
                cfg.node_health.quarantine_success_threshold = 2;
                auto prepared = std::make_unique<detail::DynamoDBHelper>(
                    std::vector<std::string>{"127.0.0.1"}, cfg, std::make_shared<AffinityRetryDiscovery>());
                prepared->update_live_nodes();
                auto foreign = std::make_unique<detail::DynamoDBHelper>(
                    std::vector<std::string>{"foreign.invalid"}, cfg);
                const auto foreign_membership = foreign->Nodes()->active_key_route_affinity_nodes();
                Aws::SDKOptions options;
                if (factory == Factory::RequestOwner) {
                    prepared->ApplyToSDKOptions(options);
                } else if (factory == Factory::OtherHelper) {
                    foreign->ApplyToSDKOptions(options);
                }
                AwsApiGuard api(options);
                auto helper = std::move(prepared);
                const auto key = PartitionKeyForHost(*helper, "orders", "localhost");
                ASSERT_FALSE(key.empty());
                int signed_attempts = 0;
                int retries = 0;
                auto signed_handler = [&](const Aws::Http::HttpRequest&) { ++signed_attempts; };
                auto retry_handler = [&](const Aws::AmazonWebServiceRequest&) { ++retries; };
                if (batch_write) {
                    Aws::DynamoDB::Model::PutRequest item;
                    item.AddItem("id", AwsStringValue(key));
                    Aws::DynamoDB::Model::WriteRequest write;
                    write.SetPutRequest(item);
                    Aws::DynamoDB::Model::BatchWriteItemRequest request;
                    request.AddRequestItems("orders", {write});
                    request.SetRequestSignedHandler(signed_handler);
                    request.SetRequestRetryHandler(retry_handler);
                    EXPECT_TRUE(helper->BatchWriteItem(request).IsSuccess());
                } else {
                    auto request = NewPutItemRequest();
                    request.AddItem("id", AwsStringValue(key));
                    request.SetRequestSignedHandler(signed_handler);
                    request.SetRequestRetryHandler(retry_handler);
                    EXPECT_TRUE(helper->PutItem(request).IsSuccess());
                }
                server.Wait();
                EXPECT_EQ(signed_attempts, failed_attempts + 1);
                EXPECT_EQ(retries, failed_attempts);
                ASSERT_EQ(server.Requests().size(), static_cast<std::size_t>(failed_attempts + 1));
                const Url first("http", "localhost", server.Port());
                const Url second("http", "127.0.0.1", server.Port());
                for (std::size_t i = 0; i < server.Requests().size(); ++i) {
                    EXPECT_EQ(HostHeader(server.Requests()[i]),
                              (use_transport && i > 0 ? second : first).authority());
                }
                const auto both = sort_and_dedupe_nodes({first, second});
                EXPECT_EQ(foreign->Nodes()->active_key_route_affinity_nodes(), foreign_membership);
                EXPECT_EQ(helper->Nodes()->active_key_route_affinity_nodes(), both);
                // Each failed attempt counts once against its actual destination.
                // Without the transport, all attempts use the first endpoint and
                // retain the SDK retry reporter's existing error-only observations.
                const int first_errors = use_transport ? 1 : failed_attempts;
                for (int i = first_errors; i < 2; ++i) {
                    helper->report_node_result(first, NodeHealthObservation::ServerError);
                }
                EXPECT_EQ(helper->Nodes()->active_key_route_affinity_nodes(), both);
                helper->report_node_result(first, NodeHealthObservation::ServerError);
                EXPECT_EQ(helper->Nodes()->active_key_route_affinity_nodes(), std::vector<Url>({second}));
                // A successful retry at the second node leaves its error count reset.
                helper->report_node_result(second, NodeHealthObservation::ServerError);
                helper->report_node_result(second, NodeHealthObservation::ServerError);
                EXPECT_EQ(helper->Nodes()->active_key_route_affinity_nodes(), std::vector<Url>({second}));
            }
        }
    }
}

TEST(AwsDynamoDBHelper, AffinityWithoutUsableTargetsKeepsOrdinarySdkRetrySelection) {
    class ScopedDiscovery final : public HttpClient {
    public:
        HttpResponse get(const Url& url) const override {
            if (url.query == "dc=A&rack=r1") {
                return {200, R"(["localhost","127.0.0.1"])"};
            }
            EXPECT_EQ(url.query, "dc=A");
            return {200, R"(["affinity.invalid"])"};
        }
    };
    for (const bool batch_write : {false, true}) {
        SCOPED_TRACE(batch_write);
        KeepAliveSequenceHttpServer server({
            {503, "Service Unavailable", R"({"__type":"ServiceUnavailable","message":"retry"})"},
            {503, "Service Unavailable", R"({"__type":"ServiceUnavailable","message":"retry"})"},
            {200, "OK", "{}"},
        }, false);
        auto cfg = DiscoveryTestConfig(server.Port());
        cfg.routing_scope = detail::NewRackScope("A", "r1");
        cfg.key_route_affinity.partition_keys = {{"orders", "id"}};
        cfg.node_health.consecutive_server_error_threshold = 1;
        cfg.node_health.quarantine_success_threshold = 2;
        auto prepared = std::make_unique<detail::DynamoDBHelper>(
            std::vector<std::string>{"127.0.0.1"}, cfg, std::make_shared<ScopedDiscovery>());
        prepared->update_live_nodes();
        Aws::SDKOptions options;
        prepared->ApplyToSDKOptions(options);
        AwsApiGuard api(options);
        auto helper = std::move(prepared);
        helper->report_node_result(Url("http", "affinity.invalid", server.Port()),
                                 NodeHealthObservation::ConnectionFailure);
        ASSERT_TRUE(helper->Nodes()->active_key_route_affinity_nodes().empty());
        const auto key = PartitionKeyForHost(*helper, "orders", "localhost");
        ASSERT_FALSE(key.empty());
        const Url first("http", "localhost", server.Port());
        const Url second("http", "127.0.0.1", server.Port());
        int retries = 0;
        auto recover_first = [&](const Aws::AmazonWebServiceRequest&) {
            if (++retries == 2) {
                helper->report_node_result(first, NodeHealthObservation::Success);
                helper->report_node_result(first, NodeHealthObservation::Success);
            }
        };
        if (batch_write) {
            Aws::DynamoDB::Model::PutRequest item;
            item.AddItem("id", AwsStringValue(key));
            Aws::DynamoDB::Model::WriteRequest write;
            write.SetPutRequest(item);
            Aws::DynamoDB::Model::BatchWriteItemRequest request;
            request.AddRequestItems("orders", {write});
            request.SetRequestRetryHandler(recover_first);
            EXPECT_TRUE(helper->BatchWriteItem(request).IsSuccess());
        } else {
            auto request = NewPutItemRequest();
            request.AddItem("id", AwsStringValue(key));
            request.SetRequestRetryHandler(recover_first);
            EXPECT_TRUE(helper->PutItem(request).IsSuccess());
        }
        server.Wait();
        ASSERT_EQ(server.Requests().size(), 3U);
        EXPECT_EQ(HostHeader(server.Requests()[0]), first.authority());
        EXPECT_EQ(HostHeader(server.Requests()[1]), second.authority());
        EXPECT_EQ(HostHeader(server.Requests()[2]), first.authority());
        EXPECT_EQ(retries, 2);
    }
}

TEST(AwsDynamoDBHelper, ConcurrentAffinityCallsHaveIndependentSdkRetryPlans) {
    KeepAliveSequenceHttpServer server({
        {503, "Service Unavailable", R"({"__type":"ServiceUnavailable","message":"retry"})"},
        {503, "Service Unavailable", R"({"__type":"ServiceUnavailable","message":"retry"})"},
        {200, "OK", "{}"},
        {200, "OK", "{}"},
    }, false);
    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.routing_scope = detail::NewRackScope("A", "r1");
    cfg.key_route_affinity.partition_keys = {{"orders", "id"}};
    cfg.node_health.disabled = true;
    auto prepared = std::make_unique<detail::DynamoDBHelper>(
        std::vector<std::string>{"127.0.0.1"}, cfg, std::make_shared<AffinityRetryDiscovery>());
    prepared->update_live_nodes();
    Aws::SDKOptions options;
    prepared->ApplyToSDKOptions(options);
    AwsApiGuard api(options);
    auto helper = std::move(prepared);
    auto put = NewPutItemRequest();
    const auto key = PartitionKeyForHost(*helper, "orders", "localhost");
    ASSERT_FALSE(key.empty());
    put.AddItem("id", AwsStringValue(key));
    std::mutex mutex;
    std::condition_variable ready;
    int failed_attempts = 0;
    put.SetRequestRetryHandler([&](const Aws::AmazonWebServiceRequest&) {
        std::unique_lock<std::mutex> lock(mutex);
        ++failed_attempts;
        ready.notify_all();
        EXPECT_TRUE(ready.wait_for(lock, std::chrono::seconds{5}, [&] { return failed_attempts == 2; }));
    });
    std::atomic<int> successes{0};
    auto call = [&] { if (helper->PutItem(put).IsSuccess()) { ++successes; } };
    auto first = std::async(std::launch::async, call);
    auto second = std::async(std::launch::async, call);
    first.get();
    second.get();
    server.Wait();
    EXPECT_EQ(successes.load(), 2);
    ASSERT_EQ(server.Requests().size(), 4U);
    EXPECT_EQ(HostHeader(server.Requests()[0]), Url("http", "localhost", server.Port()).authority());
    EXPECT_EQ(HostHeader(server.Requests()[1]), Url("http", "localhost", server.Port()).authority());
    EXPECT_EQ(HostHeader(server.Requests()[2]), Url("http", "127.0.0.1", server.Port()).authority());
    EXPECT_EQ(HostHeader(server.Requests()[3]), Url("http", "127.0.0.1", server.Port()).authority());
}

TEST(AwsDynamoDBHelper, BatchWithoutKnownPartitionKeysKeepsOrdinaryRouting) {
    class ScopedDiscovery final : public HttpClient {
    public:
        HttpResponse get(const Url& url) const override {
            return {200, url.query == "dc=A" ? R"(["localhost"])" : R"(["127.0.0.1"])"};
        }
    };
    const auto body = R"({"Table":{"KeySchema":[{"AttributeName":"id","KeyType":"HASH"}]}})";
    KeepAliveSequenceHttpServer server({{200, "OK", body}, {200, "OK", body}}, false);
    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.routing_scope = detail::NewRackScope("A", "r1");
    cfg.key_route_affinity.partition_key_discovery_attempts = 1;
    auto prepared = std::make_unique<detail::DynamoDBHelper>(
        std::vector<std::string>{"127.0.0.1"}, cfg, std::make_shared<ScopedDiscovery>());
    prepared->update_live_nodes();
    Aws::SDKOptions options;
    prepared->ApplyToSDKOptions(options);
    AwsApiGuard api(options);
    auto helper = std::move(prepared);
    Aws::DynamoDB::Model::PutRequest item;
    item.AddItem("id", AwsStringValue("unknown-key"));
    Aws::DynamoDB::Model::WriteRequest write;
    write.SetPutRequest(item);
    Aws::DynamoDB::Model::BatchWriteItemRequest batch;
    batch.AddRequestItems("unknown", {write});
    EXPECT_TRUE(helper->BatchWriteItem(batch).IsSuccess());
    EXPECT_TRUE(WaitForPartitionKeyName(*helper, "unknown", "id"));
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 2U);
    for (const auto& request : server.Requests()) {
        EXPECT_EQ(HostHeader(request), Url("http", "127.0.0.1", server.Port()).authority());
    }
}

TEST(AwsDynamoDBHelper, AffinityTransportHandlesAttemptHeadersAndPreservesCallerCancellation) {
    const std::vector<std::pair<std::string, std::string>> cases{
        {"attempt=2; max=12", "127.0.0.1"},
        {"ttl=x; attempt=10; max=12", "127.0.0.1"},
        {"attempt=999999999999999999999999999", "localhost"},
        {"attempt=0", "localhost"},
        {"attempt=2junk", "localhost"},
        {"", "localhost"},
        {"attempt=-1", "localhost"},
        {"attempt=1", "localhost"},
        {"xattempt=2", "localhost"},
        {"notattempt=2", "localhost"},
        {"other=value-attempt=2", "localhost"},
        {"attempt=2; attempt=1", "localhost"},
        {"attempt=1; attempt=2", "localhost"},
        {"attempt=2; attempt=2", "localhost"},
        {"attempt=2; attempt=", "localhost"},
        {"attempt=", "localhost"},
        {"xattempt=1; attempt=2", "127.0.0.1"},
        {"attempt=2; xattempt=1", "127.0.0.1"},
        {"ttl=x;\tattempt=2 ; max=12", "127.0.0.1"},
    };
    KeepAliveSequenceHttpServer server(std::vector<SequencedHttpResponse>(cases.size() + 3), false);
    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.routing_scope = detail::NewRackScope("A", "r1");
    cfg.key_route_affinity.partition_keys = {{"orders", "id"}};
    cfg.node_health.disabled = true;
    auto prepared = std::make_unique<detail::DynamoDBHelper>(
        std::vector<std::string>{"127.0.0.1"}, cfg, std::make_shared<AffinityRetryDiscovery>());
    prepared->update_live_nodes();
    Aws::SDKOptions options;
    prepared->ApplyToSDKOptions(options);
    AwsApiGuard api(options);
    auto helper = std::move(prepared);
    auto put = NewPutItemRequest();
    const auto key = PartitionKeyForHost(*helper, "orders", "localhost");
    ASSERT_FALSE(key.empty());
    put.AddItem("id", AwsStringValue(key));
    std::atomic<int> continue_calls{0};
    std::atomic<bool> allow{true};
    put.SetContinueRequestHandler([&](const Aws::Http::HttpRequest*) {
        ++continue_calls;
        return allow.load();
    });
    Aws::Http::ContinueRequestHandler captured;
    put.SetRequestSignedHandler([&](const Aws::Http::HttpRequest& request) {
        captured = request.GetContinueRequestHandler();
    });
    EXPECT_TRUE(helper->PutItem(put).IsSuccess());
    ASSERT_TRUE(static_cast<bool>(captured));
    auto factory = helper->NewHttpClientFactory();
    auto transport = factory->CreateHttpClient(helper->NewClientConfiguration());
    auto fixed_request = factory->CreateHttpRequest(
        Aws::String(Url("http", "localhost", server.Port()).to_string().c_str()),
        Aws::Http::HttpMethod::HTTP_GET,
        Aws::Utils::Stream::DefaultResponseStreamFactoryMethod);
    fixed_request->SetHeaderValue(Aws::Http::SDK_REQUEST_HEADER, "attempt=2");
    EXPECT_EQ(transport->MakeRequest(fixed_request)->GetResponseCode(), Aws::Http::HttpResponseCode::OK);
    for (const auto& test_case : cases) {
        SCOPED_TRACE(test_case.first);
        auto request = factory->CreateHttpRequest(
            Aws::String(Url("http", "rack.invalid", server.Port()).to_string().c_str()),
            Aws::Http::HttpMethod::HTTP_GET,
            Aws::Utils::Stream::DefaultResponseStreamFactoryMethod);
        if (!test_case.first.empty()) {
            request->SetHeaderValue(Aws::Http::SDK_REQUEST_HEADER, test_case.first.c_str());
        }
        request->SetContinueRequestHandle(captured);
        EXPECT_EQ(transport->MakeRequest(request)->GetResponseCode(), Aws::Http::HttpResponseCode::OK);
    }
    EXPECT_GT(continue_calls.load(), 0);
    allow = false;
    EXPECT_FALSE(captured(nullptr));
    EXPECT_FALSE(put.GetContinueRequestHandler()(nullptr));
    EXPECT_FALSE(helper->PutItem(put).IsSuccess());
    // Keep the observer alive until a successful request follows the denied call.
    // An escaped denied request consumes this response and makes the check fail.
    allow = true;
    EXPECT_TRUE(helper->PutItem(put).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), cases.size() + 3);
    EXPECT_EQ(HostHeader(server.Requests()[1]), Url("http", "localhost", server.Port()).authority());
    for (std::size_t i = 0; i < cases.size(); ++i) {
        EXPECT_EQ(HostHeader(server.Requests()[i + 2]), Url("http", cases[i].second, server.Port()).authority());
    }
}

TEST(AwsDynamoDBHelper, TypedWriteMethodsSendRequestsThroughHelper) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", "{}"},
        {200, "OK", "{}"},
        {200, "OK", "{}"},
        {200, "OK", "{}"},
    });

    Aws::SDKOptions sdk_options;
    AwsApiGuard api(sdk_options);

    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.key_route_affinity.partition_keys = {{"orders", "id"}};
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    Aws::DynamoDB::Model::PutItemRequest put;
    put.SetTableName("orders");
    put.AddItem("id", AwsStringValue("order-123"));
    put.AddItem("payload", AwsStringValue("created"));
    EXPECT_TRUE(helper.PutItem(put).IsSuccess());

    Aws::DynamoDB::Model::UpdateItemRequest update;
    update.SetTableName("orders");
    update.AddKey("id", AwsStringValue("order-123"));
    update.SetUpdateExpression("SET payload = :payload");
    EXPECT_TRUE(helper.UpdateItem(update).IsSuccess());

    Aws::DynamoDB::Model::DeleteItemRequest remove;
    remove.SetTableName("orders");
    remove.AddKey("id", AwsStringValue("order-123"));
    EXPECT_TRUE(helper.DeleteItem(remove).IsSuccess());

    Aws::DynamoDB::Model::PutRequest batch_put;
    batch_put.AddItem("id", AwsStringValue("order-123"));
    batch_put.AddItem("payload", AwsStringValue("batched"));

    Aws::DynamoDB::Model::WriteRequest write;
    write.SetPutRequest(batch_put);

    Aws::Vector<Aws::DynamoDB::Model::WriteRequest> writes;
    writes.push_back(write);

    Aws::DynamoDB::Model::BatchWriteItemRequest batch;
    batch.AddRequestItems("orders", writes);
    EXPECT_TRUE(helper.BatchWriteItem(batch).IsSuccess());

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 4U);
    EXPECT_NE(server.Requests()[0].find("PutItem"), std::string::npos);
    EXPECT_NE(server.Requests()[1].find("UpdateItem"), std::string::npos);
    EXPECT_NE(server.Requests()[2].find("DeleteItem"), std::string::npos);
    EXPECT_NE(server.Requests()[3].find("BatchWriteItem"), std::string::npos);
}

TEST(AwsDynamoDBHelper, HttpClientFactoryRotatesNodesAcrossRetries) {
    RetryingHttpServer server(2);

    detail::Config cfg;
    cfg.port = server.Port();
    cfg.scheme = Scheme::Http;
    cfg.region = "us-east-1";
    cfg.auth = Auth::static_credentials("alternator", "secret");
    cfg.discovery.active_interval = std::chrono::milliseconds{0};
    cfg.request_timeout = std::chrono::milliseconds{2000};
    cfg.connect_timeout = std::chrono::milliseconds{1000};

    detail::DynamoDBHelper helper({"127.0.0.1", "localhost"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppTestRetryStrategy",
        1,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials("alternator", "secret");
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);

    Aws::DynamoDB::Model::ListTablesRequest request;
    auto outcome = client.ListTables(request);
    EXPECT_FALSE(outcome.IsSuccess());

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 2U);
    const auto first_host = HostHeader(server.Requests()[0]);
    const auto second_host = HostHeader(server.Requests()[1]);
    EXPECT_NE(first_host, "");
    EXPECT_NE(second_host, "");
    EXPECT_NE(first_host, second_host);
}

TEST(AwsDynamoDBHelper, HttpClientFactoryOptimizesSignedRequestHeaders) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", R"({"TableNames":[]})"},
    });

    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.header_optimization = HeaderOptimization::enabled();
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppHeaderOptimizationTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials("alternator", "secret");
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);

    Aws::Http::HeaderValueCollection signed_headers;
    Aws::DynamoDB::Model::ListTablesRequest request;
    request.SetRequestSignedHandler([&](const Aws::Http::HttpRequest& signed_request) {
        signed_headers = signed_request.GetHeaders();
    });
    auto outcome = client.ListTables(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    ExpectSignedHeadersPreserved(signed_headers, headers);
    EXPECT_NE(headers.find("host"), headers.end());
    EXPECT_NE(headers.find("content-length"), headers.end());
    EXPECT_NE(headers.find("x-amz-target"), headers.end());
    EXPECT_NE(headers.find("authorization"), headers.end());
    EXPECT_NE(headers.find("x-amz-date"), headers.end());
    EXPECT_NE(headers.find("user-agent"), headers.end());
    EXPECT_NE(headers.find("content-type"), headers.end());
    EXPECT_NE(headers.find("amz-sdk-invocation-id"), headers.end());
    EXPECT_NE(headers.find("amz-sdk-request"), headers.end());
    EXPECT_NE(headers.find("x-amz-content-sha256"), headers.end());
}

TEST(AwsDynamoDBHelper, HttpClientFactoryPreservesSigningWithExternalCredentials) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", R"({"TableNames":[]})"},
    });

    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.auth = Auth::none();
    cfg.header_optimization = HeaderOptimization::enabled();
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppHeaderOptimizationNoConfiguredCredentialsTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials("external", "secret", "session-token");
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);

    Aws::Http::HeaderValueCollection signed_headers;
    Aws::DynamoDB::Model::ListTablesRequest request;
    request.SetRequestSignedHandler([&](const Aws::Http::HttpRequest& signed_request) {
        signed_headers = signed_request.GetHeaders();
    });
    auto outcome = client.ListTables(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    ExpectSignedHeadersPreserved(signed_headers, headers);
    EXPECT_NE(headers.find("host"), headers.end());
    EXPECT_NE(headers.find("content-length"), headers.end());
    EXPECT_NE(headers.find("x-amz-target"), headers.end());
    EXPECT_NE(headers.find("authorization"), headers.end());
    EXPECT_NE(headers.find("x-amz-date"), headers.end());
    EXPECT_NE(headers.find("user-agent"), headers.end());
}

TEST(AwsDynamoDBHelper, HttpClientFactoryUsesCustomOptimizedHeaderAllowlist) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", R"({"TableNames":[]})"},
    });

    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.header_optimization = HeaderOptimization::allowlist({
        "Host",
        "X-Amz-Target",
        "Content-Length",
    });
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppCustomHeaderOptimizationTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials("alternator", "secret");
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);

    Aws::Http::HeaderValueCollection signed_headers;
    Aws::DynamoDB::Model::ListTablesRequest request;
    request.SetRequestSignedHandler([&](const Aws::Http::HttpRequest& signed_request) {
        signed_headers = signed_request.GetHeaders();
    });
    auto outcome = client.ListTables(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    ExpectSignedHeadersPreserved(signed_headers, headers);
    EXPECT_NE(headers.find("host"), headers.end());
    EXPECT_NE(headers.find("content-length"), headers.end());
    EXPECT_NE(headers.find("x-amz-target"), headers.end());
    EXPECT_NE(headers.find("authorization"), headers.end());
    EXPECT_NE(headers.find("x-amz-date"), headers.end());
    EXPECT_EQ(headers.find("user-agent"), headers.end());
    EXPECT_NE(headers.find("content-type"), headers.end());
}

TEST(AwsDynamoDBHelper, HeaderOptimizationUsesEachRequestsSignedHeaders) {
    struct Case {
        std::string authorization;
        bool keep_signed;
        bool keep_unsigned;
    };
    const std::vector<Case> cases = {
        {"", false, false},
        {"AWS4-HMAC-SHA256 Credential=example, SignedHeaders=host;x-kept;X-Amz-Security-Token, Signature=example", true, false},
        {"AWS4-HMAC-SHA256 Credential=example, SignedHeaders=host, Signature=example", false, false},
        {"AWS4-ECDSA-P256-SHA256 Credential=example,\tSignedHeaders=host;x-kept;x-amz-security-token , Signature=example", true, false},
        {"Bearer example", true, true},
        {"AWS4-HMAC-SHA256 Credential=SignedHeaders=host, Signature=example", true, true},
        {"AWS4-HMAC-SHA256 Credential=example, SignedHeaders=, Signature=example", true, true},
        {"AWS4-HMAC-SHA256 Credential=example, SignedHeaders=host;, Signature=example", true, true},
        {"AWS4-HMAC-SHA256 Credential=example, SignedHeaders=host;x:invalid, Signature=example", true, true},
        {"AWS4-HMAC-SHA256 SignedHeaders=host, SignedHeaders=x-kept", true, true},
    };
    KeepAliveSequenceHttpServer server(std::vector<SequencedHttpResponse>(cases.size()));
    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.header_optimization = HeaderOptimization::custom(std::make_shared<const HostOnlyHeaderPolicy>());
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);
    Aws::SDKOptions options;
    AwsApiGuard api(options);
    auto factory = helper.NewHttpClientFactory();
    auto transport = factory->CreateHttpClient(helper.NewClientConfiguration());
    for (const auto& test_case : cases) {
        SCOPED_TRACE(test_case.authorization);
        auto request = factory->CreateHttpRequest(
            Aws::String(Url("http", "127.0.0.1", server.Port()).to_string().c_str()),
            Aws::Http::HttpMethod::HTTP_GET,
            Aws::Utils::Stream::DefaultResponseStreamFactoryMethod);
        if (!test_case.authorization.empty()) {
            request->SetHeaderValue("Authorization", test_case.authorization.c_str());
        }
        request->SetHeaderValue("X-Kept", "signed value");
        request->SetHeaderValue("X-Amz-Security-Token", "session-token");
        request->SetHeaderValue("X-Unused", "unsigned value");
        EXPECT_EQ(transport->MakeRequest(request)->GetResponseCode(), Aws::Http::HttpResponseCode::OK);
        EXPECT_EQ(request->HasHeader("x-kept"), test_case.keep_signed);
        EXPECT_EQ(request->HasHeader("x-amz-security-token"), test_case.keep_signed);
        EXPECT_EQ(request->HasHeader("x-unused"), test_case.keep_unsigned);
        if (!test_case.authorization.empty()) {
            EXPECT_EQ(request->GetHeaderValue("authorization"), test_case.authorization.c_str());
        }
    }
    server.Wait();
    ASSERT_EQ(server.Requests().size(), cases.size());
    for (std::size_t i = 0; i < cases.size(); ++i) {
        const auto headers = RequestHeaders(server.Requests()[i]);
        EXPECT_EQ(headers.count("x-kept"), cases[i].keep_signed ? 1U : 0U);
        EXPECT_EQ(headers.count("x-unused"), cases[i].keep_unsigned ? 1U : 0U);
    }
}

TEST(AwsDynamoDBHelper, HttpClientFactoryDecodesGzipResponses) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    KeepAliveSequenceHttpServer server({
        GzipJsonResponse(R"({"TableNames":[]})"),
    });

    detail::Config cfg;
    cfg.port = server.Port();
    cfg.scheme = Scheme::Http;
    cfg.region = "us-east-1";
    cfg.auth = Auth::static_credentials("alternator", "secret");
    cfg.discovery.active_interval = std::chrono::milliseconds{0};
    cfg.request_timeout = std::chrono::milliseconds{2000};
    cfg.connect_timeout = std::chrono::milliseconds{1000};
    cfg.response_compression = ResponseCompression::custom({std::make_shared<detail::ZlibContentEncodingDecoder>()});

    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppCompressionTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials("alternator", "secret");
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);

    Aws::DynamoDB::Model::ListTablesRequest request;
    auto outcome = client.ListTables(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    const auto request_text = ToLowerAscii(server.Requests()[0]);
    EXPECT_NE(request_text.find("accept-encoding: gzip, deflate"), std::string::npos);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(AwsDynamoDBHelper, HttpClientFactoryDoesNotAdvertiseCompressionForNonAlternatorEndpoints) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    KeepAliveSequenceHttpServer server({
        {200, "OK", R"({"TableNames":[]})"},
    });

    detail::Config cfg;
    cfg.port = server.Port();
    cfg.scheme = Scheme::Http;
    cfg.region = "us-east-1";
    cfg.auth = Auth::static_credentials("alternator", "secret");
    cfg.discovery.active_interval = std::chrono::milliseconds{0};
    cfg.request_timeout = std::chrono::milliseconds{2000};
    cfg.connect_timeout = std::chrono::milliseconds{1000};
    cfg.response_compression = ResponseCompression::custom({std::make_shared<detail::ZlibContentEncodingDecoder>()});

    detail::DynamoDBHelper helper({"node1.example.com"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.endpointOverride = Aws::String(("http://127.0.0.1:" + std::to_string(server.Port())).c_str());
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppCompressionHeaderTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials("alternator", "secret");
    Aws::DynamoDB::DynamoDBClient client(credentials, client_config);

    Aws::DynamoDB::Model::ListTablesRequest request;
    auto outcome = client.ListTables(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    const auto request_text = ToLowerAscii(server.Requests()[0]);
    EXPECT_EQ(request_text.find("accept-encoding:"), std::string::npos);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(AwsDynamoDBHelper, HttpClientFactoryCompressesGzipRequests) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    KeepAliveSequenceHttpServer server({
        {200, "OK", "{}"},
    });

    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.request_compression = RequestCompression::custom(std::make_shared<detail::ZlibRequestCompressor>());
    cfg.header_optimization = HeaderOptimization::allowlist({
        "Host",
        "X-Amz-Target",
        "Content-Length",
    });

    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppRequestCompressionTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials;  // Unsigned: the HTTP client compresses only unsigned requests.
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);

    auto request = NewPutItemRequest(std::string(2048, 'x'));
    auto outcome = client.PutItem(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    const auto body = RequestBody(server.Requests()[0]);

    const auto content_encoding = headers.find("content-encoding");
    ASSERT_NE(content_encoding, headers.end());
    EXPECT_EQ(content_encoding->second, "gzip");

    const auto content_length = headers.find("content-length");
    ASSERT_NE(content_length, headers.end());
    EXPECT_EQ(content_length->second, std::to_string(body.size()));
    EXPECT_EQ(headers.find("transfer-encoding"), headers.end());
    EXPECT_EQ(headers.find("x-amz-content-sha256"), headers.end());
    // Unsigned, so the allowlist drops Content-Type.
    EXPECT_EQ(headers.find("content-type"), headers.end());

    const auto decoded_body = DecompressBody(body, MAX_WBITS + 16);
    ExpectPutItemRequestBody(decoded_body, std::string(2048, 'x'));
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

namespace {
// Sends a 2 KB PutItem through a plain SDK client signed with the given
// credentials, over the helper's HTTP client with gzip and config.auth
// alternator/secret. Returns the request the server received.
std::string SendSignedPutItemThroughFactory(const Aws::Auth::AWSCredentials& credentials,
                                            Aws::Http::HeaderValueCollection& signed_headers) {
    KeepAliveSequenceHttpServer server({{200, "OK", "{}"}});
    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.request_compression = RequestCompression::custom(std::make_shared<detail::ZlibRequestCompressor>());
    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);
    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);
    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>("test", 0, 0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);
    auto request = NewPutItemRequest(std::string(2048, 'x'));
    request.SetRequestSignedHandler([&](const Aws::Http::HttpRequest& signed_request) {
        signed_headers = signed_request.GetHeaders();
    });
    auto outcome = client.PutItem(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();
    server.Wait();
    EXPECT_EQ(server.Requests().size(), 1U);
    return server.Requests().empty() ? std::string() : server.Requests()[0];
}
}  // namespace

TEST(AwsDynamoDBHelper, HttpClientFactoryCompressesAndResignsRequestsSignedWithConfiguredCredentials) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    Aws::Http::HeaderValueCollection signed_headers;
    const auto sent = SendSignedPutItemThroughFactory(Aws::Auth::AWSCredentials("alternator", "secret"), signed_headers);
    const auto headers = RequestHeaders(sent);
    const auto body = RequestBody(sent);
    EXPECT_EQ(headers.at("content-encoding"), "gzip");
    EXPECT_EQ(headers.at("content-length"), std::to_string(body.size()));
    // Signed again over the compressed body, Content-Encoding included.
    EXPECT_EQ(signed_headers.count("content-encoding"), 0U);
    EXPECT_NE(headers.at("authorization"), signed_headers.at("authorization"));
    EXPECT_NE(headers.at("authorization").find("Credential=alternator/"), std::string::npos);
    EXPECT_NE(headers.at("authorization").find("content-encoding"), std::string::npos);
    ExpectPutItemRequestBody(DecompressBody(body, MAX_WBITS + 16), std::string(2048, 'x'));
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(AwsDynamoDBHelper, HttpClientFactoryLeavesRequestsSignedWithOtherCredentialsUncompressed) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    // The secret key behind other credentials is unknown here, so the request
    // cannot be signed again after compression.
    Aws::Http::HeaderValueCollection signed_headers;
    const auto sent = SendSignedPutItemThroughFactory(Aws::Auth::AWSCredentials("other", "key"), signed_headers);
    const auto headers = RequestHeaders(sent);
    EXPECT_EQ(headers.count("content-encoding"), 0U);
    EXPECT_EQ(headers.at("authorization"), signed_headers.at("authorization"));
    ExpectPutItemRequestBody(RequestBody(sent), std::string(2048, 'x'));
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(AwsDynamoDBHelper, HttpClientFactoryDoesNotCompressRequestsBelowMinimumSize) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    KeepAliveSequenceHttpServer server({
        {200, "OK", "{}"},
    });

    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.request_compression = RequestCompression::custom(std::make_shared<detail::ZlibRequestCompressor>());
    cfg.header_optimization = HeaderOptimization::allowlist({
        "Host",
        "X-Amz-Target",
        "Content-Length",
    });

    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppRequestCompressionMinimumSizeTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials;  // Unsigned: the HTTP client compresses only unsigned requests.
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);

    auto request = NewPutItemRequest();
    auto outcome = client.PutItem(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    const auto body = RequestBody(server.Requests()[0]);
    EXPECT_EQ(headers.find("content-encoding"), headers.end());
    const auto content_length = headers.find("content-length");
    ASSERT_NE(content_length, headers.end());
    EXPECT_EQ(content_length->second, std::to_string(body.size()));
    EXPECT_EQ(headers.find("transfer-encoding"), headers.end());
    // Unsigned, so the allowlist drops Content-Type.
    EXPECT_EQ(headers.find("content-type"), headers.end());
    ExpectPutItemRequestBody(body);
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(AwsDynamoDBHelper, HttpClientFactoryKeepsOriginalRequestWhenCompressorDeclinesAfterReading) {
    KeepAliveSequenceHttpServer server({
        {200, "OK", "{}"},
    });

    auto cfg = DiscoveryTestConfig(server.Port());
    cfg.request_compression = RequestCompression::custom(std::make_shared<DecliningRequestCompressor>());
    cfg.header_optimization = HeaderOptimization::allowlist({
        "Host",
        "X-Amz-Target",
        "Content-Length",
    });

    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppRequestCompressionDeclinedTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials;  // Unsigned: the HTTP client compresses only unsigned requests.
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);

    auto request = NewPutItemRequest();
    auto outcome = client.PutItem(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    const auto body = RequestBody(server.Requests()[0]);
    EXPECT_EQ(headers.find("content-encoding"), headers.end());
    const auto content_length = headers.find("content-length");
    ASSERT_NE(content_length, headers.end());
    EXPECT_EQ(content_length->second, std::to_string(body.size()));
    EXPECT_EQ(headers.find("transfer-encoding"), headers.end());
    EXPECT_EQ(body.find("ignored"), std::string::npos);
    ExpectPutItemRequestBody(body);
}

TEST(AwsDynamoDBHelper, HttpClientFactoryDoesNotCompressRequestsForNonAlternatorEndpoints) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    KeepAliveSequenceHttpServer server({
        {200, "OK", "{}"},
    });

    detail::Config cfg;
    cfg.port = server.Port();
    cfg.scheme = Scheme::Http;
    cfg.region = "us-east-1";
    cfg.auth = Auth::static_credentials("alternator", "secret");
    cfg.discovery.active_interval = std::chrono::milliseconds{0};
    cfg.request_timeout = std::chrono::milliseconds{2000};
    cfg.connect_timeout = std::chrono::milliseconds{1000};
    cfg.request_compression = RequestCompression::custom(std::make_shared<detail::ZlibRequestCompressor>(0));

    detail::DynamoDBHelper helper({"node1.example.com"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.endpointOverride = Aws::String(("http://127.0.0.1:" + std::to_string(server.Port())).c_str());
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppRequestCompressionNonAlternatorTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials;  // Unsigned: the HTTP client compresses only unsigned requests.
    Aws::DynamoDB::DynamoDBClient client(credentials, client_config);

    auto request = NewPutItemRequest();
    auto outcome = client.PutItem(request);
    EXPECT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();

    server.Wait();

    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    EXPECT_EQ(headers.find("content-encoding"), headers.end());
    ExpectPutItemRequestBody(RequestBody(server.Requests()[0]));
#else
    GTEST_SKIP() << "zlib support is not enabled";
#endif
}

TEST(AwsDynamoDBHelper, HandlesRepeatedNonSuccessDynamoDbResponses) {
    KeepAliveSequenceHttpServer server({
        {400, "Bad Request", R"({"__type":"ValidationException","message":"bad"})"},
        {400, "Bad Request", R"({"__type":"ValidationException","message":"bad again"})"},
        {200, "OK", R"({"TableNames":[]})"},
    });

    detail::Config cfg;
    cfg.port = server.Port();
    cfg.scheme = Scheme::Http;
    cfg.region = "us-east-1";
    cfg.auth = Auth::static_credentials("alternator", "secret");
    cfg.discovery.active_interval = std::chrono::milliseconds{0};
    cfg.max_connections = 1;
    cfg.request_timeout = std::chrono::milliseconds{2000};
    cfg.connect_timeout = std::chrono::milliseconds{1000};

    detail::DynamoDBHelper helper({"127.0.0.1"}, cfg);

    Aws::SDKOptions sdk_options;
    helper.ApplyToSDKOptions(sdk_options);
    AwsApiGuard api(sdk_options);

    auto client_config = helper.NewClientConfiguration();
    client_config.retryStrategy = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(
        "AlternatorClientCppKeepAliveTestRetryStrategy",
        0,
        0);
    client_config.version = Aws::Http::Version::HTTP_VERSION_1_1;

    Aws::Auth::AWSCredentials credentials("alternator", "secret");
    Aws::DynamoDB::DynamoDBClient client(credentials, helper.NewEndpointProvider(), client_config);

    auto list_tables = [&client] {
        Aws::DynamoDB::Model::ListTablesRequest request;
        return client.ListTables(request);
    };
    EXPECT_FALSE(list_tables().IsSuccess());
    EXPECT_FALSE(list_tables().IsSuccess());
    EXPECT_TRUE(list_tables().IsSuccess());

    server.Wait();

    EXPECT_EQ(server.Requests().size(), 3U);
    EXPECT_GE(server.AcceptCount(), 1);
}

TEST(AlternatorClient, ValidatesSeedsAuthAndSdkInitialization) {
    EXPECT_THROW((void)AlternatorClient::from_conf(AlternatorConfig::builder().seed_hosts({"localhost"}).build()), std::logic_error);
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    EXPECT_THROW((void)AlternatorConfig::builder().build(), std::invalid_argument);
    for (const auto& seed : {"", "http://localhost", "localhost:8080", "localhost/path", "localhost host"}) {
        EXPECT_THROW((void)AlternatorConfig::builder().seed_hosts({seed}).build(), std::invalid_argument);
    }
    EXPECT_THROW((void)Auth::static_credentials("", "secret"), ConfigError);
    EXPECT_THROW((void)Auth::static_credentials("access", ""), ConfigError);
}

TEST(AlternatorConfig, BuildRejectsAuthConflicts) {
    const auto auth = Auth::static_credentials("access", "secret", "token");
    auto builder = AlternatorConfig::builder().seed_hosts({"localhost"}).auth(auth);
    EXPECT_TRUE(builder.build().auth().is_signed());
    EXPECT_EQ(builder.build().auth().access_key_id(), "access");
    EXPECT_EQ(builder.build().auth().secret_access_key(), "secret");
    EXPECT_EQ(builder.build().auth().session_token(), "token");
    EXPECT_EQ(builder.build().auth(), auth);
    EXPECT_NE(builder.build().auth(), Auth::static_credentials("access", "secret"));
    EXPECT_FALSE(builder.auth(Auth::none()).build().auth().is_signed());
    builder.auth(auth);
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    EXPECT_NO_THROW((void)builder.request_compression(RequestCompression::builder().min_size(0).build()).build());
#endif
}

TEST(AlternatorConfig, RetryPolicies) {
    auto retry = Aws::MakeShared<Aws::Client::DefaultRetryStrategy>("test", 1, 0);
    const auto shared = RetryPolicy::shared(retry);
    EXPECT_EQ(AlternatorConfig::builder().seed_hosts({"localhost"}).retry_policy(shared).build().retry_policy(),
              shared);
    EXPECT_FALSE(shared.is_sdk_default());
    EXPECT_EQ(shared.kind(), RetryPolicy::Kind::Shared);
    EXPECT_TRUE(AlternatorConfig::builder().seed_hosts({"localhost"}).build().retry_policy().is_sdk_default());
    EXPECT_THROW((void)RetryPolicy::shared(nullptr), ConfigError);
    EXPECT_FALSE(detail::ConfigAccess::new_retry_strategy(RetryPolicy::sdk_default()));
    EXPECT_THROW((void)RetryPolicy::per_client(nullptr), std::invalid_argument);
}

TEST(AlternatorClient, PerClientRetryPolicyGivesEachClientItsOwnStrategy) {
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    std::vector<std::shared_ptr<Aws::Client::RetryStrategy>> created;
    const auto config = AlternatorConfig::builder().seed_hosts({"127.0.0.1"})
        .discovery(DiscoveryConfig::disabled())
        .retry_policy(RetryPolicy::per_client([&] {
            created.push_back(Aws::MakeShared<Aws::Client::DefaultRetryStrategy>("test", 0, 0));
            return created.back();
        }))
        .build();
    auto first = AlternatorClient::from_conf(config);
    auto second = AlternatorClient::from_conf(config);
    ASSERT_EQ(created.size(), 2U);
    EXPECT_NE(created[0], created[1]);
}

TEST(AlternatorClient, SendsUnsignedRequestsToTheSeedWithoutDiscovery) {
    KeepAliveSequenceHttpServer server({{200, "OK", R"({"TableNames":["orders"]})"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1"}).port(server.Port())
        .discovery(DiscoveryConfig::disabled()).build());
    auto result = client.list_tables();
    ASSERT_TRUE(result.IsSuccess()) << result.GetError().GetMessage();
    ASSERT_EQ(result.GetResult().GetTableNames().size(), 1U);
    EXPECT_EQ(result.GetResult().GetTableNames()[0], "orders");
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 1U);
    EXPECT_EQ(RequestHeaders(server.Requests()[0]).count("authorization"), 0U);
    EXPECT_EQ(RequestHeaders(server.Requests()[0]).count("content-type"), 0U);
    EXPECT_EQ(HostHeader(server.Requests()[0]), "127.0.0.1:" + std::to_string(server.Port()));
}

TEST(AlternatorClient, ClientsFromOneConfigHaveIndependentTransportSettings) {
    KeepAliveSequenceHttpServer first({{200, "OK", "{}"}});
    KeepAliveSequenceHttpServer second({{200, "OK", "{}"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto base = AlternatorConfig::builder().seed_hosts({"127.0.0.1"}).discovery(DiscoveryConfig::disabled()).build();
    auto a = AlternatorClient::from_conf(base.to_builder().port(first.Port()).user_agent("client-a").build());
    auto b = AlternatorClient::from_conf(base.to_builder().port(second.Port()).user_agent("client-b").header_optimization(HeaderOptimization::disabled()).build());
    EXPECT_TRUE(a.list_tables().IsSuccess());
    EXPECT_TRUE(b.list_tables().IsSuccess());
    first.Wait(); second.Wait();
    ASSERT_EQ(first.Requests().size(), 1U);
    ASSERT_EQ(second.Requests().size(), 1U);
    EXPECT_EQ(RequestHeaders(first.Requests()[0]).at("user-agent"), "client-a");
    EXPECT_EQ(RequestHeaders(first.Requests()[0]).count("content-type"), 0U);
    EXPECT_EQ(RequestHeaders(second.Requests()[0]).count("content-type"), 1U);
    EXPECT_EQ(a.config().user_agent(), "client-a");
    EXPECT_EQ(b.config().user_agent(), "client-b");
}

TEST(AlternatorClient, WithoutUserAgentDoesNotRequireHeaderOptimization) {
    for (const bool signed_request : {false, true}) {
        KeepAliveSequenceHttpServer server({{200, "OK", "{}"}});
        auto options = AlternatorClient::sdk_options();
        AwsApiGuard api(options);
        auto builder = AlternatorConfig::builder().seed_hosts({"127.0.0.1"}).port(server.Port())
            .discovery(DiscoveryConfig::disabled()).user_agent("").header_optimization(HeaderOptimization::disabled());
        if (signed_request) {
            builder.auth(Auth::static_credentials("access", "secret"));
        }
        auto client = AlternatorClient::from_conf(builder.build());
        Aws::Http::HeaderValueCollection signed_headers;
        Aws::DynamoDB::Model::ListTablesRequest request;
        request.SetRequestSignedHandler([&](const Aws::Http::HttpRequest& signed_request) {
            signed_headers = signed_request.GetHeaders();
        });
        EXPECT_TRUE(client.list_tables(request).IsSuccess());
        server.Wait();
        ASSERT_EQ(server.Requests().size(), 1U);
        const auto headers = RequestHeaders(server.Requests()[0]);
        EXPECT_EQ(headers.count("user-agent"), 0U);
        EXPECT_EQ(headers.count("content-type"), 1U);
        if (signed_request) {
            ExpectSignedHeadersPreserved(signed_headers, headers);
        }
    }
}

TEST(AlternatorClient, PreservesSignedAcceptEncodingWithResponseCompression) {
#if !SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    GTEST_SKIP() << "zlib support is not enabled";
#endif
    KeepAliveSequenceHttpServer server({{200, "OK", "{}"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1"}).port(server.Port()).discovery(DiscoveryConfig::disabled())
        .auth(Auth::static_credentials("access", "secret"))
        .response_compression(ResponseCompression::enabled(CompressionAlgorithm::Gzip)).build());
    Aws::DynamoDB::Model::ListTablesRequest request;
    request.SetAdditionalCustomHeaderValue("Accept-Encoding", "identity");
    Aws::Http::HeaderValueCollection signed_headers;
    request.SetRequestSignedHandler([&](const Aws::Http::HttpRequest& signed_request) {
        signed_headers = signed_request.GetHeaders();
    });
    EXPECT_TRUE(client.list_tables(request).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    EXPECT_EQ(signed_headers.at("accept-encoding"), "identity");
    EXPECT_EQ(headers.at("accept-encoding"), "identity");
    ExpectSignedHeadersPreserved(signed_headers, headers);
}

TEST(AlternatorClient, SignsWithStaticCredentialsAndKeepsSignedEndpointOnRetry) {
    KeepAliveSequenceHttpServer server({{500, "Internal Server Error", "{}"}, {200, "OK", "{}"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1", "localhost"}).port(server.Port())
        .auth(Auth::static_credentials("access", "secret"))
        .discovery(DiscoveryConfig::builder().active_interval(std::chrono::hours{1})
            .idle_interval(std::chrono::hours{1}).build())
        .retry_policy(RetryPolicy::shared(Aws::MakeShared<Aws::Client::DefaultRetryStrategy>("test", 1, 0))).build());
    Aws::Http::HeaderValueCollection signed_headers;
    Aws::DynamoDB::Model::ListTablesRequest request;
    request.SetRequestSignedHandler([&](const Aws::Http::HttpRequest& signed_request) {
        signed_headers = signed_request.GetHeaders();
    });
    EXPECT_TRUE(client.list_tables(request).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 2U);
    EXPECT_EQ(HostHeader(server.Requests()[0]), HostHeader(server.Requests()[1]));
    const auto headers = RequestHeaders(server.Requests().back());
    EXPECT_EQ(headers.at("authorization"), signed_headers.at("authorization"));
    EXPECT_EQ(headers.at("host"), signed_headers.at("host"));
    EXPECT_EQ(headers.at("x-amz-date"), signed_headers.at("x-amz-date"));
}

TEST(AlternatorClient, SignsWithSessionToken) {
    KeepAliveSequenceHttpServer server({{200, "OK", "{}"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1"}).port(server.Port()).discovery(DiscoveryConfig::disabled())
        .auth(Auth::static_credentials("access", "secret", "token")).build());
    EXPECT_TRUE(client.list_tables(Aws::DynamoDB::Model::ListTablesRequest()).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    EXPECT_EQ(headers.at("x-amz-security-token"), "token");
    EXPECT_NE(headers.at("authorization").find("Credential=access/"), std::string::npos);
}

// The region is empty by default; the SDK still signs, with an empty region
// in the credential scope, which Alternator accepts.
TEST(AlternatorClient, SignsWithEmptyOrConfiguredRegion) {
    for (const std::string region : {"", "eu-west-1"}) {
        KeepAliveSequenceHttpServer server({{200, "OK", "{}"}});
        auto options = AlternatorClient::sdk_options();
        AwsApiGuard api(options);
        auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
            .seed_hosts({"127.0.0.1"}).port(server.Port()).discovery(DiscoveryConfig::disabled())
            .region(region).auth(Auth::static_credentials("access", "secret")).build());
        EXPECT_TRUE(client.list_tables(Aws::DynamoDB::Model::ListTablesRequest()).IsSuccess()) << region;
        server.Wait();
        ASSERT_EQ(server.Requests().size(), 1U);
        const auto authorization = RequestHeaders(server.Requests()[0]).at("authorization");
        EXPECT_NE(authorization.find("/" + region + "/dynamodb/aws4_request"), std::string::npos) << authorization;
    }
}

TEST(AlternatorClient, TypedWritesKeepConfiguredAffinity) {
    KeepAliveSequenceHttpServer server({{200, "OK", "{}"}, {200, "OK", "{}"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto affinity = KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::AnyWrite)
        .partition_key("orders", "id").build();
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1", "localhost"}).port(server.Port()).key_route_affinity(affinity)
        .discovery(DiscoveryConfig::builder().active_interval(std::chrono::hours{1})
            .idle_interval(std::chrono::hours{1}).build()).build());
    Aws::DynamoDB::Model::PutItemRequest request;
    request.SetTableName("orders");
    request.AddItem("id", AwsStringValue("order-123"));
    EXPECT_TRUE(client.put_item(request).IsSuccess());
    EXPECT_TRUE(client.put_item(request).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 2U);
    EXPECT_EQ(HostHeader(server.Requests()[0]), HostHeader(server.Requests()[1]));
}

TEST(AlternatorClient, WithoutDiscoveryNeverProbesOrRewritesFailedProxyRequests) {
    KeepAliveSequenceHttpServer server({{500, "Internal Server Error", "{}"}, {200, "OK", "{}"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1"}).port(server.Port())
        .discovery(DiscoveryConfig::disabled())
        .retry_policy(RetryPolicy::shared(Aws::MakeShared<Aws::Client::DefaultRetryStrategy>("test", 1, 0))).build());
    EXPECT_TRUE(client.list_tables().IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 2U);
    for (const auto& request : server.Requests()) {
        EXPECT_EQ(request.find("POST / HTTP/"), 0U);
        EXPECT_EQ(HostHeader(request), "127.0.0.1:" + std::to_string(server.Port()));
    }
}

TEST(AlternatorClient, DeflateConfigurationCompressesTheActualRequestBody) {
#if !SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    GTEST_SKIP() << "zlib support is not enabled";
#endif
    KeepAliveSequenceHttpServer server({{200, "OK", "{}"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1"}).port(server.Port()).discovery(DiscoveryConfig::disabled())
        .request_compression(RequestCompression::builder().algorithm(CompressionAlgorithm::Deflate).level(CompressionLevel::fast()).min_size(0).build())
        .build());
    Aws::DynamoDB::Model::PutItemRequest request;
    request.SetTableName("orders");
    request.AddItem("id", AwsStringValue("order-123"));
    request.AddItem("payload", AwsStringValue("created"));
    EXPECT_TRUE(client.put_item(request).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 1U);
    EXPECT_EQ(RequestHeaders(server.Requests()[0]).at("content-encoding"), "deflate");
    detail::ZlibContentEncodingDecoder decoder;
    ExpectPutItemRequestBody(decoder.decode(RequestBody(server.Requests()[0]), "deflate"));
}

TEST(AlternatorClient, CompressesSignedRequestsBeforeSigning) {
#if !SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    GTEST_SKIP() << "zlib support is not enabled";
#endif
    KeepAliveSequenceHttpServer server({{200, "OK", "{}"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1"}).port(server.Port()).discovery(DiscoveryConfig::disabled())
        .auth(Auth::static_credentials("access", "secret"))
        .request_compression(RequestCompression::builder().min_size(0).build())
        .build());
    Aws::DynamoDB::Model::PutItemRequest request;
    request.SetTableName("orders");
    request.AddItem("id", AwsStringValue("order-123"));
    request.AddItem("payload", AwsStringValue("created"));
    Aws::Http::HeaderValueCollection signed_headers;
    request.SetRequestSignedHandler([&](const Aws::Http::HttpRequest& signed_request) {
        signed_headers = signed_request.GetHeaders();
    });
    EXPECT_TRUE(client.put_item(request).IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 1U);
    const auto headers = RequestHeaders(server.Requests()[0]);
    const auto body = RequestBody(server.Requests()[0]);
    // The signer saw the compressed body: Alternator checks the signature
    // before it decompresses.
    EXPECT_EQ(signed_headers.at("content-encoding"), "gzip");
    EXPECT_EQ(signed_headers.at("content-length"), std::to_string(body.size()));
    EXPECT_NE(signed_headers.at("authorization").find("content-encoding"), std::string::npos);
    EXPECT_EQ(headers.at("authorization"), signed_headers.at("authorization"));
    EXPECT_EQ(headers.at("content-encoding"), "gzip");
    detail::ZlibContentEncodingDecoder decoder;
    ExpectPutItemRequestBody(decoder.decode(body, "gzip"));
}

TEST(AlternatorClient, DefaultNoAuthIgnoresAmbientAwsCredentials) {
    struct Environment {
        std::map<std::string, std::optional<std::string>> saved;
        void set(const char* name, const char* value) {
            const auto* previous = std::getenv(name);
            saved[name] = previous ? std::optional<std::string>(previous) : std::nullopt;
            setenv(name, value, 1);
        }
        ~Environment() {
            for (const auto& [name, value] : saved) {
                if (value) { setenv(name.c_str(), value->c_str(), 1); }
                else { unsetenv(name.c_str()); }
            }
        }
    } environment;
    environment.set("AWS_ACCESS_KEY_ID", "ambient-access");
    environment.set("AWS_SECRET_ACCESS_KEY", "ambient-secret");
    KeepAliveSequenceHttpServer server({{200, "OK", "{}"}});
    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1"}).port(server.Port()).discovery(DiscoveryConfig::disabled()).build());
    EXPECT_TRUE(client.list_tables().IsSuccess());
    server.Wait();
    ASSERT_EQ(server.Requests().size(), 1U);
    EXPECT_EQ(RequestHeaders(server.Requests()[0]).count("authorization"), 0U);
}

TEST(AlternatorClient, DynamoDBRequestsUseTheConfiguredClientCertificate) {
    // A listener that never answers: curl loads the client certificate before
    // the TLS handshake, so a file that is not a certificate fails the request
    // at once.
    const auto cert_file = ::testing::TempDir() + "alternator-client-not-a-cert.pem";
    const auto key_file = ::testing::TempDir() + "alternator-client-not-a-key.pem";
    std::ofstream(cert_file) << "not a certificate\n";
    std::ofstream(key_file) << "not a key\n";
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(listener, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(listen(listener, 4), 0);
    socklen_t len = sizeof(addr);
    ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len), 0);

    auto options = AlternatorClient::sdk_options();
    AwsApiGuard api(options);
    auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
        .seed_hosts({"127.0.0.1"}).scheme(Scheme::Https).port(ntohs(addr.sin_port))
        .discovery(DiscoveryConfig::disabled()).request_timeout(std::chrono::seconds{5})
        .tls(TlsConfig::builder().trust(TlsTrust::insecure()).client_identity(TlsClientIdentity::files(cert_file, key_file)).build())
        .retry_policy(RetryPolicy::shared(Aws::MakeShared<Aws::Client::DefaultRetryStrategy>("test", 0, 0))).build());
    const auto outcome = client.list_tables();
    close(listener);
    ASSERT_FALSE(outcome.IsSuccess());
    const std::string message = outcome.GetError().GetMessage().c_str();
    EXPECT_NE(message.find("curlCode: 58"), std::string::npos) << message;
}

TEST(AlternatorClient, DynamoDBRequestsVerifyTlsHostnameWithCustomCa) {
#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL && SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_OPENSSL
    for (const bool matches : {true, false}) {
        LocalTlsServer server;
        auto options = AlternatorClient::sdk_options();
        AwsApiGuard api(options);
        auto client = AlternatorClient::from_conf(AlternatorConfig::builder()
            .seed_hosts({matches ? "localhost" : "127.0.0.1"})
            .scheme(Scheme::Https).port(server.Port())
            .discovery(DiscoveryConfig::disabled()).request_timeout(std::chrono::seconds{5})
            .tls(TlsConfig::builder().trust(TlsTrust::ca_file(server.CaFile())).build())
            .retry_policy(RetryPolicy::shared(Aws::MakeShared<Aws::Client::DefaultRetryStrategy>("test", 0, 0)))
            .build());
        const auto outcome = client.list_tables();
        EXPECT_EQ(outcome.IsSuccess(), matches) << (outcome.IsSuccess() ? Aws::String("unexpected success") : outcome.GetError().GetMessage());
    }
#else
    GTEST_SKIP() << "libcurl and OpenSSL are required";
#endif
}
