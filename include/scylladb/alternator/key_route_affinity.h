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
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <utility>

#include <scylladb/alternator/attribute_value.h>
#include <scylladb/alternator/key_route_affinity_config.h>
#include <scylladb/alternator/query_plan.h>

namespace scylladb::alternator {

class PartitionKeyMetadata {
public:
    PartitionKeyMetadata() = default;
    explicit PartitionKeyMetadata(std::map<std::string, std::string> partition_key_by_table);

    void set_partition_key_name(const std::string& table_name, std::string partition_key_name);
    [[nodiscard]] std::string partition_key_name(const std::string& table_name) const;
    [[nodiscard]] std::map<std::string, std::string> snapshot() const;

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::string> partition_key_by_table_;
};

struct AttributeValue {
    static AttributeValue from_string(std::string value);
    static AttributeValue from_number(std::string value);
    static AttributeValue from_binary(std::vector<std::uint8_t> value);

    [[nodiscard]] std::int64_t hash() const;

    AttributeValueType type = AttributeValueType::String;
    std::string text;
    std::vector<std::uint8_t> binary;
};

using AttributeMap = std::map<std::string, AttributeValue>;

enum class WriteOperationKind {
    PutItem,
    UpdateItem,
    DeleteItem,
};

enum class ReturnValues {
    NotSet,
    None,
    AllOld,
    UpdatedOld,
    AllNew,
    UpdatedNew,
};

enum class AttributeAction {
    Put,
    Add,
    Delete,
};

struct AttributeUpdate {
    AttributeAction action = AttributeAction::Put;
    bool has_value = false;
};

struct WriteOperationOptions {
    bool has_update_expression = false;
    bool has_condition_expression = false;
    bool has_expected = false;
    ReturnValues return_values = ReturnValues::NotSet;
    std::vector<AttributeUpdate> attribute_updates;
};

struct BatchWriteOperation {
    static BatchWriteOperation put_item(std::string table_name, AttributeMap item);
    static BatchWriteOperation delete_item(std::string table_name, AttributeMap key);

    std::string table_name;
    AttributeMap values;
};

[[nodiscard]] bool does_write_need_read_before_write(WriteOperationKind kind, const WriteOperationOptions& options);
// An unset mode (affinity disabled) never uses affinity.
[[nodiscard]] bool should_use_key_route_affinity(std::optional<KeyRouteAffinityType> mode, WriteOperationKind kind,
                                             const WriteOperationOptions& options);

[[nodiscard]] std::int64_t hash_partition_key(const AttributeMap& values, const std::string& table_name,
                                            const PartitionKeyMetadata& metadata);
[[nodiscard]] QueryPlan query_plan_for_partition_key(const NodesSource& nodes, const AttributeMap& values,
                                                 const std::string& table_name, const PartitionKeyMetadata& metadata);

[[nodiscard]] std::vector<Url> select_batch_write_preferred_nodes(const NodesSource& nodes,
                                                              const std::vector<BatchWriteOperation>& operations,
                                                              const PartitionKeyMetadata& metadata);
[[nodiscard]] QueryPlan query_plan_for_batch_write(const NodesSource& nodes,
                                               const std::vector<BatchWriteOperation>& operations,
                                               const PartitionKeyMetadata& metadata);

} // namespace scylladb::alternator
