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
#include <vector>

#include <scylladb/alternator/config_error.h>

namespace scylladb::alternator {

namespace detail {
struct ConfigAccess;
struct HeaderOptimizationSettings;
} // namespace detail

struct HeaderOptimizationContext {
    bool credentials_configured = false;
    bool user_agent_configured = false;
};

// Chooses the request headers sent to Alternator. Headers covered by a
// request's SigV4 signature are always kept. Implementations must be safe to
// call from several threads at once.
class HeaderOptimizationPolicy {
public:
    virtual ~HeaderOptimizationPolicy() = default;

    [[nodiscard]] virtual std::vector<std::string> allowed_headers(const HeaderOptimizationContext& context) const = 0;
};

// Which request headers are sent; cheap to copy.
class HeaderOptimization {
public:
    // Which factory made the value.
    enum class Kind { Enabled, Disabled, Allowlist, Custom };

    // Sends only the headers Alternator uses, plus Authorization and
    // X-Amz-Date for signed requests and User-Agent when one is configured.
    static HeaderOptimization enabled();
    // Sends every header the AWS SDK sets.
    static HeaderOptimization disabled();
    // Sends only the named headers. Rejects a name that is not an HTTP token
    // and a list without Host, X-Amz-Target and Content-Length, which every
    // DynamoDB request needs.
    static HeaderOptimization allowlist(std::vector<std::string> headers);
    // A caller-supplied policy. Rejects a null policy; use disabled() to send
    // every header. AlternatorBuilder::build() rejects a policy that drops a
    // header the configuration needs.
    static HeaderOptimization custom(std::shared_ptr<const HeaderOptimizationPolicy> policy);

    [[nodiscard]] Kind kind() const;
    [[nodiscard]] bool is_enabled() const { return kind() != Kind::Disabled; }
    // The headers given to allowlist(); unset for any other kind.
    [[nodiscard]] std::optional<std::vector<std::string>> allowlist() const;
    // The policy given to custom(); null for any other kind.
    [[nodiscard]] const std::shared_ptr<const HeaderOptimizationPolicy>& custom_policy() const;

    // Allowlists compare by their header names, custom policies by identity.
    friend bool operator==(const HeaderOptimization& lhs, const HeaderOptimization& rhs);
    friend bool operator!=(const HeaderOptimization& lhs, const HeaderOptimization& rhs) { return !(lhs == rhs); }

private:
    friend struct detail::ConfigAccess;
    explicit HeaderOptimization(std::shared_ptr<const detail::HeaderOptimizationSettings> settings);
    std::shared_ptr<const detail::HeaderOptimizationSettings> settings_;
};

// Writes "disabled", "enabled", "allowlist[Host, ...]" or "custom".
std::ostream& operator<<(std::ostream& out, const HeaderOptimization& optimization);

} // namespace scylladb::alternator
