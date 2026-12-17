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
#include <scylladb/alternator/detail/config.h>

#include <ostream>
#include <scylladb/alternator/detail/routing_scope.h>

#include <sstream>
#include <stdexcept>
#include <utility>

namespace scylladb::alternator::detail {

std::string ClusterScope::Name() const {
    return "Cluster";
}

std::string ClusterScope::to_string() const {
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

std::string DatacenterScope::to_string() const {
    return "Datacenter(dc=" + datacenter_ + ")";
}

std::string DatacenterScope::LocalNodesQuery() const {
    return "dc=" + datacenter_;
}

RoutingScopePtr DatacenterScope::Fallback() const {
    return fallback_;
}

const std::string& DatacenterScope::Datacenter() const {
    return datacenter_;
}

RackScope::RackScope(std::string datacenter, std::string rack, RoutingScopePtr fallback)
    : datacenter_(std::move(datacenter)), rack_(std::move(rack)), fallback_(std::move(fallback)) {}

std::string RackScope::Name() const {
    return "Rack";
}

std::string RackScope::to_string() const {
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

const std::string& RackScope::Rack() const {
    return rack_;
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
    if (dc.empty()) {
        throw ConfigError(ConfigError::Code::Missing, "routing_scope",
                          "RoutingScope::from_datacenter requires a datacenter name");
    }
    return RoutingScope(std::move(dc), {});
}

RoutingScope RoutingScope::from_rack(std::string dc, std::string rack) {
    if (dc.empty() || rack.empty()) {
        throw ConfigError(ConfigError::Code::Missing, "routing_scope",
                          "RoutingScope::from_rack requires a datacenter and a rack name");
    }
    return RoutingScope(std::move(dc), std::move(rack));
}

RoutingScope RoutingScope::with_fallback(const RoutingScope& fallback) const {
    if (scopes_.back().first.empty()) {
        throw ConfigError(ConfigError::Code::Conflict, "routing_scope",
                          "the cluster scope covers every node and takes no fallback");
    }
    auto result = *this;
    result.scopes_.insert(result.scopes_.end(), fallback.scopes_.begin(), fallback.scopes_.end());
    return result;
}

std::optional<RoutingScope> RoutingScope::fallback() const {
    if (scopes_.size() < 2) {
        return std::nullopt;
    }
    RoutingScope result;
    result.scopes_.assign(scopes_.begin() + 1, scopes_.end());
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

RoutingScope RoutingScope::from_internal(const detail::RoutingScopePtr& scope) {
    RoutingScope result;
    for (auto current = scope; current; current = current->Fallback()) {
        if (current->IsCluster()) {
            result.scopes_.emplace_back();
        } else if (const auto* dc = dynamic_cast<const detail::DatacenterScope*>(current.get())) {
            result.scopes_.emplace_back(dc->Datacenter(), std::string());
        } else if (const auto* rack = dynamic_cast<const detail::RackScope*>(current.get())) {
            result.scopes_.emplace_back(rack->Datacenter(), rack->Rack());
        } else {
            throw std::logic_error("routing scope " + current->to_string() + " has no public representation");
        }
    }
    return result;
}

std::ostream& operator<<(std::ostream& out, const RoutingScope& scope) {
    const char* separator = "";
    for (auto current = detail::ConfigAccess::routing_scope(scope); current; current = current->Fallback()) {
        out << separator << current->to_string();
        separator = " -> ";
    }
    return out;
}

} // namespace scylladb::alternator
