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

#include <memory>
#include <aws/core/Aws.h>
#include <aws/dynamodb/DynamoDBClient.h>
#include <scylladb/alternator/config.h>

namespace scylladb::alternator {
namespace detail {
class DynamoDBHelper;
}

// AWS C++ requires one process-wide SDK initialization. Use sdk_options() for
// that initialization, then build independent clients with from_conf().
class AlternatorClient {
public:
    static Aws::SDKOptions sdk_options();
    static AlternatorClient from_conf(AlternatorConfig config);
    [[nodiscard]] const AlternatorConfig& config() const { return config_; }

    Aws::DynamoDB::Model::BatchExecuteStatementOutcome
    batch_execute_statement(const Aws::DynamoDB::Model::BatchExecuteStatementRequest& request) const;
    Aws::DynamoDB::Model::BatchGetItemOutcome
    batch_get_item(const Aws::DynamoDB::Model::BatchGetItemRequest& request) const;
    Aws::DynamoDB::Model::BatchWriteItemOutcome
    batch_write_item(const Aws::DynamoDB::Model::BatchWriteItemRequest& request) const;
    Aws::DynamoDB::Model::CreateBackupOutcome
    create_backup(const Aws::DynamoDB::Model::CreateBackupRequest& request) const;
    Aws::DynamoDB::Model::CreateGlobalTableOutcome
    create_global_table(const Aws::DynamoDB::Model::CreateGlobalTableRequest& request) const;
    Aws::DynamoDB::Model::CreateTableOutcome
    create_table(const Aws::DynamoDB::Model::CreateTableRequest& request) const;
    Aws::DynamoDB::Model::DeleteBackupOutcome
    delete_backup(const Aws::DynamoDB::Model::DeleteBackupRequest& request) const;
    Aws::DynamoDB::Model::DeleteItemOutcome delete_item(const Aws::DynamoDB::Model::DeleteItemRequest& request) const;
    Aws::DynamoDB::Model::DeleteResourcePolicyOutcome
    delete_resource_policy(const Aws::DynamoDB::Model::DeleteResourcePolicyRequest& request) const;
    Aws::DynamoDB::Model::DeleteTableOutcome
    delete_table(const Aws::DynamoDB::Model::DeleteTableRequest& request) const;
    Aws::DynamoDB::Model::DescribeBackupOutcome
    describe_backup(const Aws::DynamoDB::Model::DescribeBackupRequest& request) const;
    Aws::DynamoDB::Model::DescribeContinuousBackupsOutcome
    describe_continuous_backups(const Aws::DynamoDB::Model::DescribeContinuousBackupsRequest& request) const;
    Aws::DynamoDB::Model::DescribeContributorInsightsOutcome
    describe_contributor_insights(const Aws::DynamoDB::Model::DescribeContributorInsightsRequest& request) const;
    Aws::DynamoDB::Model::DescribeEndpointsOutcome
    describe_endpoints(const Aws::DynamoDB::Model::DescribeEndpointsRequest& request) const;
    Aws::DynamoDB::Model::DescribeEndpointsOutcome describe_endpoints() const;
    Aws::DynamoDB::Model::DescribeExportOutcome
    describe_export(const Aws::DynamoDB::Model::DescribeExportRequest& request) const;
    Aws::DynamoDB::Model::DescribeGlobalTableOutcome
    describe_global_table(const Aws::DynamoDB::Model::DescribeGlobalTableRequest& request) const;
    Aws::DynamoDB::Model::DescribeGlobalTableSettingsOutcome
    describe_global_table_settings(const Aws::DynamoDB::Model::DescribeGlobalTableSettingsRequest& request) const;
    Aws::DynamoDB::Model::DescribeImportOutcome
    describe_import(const Aws::DynamoDB::Model::DescribeImportRequest& request) const;
    Aws::DynamoDB::Model::DescribeKinesisStreamingDestinationOutcome describe_kinesis_streaming_destination(
        const Aws::DynamoDB::Model::DescribeKinesisStreamingDestinationRequest& request) const;
    Aws::DynamoDB::Model::DescribeLimitsOutcome
    describe_limits(const Aws::DynamoDB::Model::DescribeLimitsRequest& request) const;
    Aws::DynamoDB::Model::DescribeLimitsOutcome describe_limits() const;
    Aws::DynamoDB::Model::DescribeTableOutcome
    describe_table(const Aws::DynamoDB::Model::DescribeTableRequest& request) const;
    Aws::DynamoDB::Model::DescribeTableReplicaAutoScalingOutcome describe_table_replica_auto_scaling(
        const Aws::DynamoDB::Model::DescribeTableReplicaAutoScalingRequest& request) const;
    Aws::DynamoDB::Model::DescribeTimeToLiveOutcome
    describe_time_to_live(const Aws::DynamoDB::Model::DescribeTimeToLiveRequest& request) const;
    Aws::DynamoDB::Model::DisableKinesisStreamingDestinationOutcome disable_kinesis_streaming_destination(
        const Aws::DynamoDB::Model::DisableKinesisStreamingDestinationRequest& request) const;
    Aws::DynamoDB::Model::EnableKinesisStreamingDestinationOutcome enable_kinesis_streaming_destination(
        const Aws::DynamoDB::Model::EnableKinesisStreamingDestinationRequest& request) const;
    Aws::DynamoDB::Model::ExecuteStatementOutcome
    execute_statement(const Aws::DynamoDB::Model::ExecuteStatementRequest& request) const;
    Aws::DynamoDB::Model::ExecuteTransactionOutcome
    execute_transaction(const Aws::DynamoDB::Model::ExecuteTransactionRequest& request) const;
    Aws::DynamoDB::Model::ExportTableToPointInTimeOutcome
    export_table_to_point_in_time(const Aws::DynamoDB::Model::ExportTableToPointInTimeRequest& request) const;
    Aws::DynamoDB::Model::GetItemOutcome get_item(const Aws::DynamoDB::Model::GetItemRequest& request) const;
    Aws::DynamoDB::Model::GetResourcePolicyOutcome
    get_resource_policy(const Aws::DynamoDB::Model::GetResourcePolicyRequest& request) const;
    Aws::DynamoDB::Model::ImportTableOutcome
    import_table(const Aws::DynamoDB::Model::ImportTableRequest& request) const;
    Aws::DynamoDB::Model::ListBackupsOutcome
    list_backups(const Aws::DynamoDB::Model::ListBackupsRequest& request) const;
    Aws::DynamoDB::Model::ListContributorInsightsOutcome
    list_contributor_insights(const Aws::DynamoDB::Model::ListContributorInsightsRequest& request) const;
    Aws::DynamoDB::Model::ListExportsOutcome
    list_exports(const Aws::DynamoDB::Model::ListExportsRequest& request) const;
    Aws::DynamoDB::Model::ListGlobalTablesOutcome
    list_global_tables(const Aws::DynamoDB::Model::ListGlobalTablesRequest& request) const;
    Aws::DynamoDB::Model::ListImportsOutcome
    list_imports(const Aws::DynamoDB::Model::ListImportsRequest& request) const;
    Aws::DynamoDB::Model::ListTablesOutcome list_tables(const Aws::DynamoDB::Model::ListTablesRequest& request) const;
    Aws::DynamoDB::Model::ListTablesOutcome list_tables() const;
    Aws::DynamoDB::Model::ListTagsOfResourceOutcome
    list_tags_of_resource(const Aws::DynamoDB::Model::ListTagsOfResourceRequest& request) const;
    Aws::DynamoDB::Model::PutItemOutcome put_item(const Aws::DynamoDB::Model::PutItemRequest& request) const;
    Aws::DynamoDB::Model::PutResourcePolicyOutcome
    put_resource_policy(const Aws::DynamoDB::Model::PutResourcePolicyRequest& request) const;
    Aws::DynamoDB::Model::QueryOutcome query(const Aws::DynamoDB::Model::QueryRequest& request) const;
    Aws::DynamoDB::Model::RestoreTableFromBackupOutcome
    restore_table_from_backup(const Aws::DynamoDB::Model::RestoreTableFromBackupRequest& request) const;
    Aws::DynamoDB::Model::RestoreTableToPointInTimeOutcome
    restore_table_to_point_in_time(const Aws::DynamoDB::Model::RestoreTableToPointInTimeRequest& request) const;
    Aws::DynamoDB::Model::ScanOutcome scan(const Aws::DynamoDB::Model::ScanRequest& request) const;
    Aws::DynamoDB::Model::TagResourceOutcome
    tag_resource(const Aws::DynamoDB::Model::TagResourceRequest& request) const;
    Aws::DynamoDB::Model::TransactGetItemsOutcome
    transact_get_items(const Aws::DynamoDB::Model::TransactGetItemsRequest& request) const;
    Aws::DynamoDB::Model::TransactWriteItemsOutcome
    transact_write_items(const Aws::DynamoDB::Model::TransactWriteItemsRequest& request) const;
    Aws::DynamoDB::Model::UntagResourceOutcome
    untag_resource(const Aws::DynamoDB::Model::UntagResourceRequest& request) const;
    Aws::DynamoDB::Model::UpdateContinuousBackupsOutcome
    update_continuous_backups(const Aws::DynamoDB::Model::UpdateContinuousBackupsRequest& request) const;
    Aws::DynamoDB::Model::UpdateContributorInsightsOutcome
    update_contributor_insights(const Aws::DynamoDB::Model::UpdateContributorInsightsRequest& request) const;
    Aws::DynamoDB::Model::UpdateGlobalTableOutcome
    update_global_table(const Aws::DynamoDB::Model::UpdateGlobalTableRequest& request) const;
    Aws::DynamoDB::Model::UpdateGlobalTableSettingsOutcome
    update_global_table_settings(const Aws::DynamoDB::Model::UpdateGlobalTableSettingsRequest& request) const;
    Aws::DynamoDB::Model::UpdateItemOutcome update_item(const Aws::DynamoDB::Model::UpdateItemRequest& request) const;
    Aws::DynamoDB::Model::UpdateKinesisStreamingDestinationOutcome update_kinesis_streaming_destination(
        const Aws::DynamoDB::Model::UpdateKinesisStreamingDestinationRequest& request) const;
    Aws::DynamoDB::Model::UpdateTableOutcome
    update_table(const Aws::DynamoDB::Model::UpdateTableRequest& request) const;
    Aws::DynamoDB::Model::UpdateTableReplicaAutoScalingOutcome
    update_table_replica_auto_scaling(const Aws::DynamoDB::Model::UpdateTableReplicaAutoScalingRequest& request) const;
    Aws::DynamoDB::Model::UpdateTimeToLiveOutcome
    update_time_to_live(const Aws::DynamoDB::Model::UpdateTimeToLiveRequest& request) const;

private:
    AlternatorClient(AlternatorConfig config, std::shared_ptr<detail::DynamoDBHelper> helper);
    AlternatorConfig config_;
    std::shared_ptr<detail::DynamoDBHelper> helper_;
    std::shared_ptr<Aws::DynamoDB::DynamoDBClient> client_;
};

} // namespace scylladb::alternator
