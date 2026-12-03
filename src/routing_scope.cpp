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

#include <scylladb/alternator/routing_scope.h>

#include <sstream>
#include <utility>

namespace scylladb::alternator::detail {

std::string ClusterScope::Name() const {
    return "Cluster";
}

std::string ClusterScope::ToString() const {
    return "Cluster()";
}

std::string ClusterScope::LocalNodesQuery() const {
    return {};
}

RoutingScopePtr ClusterScope::Fallback() const {
    return fallback_;
}

bool ClusterScope::IsCluster() const {
    return true;
}

DatacenterScope::DatacenterScope(std::string datacenter, RoutingScopePtr fallback)
    : datacenter_(std::move(datacenter)), fallback_(std::move(fallback)) {}

std::string DatacenterScope::Name() const {
    return "Datacenter";
}

std::string DatacenterScope::ToString() const {
    return "Datacenter(dc=" + datacenter_ + ")";
}

std::string DatacenterScope::LocalNodesQuery() const {
    return "dc=" + datacenter_;
}

RoutingScopePtr DatacenterScope::Fallback() const {
    return fallback_;
}

RackScope::RackScope(std::string datacenter, std::string rack, RoutingScopePtr fallback)
    : datacenter_(std::move(datacenter)), rack_(std::move(rack)), fallback_(std::move(fallback)) {}

std::string RackScope::Name() const {
    return "Rack";
}

std::string RackScope::ToString() const {
    return "Rack(dc=" + datacenter_ + ", rack=" + rack_ + ")";
}

std::string RackScope::LocalNodesQuery() const {
    return "dc=" + datacenter_ + "&rack=" + rack_;
}

RoutingScopePtr RackScope::Fallback() const {
    return fallback_;
}

const std::string& RackScope::Datacenter() const {
    return datacenter_;
}

RoutingScopePtr NewClusterScope() {
    return std::make_shared<ClusterScope>();
}

RoutingScopePtr NewDCScope(std::string datacenter, RoutingScopePtr fallback) {
    return std::make_shared<DatacenterScope>(std::move(datacenter), std::move(fallback));
}

RoutingScopePtr NewRackScope(std::string datacenter, std::string rack, RoutingScopePtr fallback) {
    return std::make_shared<RackScope>(std::move(datacenter), std::move(rack), std::move(fallback));
}

} // namespace scylladb::alternator::detail

namespace scylladb::alternator {

RoutingScope::RoutingScope(std::string dc, std::string rack) : scopes_{{std::move(dc), std::move(rack)}} {}

RoutingScope RoutingScope::from_cluster() {
    return RoutingScope({}, {});
}

RoutingScope RoutingScope::from_datacenter(std::string dc) {
    return RoutingScope(std::move(dc), {});
}

RoutingScope RoutingScope::from_rack(std::string dc, std::string rack) {
    if (dc.empty()) {
        return from_cluster();
    }
    return RoutingScope(std::move(dc), std::move(rack));
}

RoutingScope RoutingScope::with_fallback(const RoutingScope& fallback) const {
    auto result = *this;
    result.scopes_.insert(result.scopes_.end(), fallback.scopes_.begin(), fallback.scopes_.end());
    return result;
}

detail::RoutingScopePtr RoutingScope::internal() const {
    detail::RoutingScopePtr result;
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        const auto& [dc, rack] = *it;
        if (dc.empty()) {
            result = std::make_shared<detail::ClusterScope>(std::move(result));
        } else if (rack.empty()) {
            result = detail::NewDCScope(dc, std::move(result));
        } else {
            result = detail::NewRackScope(dc, rack, std::move(result));
        }
    }
    return result;
}

} // namespace scylladb::alternator
