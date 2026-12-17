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

#include <scylladb/alternator/detail/config_issues.h>
#include <scylladb/alternator/discovery_config.h>

namespace scylladb::alternator::detail {

// Storage behind DiscoveryConfig. Not part of the stable API.
struct DiscoveryConfig {
    bool disabled = false;
    // Refresh period while requests are being sent. Zero or negative turns the
    // background refresh off; only AlternatorLiveNodes accepts that.
    std::chrono::milliseconds active_interval{std::chrono::seconds(1)};
    // Refresh period once no request was sent for this long.
    std::chrono::milliseconds idle_interval{std::chrono::minutes(1)};
    // Timeout for each /localnodes request and partition key lookup.
    std::chrono::milliseconds timeout{1000};
    bool reuse_connections = true;
};

bool operator==(const DiscoveryConfig& lhs, const DiscoveryConfig& rhs);

// Adds an issue unless the intervals and the timeout are positive and
// idle_interval is not shorter than active_interval.
void ValidateDiscoveryConfig(const DiscoveryConfig& config, ConfigIssues& issues);

} // namespace scylladb::alternator::detail
