#pragma once

// The one rule of both surfaces by which an agent with no order makes way: who, how often, how long, the walk back and
// the depth of a chain. Each surface finds the place aside: cells on a grid (NavigationStandingMakeWay.cpp), points
// off the walker's route on a mesh (NavigationMeshMakeWay.cpp). Private to PathfindingECS.

#include "Pathfinding/PathfindingTypes.h"
#include "Types/Types.h"

namespace GameEngine::PathfindingECS::MakeWay
{

// A blocked agent that does not get way solves again at most once in this time: often enough to take
// a way that opens, rarely enough that a stand-off costs no solve budget. An agent with no order decides
// to make way at most once in this time.
inline constexpr float32 kBlockedRetrySeconds = 1.0f;
// The longest an agent stands aside for one other: an agent that has not passed by then is not coming.
inline constexpr float32 kMakeWayHoldSeconds = 2.0f;
// An agent waits Pathfinding::kDestinationHolderWaitSeconds for a body with a destination to leave its destination
// cell: one retry period more than the hold of a ring make-way. A holder that makes way is waited for longer.
static_assert(Pathfinding::kDestinationHolderWaitSeconds >= kMakeWayHoldSeconds + kBlockedRetrySeconds);
// The deepest make-way of an agent with no order. An agent that walks back from a make-way of this depth moves no
// other agent, so the agents that one order moves stay bounded.
inline constexpr uint8 kDeepestMakeWay = 2;
// Seconds a walk back may go without a new leg before it ends where the agent stands.
inline constexpr float32 kWalkHomeGiveUpSeconds = Pathfinding::kDestinationHolderWaitSeconds;

// True when an agent may make way now for an agent in whose way it stands: it has no order, does not hold its place,
// does not make way or walk back already, and its retry period is over.
inline bool MayMakeWay(bool hasOrder, bool holdsPlace, bool makesWay, float32 retryTime, float32 currentTime)
{
    return !hasOrder && !holdsPlace && !makesWay && currentTime >= retryTime;
}

// The depth of the make-way that a passer starts for an agent with no order in its way: 1 for a passer with an
// order, one more than its own for a passer that walks back from a make-way less deep than kDeepestMakeWay, else 0:
// the passer moves no agent.
inline uint8 DepthOfStandingMakeWay(bool passerHasOrder, bool passerWalksBack, uint8 passerDepth)
{
    if (passerHasOrder)
        return 1;
    return passerWalksBack && passerDepth < kDeepestMakeWay ? static_cast<uint8>(passerDepth + 1) : 0;
}

// The latest end of a make-way whose walk aside takes `walkSeconds`: kMakeWayHoldSeconds and twice the walk, as the
// agent walks out of the way and the other agent then comes through.
inline float32 MakeWayUntil(float32 walkSeconds, float32 currentTime)
{
    return currentTime + kMakeWayHoldSeconds + 2.0f * walkSeconds;
}

// True when a make-way ends: its passer moves on no more (it is gone, or has no order and walks no way back), the
// passer has gone by, or the make-way's time `until` is over.
inline bool MakeWayEnds(bool passerMovesOn, bool passerHasGoneBy, float32 until, float32 currentTime)
{
    return !passerMovesOn || passerHasGoneBy || currentTime >= until;
}

} // namespace GameEngine::PathfindingECS::MakeWay
