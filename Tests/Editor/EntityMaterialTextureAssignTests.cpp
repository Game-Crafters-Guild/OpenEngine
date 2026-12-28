// The undo step of a texture drop on a mesh, in a project of its own. The mesh has no material, so the first drop makes
// one. A deleted material goes to the system trash, as an editor delete does.
#include "ScopedNewFilesDenied.h"
#include "ScopedProjectSource.h"

#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/TextureDropOnMeshCommand.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <gtest/gtest.h>

namespace
{
using namespace GameEngine;
using Editor::ReplayResult;

class TextureDropOnMeshTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        std::filesystem::create_directories(m_Root.Path() / "Assets");
        ASSERT_NO_FATAL_FAILURE(m_Project.Open(m_Root.Path()));
        m_World.AddComponentImmediate(m_Mesh, Components::MeshRenderer{});

        m_Drop.Do();
        m_Material = MeshMaterial();
        ASSERT_FALSE(m_Material.IsNull()) << "the drop made no material";
        ASSERT_NE(ReadMaterial().find(m_FirstTexture.ToString()), std::string::npos) << ReadMaterial();
    }

    // A material whose file is deleted stays loaded over a change of the project, and the next drop would write to its path.
    void TearDown() override { EngineCore::GetInstance().GetAssetManager().UnloadAsset(m_Material); }

    Editor::TextureDropOnMeshCommand MakeDrop(const GUID& texture)
    {
        return {"Drop Texture", &m_World, m_Mesh, texture, "albedoMap", "", [] {}, nullptr};
    }

    GUID MeshMaterial() const
    {
        return m_World.GetComponent<Components::MeshRenderer>(m_Mesh)->materialAssetGuid.ToGuid();
    }

    std::string ReadMaterial() const
    {
        std::ifstream file(m_File, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    void WriteMaterial(const std::string& text) const { std::ofstream(m_File, std::ios::binary) << text; }

    const TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("ge_texture_drop")};
    const std::filesystem::path m_File = m_Root.Path() / "Assets" / "Materials" / "NewMaterial.material";
    const GUID m_FirstTexture = GUID::Generate();
    ECS::World m_World;
    const ECS::EntityHandle m_Mesh = m_World.CreateEntity();
    Editor::TextureDropOnMeshCommand m_Drop = MakeDrop(m_FirstTexture);
    GUID m_Material;

  private:
    EditorTesting::ScopedProjectSource m_Project;
};
} // namespace

// The user edits the material that the drop made, then undoes and redoes the drop. The undo changes nothing until the
// user agrees. The material then comes back as the user left it, with the same identity.
TEST_F(TextureDropOnMeshTests, AnUndoKeepsTheEditsOfTheMaterialThatTheDropMade)
{
    const std::string edited = ReadMaterial() + "\n";
    WriteMaterial(edited);

    {
        const Editor::HistoryReplayScope asked({});
        EXPECT_EQ(m_Drop.TryUndo(), ReplayResult::Refused);
        EXPECT_EQ(asked.GetStoppingChanges().size(), 1u);
    }
    EXPECT_EQ(ReadMaterial(), edited);
    EXPECT_EQ(MeshMaterial(), m_Material);

    const Editor::HistoryReplayScope agreed({.TakesEachChange = true});
    EXPECT_EQ(m_Drop.TryUndo(), ReplayResult::Written);
    EXPECT_FALSE(std::filesystem::exists(m_File));
    EXPECT_TRUE(MeshMaterial().IsNull());

    EXPECT_EQ(m_Drop.TryRedo(), ReplayResult::Written);
    EXPECT_EQ(ReadMaterial(), edited);
    EXPECT_EQ(MeshMaterial(), m_Material);
    EXPECT_EQ(EngineCore::GetInstance().GetAssetManager().GetRegistry().FindRegisteredGuid(m_File), m_Material);
}

