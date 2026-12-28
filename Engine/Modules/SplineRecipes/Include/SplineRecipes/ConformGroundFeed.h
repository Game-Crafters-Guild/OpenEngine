#pragma once

#include "ECS/ECS.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Rect.h"
#include "SplineRecipes/ConformGroundWatch.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::ECS { class World; }
namespace GameEngine::TerrainECS { class SurfaceHeightQuery; class TerrainModifierSystem; }

namespace GameEngine::SplineRecipes
{

// The changes of the planar terrains' ground, read once for every reader. A reader's revision moves when the terrain
// set in its reach changes, when an edit meets the reach and, while it follows the pages, when a page there changes.
// Main thread only.
class ConformGroundFeed
{
public:
    ConformGroundFeed();
    ~ConformGroundFeed();
    ConformGroundFeed(const ConformGroundFeed&) = delete;
    ConformGroundFeed& operator=(const ConformGroundFeed&) = delete;

    // Reads the changes since the last call. `modifierSystem` gives the bakes to the readers that take them; null
    // when there is none.
    void Read(ECS::World& world, const TerrainECS::TerrainModifierSystem* modifierSystem);

    // A number that rises when Read finds a change. While it stands, no reader's revision moves.
    uint64 Position() const { return m_Position; }

    // The revision of the ground in `reach` (GroundReach, in world meters) at the last Read.
    [[nodiscard]] uint64 Revision(ECS::World& world, ConformGroundWatch& watch, const Mathematics::AABB& reach,
                                  ConformGroundTerms terms);

    // Moves `watch` to the last Read in the reach it had. True when its revision moved, or when it has none yet.
    bool Follow(ECS::World& world, ConformGroundWatch& watch);

    // Test seam: the times a reader folded the terrain set in its reach.
    uint64 GetFoldCountForTests() const { return m_Folds; }

private:
    // One planar terrain's place in its edits and page changes.
    struct TerrainCursor;

    // The last changed rectangles, X along world X and Y along world Z. Each has a number that rises. The oldest
    // leave, and a reader that did not see one of them counts as changed.
    struct ChangeLog
    {
        std::vector<Mathematics::Rect> Changes;
        uint64 First = 0;

        uint64 End() const { return First + Changes.size(); }
        bool MeetsSince(uint64 seen, const Mathematics::Rect& reach) const;
        void DropOldest();
    };

    void ReadTerrains(ECS::World& world);
    void ReadTerrain(const TerrainECS::SurfaceHeightQuery& query, ECS::EntityHandle terrain);

    const TerrainECS::TerrainModifierSystem* m_ModifierSystem = nullptr;
    std::vector<TerrainCursor> m_Terrains;
    ChangeLog m_Edits;
    ChangeLog m_Pages;
    // The digests of the whole terrain set, by ConformGroundTerms.
    uint64 m_SetStamps[2] = {};
    uint64 m_Position = 0;
    uint64 m_Folds = 0;
};

} // namespace GameEngine::SplineRecipes
