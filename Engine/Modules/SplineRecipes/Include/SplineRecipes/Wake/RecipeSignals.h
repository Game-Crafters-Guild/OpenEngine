#pragma once

#include "ECS/Entity.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/WorldPosition.h"
#include "Scene/SceneTlasReader.h"
#include "SplineRecipes/ConformGroundFeed.h"
#include "SplineRecipes/Wake/RecipeWakeCounts.h"
#include "Types/Types.h"

#include <cstddef>
#include <optional>
#include <string_view>

namespace GameEngine::ECS { class World; }

namespace GameEngine::SplineRecipes
{

struct ConformHold;
struct SceneConformDigest;

// What the recipe kinds share in one update: the changes that no kind can see on its own columns, and the recipe that
// the update audits. Main thread only.
class RecipeSignals
{
public:
    // Starts an update. `recipeCount` is the audit's round: the recipes of every kind.
    void BeginUpdate(ECS::World& world, size_t recipeCount);
    // Ends it: records the generated pieces that stand, and asks for a later scene TLAS when a recipe reads it.
    void EndUpdate(ECS::World& world);
    // Forgets the world: the next update takes every signal as raised.
    void Reset();

    // The ground, read at the first call of the update. No build changes it.
    ConformGroundFeed& Ground();

    // The scene TLAS of this update, or null while its work runs. No recipe waits for it.
    Scene::SceneTlas* SceneMeshes();
    // Reads the meshes under a run into `digest` (RefreshSceneConformDigest). False when this update has no tree: then
    // `digest` stands, and the recipe must come back.
    bool ReadMeshesUnder(const Mathematics::WorldPosition& anchor, const Mathematics::AABB& runBounds,
                         SceneConformDigest& digest);
    // Reads the meshes under a recipe at rest again, from the tree of this update. True when they changed.
    bool MeshesChangedUnder(SceneConformDigest& digest);
    // HoldForSceneMeshes on the tree of this update.
    [[nodiscard]] bool HoldForMeshes(ConformHold& hold);

    // Generated pieces left the world since the last update, and the recipes did not take them.
    bool PiecesLost() const { return m_PiecesLost; }

    void CountObservation() { ++m_Counts.Observed; }

    // Gives `kindCount` recipes of one kind their turns in the audit round: the index of the audited one, or
    // `kindCount` when the audited recipe is of another kind.
    size_t TakeAuditTurn(size_t kindCount);
    // Counts the audit of `recipe`. `missed` says that its inputs changed and no signal woke it: it is reported.
    void RecordAudit(ECS::EntityHandle recipe, bool missed, std::string_view kind);

    const RecipeWakeCounts& Counts() const { return m_Counts; }

private:
    ECS::World* m_World = nullptr;
    ConformGroundFeed m_Ground;
    Scene::SceneTlasReader m_TlasReader;
    std::optional<Scene::SceneTlas*> m_SceneMeshes; // of this update, from the first recipe that reads it
    bool m_GroundRead = false;
    bool m_PiecesLost = true;
    size_t m_Pieces = 0;
    uint64 m_AuditTurn = 0;
    size_t m_AuditIndex = 0;
    RecipeWakeCounts m_Counts;
};

} // namespace GameEngine::SplineRecipes
