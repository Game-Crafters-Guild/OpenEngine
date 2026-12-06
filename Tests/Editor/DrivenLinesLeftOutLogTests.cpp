// The editor's log of the lines that a save left out: one line for each document in a session.

#include "Components/Name.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "DrivenFields/DrivenLinesLeftOutLog.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Scene/SceneSchemaRegistry.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{
ECS::EntityHandle AddNamed(ECS::World& world, std::string_view name)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Name component{};
    name.copy(component.value, sizeof(component.value) - 1);
    world.AddComponentImmediate(entity, component);
    return entity;
}

// The lines that a save of a sky's driven sun leaves out, in the order that a save gives them.
std::vector<Scene::DrivenLineLeftOut> SunLines(ECS::EntityHandle sun, ECS::EntityHandle sky)
{
    const ECS::ComponentTypeId skyType = ECS::GetComponentTypeId<Components::SkyEnvironment>();
    return {{"sun", "Light.color", "sky", sun, sky, skyType}, {"sun", "Transform.rotation", "sky", sun, sky, skyType}};
}
} // namespace

// Design driven fields 3a: the first save of a document that leaves out lines logs one line that names the file, the
// driver and the lines. A second save of the document logs nothing, and another document logs its own line.
TEST(DrivenLinesLeftOutLogTests, TheFirstSaveOfADocumentThatLeavesOutLinesLogsThemOnce)
{
    Scene::EnsureBuiltInSchemasRegistered();
    ECS::World world;
    const ECS::EntityHandle sun = AddNamed(world, "Sun");
    const ECS::EntityHandle sky = AddNamed(world, "Sky");
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
    Editor::DrivenLinesLeftOutLog log;

    log.OnDocumentSaved("Scenes/Main.scene", world, {});
    log.OnDocumentSaved("Scenes/Main.scene", world, SunLines(sun, sky));
    log.OnDocumentSaved("Scenes/Main.scene", world, SunLines(sun, sky));
    log.OnDocumentSaved("Scenes/Other.scene", world, SunLines(sun, sky));
    Logger::Log::Flush();

    const std::string sunLines = " without 2 lines that Sky Environment \"Sky\" sets each frame: Light.color and "
                                 "Transform.rotation of \"Sun\".";
    std::vector<std::string> named;
    for (const std::string& line : lines)
    {
        if (line.find(" sets each frame: ") != std::string::npos)
            named.push_back(line);
    }
    ASSERT_EQ(named.size(), 2u);
    EXPECT_NE(named[0].find("Saved \"Main.scene\"" + sunLines), std::string::npos) << named[0];
    EXPECT_NE(named[1].find("Saved \"Other.scene\"" + sunLines), std::string::npos) << named[1];
}
