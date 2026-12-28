#pragma once

#include "Components/Spline/SplineWall.h"
#include "ECS/ECS.h"
#include "Mathematics/Matrix4x4.h"
#include "SplineRecipes/ConformGroundWatch.h"
#include "SplineRecipes/SplineChunkCommit.h"
#include "SplineRecipes/Recipe/RecipeMaterials.h"
#include "SplineRecipes/SplineRebuildGate.h"
#include "SplineRecipes/Wake/RecipeWakeList.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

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

// Builds Components::SplineWall: drapes the sibling spline with the shared conform ray, sweeps the wall
// (SplineWallBuild.h) and commits its chunk meshes under stable keys (SplineChunkCommit.h), so a rebuild
// churns no entities. Its rebuild rules are the extrude's.
class SplineWallController
{
public:
    // Rebuilds every wall whose spline, transform, recipe or conformed ground changed, once the edit is stable
    // for the settle window, and retires the chunks of a wall entity that is gone.
    // `renderServices` may be null for headless CPU generation against `meshRegistry`.
    void Update(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                Rendering::MeshGPURegistry& meshRegistry,
                float32 deltaSeconds, RecipeBuildStates& states, RecipeSignals& signals);

    // The recipes of the last update.
    size_t RecipeCount() const { return m_States.Size(); }
    // The next update observes every recipe.
    void WakeAll() { m_Wakes.WakeAll(); }

    // Releases every chunk mesh and destroys every chunk entity. Run it against the outgoing world before a
    // scene swap clears it, because a chunk handle that survives a clear can match a new entity.
    void Shutdown(ECS::World& world, Rendering::MeshGPURegistry* meshRegistry);

private:
    // Everything a rebuild depends on; a change in any part schedules one.
    struct ObservedState
    {
        SplineObservedInputs Spline{};
        // Compared with the component's defaulted memberwise ==, so a future
        // field can never be missed and silently stop rebuilds.
        Components::SplineWall Recipe{};
        // The ground the last rebuild measured (ObservedSurfaceRevision); zero
        // for a wall that does not conform.
        uint64 SurfaceRevision = 0;

        bool operator==(const ObservedState&) const = default;
    };

    struct WallState
    {
        SplineRebuildGate<ObservedState> Gate;
        bool CenterlineBudgetLogged = false;
        uint32 LoggedConformMisses = 0;
        // A rebuild held on a pending BVH (HoldForPendingBvh): not marked built, so it runs again.
        ConformHold Hold;
        // The terrain ground in the reach this recipe reads.
        ConformGroundWatch Ground;
        // Validation lines last logged for this wall, so they log once per
        // change rather than once per rebuild (ReportRecipeValidation).
        std::vector<std::string> LoggedValidation;
        SplineChunkCommit Chunks;
        // Why the last build made no chunk. Empty when it made one.
        std::string_view EmptyReason;
        RecipeWakeMark Wake;
    };

    struct Candidate
    {
        ECS::EntityHandle Entity{};
        // As authored, for the validation a sanitized value no longer shows.
        Components::SplineWall Authored{};
        // Sanitized: what is compared and built.
        Components::SplineWall Recipe{};
        uint32 SplineDataIndex = 0;
        uint32 SplineDataGeneration = 0;
        // The placer's frame: its anchor (WorldPosition::FrameAnchor) and its matrix relative to the anchor.
        Mathematics::WorldPosition Anchor{};
        Mathematics::Matrix4x4 FrameMatrix;
    };

    // Observes one recipe and builds it when it is due. Returns true when it is at rest: only a signal or a written
    // column can change what the next observation finds. Sets `worldDirty` when it spawned or destroyed a chunk.
    bool UpdateRecipe(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                      Rendering::MeshGPURegistry& meshRegistry, const SplineECS::SplineService& splineService,
                      const Candidate& candidate, float32 deltaSeconds, RecipeBuildStates& states,
                      RecipeSignals& signals, WallState& state, bool& worldDirty);

    // The candidate of one recipe entity, copied out of the world.
    static Candidate MakeCandidate(ECS::EntityHandle entity, const Components::SplineComponent& spline,
                                   const Components::SplineWall& recipe, const Components::WorldTransform& transform);

    bool Rebuild(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                 Rendering::MeshGPURegistry& meshRegistry,
                 const Candidate& candidate, WallState& state);
    // Binds the wall's material and puts its chunk meshes on screen through the
    // chunk commit.
    bool Commit(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                Rendering::MeshGPURegistry& meshRegistry,
                const Candidate& candidate, WallState& state, const std::vector<Mesh>& meshes);
    // Drops all cached state after a world reset WITHOUT destroying anything
    // (SplineChunkCommit::DropAfterWorldReset).
    void DropStateAfterWorldReset(Rendering::MeshGPURegistry* meshRegistry);

    FlatMap<ECS::EntityHandle, WallState> m_States; // key: spline entity
    RecipeWakeList<Components::SplineWall, WallState> m_Wakes;
    // World::GetLifecycleResetGeneration() as of the last Update.
    uint64 m_LastWorldResetGeneration = 0;
    bool m_DefaultMaterialRegistered = false;
    RecipeMaterials m_Materials;
};

} // namespace GameEngine::SplineRecipes
