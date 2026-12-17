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

#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace scylladb::alternator {

namespace detail {
class RoutingScope;
using RoutingScopePtr = std::shared_ptr<const RoutingScope>;
struct ConfigAccess;
} // namespace detail

// A routing preference and its ordered, explicit fallbacks. Values can be reused
// across configurations without sharing mutable routing state.
class RoutingScope {
public:
    // Every node of the cluster. Takes no fallback: it already covers every node.
    static RoutingScope from_cluster();
    // Nodes of one datacenter. Rejects an empty name.
    static RoutingScope from_datacenter(std::string dc);
    // Nodes of one rack. Rejects an empty datacenter or rack name.
    static RoutingScope from_rack(std::string dc, std::string rack);
    // This scope followed by fallback and its own fallbacks, used when this
    // scope has no live node. Rejects a fallback after from_cluster().
    [[nodiscard]] RoutingScope with_fallback(const RoutingScope& fallback) const;

    // Empty for from_cluster().
    [[nodiscard]] const std::string& datacenter() const { return scopes_.front().first; }
    // Empty for from_cluster() and from_datacenter().
    [[nodiscard]] const std::string& rack() const { return scopes_.front().second; }
    // The next scope in the chain; unset for the last one.
    [[nodiscard]] std::optional<RoutingScope> fallback() const;

    bool operator==(const RoutingScope& other) const { return scopes_ == other.scopes_; }
    bool operator!=(const RoutingScope& other) const { return !(*this == other); }

private:
    friend struct detail::ConfigAccess;
    RoutingScope() = default;
    RoutingScope(std::string dc, std::string rack);
    [[nodiscard]] detail::RoutingScopePtr internal() const;
    // Inverse of internal() for the built-in cluster, datacenter and rack scopes.
    [[nodiscard]] static RoutingScope from_internal(const detail::RoutingScopePtr& scope);
    // (datacenter, rack) for each scope in the chain, never empty; an empty
    // datacenter is the cluster scope and can only be last.
    std::vector<std::pair<std::string, std::string>> scopes_;
};

// Writes the scope and its fallbacks, such as
// "Rack(dc=dc1, rack=r1) -> Datacenter(dc=dc1) -> Cluster()".
std::ostream& operator<<(std::ostream& out, const RoutingScope& scope);

} // namespace scylladb::alternator
