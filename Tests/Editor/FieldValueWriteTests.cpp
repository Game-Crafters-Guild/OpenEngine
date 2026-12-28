// set_component's reflected field writes: a field of several elements takes exactly as many elements and is
// written whole, a value of the wrong form or count is refused with the field unchanged, and one vector keeps
// the components a short array does not give. Also the Transform merge, where a missing component keeps its value.

#include "DebugServer/Components/FieldValueReaders.h"

#include "Components/Spline/SplineFence.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Transform.h"
#include "DebugServer/Components/ComponentValueReader.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Entity.h"
#include "ECS/FieldAccess.h"
#include "ECS/Reflection.h"
#include "ECS/ReflectionJson.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Matrix3x3.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

using GameEngine::ECS::EnumNameValue;
using GameEngine::ECS::FieldInfo;
using GameEngine::ECS::FieldTypeId;
using GameEngine::ECS::World;
using GameEngine::GUID;
using GameEngine::Editor::MergePositionValue;
using GameEngine::Editor::MergeRotationValue;
using GameEngine::Editor::MergeScaleValue;
using GameEngine::Editor::WriteFieldValue;
using nlohmann::json;

namespace
{
template <class T, std::size_t Count>
std::vector<std::byte> BytesOf(const std::array<T, Count>& values)
{
    std::vector<std::byte> bytes(sizeof(T) * Count);
    std::memcpy(bytes.data(), values.data(), bytes.size());
    return bytes;
}

template <class T, std::size_t Count>
std::array<T, Count> ValuesOf(const std::vector<std::byte>& bytes)
{
    std::array<T, Count> values{};
    std::memcpy(values.data(), bytes.data(), sizeof(T) * Count);
    return values;
}

bool Write(const json& value, const FieldInfo& field, std::vector<std::byte>& bytes, std::string& error)
{
    const World world;
    return WriteFieldValue(value, field, world, nullptr, bytes, error);
}

GUID GuidAt(const FieldInfo& field, const std::vector<std::byte>& bytes)
{
    GUID guid;
    EXPECT_TRUE(GameEngine::ECS::ReadFieldElement(field, std::span<const std::byte>(bytes), 0, guid));
    return guid;
}

// The value is refused, the bytes are as before, and the error holds `expected`.
void ExpectRefused(const json& value, const FieldInfo& field, std::vector<std::byte> bytes, const std::string& expected)
{
    const std::vector<std::byte> before = bytes;
    std::string error;
    EXPECT_FALSE(Write(value, field, bytes, error)) << value.dump();
    EXPECT_EQ(bytes, before) << "a refused value leaves the field unchanged: " << value.dump();
    EXPECT_NE(error.find(expected), std::string::npos) << error;
}
} // namespace

TEST(FieldValueWriteTest, AFieldOfThreeDoublesIsWrittenWhole)
{
    const FieldInfo field{"Offsets", 0, 24, FieldTypeId::Double};
    std::vector<std::byte> bytes = BytesOf(std::array<double, 3>{});
    std::string error;
    ASSERT_TRUE(Write(json::array({1.5, -2.0, 3.25}), field, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<double, 3>(bytes)), (std::array<double, 3>{1.5, -2.0, 3.25}));
}

TEST(FieldValueWriteTest, AFieldOfThreeDoublesRefusesAnotherCountOrForm)
{
    const FieldInfo field{"Offsets", 0, 24, FieldTypeId::Double};
    const std::vector<std::byte> stored = BytesOf(std::array<double, 3>{7.0, 8.0, 9.0});
    const std::string named = "Offsets (Double, 3 elements) takes an array of 3 elements";
    ExpectRefused(json::array({1.0, 2.0}), field, stored, named + ", as get_entity_components shows it; "
                                                                  "the request held an array of 2 entries");
    ExpectRefused(json::array({1.0, 2.0, 3.0, 4.0}), field, stored, "the request held an array of 4 entries");
    ExpectRefused(json(5.0), field, stored, "the request held a number 5.0");
    // Entries 0 and 2 are good: the refusal of entry 1 must not leave entry 0 written.
    ExpectRefused(json::array({1.0, "two", 3.0}), field, stored,
                  "Offsets (Double, 3 elements) element 1 takes a number; the request held a string \"two\"");
}

TEST(FieldValueWriteTest, FloatIntegerAndBoolFieldsOfSeveralElementsAreWrittenWholeOrRefused)
{
    const FieldInfo floats{"Weights", 0, 12, FieldTypeId::Float};
    std::vector<std::byte> floatBytes = BytesOf(std::array<float, 3>{});
    std::string error;
    ASSERT_TRUE(Write(json::array({0.25, 0.5, 0.75}), floats, floatBytes, error)) << error;
    EXPECT_EQ((ValuesOf<float, 3>(floatBytes)), (std::array<float, 3>{0.25f, 0.5f, 0.75f}));
    ExpectRefused(json::array({1.0}), floats, floatBytes, "Weights (Float, 3 elements) takes an array of 3");

    const FieldInfo integers{"Slots", 0, 12, FieldTypeId::Int32};
    std::vector<std::byte> integerBytes = BytesOf(std::array<std::int32_t, 3>{});
    ASSERT_TRUE(Write(json::array({4, -5, 6}), integers, integerBytes, error)) << error;
    EXPECT_EQ((ValuesOf<std::int32_t, 3>(integerBytes)), (std::array<std::int32_t, 3>{4, -5, 6}));
    ExpectRefused(json::array({1, 2, 3, 4}), integers, integerBytes, "Slots (Int32, 3 elements)");

    const FieldInfo flags{"Flags", 0, 2, FieldTypeId::Bool};
    std::vector<std::byte> flagBytes = BytesOf(std::array<bool, 2>{});
    ASSERT_TRUE(Write(json::array({true, 1}), flags, flagBytes, error)) << error;
    EXPECT_EQ((ValuesOf<bool, 2>(flagBytes)), (std::array<bool, 2>{true, true}));
    ExpectRefused(json(true), flags, flagBytes, "Flags (Bool, 2 elements) takes an array of 2");
}

TEST(FieldValueWriteTest, AFieldOfOneElementRefusesAValueOfTheWrongForm)
{
    ExpectRefused(json("bright"), FieldInfo{"Intensity", 0, 4, FieldTypeId::Float}, BytesOf(std::array<float, 1>{2.0f}),
                  "Intensity (Float, 1 element) takes a number; the request held a string \"bright\"");
    ExpectRefused(json::array({1}), FieldInfo{"Count", 0, 4, FieldTypeId::UInt32},
                  BytesOf(std::array<std::uint32_t, 1>{3u}), "Count (UInt32, 1 element) takes a whole number from 0 to 4294967295");
    ExpectRefused(json("yes"), FieldInfo{"Visible", 0, 1, FieldTypeId::Bool}, BytesOf(std::array<bool, 1>{true}),
                  "Visible (Bool, 1 element) takes true, false or a number");
    ExpectRefused(json(5), FieldInfo{"Label", 0, 8, FieldTypeId::String}, BytesOf(std::array<char, 8>{'a'}),
                  "Label (String) takes a string");
    ExpectRefused(json("up"), FieldInfo{"Normal", 0, 12, FieldTypeId::Vec3}, BytesOf(std::array<float, 3>{}),
                  "Normal (Vec3, 1 element) takes an array of 1 to its component count of numbers");
}

