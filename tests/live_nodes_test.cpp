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

#include <scylladb/alternator/live_nodes.h>

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace scylladb::alternator;

class FakeHttpClient final : public HttpClient {
public:
    using Handler = std::function<HttpResponse(const Url&)>;

    explicit FakeHttpClient(Handler handler)
        : handler_(std::move(handler)) {}

    HttpResponse Get(const Url& url) const override {
        return handler_(url);
    }

private:
    Handler handler_;
};

class PassthroughContentEncodingDecoder final : public HttpContentEncodingDecoder {
public:
    explicit PassthroughContentEncodingDecoder(std::vector<std::string> accepted_encodings = {"br"})
        : accepted_encodings_(std::move(accepted_encodings)) {}

    std::vector<std::string> AcceptedResponseEncodings() const override {
        return accepted_encodings_;
    }

    std::string Decode(std::string body, const std::string&) const override {
        return body;
    }

private:
    std::vector<std::string> accepted_encodings_;
};

static std::vector<std::string> Hosts(const std::vector<Url>& nodes) {
    std::vector<std::string> out;
    out.reserve(nodes.size());
    for (const auto& node : nodes) {
        out.push_back(node.host);
    }
    return out;
}

static std::int64_t HashWhereFirstNodeIs(const std::vector<Url>& nodes, const Url& target) {
    for (std::int64_t hash = 0; hash < 100000; ++hash) {
        if (FirstNodeWithSeed(nodes, hash) == target) {
            return hash;
        }
    }
    throw std::runtime_error("failed to find hash for target node");
}

class LocalDnsEntrypointServer {
public:
    explicit LocalDnsEntrypointServer(std::string body)
        : body_(std::move(body)) {
        fd_ = socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) {
            throw std::runtime_error("socket failed");
        }

        int yes = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            throw std::runtime_error("bind failed");
        }
        if (listen(fd_, 1) != 0) {
            throw std::runtime_error("listen failed");
        }

        socklen_t len = sizeof(addr);
        if (getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            throw std::runtime_error("getsockname failed");
        }
        port_ = ntohs(addr.sin_port);

        worker_ = std::thread([this] {
            int client = accept(fd_, nullptr, nullptr);
            if (client < 0) {
                return;
            }

            char buffer[2048];
            const auto n = recv(client, buffer, sizeof(buffer), 0);
            if (n > 0) {
                request_.assign(buffer, static_cast<std::size_t>(n));
            }

            std::ostringstream response;
            response << "HTTP/1.1 200 OK\r\n"
                     << "Content-Type: application/json\r\n"
                     << "Content-Length: " << body_.size() << "\r\n"
                     << "Connection: close\r\n"
                     << "\r\n"
                     << body_;
            const auto response_text = response.str();
            send(client, response_text.data(), response_text.size(), 0);
            close(client);
        });
    }

    ~LocalDnsEntrypointServer() {
        Wait();
    }

    void Wait() {
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    [[nodiscard]] std::uint16_t Port() const {
        return port_;
    }

    [[nodiscard]] const std::string& Request() const {
        return request_;
    }

private:
    int fd_ = -1;
    std::uint16_t port_ = 0;
    std::string body_;
    std::string request_;
    std::thread worker_;
};

TEST(AlternatorLiveNodes, RoutingScopeFallbackRetriesKnownNodes) {
    Config cfg;
    cfg.routing_scope = NewDCScope("wrong", NewDCScope("target"));
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    std::atomic<int> fallback_requests{0};
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        EXPECT_EQ(url.path, "/localnodes");
        if (url.query == "dc=wrong") {
            return HttpResponse{200, "[]"};
        }
        if (url.query == "dc=target") {
            ++fallback_requests;
            return HttpResponse{200, "[\"node3.local\"]"};
        }
        return HttpResponse{500, ""};
    });

    AlternatorLiveNodes nodes({"node1.local", "node2.local"}, cfg, http);
    nodes.UpdateLiveNodes();

    EXPECT_EQ(Hosts(nodes.GetNodes()), std::vector<std::string>({"node3.local"}));
    EXPECT_GT(fallback_requests.load(), 0);
}

