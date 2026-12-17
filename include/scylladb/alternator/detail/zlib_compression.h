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
#include <string>
#include <vector>

#include <scylladb/alternator/config.h>

namespace scylladb::alternator::detail {

// The zlib codecs behind RequestCompression::enabled() and the
// ResponseCompression factories. Not part of the stable API.
class ZlibContentEncodingDecoder final : public ResponseDecoder {
public:
    explicit ZlibContentEncodingDecoder(std::vector<std::string> accepted_response_encodings = {"gzip", "deflate"});

    [[nodiscard]] std::vector<std::string> accepted_encodings() const override;
    [[nodiscard]] std::string decode(std::string body, const std::string& content_encoding) const override;

private:
    std::vector<std::string> accepted_response_encodings_;
};

class ZlibRequestCompressor final : public RequestCompressor {
public:
    // Throws std::invalid_argument for a level outside -1..9.
    explicit ZlibRequestCompressor(std::uint64_t min_size_bytes = 1024, int level = -1, std::string encoding = "gzip");

    [[nodiscard]] std::string content_encoding() const override;
    [[nodiscard]] bool compress(std::istream& input, std::uint64_t input_size, std::ostream& output) const override;
    [[nodiscard]] std::uint64_t min_size() const { return min_size_bytes_; }
    [[nodiscard]] int level() const { return level_; }

private:
    std::uint64_t min_size_bytes_ = 0;
    int level_ = -1;
    std::string encoding_;
};

} // namespace scylladb::alternator::detail