TEST(FieldValueWriteTest, ALongTextIsCutBetweenCharacters)
{
    const FieldInfo field{"Label", 0, 8, FieldTypeId::String};
    std::vector<std::byte> bytes(8, std::byte{'x'});
    std::string error;
    // The first of the two bytes of the last letter is the seventh byte, the last one that the field can hold.
    ASSERT_TRUE(Write(json("abcdef\xC3\xA9"), field, bytes, error)) << error;
    EXPECT_STREQ(reinterpret_cast<const char*>(bytes.data()), "abcdef");
}

TEST(FieldValueWriteTest, ATextThatStaysForTheProcessTakesNoValue)
{
    const FieldInfo field{"Path", 0, sizeof(void*), FieldTypeId::Text};
    const std::vector<std::byte> stored = BytesOf(std::array{GameEngine::Memory::ProcessLifetimeText("village.guard")});
    ExpectRefused(json("village.wall"), field, stored, "has no JSON form here");
    ExpectRefused(json(140736), field, stored, "has no JSON form here");
}

TEST(FieldValueWriteTest, AnIntegerFieldTakesAWholeNumberThatItsKindHolds)
{
    struct Row
    {
        FieldTypeId Type;
        std::uint32_t Size;
        json Lowest;
        json Highest;
        std::vector<json> Refused;
        std::string Range;
    };
    using I32 = std::numeric_limits<std::int32_t>;
    using I64 = std::numeric_limits<std::int64_t>;
    const std::vector<Row> rows{
        {FieldTypeId::Int8, 1, -128, 127, {-129, 128, 1.5, 128.0, -129.0}, "-128 to 127"},
        {FieldTypeId::UInt8, 1, 0, 255, {-1, 256, json::parse("300"), 0.5, 256.0}, "0 to 255"},
        {FieldTypeId::Int16, 2, -32768, 32767, {-32769, 32768}, "-32768 to 32767"},
        {FieldTypeId::UInt16, 2, 0, 65535, {-1, 65536}, "0 to 65535"},
        {FieldTypeId::Int32, 4, I32::min(), I32::max(), {I32::min() - 1LL, I32::max() + 1LL}, "-2147483648 to 2147483647"},
        {FieldTypeId::UInt32, 4, 0, 4294967295u, {-1, 4294967296ull}, "0 to 4294967295"},
        {FieldTypeId::Int64, 8, I64::min(), I64::max(), {-1e19, 1e19, 2.5, 0x1p63},
         "-9223372036854775808 to 9223372036854775807"},
        {FieldTypeId::UInt64, 8, 0, std::numeric_limits<std::uint64_t>::max(), {-1, 2e19, -0.5, 0x1p64},
         "0 to 18446744073709551615"},
    };
    for (const Row& row : rows)
    {
        const FieldInfo field{"Probe", 0, row.Size, row.Type};
        const std::string named = "Probe (" + std::string(GameEngine::ECS::FieldTypeName(row.Type)) + ", 1 element)";
        std::vector<std::byte> bytes(row.Size);
        for (const json& bound : {row.Lowest, row.Highest})
        {
            std::string error;
            ASSERT_TRUE(Write(bound, field, bytes, error)) << named << " " << bound.dump() << ": " << error;
            std::int64_t stored = 0;
            ASSERT_TRUE(GameEngine::ECS::ReadFieldInteger(field, bytes, 0, stored));
            EXPECT_EQ(stored, bound.get<std::int64_t>()) << named << " " << bound.dump();
        }
        for (const json& value : row.Refused)
            ExpectRefused(value, field, bytes, named + " takes a whole number from " + row.Range);
    }
    // A float that is a whole number is the integer it names.
    const FieldInfo field{"Count", 0, 4, FieldTypeId::Int32};
    std::vector<std::byte> bytes(4);
    std::string error;
    ASSERT_TRUE(Write(json(3.0), field, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<std::int32_t, 1>(bytes)), (std::array<std::int32_t, 1>{3}));
    ASSERT_TRUE(Write(json(-0x1p31), field, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<std::int32_t, 1>(bytes)), (std::array<std::int32_t, 1>{I32::min()}));
}

TEST(FieldValueWriteTest, AFloatRefusesANumberOutsideFloatsRange)
{
    const FieldInfo scalar{"Intensity", 0, 4, FieldTypeId::Float};
    std::vector<std::byte> bytes = BytesOf(std::array<float, 1>{2.0f});
    constexpr double kRoundsToInfinity = 0x1.ffffffp127;
    for (const double outside : {1e39, -1e39, kRoundsToInfinity, -kRoundsToInfinity})
        ExpectRefused(json(outside), scalar, bytes,
                      "Intensity (Float, 1 element) takes a number from -3.4028235e38 to 3.4028235e38");
    std::string error;
    ASSERT_TRUE(Write(json(3.0e38), scalar, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<float, 1>(bytes)), (std::array<float, 1>{3.0e38f}));
    constexpr float kMax = std::numeric_limits<float>::max();
    EXPECT_TRUE(Write(json::parse("3.4028235e+38"), scalar, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<float, 1>(bytes)), (std::array<float, 1>{kMax}));
    EXPECT_TRUE(Write(json::parse("-3.4028235e+38"), scalar, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<float, 1>(bytes)), (std::array<float, 1>{-kMax}));
    EXPECT_TRUE(Write(json(std::nextafter(kRoundsToInfinity, 0.0)), scalar, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<float, 1>(bytes)), (std::array<float, 1>{kMax}));
    ExpectRefused(json::array({1.0, 1e39}), FieldInfo{"Offset", 0, 12, FieldTypeId::Vec3},
                  BytesOf(std::array<float, 3>{}), "Offset (Vec3, 1 element) takes an array of 1 to its component "
                                                   "count of numbers within float's range");
}

