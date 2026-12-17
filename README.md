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
            .scheme(Scheme::Http)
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

`AlternatorBuilder` has one fluent setter per setting, and `AlternatorConfig` has a
getter with the same name. Related settings are grouped into value types, which
have no public constructors. A setting that can be turned off has `enabled()`,
`disabled()` and `is_enabled()`: `DiscoveryConfig`, `NodeHealthConfig`,
`KeyRouteAffinityConfig`, `TlsSessionCache`, `HeaderOptimization`,
`RequestCompression` and `ResponseCompression`. On a disabled value the other
getters return `std::nullopt` (or an empty collection, or `false` for
`reuse_connections()`), never a value that is not in effect. A value made by
one of several factories has a `kind()` naming the factory: `TlsTrust`,
`TlsClientIdentity`, `RetryPolicy`, `HeaderOptimization`, `RequestCompression`
and `ResponseCompression`. `custom_policy()`, `custom_compressor()` and
`custom_decoders()` return what was given to `custom(...)`, and nothing for the
built-in kinds, whose codecs stay internal.
`TlsConfig::defaults()` holds the TLS defaults, since the scheme turns TLS on
and off. Types with more than one setting have a `builder()`, and builders are
obtained from the static `builder()` of the type they build or from
`to_builder()` on a value, which starts from that value (from the defaults for
a disabled one). `custom(...)` factories and
`RetryPolicy::shared(...)` reject a null pointer; use `disabled()` or
`RetryPolicy::sdk_default()` instead. `build()` validates every setting and returns an immutable
configuration. Changing the builder later leaves previously built
configurations unchanged; copies of a builder are independent, and a
moved-from builder stays usable. Setters return the builder by reference, so
keep a chain in a variable with `auto b = AlternatorConfig::builder()...;`, which
copies it; `auto&` would refer to the destroyed temporary. Any configuration
that `build()` returns is accepted by `from_conf()`.

Streaming a configuration or any of its value types with `operator<<` writes
every setting on one line for logs. The secret access key, session token and
PEM text are never written; retry policies and custom compressors, decoders and
header policies show only their kind. Configurations and their value types
compare with `==` by value: built-in compression and header allowlists compare
by their settings, so two configurations written the same way are equal, while
retry policies and `custom(...)` compressors, decoders and header policies
compare by identity. `config.to_builder().build() == config` always holds.
A port or node health setting that was never set keeps following `scheme(...)`
and `discovery(...)` in the builder from `to_builder()`, while one that was set
stays as set, even when it equals the value `build()` would pick.
`configured_port()` and `configured_node_health()` return the value set, or
`std::nullopt` for one that follows, and equality compares them too.
`reset_port()` and `reset_node_health()` make the setting follow again.

Credentials and in-memory private keys are ordinary strings shared by copies of
`Auth` and `TlsClientIdentity`. They are not wiped when released: the AWS SDK
and libcurl keep copies of their own. `AlternatorConfig::auth()` returns a
reference rather than a copy.

`build()` and the value-type factories throw `ConfigError`, a
`std::invalid_argument`. A factory reports the one value it was given; `build()`
reports every rejected setting at once. Each entry of `issues()` has a `field`
naming the setting by its builder path, such as `"port"`,
`"discovery.idle_interval"` or `"tls.trust"`, a `code` saying why
(`Missing`, `OutOfRange`, `Malformed`, `Duplicate`, `Conflict` or
`Unsupported`) and a `message`; `field()` and `code()` return the first entry's,
and `what()` joins the messages. That includes an empty seed list, a seed host listed twice (hostnames compare
case-insensitively, IPv6 literals by address) and malformed seed hosts. Seed hosts must be hostnames, IPv4
literals, or IPv6 literals with or without brackets. Values with a scheme, port,
path, or user-info are rejected, and so are invalid labels (`a..b`, `-node`) and
out-of-range IPv4 such as `999.1.1.1`.