// A texture goes into a slot that the author's file does not name. The undo gives the file its bytes back, so the undo
// step from before the drop still finds the file as it left it. These are the bytes of before the last redo, also after
// a pull. When another program changed the file since the drop, the undo clears only the slot.
TEST_F(TextureDropOnMeshTests, AnUndoOfADropGivesTheMaterialItsBytesBack)
{
    const auto withName = [](std::string text, const std::string& name, const std::string& newName)
    { return text.replace(text.find(name), name.size(), newName); };
    const std::string authored = "{ \"schemaVersion\": 3,\n    \"materialName\": \"Wall\", \"properties\": { } }\n";
    WriteMaterial(authored);
    const GUID texture = GUID::Generate();
    Editor::TextureDropOnMeshCommand drop("Assign Texture", &m_World, m_Mesh, texture, "normalMap", "", [] {}, nullptr);

    drop.Do();
    const std::string dropped = ReadMaterial();
    ASSERT_NE(dropped.find(texture.ToString()), std::string::npos) << dropped;
    EXPECT_EQ(drop.EstimateMemoryBytes(), authored.size());
    drop.Undo();
    EXPECT_EQ(ReadMaterial(), authored);
    drop.Redo();
    EXPECT_EQ(ReadMaterial(), dropped);
    drop.Undo();

    const std::string pulled = withName(authored, "\"Wall\"", "\"Gate\"");
    WriteMaterial(pulled);
    drop.Redo();
    drop.Undo();
    EXPECT_EQ(ReadMaterial(), pulled);

    drop.Redo();
    WriteMaterial(withName(ReadMaterial(), "\"Gate\"", "\"Door\""));
    drop.Undo();
    EXPECT_NE(ReadMaterial().find("\"Door\""), std::string::npos) << "the undo lost the other change";
    EXPECT_EQ(ReadMaterial().find(texture.ToString()), std::string::npos);
}

// Another file takes the material's name while the drop is undone: the redo changes neither that file nor the mesh.
TEST_F(TextureDropOnMeshTests, ARedoWhoseMaterialCannotComeBackChangesNothing)
{
    ASSERT_EQ(m_Drop.TryUndo(), ReplayResult::Written);
    WriteMaterial("another");

    EXPECT_EQ(m_Drop.TryRedo(), ReplayResult::Refused);
    EXPECT_EQ(ReadMaterial(), "another");
    EXPECT_TRUE(MeshMaterial().IsNull()) << "the mesh points at a material that did not come back";
}

// The user drags the material that the drop made to another folder. The undo deletes it there, and the redo brings it
// back there and gives it to the mesh again.
TEST_F(TextureDropOnMeshTests, TheReplaysFindTheMaterialThatTheUserMoved)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const std::filesystem::path moved = m_Root.Path() / "Assets" / "Moved.material";
    std::filesystem::rename(m_File, moved);
    ASSERT_TRUE(assets.RenameAssetPath(m_File, moved));

    EXPECT_EQ(m_Drop.TryUndo(), ReplayResult::Written);
    EXPECT_FALSE(std::filesystem::exists(moved));
    EXPECT_TRUE(MeshMaterial().IsNull());

    EXPECT_EQ(m_Drop.TryRedo(), ReplayResult::Written);
    EXPECT_TRUE(std::filesystem::exists(moved));
    EXPECT_FALSE(std::filesystem::exists(m_File));
    AssetMetadata metadata;
    ASSERT_TRUE(assets.GetRegistry().TryGetAssetMetadata(MeshMaterial(), metadata)) << "the mesh has no material";
    EXPECT_TRUE(std::filesystem::equivalent(metadata.Path, moved)) << metadata.Path.Shown();
}

// The system does not delete the material: on Windows another program holds it, elsewhere its folder is not writable.
TEST_F(TextureDropOnMeshTests, AnUndoThatCannotDeleteTheMaterialKeepsItOnTheMesh)
{
    const std::ifstream held(m_File, std::ios::binary);
    const ScopedNewFilesDenied denied(m_File.parent_path());
    ASSERT_TRUE(held.is_open() && denied.IsDenied());

    EXPECT_EQ(m_Drop.TryUndo(), ReplayResult::Refused);
    EXPECT_TRUE(std::filesystem::exists(m_File));
    EXPECT_EQ(MeshMaterial(), m_Material);
}

// A drop on a mesh that has a material changes only the slot of that material, and so do its undo and its redo.
TEST_F(TextureDropOnMeshTests, AReplayOnAMaterialThatTheDropFoundChangesItsSlot)
{
    const GUID texture = GUID::Generate();
    Editor::TextureDropOnMeshCommand second = MakeDrop(texture);
    second.Do();
    ASSERT_NE(ReadMaterial().find(texture.ToString()), std::string::npos) << ReadMaterial();

    EXPECT_EQ(second.TryUndo(), ReplayResult::Written);
    EXPECT_NE(ReadMaterial().find(m_FirstTexture.ToString()), std::string::npos) << ReadMaterial();
    EXPECT_EQ(MeshMaterial(), m_Material);

    EXPECT_EQ(second.TryRedo(), ReplayResult::Written);
    EXPECT_NE(ReadMaterial().find(texture.ToString()), std::string::npos) << ReadMaterial();
    EXPECT_EQ(MeshMaterial(), m_Material);
}
