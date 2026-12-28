// An entity that lost its last component has no row in a table. It stays, and can get components again.

#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "LogCapture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::ECS;

namespace EntityWithoutComponentsTestTypes
{
struct Door
{
    int32_t Angle = 0;
};
} // namespace EntityWithoutComponentsTestTypes

namespace
{
using EntityWithoutComponentsTestTypes::Door;

std::vector<int32_t> ReadDoors(World& world)
{
    std::vector<int32_t> angles;
    world.Query<Read<Door>>().Each([&angles](EntityHandle, const Door& door) { angles.push_back(door.Angle); });
    return angles;
}

// What `change` writes to the log, from a warning on. A first line shows that the capture works.
std::vector<std::string> LogOf(const std::function<void()>& change)
{
    const std::string first = "the capture works";
    std::vector<std::string> lines;
    {
        const TestLog::ScopedLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("{}", first);
        change();
        Logger::Log::Flush();
    }
    if (lines.empty() || lines.front() != first)
        return {"the capture does not work"};
    lines.erase(lines.begin());
    return lines;
}
} // namespace

TEST(EntityWithoutComponentsTest, TheLastComponentGoesWithoutAnError)
{
    World world;
    const EntityHandle door = world.CreateHandle(Door{1});
    const EntityHandle other = world.CreateHandle(Door{2});
    EntityHandle copy;
    EXPECT_EQ(LogOf([&]
                    {
                        world.RemoveComponentImmediate<Door>(door);
                        world.RemoveComponentImmediate<Door>(door);
                        copy = world.CloneEntityBytes(door);
                    }),
              std::vector<std::string>{});
    EXPECT_TRUE(world.IsValid(copy));
    EXPECT_TRUE(world.IsValid(door));
    EXPECT_EQ(ReadDoors(world), std::vector<int32_t>{2});

    world.AddComponentImmediate(door, Door{3});
    EXPECT_EQ(ReadDoors(world), (std::vector<int32_t>{2, 3}));
    EXPECT_EQ(world.GetComponent<Door>(other)->Angle, 2);
}

// The tag of an entity that is off can be the last component.
TEST(EntityWithoutComponentsTest, AnEntityWithNothingElseIsSwitchedOnWithoutAnError)
{
    World world;
    const EntityHandle door = world.CreateHandle(Door{1});
    world.SetEntityEnabledImmediate(door, false);
    world.RemoveComponentImmediate<Door>(door);
    ASSERT_TRUE(world.HasComponent<Disabled>(door));
    EXPECT_EQ(LogOf([&] { world.SetEntityEnabledImmediate(door, true); }), std::vector<std::string>{});
    EXPECT_FALSE(world.HasComponent<Disabled>(door));
    EXPECT_TRUE(world.SetEntityEnabledImmediate(door, false)) << "it can be switched off again";
}

// A prune deletes each archetype whose table is empty. It cannot tell whether an entity is in an archetype without a table.
TEST(EntityWithoutComponentsTest, AnEntityWithoutComponentsOutlivesAPrune)
{
    World world;
    const EntityHandle door = world.CreateHandle(Door{1});
    world.RemoveComponentImmediate<Door>(door);
    world.PruneEmptyArchetypes();
    const std::vector<Archetype*> kept = world.GetAllArchetypes();
    ASSERT_NE(std::ranges::find(kept, world.GetEntityArchetype(door)), kept.end()) << "its archetype is gone";
    world.AddComponentImmediate(door, Door{4});
    EXPECT_EQ(ReadDoors(world), std::vector<int32_t>{4});
}

// Its value would be lost, so this is a mistake of the caller.
TEST(EntityWithoutComponentsTest, AComponentThatTheWorldDoesNotKnowIsStillAnError)
{
    World world;
    ComponentSignature unknown;
    unknown.Add(ComponentTypeId{77});
    EXPECT_EQ(LogOf([&] { (void)world.CreateFromSignatureHandle(unknown); }),
              std::vector<std::string>{"[ECS] Archetype::AddEntityUnsafe called without table"});
}