// The text that a read prints for a float field writes back and stores the same bits; a double field too.
TEST(FieldValueWriteTest, AReadOfAFloatFieldWritesBackTheSameBits)
{
    constexpr float kMax = std::numeric_limits<float>::max();
    const std::array<float, 6> floats{kMax, -kMax, std::numeric_limits<float>::min(),
                                      std::numeric_limits<float>::denorm_min(), 0.1f, static_cast<float>(16777217)};
    const std::array<float, 3> vector{kMax, -kMax, 0.1f};
    const std::array<double, 2> doubles{0.1, std::numeric_limits<double>::max()};
    const std::array<FieldInfo, 3> fields{FieldInfo{"Weights", 0, 24, FieldTypeId::Float},
                                          FieldInfo{"Offset", 24, 12, FieldTypeId::Vec3},
                                          FieldInfo{"Precise", 40, 16, FieldTypeId::Double}};
    std::vector<std::byte> stored(56);
    std::memcpy(stored.data(), floats.data(), sizeof(floats));
    std::memcpy(stored.data() + 24, vector.data(), sizeof(vector));
    std::memcpy(stored.data() + 40, doubles.data(), sizeof(doubles));

    std::string text;
    GameEngine::ECS::AppendComponentJson(text, fields, stored.data());
    // The reply as a client receives it: the server parses the read text and sends its dump.
    const json read = json::parse(json::parse(text).dump());
    for (const FieldInfo& field : fields)
    {
        const json& value = read.at(std::string(field.Name));
        std::vector<std::byte> written(stored.size());
        std::string error;
        EXPECT_TRUE(Write(value, field, written, error)) << error;
        EXPECT_TRUE(std::equal(stored.begin() + field.Offset, stored.begin() + field.Offset + field.Size,
                               written.begin() + field.Offset))
            << field.Name << " read as " << value.dump();
    }
}

TEST(FieldValueWriteTest, OneVectorKeepsTheComponentsAShortArrayDoesNotGive)
{
    const FieldInfo field{"Offset", 0, 12, FieldTypeId::Vec3};
    std::vector<std::byte> bytes = BytesOf(std::array<float, 3>{1.0f, 2.0f, 3.0f});
    std::string error;
    ASSERT_TRUE(Write(json::array({9.0}), field, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<float, 3>(bytes)), (std::array<float, 3>{9.0f, 2.0f, 3.0f}));
    ExpectRefused(json::array({1.0, 2.0, 3.0, 4.0}), field, bytes, "Offset (Vec3, 1 element)");
    ExpectRefused(json::array({1.0, "y"}), field, bytes, "Offset (Vec3, 1 element)");
    // An empty array names no component, so it is refused, not answered ok with nothing written.
    ExpectRefused(json::array(), field, bytes, "Offset (Vec3, 1 element) takes an array of 1 to its component count");
}

TEST(FieldValueWriteTest, AFieldOfSeveralVectorsTakesWholeVectors)
{
    const FieldInfo field{"Corners", 0, 24, FieldTypeId::Vec3};
    std::vector<std::byte> bytes = BytesOf(std::array<float, 6>{});
    std::string error;
    ASSERT_TRUE(Write(json::array({json::array({1, 2, 3}), json::array({4, 5, 6})}), field, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<float, 6>(bytes)), (std::array<float, 6>{1, 2, 3, 4, 5, 6}));
    ExpectRefused(json::array({json::array({7, 8, 9}), json::array({7, 8})}), field, bytes,
                  "Corners (Vec3, 2 elements) element 1 takes an array of every component");
    ExpectRefused(json::array({1, 2, 3}), field, bytes, "Corners (Vec3, 2 elements) takes an array of 2 elements");
}

TEST(FieldValueWriteTest, AnEnumFieldOfSeveralElementsTakesADeclaredValuePerElement)
{
    static constexpr std::array<EnumNameValue, 2> kModes{{{"Off", 0}, {"Blend", 8}}};
    FieldInfo field{"Modes", 0, 2, FieldTypeId::UInt8};
    field.EnumNames = kModes;
    std::vector<std::byte> bytes = BytesOf(std::array<std::uint8_t, 2>{});
    std::string error;
    ASSERT_TRUE(Write(json::array({"blend", 0}), field, bytes, error)) << error;
    EXPECT_EQ((ValuesOf<std::uint8_t, 2>(bytes)), (std::array<std::uint8_t, 2>{8, 0}));
    ExpectRefused(json::array({8, 9}), field, bytes, "Modes (Enum, 2 elements) element 1: Modes takes one of");
}

TEST(FieldValueWriteTest, AnEntityFieldOfSeveralElementsRefusesADeadEntityAndKeepsEveryElement)
{
    World world;
    const GameEngine::ECS::EntityHandle live = world.CreateEntity();
    const FieldInfo field{"Targets", 0, 16, FieldTypeId::EntityHandle};
    std::vector<std::byte> bytes(16);
    const std::vector<std::byte> before = bytes;
    std::string error;
    const json value = json::array({live.ToString(), "999:1"});
    EXPECT_FALSE(WriteFieldValue(value, field, world, nullptr, bytes, error));
    EXPECT_EQ(bytes, before) << "the live entity at element 0 is not written either";
    EXPECT_NE(error.find("Targets (EntityHandle, 2 elements) element 1: "), std::string::npos) << error;
}

TEST(FieldValueWriteTest, ATransformPartKeepsTheComponentsItDoesNotGive)
{
    GameEngine::Mathematics::WorldPosition position{1.0, 2.0, 3.0};
    std::string error;
    ASSERT_TRUE(MergePositionValue(json{{"y", 5.0}}, "position", position, error)) << error;
    EXPECT_EQ(position.X, 1.0);
    EXPECT_EQ(position.Y, 5.0);
    EXPECT_EQ(position.Z, 3.0);
    // 16777217 is 2^24 + 1, which a float cannot hold: the position goes through no float.
    ASSERT_TRUE(MergePositionValue(json{{"x", 16777217.0}}, "position", position, error)) << error;
    EXPECT_EQ(position.X, 16777217.0);
    EXPECT_EQ(position.Y, 5.0);

    GameEngine::Mathematics::Quaternion rotation{0.5f, 0.5f, 0.5f, 0.5f};
    ASSERT_TRUE(MergeRotationValue(json{{"x", 0.1}}, "rotation", rotation, error)) << error;
    EXPECT_EQ(rotation.GetGLM().w, 0.5f);
    EXPECT_EQ(rotation.GetGLM().x, 0.1f);
    EXPECT_EQ(rotation.GetGLM().y, 0.5f);
    EXPECT_EQ(rotation.GetGLM().z, 0.5f);

    GameEngine::Mathematics::Vector3 scale{2.0f, 3.0f, 4.0f};
    ASSERT_TRUE(MergeScaleValue(json{{"z", 0.5}}, "scale", scale, error)) << error;
    EXPECT_EQ(scale.x, 2.0f);
    EXPECT_EQ(scale.y, 3.0f);
    EXPECT_EQ(scale.z, 0.5f);

    for (const json& value : {json::array({1, 2, 3}), json{{"X", 1.0}}, json{{"x", "far"}}})
    {
        GameEngine::Mathematics::WorldPosition kept{1.0, 2.0, 3.0};
        EXPECT_FALSE(MergePositionValue(value, "position", kept, error)) << value.dump();
        EXPECT_EQ(kept.X, 1.0) << value.dump();
        EXPECT_NE(error.find("position"), std::string::npos) << error;
    }
}