TEST(AlternatorLiveNodes, ClusterScopeMergesSeedNodes) {
    Config cfg;
    cfg.routing_scope = NewClusterScope();
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    std::atomic<int> dc1_requests{0};
    std::atomic<int> dc2_requests{0};
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        EXPECT_EQ(url.path, "/localnodes");
        EXPECT_EQ(url.query, "");
        if (url.host == "dc1-node1.local") {
            ++dc1_requests;
            return HttpResponse{200, "[\"dc1-node1.local\",\"dc1-node2.local\"]"};
        }
        if (url.host == "dc2-node1.local") {
            ++dc2_requests;
            return HttpResponse{200, "[\"dc2-node1.local\",\"dc2-node2.local\"]"};
        }
        return HttpResponse{500, ""};
    });

    AlternatorLiveNodes nodes({"dc1-node1.local", "dc2-node1.local"}, cfg, http);
    nodes.UpdateLiveNodes();

    EXPECT_EQ(Hosts(nodes.GetNodes()),
              std::vector<std::string>({
                  "dc1-node1.local",
                  "dc1-node2.local",
                  "dc2-node1.local",
                  "dc2-node2.local",
              }));
    EXPECT_GT(dc1_requests.load(), 0);
    EXPECT_GT(dc2_requests.load(), 0);
}

TEST(AlternatorLiveNodes, DnsEntrypointDiscoversDnsNodeRecords) {
    LocalDnsEntrypointServer server(R"(["localhost","node-a.internal"])");
    Config cfg;
    cfg.scheme = "http";
    cfg.port = server.Port();
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.idle_nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.node_health.down_node_probe_period = std::chrono::milliseconds{0};

    AlternatorLiveNodes nodes({"localhost"}, cfg);
    nodes.UpdateLiveNodes();
    server.Wait();

    EXPECT_NE(server.Request().find("GET /localnodes HTTP/1.1"), std::string::npos);
    EXPECT_TRUE(server.Request().find("Host: localhost:") != std::string::npos ||
                server.Request().find("host: localhost:") != std::string::npos);
    EXPECT_EQ(Hosts(nodes.GetNodes()), std::vector<std::string>({"localhost", "node-a.internal"}));
}

TEST(AlternatorLiveNodes, IPv6LiteralDiscoversIPv6NodeRecords) {
    std::vector<std::string> requested_urls;
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        requested_urls.push_back(url.ToString());
        if (url.host == "2001:db8::10") {
            return HttpResponse{200, R"(["2001:db8::20","node-a.internal"])"};
        }
        return HttpResponse{200, "[]"};
    });

    Config cfg;
    cfg.scheme = "https";
    cfg.port = 8043;
    cfg.routing_scope = std::make_shared<ClusterScope>();
    AlternatorLiveNodes nodes({"2001:db8::10"}, cfg, http);

    nodes.UpdateLiveNodes();

    EXPECT_EQ(requested_urls, std::vector<std::string>({"https://[2001:db8::10]:8043/localnodes"}));
    EXPECT_EQ(Hosts(nodes.GetNodes()), std::vector<std::string>({"2001:db8::20", "node-a.internal"}));
    const auto discovered = nodes.GetNodes();
    ASSERT_EQ(discovered.size(), 2U);
    EXPECT_EQ(discovered[0].ToString(), "https://[2001:db8::20]:8043");
}

