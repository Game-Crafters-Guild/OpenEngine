#include <gtest/gtest.h>

#include "Serialization/JsonRead.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

using namespace GameEngine;
using namespace GameEngine::Serialization;

namespace
{

template <typename T>
std::string ExpectedWholeRange(bool explainIntegerForm = false)
{
    const std::string_view kind =
        explainIntegerForm ? "a whole number with no decimal point or exponent, from" : "a whole number from";
    if constexpr (std::is_signed_v<T>)
    {
        return std::format("{} {} to {}", kind,
                           static_cast<int64_t>(std::numeric_limits<T>::min()),
                           static_cast<int64_t>(std::numeric_limits<T>::max()));
    }
    else
    {
        return std::format("{} {} to {}", kind,
                           static_cast<uint64_t>(std::numeric_limits<T>::min()),
                           static_cast<uint64_t>(std::numeric_limits<T>::max()));
    }
}

template <typename T>
void ExpectIntegerRefused(std::string_view jsonValue, T fallback, std::string_view expectedShown = {},
                          bool explainIntegerForm = false)
{
    SCOPED_TRACE(std::string(jsonValue));
    const nlohmann::json object = nlohmann::json::parse(std::format(R"({{"value": {}}})", jsonValue));
    JsonFieldReader reader;
    reader.SetContext("item.");
    T out = fallback;
    reader.Read(object, "value", out);
    EXPECT_TRUE(reader.Refused());
    EXPECT_EQ(out, fallback);
    const std::string_view shown = expectedShown.empty() ? jsonValue : expectedShown;
    EXPECT_EQ(reader.Refusal(),
              std::format("'item.value' is {}; write it as {}", shown, ExpectedWholeRange<T>(explainIntegerForm)));
}

template <typename T>
void ExpectIntegerAccepted(std::string_view jsonValue, T expected)
{
    SCOPED_TRACE(std::string(jsonValue));
    const nlohmann::json object = nlohmann::json::parse(std::format(R"({{"value": {}}})", jsonValue));
    JsonFieldReader reader;
    T out = expected == T{0} ? T{1} : T{0};
    reader.Read(object, "value", out);
    EXPECT_FALSE(reader.Refused()) << reader.Refusal();
    EXPECT_EQ(out, expected);
}

template <typename T>
void ExpectIntegerBoundariesAccepted()
{
    ExpectIntegerAccepted<T>("0", T{0});
    if constexpr (std::is_signed_v<T>)
    {
        ExpectIntegerAccepted<T>(std::format("{}", static_cast<int64_t>(std::numeric_limits<T>::min())),
                                 std::numeric_limits<T>::min());
        ExpectIntegerAccepted<T>(std::format("{}", static_cast<int64_t>(std::numeric_limits<T>::max())),
                                 std::numeric_limits<T>::max());
    }
    else
    {
        ExpectIntegerAccepted<T>(std::format("{}", static_cast<uint64_t>(std::numeric_limits<T>::max())),
                                 std::numeric_limits<T>::max());
    }
}

} // namespace

// A Required vector or rotation field that is absent is refused with the field named; an Optional
// one gives the fallback with no refusal.
TEST(JsonFieldReader, ARequiredFieldThatIsAbsentIsRefusedAndAnOptionalOneGivesTheFallback)
{
    const nlohmann::json object = nlohmann::json::parse(R"({"position": [1, 2, 3]})");

    JsonFieldReader optional;
    const Mathematics::Vector3 fallback(4.0f, 5.0f, 6.0f);
    EXPECT_EQ(optional.ReadVector3(object, "scale", fallback).x, 4.0f);
    EXPECT_FALSE(optional.Refused());

    JsonFieldReader required;
    required.SetContext("player.");
    EXPECT_EQ(required.ReadVector3(object, "position", fallback, FieldPresence::Required).y, 2.0f);
    EXPECT_FALSE(required.Refused());
    EXPECT_EQ(required.ReadVector3(object, "scale", fallback, FieldPresence::Required).z, 6.0f);
    EXPECT_EQ(required.Refusal(), "'player.scale' is missing; write it as [x, y, z]");

    JsonFieldReader requiredRotation;
    requiredRotation.ReadQuaternion(object, "rotation", Mathematics::Quaternion::Identity(), FieldPresence::Required);
    EXPECT_EQ(requiredRotation.Refusal(), "'rotation' is missing; write it as [w, x, y, z]");
}

