#include <gtest/gtest.h>

#include "ECSModules/Rendering/Systems/RecentlyChangedCasters.h"
#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"

#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using GameEngine::Rendering::GPUInstance;
using GameEngine::Rendering::kInstanceFlagShadowDynamic;
using RowWrite = RecentlyChangedCasters::RowWrite;

namespace
{

constexpr uint32 kWorldA = 1u;
constexpr uint32 kWorldB = 2u;
constexpr uint32 kReleasedMesh = 0xFFFFFFFFu;

GPUInstance ReleasedRow()
{
    GPUInstance row{};
    row.meshIndex = kReleasedMesh;
    row.flags = 0u;
    return row;
}

// A live shadow caster row of the world `worldKey16`, in the static class.
GPUInstance StillCaster(uint32 worldKey16)
{
    GPUInstance row{};
    row.meshIndex = 0u;
    row.flags = 1u | (worldKey16 << 16u);
    return row;
}

// The rows of one GPUScene and the rule of world A, written in the order of the extraction: the run starts,
// the rows are written, then the join. `joins` holds the run and the slot of each join.
struct Casters
{
    std::vector<GPUInstance> rows;
    RecentlyChangedCasters rule;
    uint32 run = 0;
    std::vector<std::pair<uint32, uint32>> joins;

    void Begin()
    {
        rule.NextRun();
        ++run;
    }

    void End()
    {
        const auto writeJoin = [this](uint32 slot, const GPUInstance&, const GPUInstance& still)
        {
            rows[slot] = still;
            joins.emplace_back(run, slot);
        };
        const std::size_t before = joins.size();
        const uint32 joined = rule.JoinStillCasters(rows, kWorldA, writeJoin);
        EXPECT_EQ(joined, joins.size() - before);
    }

    // Writes `row` to `slot` as the extraction writes a row with no change outside the row: the mark, the rule,
    // then the write.
    void Write(uint32 slot, GPUInstance row, RowWrite write)
    {
        if (slot >= rows.size())
            rows.resize(slot + 1u, ReleasedRow());
        const GPUInstance* previous = write == RowWrite::Add ? nullptr : &rows[slot];
        const bool changed = RecentlyChangedCasters::MarkChanged(row, previous);
        const GPUInstance& before = previous ? *previous : row;
        rule.TrackWrite(slot, changed, before, SameCasterRow(before, row), write);
        rows[slot] = row;
    }

    // The row of `slot` as the extraction computes it again: without the recent flag.
    GPUInstance ComputedRow(uint32 slot) const
    {
        GPUInstance row = rows[slot];
        row.flags &= ~kInstanceFlagShadowDynamic;
        return row;
    }

    void Add(uint32 slot) { Write(slot, StillCaster(kWorldA), RowWrite::Add); }
    void Move(uint32 slot)
    {
        GPUInstance moved = ComputedRow(slot);
        moved.boundingCenter.x += 1.0f;
        Write(slot, moved, RowWrite::Update);
    }
    void WriteAgain(uint32 slot) { Write(slot, ComputedRow(slot), RowWrite::Update); }

    void RunTo(uint32 target)
    {
        while (run < target)
        {
            Begin();
            End();
        }
    }
};

using Joins = std::vector<std::pair<uint32, uint32>>;

} // namespace

TEST(RecentlyChangedCasters, StillCastersJoinTogetherOnceAnInterval)
{
    Casters c;
    const uint32 addRuns[] = {1u, 50u, 300u, 450u};
    for (uint32 slot = 0; slot < 4u; ++slot)
    {
        c.RunTo(addRuns[slot] - 1u);
        c.Begin();
        c.Add(slot);
        c.End();
    }
    ASSERT_EQ(RecentlyChangedCasters::kJoinIntervalFrames, 512u);
    c.RunTo(1100u);
    // The caster added at run 450 is not still for 128 runs at run 512, so it waits for the next join.
    EXPECT_EQ(c.joins, (Joins{{512u, 0u}, {512u, 1u}, {512u, 2u}, {1024u, 3u}}));
    for (const GPUInstance& row : c.rows)
        EXPECT_EQ(row.flags & kInstanceFlagShadowDynamic, 0u);
}

TEST(RecentlyChangedCasters, ACasterWrittenAgainUnchangedOnEveryRunJoinsAfterItsRecentFramesAndStays)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.End();
    while (c.run < 1100u)
    {
        c.Begin();
        c.WriteAgain(0u);
        c.End();
    }
    // The writes change no caster input: they do not start the recent frames again, and the joined caster
    // stays static.
    EXPECT_EQ(c.joins, (Joins{{512u, 0u}}));
    EXPECT_EQ(c.rows[0].flags & kInstanceFlagShadowDynamic, 0u);
}

TEST(RecentlyChangedCasters, AJoinedCasterWrittenAgainUnchangedKeepsItsBackoff)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.End();
    while (c.run < 5200u)
    {
        const std::size_t before = c.joins.size();
        c.Begin();
        c.End();
        if (c.joins.size() == before)
            continue;
        c.Begin();
        c.WriteAgain(0u);
        c.End();
        c.Begin();
        c.Move(0u);
        c.End();
    }
    // The same joins as a caster that leaves one run after each join: the unchanged write keeps the join state.
    EXPECT_EQ(c.joins, (Joins{{512u, 0u}, {1024u, 0u}, {2048u, 0u}, {3584u, 0u}, {5120u, 0u}}));
}

