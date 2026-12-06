// A scene saved with the editor camera 300 km from the world origin reads the camera back as the same doubles, as
// at the origin: the [editor_camera] section writes each position axis as the shortest decimal of its double.

#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <filesystem>

using namespace GameEngine;

namespace
{

class SceneEditorCamera : public testing::Test
{
protected:
    TestUtils::ScopedTempDir m_Directory{TestUtils::MakeUniqueTempDirectory("SceneEditorCamera")};
};

} // namespace

TEST_F(SceneEditorCamera, ASavedSceneKeepsTheCameraPositionAsTheSameDouble)
{
    // The world origin, and 300 km out in X and Z, with offsets that are no binary fraction. The X axis 300 km out
    // needs 16 significant digits, so a writer that keeps fewer digits fails.
    const Mathematics::WorldPosition positions[] = {{0.0123, 12.3456, 0.0123},
                                                    {300000.0 + 1.0 / 3.0, 12.3456, -299999.9877}};
    for (const Mathematics::WorldPosition& position : positions)
    {
        Scene::SceneEditorCamera saved{};
        saved.Position = position;
        saved.YawDeg = 37.0f;
        ECS::World world;
        world.CreateEntity();
        const std::filesystem::path path = m_Directory.Path() / "camera.scene";
        Scene::SceneWriteOptions options;
        options.editorCamera = &saved;
        ASSERT_TRUE(Scene::WriteSceneFile(world, path, options));

        const Scene::SceneReadResult read = Scene::ReadSceneDocument(path);
        ASSERT_TRUE(read) << read.Error->message;
        ASSERT_TRUE(read.Document.EditorCamera.has_value());
        EXPECT_EQ(read.Document.EditorCamera->Position.X, position.X);
        EXPECT_EQ(read.Document.EditorCamera->Position.Y, position.Y);
        EXPECT_EQ(read.Document.EditorCamera->Position.Z, position.Z);
        EXPECT_FLOAT_EQ(read.Document.EditorCamera->YawDeg, 37.0f);
    }
}
