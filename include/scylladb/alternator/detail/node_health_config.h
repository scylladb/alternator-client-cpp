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
#include <optional>

#include <scylladb/alternator/detail/config_issues.h>
#include <scylladb/alternator/node_health_config.h>

namespace scylladb::alternator::detail {

// Storage behind NodeHealthConfig. Not part of the stable API.
struct NodeHealthConfig {
    // Number of consecutive HTTP 5xx observations required to mark a node down.
    std::uint32_t consecutive_server_error_threshold = 3;
    // Number of consecutive non-5xx observations required to promote a quarantined node to active.
    std::uint32_t quarantine_success_threshold = 3;
    // Background period for probing down nodes with GET /localnodes. Unset
    // disables background probing.
    std::optional<std::chrono::milliseconds> down_node_probe_period{std::chrono::seconds(30)};
    // Include a quarantined node in normal routing once every N routing attempts. 1 means every attempt.
    std::uint32_t quarantine_traffic_interval = 10;
    bool disabled = false;
};

bool operator==(const NodeHealthConfig& lhs, const NodeHealthConfig& rhs);

// Adds an issue unless every threshold and interval is positive.
void ValidateNodeHealthConfig(const NodeHealthConfig& config, ConfigIssues& issues);

} // namespace scylladb::alternator::detail
