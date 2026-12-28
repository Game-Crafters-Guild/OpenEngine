// The text of a scene file against the text that a save would write now: only the objects count.

#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/KeptSceneLines.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneTextDifference.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>

using namespace GameEngine;

namespace
{

// The object "Lamp" is in a file with the state of the editor and with a comment at the end.
class SceneTextDifference : public testing::Test
{
protected:
    void SetUp() override
    {
        m_World.AddComponentImmediate(m_Lamp, Components::MakeName("Lamp"));
        m_World.AddComponentImmediate(m_Lamp, Components::Transform{});
        Scene::SceneEditorCamera camera;
        camera.YawDeg = 37.0f;
        const Scene::SceneHierarchyUi rows{.expandedSceneEntityTags = {"lamp"}, .selectionSceneEntityTagsOrdered = {"lamp"}};
        Scene::SceneWriteOptions options;
        options.editorCamera = &camera;
        options.hierarchyUi = &rows;
        ASSERT_TRUE(Scene::WriteSceneFile(m_World, m_File, options));
        std::ofstream(m_File, std::ios::binary | std::ios::app) << "\n; a note\n";
        std::ifstream in(m_File, std::ios::binary);
        m_Text.assign(std::istreambuf_iterator<char>(in), {});
        m_Kept = Scene::ReadKeptSceneLines(m_File, nullptr).value_or(Scene::KeptSceneLines{});
        ASSERT_NE(m_Kept.Text.find("a note"), std::string::npos);
    }

    std::optional<Scene::SceneTextDifference> Compare(const std::filesystem::path& file)
    {
        return Scene::FindUnsavedChange(m_World, file, m_Text, m_Kept, {});
    }

    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("SceneTextDifference")};
    const std::filesystem::path m_File = m_Directory.Path() / "House.scene";
    ECS::World m_World;
    const ECS::EntityHandle m_Lamp = m_World.CreateEntity();
    std::string m_Text;
    Scene::KeptSceneLines m_Kept;
};

} // namespace

TEST_F(SceneTextDifference, TheStateOfTheEditorAndTheNameOfTheFileAreNoChange)
{
    const std::optional<Scene::SceneTextDifference> same = Compare(m_File);
    EXPECT_FALSE(same) << same->Section << " " << same->LineInFile << " | " << same->LineInSave << " | " << same->NoSave;
    EXPECT_FALSE(Compare(m_Directory.Path() / "Cottage.scene")) << "the file has a new name, and its objects are the same";
}

TEST_F(SceneTextDifference, AChangeNamesTheObjectAndTheField)
{
    m_World.GetComponentForWrite<Components::Transform>(m_Lamp)->Position.X = 77.0;
    const std::optional<Scene::SceneTextDifference> moved = Compare(m_File);
    ASSERT_TRUE(moved);
    EXPECT_EQ(moved->Section, "[entity id=\"lamp\"]");
    EXPECT_NE(moved->LineInSave.find("Transform.position"), std::string::npos) << moved->LineInSave;
    EXPECT_NE(moved->LineInSave.find("77"), std::string::npos) << moved->LineInSave;
    EXPECT_EQ(moved->LineInFile.find("77"), std::string::npos) << moved->LineInFile;
}

// A comparison gives no id to a new object: the next save chooses it.
TEST_F(SceneTextDifference, ANewObjectIsAChangeAndGetsNoId)
{
    const ECS::EntityHandle stove = m_World.CreateEntity();
    m_World.AddComponentImmediate(stove, Components::MakeName("Stove"));
    const std::optional<Scene::SceneTextDifference> added = Compare(m_File);
    ASSERT_TRUE(added);
    EXPECT_EQ(added->LineInSave, "[entity id=\"stove\"]");
    EXPECT_FALSE(m_World.HasComponent<Components::SceneEntityTag>(stove));
}
