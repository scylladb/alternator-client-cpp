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

#include <scylladb/alternator/alternator_client.h>
#include <scylladb/alternator/detail/dynamodb_helper.h>

#include <aws/core/http/HttpClientFactory.h>
#include <aws/core/auth/AWSCredentialsProvider.h>
#include <aws/core/http/curl/CurlHttpClient.h>
#include <aws/core/http/standard/StandardHttpRequest.h>

#include <atomic>
#include <map>
#include <mutex>
#include <stdexcept>

#include <aws/dynamodb/model/BatchExecuteStatementRequest.h>
#include <aws/dynamodb/model/BatchGetItemRequest.h>
#include <aws/dynamodb/model/BatchWriteItemRequest.h>
#include <aws/dynamodb/model/CreateBackupRequest.h>
#include <aws/dynamodb/model/CreateGlobalTableRequest.h>
#include <aws/dynamodb/model/CreateTableRequest.h>
#include <aws/dynamodb/model/DeleteBackupRequest.h>
#include <aws/dynamodb/model/DeleteItemRequest.h>
#include <aws/dynamodb/model/DeleteResourcePolicyRequest.h>
#include <aws/dynamodb/model/DeleteTableRequest.h>
#include <aws/dynamodb/model/DescribeBackupRequest.h>
#include <aws/dynamodb/model/DescribeContinuousBackupsRequest.h>
#include <aws/dynamodb/model/DescribeContributorInsightsRequest.h>
#include <aws/dynamodb/model/DescribeEndpointsRequest.h>
#include <aws/dynamodb/model/DescribeExportRequest.h>
#include <aws/dynamodb/model/DescribeGlobalTableRequest.h>
#include <aws/dynamodb/model/DescribeGlobalTableSettingsRequest.h>
#include <aws/dynamodb/model/DescribeImportRequest.h>
#include <aws/dynamodb/model/DescribeKinesisStreamingDestinationRequest.h>
#include <aws/dynamodb/model/DescribeLimitsRequest.h>
#include <aws/dynamodb/model/DescribeTableRequest.h>
#include <aws/dynamodb/model/DescribeTableReplicaAutoScalingRequest.h>
#include <aws/dynamodb/model/DescribeTimeToLiveRequest.h>
#include <aws/dynamodb/model/DisableKinesisStreamingDestinationRequest.h>
#include <aws/dynamodb/model/EnableKinesisStreamingDestinationRequest.h>
#include <aws/dynamodb/model/ExecuteStatementRequest.h>
#include <aws/dynamodb/model/ExecuteTransactionRequest.h>
#include <aws/dynamodb/model/ExportTableToPointInTimeRequest.h>
#include <aws/dynamodb/model/GetItemRequest.h>
#include <aws/dynamodb/model/GetResourcePolicyRequest.h>
#include <aws/dynamodb/model/ImportTableRequest.h>
#include <aws/dynamodb/model/ListBackupsRequest.h>
#include <aws/dynamodb/model/ListContributorInsightsRequest.h>
#include <aws/dynamodb/model/ListExportsRequest.h>
#include <aws/dynamodb/model/ListGlobalTablesRequest.h>
#include <aws/dynamodb/model/ListImportsRequest.h>
#include <aws/dynamodb/model/ListTablesRequest.h>
#include <aws/dynamodb/model/ListTagsOfResourceRequest.h>
#include <aws/dynamodb/model/PutItemRequest.h>
#include <aws/dynamodb/model/PutResourcePolicyRequest.h>
#include <aws/dynamodb/model/QueryRequest.h>
#include <aws/dynamodb/model/RestoreTableFromBackupRequest.h>
#include <aws/dynamodb/model/RestoreTableToPointInTimeRequest.h>
#include <aws/dynamodb/model/ScanRequest.h>
#include <aws/dynamodb/model/TagResourceRequest.h>
#include <aws/dynamodb/model/TransactGetItemsRequest.h>
#include <aws/dynamodb/model/TransactWriteItemsRequest.h>
#include <aws/dynamodb/model/UntagResourceRequest.h>
#include <aws/dynamodb/model/UpdateContinuousBackupsRequest.h>
#include <aws/dynamodb/model/UpdateContributorInsightsRequest.h>
#include <aws/dynamodb/model/UpdateGlobalTableRequest.h>
#include <aws/dynamodb/model/UpdateGlobalTableSettingsRequest.h>
#include <aws/dynamodb/model/UpdateItemRequest.h>
#include <aws/dynamodb/model/UpdateKinesisStreamingDestinationRequest.h>
#include <aws/dynamodb/model/UpdateTableRequest.h>
#include <aws/dynamodb/model/UpdateTableReplicaAutoScalingRequest.h>
#include <aws/dynamodb/model/UpdateTimeToLiveRequest.h>

