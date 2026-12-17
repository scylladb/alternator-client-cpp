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

#include <scylladb/alternator/config_error.h>

namespace scylladb::alternator::detail {

// Collects every rejected setting of one build() so they are reported
// together. Not part of the stable API.
class ConfigIssues {
public:
    void add(ConfigError::Code code, std::string field, std::string message) {
        issues_.push_back(ConfigError::Issue{std::move(field), code, std::move(message)});
    }
    [[nodiscard]] bool empty() const { return issues_.empty(); }
    // Throws a ConfigError holding every issue added, if there is any.
    void throw_if_any() const {
        if (!issues_.empty()) {
            throw ConfigError(issues_);
        }
    }

private:
    std::vector<ConfigError::Issue> issues_;
};

} // namespace scylladb::alternator::detail