namespace
{
using GameEngine::Components::Transform;
using GameEngine::Mathematics::Matrix3x3;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;

constexpr WorldPosition kStoredPosition{1.0, 2.0, 3.0};
constexpr float kBasisTolerance = 1.0e-6f;
constexpr int kAxisCount = 3;

// A basis whose X column (1, 0.5, 0) leans toward Y: a rotation times a positive scale cannot hold it.
Transform ShearedTransform()
{
    Transform transform;
    transform.Position = kStoredPosition;
    transform.Basis =
        Matrix3x3::FromRows(Vector3(1.0f, 0.0f, 0.0f), Vector3(0.5f, 1.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f));
    return transform;
}

// A turn of 30 degrees about Y with scale (-1, 1, 1): the determinant is -1.
Transform MirroredTransform()
{
    const Quaternion turn =
        Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), GameEngine::Mathematics::ToRadians(30.0f));
    return Transform::FromTRS(kStoredPosition, turn, Vector3(-1.0f, 1.0f, 1.0f));
}

// The set_component write of `values` onto `stored`.
bool MergeTransform(const json& values, Transform& stored, std::string& error)
{
    GameEngine::Editor::ComponentValueReader fields(values);
    return GameEngine::Editor::MergeTransformValue(fields, stored, error);
}

bool SameColumn(const Matrix3x3& actual, const Matrix3x3& expected, int column)
{
    return std::memcmp(&actual[column], &expected[column], sizeof(expected[column])) == 0;
}
} // namespace

// A write that names only the position keeps the nine numbers of a sheared or a mirrored basis.
TEST(FieldValueWriteTest, APositionWriteKeepsAShearedOrMirroredBasis)
{
    for (const Transform& start : {ShearedTransform(), MirroredTransform()})
    {
        Transform stored = start;
        std::string error;
        ASSERT_TRUE(MergeTransform(json{{"position", {{"x", 5.0}}}}, stored, error)) << error;
        EXPECT_EQ(stored.Position, (WorldPosition{5.0, 2.0, 3.0}));
        EXPECT_EQ(std::memcmp(&stored.Basis, &start.Basis, sizeof(start.Basis)), 0) << "the basis changed";
    }
}

// A write that names only the scale gives each basis column the new length in its own direction, so a shear or a
// mirror stays. A column whose length the write does not change keeps its numbers.
TEST(FieldValueWriteTest, AScaleWriteScalesEachBasisColumnInItsOwnDirection)
{
    for (const Transform& start : {ShearedTransform(), MirroredTransform()})
    {
        Transform stored = start;
        std::string error;
        ASSERT_TRUE(MergeTransform(json{{"scale", {{"x", 2.0}}}}, stored, error)) << error;
        const Vector3 startColumn(start.Basis[0]);
        const float factor = 2.0f / startColumn.Length();
        for (int axis = 0; axis < kAxisCount; ++axis)
            EXPECT_NEAR(stored.Basis[0][axis], startColumn[static_cast<std::size_t>(axis)] * factor, kBasisTolerance)
                << "axis " << axis;
        EXPECT_TRUE(SameColumn(stored.Basis, start.Basis, 1));
        EXPECT_TRUE(SameColumn(stored.Basis, start.Basis, 2));
        EXPECT_EQ(stored.Position, start.Position);
    }
}

// A rotation names the whole rotation: the basis is composed again from it and the stored scale, as the Transform
// inspector's rotation edit composes it.
TEST(FieldValueWriteTest, ARotationWriteComposesTheRotationWithTheStoredScale)
{
    const Transform start = ShearedTransform();
    Transform stored = start;
    const Quaternion turn =
        Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), GameEngine::Mathematics::ToRadians(45.0f));
    const glm::quat& q = turn.GetGLM();
    std::string error;
    ASSERT_TRUE(MergeTransform(json{{"rotation", {{"w", q.w}, {"x", q.x}, {"y", q.y}, {"z", q.z}}}}, stored, error))
        << error;
    const Transform expected = Transform::FromTRS(start.Position, turn, start.GetScale());
    EXPECT_EQ(std::memcmp(&stored.Basis, &expected.Basis, sizeof(expected.Basis)), 0);
    EXPECT_EQ(stored.Position, start.Position);
}

// A refused part leaves the whole stored transform as it was, also a part that the write names before it.
TEST(FieldValueWriteTest, ARefusedTransformPartChangesNoPart)
{
    const Transform start = MirroredTransform();
    Transform stored = start;
    std::string error;
    EXPECT_FALSE(MergeTransform(json{{"position", {{"x", 5.0}}}, {"scale", {{"x", "big"}}}}, stored, error));
    EXPECT_EQ(stored.Position, start.Position);
    EXPECT_EQ(std::memcmp(&stored.Basis, &start.Basis, sizeof(start.Basis)), 0);
    EXPECT_NE(error.find("scale"), std::string::npos) << error;
}

TEST(FieldValueWriteTest, AnAssetReferenceTakesAGuidOrAPathThatResolves)
{
    const FieldInfo field{"Texture", 0, 16, FieldTypeId::AssetGuid};
    const GUID stored = GUID::Generate();
    const GUID named = GUID::Generate();
    const GUID resolved = GUID::Generate();
    const GameEngine::Editor::AssetPathResolver resolver = [&resolved](std::string_view path)
    { return path == "Textures/Rock.png" ? resolved : GUID::Null(); };
    const World world;
    std::vector<std::byte> bytes(16);
    ASSERT_TRUE(GameEngine::ECS::WriteFieldElement(field, std::span<std::byte>(bytes), 0, stored));
    std::string error;

    ASSERT_TRUE(WriteFieldValue(json(nullptr), field, world, resolver, bytes, error)) << error;
    EXPECT_EQ(GuidAt(field, bytes), stored) << "null keeps the reference";
    ASSERT_TRUE(WriteFieldValue(json(named.ToString()), field, world, resolver, bytes, error)) << error;
    EXPECT_EQ(GuidAt(field, bytes), named);
    ASSERT_TRUE(WriteFieldValue(json("Textures/Rock.png"), field, world, resolver, bytes, error)) << error;
    EXPECT_EQ(GuidAt(field, bytes), resolved);

    const std::vector<std::byte> before = bytes;
    EXPECT_FALSE(WriteFieldValue(json("Textures/Missing.png"), field, world, resolver, bytes, error));
    EXPECT_EQ(bytes, before) << "an unresolved path leaves the reference unchanged";
    EXPECT_NE(error.find("Texture (AssetGuid, 1 element) takes a GUID string"), std::string::npos) << error;
    EXPECT_NE(error.find("no asset is \"Textures/Missing.png\""), std::string::npos) << error;

    ASSERT_TRUE(WriteFieldValue(json(""), field, world, resolver, bytes, error)) << error;
    EXPECT_TRUE(GuidAt(field, bytes).IsNull()) << "\"\" clears the reference";
}

