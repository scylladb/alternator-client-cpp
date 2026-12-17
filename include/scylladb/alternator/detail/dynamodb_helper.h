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

#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <aws/core/AmazonWebServiceRequest.h>
#include <aws/core/http/HttpRequest.h>
#include <aws/core/http/URI.h>
#include <aws/dynamodb/DynamoDBClient.h>
#include <aws/dynamodb/DynamoDBEndpointProvider.h>
#include <aws/dynamodb/model/BatchWriteItemRequest.h>
#include <aws/dynamodb/model/DeleteItemRequest.h>
#include <aws/dynamodb/model/PutItemRequest.h>
#include <aws/dynamodb/model/UpdateItemRequest.h>

#include <scylladb/alternator/detail/config.h>
#include <scylladb/alternator/detail/live_nodes.h>
#include <scylladb/alternator/live_nodes.h>
#include <scylladb/alternator/key_route_affinity.h>

namespace Aws {
struct SDKOptions;
namespace Http {
class HttpClientFactory;
} // namespace Http
} // namespace Aws

namespace scylladb::alternator::detail {

template <typename RequestT>
void AttachNodeErrorReporter(RequestT& request, std::shared_ptr<AlternatorLiveNodes> nodes) {
    if (!nodes) {
        return;
    }

    auto last_node = std::make_shared<Url>();
    auto last_node_mutex = std::make_shared<std::mutex>();
    auto previous_signed_handler = request.GetRequestSignedHandler();
    auto previous_retry_handler = request.GetRequestRetryHandler();

    request.SetRequestSignedHandler(
        [last_node, last_node_mutex, previous_signed_handler](const Aws::Http::HttpRequest& http_request) {
            const auto& uri = http_request.GetUri();
            const auto scheme = uri.GetScheme() == Aws::Http::Scheme::HTTPS ? std::string("https") : std::string("http");
            auto port = uri.GetPort();
            if (port == 0) {
                port = uri.GetScheme() == Aws::Http::Scheme::HTTPS ? 443 : 80;
            }

            {
                std::lock_guard<std::mutex> lock(*last_node_mutex);
                *last_node = Url(scheme, std::string(uri.GetHost().c_str()), port);
            }

            if (previous_signed_handler) {
                previous_signed_handler(http_request);
            }
        });

    request.SetRequestRetryHandler(
        [nodes, last_node, last_node_mutex, previous_retry_handler](const Aws::AmazonWebServiceRequest& retry_request) {
            Url node;
            {
                std::lock_guard<std::mutex> lock(*last_node_mutex);
                node = *last_node;
            }
            if (!node.empty()) {
                // The retry handler runs after a failed attempt. Treat it as an HTTP error observation.
                nodes->report_node_result(node, NodeHealthObservation::ServerError);
            }
            if (previous_retry_handler) {
                previous_retry_handler(retry_request);
            }
        });
}

class AlternatorEndpointProvider final : public Aws::DynamoDB::Endpoint::DynamoDBEndpointProviderBase {
public:
    explicit AlternatorEndpointProvider(std::shared_ptr<AlternatorLiveNodes> nodes);

    void InitBuiltInParameters(const Aws::DynamoDB::Endpoint::DynamoDBClientConfiguration& config) override;
    void InitBuiltInParameters(const Aws::DynamoDB::Endpoint::DynamoDBClientConfiguration& config,
                               const Aws::String& service_name) override;
    void OverrideEndpoint(const Aws::String& endpoint) override;

    Aws::DynamoDB::Endpoint::DynamoDBClientContextParameters& AccessClientContextParameters() override;
    const Aws::DynamoDB::Endpoint::DynamoDBClientContextParameters& GetClientContextParameters() const override;
    Aws::Endpoint::ResolveEndpointOutcome ResolveEndpoint(
        const Aws::DynamoDB::Endpoint::EndpointParameters& endpoint_parameters) const override;

private:
    std::shared_ptr<AlternatorLiveNodes> nodes_;
    Aws::DynamoDB::Endpoint::DynamoDBEndpointProvider default_provider_;
};

// State one AlternatorClient::from_conf() call creates for its client, kept
// apart from the shared configuration.
struct ClientTransport {
    // Endpoint host that routes the SDK's HTTP client factory to this client;
    // empty to use the configured scheme and port.
    std::string id;
    // From the configuration's retry_policy; null uses the AWS SDK's default.
    std::shared_ptr<Aws::Client::RetryStrategy> retry_strategy;
    // Keep headers covered by a SigV4 signature through header optimization.
    bool preserve_signatures = false;
};

class DynamoDBHelper {
public:
    DynamoDBHelper(std::vector<std::string> initial_nodes,
                   detail::Config config = {},
                   std::shared_ptr<HttpClient> discovery_http_client = nullptr,
                   ClientTransport transport = {});
    ~DynamoDBHelper();

