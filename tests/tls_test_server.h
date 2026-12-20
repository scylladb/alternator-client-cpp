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

#if SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_CURL && SCYLLADB_ALTERNATOR_CLIENT_CPP_HAS_OPENSSL

#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

// One loopback HTTPS request, using a temporary CA trusted only by the test client.
// Its certificate covers localhost, but deliberately does not cover 127.0.0.1.
class LocalTlsServer {
public:
    LocalTlsServer() {
        try {
            std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> key_context(
                EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
            Require(key_context != nullptr, "create key context");
            Require(EVP_PKEY_keygen_init(key_context.get()) > 0, "initialize key generation");
            Require(EVP_PKEY_CTX_set_rsa_keygen_bits(key_context.get(), 2048) > 0, "set key size");
            EVP_PKEY* raw_key = nullptr;
            Require(EVP_PKEY_keygen(key_context.get(), &raw_key) > 0, "generate test key");
            std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(raw_key, EVP_PKEY_free);
            std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), X509_free);
            Require(certificate != nullptr, "create certificate");
            Require(X509_set_version(certificate.get(), 2) == 1, "set certificate version");
            Require(ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1) == 1, "set serial");
            Require(X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60) != nullptr, "set notBefore");
            Require(X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 86400) != nullptr, "set notAfter");
            Require(X509_set_pubkey(certificate.get(), key.get()) == 1, "set public key");
            auto* subject = X509_get_subject_name(certificate.get());
            Require(X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0) == 1, "set subject");
            Require(X509_set_issuer_name(certificate.get(), subject) == 1, "set issuer");
            std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> san(
                X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name,
                    const_cast<char*>("DNS:localhost")), X509_EXTENSION_free);
            Require(san != nullptr && X509_add_ext(certificate.get(), san.get(), -1) == 1, "set SAN");
            Require(X509_sign(certificate.get(), key.get(), EVP_sha256()) > 0, "sign certificate");

            char path[] = "/tmp/alternator-tls-ca-XXXXXX";
            const int certificate_fd = mkstemp(path);
            Require(certificate_fd >= 0, "create CA file");
            ca_file_ = path;
            auto close_file = [](FILE* handle) { fclose(handle); };
            std::unique_ptr<FILE, decltype(close_file)> file(fdopen(certificate_fd, "w"), close_file);
            if (!file) {
                close(certificate_fd);
                throw std::runtime_error("open CA file");
            }
            Require(PEM_write_X509(file.get(), certificate.get()) == 1, "write CA file");
            file.reset();

            context_.reset(SSL_CTX_new(TLS_server_method()));
            Require(context_ != nullptr, "create server context");
            Require(SSL_CTX_use_certificate(context_.get(), certificate.get()) == 1, "set server certificate");
            Require(SSL_CTX_use_PrivateKey(context_.get(), key.get()) == 1, "set server key");
            listener_ = socket(AF_INET, SOCK_STREAM, 0);
            Require(listener_ >= 0, "create listener");
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            Require(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0, "bind listener");
            Require(listen(listener_, 1) == 0, "listen");
            socklen_t size = sizeof(address);
            Require(getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) == 0, "read port");
            port_ = ntohs(address.sin_port);
            worker_ = std::thread([this] { Serve(); });
        } catch (...) {
            Cleanup();
            throw;
        }
    }

    ~LocalTlsServer() { Cleanup(); }
    LocalTlsServer(const LocalTlsServer&) = delete;
    LocalTlsServer& operator=(const LocalTlsServer&) = delete;

    std::uint16_t Port() const { return port_; }
    const std::string& CaFile() const { return ca_file_; }

private:
    static void Require(bool success, const char* operation) {
        if (!success) {
            throw std::runtime_error(operation);
        }
    }

    void Cleanup() {
        if (listener_ >= 0) {
            shutdown(listener_, SHUT_RDWR);
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        if (listener_ >= 0) {
            close(listener_);
            listener_ = -1;
        }
        if (!ca_file_.empty()) {
            unlink(ca_file_.c_str());
        }
    }

    void Serve() {
        // A rejected TLS handshake can close the peer before OpenSSL writes its alert.
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
        pollfd ready{listener_, POLLIN, 0};
        if (poll(&ready, 1, 5000) <= 0) {
            return;
        }
        const int client = accept(listener_, nullptr, nullptr);
        if (client < 0) {
            return;
        }
        timeval timeout{5, 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        std::unique_ptr<SSL, decltype(&SSL_free)> stream(SSL_new(context_.get()), SSL_free);
        if (stream && SSL_set_fd(stream.get(), client) == 1 && SSL_accept(stream.get()) == 1) {
            std::string request;
            char buffer[4096];
            while (request.size() < 65536) {
                const int count = SSL_read(stream.get(), buffer, sizeof(buffer));
                if (count <= 0) { break; }
                request.append(buffer, static_cast<std::size_t>(count));
                const auto end = request.find("\r\n\r\n");
                if (end == std::string::npos) { continue; }
                auto headers = request.substr(0, end);
                std::transform(headers.begin(), headers.end(), headers.begin(),
                    [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
                const auto length_header = headers.find("\r\ncontent-length:");
                const auto length = length_header == std::string::npos ? 0U :
                    std::strtoul(headers.c_str() + length_header + 17, nullptr, 10);
                if (request.size() >= end + 4 + length) {
                    const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: application/x-amz-json-1.0\r\n"
                        "Content-Length: 2\r\nConnection: close\r\n\r\n{}";
                    SSL_write(stream.get(), response.data(), static_cast<int>(response.size()));
                    break;
                }
            }
        }
        close(client);
    }

    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context_{nullptr, SSL_CTX_free};
    int listener_ = -1;
    std::uint16_t port_ = 0;
    std::string ca_file_;
    std::thread worker_;
};

#endif