namespace scylladb::alternator {
namespace {
std::mutex registry_mutex;
std::map<std::string, std::weak_ptr<detail::DynamoDBHelper>> transports;
std::atomic<unsigned long long> next_transport{0};
std::atomic<bool> transport_initialized{false};

// The AWS C++ signer treats an empty provider result as anonymous access.
// A configured provider means signed access, so reject missing/partial credentials.
class SigningCredentialsProvider final : public Aws::Auth::AWSCredentialsProvider {
public:
    explicit SigningCredentialsProvider(std::shared_ptr<Aws::Auth::AWSCredentialsProvider> provider)
        : provider_(std::move(provider)) {}
    Aws::Auth::AWSCredentials GetAWSCredentials() override {
        auto credentials = provider_->GetAWSCredentials();
        if (credentials.GetAWSAccessKeyId().empty() || credentials.GetAWSSecretKey().empty()) {
            throw std::runtime_error("credentials_provider returned incomplete signing credentials");
        }
        return credentials;
    }

private:
    std::shared_ptr<Aws::Auth::AWSCredentialsProvider> provider_;
};

// Select the owning client's transport at SDK client construction time. The
// unique synthetic endpoint never leaves the process: endpoint providers resolve
// real nodes before signing. Unrelated AWS clients retain their platform transport.
class AlternatorHttpClientFactory final : public Aws::Http::HttpClientFactory {
public:
    std::shared_ptr<Aws::Http::HttpClient>
    CreateHttpClient(const Aws::Client::ClientConfiguration& config) const override {
        std::shared_ptr<detail::DynamoDBHelper> helper;
        {
            std::lock_guard<std::mutex> lock(registry_mutex);
            for (auto it = transports.begin(); it != transports.end();) {
                if (it->second.expired()) {
                    it = transports.erase(it);
                } else {
                    ++it;
                }
            }
            auto it = transports.find(config.endpointOverride.c_str());
            if (it != transports.end()) {
                helper = it->second.lock();
            }
        }
        if (helper) {
            return helper->NewHttpClientFactory()->CreateHttpClient(config);
        }
        return Aws::MakeShared<Aws::Http::PlatformHttpClient>("AlternatorClient", config);
    }
    std::shared_ptr<Aws::Http::HttpRequest> CreateHttpRequest(const Aws::String& uri, Aws::Http::HttpMethod method,
                                                              const Aws::IOStreamFactory& stream) const override {
        return CreateHttpRequest(Aws::Http::URI(uri), method, stream);
    }
    std::shared_ptr<Aws::Http::HttpRequest> CreateHttpRequest(const Aws::Http::URI& uri, Aws::Http::HttpMethod method,
                                                              const Aws::IOStreamFactory& stream) const override {
        auto request = Aws::MakeShared<Aws::Http::Standard::StandardHttpRequest>("AlternatorClient", uri, method);
        request->SetResponseStreamFactory(stream);
        return request;
    }
    void InitStaticState() override {
        Aws::Http::PlatformHttpClient::InitGlobalState();
        transport_initialized = true;
    }
    void CleanupStaticState() override {
        transport_initialized = false;
        Aws::Http::PlatformHttpClient::CleanupGlobalState();
    }
};
} // namespace

Aws::SDKOptions AlternatorClient::sdk_options() {
    Aws::SDKOptions options;
    options.httpOptions.httpClientFactory_create_fn = [] {
        return Aws::MakeShared<AlternatorHttpClientFactory>("AlternatorClient");
    };
    return options;
}

AlternatorClient AlternatorClient::from_conf(AlternatorConfig config) {
    if (!transport_initialized) {
        throw std::logic_error("Initialize AWS with AlternatorClient::sdk_options() before from_conf()");
    }
    if (config.seed_hosts().empty()) {
        throw std::invalid_argument("seed_hosts must not be empty");
    }
    if (config.requires_auth() && !config.credentials_provider()) {
        throw std::invalid_argument("require_auth requires a credentials_provider in the C++ client");
    }
    if (config.credentials_provider() && config.request_compression().is_enabled()) {
        throw std::invalid_argument("Signed request compression is unavailable with the AWS C++ transport hooks");
    }
    auto settings = config.settings_;
    if (settings.credentials_provider) {
        settings.credentials_provider = std::make_shared<SigningCredentialsProvider>(settings.credentials_provider);
    }
    settings.preserve_signatures = true;
    settings.transport_id = settings.scheme + "://client-" + std::to_string(++next_transport) +
                            ".alternator.invalid:" + std::to_string(settings.port);
    auto seeds = config.seed_hosts();
    if (settings.without_discovery) {
        seeds.resize(1);
        settings.node_health.disabled = true;
        settings.key_route_affinity.mode = KeyRouteAffinityType::None;
    }
    auto discovery_settings = settings;
    discovery_settings.http_client_timeout = settings.discovery_timeout;
    auto helper =
        std::make_shared<detail::DynamoDBHelper>(std::move(seeds), settings, NewDefaultHttpClient(discovery_settings));
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        transports[settings.transport_id] = helper;
    }
    return AlternatorClient(std::move(config), std::move(helper));
}

