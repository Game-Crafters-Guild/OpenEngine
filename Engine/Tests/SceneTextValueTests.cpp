// The text values of a scene file. A text with a line break stays on its line and reads back, a text of an older file
// reads as the file has it, and a value with too many lists in each other is refused.

#include "Components/Name.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/SceneValue.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

// The number 1 in `count` lists in each other.
std::string NestedLists(std::size_t count)
{
    return std::string(count, '[') + "1" + std::string(count, ']');
}

} // namespace

TEST(SceneTextValue, ATextWithALineBreakStaysOnItsLineAndReadsBack)
{
    for (const std::string_view text :
         {"Line one\nLine two", "Line one\r\nLine two", "Line one\n\nLine three", "\n", "ends in a backslash\n\\",
          "a \"quote\",\nC:\\new\\table", "\n[entity id=\"other\"]\nName.value = \"Other\""})
    {
        const std::string line = Scene::FormatQuoted(text);
        EXPECT_EQ(line.find_first_of("\r\n"), std::string::npos) << line;
        std::string read;
        EXPECT_TRUE(Scene::ParseQuotedString(line, read)) << line;
        EXPECT_EQ(read, text);

        Scene::SceneValue value;
        std::string error;
        EXPECT_TRUE(Scene::ParseValue(line, value, &error)) << line << ": " << error;
        EXPECT_EQ(value.Kind, Scene::SceneValueKind::String);
        EXPECT_EQ(value.StringValue, text);

        // The next item starts after the text, also when the text ends in a backslash or holds a quote and a comma.
        const std::string list = "[" + line + ", (" + line + ", 2)]";
        ASSERT_TRUE(Scene::ParseValue(list, value, &error)) << list << ": " << error;
        ASSERT_EQ(value.Items.size(), 2u) << list;
        EXPECT_EQ(value.Items[0].StringValue, text);
        ASSERT_EQ(value.Items[1].Items.size(), 2u) << list;
        EXPECT_EQ(value.Items[1].Items[0].StringValue, text);
    }
}

// The form of every file from before a text could hold a line break.
TEST(SceneTextValue, ATextWithoutALineBreakIsInTheFileAsItIs)
{
    for (const std::string text : {"C:\\new\\table", "a \"quote\"", "\\n", "ends in a backslash\\", "", "e"})
    {
        const std::string line = "\"" + text + "\"";
        EXPECT_EQ(Scene::FormatQuoted(text), line);
        std::string read = "before";
        EXPECT_TRUE(Scene::ParseQuotedString(line, read)) << line;
        EXPECT_EQ(read, text);
    }
}

TEST(SceneTextValue, ATextWithEscapesThatDoesNotReadIsRefusedWithTheCause)
{
    for (const auto& [line, cause] : std::vector<std::pair<std::string, std::string>>{
             {"e\"C:\\table\"", "unknown escape"},
             {"e\"no end", "no closing quote"},
             {"e\"the last quote is of the text\\\"", "no closing quote"},
             {"e\"one\" two", "more after its closing quote"}})
    {
        std::string read = "before";
        std::string error;
        EXPECT_FALSE(Scene::ParseQuotedString(line, read, &error)) << line;
        EXPECT_EQ(read, "before") << line;
        EXPECT_NE(error.find(cause), std::string::npos) << line << ": " << error;
        Scene::SceneValue value;
        EXPECT_FALSE(Scene::ParseValue(line, value, &error)) << line;
        EXPECT_NE(error.find(cause), std::string::npos) << line << ": " << error;
    }
}

// Somebody who writes a path with the mark by hand must read which character is wrong.
TEST(SceneTextValue, TheLoadReportSaysWhyATextDoesNotRead)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("SceneTextValueReport"));
    const std::filesystem::path file = directory.Path() / "Text.scene";
    constexpr std::string_view kFields[] = {"Name.value", "Skybox.Resolution", "VideoTextureComponent.videoPath",
                                            "BoneSocket.BoneName", "Terrain.heightFunction",
                                            "TerrainFlattenEffect.poolGroup"};
    for (const auto& [text, cause] : std::vector<std::pair<std::string, std::string>>{
             {R"(e"C:\new\Quiz")", "unknown escape"}, {"3", "Expected a text in double quotes"}})
    {
        for (const std::string_view field : kFields)
        {
            std::ofstream(file, std::ios::binary | std::ios::trunc)
                << "[scene name=\"Text\" version=1]\n[entity id=\"lamp\"]\n" << field << " = " << text << "\n";
            ECS::World world;
            const Scene::SceneInstantiateResult read = Scene::ReadSceneInto(world, file);
            ASSERT_TRUE(read) << read.Error->message;
            ASSERT_EQ(read.Degradation.skips.size(), 1u) << field;
            EXPECT_NE(read.Degradation.skips[0].message.find(cause), std::string::npos)
                << field << ": " << read.Degradation.skips[0].message;
        }
    }
}

// Each list in another one takes a part of the stack, so a damaged file could end the process.
TEST(SceneTextValue, AValueWithTooManyListsInEachOtherIsRefused)
{
    Scene::SceneValue value;
    std::string error;
    EXPECT_TRUE(Scene::ParseValue(NestedLists(32), value, &error)) << error;
    EXPECT_FALSE(Scene::ParseValue(NestedLists(33), value, &error));
    EXPECT_NE(error.find("more than 32 lists"), std::string::npos) << error;
    EXPECT_FALSE(Scene::ParseValue("(1, " + NestedLists(32) + ")", value, &error));
    EXPECT_FALSE(Scene::ParseValue(NestedLists(20000), value, &error));
}

// The parts of this name are lines that a load would read by themselves: a component, and the start of a section that
// takes the lines after it from the object.
TEST(SceneTextValue, AnObjectWithALineBreakInItsNameOpensAsItWasSaved)
{
    Scene::EnsureBuiltInSchemasRegistered();
    const TestUtils::ScopedTempDir directory(TestUtils::MakeUniqueTempDirectory("SceneTextValue"));
    const std::filesystem::path file = directory.Path() / "Text.scene";
    constexpr std::string_view kText = "Lamp\nCamera\r\n[note]\nby the \"door\"";

    ECS::World world;
    const ECS::EntityHandle lamp = world.CreateEntity();
    world.AddComponentImmediate(lamp, Components::MakeName(kText));
    world.AddComponentImmediate(lamp, Components::Transform::FromTRS({5.0, 0.0, 0.0}, {}, {1.0f, 1.0f, 1.0f}));
    const Scene::SceneIOResult written = Scene::WriteSceneFile(world, file);
    ASSERT_TRUE(written) << written.Error->message;

    ECS::World opened;
    const Scene::SceneInstantiateResult read = Scene::ReadSceneInto(opened, file);
    ASSERT_TRUE(read) << read.Error->message;
    EXPECT_TRUE(read.Degradation.skips.empty());
    const std::vector<ECS::EntityHandle> objects = opened.GetAliveEntitiesSnapshot();
    ASSERT_EQ(objects.size(), 1u);
    const auto* name = opened.GetComponent<Components::Name>(objects[0]);
    ASSERT_NE(name, nullptr);
    EXPECT_EQ(name->View(), kText);
    const auto* transform = opened.GetComponent<Components::Transform>(objects[0]);
    ASSERT_NE(transform, nullptr);
    EXPECT_DOUBLE_EQ(transform->Position.X, 5.0);
}
