#pragma once

#include "ECS/Entity.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Scene/SceneTlasReader.h"
#include "SceneView/SplineTool/SplineDrapePolylines.h"
#include "SplineRecipes/ConformGroundFeed.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Types/FlatMap.h"

#include <chrono>
#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Components { struct SplineComponent; }
namespace GameEngine::ECS { class World; }
namespace GameEngine::Scene { class SceneTlas; }
namespace GameEngine::Spline { class SplineData; }
namespace GameEngine::SplineECS { class SplineService; }

namespace GameEngine::Editor::SceneTools
{

// Conform rays, and the time on the frame thread for them, for the order of the requests and for the lines they give.
// Work that takes longer than the time left ends the pass, but the first group of rays of each kind always runs.
struct DrapeBudget
{
    uint32_t Rays = 0;
    std::chrono::nanoseconds Time{0};
};

// What one pass of one Scene View spends on the splines that wait. A longer build goes on in the next passes. While
// others wait, the selected splines that complete an edit get half of it. Each open view has this budget of its own. A
// ray over open ground takes 1 to 2 us and one over many meshes up to 13 us, so the time ends most passes.
inline constexpr DrapeBudget kDrapePassBudget{256u, std::chrono::microseconds{250}};

// What one pass of one view spends, beside the budget above, on its edits: the splines whose points or placement
// changed. They cast in rounds of one group each, so each line follows its spline with the rays it gets, and takes the
// rest of them when the spline stands still. Of more edits than the time has groups for, each has its turn.
inline constexpr DrapeBudget kDrapeEditBudget{3u * kDrapeMaxSamples, std::chrono::microseconds{500}};

// The time that one pass of one view spends to read the meshes under the lines at rest again, when meshes moved there.
// Each line has its turn, so a mesh that moves under a line can show some passes later.
inline constexpr std::chrono::nanoseconds kDrapeMeshReadTime = std::chrono::microseconds{125};

// The rays between two looks at the clock, and the fewest that an edit casts: both ends of a centerline and of its two
// edges.
inline constexpr uint32_t kDrapeRaysPerGroup = 6;

// A spline cache of the Scene View drops the entry that no pass asked for in this many passes: its
// spline is deleted, disabled or drawn in another mode.
inline constexpr uint64_t kSplineCacheEvictAfterPasses = 64;

// The draped display polylines of the splines that one Scene View draws. Main thread. Each pass requests the drape of
// every spline, then casts its rays within its budgets, then reads the drapes. No pass waits for the scene TLAS: while
// its work runs, a pass casts nothing. A spline that waits keeps the line it has.
class SplineDrapeCache
{
public:
    using Clock = std::chrono::steady_clock::time_point (*)();

    // `clock` measures the work of a pass.
    explicit SplineDrapeCache(Clock clock = &std::chrono::steady_clock::now) : m_Clock(clock) {}

    // What the view draws of one spline on the ground, in meters from the spline's anchor. Empty before the spline's
    // first rays: the view then draws the authored curve.
    struct Drape
    {
        // The centerline, and the two edges of the width band when the last build wanted them.
        SplineDrapedPolylines Polylines;
        // Each knot's height on the draped centerline: the foot of the knot's stem.
        std::vector<float> KnotDrapedY;
        // The box around the polylines.
        Mathematics::AABB Bounds = Mathematics::AABB::Empty();
    };

    // Starts one Render pass. `cameraPosition` orders the splines that wait; null orders them by wait only.
    void BeginPass(const Mathematics::WorldPosition* cameraPosition);

    // Requests the drape of one spline placed by `frameM` relative to `anchor` (WorldTransform::ToFrame). `data` stays
    // as it is until CastRays. `wantEdges` adds the edges of the width band. `selected` is the spline the user works on.
    void Request(ECS::World& world,
                 const SplineECS::SplineService& splineService,
                 ECS::EntityHandle entity,
                 const Components::SplineComponent& component,
                 const Spline::SplineData& data,
                 const Mathematics::WorldPosition& anchor,
                 const Mathematics::Matrix4x4& frameM,
                 bool wantEdges,
                 bool selected);

    // Casts the rays of the pass for the requested drapes, asks for a scene TLAS of `world` for a later pass, and drops
    // the entries of splines no pass asked for in a while.
    void CastRays(ECS::World& world);

    // The drape of a spline that this pass requested. The reference is valid until the next Request.
    const Drape& DrapeOf(ECS::EntityHandle entity) const;

    /// Test seam: the reads of the meshes under a draped spline since construction.
    uint64_t GetSceneDigestRefreshCountForTesting() const { return m_SceneDigestRefreshCount; }
    /// Test seam: the conform rays cast since construction.
    uint64_t GetRayCountForTesting() const { return m_RayCount; }

private:
    struct Entry
    {
        // The run the entry describes: the spline's data and placement at the last Request.
        uint32_t DataIndex = 0;
        uint32_t Generation = 0;
        uint64_t DataVersion = 0;
        Mathematics::WorldPosition Anchor{};
        Mathematics::Matrix4x4 FrameMatrix{};
        // The run's bounds at the keys above, in meters from Anchor.
        Mathematics::AABB RunBounds = Mathematics::AABB::Empty();
        // The 32-bit world box that the ground read watches: the run's bounds and the ground read's slack.
        Mathematics::AABB GroundReach = Mathematics::AABB::Empty();
        // The terrain ground under the run. After a build on finest heights it does not follow page changes.
        SplineRecipes::ConformGroundWatch Ground;
        // The meshes under the run the drape can land on. A mesh that arrives, moves or leaves
        // there changes SceneDigest.Value, and the drape is built again when it differs from SceneRevision.
        SplineRecipes::SceneConformDigest SceneDigest;

