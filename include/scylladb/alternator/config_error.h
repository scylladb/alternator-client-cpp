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
#include <stdexcept>
#include <string>
#include <vector>

namespace scylladb::alternator {

// Thrown for a rejected configuration value by the configuration factories and
// every build(). A factory reports the one value it was given; build() reports
// every rejected setting at once, in the order the setters are declared.
class ConfigError : public std::invalid_argument {
public:
    // Why a setting was rejected.
    enum class Code {
        // Required but empty or null, such as an empty seed list.
        Missing,
        // A number or duration outside its range, such as a zero port.
        OutOfRange,
        // Text with the wrong syntax, such as a seed host with a port.
        Malformed,
        // A value given twice, such as a seed host listed twice.
        Duplicate,
        // Valid alone but not together with another setting.
        Conflict,
        // Not supported by this client or the libcurl in use.
        Unsupported,
    };

    struct Issue {
        // The rejected setting as its AlternatorBuilder path, such as "port",
        // "discovery.idle_interval" or "tls.trust".
        std::string field;
        Code code;
        std::string message;
    };

    ConfigError(Code code, std::string field, const std::string& message)
        : ConfigError(std::vector<Issue>{Issue{std::move(field), code, message}}) {}
    // Requires at least one issue; what() joins their messages with "; ".
    explicit ConfigError(std::vector<Issue> issues);

    // The first issue's field and code.
    [[nodiscard]] const std::string& field() const noexcept { return issues_->front().field; }
    [[nodiscard]] Code code() const noexcept { return issues_->front().code; }
    [[nodiscard]] const std::vector<Issue>& issues() const noexcept { return *issues_; }

private:
    // Shared so that copying the exception cannot throw.
    std::shared_ptr<const std::vector<Issue>> issues_;
};

// Writes "missing", "out_of_range", "malformed", "duplicate", "conflict" or
// "unsupported".
std::ostream& operator<<(std::ostream& out, ConfigError::Code code);

} // namespace scylladb::alternator
