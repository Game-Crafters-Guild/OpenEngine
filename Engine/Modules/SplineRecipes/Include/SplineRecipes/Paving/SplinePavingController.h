#pragma once

#include "Components/AssetRef.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplinePaving.h"
#include "ECS/ECS.h"
#include "Mathematics/Vector2.h"
#include "SplineRecipes/ConformGroundWatch.h"
#include "SplineRecipes/Paving/PavedRoads.h"
#include "SplineRecipes/Paving/PavingApproach.h"
#include "SplineRecipes/Paving/PavingRoadTrim.h"
#include "SplineRecipes/Paving/PavingSources.h"
#include "SplineRecipes/Paving/PavingStatus.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineRecipes/SplineChunkCommit.h"
#include "SplineRecipes/Recipe/RecipeMaterials.h"
#include "SplineRecipes/SplineRebuildGate.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
enum class MaterialPatternSymmetry : uint8_t;
}
namespace GameEngine::ECS
{
class World;
}
namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::SplineRecipes
{

struct BuiltPaving;
struct PavingJobPayload;
struct PavingOwnerMeshes;
class PavingInputSignals;
class RecipeSignals;

// Builds every SplinePaving of a world: one lid and one border chunk per region, on the ground under
// the owner's target, as runtime-only chunk entities under the owner. Each group of pavings that can meet
// (PavingGroup) plans and builds in its own frame. The gate is world-wide: a geometry edit rebuilds every
// region after the settle, and a look edit rebinds the chunks.
class SplinePavingController
{
public:
    SplinePavingController();
    ~SplinePavingController();
    SplinePavingController(const SplinePavingController&) = delete;
    SplinePavingController& operator=(const SplinePavingController&) = delete;

    void Update(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                Rendering::MeshGPURegistry& meshRegistry, float32 deltaSeconds,
                RecipeBuildStates& states, RecipeSignals& signals);

    // The units of the last update that an audit can take: every paving is one, because they build as one.
    size_t RecipeCount() const { return m_Gate.LastSeen().Recipes.empty() ? 0u : 1u; }
    // The next update observes the pavings.
    void WakeAll();
    void Shutdown(ECS::World& world, Rendering::MeshGPURegistry* meshRegistry);

    // What the strips of the roads follow, until the next Update.
    PavedRoads Roads() const;
    // Whether the strips have their pieces for PavedRoads::Offered (SplineExtrudeController::OfferedStripsReady). The
    // regions that wait for them land in the next Update.
    void SetOfferedStripsReady(bool ready) { m_Offer.StripsReady = ready; }

    // The approaches of every region an Area's paving owns, at the last rebuild.
    std::span<const PavingApproach> Approaches() const { return m_Approaches; }
    // Rises each time Approaches() is set.
    uint64 ApproachesVersion() const { return m_ApproachesVersion; }

    // What `entity`'s paving did at the last rebuild, or null before its first.
    const PavingStatus* StatusOf(ECS::EntityHandle entity) const;

    // Fills `recipe`'s empty VergeMaterial with the curb material of the first paving along `road`
    // that paves it (its BorderMaterial, else its Material). A set VergeMaterial stays.
    void PrefillVergeMaterial(const ECS::World& world, ECS::EntityHandle road, Components::SplineExtrude& recipe) const;

private:
    // One paving as a rebuild depends on it: its entity, its recipe's geometry key, and what the seams
    // read of its material (the pattern's symmetry tag and the albedo tiling).
    struct ObservedRecipe
    {
        ECS::EntityHandle Entity{};
        Components::SplinePaving Geometry{};
        MaterialPatternSymmetry PatternSymmetry{};
        Mathematics::Vector2 PatternTilesPerUV{1.0f, 1.0f};

        bool operator==(const ObservedRecipe&) const = default;
    };

    struct ObservedState
    {
        std::vector<ObservedRecipe> Recipes;
        std::vector<PavingSplineObservation> Splines;
        std::vector<uint64> Junctions;
        // Each group's anchor (PavingGroup::Anchor). It reads exact positions, which the 32-bit matrices of Splines round.
        std::vector<Mathematics::WorldPosition> GroupAnchors;
        uint64 SurfaceRevision = 0;

        bool operator==(const ObservedState&) const = default;
    };

    // What an owner's chunks were bound with.
    struct OwnerLook
    {
        Components::MaterialRef Material;
        Components::MaterialRef BorderMaterial;
        bool CastShadows = true;
        bool ReceiveShadows = true;
        // The sum of RecipeMaterials::Revision over the owner's materials, its courses' included. A move rebinds the
        // chunks: a missing material gives way to the built-in one, and the band copies the document that landed.
        uint64 MaterialRevisions = 0;

        bool operator==(const OwnerLook&) const = default;
    };

    // The courses of one material along the seams of an owner's regions, one slot per region.
    struct CourseChunks
    {
        Components::MaterialRef Material;
        SplineChunkCommit Chunks;
    };

    // The chunks of the regions one paving owns: one lid, one border and one crossfade band slot per
    // region, and the courses per course material.
    struct OwnerState
    {
        SplineChunkCommit Lid;
        SplineChunkCommit Border;
        SplineChunkCommit Band;
        std::vector<CourseChunks> Courses;
        OwnerLook Look;
        bool Built = false;
    };

    // The trims of finished regions that wait for the strips of their roads (PavedRoads::Offered).
    struct StripOffer
    {
        std::optional<PavingRoadTrims> Trims;
        uint64 Version = 0;
        bool StripsReady = false;
    };

    struct AsyncBuildState;

    // Observes the pavings and builds them when they are due. Returns true when they are at rest: only a signal can
    // change what the next observation finds.
    bool UpdatePavings(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                       Rendering::MeshGPURegistry& meshRegistry, float32 deltaSeconds,
                       RecipeBuildStates& states, RecipeSignals& signals);
    void SetRoadTrims(PavingRoadTrims trims);
    bool OutputsAlive(const ECS::World& world) const;
    // Whether the recipes, splines and materials of the last observation read the same now. The audit's reading.
    bool LastObservationStands(ECS::World& world) const;

    bool RebuildSynchronous(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                            Rendering::MeshGPURegistry& meshRegistry,
                            const PavingWorld& observed, const ObservedState& current, PavingWorld paved,
                            RecipeBuildStates& states, RecipeSignals& signals);
    void AdvanceAsyncBuild(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                           Rendering::MeshGPURegistry& meshRegistry,
                           const PavingWorld& observed, const ObservedState& current,
                           RecipeBuildStates& states, RecipeSignals& signals);
    void DispatchOrFinishMeshing(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                                 Rendering::MeshGPURegistry& meshRegistry,
                                 const PavingWorld& observed, const ObservedState& current, ObservedState builtFor,
                                 const std::shared_ptr<PavingJobPayload>& payload, RecipeBuildStates& states);
    bool CommitBuiltPaving(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                           Rendering::MeshGPURegistry& meshRegistry,
                           const PavingWorld& observed, const ObservedState& current, const ObservedState& builtFor,
                           BuiltPaving& built, RecipeBuildStates& states);
    // Whether the finished regions keep their old pieces for one more update: they offer the trims `next` to the strips
    // of the roads that they cut or did cut, and land with those strips.
    bool HoldForStrips(ECS::World& world, const PavingRoadTrims& next);
    void WithdrawOffer();
    void CancelPendingBuild();
    void JoinRetiredBuilds();
    void PruneRetiredTasks();
    bool CommitOwner(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                     Rendering::MeshGPURegistry& meshRegistry,
                     const PavingCandidate& owner, OwnerState& state, PavingOwnerMeshes& meshes);
    void Rebind(ECS::World& world, Engine::Renderer::RenderServices* renderServices, const PavingWorld& paved);
    // The look of `recipe` with the loads of its own materials counted; the caller adds those of the courses.
    OwnerLook LookOf(Engine::Renderer::RenderServices* renderServices, const Components::SplinePaving& recipe);
    Components::MeshRenderer RendererFor(Engine::Renderer::RenderServices* renderServices,
                                         const Components::MaterialRef& material, const OwnerLook& look);
    // The renderer of a seam band: `material` with the UV1 crossfade on, registered under a GUID derived
    // from the material it binds.
    Components::MeshRenderer BandRendererFor(Engine::Renderer::RenderServices* renderServices,
                                             const Components::MaterialRef& material, const OwnerLook& look);
    static bool RetireOwner(ECS::World& world, OwnerState& owner, Rendering::MeshGPURegistry* registry);
    bool RetireAll(ECS::World& world, Rendering::MeshGPURegistry* registry);

    SplineRebuildGate<ObservedState> m_Gate;
    ConformHold m_Hold;
    ConformHold m_MeshWait; // of a finished plan whose rays land on the scene's meshes
    // The ground under all pavings' runs and the reach they read.
    ConformGroundWatch m_Ground;
    uint32 m_LoggedConformMisses = 0;
    // Key: the owning paving.
    FlatMap<ECS::EntityHandle, OwnerState> m_Owners;
    PavingRoadTrims m_RoadTrims;
    uint64 m_RoadTrimsVersion = 0;
    std::vector<PavingApproach> m_Approaches;
    uint64 m_ApproachesVersion = 0;
    std::vector<ECS::EntityHandle> m_HeldRoads;    // PavedRoads::Held
    std::vector<ECS::EntityHandle> m_PendingRoads; // PavedRoads::Pending
    StripOffer m_Offer;
    // Key: the paving.
    FlatMap<ECS::EntityHandle, PavingStatus> m_Statuses;
    // Key: the paving; the notices last reported for it.
    FlatMap<ECS::EntityHandle, std::vector<std::string>> m_LoggedNotices;
    // Key: the paving; its state at the last rebuild, kept while the gate waits.
    FlatMap<ECS::EntityHandle, std::pair<BuildState, std::string_view>> m_LastStates;
    uint64 m_LastWorldResetGeneration = 0;
    bool m_DefaultMaterialRegistered = false;
    RecipeMaterials m_Materials;
    std::unique_ptr<AsyncBuildState> m_Async;
    std::unique_ptr<PavingInputSignals> m_Inputs;
    uint64 m_GroundPosition = 0;
    // The last observation left nothing to wait for.
    bool m_AtRest = false;
};

} // namespace GameEngine::SplineRecipes
