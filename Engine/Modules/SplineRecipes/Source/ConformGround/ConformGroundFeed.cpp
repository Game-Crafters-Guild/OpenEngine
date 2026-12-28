#include "SplineRecipes/ConformGroundFeed.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "../SplineSurfaceConformInternal.h"
#include "TerrainECS/PlanarHeightfieldEditCursor.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <cstddef>

namespace GameEngine::SplineRecipes
{
namespace
{

// The changes a log keeps. A camera sweep lands tens of pages an update, so a reader can miss many updates.
constexpr size_t kKeptChanges = 1024;

Mathematics::Rect OnGround(const Mathematics::AABB& reach)
{
    return Mathematics::Rect::FromEdges(reach.min.x, reach.min.z, reach.max.x, reach.max.z);
}

} // namespace

struct ConformGroundFeed::TerrainCursor
{
    ECS::EntityHandle Entity{};
    TerrainECS::PlanarHeightfieldEditCursor Edits;
    TerrainECS::SurfaceHeightPageStamp Pages;
    bool Seen = false;
};

ConformGroundFeed::ConformGroundFeed() = default;
ConformGroundFeed::~ConformGroundFeed() = default;

void ConformGroundWatch::RecordBuild(const ConformMissTally& tally)
{
    m_FollowPages = tally.Misses > 0u || tally.CoarseHeights > 0u;
}

bool ConformGroundFeed::ChangeLog::MeetsSince(uint64 seen, const Mathematics::Rect& reach) const
{
    if (seen < First)
        return true;
    return std::any_of(Changes.begin() + static_cast<std::ptrdiff_t>(seen - First), Changes.end(),
                       [&reach](const Mathematics::Rect& change) { return change.Overlaps(reach); });
}

void ConformGroundFeed::ChangeLog::DropOldest()
{
    if (Changes.size() <= kKeptChanges)
        return;
    const size_t dropped = Changes.size() - kKeptChanges / 2;
    Changes.erase(Changes.begin(), Changes.begin() + static_cast<std::ptrdiff_t>(dropped));
    First += dropped;
}

void ConformGroundFeed::Read(ECS::World& world, const TerrainECS::TerrainModifierSystem* modifierSystem)
{
    m_ModifierSystem = modifierSystem;
    m_Edits.DropOldest();
    m_Pages.DropOldest();
    const uint64 heights = ConformTerrainSetRevision(world, nullptr, UnboundedConformRun());
    const uint64 stamps[2] = {
        heights, modifierSystem ? ConformTerrainSetRevision(world, modifierSystem, UnboundedConformRun()) : heights};
    const uint64 before = m_Edits.End() + m_Pages.End();
    ReadTerrains(world);
    if (stamps[0] == m_SetStamps[0] && stamps[1] == m_SetStamps[1] && m_Edits.End() + m_Pages.End() == before)
        return;
    m_SetStamps[0] = stamps[0];
    m_SetStamps[1] = stamps[1];
    ++m_Position;
}

uint64 ConformGroundFeed::Revision(ECS::World& world, ConformGroundWatch& watch, const Mathematics::AABB& reach,
                                   ConformGroundTerms terms)
{
    const uint64 setStamp = m_SetStamps[static_cast<size_t>(terms)];
    const bool newReach = watch.m_Revision == 0u || reach != watch.m_Reach || terms != watch.m_Terms;
    bool moved = newReach;
    if (newReach || setStamp != watch.m_SetStamp)
    {
        const uint64 terrainSet = ConformTerrainSetRevision(
            world, terms == ConformGroundTerms::HeightsAndBakes ? m_ModifierSystem : nullptr, reach);
        moved = moved || terrainSet != watch.m_TerrainSet;
        watch.m_TerrainSet = terrainSet;
        ++m_Folds;
    }
    const Mathematics::Rect ground = OnGround(reach);
    moved = moved || m_Edits.MeetsSince(watch.m_EditsSeen, ground);
    if (moved || (watch.m_FollowPages && m_Pages.MeetsSince(watch.m_PagesSeen, ground)))
        ++watch.m_Revision;
    if (moved)
        watch.m_GroundRevision = watch.m_Revision;
    watch.m_Reach = reach;
    watch.m_Terms = terms;
    watch.m_SetStamp = setStamp;
    watch.m_EditsSeen = m_Edits.End();
    watch.m_PagesSeen = m_Pages.End();
    return watch.m_Revision;
}

bool ConformGroundFeed::Follow(ECS::World& world, ConformGroundWatch& watch)
{
    const uint64 before = watch.m_Revision;
    return Revision(world, watch, watch.m_Reach, watch.m_Terms) != before;
}

void ConformGroundFeed::ReadTerrains(ECS::World& world)
{
    auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!terrainService)
    {
        m_Terrains.clear();
        return;
    }
    for (TerrainCursor& cursor : m_Terrains)
        cursor.Seen = false;
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [this, terrainService](ECS::EntityHandle entity, const Components::Terrain& terrain,
                               const Components::WorldTransform& worldTransform)
        {
            if (terrain.Domain == Components::TerrainDomain::Planar)
                ReadTerrain(terrainService->SurfaceQuery(terrain, worldTransform), entity);
        });
    std::erase_if(m_Terrains, [](const TerrainCursor& cursor) { return !cursor.Seen; });
}

void ConformGroundFeed::ReadTerrain(const TerrainECS::SurfaceHeightQuery& query, ECS::EntityHandle terrain)
{
    if (!query.IsValid())
        return;
    const auto found = std::find_if(m_Terrains.begin(), m_Terrains.end(),
                                    [terrain](const TerrainCursor& cursor) { return cursor.Entity == terrain; });
    if (found == m_Terrains.end())
    {
        // DropOldest leaves kKeptChanges at most, so the logs do not grow while pages stream.
        m_Edits.Changes.reserve(2 * kKeptChanges);
        m_Pages.Changes.reserve(2 * kKeptChanges);
        // The digest of the terrain set reports a new terrain.
        TerrainCursor& cursor = m_Terrains.emplace_back();
        cursor.Entity = terrain;
        cursor.Edits.Reset(query);
        cursor.Pages = query.PageStamp();
        cursor.Seen = true;
        return;
    }
    found->Seen = true;
    found->Edits.CollectEdits(query, m_Edits.Changes);
    // A record that does not reach back to the cursor may hold any page change of the terrain.
    if (!query.CollectPageChanges(found->Pages, m_Pages.Changes))
        m_Pages.Changes.push_back(query.Footprint());
    found->Pages = query.PageStamp();
}

} // namespace GameEngine::SplineRecipes
