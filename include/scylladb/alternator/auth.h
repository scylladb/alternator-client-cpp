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
#include <string>

#include <scylladb/alternator/config_error.h>

namespace scylladb::alternator {

namespace detail {
struct AuthSettings;
} // namespace detail

// How requests are authenticated; cheap to copy, and copies share one copy of
// the credentials.
//
// Signed requests use fixed credentials: there is no credentials provider, and
// the client never refreshes or rotates them. To change credentials, for
// example before a session token expires, build a new configuration with
// config.to_builder().auth(...) and a new AlternatorClient from it, then move
// traffic to it; clients already built keep the old credentials.
//
// Credentials are ordinary strings, not wiped when released: the AWS SDK keeps
// its own copies in every DynamoDB client it builds.
class Auth {
public:
    // Unsigned (anonymous) requests.
    static Auth none();
    // SigV4-signed requests with fixed credentials. Rejects an empty access key
    // ID or secret access key and control characters in any of the three; the
    // session token is optional.
    static Auth static_credentials(std::string access_key_id, std::string secret_access_key,
                                   std::string session_token = {});

    [[nodiscard]] bool is_signed() const;
    // Empty for none().
    [[nodiscard]] const std::string& access_key_id() const;
    [[nodiscard]] const std::string& secret_access_key() const;
    [[nodiscard]] const std::string& session_token() const;

    friend bool operator==(const Auth& lhs, const Auth& rhs);
    friend bool operator!=(const Auth& lhs, const Auth& rhs) { return !(lhs == rhs); }

private:
    explicit Auth(std::shared_ptr<const detail::AuthSettings> settings);
    std::shared_ptr<const detail::AuthSettings> settings_;
};

// Writes "none" or "static_credentials{access_key_id=...}"; never the secret
// access key or the session token.
std::ostream& operator<<(std::ostream& out, const Auth& auth);

} // namespace scylladb::alternator
