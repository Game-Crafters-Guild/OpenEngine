// A slot issues the versions 1 to kMaxEntityVersion and then retires. The tests age slot 0 through
// WorldTestAccess, so a churn reaches the last version in a few creates.

#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "WorldTestAccess.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <stdexcept>
#include <vector>

namespace
{
using namespace GameEngine::ECS;
struct SlotValue { int Value = 0; };

// The versions that slot 0 issues after AgeTheFirstSlot; the last of them is kMaxEntityVersion.
constexpr EntityVersion kVersionsLeft = 8;

// Makes slot 0 a free slot that issues kVersionsLeft more versions.
void AgeTheFirstSlot(World& world)
{
    const EntityHandle first = world.CreateEntity();
    world.DestroyEntityImmediate(first);
    WorldTestAccess::SetDeadSlotVersion(world, first.Index, kMaxEntityVersion - kVersionsLeft);
}

// Creates `count` entities in turn and destroys each one before the next create, so the free list
// hands every create the same slots. Returns every handle; the last entity stays alive.
std::vector<EntityHandle> ChurnEntities(World& world, std::size_t count)
{
    std::vector<EntityHandle> handles;
    handles.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        if (!handles.empty())
            world.DestroyEntityImmediate(handles.back());
        handles.push_back(world.CreateHandle(SlotValue{static_cast<int>(i)}));
    }
    return handles;
}

TEST(WorldSlotVersion, ALiveHandleStaysValidPastTheVersionRange)
{
    World world(nullptr);
    AgeTheFirstSlot(world);
    const auto handles = ChurnEntities(world, std::size_t{kVersionsLeft} + 1u);

    ASSERT_TRUE(world.IsValid(handles.back())) << "a live entity has a handle that the world refuses";
    EXPECT_EQ(world.GetComponent<SlotValue>(handles.back())->Value, static_cast<int>(handles.size() - 1));
    EXPECT_FALSE(world.IsValid(handles.front()));
}

TEST(WorldSlotVersion, AStaleHandleNeverMatchesALaterEntity)
{
    World world(nullptr);
    const EntityHandle first = world.CreateHandle(SlotValue{0});
    world.DestroyEntityImmediate(first);
    WorldTestAccess::SetDeadSlotVersion(world, first.Index, kMaxEntityVersion - kVersionsLeft);

    // Past the slot's last version, so a counter that wraps comes back to `first`.
    const std::size_t creates = std::size_t{kVersionsLeft} + 2u;
    for (std::size_t create = 0; create < creates; ++create)
    {
        const EntityHandle created = world.CreateHandle(SlotValue{1});
        ASSERT_NE(created, first) << "create " << create << " issued the handle of a destroyed entity again";
        ASSERT_FALSE(world.IsValid(first)) << "create " << create << " made a destroyed entity's handle valid";
        world.DestroyEntityImmediate(created);
    }
}

TEST(WorldSlotVersion, ASnapshotOfAChurnedSlotLoadsBack)
{
    World world(nullptr);
    AgeTheFirstSlot(world);
    const auto handles = ChurnEntities(world, std::size_t{kVersionsLeft} + 1u);
    const auto snapshot = world.SerializeWorld();

    World restored(nullptr);
    restored.DeserializeWorld(snapshot);

    EXPECT_EQ(restored.GetEntityCount(), 1u) << "the snapshot was refused";
    ASSERT_TRUE(restored.IsValid(handles.back()));
    EXPECT_EQ(restored.GetComponent<SlotValue>(handles.back())->Value, static_cast<int>(handles.size() - 1));
    EXPECT_EQ(restored.GetRetiredSlotCount(), 1u);
}

TEST(WorldSlotVersion, ASpentSlotIsNotHandedOutAgain)
{
    World world(nullptr);
    AgeTheFirstSlot(world);
    const auto handles = ChurnEntities(world, kVersionsLeft);
    ASSERT_EQ(handles.back().Index, handles.front().Index);
    ASSERT_EQ(handles.back().Version, kMaxEntityVersion);
    world.DestroyEntityImmediate(handles.back());

    for (int i = 0; i < 8; ++i)
        EXPECT_NE(world.CreateHandle(SlotValue{i}).Index, handles.back().Index);
}

TEST(WorldSlotVersion, TheRetiredCountFollowsDeathReviveAndClear)
{
    World world(nullptr);
    AgeTheFirstSlot(world);
    const auto handles = ChurnEntities(world, kVersionsLeft);
    EXPECT_EQ(world.GetRetiredSlotCount(), 0u) << "a slot whose last entity lives is not retired";

    world.DestroyEntityImmediatePreserveHandle(handles.back());
    EXPECT_EQ(world.GetRetiredSlotCount(), 1u);
    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(handles.back()));
    EXPECT_EQ(world.GetRetiredSlotCount(), 0u);
    world.DestroyEntityImmediate(handles.back());
    EXPECT_EQ(world.GetRetiredSlotCount(), 1u);

    world.Clear();
    EXPECT_EQ(world.GetRetiredSlotCount(), 0u);
}

