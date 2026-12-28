#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Editor/DragDropPayloads.h"
#include "Graph/GraphModel.h"
#include "Graph/GraphPort/GraphPortDropSlot.h"
#include "Types/PathUtils.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/Interaction/Payload.h"

#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

// A drop makes the texture path relative through the engine's asset manager, so the drop tests run on the shared
// editor engine.
class GraphPortDropSlotSamplerNameTests : public EditorTesting::SharedEditorEngineTest
{
};

} // namespace

TEST(GraphPortDropSlotTests, HashNodeIdIsStableAndNeverZero)
{
    const std::vector<std::string> ids = {"node-b", "node-a", "node-c"};
    const UI::Interaction::ItemId hashB = GraphPortDropSlot::HashNodeId(ids[0]);
    const UI::Interaction::ItemId hashA = GraphPortDropSlot::HashNodeId(ids[1]);
    const UI::Interaction::ItemId hashC = GraphPortDropSlot::HashNodeId(ids[2]);

    std::vector<std::string> reordered = {ids[2], ids[0], ids[1]};
    EXPECT_EQ(hashB, GraphPortDropSlot::HashNodeId(reordered[1]));
    EXPECT_EQ(hashA, GraphPortDropSlot::HashNodeId(reordered[2]));
    EXPECT_EQ(hashC, GraphPortDropSlot::HashNodeId(reordered[0]));

    EXPECT_NE(hashA, 0u);
    EXPECT_NE(hashB, 0u);
    EXPECT_NE(hashC, 0u);
    EXPECT_NE(GraphPortDropSlot::HashNodeId({}), 0u);
    EXPECT_EQ(GraphPortDropSlot::HashNodeId("node-a"), hashA);
    EXPECT_NE(GraphPortDropSlot::HashNodeId("node_0"), 1u);
    EXPECT_NE(GraphPortDropSlot::HashNodeId("node_1"), 2u);
}

// The id is the 64-bit FNV-1a of the id's bytes. The values come from a reference
// FNV-1a computed apart from the engine; a byte over 127 hashes as an unsigned byte.
TEST(GraphPortDropSlotTests, HashNodeIdIsTheFnv1a64OfTheIdBytes)
{
    EXPECT_EQ(GraphPortDropSlot::HashNodeId({}), 14695981039346656037ull);
    EXPECT_EQ(GraphPortDropSlot::HashNodeId("node-a"), 16615780970300754771ull);
    EXPECT_EQ(GraphPortDropSlot::HashNodeId("n\xC3\xA9ud"), 17418286493562858692ull);
    EXPECT_EQ(GraphPortDropSlot::HashNodeId(std::string("a\0b", 3)), 16560467112517592754ull);
}

TEST(GraphPortDropSlotTests, HitTestDropTargetReturnsStableHash)
{
    GraphPortDropSlot slot;
    UI::Interaction::DropHit unbound{};
    EXPECT_FALSE(slot.HitTestDropTarget(8.0f, 12.0f, unbound));

    slot.Bind("stable-node", nullptr, {}, {});
    UI::Interaction::DropHit hit{};
    EXPECT_TRUE(slot.HitTestDropTarget(8.0f, 12.0f, hit));
    EXPECT_EQ(hit.TargetId, GraphPortDropSlot::HashNodeId("stable-node"));
    EXPECT_EQ(hit.Location, UI::Interaction::DropLocation::OnItem);
    EXPECT_NE(hit.TargetId, 0u);

    slot.Unbind();
    UI::Interaction::DropHit afterUnbind{};
    EXPECT_FALSE(slot.HitTestDropTarget(8.0f, 12.0f, afterUnbind));
}

// The sampler name comes from the file stem: ASCII letters, digits and '_' stay, a run of other characters becomes one
// '_', or none after a '_'; every '_' at the end goes, an empty name becomes "texture", and a leading digit gets "tex_".
TEST_F(GraphPortDropSlotSamplerNameTests, ADroppedTextureNamesTheSamplerFromTheFileStem)
{
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("drop_slot_sampler_name"));
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"Brick01.png", "Brick01"},
        {"rock - face.png", "rock_face"},
        {"moss!!.png", "moss"},
        {"!!.png", "texture"},
        {"4k_albedo.png", "tex_4k_albedo"},
    };
    for (const auto& [fileName, samplerName] : cases)
    {
        const std::filesystem::path file = folder.Path() / fileName;
        ASSERT_TRUE(std::ofstream(file).good()) << file.string();

        Graph::Model model;
        Graph::Node node;
        node.Id = "sample";
        node.TypeId = "SampleTexture2D";
        model.Nodes.push_back(node);

        GraphPortDropSlot slot;
        slot.Bind(node.Id, &model, {}, {});
        UI::Interaction::DropRequest request{};
        request.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{file}, {}, false});
        ASSERT_TRUE(slot.CanDrop(request).Allowed) << fileName;
        slot.PerformDrop(request);

        EXPECT_EQ(model.Nodes.front().Parameters.GetString("texture", ""), samplerName) << fileName;
    }
}

// A dropped texture's path is stored as UTF-8 text: a file in a folder whose name holds a Greek and a Hebrew letter,
// which no single-byte code page holds together, is stored by that text, and the drop does not throw.
TEST_F(GraphPortDropSlotSamplerNameTests, ADroppedTextureInAFolderWithLettersOfTwoScriptsStoresItsPathAsUtf8)
{
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("drop_slot_utf8_path"));
    const std::filesystem::path file = folder.Path() / PathFromUtf8("\xCE\xA9\xD7\x90") / "Brick01.png";
    std::filesystem::create_directories(file.parent_path());
    ASSERT_TRUE(std::ofstream(file).good());

    Graph::Model model;
    Graph::Node node;
    node.Id = "sample";
    node.TypeId = "SampleTexture2D";
    model.Nodes.push_back(node);
    GraphPortDropSlot slot;
    slot.Bind(node.Id, &model, {}, {});
    UI::Interaction::DropRequest request{};
    request.payload = UI::Interaction::DragPayload::Create(Editor::AssetPathsDragPayload{{file}, {}, false});

    EXPECT_NO_THROW(slot.PerformDrop(request));
    std::string expected;
    if (!AssetRegistry::TryComputeCanonicalRelativePath(EngineCore::GetInstance().GetAssetManager().GetAssetRoot(), file,
                                                        expected))
        expected = PathToUtf8(file);
    EXPECT_EQ(model.Nodes.front().Parameters.GetString("texturePath", ""), expected);
    EXPECT_EQ(model.Nodes.front().Parameters.GetString("texture", ""), "Brick01");
}