namespace
{
template <class T>
std::vector<std::byte> StructBytesOf(const T& component)
{
    std::vector<std::byte> bytes(sizeof(T));
    std::memcpy(bytes.data(), &component, sizeof(T));
    return bytes;
}

template <class T>
T StructFromBytes(const std::vector<std::byte>& bytes)
{
    T component{};
    std::memcpy(&component, bytes.data(), sizeof(T));
    return component;
}
} // namespace

TEST(FieldValueWriteTest, AStructArrayFieldWritesMultipleElementsReplacesOldEntriesAndClearsWithEmptyArray)
{
    using GameEngine::Components::SplineFence;
    using GameEngine::Components::SplineFencePart;
    using GameEngine::Components::SplineFencePartKind;

    const auto fenceType = GameEngine::ECS::ComponentFieldRegistry::FindByName("SplineFence");
    ASSERT_NE(fenceType, 0u) << "SplineFence must be registered";
    const FieldInfo* partsField = GameEngine::ECS::ComponentFieldRegistry::FindField(fenceType, "Parts");
    ASSERT_NE(partsField, nullptr);

    const GUID postGuid = GUID::Generate();
    const GUID spanGuid = GUID::Generate();
    const GUID replacementGuid = GUID::Generate();
    const GameEngine::Editor::AssetPathResolver resolver = [postGuid](std::string_view path)
    { return path == "Models/FencePost.fbx" ? postGuid : GUID::Null(); };
    const World world;

    SplineFence fence{};
    fence.PostPitch = 3.5f;
    std::vector<std::byte> bytes = StructBytesOf(fence);
    std::string error;

    const json threeParts = json::array({
        json{{"Mesh", "Models/FencePost.fbx"}, {"Kind", "Post"}},
        json{{"Mesh", spanGuid.ToString()}, {"Kind", "Span"}},
        json{{"Kind", "Gate"}},
    });
    ASSERT_TRUE(WriteFieldValue(threeParts, *partsField, world, resolver, bytes, error)) << error;

    SplineFence written = StructFromBytes<SplineFence>(bytes);
    EXPECT_FLOAT_EQ(written.PostPitch, 3.5f);
    EXPECT_EQ(written.Parts[0].Mesh.ToGuid(), postGuid);
    EXPECT_EQ(written.Parts[0].Kind, SplineFencePartKind::Post);
    EXPECT_EQ(written.Parts[1].Mesh.ToGuid(), spanGuid);
    EXPECT_EQ(written.Parts[1].Kind, SplineFencePartKind::Span);
    EXPECT_TRUE(written.Parts[2].Mesh.IsNull());
    EXPECT_EQ(written.Parts[2].Kind, SplineFencePartKind::Gate);
    for (std::uint32_t slot = 3; slot < GameEngine::Components::kSplineFenceMaxParts; ++slot)
        EXPECT_EQ(written.Parts[slot], SplineFencePart{}) << "slot " << slot;

    // Replacing with a shorter array resets every trailing slot to the element struct's default.
    const json onePart = json::array({json{{"mesh", replacementGuid.ToString()}, {"kind", "span"}}});
    ASSERT_TRUE(WriteFieldValue(onePart, *partsField, world, resolver, bytes, error)) << error;
    written = StructFromBytes<SplineFence>(bytes);
    EXPECT_EQ(written.Parts[0].Mesh.ToGuid(), replacementGuid);
    EXPECT_EQ(written.Parts[0].Kind, SplineFencePartKind::Span);
    for (std::uint32_t slot = 1; slot < GameEngine::Components::kSplineFenceMaxParts; ++slot)
        EXPECT_EQ(written.Parts[slot], SplineFencePart{}) << "slot " << slot;

    // An empty array clears every slot, slot 0 included.
    ASSERT_TRUE(WriteFieldValue(json::array(), *partsField, world, resolver, bytes, error)) << error;
    written = StructFromBytes<SplineFence>(bytes);
    for (std::uint32_t slot = 0; slot < GameEngine::Components::kSplineFenceMaxParts; ++slot)
        EXPECT_EQ(written.Parts[slot], SplineFencePart{}) << "slot " << slot;
}

