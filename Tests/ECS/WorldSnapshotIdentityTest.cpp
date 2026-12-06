#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"

#include <gtest/gtest.h>

#include <functional>
#include <vector>

namespace
{
using namespace GameEngine::ECS;
struct SnapshotValue { int Value = 0; };
struct SnapshotReference { EntityHandle Target; };
struct SnapshotGenerated { int Value = 0; static constexpr bool NotInWorldSnapshot = true; };

TEST(WorldSnapshotIdentity, PreservesSparseHandlesAndReusedGenerations)
{
    World world(nullptr);
    const auto old = world.CreateHandle(SnapshotValue{1});
    const auto hole = world.CreateHandle(SnapshotValue{2});
    const auto sibling = world.CreateHandle(SnapshotValue{3});
    world.DestroyEntityImmediate(old);
    const auto reused = world.CreateHandle(SnapshotValue{4});
    ASSERT_EQ(reused.Index, old.Index);
    ASSERT_NE(reused.Version, old.Version);
    world.DestroyEntityImmediate(hole);
    const auto snapshot = world.SerializeWorld();
    const auto generation = world.GetLifecycleResetGeneration();

    world.DestroyEntityImmediate(reused);
    world.DeserializeWorld(snapshot);

    ASSERT_TRUE(world.IsValid(reused));
    ASSERT_TRUE(world.IsValid(sibling));
    EXPECT_FALSE(world.IsValid(old));
    EXPECT_FALSE(world.IsValid(hole));
    EXPECT_EQ(world.GetComponent<SnapshotValue>(reused)->Value, 4);
    EXPECT_EQ(world.GetComponent<SnapshotValue>(sibling)->Value, 3);
    EXPECT_NE(world.GetLifecycleResetGeneration(), generation);
}

TEST(WorldSnapshotIdentity, ARestoreKeepsTheRunItWasTakenInAndAnyOtherStartsANewOne)
{
    World world(nullptr);
    world.CreateHandle(SnapshotValue{1});
    const auto epoch = world.GetEntityHandleEpoch();
    const auto snapshot = world.SerializeWorld();

    world.DeserializeWorld(snapshot);
    EXPECT_EQ(world.GetEntityHandleEpoch(), epoch) << "an in-place restore kept the handles but left their run";

    world.Clear();
    const auto replaced = world.GetEntityHandleEpoch();
    EXPECT_NE(replaced, epoch);
    world.DeserializeWorld(snapshot);
    EXPECT_NE(world.GetEntityHandleEpoch(), epoch) << "a run the world had left came back with handles it may reissue";
    EXPECT_NE(world.GetEntityHandleEpoch(), replaced);
}

// Within one run no handle is issued twice: a restore keeps every slot past the versions it
// issued since the snapshot, whether the slot is free in the snapshot, new since it, or holds
// an entity the snapshot brings back.
TEST(WorldSnapshotIdentity, ARestoreNeverReissuesAHandleOfItsRun)
{
    World world(nullptr);
    const auto kept = world.CreateHandle(SnapshotValue{1});
    const auto freed = world.CreateHandle(SnapshotValue{2});
    world.DestroyEntityImmediate(freed);
    const auto snapshot = world.SerializeWorld();

    const auto reused = world.CreateHandle(SnapshotValue{3}); // the snapshot's free slot
    const auto appended = world.CreateHandle(SnapshotValue{4}); // a slot the snapshot does not have
    world.DestroyEntityImmediate(kept);
    const auto replacing = world.CreateHandle(SnapshotValue{5}); // the slot of an entity the snapshot holds
    ASSERT_EQ(reused.Index, freed.Index);
    ASSERT_EQ(replacing.Index, kept.Index);
    const std::vector<EntityHandle> issuedAfter = {reused, appended, replacing};

    world.DeserializeWorld(snapshot);
    ASSERT_TRUE(world.IsValid(kept));
    for (const auto handle : issuedAfter)
        EXPECT_FALSE(world.IsValid(handle));
    world.DestroyEntityImmediate(kept);
    for (int i = 0; i < 4; ++i)
    {
        const auto created = world.CreateEntity();
        for (const auto handle : issuedAfter)
            EXPECT_NE(created, handle) << "a handle issued before the restore was issued again";
    }
}

// The editor's redo of a create revives the handle its undo parked. After an undo and a redo of
// an earlier snapshot command, that handle's slot is on the free list again: the revive takes it
// off, so the next create takes another slot.
TEST(WorldSnapshotIdentity, RedoingACreateAfterASnapshotRedoKeepsItsSlot)
{
    World world(nullptr);
    world.CreateHandle(SnapshotValue{1});
    const auto before = world.SerializeWorld();
    world.CreateHandle(SnapshotValue{2}); // the stroke
    const auto after = world.SerializeWorld();
    const auto created = world.CreateHandle(SnapshotValue{3}); // a create command
    world.DestroyEntityImmediatePreserveHandle(created); // its undo
    world.DeserializeWorld(before); // the snapshot command's undo
    world.DeserializeWorld(after); // its redo

    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(created)); // the create's redo
    const auto next = world.CreateEntity();