TEST(JsonFieldReader, AFieldThatTheFormatDoesNotHaveIsRefusedWithTheNearestOne)
{
    constexpr std::array<std::string_view, 2> kFields = {"name", "volume"};
    JsonFieldReader reader;
    reader.SetContext("clips[1].");
    reader.RefuseUnknownFields(nlohmann::json::parse(R"({"name": 1, "volume": 2})"), kFields, "a clip");
    EXPECT_FALSE(reader.Refused()) << reader.Refusal();
    reader.RefuseUnknownFields(nlohmann::json::parse(R"({"name": 1, "volum": 2})"), kFields, "a clip");
    EXPECT_EQ(reader.Refusal(),
              "\"volum\" in 'clips[1]' is not a field of a clip (did you mean 'volume'?); the fields are: name, volume");

    JsonFieldReader root;
    root.RefuseUnknownFields(nlohmann::json::parse("[1]"), kFields, "a clip");
    EXPECT_EQ(root.Refusal(), "the file's JSON is an array; write it as an object");
}

TEST(JsonFieldReader, AWordThatAFieldDoesNotTakeIsQuotedInTheRefusal)
{
    JsonFieldReader reader;
    reader.SetContext("tracks[0].");
    reader.RefuseText("loose", "syncMode", "\"lock\" or \"keepOffset\"");
    EXPECT_EQ(reader.Refusal(), "'tracks[0].syncMode' is \"loose\"; write it as \"lock\" or \"keepOffset\"");
}

// A negative JSON integer in an unsigned field is refused and leaves the fallback unchanged.
TEST(JsonFieldReader, NegativeNumbersInUnsignedIntegerFieldsAreRefused)
{
    ExpectIntegerRefused<uint8_t>("-1", uint8_t{7});
    ExpectIntegerRefused<uint16_t>("-1", uint16_t{7});
    ExpectIntegerRefused<uint32_t>("-1", uint32_t{7});
    ExpectIntegerRefused<uint64_t>("-1", uint64_t{7});
    ExpectIntegerRefused<uint64_t>("-9223372036854775808", uint64_t{7});
}

// Integers below min() or above max() for narrow or 64-bit integer types are refused unchanged.
TEST(JsonFieldReader, OutOfRangeIntegersAreRefusedWithoutTruncation)
{
    ExpectIntegerRefused<int8_t>("128", int8_t{5});
    ExpectIntegerRefused<int8_t>("-129", int8_t{5});
    ExpectIntegerRefused<uint8_t>("256", uint8_t{5});
    ExpectIntegerRefused<int16_t>("32768", int16_t{5});
    ExpectIntegerRefused<int16_t>("-32769", int16_t{5});
    ExpectIntegerRefused<uint16_t>("65536", uint16_t{5});
    ExpectIntegerRefused<int32_t>("2147483648", int32_t{5});
    ExpectIntegerRefused<int32_t>("-2147483649", int32_t{5});
    ExpectIntegerRefused<uint32_t>("4294967296", uint32_t{5});
    ExpectIntegerRefused<int64_t>("9223372036854775808", int64_t{5});
    ExpectIntegerRefused<int64_t>("18446744073709551615", int64_t{5});
    ExpectIntegerRefused<int64_t>("-9223372036854775809", int64_t{5}, "-9.223372036854776e+18", true);
    ExpectIntegerRefused<uint64_t>("18446744073709551616", uint64_t{5}, "1.8446744073709552e+19", true);
}