AlternatorClient::AlternatorClient(AlternatorConfig config, std::shared_ptr<detail::DynamoDBHelper> helper)
    : config_(std::move(config)), helper_(std::move(helper)), client_(helper_->NewDynamoDB()) {}

Aws::DynamoDB::Model::BatchExecuteStatementOutcome
AlternatorClient::batch_execute_statement(const Aws::DynamoDB::Model::BatchExecuteStatementRequest& request) const {
    return client_->BatchExecuteStatement(request);
}

Aws::DynamoDB::Model::BatchGetItemOutcome
AlternatorClient::batch_get_item(const Aws::DynamoDB::Model::BatchGetItemRequest& request) const {
    return client_->BatchGetItem(request);
}

Aws::DynamoDB::Model::BatchWriteItemOutcome
AlternatorClient::batch_write_item(const Aws::DynamoDB::Model::BatchWriteItemRequest& request) const {
    return helper_->BatchWriteItem(request);
}

Aws::DynamoDB::Model::CreateBackupOutcome
AlternatorClient::create_backup(const Aws::DynamoDB::Model::CreateBackupRequest& request) const {
    return client_->CreateBackup(request);
}

Aws::DynamoDB::Model::CreateGlobalTableOutcome
AlternatorClient::create_global_table(const Aws::DynamoDB::Model::CreateGlobalTableRequest& request) const {
    return client_->CreateGlobalTable(request);
}

Aws::DynamoDB::Model::CreateTableOutcome
AlternatorClient::create_table(const Aws::DynamoDB::Model::CreateTableRequest& request) const {
    return client_->CreateTable(request);
}

Aws::DynamoDB::Model::DeleteBackupOutcome
AlternatorClient::delete_backup(const Aws::DynamoDB::Model::DeleteBackupRequest& request) const {
    return client_->DeleteBackup(request);
}

Aws::DynamoDB::Model::DeleteItemOutcome
AlternatorClient::delete_item(const Aws::DynamoDB::Model::DeleteItemRequest& request) const {
    return helper_->DeleteItem(request);
}

Aws::DynamoDB::Model::DeleteResourcePolicyOutcome
AlternatorClient::delete_resource_policy(const Aws::DynamoDB::Model::DeleteResourcePolicyRequest& request) const {
    return client_->DeleteResourcePolicy(request);
}

