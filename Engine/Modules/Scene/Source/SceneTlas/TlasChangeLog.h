#pragma once

#include "Mathematics/WorldBounds.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::Scene::Internal
{

// The boxes that the leaves of a SceneTlas left and took in its last versions, for a reader that asks whether a place
// changed since the version that it read. In doubt the answer is yes: for a version that the log does not reach back
// to, and for a version of another tree. The TLAS writes it under its unique lock.
class TlasChangeLog
{
public:
    // Past this number the oldest boxes go. A test of one box takes about a nanosecond, and a walk of the tree tens of
    // microseconds: the test of a full log stays far below the walk that it saves.
    static constexpr uint32 kMaxBoxes = 1024u;

    explicit TlasChangeLog(uint64 firstVersion);

    // A leaf left or took `box` in the change that makes `version`. Versions never go down from call to call.
    void Add(const Mathematics::WorldBounds& box, uint64 version);
    // Anything can have changed in the change that makes `version`.
    void AddEverything(uint64 version);
    // Whether a leaf left or took a box that meets `place` after `version`.
    bool MeetsSince(uint64 version, const Mathematics::WorldBounds& place) const;

private:
    struct Change
    {
        Mathematics::WorldBounds Box;
        uint64 Version = 0u;
    };

    // A ring once it is full: m_Oldest is then its first box, and the next one takes that place.
    std::vector<Change> m_Changes;
    uint32 m_Oldest = 0u;
    // Every change after this version is in the ring.
    uint64 m_CompleteSince = 0u;
};

} // namespace GameEngine::Scene::Internal
