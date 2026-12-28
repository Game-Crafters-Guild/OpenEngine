#pragma once

#include "Scene/SceneTlas.h"
#include "Types/Types.h"

namespace GameEngine::ECS { class World; }

namespace GameEngine::Scene
{

/// The scene TLAS for a reader that comes back every frame and must not wait. The tree can be a few frames behind the
/// world: SceneTlas::SnapshotVersion tells how far, and what moved since then shows in a later Version. While something
/// moves in every frame, each of several readers finds the tree ready in at least every second frame. Main thread only.
class SceneTlasReader
{
public:
    /// The tree of `world`, or null while its work runs: then come back in the next frame. The first call, and the
    /// first after a Stop or for another world, starts that work, so a tree that nobody kept current is not read.
    SceneTlas* Ready(ECS::World& world);

    /// Asks for a later tree, once a frame and after the frame's last read, also when Ready gave null. The work starts
    /// when each reader that missed the tree at hand has read it.
    void RequestNext(ECS::World& world);

    /// The reader needs no tree in this frame.
    void Stop() { *this = {}; }

private:
    void Follow(ECS::World& world);

    uint64 m_World = 0; // World::GetWorldId of the tree that the calls keep current; 0 for none
    // Rounds of the tree (SceneTlasImpl::ReadRound): the one that this reader missed, and the one in which it let
    // the others read first.
    uint64 m_MissedRound = 0;
    uint64 m_YieldedRound = 0;
};

} // namespace GameEngine::Scene
