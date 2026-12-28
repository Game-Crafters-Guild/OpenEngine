#pragma once

#include "Components/Spline/SplinePlacement.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Mathematics/Matrix4x4.h"
#include "SplineRecipes/ConformGroundWatch.h"
#include "SplineRecipes/Recipe/RecipeMaterials.h"
#include "SplineRecipes/SplinePieceModelCache.h"
#include "SplineRecipes/SplineRebuildGate.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "SplineRecipes/Wake/RecipeWakeList.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::Components
{
struct SplineComponent;
struct WorldTransform;
} // namespace GameEngine::Components
namespace GameEngine::ECS { class World; }
namespace GameEngine::Engine::Renderer { class RenderServices; }
namespace GameEngine::Rendering { class MeshGPURegistry; }
namespace GameEngine::SplineECS { class SplineService; }

namespace GameEngine::SplineRecipes
{

class RecipeBuildStates;

// Builds Components::SplinePlacement: drapes a dense centerline of the sibling spline through Scene::RaycastScene,
// spaces tiles by 3D distance along it and keeps them as RuntimeOnlyEntity children of the recipe entity. The scene
// saves only the recipe; the sampled frames are entity-local and take the spline's world transform here.
class SplinePlacementController
{
public:
    explicit SplinePlacementController(SplinePieceModelCache& modelCache)
        : m_ModelCache(&modelCache)
    {
    }

    // Rebuilds every placement whose spline, transform, recipe or conformed ground changed, once the edit is
    // stable for the settle window. A conforming recipe's first build also waits for its ground (DeferFirstBuild).
    // Retires the tiles of a recipe entity that is gone.
    // `renderServices` may be null for headless CPU generation against `meshRegistry`.
    void Update(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                Rendering::MeshGPURegistry& meshRegistry,
                float32 deltaSeconds, RecipeBuildStates& states, RecipeSignals& signals);

    // The recipes of the last update.
    size_t RecipeCount() const { return m_States.Size(); }
    // The next update observes every recipe.
    void WakeAll() { m_Wakes.WakeAll(); }

    // Destroys every tile and drops all state. Run it against the outgoing world before a clear,
    // because World::Clear can restart entity versions. Update guards clears that no caller sees
    // (World::DeserializeWorld) with the reset generation.
    void Shutdown(ECS::World& world);

private:
    // Everything a rebuild depends on; a change in any part schedules one.
    struct ObservedState
    {
        SplineObservedInputs Spline{};
        // Compared with the component's defaulted memberwise ==, so a future
        // field can never be missed and silently stop rebuilds.
        Components::SplinePlacement Recipe{};
        // The ground the last conform measured (ObservedSurfaceRevision), so a bake or sculpt under a built
        // path places it again. Zero for a ConformMode None recipe, so terrain movement does not delay it.
        uint64 SurfaceRevision = 0;

        bool operator==(const ObservedState&) const = default;
    };

    struct PlacementState
    {
        SplineRebuildGate<ObservedState> Gate;
        // The last build did not load a model and logged it once. RetryMissedModels starts the next build.
        bool MissesModel = false;
        bool CenterlineBudgetLogged = false;
        // Conform misses reported for this entity, so a scene that rebuilds every frame
        // warns when the count moves rather than once per frame.
        uint32 LoggedConformMisses = 0;
        // A rebuild held on a pending BVH (HoldForPendingBvh): not marked built, so it runs again.
        ConformHold Hold;
        // Same on-change contract for the tilt ceiling's held-station count.
        uint32 LoggedTiltClamps = 0;
        std::vector<ECS::EntityHandle> Tiles;
        // The station of each live tile, parallel to Tiles. The mesh pick keys on the station, and dropout
        // can give the same tile count from other stations, so a rebuild compares this sequence, not the count.
        std::vector<uint32> TileStationIndices;
        // The run's world bounds at RunSpline, read again only when the spline changes.
        SplineObservedInputs RunSpline{};
        Mathematics::AABB RunBounds = Mathematics::AABB::Empty();
        // The meshes under a Scene-conform run, read again only when the scene TLAS or the run changes.
        SceneConformDigest SceneDigest;
        // The terrain ground in the reach this recipe reads.
        ConformGroundWatch Ground;
        RecipeWakeMark Wake;
    };

    // One recipe's components, copied out: a rebuild moves rows of the world.
    struct Candidate
    {
        ECS::EntityHandle Entity{};
        Components::SplinePlacement Recipe{};
        uint32 SplineDataIndex = 0;
        uint32 SplineDataGeneration = 0;
        // The placer's frame: its anchor (WorldPosition::FrameAnchor) and its matrix relative to the anchor.
        Mathematics::WorldPosition Anchor{};
        Mathematics::Matrix4x4 FrameMatrix;
    };

    // Observes one recipe and builds it when it is due. Returns true when it is at rest: only a signal or a written
    // column can change what the next observation finds. Sets `worldDirty` when it spawned or destroyed a tile.
    bool UpdateRecipe(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                      Rendering::MeshGPURegistry& meshRegistry, const SplineECS::SplineService& splineService,
                      const Candidate& candidate, float32 deltaSeconds, RecipeBuildStates& states,
                      RecipeSignals& signals, PlacementState& state, bool& worldDirty);

    // The candidate of one recipe entity, copied out of the world.
    static Candidate MakeCandidate(ECS::EntityHandle entity, const Components::SplineComponent& spline,
                                   const Components::SplinePlacement& placement, const Components::WorldTransform& transform);

    // Returns true when tiles were spawned or destroyed (caller flushes the
    // world's deferred commands once per frame).
    bool Rebuild(ECS::World& world, Engine::Renderer::RenderServices* renderServices,
                 Rendering::MeshGPURegistry& meshRegistry,
                 const Candidate& candidate, PlacementState& state);
    static bool RetireTiles(ECS::World& world, PlacementState& state);
    static bool TilesAlive(const ECS::World& world, const PlacementState& state);

    FlatMap<ECS::EntityHandle, PlacementState> m_States; // key: spline entity
    SplinePieceModelCache* m_ModelCache = nullptr;
    uint64 m_SeenMissedModelChanges = 0; // SplinePieceModelCache::MissedModelChanges as of the last Update
    RecipeMaterials m_Materials;
    RecipeWakeList<Components::SplinePlacement, PlacementState> m_Wakes;
    // World::GetLifecycleResetGeneration() as of the last Update.
    uint64 m_LastWorldResetGeneration = 0;
};

} // namespace GameEngine::SplineRecipes