TEST(FieldValueWriteTest, AStructArrayFieldRoundTripsThroughComponentJsonDump)
{
    using GameEngine::Components::SplineFence;
    using GameEngine::Components::SplineFencePartKind;
    using GameEngine::Components::SplinePaving;
    using GameEngine::Components::SplinePavingMemberMode;
    using GameEngine::Components::SplineSpanOverrideKind;

    const auto fenceType = GameEngine::ECS::ComponentFieldRegistry::FindByName("SplineFence");
    ASSERT_NE(fenceType, 0u);
    const auto fenceFields = GameEngine::ECS::ComponentFieldRegistry::Get(fenceType);
    const FieldInfo* partsField = GameEngine::ECS::ComponentFieldRegistry::FindField(fenceType, "Parts");
    const FieldInfo* overridesField = GameEngine::ECS::ComponentFieldRegistry::FindField(fenceType, "Overrides");
    ASSERT_NE(partsField, nullptr);
    ASSERT_NE(overridesField, nullptr);

    SplineFence authored{};
    authored.Parts[0] = {GameEngine::Components::ModelRef{GUID::Generate()}, SplineFencePartKind::Post};
    authored.Parts[1] = {GameEngine::Components::ModelRef{GUID::Generate()}, SplineFencePartKind::Span};
    authored.Parts[5] = {GameEngine::Components::ModelRef{GUID::Generate()}, SplineFencePartKind::Gate};
    authored.Overrides[1] = {3u, 2u, SplineSpanOverrideKind::Gate, 0u};
    authored.Overrides[4] = {7u, 1u, SplineSpanOverrideKind::ExplicitPart, 2u};

    const std::vector<std::byte> stored = StructBytesOf(authored);
    std::string text;
    GameEngine::ECS::AppendComponentJson(text, fenceFields, stored.data());
    const json read = json::parse(text);
    ASSERT_TRUE(read.at("Parts").is_array()) << read.dump();
    ASSERT_EQ(read.at("Parts").size(), GameEngine::Components::kSplineFenceMaxParts);
    EXPECT_EQ(read.at("Parts")[0].at("Kind"), "Post");
    EXPECT_EQ(read.at("Parts")[5].at("Kind"), "Gate");
    EXPECT_EQ(read.at("Parts")[2].at("Mesh"), "");
    EXPECT_EQ(read.at("Parts")[2].at("Kind"), "None");
    ASSERT_TRUE(read.at("Overrides").is_array());
    ASSERT_EQ(read.at("Overrides").size(), GameEngine::Components::kSplineFenceMaxSpanOverrides);
    EXPECT_EQ(read.at("Overrides")[1].at("Kind"), "Gate");

    const World world;
    std::vector<std::byte> roundTripped = StructBytesOf(SplineFence{});
    std::string error;
    ASSERT_TRUE(WriteFieldValue(read.at("Parts"), *partsField, world, nullptr, roundTripped, error)) << error;
    ASSERT_TRUE(WriteFieldValue(read.at("Overrides"), *overridesField, world, nullptr, roundTripped, error)) << error;
    const SplineFence actual = StructFromBytes<SplineFence>(roundTripped);
    for (std::uint32_t slot = 0; slot < GameEngine::Components::kSplineFenceMaxParts; ++slot)
        EXPECT_EQ(actual.Parts[slot], authored.Parts[slot]) << "part " << slot;
    for (std::uint32_t slot = 0; slot < GameEngine::Components::kSplineFenceMaxSpanOverrides; ++slot)
        EXPECT_EQ(actual.Overrides[slot], authored.Overrides[slot]) << "override " << slot;

    // An element struct with hidden padding (SplinePavingMember._Pad) omits it on read and writes back cleanly.
    World pavingWorld;
    const GameEngine::ECS::EntityHandle splineEntity = pavingWorld.CreateEntity();
    const auto pavingType = GameEngine::ECS::ComponentFieldRegistry::FindByName("SplinePaving");
    ASSERT_NE(pavingType, 0u);
    const FieldInfo* membersField = GameEngine::ECS::ComponentFieldRegistry::FindField(pavingType, "Members");
    ASSERT_NE(membersField, nullptr);

    SplinePaving paving{};
    paving.Members[0].Entity = splineEntity;
    paving.Members[0].Mode = SplinePavingMemberMode::Ignore;
    const std::vector<std::byte> pavingBytes = StructBytesOf(paving);
    std::string pavingText;
    GameEngine::ECS::AppendComponentJson(pavingText, GameEngine::ECS::ComponentFieldRegistry::Get(pavingType),
                                         pavingBytes.data());
    const json pavingRead = json::parse(pavingText);
    ASSERT_TRUE(pavingRead.at("Members").is_array());
    EXPECT_FALSE(pavingRead.at("Members")[0].contains("_Pad"));

    std::vector<std::byte> pavingWritten = StructBytesOf(SplinePaving{});
    ASSERT_TRUE(WriteFieldValue(pavingRead.at("Members"), *membersField, pavingWorld, nullptr, pavingWritten, error))
        << error;
    const SplinePaving actualPaving = StructFromBytes<SplinePaving>(pavingWritten);
    EXPECT_EQ(actualPaving.Members[0].Entity, splineEntity);
    EXPECT_EQ(actualPaving.Members[0].Mode, SplinePavingMemberMode::Ignore);
}

struct ScopedStructTypeRegistration
{
    GameEngine::ECS::ComponentTypeId TypeId = 0;

    ~ScopedStructTypeRegistration()
    {
        if (TypeId == 0)
            return;
        GameEngine::ECS::ComponentFieldRegistry::UnregisterForTests(TypeId);
        GameEngine::ECS::ComponentFactory::UnregisterForTests(TypeId);
    }
};

struct FieldWriteNestedLeaf
{
    std::uint32_t Code = 0;
    float Weight = 1.0f;

    bool operator==(const FieldWriteNestedLeaf&) const = default;
};
GE_REFLECT(FieldWriteNestedLeaf, Code, Weight);

struct FieldWriteNestedBranch
{
    std::uint32_t Id = 0;
    FieldWriteNestedLeaf Leaves[2] = {};

    bool operator==(const FieldWriteNestedBranch&) const = default;
};
GE_REFLECT(FieldWriteNestedBranch, Id, Leaves);

struct FieldWriteNestedOwner
{
    FieldWriteNestedBranch Branches[2] = {};
};
GE_REFLECT(FieldWriteNestedOwner, Branches);

struct FieldWriteProtectedElement
{
    std::uint32_t Code = 1;
    float Weight = 2.0f;
    std::uint32_t HiddenTag = 0;
    std::uint32_t ReadOnlyVersion = 0;

    bool operator==(const FieldWriteProtectedElement&) const = default;
};
GE_REFLECT(FieldWriteProtectedElement, Code, Weight, HiddenTag, ReadOnlyVersion);

struct FieldWriteProtectedOwner
{
    FieldWriteProtectedElement Items[3] = {};
};
GE_REFLECT(FieldWriteProtectedOwner, Items);

struct FieldWriteNestedOverrideBranch
{
    std::uint32_t Id = 5;
    std::uint32_t HiddenBranchTag = 0xEEu;
    FieldWriteProtectedElement Leaves[2] = {
        {10u, 3.5f, 0x7777u, 777u},
        {20u, 4.5f, 0x8888u, 888u},
    };

    bool operator==(const FieldWriteNestedOverrideBranch&) const = default;
};
GE_REFLECT(FieldWriteNestedOverrideBranch, Id, HiddenBranchTag, Leaves);

struct FieldWriteNestedOverrideOwner
{
    FieldWriteNestedOverrideBranch Branches[2] = {};
};
GE_REFLECT(FieldWriteNestedOverrideOwner, Branches);