TEST(RecentlyChangedCasters, ACasterThatStopsBeingDynamicByItselfWaitsAndJoins)
{
    Casters c;
    GPUInstance swaying = StillCaster(kWorldA);
    swaying.flags |= kInstanceFlagShadowDynamic; // a deforming caster carries the flag in its computed flags
    c.Begin();
    c.Write(0u, swaying, RowWrite::Add);
    c.End();
    c.RunTo(99u);
    // Its deformation stops: the computed row is static, and every other caster input stays.
    c.Begin();
    c.Write(0u, StillCaster(kWorldA), RowWrite::Update);
    c.End();
    c.RunTo(1100u);
    EXPECT_EQ(c.joins, (Joins{{512u, 0u}}));
}

TEST(RecentlyChangedCasters, ACasterThatLeavesSoonAfterEachJoinDoublesItsRecentFramesUpToTheCap)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.End();
    while (c.run < 5200u)
    {
        const std::size_t before = c.joins.size();
        c.Begin();
        c.End();
        if (c.joins.size() == before)
            continue;
        c.Begin();
        c.Move(0u);
        c.End();
    }
    // Recent frames 128, 256, 512, 1024, then 1024 again: the cap holds.
    EXPECT_EQ(c.joins, (Joins{{512u, 0u}, {1024u, 0u}, {2048u, 0u}, {3584u, 0u}, {5120u, 0u}}));
}

TEST(RecentlyChangedCasters, ACasterThatLeavesLongAfterItsJoinKeepsItsRecentFrames)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.End();
    c.RunTo(1335u);
    c.Begin();
    c.Move(0u); // leaves the static class 824 runs after its join at run 512
    c.End();
    c.RunTo(1600u);
    // Still for 200 runs at the join of run 1536: its recent frames stay 128 and do not double to 256.
    EXPECT_EQ(c.joins, (Joins{{512u, 0u}, {1536u, 0u}}));
}

TEST(RecentlyChangedCasters, ACasterHiddenOrDestroyedWhileItWaitsDoesNotJoin)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.Add(1u);
    c.End();
    c.RunTo(100u);
    c.rows[0].flags &= ~1u;            // hidden: the row casts nothing
    c.rows[1].meshIndex = kReleasedMesh; // destroyed: the slot is released
    c.RunTo(600u);
    // A forgotten slot does not join later, also when its row is a recent caster again without a write.
    c.rows[0] = StillCaster(kWorldA);
    c.rows[0].flags |= kInstanceFlagShadowDynamic;
    c.RunTo(1100u);
    EXPECT_TRUE(c.joins.empty());
}

TEST(RecentlyChangedCasters, AWaitingCasterWhoseRowLosesTheRecentFlagIsForgotten)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.End();
    c.RunTo(100u);
    // Another writer of world A (an EZTree tree) took the slot: its row casts but does not carry the flag.
    c.rows[0].flags &= ~kInstanceFlagShadowDynamic;
    c.RunTo(600u);
    // The join forgot the slot: it does not join later, also when its row carries the flag again without a write.
    c.rows[0].flags |= kInstanceFlagShadowDynamic;
    c.RunTo(1100u);
    EXPECT_TRUE(c.joins.empty());
}

TEST(RecentlyChangedCasters, AJoinLeavesTheRowOfAnotherWorldInTheSlot)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.End();
    c.RunTo(300u);
    // World A released the slot while its caster waited, and world B wrote its own recent caster there.
    c.rows[0] = StillCaster(kWorldB);
    c.rows[0].flags |= kInstanceFlagShadowDynamic;
    c.RunTo(1100u);
    EXPECT_TRUE(c.joins.empty());
    EXPECT_NE(c.rows[0].flags & kInstanceFlagShadowDynamic, 0u);
}

TEST(RecentlyChangedCasters, ACasterThatBecomesDynamicByItselfNeverJoins)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.End();
    c.RunTo(9u);
    // A skinned or deforming caster carries the dynamic flag in its computed flags.
    GPUInstance skinned = c.rows[0];
    c.Begin();
    c.Write(0u, skinned, RowWrite::Update);
    c.End();
    c.RunTo(1100u);
    EXPECT_TRUE(c.joins.empty());
    EXPECT_NE(c.rows[0].flags & kInstanceFlagShadowDynamic, 0u);
}

TEST(RecentlyChangedCasters, ANewCasterInAWaitingSlotStartsWithoutTheBackoffOfTheLastCaster)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.End();
    c.RunTo(512u);
    c.Begin();
    c.Move(0u); // leaves the static class one run after its join: its recent frames double to 256
    c.End();
    c.RunTo(600u);
    c.rows[0].meshIndex = kReleasedMesh;
    c.RunTo(823u);
    c.Begin();
    c.Add(0u); // still for 200 runs at the join of run 1024
    c.End();
    c.RunTo(1100u);
    EXPECT_EQ(c.joins, (Joins{{512u, 0u}, {1024u, 0u}}));
}

TEST(RecentlyChangedCasters, ANewCasterInAWaitingSlotWaitsItsOwnRecentFrames)
{
    Casters c;
    c.Begin();
    c.Add(0u);
    c.End();
    c.RunTo(512u);
    c.Begin();
    c.Move(0u); // waits from run 513
    c.End();
    c.RunTo(600u);
    c.rows[0].meshIndex = kReleasedMesh;
    c.RunTo(949u);
    c.Begin();
    c.Add(0u); // still for 74 runs at the join of run 1024: too few
    c.End();
    c.RunTo(1600u);
    EXPECT_EQ(c.joins, (Joins{{512u, 0u}, {1536u, 0u}}));
}
