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

#include <string>
#include <utility>
#include <vector>

#include <scylladb/alternator/detail/routing_scope.h>

namespace scylladb::alternator {

class AlternatorBuilder;

// A routing preference and its ordered, explicit fallbacks. Values can be reused
// across configurations without sharing mutable routing state.
class RoutingScope {
public:
    static RoutingScope from_cluster();
    static RoutingScope from_datacenter(std::string dc);
    static RoutingScope from_rack(std::string dc, std::string rack);
    [[nodiscard]] RoutingScope with_fallback(const RoutingScope& fallback) const;
    bool operator==(const RoutingScope& other) const { return scopes_ == other.scopes_; }
    bool operator!=(const RoutingScope& other) const { return !(*this == other); }

private:
    friend class AlternatorBuilder;
    explicit RoutingScope(std::string dc, std::string rack);
    [[nodiscard]] detail::RoutingScopePtr internal() const;
    std::vector<std::pair<std::string, std::string>> scopes_;
};

} // namespace scylladb::alternator