    EXPECT_TRUE(world.IsValid(created));
    EXPECT_NE(next.Index, created.Index) << "a create took the slot of a live entity";
    EXPECT_EQ(world.GetEntityCount(), 4u);
}

// A handle issued after a snapshot, parked by a preserve-handle destroy and revived after the
// snapshot is restored, is the only entity its slot ever held in the run: it comes back alive
// and its slot leaves the free list.
TEST(WorldSnapshotIdentity, ReviveOfAHandleIssuedAfterTheSnapshotLeavesTheFreeList)
{
    World world(nullptr);
    const auto kept = world.CreateHandle(SnapshotValue{1});
    const auto snapshot = world.SerializeWorld();
    const auto issued = world.CreateHandle(SnapshotValue{2});
    world.DestroyEntityImmediatePreserveHandle(issued);
    world.DeserializeWorld(snapshot);

    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(issued));
    const auto next = world.CreateEntity();

    EXPECT_TRUE(world.IsValid(kept));
    EXPECT_TRUE(world.IsValid(issued));
    EXPECT_TRUE(world.IsValid(next));
    EXPECT_NE(next.Index, issued.Index) << "a create took the slot of a live entity";
    EXPECT_EQ(world.GetEntityCount(), 3u);
}

// Whichever way a slot reaches the free list (a destroy, a restore that frees it, a restore after
// a Clear) and leaves it (a create, a revive), a revive takes exactly that slot and no create
// takes a live one, while the other free slots keep their order.
TEST(WorldSnapshotIdentity, ARevivedSlotLeavesTheFreeListWhicheverWayItGotThere)
{
    World world(nullptr);
    const auto expectNoCreateTakes = [&world](EntityHandle live, int creates) {
        for (int i = 0; i < creates; ++i)
            EXPECT_NE(world.CreateEntity().Index, live.Index) << "a create took the slot of a live entity";
        EXPECT_TRUE(world.IsValid(live));
    };

    // A destroy pushes the slot; the revive takes it back.
    const auto destroyed = world.CreateEntity();
    const auto other = world.CreateEntity();
    world.DestroyEntityImmediate(other);
    world.DestroyEntityImmediate(destroyed);
    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(destroyed));
    EXPECT_EQ(world.CreateEntity().Index, other.Index) << "the revive disturbed the other free slot";
    expectNoCreateTakes(destroyed, 2);

    // Every create path pops the slot off the free list; the editor's delete and its undo then
    // leave the list alone. A pop that kept the slot marked would send the revive searching for
    // an index the list no longer holds.
    const std::function<EntityHandle()> creates[] = {
        [&world] { return world.CreateEntity(); },
        [&world] { return world.CreateHandle(SnapshotValue{3}); },
        [&world] { return world.CreateBatchHandle(1).front(); },
        [&world] {
            // CreateDirect takes a slot itself only in bulk mode; otherwise it is CreateEntity.
            world.BeginBulkOperations();
            const auto created = world.CreateDirect();
            world.EndBulkOperations();
            return created;
        },
    };
    for (const auto& create : creates)
    {
        const auto freed = world.CreateEntity();
        world.DestroyEntityImmediate(freed);
        const auto popped = create();
        ASSERT_EQ(popped.Index, freed.Index) << "the create did not take the free slot";
        world.DestroyEntityImmediatePreserveHandle(popped);
        ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(popped));
        expectNoCreateTakes(popped, 2);
    }

    // A restore frees a slot past the snapshot's, and a create pops it.
    const auto beforeLater = world.SerializeWorld();
    world.CreateEntity();
    world.DeserializeWorld(beforeLater);
    const auto poppedAfterRestore = world.CreateEntity();
    world.DestroyEntityImmediatePreserveHandle(poppedAfterRestore);
    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(poppedAfterRestore));
    expectNoCreateTakes(poppedAfterRestore, 2);

    // A restore frees the slot of an entity created after the snapshot.
    const auto snapshot = world.SerializeWorld();
    const auto afterSnapshot = world.CreateEntity();
    world.DestroyEntityImmediatePreserveHandle(afterSnapshot);
    world.DeserializeWorld(snapshot);
    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(afterSnapshot));
    expectNoCreateTakes(afterSnapshot, 2);

    // A Clear empties the list; a restore after it brings back the snapshot's free slots.
    const auto freedInSnapshot = world.CreateEntity();
    world.DestroyEntityImmediate(freedInSnapshot);
    const auto withFreeSlot = world.SerializeWorld();
    world.Clear();
    world.DeserializeWorld(withFreeSlot);
    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(freedInSnapshot));
    expectNoCreateTakes(freedInSnapshot, 2);
}

