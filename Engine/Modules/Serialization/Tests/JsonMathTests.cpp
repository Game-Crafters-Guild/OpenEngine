// Serialization's JsonMath: vector writers encode each mathematics vector as a JSON array in
// component order, and 3D vector readers accept three numbers or reject malformed inputs.

#include "Serialization/JsonMath.h"

#include <optional>
#include <stdexcept>

#include <gtest/gtest.h>

using GameEngine::Mathematics::Vector2;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector4;
using GameEngine::Serialization::ReadVector3;
using GameEngine::Serialization::ToJson;
using GameEngine::Serialization::TryReadVector3;

TEST(JsonMath, Vector2WritesTwoElementArrayInComponentOrder)
{
    const Vector2 input(-3.5f, 12.25f);
    const nlohmann::json encoded = ToJson(input);
    ASSERT_TRUE(encoded.is_array());
    ASSERT_EQ(encoded.size(), 2u);
    EXPECT_FLOAT_EQ(encoded.at(0).get<float>(), input.x);
    EXPECT_FLOAT_EQ(encoded.at(1).get<float>(), input.y);
}

TEST(JsonMath, Vector3WritesThreeElementArrayAndRoundTripsThroughReadVector3)
{
    const Vector3 input(1.25f, -0.5f, 42.75f);
    const nlohmann::json encoded = ToJson(input);
    ASSERT_TRUE(encoded.is_array());
    ASSERT_EQ(encoded.size(), 3u);
    EXPECT_FLOAT_EQ(encoded.at(0).get<float>(), input.x);
    EXPECT_FLOAT_EQ(encoded.at(1).get<float>(), input.y);
    EXPECT_FLOAT_EQ(encoded.at(2).get<float>(), input.z);

    const Vector3 decoded = ReadVector3(encoded);
    EXPECT_EQ(decoded.x, input.x);
    EXPECT_EQ(decoded.y, input.y);
    EXPECT_EQ(decoded.z, input.z);
}

TEST(JsonMath, Vector4WritesFourElementArrayInComponentOrder)
{
    const Vector4 input(0.125f, -2.5f, 7.0f, 1.0f);
    const nlohmann::json encoded = ToJson(input);
    ASSERT_TRUE(encoded.is_array());
    ASSERT_EQ(encoded.size(), 4u);
    EXPECT_FLOAT_EQ(encoded.at(0).get<float>(), input.x);
    EXPECT_FLOAT_EQ(encoded.at(1).get<float>(), input.y);
    EXPECT_FLOAT_EQ(encoded.at(2).get<float>(), input.z);
    EXPECT_FLOAT_EQ(encoded.at(3).get<float>(), input.w);
}

TEST(JsonMath, TryReadVector3ReadsThreeNumbersInComponentOrder)
{
    const std::optional<Vector3> floating = TryReadVector3(nlohmann::json::array({1.25f, -0.5f, 42.75f}));
    ASSERT_TRUE(floating.has_value());
    EXPECT_FLOAT_EQ(floating->x, 1.25f);
    EXPECT_FLOAT_EQ(floating->y, -0.5f);
    EXPECT_FLOAT_EQ(floating->z, 42.75f);

    const std::optional<Vector3> integers = TryReadVector3(nlohmann::json::array({1, -2, 3}));
    ASSERT_TRUE(integers.has_value());
    EXPECT_FLOAT_EQ(integers->x, 1.0f);
    EXPECT_FLOAT_EQ(integers->y, -2.0f);
    EXPECT_FLOAT_EQ(integers->z, 3.0f);
}

TEST(JsonMath, TryReadVector3RejectsWrongShapeAndNonNumericElements)
{
    EXPECT_FALSE(TryReadVector3(nlohmann::json::array()).has_value());
    EXPECT_FALSE(TryReadVector3(nlohmann::json::array({1.0f, 2.0f})).has_value());
    EXPECT_FALSE(TryReadVector3(nlohmann::json::array({1.0f, 2.0f, 3.0f, 4.0f})).has_value());

    EXPECT_FALSE(TryReadVector3(nlohmann::json(nullptr)).has_value());
    EXPECT_FALSE(TryReadVector3(nlohmann::json(42)).has_value());
    EXPECT_FALSE(TryReadVector3(nlohmann::json(true)).has_value());
    EXPECT_FALSE(TryReadVector3(nlohmann::json("1,2,3")).has_value());
    EXPECT_FALSE(TryReadVector3(nlohmann::json{{"x", 1.0f}, {"y", 2.0f}, {"z", 3.0f}}).has_value());

    EXPECT_FALSE(TryReadVector3(nlohmann::json::array({"1", 2.0f, 3.0f})).has_value());
    EXPECT_FALSE(TryReadVector3(nlohmann::json::array({1.0f, true, 3.0f})).has_value());
    EXPECT_FALSE(TryReadVector3(nlohmann::json::array({1.0f, 2.0f, nullptr})).has_value());
    EXPECT_FALSE(TryReadVector3(nlohmann::json::array({1.0f, 2.0f, nlohmann::json::object()})).has_value());
}

TEST(JsonMath, ReadVector3ThrowsOnMalformedInput)
{
    EXPECT_THROW((void)ReadVector3(nlohmann::json::array({1.0f, 2.0f})), std::runtime_error);
    EXPECT_THROW((void)ReadVector3(nlohmann::json::object()), std::runtime_error);
    EXPECT_THROW((void)ReadVector3(nlohmann::json::array({1.0f, "bad", 3.0f})), std::runtime_error);
    EXPECT_THROW((void)ReadVector3(nlohmann::json::array({1.0f, true, 3.0f})), std::runtime_error);
}