Aws::DynamoDB::Model::DeleteTableOutcome
AlternatorClient::delete_table(const Aws::DynamoDB::Model::DeleteTableRequest& request) const {
    return client_->DeleteTable(request);
}

Aws::DynamoDB::Model::DescribeBackupOutcome
AlternatorClient::describe_backup(const Aws::DynamoDB::Model::DescribeBackupRequest& request) const {
    return client_->DescribeBackup(request);
}

Aws::DynamoDB::Model::DescribeContinuousBackupsOutcome AlternatorClient::describe_continuous_backups(
    const Aws::DynamoDB::Model::DescribeContinuousBackupsRequest& request) const {
    return client_->DescribeContinuousBackups(request);
}

Aws::DynamoDB::Model::DescribeContributorInsightsOutcome AlternatorClient::describe_contributor_insights(
    const Aws::DynamoDB::Model::DescribeContributorInsightsRequest& request) const {
    return client_->DescribeContributorInsights(request);
}

Aws::DynamoDB::Model::DescribeEndpointsOutcome
AlternatorClient::describe_endpoints(const Aws::DynamoDB::Model::DescribeEndpointsRequest& request) const {
    return client_->DescribeEndpoints(request);
}

Aws::DynamoDB::Model::DescribeEndpointsOutcome AlternatorClient::describe_endpoints() const {
    return describe_endpoints(Aws::DynamoDB::Model::DescribeEndpointsRequest{});
}

Aws::DynamoDB::Model::DescribeExportOutcome
AlternatorClient::describe_export(const Aws::DynamoDB::Model::DescribeExportRequest& request) const {
    return client_->DescribeExport(request);
}

Aws::DynamoDB::Model::DescribeGlobalTableOutcome
AlternatorClient::describe_global_table(const Aws::DynamoDB::Model::DescribeGlobalTableRequest& request) const {
    return client_->DescribeGlobalTable(request);
}

Aws::DynamoDB::Model::DescribeGlobalTableSettingsOutcome AlternatorClient::describe_global_table_settings(
    const Aws::DynamoDB::Model::DescribeGlobalTableSettingsRequest& request) const {
    return client_->DescribeGlobalTableSettings(request);
}

Aws::DynamoDB::Model::DescribeImportOutcome
AlternatorClient::describe_import(const Aws::DynamoDB::Model::DescribeImportRequest& request) const {
    return client_->DescribeImport(request);
}

Aws::DynamoDB::Model::DescribeKinesisStreamingDestinationOutcome
AlternatorClient::describe_kinesis_streaming_destination(
    const Aws::DynamoDB::Model::DescribeKinesisStreamingDestinationRequest& request) const {
    return client_->DescribeKinesisStreamingDestination(request);
}

Aws::DynamoDB::Model::DescribeLimitsOutcome
AlternatorClient::describe_limits(const Aws::DynamoDB::Model::DescribeLimitsRequest& request) const {
    return client_->DescribeLimits(request);
}

Aws::DynamoDB::Model::DescribeLimitsOutcome AlternatorClient::describe_limits() const {
    return describe_limits(Aws::DynamoDB::Model::DescribeLimitsRequest{});
}

Aws::DynamoDB::Model::DescribeTableOutcome
AlternatorClient::describe_table(const Aws::DynamoDB::Model::DescribeTableRequest& request) const {
    return client_->DescribeTable(request);
}

Aws::DynamoDB::Model::DescribeTableReplicaAutoScalingOutcome AlternatorClient::describe_table_replica_auto_scaling(
    const Aws::DynamoDB::Model::DescribeTableReplicaAutoScalingRequest& request) const {
    return client_->DescribeTableReplicaAutoScaling(request);
}

Aws::DynamoDB::Model::DescribeTimeToLiveOutcome
AlternatorClient::describe_time_to_live(const Aws::DynamoDB::Model::DescribeTimeToLiveRequest& request) const {
    return client_->DescribeTimeToLive(request);
}

Aws::DynamoDB::Model::DisableKinesisStreamingDestinationOutcome AlternatorClient::disable_kinesis_streaming_destination(
    const Aws::DynamoDB::Model::DisableKinesisStreamingDestinationRequest& request) const {
    return client_->DisableKinesisStreamingDestination(request);
}