        // The build in progress, while Building: what it takes and the revisions at its first ray.
        SplineDrapeBuild Build;
        bool Building = false;
        bool BuildHasEdges = false;
        uint64_t BuildSurfaceRevision = 0;
        uint64_t BuildSceneRevision = 0;

        // What `Built` was built from. RunBuilt is false from a change of the run to the build that follows.
        bool RunBuilt = false;
        bool HasEdges = false;
        uint64_t SurfaceRevision = 0;
        uint64_t SceneRevision = 0;
        // A ray crossed a mesh whose picking data was not ready, so the drape missed that mesh.
        // The entry is built again in a later pass until no ray waits.
        bool OverPendingMesh = false;
        Drape Built;

        // The run changed and no ray of it was cast yet: `Built` is the line of the run before.
        bool IsEdit = false;
        // The last pass that cast rays for an edit.
        uint64_t LastEdit = 0;
        // The pass in which the entry started to wait for a build; 0 when it does not wait.
        uint64_t WaitingSince = 0;
        uint64_t LastSeen = 0;
    };

    // One drape that a pass requested.
    struct DrapeRequest
    {
        ECS::EntityHandle Entity{};
        // Valid in the pass of the request only: a build copies the run when it begins.
        const Spline::SplineData* Data = nullptr;
        uint64_t SurfaceRevision = 0;
        bool WantsEdges = false;
        bool IsSelected = false;
        // How a request stands among the others. CompletesEdit: the spline is selected and lacks its line, some rays of
        // it, or its band.
        bool CompletesEdit = false;
        uint64_t WaitingSince = 0;
        uint64_t LastEdit = 0;
        float DistanceSquared = 0.0f;
    };

    using RequestOrder = bool (*)(const DrapeRequest& a, const DrapeRequest& b);
    static bool EditsBefore(const DrapeRequest& a, const DrapeRequest& b);
    static bool BuildsBefore(const DrapeRequest& a, const DrapeRequest& b);

    // Sorts `requests`, and takes the time from `budget`.
    void Sort(std::vector<DrapeRequest>& requests, RequestOrder before, DrapeBudget& budget);
    // Casts for the splines whose run changed, and for the ones that wait.
    void CastForEdits(ECS::World& world, Scene::SceneTlas& tlas);
    void CastForWaiting(ECS::World& world, Scene::SceneTlas& tlas);
    // Goes on with the builds in order until `budget` ends. Returns what is left of it.
    DrapeBudget CastInOrder(ECS::World& world, Scene::SceneTlas& tlas, std::span<const DrapeRequest> requests,
                            DrapeBudget budget);
    // Whether one more group of rays fits in `budget`: the last group tells its time, and with none before it fits.
    bool HasRoom(const DrapeBudget& budget) const;
    // Goes on with the requested build, or begins one, by one group of rays, and takes what it used from `budget`. True
    // when the build has rays left.
    bool CastGroup(ECS::World& world, Scene::SceneTlas& tlas, const DrapeRequest& request, DrapeBudget& budget);
    // Shows the rays that the entry's build cast, and ends the build when it cast them all.
    void ShowBuild(const DrapeRequest& request, Entry& entry);
    // Ends a build in progress and keeps its storage for the next one.
    void DropBuild(Entry& entry);
    // Reads the meshes under the lines at rest where the scene TLAS changed, within kDrapeMeshReadTime and in turns.
    void ReadMeshesInTurn(ECS::World& world, Scene::SceneTlas& tlas);
    void ReadMeshesUnder(ECS::World& world, Scene::SceneTlas& tlas, Entry& entry);
    // Puts the requests at rest whose drape is out of date into m_Waiting.
    void GatherWaiting();
    float DistanceSquaredToCamera(const Entry& entry) const;

    FlatMap<ECS::EntityHandle, Entry> m_Entries;
    // The requests of the pass: the splines whose run changed since their last rays, the others, and those of them that
    // wait for rays.
    std::vector<DrapeRequest> m_Edits;
    std::vector<DrapeRequest> m_AtRest;
    std::vector<DrapeRequest> m_Waiting;
    std::vector<SplineDrapeBuild> m_SpareBuilds;
    Clock m_Clock;
    // The time of the last group of rays, 0 before the first one of a kind, and of the last ShowBuild.
    std::chrono::nanoseconds m_GroupTime{0};
    std::chrono::nanoseconds m_ShowTime{0};
    // The request at rest whose meshes the next pass reads first.
    size_t m_NextMeshRead = 0;
    uint64_t m_Pass = 0;
    Mathematics::WorldPosition m_CameraPosition{};
    bool m_HasCameraPosition = false;

    Scene::SceneTlasReader m_TlasReader;
    // The ground under the drapes. A pass reads it when a spline is draped, so a scene with none scans no terrain.
    SplineRecipes::ConformGroundFeed m_Ground;
    bool m_GroundRead = false;

    uint64_t m_SceneDigestRefreshCount = 0;
    uint64_t m_RayCount = 0;
};

} // namespace GameEngine::Editor::SceneTools
