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

#include <cstdint>
#include <iosfwd>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <scylladb/alternator/config_error.h>
#include <scylladb/alternator/detail/owned.h>

namespace scylladb::alternator {

namespace detail {
struct ConfigAccess;
struct RequestCompressionSettings;
struct ResponseCompressionSettings;
} // namespace detail

// Decodes response bodies sent with a Content-Encoding. Implementations must
// be safe to call from several threads at once.
class ResponseDecoder {
public:
    virtual ~ResponseDecoder() = default;

    // Content-Encoding names this decoder accepts, advertised in Accept-Encoding.
    [[nodiscard]] virtual std::vector<std::string> accepted_encodings() const = 0;
    [[nodiscard]] virtual std::string decode(std::string body, const std::string& content_encoding) const = 0;
};

// Compresses request bodies. Implementations must be safe to call from several
// threads at once.
class RequestCompressor {
public:
    virtual ~RequestCompressor() = default;

    // The Content-Encoding name sent with a compressed body.
    [[nodiscard]] virtual std::string content_encoding() const = 0;
    // Returns false to leave the request uncompressed, for example when
    // input_size is below an implementation-defined minimum.
    [[nodiscard]] virtual bool compress(std::istream& input, std::uint64_t input_size, std::ostream& output) const = 0;
};

enum class CompressionAlgorithm { Gzip, Deflate };

// Writes the Content-Encoding name: "gzip" or "deflate".
std::ostream& operator<<(std::ostream& out, CompressionAlgorithm algorithm);

class CompressionLevel {
public:
    // Between -1 (zlib's default) and 9; 0 stores the body uncompressed but
    // still sends a Content-Encoding header.
    explicit CompressionLevel(int value = -1);
    static CompressionLevel default_level() { return CompressionLevel(-1); }
    static CompressionLevel fast() { return CompressionLevel(1); }
    static CompressionLevel best() { return CompressionLevel(9); }
    [[nodiscard]] int value() const { return value_; }

    friend bool operator==(CompressionLevel lhs, CompressionLevel rhs) { return lhs.value_ == rhs.value_; }
    friend bool operator!=(CompressionLevel lhs, CompressionLevel rhs) { return !(lhs == rhs); }

private:
    int value_;
};

class RequestCompressionBuilder;

// Request body compression; cheap to copy.
class RequestCompression {
public:
    // Which factory made the value: Enabled for enabled() and builder().
    enum class Kind { Enabled, Disabled, Custom };

    // Gzip at zlib's default level for request bodies of at least 1024 bytes.
    static RequestCompression enabled();
    static RequestCompression disabled();
    // Built-in compression with other settings.
    static RequestCompressionBuilder builder();
    // A caller-supplied compressor. Rejects a null compressor; use disabled()
    // to turn compression off.
    static RequestCompression custom(std::shared_ptr<const RequestCompressor> compressor);
    // A builder starting from this value; from the defaults for a disabled or
    // custom one.
    [[nodiscard]] RequestCompressionBuilder to_builder() const;

    [[nodiscard]] Kind kind() const;
    [[nodiscard]] bool is_enabled() const { return kind() != Kind::Disabled; }
    // The built-in settings; unset for any other kind.
    [[nodiscard]] std::optional<CompressionAlgorithm> algorithm() const;
    [[nodiscard]] std::optional<CompressionLevel> level() const;
    [[nodiscard]] std::optional<std::uint64_t> min_size() const;
    // The compressor given to custom(); null for any other kind.
    [[nodiscard]] const std::shared_ptr<const RequestCompressor>& custom_compressor() const;

    // Built-in values compare by their settings, custom compressors by identity.
    friend bool operator==(const RequestCompression& lhs, const RequestCompression& rhs);
    friend bool operator!=(const RequestCompression& lhs, const RequestCompression& rhs) { return !(lhs == rhs); }

private:
    friend class RequestCompressionBuilder;
    friend struct detail::ConfigAccess;
    explicit RequestCompression(std::shared_ptr<const detail::RequestCompressionSettings> settings);
    std::shared_ptr<const detail::RequestCompressionSettings> settings_;
};

// Writes "disabled", "custom" or "{algorithm=gzip, level=-1, min_size=1024}".
std::ostream& operator<<(std::ostream& out, const RequestCompression& compression);

// Builds an enabled built-in RequestCompression.
class RequestCompressionBuilder {
public:
    RequestCompressionBuilder(const RequestCompressionBuilder& other);
    RequestCompressionBuilder(RequestCompressionBuilder&& other);
    RequestCompressionBuilder& operator=(const RequestCompressionBuilder& other);
    RequestCompressionBuilder& operator=(RequestCompressionBuilder&& other);
    ~RequestCompressionBuilder();

    // Default CompressionAlgorithm::Gzip.
    RequestCompressionBuilder& algorithm(CompressionAlgorithm value);
    // Default CompressionLevel::default_level().
    RequestCompressionBuilder& level(CompressionLevel value);
    // Smallest request body, in bytes, that is compressed. Default 1024; zero
    // compresses every body.
    RequestCompressionBuilder& min_size(std::uint64_t value);
    [[nodiscard]] RequestCompression build() const;

private:
    friend class RequestCompression;
    explicit RequestCompressionBuilder(detail::RequestCompressionSettings settings);
    detail::Owned<detail::RequestCompressionSettings> settings_;
};

// Response body decompression; cheap to copy.
class ResponseCompression {
public:
    // Which factory made the value.
    enum class Kind { Enabled, Disabled, Custom };

    // Accepts both gzip and deflate.
    static ResponseCompression enabled();
    static ResponseCompression enabled(CompressionAlgorithm algorithm);
    // Duplicates are ignored. Rejects an empty list; use disabled() to turn
    // response compression off.
    static ResponseCompression enabled(std::vector<CompressionAlgorithm> algorithms);
    static ResponseCompression disabled();
    // Caller-supplied decoders, tried in order. Rejects a null decoder and an
    // empty list; use disabled() to turn response compression off.
    static ResponseCompression custom(std::vector<std::shared_ptr<const ResponseDecoder>> decoders);

    [[nodiscard]] Kind kind() const;
    [[nodiscard]] bool is_enabled() const { return kind() != Kind::Disabled; }
    // The algorithms given to enabled(), without duplicates; unset for any
    // other kind.
    [[nodiscard]] std::optional<std::vector<CompressionAlgorithm>> algorithms() const;
    // The decoders given to custom(); empty for any other kind.
    [[nodiscard]] const std::vector<std::shared_ptr<const ResponseDecoder>>& custom_decoders() const;

    // Built-in values compare by their algorithms, custom decoders by
    // identity, in order.
    friend bool operator==(const ResponseCompression& lhs, const ResponseCompression& rhs);
    friend bool operator!=(const ResponseCompression& lhs, const ResponseCompression& rhs) { return !(lhs == rhs); }

private:
    friend struct detail::ConfigAccess;
    explicit ResponseCompression(std::shared_ptr<const detail::ResponseCompressionSettings> settings);
    std::shared_ptr<const detail::ResponseCompressionSettings> settings_;
};

// Writes "disabled", "custom" or "[gzip, deflate]".
std::ostream& operator<<(std::ostream& out, const ResponseCompression& compression);

} // namespace scylladb::alternator