TEST(FieldValueWriteTest, ANestedStructArrayFieldWritesAndRoundTrips)
{
    const auto leafType = GameEngine::ECS::GetComponentTypeId<FieldWriteNestedLeaf>();
    const auto branchType = GameEngine::ECS::GetComponentTypeId<FieldWriteNestedBranch>();
    const ScopedStructTypeRegistration leafCleanup{leafType};
    const ScopedStructTypeRegistration branchCleanup{branchType};
    const FieldWriteNestedLeaf leafDefaults{};
    const FieldWriteNestedBranch branchDefaults{};
    GameEngine::ECS::ComponentFieldRegistry::Register(leafType,
                                                      GameEngine::ECS::Reflection<FieldWriteNestedLeaf>::Fields,
                                                      GameEngine::ECS::ComponentTypeName<FieldWriteNestedLeaf>());
    GameEngine::ECS::ComponentFactory::RegisterDefaultBytes(leafType, &leafDefaults, sizeof(leafDefaults), false);
    GameEngine::ECS::ComponentFieldRegistry::Register(branchType,
                                                      GameEngine::ECS::Reflection<FieldWriteNestedBranch>::Fields,
                                                      GameEngine::ECS::ComponentTypeName<FieldWriteNestedBranch>());
    GameEngine::ECS::ComponentFactory::RegisterDefaultBytes(branchType, &branchDefaults, sizeof(branchDefaults), false);

    const auto ownerFields = GameEngine::ECS::GetReflectedFields<FieldWriteNestedOwner>();
    const FieldInfo& branchesField = ownerFields[0];

    const World world;
    std::vector<std::byte> bytes = StructBytesOf(FieldWriteNestedOwner{});
    std::string error;
    const json branchesValue = json::array({
        json{
            {"Id", 7},
            {"Leaves", json::array({
                           json{{"Code", 11}, {"Weight", 0.5}},
                       })},
        },
    });
    ASSERT_TRUE(WriteFieldValue(branchesValue, branchesField, world, nullptr, bytes, error)) << error;

    const FieldWriteNestedOwner written = StructFromBytes<FieldWriteNestedOwner>(bytes);
    EXPECT_EQ(written.Branches[0].Id, 7u);
    EXPECT_EQ(written.Branches[0].Leaves[0], (FieldWriteNestedLeaf{11u, 0.5f}));
    EXPECT_EQ(written.Branches[0].Leaves[1], FieldWriteNestedLeaf{});
    EXPECT_EQ(written.Branches[1], FieldWriteNestedBranch{});

    // A malformed leaf refuses the whole outer struct array and leaves prior bytes untouched.
    ExpectRefused(json::array({json{{"Id", 9}, {"Leaves", json::array({json{{"Code", -1}}})}}}), branchesField, bytes,
                  "Branches (FieldWriteNestedBranch, up to 2 elements) element 0: "
                  "Leaves (FieldWriteNestedLeaf, up to 2 elements) element 0: Code");

    std::string text;
    GameEngine::ECS::AppendComponentJson(text, ownerFields, bytes.data());
    const json read = json::parse(text);
    ASSERT_TRUE(read.at("Branches").is_array());
    ASSERT_TRUE(read.at("Branches")[0].at("Leaves").is_array());
    EXPECT_EQ(read.at("Branches")[0].at("Leaves")[0].at("Code"), 11);

    std::vector<std::byte> roundTripped = StructBytesOf(FieldWriteNestedOwner{});
    ASSERT_TRUE(WriteFieldValue(read.at("Branches"), branchesField, world, nullptr, roundTripped, error)) << error;
    const FieldWriteNestedOwner actual = StructFromBytes<FieldWriteNestedOwner>(roundTripped);
    EXPECT_EQ(actual.Branches[0], written.Branches[0]);
    EXPECT_EQ(actual.Branches[1], written.Branches[1]);
}

TEST(FieldValueWriteTest, AStructArrayFieldRefusesInvalidInputAndLeavesExistingBytesIntact)
{
    using GameEngine::Components::SplineFence;
    using GameEngine::Components::SplineFencePartKind;
    using GameEngine::Components::SplinePaving;

    const auto fenceType = GameEngine::ECS::ComponentFieldRegistry::FindByName("SplineFence");
    ASSERT_NE(fenceType, 0u);
    const FieldInfo* partsField = GameEngine::ECS::ComponentFieldRegistry::FindField(fenceType, "Parts");
    ASSERT_NE(partsField, nullptr);

    SplineFence authored{};
    authored.Parts[0] = {GameEngine::Components::ModelRef{GUID::Generate()}, SplineFencePartKind::Post};
    authored.Parts[1] = {GameEngine::Components::ModelRef{GUID::Generate()}, SplineFencePartKind::Span};
    const std::vector<std::byte> stored = StructBytesOf(authored);

    // Non-array values are refused and name the field and accepted form.
    for (const json& nonArray : {json("bad"), json(42), json::object(), json(nullptr)})
    {
        ExpectRefused(nonArray, *partsField, stored,
                      "Parts (SplineFencePart, up to 32 elements) takes an array of 0 to 32 objects");
    }

    // More elements than the array capacity is refused.
    json tooMany = json::array();
    for (std::uint32_t slot = 0; slot <= GameEngine::Components::kSplineFenceMaxParts; ++slot)
        tooMany.push_back(json::object());
    ExpectRefused(tooMany, *partsField, stored, "the request held an array of 33 entries");

    // Non-object element, unknown sub-field, bad enum, and bad asset all refuse and keep prior elements intact.
    ExpectRefused(json::array({json{{"Kind", "Gate"}}, json("not-an-object")}), *partsField, stored,
                  "Parts (SplineFencePart, up to 32 elements) element 1 takes an object with fields Mesh, Kind");
    ExpectRefused(json::array({json{{"Kind", "Gate"}}, json{{"Kind", "Span"}, {"NoSuchField", 1}}}), *partsField,
                  stored, "Parts (SplineFencePart, up to 32 elements) element 1 has no field named NoSuchField");
    ExpectRefused(json::array({json{{"Kind", "Gate"}}, json{{"Kind", "Bogus"}}}), *partsField, stored,
                  "Parts (SplineFencePart, up to 32 elements) element 1: Kind takes one of");
    ExpectRefused(json::array({json{{"Mesh", "Models/Missing.fbx"}, {"Kind", "Span"}}}), *partsField, stored,
                  "Parts (SplineFencePart, up to 32 elements) element 0: Mesh (AssetGuid, 1 element)");

    // Hidden sub-fields (SplinePavingMember._Pad) are refused as not writable.
    const auto pavingType = GameEngine::ECS::ComponentFieldRegistry::FindByName("SplinePaving");
    ASSERT_NE(pavingType, 0u);
    const FieldInfo* membersField = GameEngine::ECS::ComponentFieldRegistry::FindField(pavingType, "Members");
    ASSERT_NE(membersField, nullptr);
    ExpectRefused(json::array({json{{"_Pad", json::array({0, 0, 0})}}}), *membersField,
                  StructBytesOf(SplinePaving{}),
                  "Members (SplinePavingMember, up to 16 elements) element 0 field _Pad is not writable");
}

