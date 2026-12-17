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

#include <scylladb/alternator/detail/config.h>
#include <scylladb/alternator/http_client.h>

namespace scylladb::alternator::detail {

// Builds CurlHttpClient from settings that were not built by
// AlternatorBuilder. Not part of the stable API.
struct HttpClientAccess {
    static CurlHttpClient NewCurl(Config config);
    static std::shared_ptr<HttpClient> NewDefault(const Config& config);
};

inline CurlHttpClient NewCurlHttpClient(Config config) {
    return HttpClientAccess::NewCurl(std::move(config));
}

inline std::shared_ptr<HttpClient> make_default_http_client(const Config& config) {
    return HttpClientAccess::NewDefault(config);
}

} // namespace scylladb::alternator::detail
