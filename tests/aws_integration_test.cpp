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
#include <scylladb/alternator/alternator_client.h>
#include <scylladb/alternator/live_nodes.h>
#include <scylladb/alternator/detail/live_nodes.h>

#include <aws/core/Aws.h>
#include <aws/dynamodb/model/AttributeDefinition.h>
#include <aws/dynamodb/model/CreateTableRequest.h>
#include <aws/dynamodb/model/DeleteItemRequest.h>
#include <aws/dynamodb/model/DeleteTableRequest.h>
#include <aws/dynamodb/model/GetItemRequest.h>
#include <aws/dynamodb/model/KeySchemaElement.h>
#include <aws/dynamodb/model/ProvisionedThroughput.h>
#include <aws/dynamodb/model/PutItemRequest.h>

#include <gtest/gtest.h>

#include <cstdlib>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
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

bool IntegrationEnabled() {
    const char* value = std::getenv("ALTERNATOR_CLIENT_CPP_RUN_INTEGRATION");
    return value != nullptr && std::string(value) == "1";
}

std::vector<std::string> IntegrationNodes() {
    const char* value = std::getenv("ALTERNATOR_CLIENT_CPP_NODE");
    return {value != nullptr && std::string(value).size() > 0 ? std::string(value) : "172.41.0.2"};
}

std::uint16_t IntegrationHttpPort() {
    const char* value = std::getenv("ALTERNATOR_CLIENT_CPP_HTTP_PORT");
    return static_cast<std::uint16_t>(value != nullptr ? std::stoi(value) : 9998);
}

std::uint16_t IntegrationHttpsPort() {
    const char* value = std::getenv("ALTERNATOR_CLIENT_CPP_HTTPS_PORT");
    return static_cast<std::uint16_t>(value != nullptr ? std::stoi(value) : 9999);
}

detail::Config IntegrationConfig(std::uint16_t port, Scheme scheme = Scheme::Http) {
    detail::Config cfg;
    cfg.port = port;
    cfg.scheme = scheme;
    cfg.region = "us-east-1";
    cfg.auth = Auth::static_credentials("whatever", "secret");
    cfg.discovery.active_interval = std::chrono::milliseconds{0};
    cfg.discovery.idle_interval = std::chrono::milliseconds{0};
    cfg.node_health.disabled = true;
    cfg.request_timeout = std::chrono::milliseconds{5000};
    cfg.connect_timeout = std::chrono::milliseconds{1000};
    return cfg;
}

void DeleteTableIfExists(AlternatorClient& client, const char* table_name) {
    Aws::DynamoDB::Model::DeleteTableRequest request;
    request.SetTableName(table_name);
    (void)client.delete_table(request);
}

void CreateTable(AlternatorClient& client, const char* table_name) {
    Aws::DynamoDB::Model::AttributeDefinition attr;
    attr.SetAttributeName("ID");
    attr.SetAttributeType(Aws::DynamoDB::Model::ScalarAttributeType::S);

    Aws::DynamoDB::Model::KeySchemaElement key;
    key.SetAttributeName("ID");
    key.SetKeyType(Aws::DynamoDB::Model::KeyType::HASH);

    Aws::DynamoDB::Model::ProvisionedThroughput throughput;
    throughput.SetReadCapacityUnits(1);
    throughput.SetWriteCapacityUnits(1);

    Aws::DynamoDB::Model::CreateTableRequest request;
    request.SetTableName(table_name);
    request.AddAttributeDefinitions(std::move(attr));
    request.AddKeySchema(std::move(key));
    request.SetProvisionedThroughput(std::move(throughput));

    auto outcome = client.create_table(request);
    ASSERT_TRUE(outcome.IsSuccess()) << outcome.GetError().GetMessage();
}

