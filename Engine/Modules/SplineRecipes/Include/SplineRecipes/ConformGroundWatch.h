#pragma once

#include "Mathematics/Geometry.h"
#include "Types/Types.h"

namespace GameEngine::SplineRecipes
{

struct ConformMissTally;

// What a reader's rays and samples take from the ground.
enum class ConformGroundTerms : uint8
{
    Heights,         // the height pages and the overlay: a recipe that conforms by raycast
    HeightsAndBakes, // also the composed ground of the modifier bakes
};

// One reader's place in a ConformGroundFeed: the reach it reads and the revision of the ground there.
class ConformGroundWatch
{
public:
    // A build that lands in a later update reads the ground now. Until RecordBuild tells what it read, the revision
    // follows the pages in the reach: one that lands under a coarse read is not lost.
    void BeginBuild() { m_FollowPages = true; }

    // Records what the build that landed read. A build that read a coarse page or missed follows the pages in its
    // reach. Read the feed and call Revision before the build is marked built, so its own pages do not move it.
    void RecordBuild(const ConformMissTally& tally);

    // Whether the pieces that the recorded build made on the ground of `revision` still stand. A build that read
    // finest heights only still stands after pages landed in its reach.
    [[nodiscard]] bool StandsSince(uint64 revision) const
    {
        return revision >= (m_FollowPages ? m_Revision : m_GroundRevision);
    }

private:
    friend class ConformGroundFeed;

    Mathematics::AABB m_Reach = Mathematics::AABB::Empty();
    ConformGroundTerms m_Terms = ConformGroundTerms::Heights;
    // The place in the feed that the revision stands at.
    uint64 m_SetStamp = 0;
    uint64 m_EditsSeen = 0;
    uint64 m_PagesSeen = 0;
    // The digest of the terrain set in the reach.
    uint64 m_TerrainSet = 0;
    uint64 m_Revision = 0; // 0 before the first Revision
    uint64 m_GroundRevision = 0; // m_Revision at the last change that was not a page
    bool m_FollowPages = true;
};

} // namespace GameEngine::SplineRecipes