// Fractions, floating-point literals and booleans are refused for integer fields, and booleans are
// refused for floating-point fields.
TEST(JsonFieldReader, FractionalNumbersAndBooleansAreRefusedForNumericFields)
{
    for (const std::string_view value : {"1.5", "-0.5", "0.25", "1.0", "4.0"})
    {
        ExpectIntegerRefused<int8_t>(value, int8_t{3}, value, true);
        ExpectIntegerRefused<uint8_t>(value, uint8_t{3}, value, true);
        ExpectIntegerRefused<int32_t>(value, int32_t{3}, value, true);
        ExpectIntegerRefused<uint32_t>(value, uint32_t{3}, value, true);
        ExpectIntegerRefused<int64_t>(value, int64_t{3}, value, true);
        ExpectIntegerRefused<uint64_t>(value, uint64_t{3}, value, true);
    }

    ExpectIntegerRefused<int32_t>("1e2", int32_t{3}, "100.0", true);
    ExpectIntegerRefused<uint32_t>("1e2", uint32_t{3}, "100.0", true);

    ExpectIntegerRefused<int32_t>("true", int32_t{9}, "true or false");
    ExpectIntegerRefused<uint32_t>("false", uint32_t{9}, "true or false");

    {
        const nlohmann::json object = nlohmann::json::parse(R"({"scale": true, "ratio": false})");
        JsonFieldReader floatReader;
        float scale = 2.5f;
        floatReader.Read(object, "scale", scale);
        EXPECT_TRUE(floatReader.Refused());
        EXPECT_FLOAT_EQ(scale, 2.5f);
        EXPECT_EQ(floatReader.Refusal(), "'scale' is true or false; write it as a number");

        JsonFieldReader doubleReader;
        double ratio = 1.25;
        doubleReader.Read(object, "ratio", ratio);
        EXPECT_TRUE(doubleReader.Refused());
        EXPECT_DOUBLE_EQ(ratio, 1.25);
        EXPECT_EQ(doubleReader.Refusal(), "'ratio' is true or false; write it as a number");
    }

    {
        const nlohmann::json object = nlohmann::json::parse(R"({"pos": [1, true, 3], "rot": [1, 0, false, 0]})");
        JsonFieldReader vecReader;
        const Mathematics::Vector3 fallback(4.0f, 5.0f, 6.0f);
        const Mathematics::Vector3 pos = vecReader.ReadVector3(object, "pos", fallback);
        EXPECT_TRUE(vecReader.Refused());
        EXPECT_FLOAT_EQ(pos.y, 5.0f);
        EXPECT_EQ(vecReader.Refusal(), "'pos[1]' is true or false; write it as a number");

        JsonFieldReader quatReader;
        const Mathematics::Quaternion fallbackRot(0.5f, 0.5f, 0.5f, 0.5f);
        const Mathematics::Quaternion rot = quatReader.ReadQuaternion(object, "rot", fallbackRot);
        EXPECT_TRUE(quatReader.Refused());
        EXPECT_FLOAT_EQ(rot.GetGLM().w, fallbackRot.GetGLM().w);
        EXPECT_FLOAT_EQ(rot.GetGLM().x, fallbackRot.GetGLM().x);
        EXPECT_FLOAT_EQ(rot.GetGLM().y, fallbackRot.GetGLM().y);
        EXPECT_FLOAT_EQ(rot.GetGLM().z, fallbackRot.GetGLM().z);
        EXPECT_EQ(quatReader.Refusal(), "'rot[2]' is true or false; write it as a number");
    }
}

// A double past the float range is refused for float fields while remaining valid for double fields,
// and the shortest decimal form of float max/lowest round-trips cleanly.
TEST(JsonFieldReader, OverflowingDoublesInFloatFieldsAreRefused)
{
    struct OverflowCase
    {
        std::string_view Input;
        std::string_view Shown;
    };
    const OverflowCase overflows[] = {
        {"1e308", "1e+308"},
        {"-1e308", "-1e+308"},
        {"3.5e38", "3.5e+38"},
        {"-3.5e38", "-3.5e+38"},
    };
    for (const OverflowCase& overflow : overflows)
    {
        SCOPED_TRACE(std::string(overflow.Input));
        const nlohmann::json object = nlohmann::json::parse(std::format(R"({{"scale": {}}})", overflow.Input));
        JsonFieldReader reader;
        float scale = 1.5f;
        reader.Read(object, "scale", scale);
        EXPECT_TRUE(reader.Refused());
        EXPECT_FLOAT_EQ(scale, 1.5f);
        EXPECT_EQ(reader.Refusal(),
                  std::format("'scale' is {}; write it as a number from -3.4e+38 to 3.4e+38", overflow.Shown));
    }

    {
        const nlohmann::json object = nlohmann::json::parse(R"({"pos": [1, 1e308, 3], "rot": [1, 0, -1e308, 0]})");
        JsonFieldReader vecReader;
        const Mathematics::Vector3 fallback(4.0f, 5.0f, 6.0f);
        const Mathematics::Vector3 pos = vecReader.ReadVector3(object, "pos", fallback);
        EXPECT_TRUE(vecReader.Refused());
        EXPECT_FLOAT_EQ(pos.y, 5.0f);
        EXPECT_EQ(vecReader.Refusal(), "'pos[1]' is 1e+308; write it as a number from -3.4e+38 to 3.4e+38");

        JsonFieldReader quatReader;
        const Mathematics::Quaternion fallbackRot(0.5f, 0.5f, 0.5f, 0.5f);
        const Mathematics::Quaternion rot = quatReader.ReadQuaternion(object, "rot", fallbackRot);
        EXPECT_TRUE(quatReader.Refused());
        EXPECT_FLOAT_EQ(rot.GetGLM().w, fallbackRot.GetGLM().w);
        EXPECT_FLOAT_EQ(rot.GetGLM().y, fallbackRot.GetGLM().y);
        EXPECT_EQ(quatReader.Refusal(), "'rot[2]' is -1e+308; write it as a number from -3.4e+38 to 3.4e+38");
    }

    // In-memory documents can carry non-finite doubles; refuse them cleanly without dumping "null".
    for (const double nonFinite : {std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
                                   std::numeric_limits<double>::quiet_NaN()})
    {
        nlohmann::json object = nlohmann::json::object();
        object["d"] = nonFinite;
        object["f"] = nonFinite;
        object["u"] = nonFinite;

        JsonFieldReader doubleReader;
        double d = 1.25;
        doubleReader.Read(object, "d", d);
        EXPECT_TRUE(doubleReader.Refused());
        EXPECT_DOUBLE_EQ(d, 1.25);
        EXPECT_EQ(doubleReader.Refusal(), "'d' is a non-finite number; write it as a finite number");

        JsonFieldReader floatReader;
        float f = 1.5f;
        floatReader.Read(object, "f", f);
        EXPECT_TRUE(floatReader.Refused());
        EXPECT_FLOAT_EQ(f, 1.5f);
        EXPECT_EQ(floatReader.Refusal(), "'f' is a non-finite number; write it as a number from -3.4e+38 to 3.4e+38");

        JsonFieldReader uintReader;
        uint32_t u = 7u;
        uintReader.Read(object, "u", u);
        EXPECT_TRUE(uintReader.Refused());
        EXPECT_EQ(u, 7u);
        EXPECT_EQ(uintReader.Refusal(), "'u' is a non-finite number; write it as a whole number from 0 to 4294967295");
    }

    {
        const nlohmann::json object = nlohmann::json::parse(R"({"big": 1e308, "neg": -1e308})");
        JsonFieldReader reader;
        double big = 0.0;
        double neg = 0.0;
        reader.Read(object, "big", big);
        reader.Read(object, "neg", neg);
        EXPECT_FALSE(reader.Refused()) << reader.Refusal();
        EXPECT_DOUBLE_EQ(big, 1e308);
        EXPECT_DOUBLE_EQ(neg, -1e308);
    }

    {
        const nlohmann::json object = nlohmann::json::parse(
            std::format(R"({{"hi": {}, "lo": {}}})", std::numeric_limits<float>::max(),
                        std::numeric_limits<float>::lowest()));
        JsonFieldReader reader;
        float hi = 0.0f;
        float lo = 0.0f;
        reader.Read(object, "hi", hi);
        reader.Read(object, "lo", lo);
        EXPECT_FALSE(reader.Refused()) << reader.Refusal();
        EXPECT_EQ(hi, std::numeric_limits<float>::max());
        EXPECT_EQ(lo, std::numeric_limits<float>::lowest());
    }
}

