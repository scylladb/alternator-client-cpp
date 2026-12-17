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
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <scylladb/alternator/detail/config_issues.h>
#include <scylladb/alternator/key_route_affinity_config.h>

namespace scylladb::alternator::detail {

// Storage behind KeyRouteAffinityConfig. Not part of the stable API.
struct KeyRouteAffinityConfig {
    // Unset when affinity is disabled.
    std::optional<KeyRouteAffinityType> type;
    std::map<std::string, std::string> partition_keys;
    std::uint32_t partition_key_discovery_attempts = 3;
    std::chrono::milliseconds partition_key_discovery_initial_backoff{100};
};

bool operator==(const KeyRouteAffinityConfig& lhs, const KeyRouteAffinityConfig& rhs);

// Storage behind KeyRouteAffinityConfigBuilder.
struct KeyRouteAffinityBuilderSettings {
    // partition_keys stays empty: build() fills it from the list below.
    KeyRouteAffinityConfig config = [] {
        KeyRouteAffinityConfig result;
        result.type = KeyRouteAffinityType::Rmw;
        return result;
    }();
    // Every partition_key() call in order; build() checks and merges them.
    std::vector<std::pair<std::string, std::string>> partition_keys;
};

// Adds an issue for empty table or key names, a zero attempt
// count or a negative backoff.
void ValidateKeyRouteAffinityConfig(const KeyRouteAffinityConfig& config, ConfigIssues& issues);

} // namespace scylladb::alternator::detail
