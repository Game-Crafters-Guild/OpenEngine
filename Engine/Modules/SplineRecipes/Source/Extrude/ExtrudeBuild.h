#pragma once

#include "Assets/ModelAsset.h"
#include "Components/Spline/SplineExtrude.h"
#include "ECS/Entity.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"
#include "Spline/SplineData.h"
#include "SplineGeometry/SplineProfile.h"
#include "SplineLayout/TileLayout.h"
#include "SplineRecipes/Paving/PavingRoadTrim.h"
#include "SplineRecipes/SplineFillRebuild.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SplineRecipes/SplineSweepStations.h"
#include "Types/Types.h"

#include <atomic>
#include <optional>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}
namespace GameEngine::TerrainECS
{
class TerrainModifierSystem;
}

namespace GameEngine::SplineRecipes
{

// One build of a SplineExtrude, in three steps: SampleExtrudeCenterline and SweepExtrudeMeshes run on any thread and read
// only this, and ReadExtrudeGround runs between them on the main thread. The inputs do not change after the start, and
// one thread at a time has the rest.
struct ExtrudeBuild
{
    // The inputs.
    ECS::EntityHandle Entity{}; // names the meshes
    Components::SplineExtrude Recipe{}; // sanitized
    Spline::SplineData Spline;
    // The placer's build frame: its anchor (WorldPosition::FrameAnchor) and its matrix relative to the anchor.
    Mathematics::WorldPosition Anchor{};
    Mathematics::Matrix4x4 FrameMatrix;
    // The strip sits kGroundSurfaceLiftMeters above the ground: a conformed road.
    bool LiftsOffTheGround = false;
    std::atomic<bool> Abandoned{false};

    // The samples of the centerline, and their places in the build frame at the authored height.
    SweepSamples Samples;
    std::vector<SplineLayout::CenterSample> Center;

    // The height of the ground under each sample, in the build frame. NaN where the run has none, empty for a recipe
    // that does not conform.
    std::vector<float32> GroundHeights;
    ConformMissTally Misses;

    // The arc length that paved regions take over, which the sweep leaves out.
    std::vector<PavingRoadTrim> Trims;
    // The samples that the strip keeps, on the ground, and per chunk its first and last index into them.
    std::vector<SplineLayout::CenterSample> Swept;
    std::vector<std::pair<uint32, uint32>> ChunkRanges;
    // One per chunk; a stretch that gives no triangles is an empty mesh. No chunk: the run builds nothing.
    std::vector<Mesh> Strips;
    std::vector<Mesh> Verges; // no entry for a recipe with no verge
    std::optional<WaterFillRun> Fill; // of a FitToBanks recipe
};

// Samples the centerline of `build`. A build whose profile or spline gives nothing to sweep gets no sample.
void SampleExtrudeCenterline(ExtrudeBuild& build);

// Reads the terrain heights under the samples of `build`, or casts the conform rays of a recipe that also lands on the
// scene's meshes. Main thread only. It can run again, for a mesh whose picking data was not ready.
void ReadExtrudeGround(ECS::World& world, ExtrudeBuild& build);

// Sweeps the samples of `build`, on their ground, into the meshes of the strip and the verge around the paved regions of
// ExtrudeBuild::Trims. It can run again with other trims.
void SweepExtrudeMeshes(ExtrudeBuild& build);

// What a FitToBanks recipe does in place of the sweep: floods the region that the water takes over the terrain. It has no
// profile and no half-width, and no end taper: a region ends at the rim of the bowl that its bed was carved into. Main
// thread only. `modifierSystem` as BuildWaterFillRun takes it.
void FillExtrudeBanks(ECS::World& world, const TerrainECS::TerrainModifierSystem* modifierSystem, ExtrudeBuild& build);

// Tests only: when set, SampleExtrudeCenterline and SweepExtrudeMeshes call it first. A throw from it fails their job.
void SetExtrudeStepHookForTests(void (*hook)());

// The cross-section that `recipe` sweeps.
[[nodiscard]] SplineGeometry::SplineProfile BuildExtrudeProfile(const Components::SplineExtrude& recipe);

[[nodiscard]] SplineGeometry::SplineProfileScale MapWidthScale(Components::SplineExtrudeWidthScale mode);

} // namespace GameEngine::SplineRecipes
