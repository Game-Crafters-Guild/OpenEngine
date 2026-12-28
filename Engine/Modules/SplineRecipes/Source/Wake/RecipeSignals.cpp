#include "SplineRecipes/Wake/RecipeSignals.h"

#include "Components/GeneratedEntity.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Logger/Logger.h"
#include "Scene/SceneTlas.h"
#include "SplineRecipes/SplineSurfaceConform.h"

#include <algorithm>
#include <utility>

namespace GameEngine::SplineRecipes
{
namespace
{

// Only the recipe controllers make generated entities, so their number changes outside an update when one is lost.
size_t CountPieces(ECS::World& world)
{
    return world.Query<ECS::Read<Components::GeneratedEntity>>().IncludeDisabled().Count();
}

} // namespace

void RecipeSignals::BeginUpdate(ECS::World& world, size_t recipeCount)
{
    m_World = &world;
    m_GroundRead = false;
    m_SceneMeshes.reset();
    m_PiecesLost = CountPieces(world) != m_Pieces;
    m_AuditIndex = recipeCount == 0u ? 0u : static_cast<size_t>(m_AuditTurn++ % recipeCount);
}

void RecipeSignals::EndUpdate(ECS::World& world)
{
    m_Pieces = CountPieces(world);
    if (m_SceneMeshes.has_value())
        m_TlasReader.RequestNext(world);
    else
        m_TlasReader.Stop();
}

void RecipeSignals::Reset()
{
    m_Pieces = 0;
    m_AuditTurn = 0;
    m_TlasReader.Stop();
}

ConformGroundFeed& RecipeSignals::Ground()
{
    if (!std::exchange(m_GroundRead, true))
        m_Ground.Read(*m_World, ResolveTerrainModifierSystem());
    return m_Ground;
}

Scene::SceneTlas* RecipeSignals::SceneMeshes()
{
    if (!m_SceneMeshes.has_value())
        m_SceneMeshes = m_TlasReader.Ready(*m_World);
    return *m_SceneMeshes;
}

bool RecipeSignals::ReadMeshesUnder(const Mathematics::WorldPosition& anchor, const Mathematics::AABB& runBounds,
                                    SceneConformDigest& digest)
{
    Scene::SceneTlas* const meshes = SceneMeshes();
    if (!meshes)
        return false;
    RefreshSceneConformDigest(*m_World, *meshes, anchor, runBounds, digest);
    return true;
}

bool RecipeSignals::MeshesChangedUnder(SceneConformDigest& digest)
{
    const uint64 before = digest.Value;
    ReadMeshesUnder(digest.Anchor, digest.RunBounds, digest);
    return digest.Value != before;
}

bool RecipeSignals::HoldForMeshes(ConformHold& hold)
{
    SceneMeshes(); // asks for a later tree at the end of the update
    return HoldForSceneMeshes(*m_World, hold);
}

size_t RecipeSignals::TakeAuditTurn(size_t kindCount)
{
    const size_t index = std::min(m_AuditIndex, kindCount);
    m_AuditIndex = m_AuditIndex >= kindCount ? m_AuditIndex - kindCount : static_cast<size_t>(-1);
    return index;
}

void RecipeSignals::RecordAudit(ECS::EntityHandle recipe, bool missed, std::string_view kind)
{
    ++m_Counts.Audited;
    if (!missed)
        return;
    ++m_Counts.Missed;
    const auto* name = m_World->GetComponent<Components::Name>(recipe);
    Logger::Log::Error("Spline recipes: the {} on '{}' (entity {}) was out of date: its spline, settings, place or "
                       "ground changed, and nothing said so. It is built again now. Report the last edit before "
                       "this line.",
                       kind, name ? name->View() : std::string_view(), recipe.ToString());
}

} // namespace GameEngine::SplineRecipes
