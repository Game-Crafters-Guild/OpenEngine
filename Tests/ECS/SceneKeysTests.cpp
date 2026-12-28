// The field that a scene key belongs to, when a field name ends in a digit (SceneKeys.h).

#include "ECS/Component/SceneKeys.h"

#include <gtest/gtest.h>

#include <string_view>
#include <vector>

using namespace GameEngine::ECS;

namespace
{
constexpr ComponentTypeId kElementStruct = 7;      // has the fields A and Skins1
constexpr ComponentTypeId kOtherElementStruct = 8; // has the field B and the arrays Parts and Skins
constexpr ComponentTypeId kUnknownStruct = 9;      // has no field table
constexpr std::uint32_t kElementSize = 8;
constexpr std::uint32_t kOtherElementSize = 56;

FieldInfo StructArray(std::string_view name, std::uint32_t count, ComponentTypeId elementStruct = kElementStruct)
{
    FieldInfo field{name, 0, count * (elementStruct == kElementStruct ? kElementSize : kOtherElementSize),
                    FieldTypeId::Unknown};
    field.ElementStruct = elementStruct;
    return field;
}

FieldInfo Number(std::string_view name)
{
    return {name, 0, sizeof(float), FieldTypeId::Float};
}

FieldInfo Hidden(FieldInfo field)
{
    field.Flags = FieldFlags::Hidden;
    return field;
}

FieldInfo Assets(std::string_view name, std::uint32_t count)
{
    return {name, 0, count * FieldElementSize(FieldTypeId::AssetGuid), FieldTypeId::AssetGuid};
}

// The name of the field that `key` belongs to; empty when there is none.
std::string_view OwnerOf(std::string_view key, const std::vector<FieldInfo>& fields)
{
    const std::vector<StructTable> structs{
        {kElementStruct, {Number("A"), Number("Skins1")}, kElementSize},
        {kOtherElementStruct, {Number("B"), StructArray("Parts", 2), Assets("Skins", 2)}, kOtherElementSize}};
    const FieldInfo* field = FieldOfSceneKey(key, fields, structs);
    return field ? field->Name : std::string_view();
}
} // namespace

TEST(SceneKeys, AnIndexIsReadAsASaveWritesIt)
{
    EXPECT_EQ(SceneKeyIndexAfter("layer20", "Layer"), 20u);
    EXPECT_EQ(SceneKeyIndexAfter("Layer20", "Layer2"), 0u);
    EXPECT_FALSE(SceneKeyIndexAfter("Layer07", "Layer")) << "a save writes no zero before an index";
    EXPECT_FALSE(SceneKeyIndexAfter("Layer", "Layer"));
    EXPECT_FALSE(SceneKeyIndexAfter("LayerA", "Layer"));
    EXPECT_FALSE(SceneKeyIndexAfter("Layer4294967296", "Layer")) << "more than 32 bits";
}

TEST(SceneKeys, AnElementBelongsToTheArrayThatHasIt)
{
    const std::vector<FieldInfo> fields{StructArray("Layer", 32), StructArray("Layer2", 4),
                                        Number("Layer3"), StructArray("Layer10", 2)};
    EXPECT_EQ(OwnerOf("layer5.A", fields), "Layer");
    EXPECT_EQ(OwnerOf("Layer25.A", fields), "Layer") << "Layer2 has 4 elements";
    EXPECT_EQ(OwnerOf("Layer30.A", fields), "Layer") << "Layer3 is not an array";
    EXPECT_EQ(OwnerOf("Layer101.A", fields), "Layer10");
    EXPECT_EQ(OwnerOf("Layer3", fields), "Layer3");
    EXPECT_EQ(OwnerOf("Layer20.A", fields), "Layer2") << "both have the element, and the longest name wins";
    EXPECT_EQ(OwnerOf("Layer400.A", fields), "Layer") << "no array has the element";
    EXPECT_EQ(OwnerOf("Layers5.A", fields), "");
}

TEST(SceneKeys, AnElementLineBelongsToTheArrayWhoseElementsHaveTheField)
{
    const std::vector<FieldInfo> fields{StructArray("Layer", 32), StructArray("Layer3", 2, kOtherElementStruct),
                                        Assets("Layer2", 4)};
    EXPECT_EQ(OwnerOf("Layer30.A", fields), "Layer") << "an element of Layer3 has no field A";
    EXPECT_EQ(OwnerOf("Layer30.B", fields), "Layer3");
    EXPECT_EQ(OwnerOf("Layer30.Parts1.A", fields), "Layer3") << "a field of an array inside the element";
    EXPECT_EQ(OwnerOf("Layer30.Skins1", fields), "Layer") << "an element has no line for an array of assets";
    EXPECT_EQ(OwnerOf("Layer20.A", fields), "Layer") << "the line of an asset ends at the index";
    EXPECT_EQ(OwnerOf("Layer20", fields), "Layer2") << "the line of a struct does not";
    EXPECT_EQ(OwnerOf("Pool20", {Assets("Pool", 32), StructArray("Pool2", 4)}), "Pool") << "nor does this one";
}

TEST(SceneKeys, AFieldThatASaveLeavesOutTakesNoLineOfASavedOne)
{
    EXPECT_EQ(OwnerOf("Slot20.A", {StructArray("Slot", 30), Hidden(StructArray("Slot2", 2))}), "Slot");
    EXPECT_EQ(OwnerOf("Pool2", {Assets("Pool", 3), Hidden(Number("Pool2"))}), "Pool");
    EXPECT_EQ(OwnerOf("Slot20.A", {Hidden(StructArray("Slot2", 2))}), "Slot2") << "no other field has the name";
}

TEST(SceneKeys, AFieldWithNoSceneFormTakesNoLineOfASavedOne)
{
    for (const FieldTypeId type : {FieldTypeId::Unknown, FieldTypeId::Bytes, FieldTypeId::Mat4})
        EXPECT_EQ(OwnerOf("Pool2", {Assets("Pool", 3), FieldInfo{"Pool2", 0, 64, type}}), "Pool") << FieldTypeName(type);
    EXPECT_EQ(OwnerOf("Pool2", {Assets("Pool", 3), StructArray("Pool2", 2, kUnknownStruct)}), "Pool");
    EXPECT_EQ(OwnerOf("Pool2", {Assets("Pool", 3), Number("Pool2")}), "Pool2") << "a number has a line";
}

TEST(SceneKeys, AnAssetArrayHasNoKeyOfItsNameAlone)
{
    EXPECT_EQ(OwnerOf("Pool2", {Assets("Pool2", 2), Assets("Pool", 3)}), "Pool");
    EXPECT_EQ(OwnerOf("Pool2", {Assets("Pool2", 2), Assets("Pool", 2)}), "Pool2") << "Pool has 2 elements";
    EXPECT_EQ(OwnerOf("Pool2", {Assets("Pool", 3), Assets("Pool2", 1)}), "Pool2") << "a field with one asset has it";
}