TEST(AlternatorLiveNodes, ClusterScopeRefreshUsesConfiguredSeedsAndLearnedPeers) {
    Config cfg;
    cfg.routing_scope = NewClusterScope();
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    std::vector<std::string> requested_hosts;
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        EXPECT_EQ(url.path, "/localnodes");
        EXPECT_EQ(url.query, "");
        requested_hosts.push_back(url.host);
        if (url.host == "seed-dc1.local" || url.host == "dc1-node1.local" || url.host == "dc1-node2.local") {
            return HttpResponse{200, "[\"dc1-node1.local\",\"dc1-node2.local\"]"};
        }
        if (url.host == "seed-dc2.local" || url.host == "dc2-node1.local" || url.host == "dc2-node2.local") {
            return HttpResponse{200, "[\"dc2-node1.local\",\"dc2-node2.local\"]"};
        }
        return HttpResponse{500, ""};
    });

    AlternatorLiveNodes nodes({"seed-dc1.local", "seed-dc2.local"}, cfg, http);
    nodes.UpdateLiveNodes();
    nodes.UpdateLiveNodes();

    EXPECT_EQ(Hosts(nodes.GetNodes()),
              std::vector<std::string>({
                  "dc1-node1.local",
                  "dc1-node2.local",
                  "dc2-node1.local",
                  "dc2-node2.local",
              }));
    EXPECT_EQ(requested_hosts.size(), 8U);
    EXPECT_EQ(std::count(requested_hosts.begin(), requested_hosts.end(), "seed-dc1.local"), 2);
    EXPECT_EQ(std::count(requested_hosts.begin(), requested_hosts.end(), "seed-dc2.local"), 2);
    for (const auto& peer : Hosts(nodes.GetNodes())) {
        EXPECT_EQ(std::count(requested_hosts.begin(), requested_hosts.end(), peer), 1);
    }
}

TEST(AlternatorLiveNodes, ClusterScopeRefreshUsesLearnedPeersAfterSeedFailures) {
    for (const bool fail_all_seeds : {false, true}) {
        SCOPED_TRACE(fail_all_seeds ? "all seeds fail" : "one seed fails");
        Config cfg;
        cfg.routing_scope = NewClusterScope();
        cfg.nodes_list_update_period = std::chrono::milliseconds{0};

        bool seeds_failed = false;
        std::vector<std::string> requested_hosts;
        auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
            EXPECT_EQ(url.path, "/localnodes");
            EXPECT_TRUE(url.query.empty());
            requested_hosts.push_back(url.host);
            if (seeds_failed && (url.host == "seed-dc1.local" ||
                                 (fail_all_seeds && url.host == "seed-dc2.local"))) {
                throw std::runtime_error("seed unavailable");
            }
            if (url.host == "seed-dc1.local" || url.host == "peer-dc1.local") {
                return HttpResponse{200, "[\"peer-dc1.local\"]"};
            }
            if (url.host == "seed-dc2.local" || url.host == "peer-dc2.local") {
                return HttpResponse{200, "[\"peer-dc2.local\"]"};
            }
            throw std::runtime_error("unexpected discovery endpoint");
        });

        AlternatorLiveNodes nodes({"seed-dc1.local", "seed-dc2.local"}, cfg, http);
        nodes.UpdateLiveNodes();
        const std::vector<std::string> expected_peers{"peer-dc1.local", "peer-dc2.local"};
        ASSERT_EQ(Hosts(nodes.GetNodes()), expected_peers);

        seeds_failed = true;
        requested_hosts.clear();
        EXPECT_NO_THROW(nodes.UpdateLiveNodes());
        EXPECT_EQ(Hosts(nodes.GetNodes()), expected_peers);
        EXPECT_EQ(Hosts(nodes.GetActiveNodes()), expected_peers);
        for (const auto& peer : expected_peers) {
            EXPECT_EQ(std::count(requested_hosts.begin(), requested_hosts.end(), peer), 1);
        }
    }
}

TEST(AlternatorLiveNodes, ClusterScopeDeduplicatesSeedsAndLearnedPeers) {
    Config cfg;
    cfg.routing_scope = NewClusterScope();
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    int requests = 0;
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        EXPECT_EQ(url.host, "node1.local");
        ++requests;
        return HttpResponse{200, "[\"node1.local\"]"};
    });

    AlternatorLiveNodes nodes({"node1.local"}, cfg, http);
    nodes.UpdateLiveNodes();
    nodes.UpdateLiveNodes();
    EXPECT_EQ(requests, 2);
}

