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
#include <string>
#include <vector>

#include <scylladb/alternator/detail/config.h>
#include <scylladb/alternator/live_nodes.h>

namespace scylladb::alternator::detail {

// Builds AlternatorLiveNodes from settings that were not built by
// AlternatorBuilder. Not part of the stable API.
struct LiveNodesAccess {
    static AlternatorLiveNodes New(std::vector<std::string> initial_nodes, Config config,
                                   std::shared_ptr<HttpClient> http_client);
    static std::shared_ptr<AlternatorLiveNodes> NewShared(std::vector<std::string> initial_nodes, Config config,
                                                          std::shared_ptr<HttpClient> http_client);
    static const Config& GetConfig(const AlternatorLiveNodes& nodes);
};

// Live nodes starting from initial_nodes rather than config.seed_hosts. Seed
// hosts, region and authentication are not checked, and zero discovery
// intervals turn background refreshes off.
inline AlternatorLiveNodes NewLiveNodes(std::vector<std::string> initial_nodes, Config config,
                                        std::shared_ptr<HttpClient> http_client = nullptr) {
    return LiveNodesAccess::New(std::move(initial_nodes), std::move(config), std::move(http_client));
}

inline std::shared_ptr<AlternatorLiveNodes> NewSharedLiveNodes(std::vector<std::string> initial_nodes, Config config,
                                                               std::shared_ptr<HttpClient> http_client = nullptr) {
    return LiveNodesAccess::NewShared(std::move(initial_nodes), std::move(config), std::move(http_client));
}

// The settings in effect, with discovery.timeout as the request timeout.
inline const Config& LiveNodesConfig(const AlternatorLiveNodes& nodes) {
    return LiveNodesAccess::GetConfig(nodes);
}

} // namespace scylladb::alternator::detail