    DynamoDBHelper(const DynamoDBHelper&) = delete;
    DynamoDBHelper& operator=(const DynamoDBHelper&) = delete;

    [[nodiscard]] std::shared_ptr<Aws::DynamoDB::DynamoDBClient> NewDynamoDB() const;
    [[nodiscard]] Aws::DynamoDB::Model::PutItemOutcome PutItem(
        const Aws::DynamoDB::Model::PutItemRequest& request) const;
    [[nodiscard]] Aws::DynamoDB::Model::UpdateItemOutcome UpdateItem(
        const Aws::DynamoDB::Model::UpdateItemRequest& request) const;
    [[nodiscard]] Aws::DynamoDB::Model::DeleteItemOutcome DeleteItem(
        const Aws::DynamoDB::Model::DeleteItemRequest& request) const;
    [[nodiscard]] Aws::DynamoDB::Model::BatchWriteItemOutcome BatchWriteItem(
        const Aws::DynamoDB::Model::BatchWriteItemRequest& request) const;
    [[nodiscard]] Aws::DynamoDB::DynamoDBClientConfiguration NewClientConfiguration() const;
    [[nodiscard]] std::shared_ptr<AlternatorEndpointProvider> NewEndpointProvider() const;
    [[nodiscard]] std::shared_ptr<Aws::Http::HttpClientFactory> NewHttpClientFactory() const;
    [[nodiscard]] std::shared_ptr<AlternatorLiveNodes> Nodes() const;

    void ApplyToSDKOptions(Aws::SDKOptions& options) const;
    void start();
    void stop();
    void update_live_nodes();
    void report_node_result(const Url& node, NodeHealthObservation observation);
    void set_partition_key_name(const std::string& table_name, std::string partition_key_name);
    [[nodiscard]] std::string partition_key_name(const std::string& table_name) const;
    [[nodiscard]] bool UpdatePartitionKeyName(const std::string& table_name) const;
    [[nodiscard]] bool ShouldUseKeyRouteAffinityForWrite(WriteOperationKind kind,
                                                         const WriteOperationOptions& options) const;
    [[nodiscard]] QueryPlan NewPartitionKeyQueryPlan(const AttributeMap& values,
                                                     const std::string& table_name) const;
    [[nodiscard]] QueryPlan NewBatchWriteQueryPlan(const std::vector<BatchWriteOperation>& operations) const;
    template <typename RequestT>
    void AttachNodeErrorReporter(RequestT& request) const {
        ::scylladb::alternator::detail::AttachNodeErrorReporter(request, nodes_);
    }
    void check_if_rack_and_datacenter_set_correctly();
    [[nodiscard]] bool check_if_rack_datacenter_feature_is_supported();

private:
    struct PartitionKeyDiscoveryState {
        mutable std::mutex mutex;
        std::set<std::string> in_progress;
        std::vector<std::thread> workers;
    };

    void TriggerPartitionKeyDiscovery(const std::string& table_name) const;
    void TriggerPartitionKeyDiscoveryForMissingMetadata(const std::vector<BatchWriteOperation>& operations) const;
    void WaitForPartitionKeyDiscovery() const;
    [[nodiscard]] std::string DiscoverPartitionKeyName(const std::string& table_name) const;
    [[nodiscard]] QueryPlan DefaultQueryPlan() const;
    [[nodiscard]] std::pair<QueryPlan, bool> NewBatchWriteRoutingPlan(
        const std::vector<BatchWriteOperation>& operations) const;
    [[nodiscard]] std::shared_ptr<Aws::DynamoDB::DynamoDBClient> NewDynamoDBForNode(const Url& node) const;
    [[nodiscard]] std::shared_ptr<Aws::DynamoDB::DynamoDBClient> NewDynamoDBForQueryPlan(
        QueryPlan plan, Aws::AmazonWebServiceRequest& request, bool affinity) const;
    [[nodiscard]] std::shared_ptr<Aws::DynamoDB::DynamoDBClient> NewDynamoDBWithEndpointProvider(
        std::shared_ptr<Aws::DynamoDB::Endpoint::DynamoDBEndpointProviderBase> endpoint_provider,
        const Aws::DynamoDB::DynamoDBClientConfiguration& client_config) const;

    std::shared_ptr<AlternatorLiveNodes> nodes_;
    detail::Config config_;
    ClientTransport transport_;
    std::shared_ptr<PartitionKeyMetadata> partition_keys_;
    std::shared_ptr<PartitionKeyDiscoveryState> partition_key_discovery_;
    mutable std::mutex fixed_clients_mutex_;
    mutable std::map<Url, std::shared_ptr<Aws::DynamoDB::DynamoDBClient>> fixed_clients_;
};

} // namespace scylladb::alternator::detail