// A world whose slots span many blocks of the slot table restores every handle, a destroyed one and the last one.
TEST(WorldSnapshotIdentity, PreservesHandlesOfAWorldThatSpansManyBlocksOfTheSlotTable)
{
    constexpr int kCount = 70'000;
    WorldConfig config;
    config.ExpectedEntityCount = 16;
    World world(config);
    std::vector<EntityHandle> handles;
    handles.reserve(kCount);
    for (int i = 0; i < kCount; ++i)
        handles.push_back(world.CreateHandle(SnapshotValue{i}));
    const EntityHandle destroyed = handles[kCount / 2];
    world.DestroyEntityImmediate(destroyed);
    const auto snapshot = world.SerializeWorld();

    world.DestroyEntityImmediate(handles[kCount - 1]);
    world.DeserializeWorld(snapshot);

    EXPECT_EQ(world.GetEntityCount(), static_cast<std::size_t>(kCount - 1));
    EXPECT_FALSE(world.IsValid(destroyed));
    for (const int i : {0, kCount / 2 - 1, kCount - 1})
    {
        ASSERT_TRUE(world.IsValid(handles[i])) << "entity " << i;
        EXPECT_EQ(world.GetComponent<SnapshotValue>(handles[i])->Value, i) << "entity " << i;
    }
}

TEST(WorldSnapshotIdentity, PreservesEntityReferencesAndComponentlessEntities)
{
    World world(nullptr);
    const auto hole = world.CreateEntity();
    const auto empty = world.CreateEntity();
    const auto parent = world.CreateHandle(SnapshotValue{7});
    const auto child = world.CreateHandle(SnapshotReference{parent});
    world.DestroyEntityImmediate(hole);
    const auto snapshot = world.SerializeWorld();

    world.DeserializeWorld(snapshot);

    ASSERT_TRUE(world.IsValid(empty));
    ASSERT_TRUE(world.IsValid(parent));
    ASSERT_TRUE(world.IsValid(child));
    ASSERT_NE(world.GetComponent<SnapshotReference>(child), nullptr);
    EXPECT_EQ(world.GetComponent<SnapshotReference>(child)->Target, parent);
    EXPECT_EQ(world.GetComponent<SnapshotValue>(parent)->Value, 7);
}

TEST(WorldSnapshotIdentity, PreservesReservedUndoHandlesAndFreeIndexOrder)
{
    World world(nullptr);
    const auto firstFree = world.CreateEntity();
    const auto reserved = world.CreateHandle(SnapshotValue{9});
    const auto lastFree = world.CreateEntity();
    world.DestroyEntityImmediate(firstFree);
    world.DestroyEntityImmediatePreserveHandle(reserved);
    world.DestroyEntityImmediate(lastFree);
    const auto snapshot = world.SerializeWorld();
    const auto expectedFirst = world.CreateEntity();
    const auto expectedSecond = world.CreateEntity();

    world.DeserializeWorld(snapshot);

    EXPECT_TRUE(world.ReviveEntityImmediatePreserveHandle(reserved));
    // The free indices come back in their order; the handles issued after the snapshot are
    // not issued again (ARestoreNeverReissuesAHandleOfItsRun).
    const auto first = world.CreateEntity();
    const auto second = world.CreateEntity();
    EXPECT_EQ(first.Index, expectedFirst.Index);
    EXPECT_EQ(second.Index, expectedSecond.Index);
    EXPECT_NE(first, expectedFirst);
    EXPECT_NE(second, expectedSecond);
    EXPECT_TRUE(world.IsValid(reserved));
}