```cpp
using namespace std::chrono_literals;

auto config = AlternatorConfig::builder()
    .seed_hosts({"node1.example.com", "node2.example.com"})
    .scheme(Scheme::Https)
    .discovery(DiscoveryConfig::builder()
        .active_interval(500ms)
        .idle_interval(30s)
        .timeout(2s)
        .build())
    .tls(TlsConfig::builder().trust(TlsTrust::ca_file("/etc/ssl/alternator-ca.pem")).build())
    .max_connections(400)
    .build();
```

| Setting | Default | Purpose |
|---|---|---|
| `seed_hosts(...)` | Empty; required | Initial discovery addresses; `seed_host(host)` appends one |
| `scheme(...)` | `Scheme::Http` | Alternator HTTP or HTTPS |
| `port(...)` | `8080` for HTTP, `8043` for HTTPS | Alternator port; unless set, follows the scheme; `reset_port()` restores that |
| `region(...)` | Empty | SigV4 credential scope; Alternator ignores it; letters, digits, `-` and `_` |
| `discovery(...)` | `DiscoveryConfig::enabled()` | Node discovery; see below |
| `connect_timeout(...)` | 1 second | Connection timeout; must be positive |
| `request_timeout(...)` | 10 seconds | Whole-request timeout for SDK calls; must be positive when set, `std::nullopt` for none |
| `routing_scope(...)` | Cluster | Preferred nodes and explicit fallbacks |
| `auth(...)` | `Auth::none()` | Unsigned requests, or `Auth::static_credentials(...)` |
| `retry_policy(...)` | `RetryPolicy::sdk_default()` | AWS C++ `RetryStrategy` per client, or shared |
| `header_optimization(...)` | `HeaderOptimization::enabled()` | Remove unused headers; preserve signed headers |
| `user_agent(...)` | `scylladb-alternator-client-cpp/<version>` | User-Agent; empty removes it; no control characters but tab |
| `request_compression(...)` | Disabled | Outgoing body compression |
| `response_compression(...)` | Disabled | Accepted response encodings |
| `key_route_affinity(...)` | Disabled | Stable coordinators for eligible writes |
| `node_health(...)` | `NodeHealthConfig::enabled()`, disabled without discovery | Node health thresholds and probe period; `reset_node_health()` follows discovery again |
| `tls(...)` | `TlsConfig::defaults()` | TLS verification, client certificate, session cache; HTTPS only |
| `max_connections(...)` | `100` | Persistent SDK connection limit |

`DiscoveryConfig::builder()` sets:

| Setting | Default | Purpose |
|---|---|---|
| `active_interval(...)` | 1 second | Discovery refresh while requests are active |
| `idle_interval(...)` | 60 seconds | Discovery refresh while idle; not shorter than `active_interval` |
| `timeout(...)` | 1 second | Timeout for each discovery HTTP request |
| `reuse_connections(...)` | `true` | Reuse discovery connections |

`TlsConfig::builder()` sets:

| Setting | Default | Purpose |
|---|---|---|
| `trust(...)` | `TlsTrust::system()` | Certificate chain verification (the host name is not checked): `system()`, `ca_file(path)`, `ca_pem(text)` (libcurl 7.77+) or `insecure()` |
| `client_identity(...)` | `TlsClientIdentity::none()` | Client certificate for mutual TLS: `files(certificate, private_key)` or `pem(certificate, private_key)` (libcurl 7.77+) |
| `min_version(...)` | `TlsVersion::Tls1_2` | Oldest TLS version accepted; `TlsVersion::Tls1_3` refuses TLS 1.2 |
| `session_cache(...)` | `TlsSessionCache::enabled()`: 1024, 24 hours | TLS session resumption; `TlsSessionCache::builder().size(...).timeout(...)` changes both; timeout rounded up to whole seconds |

Without libcurl, the discovery timeout bounds socket connection, send and receive
operations. System DNS resolution is synchronous and can exceed that timeout.

