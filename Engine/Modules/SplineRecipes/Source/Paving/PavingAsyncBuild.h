#pragma once

#include "Assets/ModelAsset.h"
#include "Components/AssetRef.h"
#include "Components/Spline/SplinePaving.h"
#include "ECS/Entity.h"
#include "JobSystem/TaskHandle.h"
#include "../PlanarGroundSnapshot.h"
#include "PavingSeam.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "SplineGeometry/AreaGround.h"
#include "SplineGeometry/PavedBorder.h"
#include "SplineRecipes/Paving/PavingApproach.h"
#include "SplineRecipes/Paving/PavingPlan.h"
#include "SplineRecipes/Paving/PavingRoadTrim.h"
#include "SplineRecipes/Paving/PavingSources.h"
#include "SplineRecipes/Paving/PavingStatus.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <atomic>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::SplineRecipes
{

// The pattern symmetry a paving's Seam reads over its regions and the paving whose lid draws them.
struct PavingSeamSymmetryRead
{
    MaterialPatternSymmetry Symmetry{};
    bool Mixed = false;
    ECS::EntityHandle Owner{};
    bool MixedOwners = false;
};

// A seam whose Blend draws as a hard cut: the yielding road and its partner road or owner.
struct ResolvedHardCutSeam
{
    ECS::EntityHandle Road{};
    ECS::EntityHandle Partner{};

    bool Joins(ECS::EntityHandle first, ECS::EntityHandle second) const
    {
        return (Road == first && Partner == second) || (Road == second && Partner == first);
    }
};

// The meshes of one owner's regions in region order, one entry per slot.
struct PavingOwnerMeshes
{
    std::vector<Mesh> Lids;
    std::vector<Mesh> Borders;
    std::vector<Mesh> Bands;
    std::vector<std::pair<Components::MaterialRef, std::vector<Mesh>>> Courses;
};

// One group's plan and the verges of its arms, in the build frame of the group (PavingGroup::Anchor).
struct PavingGroupBuild
{
    PavingPlan Plan;
    std::vector<SplineGeometry::PavedVerge> ArmVerges;
};

// Self-contained output of one paving build, handed from worker meshing to main-thread commit.
struct BuiltPaving
{
    PavingWorld Paved;
    std::vector<PavingSeamMaterial> SeamMaterials;
    // One per group of Paved.Groups, in the same order.
    std::vector<PavingGroupBuild> Groups;
    FlatMap<ECS::EntityHandle, PavingOwnerMeshes> MeshesByOwner;
    FlatMap<ECS::EntityHandle, PavingSeamSymmetryRead> SeamSymmetries;
    std::vector<ResolvedHardCutSeam> HardCuts;
    PavingRoadTrims RoadTrims;
    std::vector<PavingApproach> Approaches;
    ConformMissTally Misses;
};

// Stage of an in-flight asynchronous paving build.
enum class PavingBuildStage : uint8
{
    Planning = 0,
    Meshing,
};

// The ground one group's meshing reads, in the build frame of the group: its planar snapshot, or the grounds
// and border runs sampled live on the main thread, one per region.
struct PavingGroupGround
{
    PlanarGroundSnapshot Snapshot;
    std::vector<SplineGeometry::AreaGround> PrebuiltGrounds;
    std::vector<std::vector<SplineGeometry::PavedBorderRun>> PrebuiltBorderRuns;
};

// Worker-owned inputs and outputs for one paving rebuild.
struct PavingJobPayload
{
    BuiltPaving Built;
    // One per group of Built.Paved.Groups, in the same order.
    std::vector<PavingGroupGround> Grounds;
    bool UseGroundSnapshot = false;
    bool SnapshotIncomplete = false;
    std::atomic<bool> Cancelled{false};

    // Clears outputs produced during meshing so an incomplete snapshot can fall back to live ground.
    void ResetMeshOutputs();
};

// Copies a loaded material's document; returns nullopt when the material is not loaded.
std::optional<MaterialDocument> PavingMaterialDocumentOf(const Components::MaterialRef& material);

// Reads pattern symmetry and albedo tiling of a paving material for seam alignment.
PavingSeamMaterial PavingSeamMaterialOf(const Components::MaterialRef& material);

// Snapshots seam materials for every paving candidate on the main thread before worker dispatch.
std::vector<PavingSeamMaterial> SnapshotSeamMaterials(std::span<const PavingCandidate> candidates);

// Converts a paving recipe's border fields into SplineGeometry border settings.
SplineGeometry::PavedBorderSettings BorderSettingsFor(const Components::SplinePaving& recipe);

// The candidates of `group`.
std::span<const PavingCandidate> CandidatesOf(const PavingWorld& pavings, const PavingGroup& group);

// The sources of `group`.
std::span<const PavingSource> SourcesOf(const PavingWorld& pavings, const PavingGroup& group);

// True when no group's plan has a region.
bool PlansNoRegion(const BuiltPaving& built);

// True when the plan has a region and a paving whose conform rays also land on the scene's meshes.
bool LandsOnSceneMeshes(const BuiltPaving& built);

// Who paves each junction of source `sourceIndex` of a group (`candidates`, `sources`, planned as `plan`): nobody
// when its road is left out, else the owner of the region its first paved arm reached. A paved junction notes when
// the seam between its road and the source is a hard cut (`hardCuts`).
std::vector<PavingJunctionStatus> ResolvePavingJunctions(std::span<const PavingCandidate> candidates,
                                                         std::span<const PavingSource> sources, const PavingPlan& plan,
                                                         uint32 sourceIndex,
                                                         std::span<const ResolvedHardCutSeam> hardCuts);

// Asks for the finest terrain heights under every group's plan, and returns whether each one has landed.
bool PavingHeightsLanded(ECS::World& world, const BuiltPaving& built);

// Takes each group's planar ground snapshot on the main thread, in the group's build frame. False, with every
// snapshot cleared, when a group cannot take one (BuildPlanarGroundSnapshot).
bool SnapshotPavingGround(ECS::World& world, PavingJobPayload& payload);

// Collects every road in `previous` or `next`, sorted and unique, into `out`.
void HoldRoads(const PavingRoadTrims& previous, const PavingRoadTrims& next, std::vector<ECS::EntityHandle>& out);

// Collects, sorted and unique, into `out` every road in `previous` and every road with a strip that a source of
// `pavings` samples: the plan can trim no other strip. A road that only the gate follows is not in it. The planning job
// of `pavings` can run: it writes none of what this reads.
void HoldCandidateRoads(const PavingRoadTrims& previous, const PavingWorld& pavings,
                        std::vector<ECS::EntityHandle>& out);

// Phase 1 worker entry: plans each group's regions and gathers its arm verges from the snapshotted world.
void RunPavingPlanning(PavingJobPayload& payload);

// Phase 2 worker entry: builds lid, border, band, and course meshes without touching ECS::World.
void RunPavingMeshing(PavingJobPayload& payload);

// Samples ground through live ConformRayDown on the main thread for Scene conform, spherical terrain,
// or an incomplete snapshot. Returns false when a ray hits a pending mesh BVH (fills `heldRoads`).
bool PreparePavingLiveGround(ECS::World& world, PavingJobPayload& payload, ConformHold& hold,
                             const PavingRoadTrims& previousTrims, std::vector<ECS::EntityHandle>& heldRoads);

} // namespace GameEngine::SplineRecipes
