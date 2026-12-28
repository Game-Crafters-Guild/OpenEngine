// World::Clear() side-table state: the UnresolvedComponentStore, the singletons and the command
// buffers. Entity indices and versions can restart after Clear, so an entry keyed by an old
// EntityHandle must not survive it.

#include "ECS/Entity.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "WorldTestAccess.h"

#include <string>
#include <thread>
#include <utility>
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

    // Without a snapshot, entity indices and versions restart after Clear, so the first entity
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

// After the snapshot one entity is destroyed, a value of the other one is edited, and the path of the asset changes. The
// restore brings back all three, so the next save writes what it wrote then.
TEST(WorldClearStateTest, SnapshotRestoreBringsBackTheSceneDataOfItsTime)
{
    World world;
    const EntityHandle destroyed = world.CreateEntity();
    const EntityHandle edited = world.CreateEntity();
    UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    const std::vector<std::pair<std::string, std::string>> props{{"Height", "2.0"}};
    store.Add(destroyed, PreservedComponent{"Jumpable", props});
    store.Add(edited, PreservedComponent{"Jumpable", props});
    store.NoteUnresolvedReference("guid-text", "Materials/Gone.material");
    const std::vector<uint8_t> snapshot = world.SerializeWorld();
    world.DestroyEntityImmediate(destroyed);
    ASSERT_TRUE(store.SetPropText(edited, "Jumpable", "Height", "3.0"));
    store.NoteUnresolvedReference("guid-text", "Materials/Other.material");

    world.DeserializeWorld(snapshot);

    const UnresolvedComponentStore& restored = *world.TryGetUnresolvedComponents();
    for (const EntityHandle entity : {destroyed, edited})
    {
        const auto kept = restored.Map().find(entity);
        ASSERT_NE(kept, restored.Map().end());
        ASSERT_EQ(kept->second.size(), 1u);
        EXPECT_EQ(kept->second.front().Props, props);
    }
    const std::string* path = restored.FindUnresolvedReference("guid-text");
    ASSERT_NE(path, nullptr);
    EXPECT_EQ(*path, "Materials/Gone.material");
}

// An entity keeps the lines of one component name together: a new line takes the place of the old one of its property.
// Lines in which one entity id names two entities stay apart, because a kept component holds one entity for each id.
TEST(WorldClearStateTest, AKeptComponentTakesTheLinesThatAreAddedUnderItsName)
{
    World world;
    const EntityHandle keeper = world.CreateEntity();
    const EntityHandle first = world.CreateEntity();
    const EntityHandle second = world.CreateEntity();
    UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    store.Add(keeper, {"Jumpable", {{"Height", "2.0"}, {"Target", "door"}}, {{"door", first}}});
    store.Add(keeper, {"jumpable", {{"height", "3.0"}, {"Count", "1"}}, {{"door", first}}});

    const std::vector<PreservedComponent>& kept = store.Map().at(keeper);
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(kept.front().Name, "Jumpable");
    EXPECT_EQ(kept.front().Props, (std::vector<std::pair<std::string, std::string>>{
                                      {"Height", "3.0"}, {"Target", "door"}, {"Count", "1"}}));
    EXPECT_EQ(kept.front().NamedEntities.size(), 1u);

    store.Add(keeper, {"Jumpable", {{"Target", "door"}}, {{"door", second}}});
    ASSERT_EQ(kept.size(), 2u);
    EXPECT_EQ(kept.front().NamedEntities.front().second, first);
}

// One component gives one entity to each id. So a line whose id named no entity stays apart from a line whose id named
// one, in both orders, and also when the id is in a list.
TEST(WorldClearStateTest, AKeptLineWithoutAnEntityStaysApartFromOneThatNamesAnEntityWithItsId)
{
    World world;
    const PreservedComponent named{"Jumpable", {{"Target", "\"door\""}}, {{"door", world.CreateEntity()}}};
    for (const char* value : {"\"door\"", "[\"gate\", \"door\"]"})
    {
        SCOPED_TRACE(value);
        const PreservedComponent without{"Jumpable", {{"Stops", value}}, {}};
        UnresolvedComponentStore& store = world.GetUnresolvedComponents();
        const EntityHandle namedFirst = world.CreateEntity();
        store.Add(namedFirst, named);
        store.Add(namedFirst, without);
        EXPECT_EQ(store.Map().at(namedFirst), (std::vector<PreservedComponent>{named, without}));
        const EntityHandle namedLast = world.CreateEntity();
        store.Add(namedLast, without);
        store.Add(namedLast, named);
        EXPECT_EQ(store.Map().at(namedLast), (std::vector<PreservedComponent>{without, named}));
    }
}

// Two kept components of one name: a save writes the last line of a property, so an edit changes that one.
TEST(WorldClearStateTest, AnEditOfAKeptLineChangesTheLineThatASaveWrites)
{
    World world;
    const EntityHandle keeper = world.CreateEntity();
    UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    store.Add(keeper, {"Jumpable", {{"Height", "2.0"}, {"Target", "\"door\""}}, {{"door", world.CreateEntity()}}});
    store.Add(keeper, {"Jumpable", {{"Height", "3.0"}, {"Goal", "\"door\""}}, {{"door", world.CreateEntity()}}});
    const std::vector<PreservedComponent>& kept = store.Map().at(keeper);
    ASSERT_EQ(kept.size(), 2u);

    ASSERT_TRUE(store.SetPropText(keeper, "Jumpable", "Height", "4.0"));
    EXPECT_EQ(kept[0].Props.front().second, "2.0");
    EXPECT_EQ(kept[1].Props.front().second, "4.0");
    ASSERT_TRUE(store.SetPropText(keeper, "Jumpable", "Target", "\"gate\""));
    EXPECT_EQ(kept[0].Props.back().second, "\"gate\"");
    EXPECT_FALSE(store.SetPropText(keeper, "Jumpable", "Width", "1.0"));
}

// New components take the place of the ones of their name, joined as a load joins them. The other names keep their
// order.
TEST(WorldClearStateTest, ReplacedKeptLinesStayInThePlaceOfTheirName)
{
    World world;
    const EntityHandle keeper = world.CreateEntity();
    UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    store.Add(keeper, {"Jumpable", {{"Height", "2.0"}}});
    store.Add(keeper, {"Climbable", {{"Height", "1.0"}}});

    EXPECT_TRUE(store.Replace(keeper, "jumpable",
                              {{"Jumpable", {{"Height", "3.0"}}}, {"Jumpable", {{"Width", "4.0"}}}}));
    const std::vector<PreservedComponent> expected{{"Jumpable", {{"Height", "3.0"}, {"Width", "4.0"}}},
                                                   {"Climbable", {{"Height", "1.0"}}}};
    EXPECT_EQ(store.Map().at(keeper), expected);
    EXPECT_FALSE(store.Replace(keeper, "Jumpable", {expected[0]}));
    EXPECT_TRUE(store.Replace(keeper, "Jumpable", {}));
    EXPECT_TRUE(store.Replace(keeper, "Climbable", {}));
    EXPECT_FALSE(store.Replace(keeper, "Climbable", {}));
    EXPECT_TRUE(store.Map().empty());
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