TEST(AlternatorLiveNodes, ClusterRefreshKeepsDownLearnedPeersForDiscovery) {
    Config cfg;
    cfg.routing_scope = NewClusterScope();
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.node_health.quarantine_success_threshold = 3;

    bool seed_failed = false;
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        if (seed_failed && url.host == "seed-dc2.local") {
            throw std::runtime_error("seed unavailable");
        }
        if (url.host == "seed-dc1.local" || url.host == "peer-dc1.local") {
            return HttpResponse{200, "[\"peer-dc1.local\"]"};
        }
        return HttpResponse{200, "[\"peer-dc2.local\"]"};
    });

    AlternatorLiveNodes nodes({"seed-dc1.local", "seed-dc2.local"}, cfg, http);
    nodes.UpdateLiveNodes();
    Url recovering("http", "peer-dc2.local", 8080);
    nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);
    ASSERT_EQ(nodes.GetDownNodes(), std::vector<Url>({recovering}));

    seed_failed = true;
    nodes.UpdateLiveNodes();

    EXPECT_EQ(Hosts(nodes.GetNodes()), std::vector<std::string>({"peer-dc1.local", "peer-dc2.local"}));
    EXPECT_EQ(Hosts(nodes.GetActiveNodes()), std::vector<std::string>({"peer-dc1.local"}));
    EXPECT_EQ(nodes.GetQuarantinedNodes(), std::vector<Url>({recovering}));
}

TEST(AlternatorLiveNodes, ClusterRefreshPreservesQuarantineTrafficSampling) {
    Config cfg;
    cfg.routing_scope = NewClusterScope();
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.node_health.quarantine_success_threshold = 3;
    cfg.node_health.quarantine_traffic_interval = 2;

    auto http = std::make_shared<FakeHttpClient>([](const Url&) {
        return HttpResponse{200, "[\"active.local\",\"recovering.local\"]"};
    });

    AlternatorLiveNodes nodes({"seed.local"}, cfg, http);
    nodes.UpdateLiveNodes();
    Url active("http", "active.local", 8080);
    Url recovering("http", "recovering.local", 8080);
    nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);
    nodes.ProbeDownNodes();
    ASSERT_EQ(nodes.GetQuarantinedNodes(), std::vector<Url>({recovering}));

    for (int attempt = 0; attempt < 4; ++attempt) {
        SCOPED_TRACE(attempt);
        auto node = nodes.NextNode();
        EXPECT_EQ(node, attempt % 2 == 0 ? active : recovering);
        nodes.ReportNodeResult(node, NodeHealthObservation::Success);
        nodes.UpdateLiveNodes();
    }

    EXPECT_TRUE(nodes.GetQuarantinedNodes().empty());
    EXPECT_EQ(Hosts(nodes.GetActiveNodes()), std::vector<std::string>({"active.local", "recovering.local"}));
}

TEST(AlternatorLiveNodes, ClusterDiscoveryErrorsDoNotPromoteQuarantinedPeers) {
    for (const auto& error : {HttpResponse{403, ""}, HttpResponse{200, "invalid JSON"}}) {
        SCOPED_TRACE(error.status_code);
        Config cfg;
        cfg.routing_scope = NewClusterScope();
        cfg.nodes_list_update_period = std::chrono::milliseconds{0};
        cfg.node_health.quarantine_success_threshold = 3;

        bool fail_discovery = false;
        int quarantined_requests = 0;
        auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
            if (fail_discovery && url.host == "recovering.local") {
                ++quarantined_requests;
                return error;
            }
            return HttpResponse{200, "[\"active.local\",\"recovering.local\"]"};
        });

        AlternatorLiveNodes nodes({"seed.local"}, cfg, http);
        nodes.UpdateLiveNodes();
        Url recovering("http", "recovering.local", 8080);
        nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);
        nodes.ProbeDownNodes();
        ASSERT_EQ(nodes.GetQuarantinedNodes(), std::vector<Url>({recovering}));

        fail_discovery = true;
        nodes.UpdateLiveNodes();
        nodes.UpdateLiveNodes();

        EXPECT_EQ(quarantined_requests, 2);
        EXPECT_EQ(nodes.GetQuarantinedNodes(), std::vector<Url>({recovering}));
        EXPECT_EQ(Hosts(nodes.GetActiveNodes()), std::vector<std::string>({"active.local"}));
    }
}

