#pragma once

#include "AssetCore/GUID.h"
#include "Components/Spline/SplineExtrude.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Mathematics/Matrix4x4.h"
#include "SplineRecipes/ConformGroundWatch.h"
#include "SplineRecipes/Paving/PavingRoadTrim.h"
#include "SplineRecipes/SplineChunkCommit.h"
#include "SplineRecipes/SplineFillRebuild.h"
#include "SplineRecipes/Recipe/RecipeMaterials.h"
#include "SplineRecipes/SplineRebuildGate.h"
#include "SplineRecipes/Wake/RecipeWakeList.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Components
{
struct SplineComponent;
struct WorldTransform;
} // namespace GameEngine::Components
namespace GameEngine::ECS { class World; }
namespace GameEngine::Engine::Renderer { class RenderServices; }

namespace GameEngine::SplineRecipes
{

class RecipeBuildStates;
struct PavedRoads;
struct RoadRegions;

// Builds Components::SplineExtrude: sets a dense centerline of the sibling spline on the ground, then sweeps the
// cross-section along it (Channel) or fills the water's area over the terrain (FitToBanks). Each chunk is a generated
// mesh under a stable key, registered again in place, so a rebuild churns no entities.
//
// The world's workers sample and sweep a run (ExtrudeBuild). The frame reads the ground under the samples between them
// and lands the meshes; the old pieces stay until then. With no workers the build runs whole in the frame.
class SplineExtrudeController
{
public:
    SplineExtrudeController();
    ~SplineExtrudeController();
    SplineExtrudeController(const SplineExtrudeController&) = delete;
    SplineExtrudeController& operator=(const SplineExtrudeController&) = delete;

    // Rebuilds every extrude whose inputs changed once the edit settles (a trim change at once), and retires the chunks
    // of a recipe entity that is gone. An edit does not stop a build that runs: the build lands, then the edit builds.
    // `renderServices` may be null for headless CPU generation against `meshRegistry`.
    void Update(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                Rendering::MeshGPURegistry& meshRegistry,
                float32 deltaSeconds, RecipeBuildStates& states, RecipeSignals& signals, const PavedRoads& roads);

    // Whether each pending road of the last update has its strip for PavedRoads::Offered: a finished build that lands
    // with the regions, or pieces that stand as they are.
    bool OfferedStripsReady() const { return m_OfferedStripsReady; }

    // The recipes of the last update.
    size_t RecipeCount() const { return m_States.Size(); }
    // The next update observes every recipe.
    void WakeAll()
    {
        m_Wakes.WakeAll();
        m_MemberGate = {};
    }

    // Releases every chunk mesh and destroys every chunk entity. Run it against the outgoing world before a
    // clear: the registry does not refcount, and World::Clear can restart entity versions. Update guards the
    // clears that no caller sees (World::DeserializeWorld) with the reset generation.
    void Shutdown(ECS::World& world, Rendering::MeshGPURegistry* meshRegistry);
    // The half-width of the top of the strip `recipe` sweeps, at a station of `stationHalfWidth` (the
    // spline's width channel): where its walkable surface meets the edge drop or the shoulder.
    static float32 StripTopHalfWidth(const Components::SplineExtrude& recipe, float32 stationHalfWidth);

private:
    // The recipe fields that only change how the chunks draw. A change rebinds the chunk
    // renderers and runs no rebuild.
    struct ExtrudeLook
    {
        Components::MaterialRef Material;
        Components::MaterialRef VergeMaterial;
        bool CastShadows = true;
        bool ReceiveShadows = true;

        bool operator==(const ExtrudeLook&) const = default;
    };

    // Everything a rebuild depends on; a change in any part schedules one.
    struct ObservedState
    {
        SplineObservedInputs Spline{};
        // The recipe with its look fields at their defaults (ExtrudeLook), compared with the
        // component's defaulted memberwise ==, so a new field always schedules a rebuild.
        Components::SplineExtrude Recipe{};
        // The ground the last rebuild measured (ObservedSurfaceRevision), so a bake or sculpt under a built
        // path rebuilds it. Zero for a recipe that reads no ground (Components::ReadsSurface); a FitToBanks
        // recipe reads its banks in every ConformMode.
        uint64 SurfaceRevision = 0;
        // The strip sits kGroundSurfaceLiftMeters above the ground: a conformed road.
        bool LiftsOffTheGround = false;

        bool operator==(const ObservedState&) const = default;
    };

    struct BuildUnderWay;

    struct ExtrudeState
    {
        SplineRebuildGate<ObservedState> Gate;
        // The build between the edit that settled and its landing. The gate rests as long.
        std::unique_ptr<BuildUnderWay> Build;
        bool CenterlineBudgetLogged = false;
        uint32 LoggedConformMisses = 0;
        // A rebuild held on a pending BVH (HoldForPendingBvh): not marked built, so it runs again.
        ConformHold Hold;
        // The chunks whose first build waits for a model near them. The gate is marked built, so
        // only a release of a waiting chunk runs the next rebuild.
        ChunkModelHold Models;
        // The meshes under a Scene-conform run, read again only when the scene TLAS changes.
        SceneConformDigest SceneDigest;
        // The terrain ground in the reach this recipe reads.
        ConformGroundWatch Ground;
        // Validation lines last logged for this recipe (a retired profile), so
        // they log once per change rather than once per frame.
        std::vector<std::string> LoggedValidation;
        // Last reported water-fill state, so the diagnostics log once per change
        // rather than once per rebuild.
        SplineGeometry::SplineFillDiagnostics LastFillDiagnostics{};
        WaterFillOutcome LastFillOutcome = WaterFillOutcome::Built;
        SplineChunkCommit Chunks;
        // The verge's chunks (Components::BuildsVerge), one per strip chunk, under their own material.
        SplineChunkCommit VergeChunks;
        // The look the chunk renderers carry.
        ExtrudeLook AppliedLook;
        // The trims the chunks were built with (SplinePavingController::RoadTrims). A change rebuilds with no settle.
        std::vector<PavingRoadTrim> AppliedTrims;
        // Why the last build made no chunk. Empty when it made one.
        std::string_view EmptyReason;
        bool LastBuildFailed = false; // a step threw, and the pieces are those of the build before
        RecipeWakeMark Wake;
    };

