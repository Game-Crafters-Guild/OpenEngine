#include "TerrainGrass/GrassMotionHistory.h"

#include "TerrainECS/GrassWindVolumeRing.h"

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::TerrainGrass;

namespace
{
// The record of a frame whose extraction wrote params element `extractionFrame` mod the ring depth.
GrassEndpointRecord RecordAt(uint64 frameIndex, uint32 extractionFrame)
{
    GrassEndpointRecord record{};
    record.FrameIndex = frameIndex;
    record.ParamsSlot = extractionFrame % GrassWindVolumeRing::kSlots;
    record.ParamsExtractionFrame = extractionFrame;
    return record;
}
} // namespace

// View A renders frames 10 and 12 and view B renders frame 11. At frame 12, A's previous endpoint is A's frame 10
// with frame 10's params element, not frame 11's, and that element still holds frame 10.
TEST(GrassMotionHistory, TwoViewsThatRenderAtDifferentFramesEachGetTheirOwnPreviousElement)
{
    GrassMotionHistory history;
    const Rendering::ViewId viewA{1u};
    const Rendering::ViewId viewB{2u};
    EXPECT_FALSE(history.Advance(viewA, RecordAt(10u, 10u), std::nullopt).has_value());
    EXPECT_FALSE(history.Advance(viewB, RecordAt(11u, 11u), std::nullopt).has_value());
    const GrassEndpointRecord current = RecordAt(12u, 12u);
    const std::optional<GrassEndpointRecord> previous = history.Advance(viewA, current, 10u);
    ASSERT_TRUE(previous.has_value());
    EXPECT_EQ(previous->FrameIndex, 10u);
    EXPECT_EQ(previous->ParamsSlot, 10u % GrassWindVolumeRing::kSlots);
    EXPECT_TRUE(GrassPreviousEndpointUsable(*previous, current, 10u));
}

// Two views of one frame stream (a Scene View and a Game View in one window) both store frame 10, each over its own
// placement window. At frame 11, each view's previous endpoint is its own record of frame 10, with its own terrain.
TEST(GrassMotionHistory, TwoViewsThatRenderTheSameFrameEachKeepTheirOwnTerrain)
{
    GrassMotionHistory history;
    const Rendering::ViewId viewA{1u};
    const Rendering::ViewId viewB{2u};
    GrassEndpointRecord recordA = RecordAt(10u, 10u);
    recordA.Terrain.PageWindowSerial = 1u;
    GrassEndpointRecord recordB = RecordAt(10u, 10u);
    recordB.Terrain.PageWindowSerial = 2u;
    EXPECT_FALSE(history.Advance(viewA, recordA, std::nullopt).has_value());
    EXPECT_FALSE(history.Advance(viewB, recordB, std::nullopt).has_value());
    GrassEndpointRecord nextA = RecordAt(11u, 11u);
    nextA.Terrain = recordA.Terrain;
    GrassEndpointRecord nextB = RecordAt(11u, 11u);
    nextB.Terrain = recordB.Terrain;
    const std::optional<GrassEndpointRecord> previousA = history.Advance(viewA, nextA, 10u);
    const std::optional<GrassEndpointRecord> previousB = history.Advance(viewB, nextB, 10u);
    ASSERT_TRUE(previousA.has_value());
    ASSERT_TRUE(previousB.has_value());
    EXPECT_EQ(previousA->Terrain.PageWindowSerial, 1u) << "view A got another view's record of frame 10";
    EXPECT_EQ(previousB->Terrain.PageWindowSerial, 2u) << "view B got another view's record of frame 10";
    EXPECT_TRUE(GrassPreviousEndpointUsable(*previousA, nextA, 10u));
}

// A view whose previous rendered frame is more than the gap behind refuses the element, even before the ring
// writes it again: a read in flight would overlap that write.
TEST(GrassMotionHistory, APreviousFrameMoreThanTheGapBehindIsRefused)
{
    GrassMotionHistory history;
    const Rendering::ViewId view{1u};
    const uint32 last = 10u + kTerrainParamsMaxPreviousFrameGap;
    history.Advance(view, RecordAt(10u, 10u), std::nullopt);
    const GrassEndpointRecord atGap = RecordAt(11u, last);
    const std::optional<GrassEndpointRecord> previous = history.Advance(view, atGap, 10u);
    ASSERT_TRUE(previous.has_value());
    EXPECT_TRUE(GrassPreviousEndpointUsable(*previous, atGap, 10u)) << "a gap of exactly the limit";
    EXPECT_FALSE(GrassPreviousEndpointUsable(*previous, RecordAt(11u, last + 1u), 10u))
        << "a gap one past the limit";
}

// An element that the ring wrote again holds another frame's volumes.
TEST(GrassMotionHistory, AnElementThatHoldsAnotherFrameIsRefused)
{
    const GrassEndpointRecord previous = RecordAt(10u, 10u);
    EXPECT_FALSE(GrassPreviousEndpointUsable(previous, RecordAt(11u, 11u), 10u + GrassWindVolumeRing::kSlots));
}

// A view with no previous rendered frame, or whose previous frame left no record, has no previous element.
TEST(GrassMotionHistory, AViewWithNoRecordOfItsPreviousFrameHasNone)
{
    GrassMotionHistory history;
    const Rendering::ViewId view{1u};
    history.Advance(view, RecordAt(10u, 10u), std::nullopt);
    EXPECT_FALSE(history.Advance(view, RecordAt(11u, 11u), std::nullopt).has_value());
    EXPECT_FALSE(history.Advance(view, RecordAt(12u, 12u), 9u).has_value());
}

// Frames that a host declares and abandons do not take the previous rendered frame's record, up to three in a row.
TEST(GrassMotionHistory, AbandonedFramesKeepThePreviousRenderedFrame)
{
    GrassMotionHistory history;
    const Rendering::ViewId view{1u};
    history.Advance(view, RecordAt(10u, 10u), std::nullopt);
    for (uint64 abandoned = 11u; abandoned < 14u; ++abandoned)
        history.Advance(view, RecordAt(abandoned, static_cast<uint32>(abandoned)), 10u);
    const std::optional<GrassEndpointRecord> previous = history.Advance(view, RecordAt(14u, 14u), 10u);
    ASSERT_TRUE(previous.has_value());
    EXPECT_EQ(previous->FrameIndex, 10u);
}

// A change of any value of the terrain entry refuses the previous endpoint: the ground under the blades may have
// moved between the two frames.
TEST(GrassMotionHistory, AChangedTerrainUnderTheGrassIsRefused)
{
    const GrassEndpointRecord previous = RecordAt(10u, 10u);
    EXPECT_TRUE(GrassPreviousEndpointUsable(previous, RecordAt(11u, 11u), 10u)) << "control: the same terrain";
    for (uint64 GrassTerrainEntry::*field : {&GrassTerrainEntry::ContentEpoch, &GrassTerrainEntry::SurfacePageIdentity,
                                             &GrassTerrainEntry::PageDeviceEpoch, &GrassTerrainEntry::PageWindowSerial})
    {
        GrassEndpointRecord current = RecordAt(11u, 11u);
        current.Terrain.*field += 1u;
        EXPECT_FALSE(GrassPreviousEndpointUsable(previous, current, 10u));
    }
}