TEST(AlternatorLiveNodes, ClusterDiscoveryReachabilityResetsServerErrorStreaks) {
    for (const auto& reachable : {
             HttpResponse{403, ""},
             HttpResponse{200, "invalid JSON"},
             HttpResponse{200, "[\"node1.local\",\"node2.local\"]"},
             HttpResponse{200, "[]"},
         }) {
        SCOPED_TRACE(reachable.status_code);
        SCOPED_TRACE(reachable.body);
        Config cfg;
        cfg.routing_scope = NewClusterScope();
        cfg.nodes_list_update_period = std::chrono::milliseconds{0};
        cfg.node_health.consecutive_server_error_threshold = 2;

        int requests = 0;
        auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
            if (url.host == "node1.local") {
                return ++requests == 2 ? reachable : HttpResponse{500, ""};
            }
            return HttpResponse{200, "[\"node1.local\",\"node2.local\"]"};
        });

        AlternatorLiveNodes nodes({"node1.local", "node2.local"}, cfg, http);
        nodes.UpdateLiveNodes();
        nodes.UpdateLiveNodes();
        nodes.UpdateLiveNodes();

        EXPECT_TRUE(nodes.GetDownNodes().empty());
        EXPECT_EQ(Hosts(nodes.GetActiveNodes()), std::vector<std::string>({"node1.local", "node2.local"}));
    }
}

TEST(AlternatorLiveNodes, CheckIfRackAndDatacenterSetCorrectlyRejectsWrongDatacenter) {
    Config cfg;
    cfg.routing_scope = NewDCScope("wrongDC");
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    auto http = std::make_shared<FakeHttpClient>([](const Url& url) {
        EXPECT_EQ(url.path, "/localnodes");
        EXPECT_EQ(url.query, "dc=wrongDC");
        return HttpResponse{200, "[]"};
    });

    AlternatorLiveNodes nodes({"node1.local"}, cfg, http);
    EXPECT_THROW(nodes.CheckIfRackAndDatacenterSetCorrectly(), std::runtime_error);
}

TEST(AlternatorLiveNodes, CheckIfRackAndDatacenterSetCorrectlyAcceptsCorrectDatacenter) {
    Config cfg;
    cfg.routing_scope = NewDCScope("datacenter1");
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    std::atomic<int> requests{0};
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        EXPECT_EQ(url.path, "/localnodes");
        EXPECT_EQ(url.query, "dc=datacenter1");
        ++requests;
        return HttpResponse{200, "[\"node1.local\"]"};
    });

    AlternatorLiveNodes nodes({"node1.local"}, cfg, http);
    EXPECT_NO_THROW(nodes.CheckIfRackAndDatacenterSetCorrectly());
    EXPECT_GT(requests.load(), 0);
}

TEST(AlternatorLiveNodes, CheckIfRackAndDatacenterSetCorrectlyRejectsWrongRack) {
    Config cfg;
    cfg.routing_scope = NewRackScope("datacenter1", "wrongRack");
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    auto http = std::make_shared<FakeHttpClient>([](const Url& url) {
        EXPECT_EQ(url.path, "/localnodes");
        EXPECT_EQ(url.query, "dc=datacenter1&rack=wrongRack");
        return HttpResponse{200, "[]"};
    });

    AlternatorLiveNodes nodes({"node1.local"}, cfg, http);
    EXPECT_THROW(nodes.CheckIfRackAndDatacenterSetCorrectly(), std::runtime_error);
}

