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
#include <scylladb/alternator/query_plan.h>

namespace scylladb::alternator {

enum class KeyRouteAffinityType {
    None,
    Rmw,
    AnyWrite,
};

namespace detail {
struct KeyRouteAffinityConfig {
    KeyRouteAffinityType mode = KeyRouteAffinityType::None;
    std::map<std::string, std::string> partition_key_by_table;
    std::uint32_t partition_key_discovery_attempts = 3;
    std::chrono::milliseconds partition_key_discovery_initial_backoff{100};
};

} // namespace detail

class KeyRouteAffinityConfigBuilder;
class AlternatorBuilder;
class AlternatorConfig;

class KeyRouteAffinityConfig {
public:
    KeyRouteAffinityConfig(KeyRouteAffinityType type = KeyRouteAffinityType::None) { settings_.mode = type; }
    static KeyRouteAffinityConfigBuilder builder();
    [[nodiscard]] KeyRouteAffinityType affinity_type() const { return settings_.mode; }
    [[nodiscard]] const std::map<std::string, std::string>& pk_info_per_table() const & {
        return settings_.partition_key_by_table;
    }
    [[nodiscard]] std::map<std::string, std::string> pk_info_per_table() && {
        return std::move(settings_.partition_key_by_table);
    }
    [[nodiscard]] std::map<std::string, std::string> pk_info_per_table() const && {
        return settings_.partition_key_by_table;
    }
    [[nodiscard]] bool is_enabled() const { return settings_.mode != KeyRouteAffinityType::None; }

private:
    friend class KeyRouteAffinityConfigBuilder;
    friend class AlternatorBuilder;
    friend class AlternatorConfig;
    explicit KeyRouteAffinityConfig(detail::KeyRouteAffinityConfig settings) : settings_(std::move(settings)) {}
    detail::KeyRouteAffinityConfig settings_;
};

class KeyRouteAffinityConfigBuilder {
public:
    KeyRouteAffinityConfigBuilder& with_type(KeyRouteAffinityType type) {
        config_.settings_.mode = type;
        return *this;
    }
    KeyRouteAffinityConfigBuilder& with_pk_info(std::string table, std::string key) {
        config_.settings_.partition_key_by_table[std::move(table)] = std::move(key);
        return *this;
    }
    [[nodiscard]] KeyRouteAffinityConfig build() const { return config_; }

private:
    KeyRouteAffinityConfig config_;
};

inline KeyRouteAffinityConfigBuilder KeyRouteAffinityConfig::builder() {
    return KeyRouteAffinityConfigBuilder();
}

class PartitionKeyMetadata {
public:
    PartitionKeyMetadata() = default;
    explicit PartitionKeyMetadata(std::map<std::string, std::string> partition_key_by_table);

    void SetPartitionKeyName(const std::string& table_name, std::string partition_key_name);
    [[nodiscard]] std::string GetPartitionKeyName(const std::string& table_name) const;
    [[nodiscard]] std::map<std::string, std::string> Snapshot() const;

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::string> partition_key_by_table_;
};

struct AttributeValue {
    static AttributeValue String(std::string value);
    static AttributeValue Number(std::string value);
    static AttributeValue Binary(std::vector<std::uint8_t> value);

    [[nodiscard]] std::int64_t Hash() const;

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
    static BatchWriteOperation Put(std::string table_name, AttributeMap item);
    static BatchWriteOperation Delete(std::string table_name, AttributeMap key);

    std::string table_name;
    AttributeMap values;
};

[[nodiscard]] bool DoesWriteNeedReadBeforeWrite(WriteOperationKind kind, const WriteOperationOptions& options);
[[nodiscard]] bool ShouldUseKeyRouteAffinity(KeyRouteAffinityType mode, WriteOperationKind kind,
                                             const WriteOperationOptions& options);

[[nodiscard]] std::int64_t HashPartitionKey(const AttributeMap& values, const std::string& table_name,
                                            const PartitionKeyMetadata& metadata);
[[nodiscard]] QueryPlan QueryPlanForPartitionKey(const NodesSource& nodes, const AttributeMap& values,
                                                 const std::string& table_name, const PartitionKeyMetadata& metadata);

[[nodiscard]] std::vector<Url> SelectBatchWritePreferredNodes(const NodesSource& nodes,
                                                              const std::vector<BatchWriteOperation>& operations,
                                                              const PartitionKeyMetadata& metadata);
[[nodiscard]] QueryPlan QueryPlanForBatchWrite(const NodesSource& nodes,
                                               const std::vector<BatchWriteOperation>& operations,
                                               const PartitionKeyMetadata& metadata);

} // namespace scylladb::alternator