Aws::DynamoDB::Model::EnableKinesisStreamingDestinationOutcome AlternatorClient::enable_kinesis_streaming_destination(
    const Aws::DynamoDB::Model::EnableKinesisStreamingDestinationRequest& request) const {
    return client_->EnableKinesisStreamingDestination(request);
}

Aws::DynamoDB::Model::ExecuteStatementOutcome
AlternatorClient::execute_statement(const Aws::DynamoDB::Model::ExecuteStatementRequest& request) const {
    return client_->ExecuteStatement(request);
}

Aws::DynamoDB::Model::ExecuteTransactionOutcome
AlternatorClient::execute_transaction(const Aws::DynamoDB::Model::ExecuteTransactionRequest& request) const {
    return client_->ExecuteTransaction(request);
}

Aws::DynamoDB::Model::ExportTableToPointInTimeOutcome AlternatorClient::export_table_to_point_in_time(
    const Aws::DynamoDB::Model::ExportTableToPointInTimeRequest& request) const {
    return client_->ExportTableToPointInTime(request);
}

Aws::DynamoDB::Model::GetItemOutcome
AlternatorClient::get_item(const Aws::DynamoDB::Model::GetItemRequest& request) const {
    return client_->GetItem(request);
}

Aws::DynamoDB::Model::GetResourcePolicyOutcome
AlternatorClient::get_resource_policy(const Aws::DynamoDB::Model::GetResourcePolicyRequest& request) const {
    return client_->GetResourcePolicy(request);
}

Aws::DynamoDB::Model::ImportTableOutcome
AlternatorClient::import_table(const Aws::DynamoDB::Model::ImportTableRequest& request) const {
    return client_->ImportTable(request);
}

Aws::DynamoDB::Model::ListBackupsOutcome
AlternatorClient::list_backups(const Aws::DynamoDB::Model::ListBackupsRequest& request) const {
    return client_->ListBackups(request);
}

Aws::DynamoDB::Model::ListContributorInsightsOutcome
AlternatorClient::list_contributor_insights(const Aws::DynamoDB::Model::ListContributorInsightsRequest& request) const {
    return client_->ListContributorInsights(request);
}

Aws::DynamoDB::Model::ListExportsOutcome
AlternatorClient::list_exports(const Aws::DynamoDB::Model::ListExportsRequest& request) const {
    return client_->ListExports(request);
}

Aws::DynamoDB::Model::ListGlobalTablesOutcome
AlternatorClient::list_global_tables(const Aws::DynamoDB::Model::ListGlobalTablesRequest& request) const {
    return client_->ListGlobalTables(request);
}

Aws::DynamoDB::Model::ListImportsOutcome
AlternatorClient::list_imports(const Aws::DynamoDB::Model::ListImportsRequest& request) const {
    return client_->ListImports(request);
}

Aws::DynamoDB::Model::ListTablesOutcome
AlternatorClient::list_tables(const Aws::DynamoDB::Model::ListTablesRequest& request) const {
    return client_->ListTables(request);
}

Aws::DynamoDB::Model::ListTablesOutcome AlternatorClient::list_tables() const {
    return list_tables(Aws::DynamoDB::Model::ListTablesRequest{});
}

Aws::DynamoDB::Model::ListTagsOfResourceOutcome
AlternatorClient::list_tags_of_resource(const Aws::DynamoDB::Model::ListTagsOfResourceRequest& request) const {
    return client_->ListTagsOfResource(request);
}

Aws::DynamoDB::Model::PutItemOutcome
AlternatorClient::put_item(const Aws::DynamoDB::Model::PutItemRequest& request) const {
    return helper_->PutItem(request);
}

Aws::DynamoDB::Model::PutResourcePolicyOutcome
AlternatorClient::put_resource_policy(const Aws::DynamoDB::Model::PutResourcePolicyRequest& request) const {
    return client_->PutResourcePolicy(request);
}

Aws::DynamoDB::Model::QueryOutcome AlternatorClient::query(const Aws::DynamoDB::Model::QueryRequest& request) const {
    return client_->Query(request);
}

