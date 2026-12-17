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

#include <functional>
#include <iosfwd>
#include <memory>
#include <utility>

#include <scylladb/alternator/config_error.h>

namespace Aws::Client {
class RetryStrategy;
}

namespace scylladb::alternator {

namespace detail {
struct ConfigAccess;
} // namespace detail

// The AWS SDK retry strategy each AlternatorClient uses.
class RetryPolicy {
public:
    using Factory = std::function<std::shared_ptr<Aws::Client::RetryStrategy>()>;

    // Which factory made the policy.
    enum class Kind { SdkDefault, PerClient, Shared };

    // The AWS SDK's default strategy, a new one for every client.
    static RetryPolicy sdk_default() { return RetryPolicy(Kind::SdkDefault, nullptr); }
    // Calls factory once per AlternatorClient::from_conf(), so clients do not
    // share retry state such as a retry quota. Rejects an empty factory; a
    // factory returning null selects the SDK default for that client.
    static RetryPolicy per_client(Factory factory);
    // Every client built from the configuration uses this strategy and shares
    // its state. Rejects a null strategy; use sdk_default() for the default.
    static RetryPolicy shared(std::shared_ptr<Aws::Client::RetryStrategy> strategy);

    [[nodiscard]] Kind kind() const { return kind_; }
    [[nodiscard]] bool is_sdk_default() const { return kind_ == Kind::SdkDefault; }

    // Policies compare by identity.
    friend bool operator==(const RetryPolicy& lhs, const RetryPolicy& rhs) { return lhs.factory_ == rhs.factory_; }
    friend bool operator!=(const RetryPolicy& lhs, const RetryPolicy& rhs) { return !(lhs == rhs); }

private:
    friend struct detail::ConfigAccess;
    RetryPolicy(Kind kind, std::shared_ptr<const Factory> factory) : kind_(kind), factory_(std::move(factory)) {}
    // The strategy for a new client; null for the SDK default.
    [[nodiscard]] std::shared_ptr<Aws::Client::RetryStrategy> new_strategy() const {
        return factory_ ? (*factory_)() : nullptr;
    }
    Kind kind_;
    std::shared_ptr<const Factory> factory_;
};

// Writes "sdk_default", "per_client" or "shared".
std::ostream& operator<<(std::ostream& out, RetryPolicy::Kind kind);

} // namespace scylladb::alternator