// The versions cannot go on after a spent slot, so the clear starts them again. The handles from before can then come a
// second time, so a restore does not go back to their run.
TEST(WorldSlotVersion, AClearGivesASpentSlotBackAndEndsTheRunsBeforeIt)
{
    World world(nullptr);
    AgeTheFirstSlot(world);
    const auto handles = ChurnEntities(world, kVersionsLeft);
    world.DestroyEntityImmediate(handles.back());
    const auto snapshot = world.SerializeWorld();
    const auto epoch = world.GetEntityHandleEpoch();

    world.Clear();
    EXPECT_EQ(world.GetRetiredSlotCount(), 0u);
    EXPECT_EQ(world.CreateEntity(), (EntityHandle{handles.back().Index, 1u}));

    ASSERT_TRUE(world.DeserializeWorld(snapshot));
    EXPECT_NE(world.GetEntityHandleEpoch(), epoch);
    EXPECT_EQ(world.GetRetiredSlotCount(), 1u);
    EXPECT_NE(world.CreateEntity().Index, handles.back().Index);

    const auto next = world.SerializeWorld();
    const auto nextEpoch = world.GetEntityHandleEpoch();
    ASSERT_TRUE(world.DeserializeWorld(next));
    EXPECT_EQ(world.GetEntityHandleEpoch(), nextEpoch) << "a new snapshot has a run to go back to";
}

// Each clear takes one version of the world for a scene that uses each slot once.
TEST(WorldSlotVersion, ClearsUseTheVersionsOfTheWorldSlowly)
{
    World world(nullptr);
    world.CreateEntity();
    const auto snapshot = world.SerializeWorld();
    const auto epoch = world.GetEntityHandleEpoch();
    constexpr EntityVersion kClears = 1000;
    for (EntityVersion i = 0; i < kClears; ++i)
    {
        world.Clear();
        for (int entity = 0; entity < 3; ++entity)
            EXPECT_EQ(world.CreateEntity().Version, i + 2u);
    }
    ASSERT_TRUE(world.DeserializeWorld(snapshot));
    EXPECT_EQ(world.GetEntityHandleEpoch(), epoch);
}

// The next scene always has half of the versions.
TEST(WorldSlotVersion, TheVersionsStartAgainAtTheFirstClearPastHalfOfThem)
{
    World world(nullptr);
    world.DestroyEntityImmediate(world.CreateEntity());
    const auto snapshot = world.SerializeWorld();
    const auto epoch = world.GetEntityHandleEpoch();
    WorldTestAccess::SetDeadSlotVersion(world, 0, kMaxEntityVersion / 2u);
    world.Clear();
    EXPECT_EQ(world.CreateEntity().Version, kMaxEntityVersion / 2u + 1u);

    world.Clear();
    EXPECT_EQ(world.CreateEntity().Version, 1u);
    ASSERT_TRUE(world.DeserializeWorld(snapshot));
    EXPECT_NE(world.GetEntityHandleEpoch(), epoch);
}

TEST(WorldSlotVersion, ARestoreRetiresASlotSpentSinceTheSnapshot)
{
    World world(nullptr);
    const EntityHandle freed = world.CreateHandle(SlotValue{0});
    world.DestroyEntityImmediate(freed);
    const auto snapshot = world.SerializeWorld();

    WorldTestAccess::SetDeadSlotVersion(world, freed.Index, kMaxEntityVersion - kVersionsLeft);
    const auto handles = ChurnEntities(world, kVersionsLeft);
    ASSERT_EQ(handles.back().Index, freed.Index);
    ASSERT_EQ(handles.back().Version, kMaxEntityVersion);
    world.DestroyEntityImmediate(handles.back());

    world.DeserializeWorld(snapshot);
    EXPECT_EQ(world.GetRetiredSlotCount(), 1u);
    EXPECT_NE(world.CreateHandle(SlotValue{1}).Index, freed.Index);
}

TEST(WorldSlotVersion, ARolledBackCreateRetiresASpentSlot)
{
    World world(nullptr);
    AgeTheFirstSlot(world);
    const auto handles = ChurnEntities(world, kVersionsLeft - 1u);
    world.DestroyEntityImmediate(handles.back());

    const auto failingInit = [](std::size_t index, SlotValue&)
    {
        if (index == 0)
            throw std::runtime_error("init failure");
    };
    EXPECT_THROW(world.CreateBatchWithInit<SlotValue>(1, failingInit), std::runtime_error);
    EXPECT_EQ(world.GetRetiredSlotCount(), 1u);
    const EntityHandle created = world.CreateHandle(SlotValue{1});
    EXPECT_NE(created.Index, handles.back().Index);
    EXPECT_TRUE(world.IsValid(created));
}

TEST(WorldSlotVersion, ARevivedRolledBackSlotIsNotIssuedAgain)
{
    World world(nullptr);
    const auto failingInit = [](std::size_t index, SlotValue&)
    {
        if (index == 0)
            throw std::runtime_error("init failure");
    };
    EXPECT_THROW(world.CreateBatchWithInit<SlotValue>(1, failingInit), std::runtime_error);

    // The rolled-back entity had the first slot and its first version.
    const EntityHandle rolledBack(0, 1);
    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(rolledBack));
    const EntityHandle created = world.CreateEntity();
    EXPECT_NE(created.Index, rolledBack.Index) << "the free list issued the slot of a live entity";
    EXPECT_TRUE(world.IsValid(rolledBack));
    EXPECT_TRUE(world.IsValid(created));
}
} // namespace