void PutGetDeleteItem(AlternatorClient& client, const char* table_name) {
    Aws::DynamoDB::Model::AttributeValue id;
    id.SetS("123");
    Aws::DynamoDB::Model::AttributeValue name;
    name.SetS("value");

    Aws::DynamoDB::Model::PutItemRequest put;
    put.SetTableName(table_name);
    put.AddItem("ID", id);
    put.AddItem("Name", name);
    auto put_outcome = client.put_item(put);
    ASSERT_TRUE(put_outcome.IsSuccess()) << put_outcome.GetError().GetMessage();

    Aws::DynamoDB::Model::GetItemRequest get;
    get.SetTableName(table_name);
    get.AddKey("ID", id);
    auto get_outcome = client.get_item(get);
    ASSERT_TRUE(get_outcome.IsSuccess()) << get_outcome.GetError().GetMessage();
    EXPECT_FALSE(get_outcome.GetResult().GetItem().empty());

    Aws::DynamoDB::Model::DeleteItemRequest del;
    del.SetTableName(table_name);
    del.AddKey("ID", id);
    auto del_outcome = client.delete_item(del);
    ASSERT_TRUE(del_outcome.IsSuccess()) << del_outcome.GetError().GetMessage();
}

void RunDynamoDBOperations(detail::Config cfg, const char* table_name) {
    auto sdk_options = AlternatorClient::sdk_options();
    AwsApiGuard api(sdk_options);
    auto config = AlternatorConfig::builder().seed_hosts(IntegrationNodes())
        .port(cfg.port).scheme(cfg.scheme).region(cfg.region)
        .tls(TlsConfig::builder().trust(cfg.tls.trust).build())
        .request_timeout(cfg.request_timeout).connect_timeout(cfg.connect_timeout)
        .request_compression(cfg.request_compression)
        .response_compression(cfg.response_compression)
        .header_optimization(HeaderOptimization::enabled())
        .node_health(cfg.node_health.disabled ? NodeHealthConfig::disabled() : NodeHealthConfig::enabled()).build();
    auto client = AlternatorClient::from_conf(config);
    DeleteTableIfExists(client, table_name);
    CreateTable(client, table_name);
    PutGetDeleteItem(client, table_name);
    DeleteTableIfExists(client, table_name);
}

} // namespace

#define REQUIRE_INTEGRATION()                                                                    \
    do {                                                                                         \
        if (!IntegrationEnabled()) {                                                             \
            GTEST_SKIP() << "set ALTERNATOR_CLIENT_CPP_RUN_INTEGRATION=1 to run live Alternator integration tests"; \
        }                                                                                        \
    } while (false)

TEST(AwsDynamoDBIntegration, DynamoDBOperationsHttp) {
    REQUIRE_INTEGRATION();
    RunDynamoDBOperations(IntegrationConfig(IntegrationHttpPort()), "cpp_integration_http");
}

TEST(AwsDynamoDBIntegration, DynamoDBOperationsHttpWithRequestCompressionAndDefaultHeaderOptimization) {
    REQUIRE_INTEGRATION();
#if !SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_ZLIB
    GTEST_SKIP() << "zlib support is not enabled";
#endif

    auto cfg = IntegrationConfig(IntegrationHttpPort());
    cfg.request_compression = RequestCompression::custom(std::make_shared<detail::ZlibRequestCompressor>(0));
    RunDynamoDBOperations(std::move(cfg), "cpp_integration_http_gzip_request");
}

TEST(AwsDynamoDBIntegration, DynamoDBOperationsHttpsWithoutCertificateVerification) {
    REQUIRE_INTEGRATION();

    auto cfg = IntegrationConfig(IntegrationHttpsPort(), Scheme::Https);
    cfg.tls.trust = TlsTrust::insecure();
    RunDynamoDBOperations(std::move(cfg), "cpp_integration_https_noverify");
}

TEST(AwsDynamoDBIntegration, HttpsDiscoveryTrustsConfiguredCAFile) {
    REQUIRE_INTEGRATION();

    const char* ca_file = std::getenv("ALTERNATOR_CLIENT_CPP_CA_FILE");
    if (ca_file == nullptr || std::string(ca_file).empty()) {
        GTEST_SKIP() << "set ALTERNATOR_CLIENT_CPP_CA_FILE to test trusted HTTPS discovery";
    }

    auto cfg = IntegrationConfig(IntegrationHttpsPort(), Scheme::Https);
    cfg.tls.trust = TlsTrust::ca_file(ca_file);

    auto nodes = detail::NewLiveNodes(IntegrationNodes(), cfg);
    EXPECT_NO_THROW(nodes.update_live_nodes());
    EXPECT_FALSE(nodes.live_nodes().empty());
}

