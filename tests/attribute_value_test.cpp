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

#include <scylladb/alternator/attribute_value.h>

#include <gtest/gtest.h>

using scylladb::alternator::AttributeValueType;
using scylladb::alternator::hash_attribute_value;
using scylladb::alternator::hash_binary_attribute_value;

TEST(AttributeValueHash, MatchesCrossLanguageVectors) {
    EXPECT_EQ(hash_attribute_value(AttributeValueType::String, "hello"), 8815023923555918238LL);
    EXPECT_EQ(hash_attribute_value(AttributeValueType::String, ""), 8849112093580131862LL);
    EXPECT_EQ(hash_attribute_value(AttributeValueType::String, "user_123"), -4025731529809423594LL);
    EXPECT_EQ(hash_attribute_value(AttributeValueType::String, u8"こんにちは"), -8746014667889746860LL);

    EXPECT_EQ(hash_attribute_value(AttributeValueType::Number, "42"), -5061732451827723051LL);
    EXPECT_EQ(hash_attribute_value(AttributeValueType::Number, "-12345"), 2496798676881075539LL);
    EXPECT_EQ(hash_attribute_value(AttributeValueType::Number, "3.14159"), 2139945193071104172LL);
    EXPECT_EQ(hash_attribute_value(AttributeValueType::Number, "1.23E10"), -8571981415737439826LL);

    EXPECT_EQ(hash_binary_attribute_value({0x01, 0x02, 0x03}), 5026299041734804437LL);
    EXPECT_EQ(hash_binary_attribute_value({}), 8244620721157455449LL);
    EXPECT_EQ(hash_binary_attribute_value({0xFF, 0x00, 0x80}), 14533934253577680LL);
}

TEST(AttributeValueHash, PreventsTypeCollisions) {
    const auto string_hash = hash_attribute_value(AttributeValueType::String, "12345");
    const auto number_hash = hash_attribute_value(AttributeValueType::Number, "12345");
    const auto binary_hash = hash_binary_attribute_value({'1', '2', '3', '4', '5'});

    EXPECT_EQ(string_hash, -6122888897254035317LL);
    EXPECT_EQ(number_hash, -3190731486301745196LL);
    EXPECT_EQ(binary_hash, -3752463870508600385LL);
    EXPECT_NE(string_hash, number_hash);
    EXPECT_NE(string_hash, binary_hash);
    EXPECT_NE(number_hash, binary_hash);
}