TEST(AlternatorLiveNodes, CheckIfRackAndDatacenterSetCorrectlyAcceptsCorrectRack) {
    Config cfg;
    cfg.routing_scope = NewRackScope("datacenter1", "rack1");
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    std::atomic<int> requests{0};
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        EXPECT_EQ(url.path, "/localnodes");
        EXPECT_EQ(url.query, "dc=datacenter1&rack=rack1");
        ++requests;
        return HttpResponse{200, "[\"node1.local\"]"};
    });

    AlternatorLiveNodes nodes({"node1.local"}, cfg, http);
    EXPECT_NO_THROW(nodes.CheckIfRackAndDatacenterSetCorrectly());
    EXPECT_GT(requests.load(), 0);
}

TEST(AlternatorLiveNodes, CheckRackDatacenterFeatureSupport) {
    Config cfg;
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    auto http = std::make_shared<FakeHttpClient>([](const Url& url) {
        if (url.path == "/localnodes" && url.query == "rack=fakeRack") {
            return HttpResponse{200, "[]"};
        }
        if (url.path == "/localnodes") {
            return HttpResponse{200, "[\"node1.local\"]"};
        }
        return HttpResponse{200, ""};
    });

    AlternatorLiveNodes nodes({"node1.local"}, cfg, http);
    EXPECT_TRUE(nodes.CheckIfRackDatacenterFeatureIsSupported());
}

TEST(AlternatorLiveNodes, FeatureSupportProbeUsesSingleNode) {
    Config cfg;
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};

    std::vector<std::string> requested_hosts;
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        requested_hosts.push_back(url.host);
        if (url.path == "/localnodes" && url.query == "rack=fakeRack") {
            return HttpResponse{200, "[]"};
        }
        if (url.path == "/localnodes") {
            return HttpResponse{200, "[\"node1.local\",\"node2.local\"]"};
        }
        return HttpResponse{500, ""};
    });

    AlternatorLiveNodes nodes({"node1.local", "node2.local"}, cfg, http);

    EXPECT_TRUE(nodes.CheckIfRackDatacenterFeatureIsSupported());
    ASSERT_EQ(requested_hosts.size(), 2U);
    EXPECT_EQ(requested_hosts[0], requested_hosts[1]);
}

TEST(AlternatorLiveNodes, ProbeDownNodesMovesResponsiveNodeToQuarantine) {
    Config cfg;
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.node_health.quarantine_success_threshold = 2;

    auto http = std::make_shared<FakeHttpClient>([](const Url& url) {
        EXPECT_EQ(url.path, "/localnodes");
        return HttpResponse{200, "[]"};
    });

    AlternatorLiveNodes nodes({"active.local", "recovering.local"}, cfg, http);
    Url recovering("http", "recovering.local", 8080);
    nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);

    auto responsive = nodes.ProbeDownNodes();

    EXPECT_EQ(responsive, std::vector<Url>({recovering}));
    EXPECT_EQ(nodes.GetQuarantinedNodes(), std::vector<Url>({recovering}));
    EXPECT_TRUE(nodes.GetDownNodes().empty());
}

TEST(AlternatorLiveNodes, QuarantineTrafficIsSampledByConfiguredInterval) {
    Config cfg;
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.node_health.quarantine_success_threshold = 3;
    cfg.node_health.quarantine_traffic_interval = 2;

    auto http = std::make_shared<FakeHttpClient>([](const Url&) {
        return HttpResponse{200, "[]"};
    });

    AlternatorLiveNodes nodes({"active.local", "recovering.local"}, cfg, http);
    Url active("http", "active.local", 8080);
    Url recovering("http", "recovering.local", 8080);
    nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);
    nodes.ProbeDownNodes();

    EXPECT_EQ(nodes.NextNode(), active);
    EXPECT_EQ(nodes.NextNode(), recovering);
    EXPECT_EQ(nodes.NextNode(), active);
}

