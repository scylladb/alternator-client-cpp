# C++ Alternator client

This repository provides a C++ Alternator client for ScyllaDB deployments that expose the DynamoDB API across multiple nodes.

The core library discovers Alternator nodes through `/localnodes`, keeps a live node set, supports rack/datacenter routing scopes with fallbacks, tracks active/quarantined/down node state, and feeds query plans from one candidate list. Quarantine sampling is handled by the live-node source before a query plan is built. An optional AWS SDK for C++ adapter provides `AlternatorClient`, configured through the Rust-compatible `AlternatorConfig` builder.

## Build

```sh
make build
make test
```

The core target requires C++17. The default discovery HTTP client uses libcurl when CMake can find the libcurl development package; otherwise it falls back to a small POSIX plain-HTTP client. HTTPS discovery requires libcurl or a caller-provided `HttpClient`. Built-in gzip and deflate response decoding is available when CMake finds zlib; callers can provide a custom decoder for other content encodings or for builds without zlib. Tests use GoogleTest when it is installed. The AWS adapter target is built only when CMake can find `AWSSDK` with the `dynamodb` component. `make test-integration` requires the AWS adapter and its tests by configuring with `ALTERNATOR_CLIENT_CPP_REQUIRE_AWS=ON`.

## Source releases

Stable releases are available on [GitHub Releases](https://github.com/scylladb/alternator-client-cpp/releases).
Download `alternator-client-cpp-X.Y.Z.tar.gz` or `.zip`, their detached `.asc`
signatures, and `SHA256SUMS` with its signature from the published release.
Actions candidate and dry-run artifacts are unsigned rehearsal material. Use assets from a
published release for production; a valid signature alone does not establish publication. Both archives extract into
`alternator-client-cpp-X.Y.Z/` and include source, build files and licenses.
Verify the public certificate fingerprint from a trusted reviewed revision using
[the signing guide](scripts/release/SIGNING.md#signing-certificate-and-isolation), then:

```sh
(
set -eu
GNUPGHOME=$(mktemp -d)
export GNUPGHOME
trap 'rm -rf "$GNUPGHOME"' EXIT
trap 'exit 1' HUP INT TERM
gpg --batch --import /path/to/reviewed/publisher.asc
for asset in SHA256SUMS alternator-client-cpp-X.Y.Z.tar.gz alternator-client-cpp-X.Y.Z.zip; do
    gpg --batch --no-auto-key-retrieve --no-auto-key-import --auto-key-locate clear \
        --status-fd 1 --verify "$asset.asc" "$asset" > "$GNUPGHOME/status"
    awk '$1 == "[GNUPG:]" {
             if ($2 == "GOODSIG" && $3 == "BA5DD9E6771F70D5") good++
             if ($2 == "VALIDSIG" && $3 == "15F46DE2ED437CB62E4C6F4BBA5DD9E6771F70D5" &&
                 $12 == "04E63A9B9DC6BCE2BA182CBFB1F1949F8B9A0FC6") valid++
             if ($2 ~ /^(BADSIG|ERRSIG|EXPSIG|EXPKEYSIG|REVKEYSIG|KEYREVOKED|KEYEXPIRED|SIGEXPIRED|FAILURE|ERROR)$/) bad = 1
         }
         END { exit !(good == 1 && valid == 1 && !bad) }' "$GNUPGHOME/status"
done
sha256sum --check SHA256SUMS
tar -xzf alternator-client-cpp-X.Y.Z.tar.gz
cmake -S alternator-client-cpp-X.Y.Z -B build -DALTERNATOR_CLIENT_CPP_BUILD_TESTS=OFF
cmake --build build --parallel
cmake --install build --prefix /your/install/prefix
)
```

Download both archive formats when checking the complete checksum file. Consumers
use `find_package(scylladb-alternator-client-cpp CONFIG REQUIRED)` and link
`ScyllaDB::alternator_client_cpp`, or `ScyllaDB::alternator_client_cpp_aws` when the
DynamoDB AWS SDK was available at build time. Set `CMAKE_PREFIX_PATH` to the
installation prefix and AWS SDK prefix as needed. `VERSION` supplies the full
runtime/user-agent version; CMake package compatibility uses its numeric portion.
See [release operation and recovery](scripts/release/SIGNING.md) for the manual
Release and Release dry run workflows.

## Connecting to a cluster

The public API follows the Rust Alternator client: construct an immutable
`AlternatorConfig` with `AlternatorConfig::builder()`, then pass it to
`AlternatorClient::from_conf()`. Configuration and operation names use snake case.
Seed hosts belong to the configuration; supply hostnames or IP addresses without
a scheme, path, or port.

```cpp
#include <iostream>
#include <aws/core/Aws.h>
#include <scylladb/alternator/alternator_client.h>

int main() {
    using namespace scylladb::alternator;
    auto options = AlternatorClient::sdk_options();
    Aws::InitAPI(options);
    int status = 0;
    {
        auto config = AlternatorConfig::builder()
            .seed_hosts({"node1.example.com", "node2.example.com"})
            .scheme("http")
            .port(8080)
            .build();
        auto client = AlternatorClient::from_conf(config);
        auto result = client.list_tables();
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
```

AWS SDK for C++ requires process-wide initialization. Use `sdk_options()` for
that initialization so each Alternator client receives its own transport,
compression, header optimization, and retry routing settings. Unrelated AWS
clients keep their platform transport. Construct clients after `Aws::InitAPI()`
and destroy every client and its copies before `Aws::ShutdownAPI()`. Calling
`from_conf()` without this initialization throws `std::logic_error`.

The complete connection example is in [examples/basic.cpp](examples/basic.cpp).
When AWS SDK is available, CMake also builds `alternator_client_cpp_example`.

## Configuration

`AlternatorBuilder` supports both fluent setters and matching `set_*` methods.
`build()` validates settings and copies them into a configuration. Changing the
builder later leaves previously built configurations unchanged.
`build()` rejects invalid seed hosts, including URL user-info. `from_conf()` rejects empty seed lists. Invalid settings
throw `std::invalid_argument`.

```cpp
using namespace std::chrono_literals;

auto config = AlternatorConfig::builder()
    .seed_hosts({"node1.example.com", "node2.example.com"})
    .port(8043)
    .scheme("https")
    .region("eu-central-1")
    .active_interval(500ms)
    .idle_interval(30s)
    .discovery_timeout(2s)
    .ca_file("/etc/ssl/alternator-ca.pem")
    .max_connections(400)
    .build();
```

| Setting | Default | Purpose |
|---|---|---|
| `seed_hosts(...)` | Empty; required to construct a client | Initial discovery addresses |
| `scheme(...)` | `http` | Alternator HTTP or HTTPS |
| `port(...)` | `8080` | Alternator port |
| `region(...)` | `us-east-1` | SDK signing and diagnostic metadata |
| `active_interval(...)` | 1 second | Discovery refresh while requests are active |
| `idle_interval(...)` | 60 seconds | Discovery refresh while idle |
| `discovery_timeout(...)` | 1 second | Timeout for each discovery HTTP request |
| `routing_scope(...)` | Cluster | Preferred nodes and explicit fallbacks |
| `credentials_provider(...)` | None | SDK credentials provider for signed access |
| `optimize_headers(...)` | `true` | Remove unused headers; preserve signed headers |
| `request_compression(...)` | Disabled | Outgoing body compression |
| `response_compression(...)` | Disabled | Accepted response encodings |
| `key_route_affinity(...)` | Disabled | Stable coordinators for eligible writes |

Without libcurl, the discovery timeout bounds socket connection, send and receive
operations. System DNS resolution is synchronous and can exceed that timeout.

Region does not select nodes. Discovery and routing use the seeds, scheme, port,
and routing scope. Choose a region useful for SDK logs, traces, and signing.

Configurations contain declarative settings. Each `from_conf(config)` creates an
independent discovery task and node set. Copies of an existing `AlternatorClient`
share that client's state. The last copy stops its background tasks on destruction.

To retarget a client, copy its configuration into a builder and construct a new
client, using the same names as Rust:

```cpp
auto builder = client.config().to_builder();
builder.set_seed_hosts({"new-cluster.example.com"})
    .set_port(8080)
    .set_without_discovery(false);
auto retargeted = AlternatorClient::from_conf(builder.build());
```

`without_discovery()` sends all requests to the first seed host. It starts no
background discovery or node probes, and ignores additional seeds for routing.
Use it for a proxy or an external load balancer:

```cpp
auto config = AlternatorConfig::builder()
    .seed_hosts({"load-balancer.example.com"})
    .port(8080)
    .without_discovery()
    .build();
```

## Authentication

A client with no credentials provider sends unsigned requests and does not consult
the AWS environment, profiles, or instance metadata. `allow_no_auth()` makes this
choice explicit. A configured provider enables SDK request signing:

```cpp
#include <aws/core/auth/AWSCredentialsProvider.h>

auto provider = Aws::MakeShared<Aws::Auth::SimpleAWSCredentialsProvider>(
    "MyApp", "ACCESS_KEY_ID", "SECRET_ACCESS_KEY");
auto config = AlternatorConfig::builder()
    .seed_hosts({"node1.example.com"})
    .credentials_provider(provider)
    .require_auth()
    .build();
```

Alternator uses the CQL role name as the access key ID and the role's `salted_hash`
as the secret access key. `require_auth()` and `allow_no_auth()` are mutually
exclusive. This C++ API requires a client-wide provider with `require_auth()`;
AWS Rust's per-operation credential overrides are unavailable here. A configured
provider returning empty or partial credentials throws an exception instead of
silently sending an unsigned request.

Signed requests preserve their signed endpoint across SDK retries. Unsigned
requests can rotate endpoints for each attempt. The C++ transport hook runs after
signing, so signed request compression is rejected during client construction.
Response decoding and header optimization remain available with signing.

## Routing scope and discovery

Routing scope constructors and fallback ordering match Rust:

```cpp
auto scope = RoutingScope::from_rack("dc1", "rack1")
    .with_fallback(RoutingScope::from_datacenter("dc1"))
    .with_fallback(RoutingScope::from_cluster());
auto config = AlternatorConfig::builder()
    .seed_hosts({"dc1-node.example.com", "dc2-node.example.com"})
    .routing_scope(scope)
    .build();
```

Each `with_fallback()` appends to the chain and returns a new value. The original
scope remains unchanged. An empty datacenter selects cluster scope; an empty rack
selects datacenter scope. Fallbacks are explicit.

Cluster discovery queries bare `/localnodes` on configured seeds and learned peers
and merges the returned lists. Some ScyllaDB versions return only the contacted
node's datacenter, so supply a reachable seed from every intended datacenter.
A datacenter absent from seeds and learned peers cannot be discovered. Learned
peers allow discovery to continue when initial seeds fail.

Node health tracks active, quarantined, and down nodes. Connection failures mark
a node down immediately; configurable consecutive server failures can do the same.
Background probes move responsive down nodes into quarantine, and successful
application requests eventually promote them. Discovery success alone does not
promote quarantine. `node_health(...)` accepts `NodeHealthStoreConfig` for these
thresholds and intervals.

## Operations and key-route affinity

Operations have the same snake-case names as Rust and use AWS C++ request and
outcome types. For example:

```cpp
#include <aws/dynamodb/model/GetItemRequest.h>

Aws::DynamoDB::Model::GetItemRequest request;
request.SetTableName("orders");
Aws::DynamoDB::Model::AttributeValue id;
id.SetS("order-123");
request.AddKey("id", std::move(id));
auto result = client.get_item(request);
```

`put_item`, `update_item`, `delete_item`, and `batch_write_item` apply the configured
key-route affinity. Other operations route through the normal SDK endpoint
provider. AWS-only operations remain subject to Alternator server support.

```cpp
auto affinity = KeyRouteAffinityConfig::builder()
    .with_type(KeyRouteAffinityType::Rmw)
    .with_pk_info("orders", "id")
    .with_pk_info("users", "user_id")
    .build();
auto config = AlternatorConfig::builder()
    .seed_hosts({"node1.example.com", "node2.example.com"})
    .key_route_affinity(affinity)
    .build();
```

`KeyRouteAffinityType::None` disables affinity. `Rmw` selects read-before-write
operations; `AnyWrite` selects all supported writes. The shorthand
`.key_route_affinity(KeyRouteAffinityType::Rmw)` is also supported.

Missing partition-key names are discovered asynchronously with `DescribeTable`.
Until metadata arrives, operations use ordinary routing. Rack scopes widen to
those datacenters for eligible affinity writes, preserving explicit fallback
order. Batch writes vote for preferred coordinators using their usable keys.
Retry plans retain their captured candidate set across topology refreshes.

## Compression and headers

The compression configuration names follow Rust. Built-in gzip and deflate
require zlib at build time:

```cpp
auto config = AlternatorConfig::builder()
    .seed_hosts({"node1.example.com"})
    .request_compression(RequestCompression::enabled(
        CompressionAlgorithm::Gzip, CompressionLevel{}, 1024))
    .response_compression(ResponseCompression::enabled_many({
        ResponseCompressionAlgorithm::Gzip,
        ResponseCompressionAlgorithm::Deflate}))
    .optimize_headers(true)
    .build();
```

`RequestCompression::disabled()` and `ResponseCompression::disabled()` turn off
the corresponding feature. `ResponseCompression::enabled_all()` enables both
built-in response algorithms. `CompressionLevel::fast()`, `best()`, and `none()`
select zlib levels; `CompressionLevel{}` selects the zlib default.

For custom encodings, `request_compression(...)` also accepts a
`std::shared_ptr<HttpRequestCompressor>`, and `response_compression(...)` accepts a
vector of `std::shared_ptr<HttpContentEncodingDecoder>`. Each advertised response
encoding must have one decoder. This C++ implementation rejects response encodings
that were not configured. Configure only encodings supported by your deployment.

Header optimization keeps headers required by Alternator and every header named
by a request's SigV4 `SignedHeaders`. `optimize_headers(false)` retains the SDK's
normal headers. `user_agent(...)` sets the final client identification;
`without_user_agent()` removes that identification.

## C++ transport settings

Persistent SDK connections are enabled by default, bounded by
`max_connections(...)` (100). Discovery also reuses its libcurl connections;
`reuse_discovery_connections(false)` disables that reuse.

`retry_config(...)` accepts an AWS C++ `RetryStrategy`, and `timeout_config(...)`
accepts a duration for SDK request timeouts. `connect_timeout(...)` sets the
connection timeout. These use C++ transport types in place of Rust SDK types.

`verify_ssl(...)` and `ca_file(...)` configure TLS verification for both discovery
and SDK requests. `client_certificate_file(...)` and `client_private_key_file(...)`
configure discovery client certificates; the stock AWS C++ client has no matching
per-client certificate fields.

## Migrating the previous API

This is a breaking API change. `Config` and `aws::DynamoDBHelper` are replaced by
`AlternatorConfig`, `AlternatorBuilder`, and `AlternatorClient`. The implementation
helpers now live under `detail` and are not a supported application API.

| Previous API | Public API |
|---|---|
| Helper constructor's initial nodes | `.seed_hosts(...)` |
| `cfg.aws_region` | `.region(...)` |
| `cfg.nodes_list_update_period` | `.active_interval(...)` |
| `cfg.idle_nodes_list_update_period` | `.idle_interval(...)` |
| `cfg.credentials` | `.credentials_provider(...)` |
| `NewRackScope`, `NewDCScope`, `NewClusterScope` | `RoutingScope::from_rack`, `from_datacenter`, `from_cluster` |
| Nested fallback constructor arguments | `.with_fallback(...)` |
| `KeyRouteAffinityMode::ReadBeforeWrite` | `KeyRouteAffinityType::Rmw` |
| Mutable affinity fields | `KeyRouteAffinityConfig::builder().with_type(...).with_pk_info(...)` |
| `helper.NewDynamoDB()` | `AlternatorClient::from_conf(config)` |
| `helper.ApplyToSDKOptions(options)` | `AlternatorClient::sdk_options()` before SDK initialization |
| SDK `GetItem`, `PutItem`, etc. | Client `get_item`, `put_item`, etc. |

## Targets

- `alternator_client_cpp`: configuration and core discovery/routing code.
- `alternator_client_cpp_aws`: `AlternatorClient`, available when AWS SDK for C++ is found.
- `alternator_client_cpp_example`: connection example, built with the AWS adapter.
- `alternator_client_cpp_tests`: core tests when GoogleTest is found.
- `alternator_client_cpp_aws_tests`: adapter and public-client tests.

After installation, applications using `AlternatorClient` link the AWS adapter:

```cmake
find_package(scylladb-alternator-client-cpp CONFIG REQUIRED)
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE ScyllaDB::alternator_client_cpp_aws)
```

Core-only consumers can link `ScyllaDB::alternator_client_cpp` and use the same
public configuration for discovery without an AWS SDK dependency:

```cpp
#include <scylladb/alternator/live_nodes.h>

auto config = scylladb::alternator::AlternatorConfig::builder()
    .seed_hosts({"node1.example.com", "node2.example.com"})
    .port(8080)
    .build();
scylladb::alternator::AlternatorLiveNodes nodes(config);
nodes.UpdateLiveNodes();
auto target = nodes.NextNode();
```

Core discovery uses `discovery_timeout(...)` and the configured routing scope.
Use `Start()` and `Stop()` for background refreshes, or refresh manually as above.
