#include "ECSModules/Rendering/Systems/DDGIVolumeSystem.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Mathematics/Angle.h"
#include "Mathematics/MatrixOps.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstdint>

namespace GameEngine::Engine::Renderer
{
// Each half-extent is half the length of the matching basis column, so a
// rotation does not leak one axis's scale into another.
TEST(DDGIVolumeExtents, HalfExtentsAreHalfEachColumnLengthUnderRotation)
{
    using namespace Mathematics;
    const Matrix4x4 world = MakeTranslation(Vector3(5.0f, -3.0f, 8.0f)) * MakeRotationY(ToRadians(30.0f)) *
                            MakeRotationX(ToRadians(50.0f)) * MakeScale(Vector3(2.0f, 4.0f, 6.0f));

    const Vector3 halfExtents = DDGIProbeFeature::ComputeVolumeHalfExtents(world);

    EXPECT_NEAR(halfExtents.x, 1.0f, 1.0e-5f);
    EXPECT_NEAR(halfExtents.y, 2.0f, 1.0e-5f);
    EXPECT_NEAR(halfExtents.z, 3.0f, 1.0e-5f);
}

// A followed grid spans twice the range on X and Z, and the height fraction
// of that span on Y.
TEST(DDGIVolumeExtents, FollowGridSizeScalesOnlyYByTheHeightFraction)
{
    const Mathematics::Vector3 size = DDGIProbeFeature::ComputeFollowGridSize(16.0f, 0.75f);

    EXPECT_FLOAT_EQ(size.x, 32.0f);
    EXPECT_FLOAT_EQ(size.y, 24.0f);
    EXPECT_FLOAT_EQ(size.z, 32.0f);
}

// A range below 0.1 m and a height fraction outside 0.05..4 clamp, so an
// authored zero or negative value cannot collapse or invert the grid.
TEST(DDGIVolumeExtents, FollowGridSizeClampsRangeAndHeightFraction)
{
    const Mathematics::Vector3 collapsed = DDGIProbeFeature::ComputeFollowGridSize(0.0f, 0.0f);
    EXPECT_FLOAT_EQ(collapsed.x, 0.2f);
    EXPECT_FLOAT_EQ(collapsed.y, 0.2f * 0.05f);

    const Mathematics::Vector3 tall = DDGIProbeFeature::ComputeFollowGridSize(10.0f, 100.0f);
    EXPECT_FLOAT_EQ(tall.y, 80.0f);
}

// A followed grid's centre and min cell come from one snap index: the centre is
// the index times the spacing, and the min cell is the index less half the probe count.
TEST(DDGIVolumeExtents, FollowSnapCentreAndMinCellShareOneIndex)
{
    constexpr int32_t kDivisions = 12;
    const Mathematics::Vector3 size = DDGIProbeFeature::ComputeFollowGridSize(16.0f, 0.75f);
    int32_t count[3];
    DDGIProbeFeature::ComputeProbeGridLayout(size, kDivisions, count);
    for (const int64_t index : {int64_t{-3}, int64_t{0}, int64_t{7}, int64_t{103125}})
    {
        Mathematics::Vector3 spacing;
        Mathematics::Vector3 eye;
        for (int axis = 0; axis < 3; ++axis)
        {
            spacing[axis] = size[axis] / static_cast<float>(count[axis] - 1);
            // A third of a cell off the lattice point, so the snap must round.
            eye[axis] = static_cast<float>((static_cast<double>(index) + 0.3) * spacing[axis]);
        }
        const DDGIProbeFeature::ProbeGridSnap snap = DDGIProbeFeature::SnapToProbeGrid(eye, size, kDivisions);
        for (int axis = 0; axis < 3; ++axis)
        {
            SCOPED_TRACE(testing::Message() << "index " << index << " axis " << axis);
            EXPECT_EQ(snap.MinCell[axis], index - count[axis] / 2);
            EXPECT_EQ(std::bit_cast<uint32_t>(snap.CentreWS[axis]),
                      std::bit_cast<uint32_t>(static_cast<float>(index) * spacing[axis]));
        }
    }
}

// A Manual volume's min cell is its corner in whole cells, to the nearest cell,
// and a move by whole cells moves the min cell by as many.
TEST(DDGIVolumeExtents, ManualMinCellIsTheNearestCellAndMovesWithTheCorner)
{
    const Mathematics::Vector3 size(10.0f, 10.0f, 10.0f);  // 11 probes per axis, one-metre cells
    constexpr int32_t kDivisions = 11;
    const Mathematics::Vector3Int cell =
        DDGIProbeFeature::ComputeGridMinCell(Mathematics::Vector3(2.3f, -3.7f, 0.49f), size, kDivisions);
    EXPECT_EQ(cell, Mathematics::Vector3Int(2, -4, 0));
    const Mathematics::Vector3Int moved =
        DDGIProbeFeature::ComputeGridMinCell(Mathematics::Vector3(7.3f, -3.7f, -2.51f), size, kDivisions);
    EXPECT_EQ(moved, Mathematics::Vector3Int(7, -4, -3));
}

// A corner midway between two cells rounds up on both sides of zero, so a move by one cell
// across the origin moves the min cell by one.
TEST(DDGIVolumeExtents, ManualMinCellTieRoundsUpOnBothSidesOfZero)
{
    const Mathematics::Vector3 size(20.0f, 20.0f, 20.0f);  // 11 probes per axis, two-metre cells
    constexpr int32_t kDivisions = 11;
    EXPECT_EQ(DDGIProbeFeature::ComputeGridMinCell(Mathematics::Vector3(-1.0f, -3.0f, -5.0f), size, kDivisions),
              Mathematics::Vector3Int(0, -1, -2));
    EXPECT_EQ(DDGIProbeFeature::ComputeGridMinCell(Mathematics::Vector3(1.0f, -1.0f, -3.0f), size, kDivisions),
              Mathematics::Vector3Int(1, 0, -1));
}

// Divisions outside 2..32 resolve to the counts of the clamped value, so a
// snap and a min cell use the probe counts that the feature allocates.
TEST(DDGIVolumeExtents, ProbeGridLayoutClampsDivisionsLikeTheFeature)
{
    const Mathematics::Vector3 size = DDGIProbeFeature::ComputeFollowGridSize(16.0f, 0.75f);
    int32_t clamped[3];
    DDGIProbeFeature::ComputeProbeGridLayout(size, 32, clamped);
    int32_t above[3];
    DDGIProbeFeature::ComputeProbeGridLayout(size, 40, above);
    EXPECT_EQ(Mathematics::Vector3Int(above[0], above[1], above[2]),
              Mathematics::Vector3Int(clamped[0], clamped[1], clamped[2]));
}

// A followed grid whose Follow Range changes at rest re-snaps on the new spacing,
// so its min cell stays the cell of its corner and the next re-snap steps the
// min cell by the move in cells.
TEST(DDGIVolumeExtents, FollowPlacementResnapsWhenTheGridSizeChanges)
{
    constexpr int32_t kDivisions = 12;
    const Mathematics::Vector3 before = DDGIProbeFeature::ComputeFollowGridSize(16.0f, 0.75f);
    const Mathematics::Vector3 after = DDGIProbeFeature::ComputeFollowGridSize(17.6f, 0.75f);
    int32_t count[3];
    DDGIProbeFeature::ComputeProbeGridLayout(after, kDivisions, count);

    DDGIVolumeSystem::FollowPlacement placement;
    const Mathematics::Vector3 rest(100.0f, 2.0f, 0.3f);
    DDGIVolumeSystem::UpdateFollowPlacement(placement, rest, before, kDivisions);
    DDGIVolumeSystem::UpdateFollowPlacement(placement, rest, after, kDivisions);
    const DDGIVolumeSystem::FollowPlacement resized = placement;
    DDGIVolumeSystem::UpdateFollowPlacement(placement, Mathematics::Vector3(106.0f, 2.0f, 0.3f), after, kDivisions);

    for (int axis = 0; axis < 3; ++axis)
    {
        SCOPED_TRACE(testing::Message() << "axis " << axis);
        const double spacing = static_cast<double>(after[axis]) / static_cast<double>(count[axis] - 1);
        // An even count puts the min corner midway between two cells, half a cell above the min cell.
        const double cornerOffset = count[axis] % 2 == 0 ? 0.5 : 0.0;
        const double resizedCorner = (resized.CentreWS[axis] - after[axis] * 0.5f) / spacing;
        EXPECT_NEAR(resizedCorner, resized.MinCell[axis] + cornerOffset, 1.0e-3);
        const double movedCells = (placement.CentreWS[axis] - resized.CentreWS[axis]) / spacing;
        EXPECT_NEAR(movedCells, placement.MinCell[axis] - resized.MinCell[axis], 1.0e-3);
    }
}

// A Divisions change at rest keeps the grid size but changes the spacing, so the
// grid re-snaps exactly as a fresh snap on the new probe counts.
TEST(DDGIVolumeExtents, FollowPlacementResnapsWhenTheDivisionsChange)
{
    const Mathematics::Vector3 size = DDGIProbeFeature::ComputeFollowGridSize(16.0f, 0.75f);
    const Mathematics::Vector3 rest(100.0f, 2.0f, 0.3f);
    DDGIVolumeSystem::FollowPlacement placement;
    DDGIVolumeSystem::UpdateFollowPlacement(placement, rest, size, 12);
    DDGIVolumeSystem::UpdateFollowPlacement(placement, rest, size, 13);
    EXPECT_EQ(placement.MinCell, DDGIProbeFeature::SnapToProbeGrid(rest, size, 13).MinCell);
}
}  // namespace GameEngine::Engine::Renderer