TEST(AlternatorLiveNodes, QuarantineHashAssignmentStaysExposedUntilVerified) {
    Config cfg;
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.node_health.quarantine_success_threshold = 3;
    cfg.node_health.quarantine_traffic_interval = 2;

    auto http = std::make_shared<FakeHttpClient>([](const Url&) {
        return HttpResponse{200, "[]"};
    });

    AlternatorLiveNodes nodes({"active.local", "recovering.local"}, cfg, http);
    Url active("http", "active.local", 8080);
    Url recovering("http", "recovering.local", 8080);
    const auto affinity_nodes = std::vector<Url>{active, recovering};
    const auto active_hash = HashWhereFirstNodeIs(affinity_nodes, active);
    const auto recovering_hash = HashWhereFirstNodeIs(affinity_nodes, recovering);
    nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);
    nodes.ProbeDownNodes();

    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(recovering_hash)), std::vector<std::string>({"active.local"}));
    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(recovering_hash)),
              std::vector<std::string>({"recovering.local", "active.local"}));
    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(active_hash)), std::vector<std::string>({"active.local"}));
    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(active_hash)), std::vector<std::string>({"active.local"}));
    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(active_hash)), std::vector<std::string>({"active.local"}));
    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(recovering_hash)),
              std::vector<std::string>({"recovering.local", "active.local"}));

    nodes.ReportNodeResult(recovering, NodeHealthObservation::Success);
    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(recovering_hash)),
              std::vector<std::string>({"recovering.local", "active.local"}));

    nodes.ReportNodeResult(recovering, NodeHealthObservation::Success);
    EXPECT_TRUE(nodes.GetQuarantinedNodes().empty());
    EXPECT_EQ(Hosts(nodes.GetActiveNodes()), std::vector<std::string>({"active.local", "recovering.local"}));
    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(recovering_hash)),
              std::vector<std::string>({"active.local", "recovering.local"}));
}

TEST(AlternatorLiveNodes, QuarantineHashAssignmentIsRemovedWhenNodeGoesDown) {
    Config cfg;
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.node_health.quarantine_success_threshold = 3;
    cfg.node_health.quarantine_traffic_interval = 1;

    auto http = std::make_shared<FakeHttpClient>([](const Url&) {
        return HttpResponse{200, "[]"};
    });

    AlternatorLiveNodes nodes({"active.local", "recovering.local"}, cfg, http);
    Url active("http", "active.local", 8080);
    Url recovering("http", "recovering.local", 8080);
    const auto recovering_hash = HashWhereFirstNodeIs({active, recovering}, recovering);
    nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);
    nodes.ProbeDownNodes();

    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(recovering_hash)),
              std::vector<std::string>({"recovering.local", "active.local"}));

    nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);

    EXPECT_EQ(nodes.GetDownNodes(), std::vector<Url>({recovering}));
    EXPECT_EQ(Hosts(nodes.GetQueryPlanNodesForHash(recovering_hash)), std::vector<std::string>({"active.local"}));
}

TEST(AlternatorLiveNodes, QuarantinePromotesAfterSuccessfulTraffic) {
    Config cfg;
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.node_health.quarantine_success_threshold = 2;

    auto http = std::make_shared<FakeHttpClient>([](const Url&) {
        return HttpResponse{200, "[]"};
    });

    AlternatorLiveNodes nodes({"active.local", "recovering.local"}, cfg, http);
    Url recovering("http", "recovering.local", 8080);
    nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);
    nodes.ProbeDownNodes();
    ASSERT_EQ(nodes.GetQuarantinedNodes(), std::vector<Url>({recovering}));

    nodes.ReportNodeResult(recovering, NodeHealthObservation::Success);

    EXPECT_TRUE(nodes.GetQuarantinedNodes().empty());
    EXPECT_TRUE(nodes.GetDownNodes().empty());
    EXPECT_EQ(Hosts(nodes.GetActiveNodes()), std::vector<std::string>({"active.local", "recovering.local"}));
}

