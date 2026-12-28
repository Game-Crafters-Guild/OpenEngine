#pragma once

#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplinePaving.h"
#include "ECS/ECS.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/WorldPosition.h"
#include "Spline/SplineData.h"
#include "SplineRecipes/Paving/PavingPlan.h"
#include "SplineRecipes/Paving/PavingStatus.h"
#include "SplineRecipes/SplineRebuildGate.h"

#include <optional>
#include <string>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::SplineRecipes
{

// A spline the paving reads, as the rebuild gate observes it.
struct PavingSplineObservation
{
    ECS::EntityHandle Entity{};
    SplineObservedInputs Spline{};
    // The strip it sweeps (SplineExtrude), if any: the top of the strip sets the road's width.
    std::optional<Components::SplineExtrude> Strip;

    bool operator==(const PavingSplineObservation&) const = default;
};

// Observes the spline of `entity` in its own frame: a move under a 32-bit step of a group's frame still changes it.
// Default inputs when the entity has no spline or no place.
[[nodiscard]] PavingSplineObservation ObservePavingSpline(const ECS::World& world, ECS::EntityHandle entity);

// One paving of a world, read for the plan.
struct PavingCandidate
{
    ECS::EntityHandle Entity{};
    Components::SplinePaving Authored{};
    Components::SplinePaving Recipe{};
    // Its placement in the build frame of its group (PavingGroup::Anchor).
    Mathematics::Matrix4x4 FrameMatrix;
    // The junctions it does not pave and the members that are gone, in the words the author reads,
    // each stating the fix.
    std::vector<std::string> Notices;
    // Every junction it reads: HeightsDiffer where the heights differ, else Paved until the plan
    // says who paves it.
    std::vector<PavingJunctionStatus> Junctions;
};

// A spline that the sources of a group sample.
struct PavingRoadRead
{
    ECS::EntityHandle Road{};
    // Its placement in the build frame of the group (PavingGroup::Anchor).
    Mathematics::Matrix4x4 FrameMatrix;
    // The strip it sweeps, if it has one: a road's width is the top of its strip.
    std::optional<Components::SplineExtrude> Strip;
    std::string SceneId;
    // The spline service's own data, good until the spline is written. CopyRoads fills Copy, which a worker reads.
    const Spline::SplineData* Live = nullptr;
    std::optional<Spline::SplineData> Copy;

    const Spline::SplineData& Data() const { return Copy ? *Copy : *Live; }
};

// What SamplePavingRoads takes from the roads of the group (PavingGroup::Roads, by index) for one source.
struct PavingSourceReads
{
    struct Arm
    {
        uint32 Road = 0;
        // The junction it leaves, by its index in PavingCandidate::Junctions.
        uint32 Junction = 0;
        float32 ArcLengthMeters = 0.0f;
        int8 Direction = 0;
        Mathematics::Vector2 Node{};
    };

    // The paving's own spline; none when it has no curve.
    std::optional<uint32> Own;
    // Its own spline is the outline of an Area.
    bool HasOutline = false;
    std::vector<uint32> Excludes;
    std::vector<Arm> Arms;
};

// The pavings that can meet, which the plan joins: one build frame for all of them. Pavings whose ground can
// overlap (an Area's outline, and each junction it paves out to kPavedArmReachMeters, widened by the widest road arm
// there, the curb and the mouth) are in one group, and every group whose anchor is the origin is one group.
struct PavingGroup
{
    // On each axis 0 when a member's WorldPosition::FrameAnchor is 0 there, so a paving within
    // kNearOriginFrameMeters of the origin keeps its 32-bit world values; else the FrameAnchor of the center of
    // the members' ground.
    Mathematics::WorldPosition Anchor{};
    // Its candidates and sources: PavingWorld::Candidates and Sources from First, Count of each.
    uint32 First = 0;
    uint32 Count = 0;
    // Every spline with a curve that the group read, each once.
    std::vector<PavingRoadRead> Roads;
    // The rank keys of every road a junction arm of the group reads, each once. SamplePavingRoads fills it.
    std::vector<PavingRank> RoadRanks;
    // The highest point of every spline the group read, in meters in its frame: a conform ray starts above it.
    float32 CeilingY = 0.0f;
    // The bounds of every spline the group read, in its frame: the ground a rebuild reads lies in them.
    Mathematics::AABB Bounds = Mathematics::AABB::Empty();
};

// Every paving of a world with its source for the plan, group by group; in a group, in the order the world
// gives them. Every position of a group's candidates and sources is in the build frame of its anchor.
struct PavingWorld
{
    // Ordered by the first paving of each.
    std::vector<PavingGroup> Groups;
    std::vector<PavingCandidate> Candidates;
    // SamplePavingRoads fills what comes from a curve: the ranks, the outlines, the arms and the Exclude rings.
    std::vector<PavingSource> Sources;
    // Per source, what it takes from the roads.
    std::vector<PavingSourceReads> SourceReads;
    // Every spline a source read (its own, the roads of its junctions, its Exclude members), by
    // entity, each once: what a rebuild depends on besides the recipes and the ground.
    std::vector<PavingSplineObservation> Splines;
    // Every junction a source read, as (id << 8) | (kind << 1) | split level, in reading order: a
    // junction gained, lost or split changes it.
    std::vector<uint64> Junctions;
};

// The pavings on network members (SplineNetworkMember) of `world`, in groups that can meet: on an Area, its outline and
// the arms of every road that enters it; on a Road, the arms of every road that crosses it or ends
// on it. A junction whose heights differ (SplineNode::IsSplitLevel) is not paved and is reported,
// except a road that enters an area that grades its ground: the ground meets the road at its height.
// It samples no curve: SamplePavingRoads does.
PavingWorld GatherPavings(ECS::World& world);

// Copies the splines that `pavings` reads, so that SamplePavingRoads can run on a worker while they are edited.
void CopyRoads(PavingWorld& pavings);

// Samples each road of a group once and fills the sources and the road ranks. It reads `pavings` alone. A second call
// gives the same.
void SamplePavingRoads(PavingWorld& pavings);

// Whether the heights at `node` keep its road apart: the state of `junction`, the node's record in the
// paving that reads it; where no paving reads the node (null), the network's heights decide.
bool JunctionHeightsDiffer(const SplineECS::SplineNode& node, const PavingJunctionStatus* junction);

// The notice for a paving that has nothing to pave.
std::string NothingToPaveNotice(std::string_view name);

} // namespace GameEngine::SplineRecipes
