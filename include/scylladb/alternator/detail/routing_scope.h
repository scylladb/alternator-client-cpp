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
#include <utility>

namespace scylladb::alternator::detail {

class RoutingScope {
public:
    virtual ~RoutingScope() = default;

    [[nodiscard]] virtual std::string Name() const = 0;
    [[nodiscard]] virtual std::string to_string() const = 0;
    [[nodiscard]] virtual std::string LocalNodesQuery() const = 0;
    [[nodiscard]] virtual std::shared_ptr<const RoutingScope> Fallback() const = 0;
    [[nodiscard]] virtual bool IsCluster() const { return false; }
};

using RoutingScopePtr = std::shared_ptr<const RoutingScope>;

class ClusterScope final : public RoutingScope {
public:
    explicit ClusterScope(RoutingScopePtr fallback = nullptr) : fallback_(std::move(fallback)) {}
    [[nodiscard]] std::string Name() const override;
    [[nodiscard]] std::string to_string() const override;
    [[nodiscard]] std::string LocalNodesQuery() const override;
    [[nodiscard]] RoutingScopePtr Fallback() const override;
    [[nodiscard]] bool IsCluster() const override;
private:
    RoutingScopePtr fallback_;
};

class DatacenterScope final : public RoutingScope {
public:
    DatacenterScope(std::string datacenter, RoutingScopePtr fallback);

    [[nodiscard]] std::string Name() const override;
    [[nodiscard]] std::string to_string() const override;
    [[nodiscard]] std::string LocalNodesQuery() const override;
    [[nodiscard]] RoutingScopePtr Fallback() const override;
    [[nodiscard]] const std::string& Datacenter() const;

private:
    std::string datacenter_;
    RoutingScopePtr fallback_;
};

class RackScope final : public RoutingScope {
public:
    RackScope(std::string datacenter, std::string rack, RoutingScopePtr fallback);

    [[nodiscard]] std::string Name() const override;
    [[nodiscard]] std::string to_string() const override;
    [[nodiscard]] std::string LocalNodesQuery() const override;
    [[nodiscard]] RoutingScopePtr Fallback() const override;
    [[nodiscard]] const std::string& Datacenter() const;
    [[nodiscard]] const std::string& Rack() const;

private:
    std::string datacenter_;
    std::string rack_;
    RoutingScopePtr fallback_;
};

RoutingScopePtr NewClusterScope();
RoutingScopePtr NewDCScope(std::string datacenter, RoutingScopePtr fallback = nullptr);
RoutingScopePtr NewRackScope(std::string datacenter, std::string rack, RoutingScopePtr fallback = nullptr);

} // namespace scylladb::alternator::detail
