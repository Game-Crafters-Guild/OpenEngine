// World::Clear() side-table state: the UnresolvedComponentStore, the singletons and the command
// buffers. Entity indices and versions restart after Clear, so an entry keyed by an old
// EntityHandle must not survive it.

#include "ECS/Entity.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "WorldTestAccess.h"

#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::ECS;

namespace WorldClearStateTestTypes
{
struct ClearProbeSingleton
{
    int Value = 0;
};
} // namespace WorldClearStateTestTypes

TEST(WorldClearStateTest, ClearEmptiesUnresolvedComponentStore)
{
    World world;
    EntityHandle entity = world.CreateEntity();

    world.GetUnresolvedComponents().Add(
        entity, PreservedComponent{"jumpable", {{"height", "2.0"}}});
    world.GetUnresolvedComponents().NoteUnresolvedReference("guid-text", "Materials/Gone.material");
    ASSERT_FALSE(world.GetUnresolvedComponents().Empty());

    world.Clear();

    const UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    ASSERT_NE(store, nullptr);
    EXPECT_TRUE(store->Empty());
    EXPECT_EQ(store->FindUnresolvedReference("guid-text"), nullptr) << "a scene replace starts with no reference paths";
}

TEST(WorldClearStateTest, RecycledHandleDoesNotInheritPreservedComponents)
{
    World world;
    EntityHandle before = world.CreateEntity();
    world.GetUnresolvedComponents().Add(before, PreservedComponent{"jumpable", {}});

    world.Clear();

    // Entity indices and versions restart after Clear, so the first entity
    // created afterwards recycles the exact same packed handle.
    EntityHandle recycled = world.CreateEntity();
    ASSERT_EQ(recycled, before)
        << "precondition: handle must actually be recycled for this test to bite";

    const UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    ASSERT_NE(store, nullptr);
    EXPECT_EQ(store->Map().count(recycled), 0u)
        << "stale preserved component attached to a recycled EntityHandle";
}

TEST(WorldClearStateTest, ClearRemovesSingletons)
{
    using WorldClearStateTestTypes::ClearProbeSingleton;

    World world;
    world.SetSingleton(ClearProbeSingleton{42});
    ASSERT_TRUE(world.HasSingleton<ClearProbeSingleton>());

    world.Clear();

    EXPECT_FALSE(world.HasSingleton<ClearProbeSingleton>());
}

// Each scene load clears the world. A thread that defers a command in every round keeps the one
// command buffer it made in the first round.
TEST(WorldClearStateTest, ClearKeepsTheCallingThreadsCommandBuffer)
{
    constexpr std::size_t kRounds = 8;
    World world;

    std::vector<std::size_t> buffersAfterRound;
    for (std::size_t round = 0; round < kRounds; ++round)
    {
        world.DestroyEntity(world.CreateEntity());
        world.ProcessCommands();
        ASSERT_EQ(world.GetEntityCount(), 0u) << "the deferred destroy was not applied";
        world.Clear();
        buffersAfterRound.push_back(WorldTestAccess::CommandBufferCount(world));
    }

    EXPECT_EQ(buffersAfterRound, std::vector<std::size_t>(kRounds, 1u));
}

// A Clear on another thread leaves a worker's entry for the world valid: the entry names the
// worker's drained buffer, the worker defers into it again, and the next drain applies the command.
TEST(WorldClearStateTest, AWorkerKeepsItsCommandBufferAcrossAClear)
{
    JobSystem::WorkStealingThreadPool jobSystem(1);
    World world(&jobSystem);
    std::thread::id firstThread;
    std::thread::id secondThread;

    const EntityHandle first = world.CreateEntity();
    jobSystem.Submit([&world, &firstThread, first] {
        firstThread = std::this_thread::get_id();
        world.DestroyEntity(first);
    }).Wait();
    world.ProcessCommands();
    ASSERT_EQ(world.GetEntityCount(), 0u);
    world.Clear();

    const EntityHandle second = world.CreateEntity();
    jobSystem.Submit([&world, &secondThread, second] {
        secondThread = std::this_thread::get_id();
        world.DestroyEntity(second);
    }).Wait();
    ASSERT_NE(firstThread, std::this_thread::get_id()) << "precondition: the job ran on a worker";
    ASSERT_EQ(firstThread, secondThread) << "precondition: one worker deferred both commands";

    EXPECT_EQ(WorldTestAccess::CommandBufferCount(world), 1u);
    world.ProcessCommands();
    EXPECT_FALSE(world.IsValid(second));
    EXPECT_EQ(world.GetEntityCount(), 0u);
}

// A snapshot restore (leaving play mode, a snapshot undo or redo) brings back the same document with
// the same handles, so its unresolved scene data must come back with it: the next save writes it.
// An entity the snapshot does not hold loses its entries, since its handle may be reused.
TEST(WorldClearStateTest, SnapshotRestoreKeepsUnresolvedSceneData)
{
    World world;
    const EntityHandle kept = world.CreateEntity();
    world.GetUnresolvedComponents().Add(kept, PreservedComponent{"jumpable", {{"height", "2.0"}}});
    world.GetUnresolvedComponents().AddField(kept, PreservedField{"SplineFence", "SpanGrade", "Cantilevered"});
    world.GetUnresolvedComponents().NoteUnresolvedReference("guid-text", "Materials/Gone.material");
    const std::vector<uint8_t> snapshot = world.SerializeWorld();

    const EntityHandle later = world.CreateEntity();
    world.GetUnresolvedComponents().Add(later, PreservedComponent{"jumpable", {}});

    world.DeserializeWorld(snapshot);

    const UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    ASSERT_NE(store, nullptr);
    EXPECT_EQ(store->Map().count(kept), 1u) << "preserved component lost by the restore";
    EXPECT_NE(store->FieldsFor(kept), nullptr) << "preserved field lost by the restore";
    const std::string* path = store->FindUnresolvedReference("guid-text");
    ASSERT_NE(path, nullptr) << "reference path lost by the restore";
    EXPECT_EQ(*path, "Materials/Gone.material");
    EXPECT_EQ(store->Map().count(later), 0u) << "an entity the snapshot does not hold kept its entries";
}
