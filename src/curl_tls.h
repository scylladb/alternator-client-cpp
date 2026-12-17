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

#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL

#include <curl/curl.h>

namespace scylladb::alternator::detail {

struct Config;

// Applies the client certificate, private key and TLS session cache settings
// of config to a curl handle. config must outlive every transfer on it.
void ApplyClientTlsOptions(CURL* curl, const Config& config);

} // namespace scylladb::alternator::detail

#endif
