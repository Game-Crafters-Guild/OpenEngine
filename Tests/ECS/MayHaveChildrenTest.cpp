// World::MayHaveChildren: a "no" is never wrong. A walk that trusts a wrong "no" leaves a child behind.

#include <gtest/gtest.h>

#include "Components/Hierarchy.h"
#include "ECS/AutoRegistration.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Memory/AllocationCountScope.h"
#include "TestComponents.h"

#include <cstddef>
#include <cstdint>

using namespace GameEngine::ECS;
using GameEngine::Components::Parent;
using GameEngine::ECS::test::Position;
using GameEngine::Memory::AllocationCountScope;
using GameEngine::Memory::CountWindow;

namespace
{

void SetParentRelation(World& world)
{
    AutoComponentRegistrar<Parent>::EnsureRegistered();
    world.SetParentRelation(GetComponentTypeId<Parent>(), static_cast<uint32>(offsetof(Parent, Entity)));
}

EntityHandle MakeNode(World& world)
{
    return world.CreateHandle(Position{});
}

} // namespace

TEST(MayHaveChildren, IsTrueWhileTheWorldHasNoParentRelation)
{
    World world;
    EXPECT_TRUE(world.MayHaveChildren(MakeNode(world)));
}

TEST(MayHaveChildren, SeesEachLinkThatComesBetweenTwoQuestions)
{
    World world;
    SetParentRelation(world);
    const EntityHandle first = MakeNode(world);
    const EntityHandle second = MakeNode(world);
    const EntityHandle third = MakeNode(world);
    const EntityHandle child = MakeNode(world);
    EXPECT_FALSE(world.MayHaveChildren(first));

    world.AddComponentImmediate(child, Parent{first});
    EXPECT_TRUE(world.MayHaveChildren(first)) << "a new link";
    EXPECT_FALSE(world.MayHaveChildren(second));

    world.AddComponentImmediate(child, Parent{second});
    EXPECT_TRUE(world.MayHaveChildren(second)) << "a second write to the same link, with no row change";
    EXPECT_FALSE(world.MayHaveChildren(third));

    world.AddComponent(MakeNode(world), Parent{third});
    world.ProcessCommands();
    EXPECT_TRUE(world.MayHaveChildren(third)) << "a link from the playback of the commands";
}

// A crate that goes takes its part with it, also when the part is switched off.
TEST(MayHaveChildren, CountsAChildThatIsOff)
{
    World world;
    SetParentRelation(world);
    const EntityHandle crate = MakeNode(world);
    const EntityHandle part = world.CreateHandle(Position{}, Parent{crate});
    ASSERT_TRUE(world.SetEntityEnabledImmediate(part, false));
    EXPECT_TRUE(world.MayHaveChildren(crate));
}

TEST(MayHaveChildren, SeesAWriteThroughAPointerThatIsOlderThanTheQuestion)
{
    World world;
    SetParentRelation(world);
    const EntityHandle first = MakeNode(world);
    const EntityHandle second = MakeNode(world);
    const EntityHandle third = MakeNode(world);
    const EntityHandle child = world.CreateHandle(Position{}, Parent{first});

    Parent* link = world.GetComponentForWrite<Parent>(child);
    ASSERT_NE(link, nullptr);
    EXPECT_FALSE(world.MayHaveChildren(second));
    link->Entity = second;
    EXPECT_TRUE(world.MayHaveChildren(second)) << "the question that follows";

    EXPECT_FALSE(world.MayHaveChildren(third));
    link->Entity = third;
    MakeNode(world); // The row change ends the pointer.
    EXPECT_TRUE(world.MayHaveChildren(third)) << "the first question after the row change";
}

// The second scene stamps its chunks as often as the first one did.
TEST(MayHaveChildren, SeesTheLinksOfTheNextSceneInTheSameWorld)
{
    World world;
    SetParentRelation(world);
    const auto makeScene = [&world](bool isSecondTheParent)
    {
        const EntityHandle first = MakeNode(world);
        const EntityHandle second = MakeNode(world);
        world.CreateHandle(Position{}, Parent{isSecondTheParent ? second : first});
        MakeNode(world);
        return second;
    };
    EXPECT_FALSE(world.MayHaveChildren(makeScene(false)));
    world.Clear();
    EXPECT_TRUE(world.MayHaveChildren(makeScene(true)));
}

// A game that spawns and removes an object with a part in each frame.
TEST(MayHaveChildren, AsksNoMemoryInASteadyFrameAndForgetsTheParentsThatAreGone)
{
    constexpr int kFrames = 3000;
    World world;
    SetParentRelation(world);
    const EntityHandle crate = MakeNode(world);
    EXPECT_FALSE(world.MayHaveChildren(crate));

    EntityHandle firstRoot;
    std::uint64_t requests = 0;
    for (int frame = 0; frame < kFrames; ++frame)
    {
        const EntityHandle root = MakeNode(world);
        const EntityHandle part = world.CreateHandle(Position{}, Parent{root});
        if (frame == 0)
            firstRoot = root;
        bool hasRootChildren = false;
        bool hasCrateChildren = true;
        {
            AllocationCountScope scope(CountWindow::ThisThread);
            hasRootChildren = world.MayHaveChildren(root);
            hasCrateChildren = world.MayHaveChildren(crate);
            requests += scope.Count();
        }
        ASSERT_TRUE(hasRootChildren) << "frame " << frame;
        ASSERT_FALSE(hasCrateChildren) << "frame " << frame;
        world.DestroyEntityImmediate(part);
        world.DestroyEntityImmediate(root);
    }
    EXPECT_EQ(requests, 0u);
    EXPECT_FALSE(world.MayHaveChildren(firstRoot)) << "the set grows with each parent that was ever there";
}