Region does not select nodes. Discovery and routing use the seeds, scheme, port,
and routing scope. Signed requests carry the region in their SigV4 credential
scope, and Alternator accepts any value there, the default empty one included.

Configurations contain declarative settings. Each `from_conf(config)` creates an
independent discovery task and node set. Copies of an existing `AlternatorClient`
share that client's state. The last copy stops its background tasks on destruction.

To retarget a client, copy its configuration into a builder and construct a new
client, using the same names as Rust:

```cpp
auto builder = client.config().to_builder();
builder.seed_hosts({"new-cluster.example.com"})
    .reset_port()
    .discovery(DiscoveryConfig::enabled());
auto retargeted = AlternatorClient::from_conf(builder.build());
```

`DiscoveryConfig::disabled()` sends all requests to the single seed host. It
starts no background discovery or node probes, and the default node health
setting is turned off with it. `build()` rejects it when combined with more than
one seed host, with key-route affinity, or with an enabled `NodeHealthConfig`
passed to `node_health(...)`. Use it for a proxy or an external load balancer:

```cpp
auto config = AlternatorConfig::builder()
    .seed_hosts({"load-balancer.example.com"})
    .port(8080)
    .discovery(DiscoveryConfig::disabled())
    .build();
```

## Authentication

Signed requests always use fixed credentials. There is no credentials provider:
the client never refreshes or rotates them, and does not read the AWS
environment, profiles or instance metadata.

`Auth::none()`, the default, sends unsigned requests and does not consult the AWS
environment, profiles, or instance metadata. `Auth::static_credentials(access_key_id,
secret_access_key, session_token = "")` signs every request with SigV4 using those
fixed credentials; it rejects an empty access key ID or secret access key:

```cpp
auto config = AlternatorConfig::builder()
    .seed_hosts({"node1.example.com"})
    .auth(Auth::static_credentials("ACCESS_KEY_ID", "SECRET_ACCESS_KEY"))
    .build();
```

Alternator uses the CQL role name as the access key ID and the role's `salted_hash`
as the secret access key. To change credentials, for example before a session
token expires, build a new configuration with the new `Auth` and a new client from
it, then move traffic to the new client; existing clients keep the credentials
they were built with, and requests already in flight finish with them:

```cpp
auto rotated = AlternatorClient::from_conf(
    client.config().to_builder()
        .auth(Auth::static_credentials(access_key_id, new_secret, new_session_token))
        .build());
```

Signed requests preserve their signed endpoint across SDK retries. Unsigned
requests can rotate endpoints for each attempt. Request compression works with
signing: Alternator checks the signature against the compressed bytes, so the
client compresses the body before the SDK signs it. A plain
`Aws::DynamoDB::DynamoDBClient` built on the client's HTTP factory signs first;
its requests are compressed and signed again when they were signed with the
configured `Auth`, and sent uncompressed when signed with other credentials.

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
scope remains unchanged. Fallbacks are explicit. `from_datacenter("")` and
`from_rack(...)` with an empty name throw `ConfigError`; so does a fallback after
`from_cluster()`, which already covers every node. `datacenter()`, `rack()` and
`fallback()` read a scope back: both names are empty for the cluster scope, the
rack is empty for a datacenter scope, and `fallback()` is unset at the end of the
chain.

Cluster discovery queries bare `/localnodes` on configured seeds and learned peers
and merges the returned lists. Some ScyllaDB versions return only the contacted
node's datacenter, so supply a reachable seed from every intended datacenter.
A datacenter absent from seeds and learned peers cannot be discovered. Learned
peers allow discovery to continue when initial seeds fail.

Node health tracks active, quarantined, and down nodes. Connection failures mark
a node down immediately; configurable consecutive server failures can do the same.
Background probes move responsive down nodes into quarantine, and successful
application requests eventually promote them. Discovery success alone does not
promote quarantine. `node_health(...)` takes a `NodeHealthConfig` with these
thresholds and intervals; `NodeHealthConfig::disabled()` turns tracking off:

```cpp
auto health = NodeHealthConfig::builder()
    .consecutive_server_error_threshold(5)
    .quarantine_success_threshold(3)
    .down_node_probe_period(std::chrono::seconds(10))
    .quarantine_traffic_interval(10)
    .build();
```

`build()` rejects zero thresholds, a zero traffic interval and a non-positive
probe period; `down_node_probe_period(std::nullopt)` turns background probing off.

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
auto affinity = KeyRouteAffinityConfig::builder().type(KeyRouteAffinityType::Rmw)
    .partition_key("orders", "id")
    .partition_key("users", "user_id")
    .build();
auto config = AlternatorConfig::builder()
    .seed_hosts({"node1.example.com", "node2.example.com"})
    .key_route_affinity(affinity)
    .build();
```

`KeyRouteAffinityConfig::disabled()` disables affinity. `builder().type(...)`
defaults to `Rmw`; `type()` returns `std::nullopt` on a disabled value. `Rmw` selects read-before-write operations; `AnyWrite` selects all
supported writes. `KeyRouteAffinityConfig::enabled(KeyRouteAffinityType::Rmw)` is
a shorthand for a type with no known partition keys. `build()` rejects empty
partition key names and two different keys for the same table.

Missing partition-key names are discovered asynchronously with `DescribeTable`.
`partition_key_discovery(attempts, initial_backoff)` sets the number of
attempts (default 3) and the initial backoff (default 100 ms), which doubles
after each attempt.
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
    .request_compression(RequestCompression::builder()
        .algorithm(CompressionAlgorithm::Deflate)
        .level(CompressionLevel::best())
        .min_size(4096)
        .build())
    .response_compression(ResponseCompression::enabled({
        CompressionAlgorithm::Gzip,
        CompressionAlgorithm::Deflate}))
    .header_optimization(HeaderOptimization::enabled())
    .build();
```

`RequestCompression::enabled()` compresses request bodies of at least 1024 bytes
with gzip at zlib's default level; `RequestCompression::builder()` changes the
algorithm, level and minimum size.
`RequestCompression::disabled()` and `ResponseCompression::disabled()` turn off
the corresponding feature; `ResponseCompression::enabled(...)` and
`ResponseCompression::custom(...)` reject an empty list. `ResponseCompression::enabled()` enables both built-in response
algorithms. `CompressionLevel::fast()` and `best()` select zlib levels;
`CompressionLevel{}` and `CompressionLevel::default_level()` select the zlib default.

For custom encodings, use `RequestCompression::custom(...)` with a
`std::shared_ptr<const RequestCompressor>` and `ResponseCompression::custom(...)`
with a vector of `std::shared_ptr<const ResponseDecoder>`. Each advertised response
encoding must have one decoder. This C++ implementation rejects response encodings
that were not configured. Configure only encodings supported by your deployment.

Header optimization keeps headers required by Alternator and every header named
by a request's SigV4 `SignedHeaders`. `HeaderOptimization::disabled()` retains the
SDK's normal headers, `HeaderOptimization::allowlist({...})` sends only the named
headers, and `HeaderOptimization::custom(...)` installs a
`std::shared_ptr<const HeaderOptimizationPolicy>`; `allowlist()` on a value
returns the headers given to `allowlist(...)`. Header names must be HTTP
tokens. Every request needs `Host`,
`X-Amz-Target` and `Content-Length`, and response compression needs
`Accept-Encoding`: `allowlist(...)` rejects a list without the first three, and
`build()` rejects any policy that drops a header the configuration needs. `user_agent(...)` sets the
final client identification; `user_agent("")` removes it.

## C++ transport settings

Persistent SDK connections are enabled by default, bounded by
`max_connections(...)` (100). Discovery also reuses its libcurl connections;
`DiscoveryConfig::builder().reuse_connections(false)` disables that reuse.