// An entity whose archetype holds a NotInWorldSnapshot type is not in the snapshot: its slot comes
// back free, and the next create in it issues a new version.
TEST(WorldSnapshotIdentity, AnEntityOfANotInWorldSnapshotTypeComesBackAsAFreeSlot)
{
    World world(nullptr);
    const auto authored = world.CreateHandle(SnapshotValue{1});
    const auto generated = world.CreateHandle(SnapshotGenerated{2});
    world.AddComponentImmediate(generated, SnapshotValue{3});
    const auto snapshot = world.SerializeWorld();

    world.DeserializeWorld(snapshot);

    EXPECT_TRUE(world.IsValid(authored));
    EXPECT_EQ(world.GetComponent<SnapshotValue>(authored)->Value, 1);
    EXPECT_FALSE(world.IsValid(generated)) << "the restore brought back an entity of a NotInWorldSnapshot type";
    EXPECT_EQ(world.GetEntityCount(), 1u);
    const auto next = world.CreateEntity();
    EXPECT_EQ(next.Index, generated.Index);
    EXPECT_NE(next, generated);
}

TEST(WorldSnapshotIdentity, DeletionReplayAndUndoSurviveAnotherSnapshotCycle)
{
    World world(nullptr);
    const auto gap = world.CreateEntity();
    const auto target = world.CreateHandle(SnapshotValue{11});
    const auto sibling = world.CreateHandle(SnapshotValue{12});
    std::vector<std::uint8_t> targetBytes;
    ASSERT_TRUE(world.CaptureComponentBytes(target, GetComponentTypeId<SnapshotValue>(), targetBytes));
    world.DestroyEntityImmediate(gap);
    const auto beforePlay = world.SerializeWorld();
    world.DestroyEntityImmediatePreserveHandle(target);
    world.DeserializeWorld(beforePlay);
    ASSERT_TRUE(world.IsValid(target));

    // The existing delete command replays the exact handle captured during Play.
    world.DestroyEntityImmediatePreserveHandle(target);
    ASSERT_FALSE(world.IsValid(target));
    ASSERT_TRUE(world.IsValid(sibling));
    world.DeserializeWorld(world.SerializeWorld());
    EXPECT_FALSE(world.IsValid(target));
    EXPECT_TRUE(world.IsValid(sibling));
    EXPECT_TRUE(world.ReviveEntityImmediatePreserveHandle(target));
    EXPECT_TRUE(world.ApplyComponentBytesImmediate(target, GetComponentTypeId<SnapshotValue>(),
                                                   targetBytes));
    EXPECT_EQ(world.GetComponent<SnapshotValue>(target)->Value, 11);
    EXPECT_EQ(world.GetComponent<SnapshotValue>(sibling)->Value, 12);
}

// Format 3: after the 24-byte header, each slot holds a 4-byte version and a 4-byte length, and a stored
// handle takes its 8 bytes.
TEST(WorldSnapshotIdentity, TheSnapshotIsFormat3WithAWholeWordVersionPerSlot)
{
    World world(nullptr);
    world.CreateHandle(SnapshotReference{});
    const auto snapshot = world.SerializeWorld();
    const auto readWord = [&snapshot](std::size_t offset) {
        uint32_t value = 0;
        std::memcpy(&value, snapshot.data() + offset, sizeof(value));
        return value;
    };

    constexpr std::size_t kFirstSlot = 24;
    constexpr std::size_t kEntityHeaderBytes = 8;
    constexpr std::size_t kComponentTypeIdBytes = 8;
    ASSERT_GT(snapshot.size(), kFirstSlot + 8 + kEntityHeaderBytes + kComponentTypeIdBytes + 4);
    EXPECT_EQ(readWord(4), 3u) << "the format number";
    EXPECT_EQ(readWord(kFirstSlot), 1u) << "the first slot's version";
    EXPECT_EQ(readWord(kFirstSlot + 4), snapshot.size() - kFirstSlot - 8) << "the first slot's length";
    EXPECT_EQ(readWord(kFirstSlot + 8 + kEntityHeaderBytes + kComponentTypeIdBytes), 8u)
        << "the bytes of the stored handle";
}