TEST(FieldValueWriteTest, AStructArrayWritePreservesUnnamedHiddenAndReadOnlySubFields)
{
    const auto elementType = GameEngine::ECS::GetComponentTypeId<FieldWriteProtectedElement>();
    const ScopedStructTypeRegistration elementCleanup{elementType};
    const FieldWriteProtectedElement elementDefaults{};
    GameEngine::ECS::ComponentFieldRegistry::Register(
        elementType, GameEngine::ECS::Reflection<FieldWriteProtectedElement>::Fields,
        GameEngine::ECS::ComponentTypeName<FieldWriteProtectedElement>());
    GameEngine::ECS::ComponentFieldRegistry::SetFieldFlags(elementType, "HiddenTag",
                                                           GameEngine::ECS::FieldFlags::Hidden);
    GameEngine::ECS::ComponentFieldRegistry::SetFieldFlags(elementType, "ReadOnlyVersion",
                                                           GameEngine::ECS::FieldFlags::ReadOnly);
    GameEngine::ECS::ComponentFactory::RegisterDefaultBytes(elementType, &elementDefaults, sizeof(elementDefaults),
                                                            false);

    const auto ownerFields = GameEngine::ECS::GetReflectedFields<FieldWriteProtectedOwner>();
    const FieldInfo& itemsField = ownerFields[0];

    FieldWriteProtectedOwner owner{};
    owner.Items[0] = {10u, 3.5f, 0x1111u, 101u};
    owner.Items[1] = {20u, 4.5f, 0x2222u, 202u};
    owner.Items[2] = {30u, 5.5f, 0x3333u, 303u};
    std::vector<std::byte> bytes = StructBytesOf(owner);

    // Writing a subset of fields on slot 0 keeps its unnamed, hidden and read-only sub-fields;
    // trailing slots reset writable sub-fields to defaults while keeping hidden and read-only sub-fields.
    const World world;
    std::string error;
    ASSERT_TRUE(WriteFieldValue(json::array({json{{"Code", 99}}}), itemsField, world, nullptr, bytes, error)) << error;

    FieldWriteProtectedOwner written = StructFromBytes<FieldWriteProtectedOwner>(bytes);
    EXPECT_EQ(written.Items[0], (FieldWriteProtectedElement{99u, 3.5f, 0x1111u, 101u}));
    EXPECT_EQ(written.Items[1], (FieldWriteProtectedElement{1u, 2.0f, 0x2222u, 202u}));
    EXPECT_EQ(written.Items[2], (FieldWriteProtectedElement{1u, 2.0f, 0x3333u, 303u}));

    // An empty array resets every slot's writable sub-fields and keeps hidden and read-only sub-fields intact.
    ASSERT_TRUE(WriteFieldValue(json::array(), itemsField, world, nullptr, bytes, error)) << error;
    written = StructFromBytes<FieldWriteProtectedOwner>(bytes);
    EXPECT_EQ(written.Items[0], (FieldWriteProtectedElement{1u, 2.0f, 0x1111u, 101u}));
    EXPECT_EQ(written.Items[1], (FieldWriteProtectedElement{1u, 2.0f, 0x2222u, 202u}));
    EXPECT_EQ(written.Items[2], (FieldWriteProtectedElement{1u, 2.0f, 0x3333u, 303u}));

    // Naming hidden or read-only sub-fields is refused and leaves stored bytes intact.
    ExpectRefused(json::array({json{{"HiddenTag", 7}}}), itemsField, bytes,
                  "Items (FieldWriteProtectedElement, up to 3 elements) element 0 field HiddenTag is not writable");
    ExpectRefused(json::array({json{{"ReadOnlyVersion", 7}}}), itemsField, bytes,
                  "Items (FieldWriteProtectedElement, up to 3 elements) element 0 "
                  "field ReadOnlyVersion is not writable");
}

TEST(FieldValueWriteTest, ATrailingStructArrayResetUsesOuterElementDefaultsForNestedArrays)
{
    const auto leafType = GameEngine::ECS::GetComponentTypeId<FieldWriteProtectedElement>();
    const auto branchType = GameEngine::ECS::GetComponentTypeId<FieldWriteNestedOverrideBranch>();
    const ScopedStructTypeRegistration leafCleanup{leafType};
    const ScopedStructTypeRegistration branchCleanup{branchType};
    const FieldWriteProtectedElement leafDefaults{};
    const FieldWriteNestedOverrideBranch branchDefaults{};
    GameEngine::ECS::ComponentFieldRegistry::Register(
        leafType, GameEngine::ECS::Reflection<FieldWriteProtectedElement>::Fields,
        GameEngine::ECS::ComponentTypeName<FieldWriteProtectedElement>());
    GameEngine::ECS::ComponentFieldRegistry::SetFieldFlags(leafType, "HiddenTag",
                                                           GameEngine::ECS::FieldFlags::Hidden);
    GameEngine::ECS::ComponentFieldRegistry::SetFieldFlags(leafType, "ReadOnlyVersion",
                                                           GameEngine::ECS::FieldFlags::ReadOnly);
    GameEngine::ECS::ComponentFactory::RegisterDefaultBytes(leafType, &leafDefaults, sizeof(leafDefaults), false);

    GameEngine::ECS::ComponentFieldRegistry::Register(
        branchType, GameEngine::ECS::Reflection<FieldWriteNestedOverrideBranch>::Fields,
        GameEngine::ECS::ComponentTypeName<FieldWriteNestedOverrideBranch>());
    GameEngine::ECS::ComponentFieldRegistry::SetFieldFlags(branchType, "HiddenBranchTag",
                                                           GameEngine::ECS::FieldFlags::Hidden);
    GameEngine::ECS::ComponentFactory::RegisterDefaultBytes(branchType, &branchDefaults, sizeof(branchDefaults), false);

    const auto ownerFields = GameEngine::ECS::GetReflectedFields<FieldWriteNestedOverrideOwner>();
    const FieldInfo& branchesField = ownerFields[0];

    FieldWriteNestedOverrideOwner owner{};
    owner.Branches[0] = {77u, 0xA1u, {{100u, 9.5f, 0x1111u, 101u}, {200u, 8.5f, 0x2222u, 202u}}};
    owner.Branches[1] = {88u, 0xB2u, {{300u, 7.5f, 0x3333u, 303u}, {400u, 6.5f, 0x4444u, 404u}}};
    std::vector<std::byte> bytes = StructBytesOf(owner);

    const World world;
    std::string error;
    // A shorter outer array resets trailing slots' nested arrays from the outer element's defaults,
    // leaving hidden and read-only sub-fields intact at every level.
    ASSERT_TRUE(WriteFieldValue(json::array({json{{"Id", 42}}}), branchesField, world, nullptr, bytes, error)) << error;
    FieldWriteNestedOverrideOwner written = StructFromBytes<FieldWriteNestedOverrideOwner>(bytes);
    EXPECT_EQ(written.Branches[0],
              (FieldWriteNestedOverrideBranch{42u, 0xA1u, {{100u, 9.5f, 0x1111u, 101u}, {200u, 8.5f, 0x2222u, 202u}}}));
    EXPECT_EQ(written.Branches[1],
              (FieldWriteNestedOverrideBranch{5u, 0xB2u, {{10u, 3.5f, 0x3333u, 303u}, {20u, 4.5f, 0x4444u, 404u}}}));

    // An empty outer array resets slot 0's nested array from the outer element's defaults as well.
    ASSERT_TRUE(WriteFieldValue(json::array(), branchesField, world, nullptr, bytes, error)) << error;
    written = StructFromBytes<FieldWriteNestedOverrideOwner>(bytes);
    EXPECT_EQ(written.Branches[0],
              (FieldWriteNestedOverrideBranch{5u, 0xA1u, {{10u, 3.5f, 0x1111u, 101u}, {20u, 4.5f, 0x2222u, 202u}}}));
    EXPECT_EQ(written.Branches[1],
              (FieldWriteNestedOverrideBranch{5u, 0xB2u, {{10u, 3.5f, 0x3333u, 303u}, {20u, 4.5f, 0x4444u, 404u}}}));
}