`retry_policy(...)` selects the AWS C++ `RetryStrategy`.
`RetryPolicy::per_client(factory)` calls the factory once per
`AlternatorClient::from_conf()`, so clients do not share retry state such as the
retry quota; `RetryPolicy::shared(strategy)` gives every client the same
strategy and state; `RetryPolicy::kind()` tells which of the three a policy is.
`request_timeout(...)` accepts a positive duration for SDK request timeouts
(10 seconds by default), or `std::nullopt` for none. `connect_timeout(...)` sets the
connection timeout. These use C++ transport types in place of Rust SDK types.

`tls(...)` applies to both discovery and DynamoDB requests. Its settings take
effect only with `Scheme::Https`; with `Scheme::Http` they are accepted and kept
but ignored, so one configuration can switch schemes without dropping them.
`TlsTrust` and `TlsClientIdentity` each hold one choice, so a CA given twice or
a certificate without its key cannot be written. Their factories reject empty
paths, PEM text without a `-----BEGIN` block, and PEM text when libcurl is older
than 7.77. Files are not read by `build()`: libcurl opens them for every new
connection, so a replaced CA bundle or certificate is picked up without a new
client, and a missing file fails those connections. The AWS adapter applies the client certificate
and session cache through its own subclass of the SDK's curl HTTP client, so it
requires the libcurl development package.

The client does not check the server's host name, only that its certificate
chains to a trusted CA. It connects to the IP addresses that discovery returns,
and certificates are usually issued for DNS names, so the check would reject
every discovered node. Any certificate signed by a trusted CA is therefore
accepted for any node: trust a CA that signs only your cluster's certificates
(`TlsTrust::ca_file(...)` or `ca_pem(...)`) rather than the system store.

## Migrating the previous API

This is a breaking API change. `Config` and `aws::DynamoDBHelper` are replaced by
`AlternatorConfig`, `AlternatorBuilder`, and `AlternatorClient`. The implementation
helpers now live under `detail` and are not a supported application API.

| Previous API | Public API |
|---|---|
| Helper constructor's initial nodes | `.seed_hosts(...)` |
| `cfg.aws_region` | `.region(...)` |
| `cfg.nodes_list_update_period` | `DiscoveryConfig::builder().active_interval(...)` |
| `cfg.idle_nodes_list_update_period` | `DiscoveryConfig::builder().idle_interval(...)` |
| `cfg.credentials` | `.auth(Auth::static_credentials(access_key_id, secret_access_key))` |
| `cfg.http_client_timeout`, `cfg.retry_strategy` | `.request_timeout(...)`, `.retry_policy(RetryPolicy::shared(...))` |
| `cfg.request_compressor`, `cfg.content_encoding_decoders` | `RequestCompression::custom(...)`, `ResponseCompression::custom(...)` |
| `cfg.without_discovery` | `.discovery(DiscoveryConfig::disabled())` with one seed |
| `NewRackScope`, `NewDCScope`, `NewClusterScope` | `RoutingScope::from_rack`, `from_datacenter`, `from_cluster` |
| Nested fallback constructor arguments | `.with_fallback(...)` |
| `KeyRouteAffinityMode::ReadBeforeWrite` | `KeyRouteAffinityType::Rmw` |
| Mutable affinity fields | `KeyRouteAffinityConfig::builder().type(type).partition_key(...)` |
| `HttpRequestCompressor`, `HttpContentEncodingDecoder` | `RequestCompressor`, `ResponseDecoder` |
| PascalCase methods such as `GetActiveNodes()`, `Url::ToString()`, `QueryPlan::Next()` | snake_case: `active_nodes()`, `to_string()`, `next()` |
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
nodes.update_live_nodes();
auto target = nodes.next_node();
```

Core discovery uses the `DiscoveryConfig` timeout and the configured routing scope.
`CurlHttpClient(config)` and `make_default_http_client(config)` build the same
discovery HTTP client from an `AlternatorConfig`.
Use `start()` and `stop()` for background refreshes, or refresh manually as above.
