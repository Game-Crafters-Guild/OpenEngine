// set_component's entity values: the text of a live entity, or JSON null, which clears the link and is
// what get_entity_components shows for an unset field.

#include "DebugServer/Components/FieldValueReaders.h"

#include "ECS/Entity.h"

#include <gtest/gtest.h>

#include <string>

using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Editor::ReadEntityFieldValue;
using nlohmann::json;

TEST(EntityFieldValueTest, ALiveEntitysTextSetsTheLink)
{
    World world;
    const EntityHandle light = world.CreateEntity();
    EntityHandle out;
    std::string error;
    ASSERT_TRUE(ReadEntityFieldValue(json(light.ToString()), "SunLight", world, out, error)) << error;
    EXPECT_EQ(out, light);
}

TEST(EntityFieldValueTest, TheUnsetValueClearsTheLink)
{
    World world;
    const EntityHandle light = world.CreateEntity();
    std::string error;

    EntityHandle fromNull = light;
    ASSERT_TRUE(ReadEntityFieldValue(json(nullptr), "SunLight", world, fromNull, error)) << error;
    EXPECT_FALSE(fromNull.IsValid());
}

TEST(EntityFieldValueTest, ANumberIsRefusedWithTheTextItTakes)
{
    World world;
    const EntityHandle light = world.CreateEntity();
    EntityHandle out = light;
    std::string error;

    EXPECT_FALSE(ReadEntityFieldValue(json(light.Bits()), "SunLight", world, out, error));
    EXPECT_NE(error.find("SunLight takes the entity's text as get_scene_hierarchy returns it"), std::string::npos)
        << error;
    EXPECT_NE(error.find("null clears the field"), std::string::npos) << error;
    EXPECT_EQ(out, light) << "a refused value leaves the link alone";
}

TEST(EntityFieldValueTest, TheTextOfNoLiveEntityIsRefusedWithTheReason)
{
    World world;
    const EntityHandle light = world.CreateEntity();
    EntityHandle out = light;
    std::string error;

    const EntityHandle stale(light.Index, static_cast<GameEngine::ECS::EntityVersion>(light.Version + 1));
    EXPECT_FALSE(ReadEntityFieldValue(json(stale.ToString()), "SunLight", world, out, error));
    EXPECT_NE(error.find("no live entity is \"" + stale.ToString() + "\""), std::string::npos) << error;
    EXPECT_FALSE(ReadEntityFieldValue(json(EntityHandle{}.ToString()), "SunLight", world, out, error));
    EXPECT_NE(error.find("SunLight takes a live entity, or null to clear it"), std::string::npos) << error;
    EXPECT_EQ(out, light) << "a refused value leaves the link alone";
}