// Exact min, zero and max boundaries for every integer type and normal floats/doubles are accepted.
TEST(JsonFieldReader, ExactBoundaryValuesAreAccepted)
{
    ExpectIntegerBoundariesAccepted<int8_t>();
    ExpectIntegerBoundariesAccepted<uint8_t>();
    ExpectIntegerBoundariesAccepted<int16_t>();
    ExpectIntegerBoundariesAccepted<uint16_t>();
    ExpectIntegerBoundariesAccepted<int32_t>();
    ExpectIntegerBoundariesAccepted<uint32_t>();
    ExpectIntegerBoundariesAccepted<int64_t>();
    ExpectIntegerBoundariesAccepted<uint64_t>();
    ExpectIntegerBoundariesAccepted<ptrdiff_t>();
    ExpectIntegerBoundariesAccepted<size_t>();

    // An in-memory JSON signed integer holding a non-negative value reads into unsigned types too.
    {
        nlohmann::json object = nlohmann::json::object();
        object["signedPositive"] = int64_t{42};
        JsonFieldReader reader;
        uint8_t narrow = 0u;
        uint64_t wide = 0u;
        reader.Read(object, "signedPositive", narrow);
        reader.Read(object, "signedPositive", wide);
        EXPECT_FALSE(reader.Refused()) << reader.Refusal();
        EXPECT_EQ(narrow, 42u);
        EXPECT_EQ(wide, 42u);
    }

    {
        const nlohmann::json object =
            nlohmann::json::parse(R"({"f": -12.5, "fi": 42, "d": 3.141592653589793, "u": 18446744073709551615})");
        JsonFieldReader reader;
        float f = 0.0f;
        float fi = 0.0f;
        double d = 0.0;
        double u = 0.0;
        reader.Read(object, "f", f);
        reader.Read(object, "fi", fi);
        reader.Read(object, "d", d);
        reader.Read(object, "u", u);
        EXPECT_FALSE(reader.Refused()) << reader.Refusal();
        EXPECT_FLOAT_EQ(f, -12.5f);
        EXPECT_FLOAT_EQ(fi, 42.0f);
        EXPECT_DOUBLE_EQ(d, 3.141592653589793);
        EXPECT_DOUBLE_EQ(u, static_cast<double>(std::numeric_limits<uint64_t>::max()));
    }
}
