// A model's material slot table (the import setting assets.model.materialSlots): the text form the key
// stores, and how an entry finds its slot in the model file by name, then by its stored index.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelMaterialSlotTable.h"
#include "Logger/Logger.h"

#include "EngineLogCapture.h"

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

namespace
{

using GameEngine::GUID;
using GameEngine::ModelMaterialSlotAssignment;

const GUID kBark("2f1c0e3a-6b7d-4c58-9e21-0a4b5c6d7e81");
const GUID kStone("7a6b5c4d-3e2f-4a1b-8c9d-0e1f2a3b4c5d");

ModelMaterialSlotAssignment Entry(std::string name, GameEngine::uint32 index, const GUID& material)
{
    return {std::move(name), index, material, {}};
}

std::vector<std::string> WarningsWhile(const std::function<void()>& action)
{
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        action();
        Logger::Log::Flush();
    }
    return lines;
}

bool AnyLineHas(const std::vector<std::string>& lines, const std::string& text)
{
    return std::any_of(lines.begin(), lines.end(),
                       [&](const std::string& line) { return line.find(text) != std::string::npos; });
}

} // namespace

// The key's value is one array of tuples: the slot's name, its file index, and the material as an asset reference.
TEST(ModelMaterialSlots, TheKeyHoldsOneTuplePerAssignment)
{
    const std::string value = "[(\"Bark\", 0, [path=\"Trees/Materials/Bark.material\" guid=\"" + kBark.ToString() +
                              "\"]), (\"Leaves\", 1, [path=\"Trees/Materials/Stone.material\" guid=\"" +
                              kStone.ToString() + "\"])]";
    std::vector<ModelMaterialSlotAssignment> table;
    ASSERT_TRUE(GameEngine::DecodeModelMaterialSlots(value, table));
    ASSERT_EQ(table.size(), 2u);
    EXPECT_EQ(table[0].SlotName, "Bark");
    EXPECT_EQ(table[0].SlotIndex, 0u);
    EXPECT_EQ(table[0].Material, kBark);
    EXPECT_EQ(table[0].MaterialPath, "Trees/Materials/Bark.material");
    EXPECT_EQ(table[1].SlotName, "Leaves");
    EXPECT_EQ(table[1].SlotIndex, 1u);
    EXPECT_EQ(table[1].Material, kStone);
}

// An empty value is no assignment; a value of another shape is refused and leaves no entry.
TEST(ModelMaterialSlots, AnEmptyValueIsNoAssignmentAndAMalformedOneIsRefused)
{
    std::vector<ModelMaterialSlotAssignment> table{Entry("Bark", 0, kBark)};
    EXPECT_TRUE(GameEngine::DecodeModelMaterialSlots("", table));
    EXPECT_TRUE(table.empty());

    table = {Entry("Bark", 0, kBark)};
    EXPECT_FALSE(GameEngine::DecodeModelMaterialSlots("[(\"Bark\", [guid=\"" + kBark.ToString() + "\"])]", table));
    EXPECT_TRUE(table.empty());
    EXPECT_FALSE(GameEngine::DecodeModelMaterialSlots("Bark", table));
}

// A slot index that does not fit in 32 bits is refused, as a negative one is.
TEST(ModelMaterialSlots, AnIndexOutsideThirtyTwoBitsIsRefused)
{
    std::vector<ModelMaterialSlotAssignment> table;
    const std::string material = "[guid=\"" + kBark.ToString() + "\"]";
    EXPECT_FALSE(GameEngine::DecodeModelMaterialSlots("[(\"Bark\", 4294967296, " + material + ")]", table));
    EXPECT_FALSE(GameEngine::DecodeModelMaterialSlots("[(\"Bark\", -1, " + material + ")]", table));
    EXPECT_TRUE(GameEngine::DecodeModelMaterialSlots("[(\"Bark\", 4294967295, " + material + ")]", table));
}

// An assignment follows its slot's name when the file's materials are reordered.
TEST(ModelMaterialSlots, AnAssignmentFollowsItsNameWhenTheFileIsReordered)
{
    const std::vector<std::string> reordered{"Leaves", "Bark"};
    const std::vector<ModelMaterialSlotAssignment> table{Entry("Bark", 0, kBark)};
    const std::vector<GUID> assigned = GameEngine::ResolveModelMaterialSlots("tree.glb", reordered, table);
    ASSERT_EQ(assigned.size(), 2u);
    EXPECT_TRUE(assigned[0].IsNull()) << "Leaves keeps the file's material";
    EXPECT_EQ(assigned[1], kBark);
}

// Among slots that share a name, the stored index decides, and the log names the fix.
TEST(ModelMaterialSlots, ADuplicateSlotNameUsesTheStoredIndex)
{
    const std::vector<std::string> slots{"Bark", "Bark", "Leaves"};
    const std::vector<ModelMaterialSlotAssignment> table{Entry("Bark", 1, kBark)};
    std::vector<GUID> assigned = GameEngine::ResolveModelMaterialSlots("tree.glb", slots, table);
    EXPECT_TRUE(assigned[0].IsNull());
    EXPECT_EQ(assigned[1], kBark);

    const std::vector<ModelMaterialSlotAssignment> stale{Entry("Bark", 7, kBark)};
    const auto staleWarnings =
        WarningsWhile([&] { assigned = GameEngine::ResolveModelMaterialSlots("tree.glb", slots, stale); });
    EXPECT_EQ(assigned[0], kBark) << "an index the name no longer has goes to the first slot of that name";
    EXPECT_TRUE(AnyLineHas(staleWarnings, "more than one material slot named 'Bark'"));
}

// An entry whose slot is not in the file does nothing and says so; it is kept for a rename undone.
TEST(ModelMaterialSlots, AnOrphanDoesNothingAndSaysSo)
{
    const std::vector<std::string> slots{"Trunk", "Leaves"};
    const std::vector<ModelMaterialSlotAssignment> table{Entry("Bark", 0, kBark)};
    std::vector<GUID> assigned;
    const auto warnings = WarningsWhile([&] { assigned = GameEngine::ResolveModelMaterialSlots("tree.glb", slots, table); });
    EXPECT_TRUE(assigned[0].IsNull());
    EXPECT_TRUE(assigned[1].IsNull());
    EXPECT_TRUE(AnyLineHas(warnings,
                           "Model 'tree.glb': slot 'Bark' in assets.model.materialSlots is not in the model file"));
}

// Two entries for one slot: the first wins.
TEST(ModelMaterialSlots, TheFirstOfTwoEntriesForOneSlotWins)
{
    const std::vector<std::string> slots{"Bark"};
    const std::vector<ModelMaterialSlotAssignment> table{Entry("Bark", 0, kBark), Entry("Bark", 0, kStone)};
    std::vector<GUID> assigned;
    const auto warnings = WarningsWhile([&] { assigned = GameEngine::ResolveModelMaterialSlots("tree.glb", slots, table); });
    EXPECT_EQ(assigned[0], kBark);
    EXPECT_TRUE(AnyLineHas(warnings, "slot 'Bark' is assigned twice"));
}