TEST(WorldSnapshotIdentity, RejectsTruncatedAndInvalidEnvelopesWithoutClearingTheWorld)
{
    World world(nullptr);
    const auto firstFree = world.CreateEntity();
    const auto secondFree = world.CreateEntity();
    const auto live = world.CreateHandle(SnapshotValue{19});
    world.DestroyEntityImmediate(firstFree);
    world.DestroyEntityImmediate(secondFree);
    const auto snapshot = world.SerializeWorld();
    const auto generation = world.GetLifecycleResetGeneration();
    const auto expectUnchanged = [&] {
        ASSERT_TRUE(world.IsValid(live));
        EXPECT_EQ(world.GetComponent<SnapshotValue>(live)->Value, 19);
        EXPECT_EQ(world.GetLifecycleResetGeneration(), generation);
    };
    for (std::size_t length = 0; length < snapshot.size(); ++length)
    {
        SCOPED_TRACE(length);
        world.DeserializeWorld({snapshot.begin(), snapshot.begin() + length});
        expectUnchanged();
    }
    const auto corrupt = [&](std::size_t offset, auto value) {
        auto invalid = snapshot;
        std::memcpy(invalid.data() + offset, &value, sizeof(value));
        world.DeserializeWorld(invalid);
        expectUnchanged();
    };
    corrupt(4, uint32_t{99}); // Unsupported format version.
    corrupt(8, uint32_t{0xFFFFFFFF}); // A slot count that the data cannot hold.
    corrupt(24, EntityVersion{kMaxEntityVersion + 1}); // A version with the alive bit of the slot record.
    corrupt(28, uint32_t{0xFFFFFFFF}); // Invalid entity record length.
    corrupt(snapshot.size() - 4, EntityIndex{firstFree.Index}); // Duplicate free index.
    corrupt(snapshot.size() - 4, EntityIndex{live.Index}); // Live/free overlap.
    corrupt(snapshot.size() - 4, EntityIndex{live.Index + 1}); // Free index out of range.
    auto trailing = snapshot;
    trailing.push_back(0);
    world.DeserializeWorld(trailing);
    expectUnchanged();
}

TEST(WorldHandleRun, ClearStartsANewRunInTheSameWorld)
{
    World world(nullptr);
    const EntityHandleRun initial = world.GetEntityHandleRun();
    EXPECT_TRUE(initial.IsValid());
    EXPECT_EQ(initial.WorldId, world.GetWorldId());
    EXPECT_EQ(initial.Epoch, world.GetEntityHandleEpoch());

    world.Clear();
    const EntityHandleRun afterClear = world.GetEntityHandleRun();
    EXPECT_TRUE(afterClear.IsValid());
    EXPECT_EQ(afterClear.WorldId, initial.WorldId);
    EXPECT_NE(afterClear, initial);
}

TEST(WorldHandleRun, DistinctWorldsWithTheSameEpochHaveDifferentRuns)
{
    World first(nullptr);
    World second(nullptr);
    ASSERT_EQ(first.GetEntityHandleEpoch(), second.GetEntityHandleEpoch());
    EXPECT_NE(first.GetEntityHandleRun(), second.GetEntityHandleRun());
}

TEST(WorldHandleRun, InPlaceSnapshotRestoreKeepsTheRunAndRestoringAnEarlierRunStartsANewOne)
{
    World world(nullptr);
    world.CreateHandle(SnapshotValue{1});
    const EntityHandleRun initial = world.GetEntityHandleRun();
    const auto snapshot = world.SerializeWorld();

    world.DeserializeWorld(snapshot);
    EXPECT_EQ(world.GetEntityHandleRun(), initial);

    world.Clear();
    const EntityHandleRun cleared = world.GetEntityHandleRun();
    EXPECT_NE(cleared, initial);

    world.DeserializeWorld(snapshot);
    EXPECT_NE(world.GetEntityHandleRun(), initial);
    EXPECT_NE(world.GetEntityHandleRun(), cleared);
}

TEST(WorldHandleRun, IsLiveTracksWorldLifetimeAndHandleRun)
{
    const EntityHandleRun emptyRun{};
    EXPECT_FALSE(emptyRun.IsValid());
    EXPECT_FALSE(World::IsEntityHandleRunLive(emptyRun));

    EntityHandleRun destroyedRun{};
    {
        World world(nullptr);
        world.CreateHandle(SnapshotValue{1});
        const EntityHandleRun initial = world.GetEntityHandleRun();
        const auto snapshot = world.SerializeWorld();
        EXPECT_TRUE(World::IsEntityHandleRunLive(initial));

        world.DeserializeWorld(snapshot);
        EXPECT_TRUE(World::IsEntityHandleRunLive(initial));

        world.Clear();
        EXPECT_FALSE(World::IsEntityHandleRunLive(initial));
        destroyedRun = world.GetEntityHandleRun();
        EXPECT_TRUE(World::IsEntityHandleRunLive(destroyedRun));
    }

    World otherWorld(nullptr);
    EXPECT_FALSE(World::IsEntityHandleRunLive(destroyedRun));
    EXPECT_TRUE(World::IsEntityHandleRunLive(otherWorld.GetEntityHandleRun()));
}
} // namespace