    struct Candidate
    {
        ECS::EntityHandle Entity{};
        Components::SplineExtrude Recipe{};
        // Saved with the retired Rectangle profile: built into nothing and
        // reported (CarriesRetiredWallProfile).
        bool RetiredProfile = false;
        uint32 SplineDataIndex = 0;
        uint32 SplineDataGeneration = 0;
        // The placer's frame: its anchor (WorldPosition::FrameAnchor) and its matrix relative to the anchor.
        Mathematics::WorldPosition Anchor{};
        Mathematics::Matrix4x4 FrameMatrix;
    };

    // What one update hands each recipe.
    struct UpdateContext;

    // Observes one recipe and builds it when it is due. Returns true when it is at rest: only a signal or a written
    // column can change what the next observation finds.
    bool UpdateRecipe(UpdateContext& context, const Candidate& candidate, ExtrudeState& state);
    // Copies what the build of `candidate` reads, `observed`, out of the world.
    void StartBuild(UpdateContext& context, const Candidate& candidate, const ObservedState& observed,
                    ExtrudeState& state);
    // Runs the steps of the build that can run now, and lands it after the last one when the paved regions of its road
    // allow it. `groundRevision` is the raw ground of `observed` (ConformGroundFeed::Revision).
    void AdvanceBuild(UpdateContext& context, const Candidate& candidate, const RoadRegions& regions,
                      const ObservedState& observed, uint64 groundRevision, ExtrudeState& state);
    // Whether the terrain heights and the scene's meshes under the build's run can be read now. Asks for them, and sets
    // the build state of a recipe that waits.
    bool IsGroundReady(UpdateContext& context, ECS::EntityHandle entity, ExtrudeState& state);
    // Gives the recipe the meshes of its finished build, with the look that it has now.
    void LandBuild(UpdateContext& context, const Candidate& candidate, const ObservedState& observed,
                   uint64 groundRevision, ExtrudeState& state);
    // Ends a build whose step threw. The old pieces stay, and nothing starts it again until an input changes.
    void FailBuild(UpdateContext& context, const Candidate& candidate, const RoadRegions& regions,
                   const ObservedState& observed, uint64 groundRevision, ExtrudeState& state);
    // Marks the recipe as built from the inputs `builtFrom`. Its state is Pending when an edit came during the build: that
    // edit builds next.
    static void EndBuild(UpdateContext& context, ECS::EntityHandle entity, const ObservedState& observed,
                         const ObservedState& builtFrom, ExtrudeState& state);
    // The state of a recipe whose pieces stand for its inputs: built, held by a model that still loads near it, or
    // failed when the last build was.
    static void SetBuiltState(UpdateContext& context, ECS::EntityHandle entity, const ExtrudeState& state);
    static ExtrudeLook LookOf(const Components::SplineExtrude& recipe);
    // Gives the chunks the look of `recipe`.
    void Rebind(UpdateContext& context, const Components::SplineExtrude& recipe, ExtrudeState& state);
    // Whether a network member on a recipe's entity was written since the last call.
    bool MembersWritten(ECS::World& world);

    // The candidate of one recipe entity, copied out of the world.
    static Candidate MakeCandidate(ECS::World& world, ECS::EntityHandle entity, const Components::SplineComponent& spline,
                                   const Components::SplineExtrude& recipe, const Components::WorldTransform& transform);

    // Destroys the strip's and the verge's chunk entities, releases their keys and abandons a build that runs. Returns
    // true when an entity was destroyed.
    static bool RetireChunks(ECS::World& world, Rendering::MeshGPURegistry* registry, ExtrudeState& state);

    // The pending conform targets of `world`, collected once per Update on the first call.
    std::span<const PendingConformTarget> PendingTargets(ECS::World& world);

    // The renderer every chunk of `recipe` carries, with the recipe's material when it is
    // renderable and the minted default otherwise.
    Components::MeshRenderer ChunkRenderer(Engine::Renderer::RenderServices* renderServices,
                                           const Components::SplineExtrude& recipe);

    // Drops all cached state after a world reset WITHOUT destroying anything
    // (SplineChunkCommit::DropAfterWorldReset).
    void DropStateAfterWorldReset(Rendering::MeshGPURegistry* meshRegistry);

    FlatMap<ECS::EntityHandle, ExtrudeState> m_States; // key: spline entity
    RecipeWakeList<Components::SplineExtrude, ExtrudeState> m_Wakes;
    ECS::ChangeGate m_MemberGate;
    uint64 m_RoadTrimsVersion = 0;
    uint64 m_OfferVersion = 0;
    bool m_OfferedStripsReady = false;
    std::vector<PendingConformTarget> m_PendingTargets;
    bool m_PendingTargetsCollected = false;
    // World::GetLifecycleResetGeneration() as of the last Update.
    uint64 m_LastWorldResetGeneration = 0;
    bool m_DefaultMaterialRegistered = false;
    RecipeMaterials m_Materials;
};

} // namespace GameEngine::SplineRecipes
