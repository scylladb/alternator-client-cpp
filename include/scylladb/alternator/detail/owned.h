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
#include <utility>

namespace scylladb::alternator::detail {

// A builder's settings: a T on the heap, so a public header needs only T's
// declaration, copied whenever the builder is. A move moves T's members into
// a new allocation, so a moved-from builder stays usable with moved-from
// settings. Instantiate the special members where T is complete: the builders
// declare theirs and default them in the library. Not part of the stable API.
template <typename T>
class Owned {
public:
    explicit Owned(T value) : value_(std::make_unique<T>(std::move(value))) {}
    Owned(const Owned& other) : value_(std::make_unique<T>(*other.value_)) {}
    Owned(Owned&& other) : value_(std::make_unique<T>(std::move(*other.value_))) {}
    Owned& operator=(const Owned& other) {
        if (this != &other) {
            *value_ = *other.value_;
        }
        return *this;
    }
    Owned& operator=(Owned&& other) {
        if (this != &other) {
            *value_ = std::move(*other.value_);
        }
        return *this;
    }
    ~Owned() = default;

    T& operator*() { return *value_; }
    const T& operator*() const { return *value_; }
    T* operator->() { return value_.get(); }
    const T* operator->() const { return value_.get(); }

private:
    std::unique_ptr<T> value_;
};

} // namespace scylladb::alternator::detail
