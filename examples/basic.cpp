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

#include <iostream>
#include <aws/core/Aws.h>
#include <scylladb/alternator/alternator_client.h>

int main() {
    using namespace scylladb::alternator;
    auto options = AlternatorClient::sdk_options();
    Aws::InitAPI(options);
    int status = 0;
    {
        const auto config = AlternatorConfig::builder().seed_hosts({"127.0.0.1"}).port(8080).build();
        const auto client = AlternatorClient::from_conf(config);
        const auto result = client.list_tables();
        if (result.IsSuccess()) {
            for (const auto& table : result.GetResult().GetTableNames()) {
                std::cout << table << '\n';
            }
        } else {
            std::cerr << result.GetError().GetMessage() << '\n';
            status = 1;
        }
    }
    Aws::ShutdownAPI(options);
    return status;
}