TEST(AwsDynamoDBIntegration, HttpsDiscoveryRejectsUntrustedCertificate) {
    REQUIRE_INTEGRATION();

    auto cfg = IntegrationConfig(IntegrationHttpsPort(), Scheme::Https);
    cfg.tls.trust = TlsTrust::system();

    auto nodes = detail::NewLiveNodes(IntegrationNodes(), cfg);
    EXPECT_THROW(nodes.update_live_nodes(), std::runtime_error);
}

TEST(AwsDynamoDBIntegration, DynamoDBOperationsHttpsWithConfiguredCAFile) {
    REQUIRE_INTEGRATION();
    const char* ca_file = std::getenv("ALTERNATOR_CLIENT_CPP_CA_FILE");
    if (ca_file == nullptr || std::string(ca_file).empty()) {
        GTEST_SKIP() << "set ALTERNATOR_CLIENT_CPP_CA_FILE to test trusted HTTPS operations";
    }
    auto cfg = IntegrationConfig(IntegrationHttpsPort(), Scheme::Https);
    cfg.tls.trust = TlsTrust::ca_file(ca_file);
    RunDynamoDBOperations(std::move(cfg), "cpp_integration_https_trusted");
}

// Signed requests against an Alternator that enforces authorization, with
// the default empty region and with a set one. Set
// ALTERNATOR_CLIENT_CPP_AUTH_ENDPOINT to host:port of such a node, and
// ALTERNATOR_CLIENT_CPP_ACCESS_KEY_ID and ALTERNATOR_CLIENT_CPP_SECRET_ACCESS_KEY
// to a role and its salted_hash from system.roles.
TEST(AwsDynamoDBIntegration, EnforcedAuthorizationAcceptsEmptyAndSetRegion) {
    const char* endpoint = std::getenv("ALTERNATOR_CLIENT_CPP_AUTH_ENDPOINT");
    const char* access_key_id = std::getenv("ALTERNATOR_CLIENT_CPP_ACCESS_KEY_ID");
    const char* secret_access_key = std::getenv("ALTERNATOR_CLIENT_CPP_SECRET_ACCESS_KEY");
    if (endpoint == nullptr || access_key_id == nullptr || secret_access_key == nullptr) {
        GTEST_SKIP() << "set ALTERNATOR_CLIENT_CPP_AUTH_ENDPOINT, ALTERNATOR_CLIENT_CPP_ACCESS_KEY_ID and "
                        "ALTERNATOR_CLIENT_CPP_SECRET_ACCESS_KEY to test enforced authorization";
    }
    const std::string host_port = endpoint;
    const auto colon = host_port.rfind(':');
    ASSERT_NE(colon, std::string::npos) << host_port;
    auto sdk_options = AlternatorClient::sdk_options();
    AwsApiGuard api(sdk_options);
    const auto base = AlternatorConfig::builder().seed_hosts({host_port.substr(0, colon)})
        .port(static_cast<std::uint16_t>(std::stoi(host_port.substr(colon + 1))))
        .discovery(DiscoveryConfig::disabled()).request_timeout(std::chrono::seconds{5}).build();
    for (const std::string region : {"", "us-east-1"}) {
        auto signed_client = AlternatorClient::from_conf(
            base.to_builder().region(region).auth(Auth::static_credentials(access_key_id, secret_access_key)).build());
        const auto outcome = signed_client.list_tables(Aws::DynamoDB::Model::ListTablesRequest());
        EXPECT_TRUE(outcome.IsSuccess()) << "region \"" << region << "\": " << outcome.GetError().GetMessage();
    }
    auto wrong_secret = AlternatorClient::from_conf(
        base.to_builder().auth(Auth::static_credentials(access_key_id, "wrong")).build());
    EXPECT_FALSE(wrong_secret.list_tables(Aws::DynamoDB::Model::ListTablesRequest()).IsSuccess());
}