TEST(AlternatorLiveNodes, BackgroundProbesDownNodesPeriodically) {
    Config cfg;
    cfg.nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.idle_nodes_list_update_period = std::chrono::milliseconds{0};
    cfg.node_health.down_node_probe_period = std::chrono::milliseconds{10};
    cfg.node_health.quarantine_success_threshold = 2;

    std::atomic<int> probes{0};
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        if (url.host == "recovering.local" && url.path == "/localnodes") {
            ++probes;
        }
        return HttpResponse{200, "[]"};
    });

    AlternatorLiveNodes nodes({"active.local", "recovering.local"}, cfg, http);
    Url recovering("http", "recovering.local", 8080);
    nodes.ReportNodeResult(recovering, NodeHealthObservation::ConnectionFailure);

    nodes.Start();
    for (int i = 0; i < 50 && nodes.GetQuarantinedNodes().empty(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    nodes.Stop();

    EXPECT_GT(probes.load(), 0);
    EXPECT_EQ(nodes.GetQuarantinedNodes(), std::vector<Url>({recovering}));
}

TEST(AlternatorLiveNodes, BackgroundRefreshUsesActivePeriodOnlyAfterActivity) {
    Config cfg;
    cfg.nodes_list_update_period = std::chrono::milliseconds{10};
    cfg.idle_nodes_list_update_period = std::chrono::hours{1};
    cfg.node_health.down_node_probe_period = std::chrono::milliseconds{0};

    std::atomic<int> requests{0};
    auto http = std::make_shared<FakeHttpClient>([&](const Url& url) {
        EXPECT_EQ(url.path, "/localnodes");
        ++requests;
        return HttpResponse{200, "[\"node2.local\"]"};
    });

    AlternatorLiveNodes nodes({"node1.local"}, cfg, http);
    nodes.Start();
    std::this_thread::sleep_for(std::chrono::milliseconds{30});
    EXPECT_EQ(requests.load(), 0);
    EXPECT_EQ(Hosts(nodes.GetNodes()), std::vector<std::string>({"node1.local"}));

    EXPECT_EQ(nodes.NextNode().host, "node1.local");
    for (int i = 0; i < 50 && requests.load() == 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    nodes.Stop();

    EXPECT_GT(requests.load(), 0);
    EXPECT_EQ(Hosts(nodes.GetNodes()), std::vector<std::string>({"node2.local"}));
}

TEST(AlternatorLiveNodes, RejectsInvalidTlsSessionCacheConfig) {
    Config cfg;
    cfg.tls_session_cache_size = 0;

    auto http = std::make_shared<FakeHttpClient>([](const Url&) {
        return HttpResponse{200, "[]"};
    });

    EXPECT_THROW(AlternatorLiveNodes({"node1.local"}, cfg, http), std::invalid_argument);
}

TEST(AlternatorLiveNodes, RejectsDuplicateContentEncodingDecoders) {
    Config cfg;
    cfg.content_encoding_decoders = {
        std::make_shared<PassthroughContentEncodingDecoder>(std::vector<std::string>{"br"}),
        std::make_shared<PassthroughContentEncodingDecoder>(std::vector<std::string>{"BR"}),
    };

    auto http = std::make_shared<FakeHttpClient>([](const Url&) {
        return HttpResponse{200, "[]"};
    });

    EXPECT_THROW(AlternatorLiveNodes({"node1.local"}, cfg, http), std::invalid_argument);
}

TEST(AlternatorLiveNodes, RejectsEmptyContentEncodingDecoderEncoding) {
    Config cfg;
    cfg.content_encoding_decoders = {
        std::make_shared<PassthroughContentEncodingDecoder>(std::vector<std::string>{""}),
    };

    auto http = std::make_shared<FakeHttpClient>([](const Url&) {
        return HttpResponse{200, "[]"};
    });

    EXPECT_THROW(AlternatorLiveNodes({"node1.local"}, cfg, http), std::invalid_argument);
}

TEST(AlternatorLiveNodes, AcceptsCustomContentEncodingDecoder) {
    Config cfg;
    cfg.content_encoding_decoders = {std::make_shared<PassthroughContentEncodingDecoder>()};

    auto http = std::make_shared<FakeHttpClient>([](const Url&) {
        return HttpResponse{200, "[]"};
    });

    EXPECT_NO_THROW(AlternatorLiveNodes({"node1.local"}, cfg, http));
}