Aws::DynamoDB::Model::RestoreTableFromBackupOutcome
AlternatorClient::restore_table_from_backup(const Aws::DynamoDB::Model::RestoreTableFromBackupRequest& request) const {
    return client_->RestoreTableFromBackup(request);
}

Aws::DynamoDB::Model::RestoreTableToPointInTimeOutcome AlternatorClient::restore_table_to_point_in_time(
    const Aws::DynamoDB::Model::RestoreTableToPointInTimeRequest& request) const {
    return client_->RestoreTableToPointInTime(request);
}

Aws::DynamoDB::Model::ScanOutcome AlternatorClient::scan(const Aws::DynamoDB::Model::ScanRequest& request) const {
    return client_->Scan(request);
}

Aws::DynamoDB::Model::TagResourceOutcome
AlternatorClient::tag_resource(const Aws::DynamoDB::Model::TagResourceRequest& request) const {
    return client_->TagResource(request);
}

Aws::DynamoDB::Model::TransactGetItemsOutcome
AlternatorClient::transact_get_items(const Aws::DynamoDB::Model::TransactGetItemsRequest& request) const {
    return client_->TransactGetItems(request);
}

Aws::DynamoDB::Model::TransactWriteItemsOutcome
AlternatorClient::transact_write_items(const Aws::DynamoDB::Model::TransactWriteItemsRequest& request) const {
    return client_->TransactWriteItems(request);
}

Aws::DynamoDB::Model::UntagResourceOutcome
AlternatorClient::untag_resource(const Aws::DynamoDB::Model::UntagResourceRequest& request) const {
    return client_->UntagResource(request);
}

Aws::DynamoDB::Model::UpdateContinuousBackupsOutcome
AlternatorClient::update_continuous_backups(const Aws::DynamoDB::Model::UpdateContinuousBackupsRequest& request) const {
    return client_->UpdateContinuousBackups(request);
}

Aws::DynamoDB::Model::UpdateContributorInsightsOutcome AlternatorClient::update_contributor_insights(
    const Aws::DynamoDB::Model::UpdateContributorInsightsRequest& request) const {
    return client_->UpdateContributorInsights(request);
}

Aws::DynamoDB::Model::UpdateGlobalTableOutcome
AlternatorClient::update_global_table(const Aws::DynamoDB::Model::UpdateGlobalTableRequest& request) const {
    return client_->UpdateGlobalTable(request);
}

Aws::DynamoDB::Model::UpdateGlobalTableSettingsOutcome AlternatorClient::update_global_table_settings(
    const Aws::DynamoDB::Model::UpdateGlobalTableSettingsRequest& request) const {
    return client_->UpdateGlobalTableSettings(request);
}

Aws::DynamoDB::Model::UpdateItemOutcome
AlternatorClient::update_item(const Aws::DynamoDB::Model::UpdateItemRequest& request) const {
    return helper_->UpdateItem(request);
}

Aws::DynamoDB::Model::UpdateKinesisStreamingDestinationOutcome AlternatorClient::update_kinesis_streaming_destination(
    const Aws::DynamoDB::Model::UpdateKinesisStreamingDestinationRequest& request) const {
    return client_->UpdateKinesisStreamingDestination(request);
}

Aws::DynamoDB::Model::UpdateTableOutcome
AlternatorClient::update_table(const Aws::DynamoDB::Model::UpdateTableRequest& request) const {
    return client_->UpdateTable(request);
}

Aws::DynamoDB::Model::UpdateTableReplicaAutoScalingOutcome AlternatorClient::update_table_replica_auto_scaling(
    const Aws::DynamoDB::Model::UpdateTableReplicaAutoScalingRequest& request) const {
    return client_->UpdateTableReplicaAutoScaling(request);
}

Aws::DynamoDB::Model::UpdateTimeToLiveOutcome
AlternatorClient::update_time_to_live(const Aws::DynamoDB::Model::UpdateTimeToLiveRequest& request) const {
    return client_->UpdateTimeToLive(request);
}

} // namespace scylladb::alternator
