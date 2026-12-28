#pragma once

#include "ECS/Entity.h"
#include "SplineRecipes/Paving/PavingRoadTrim.h"
#include "Types/Types.h"

#include <span>

namespace GameEngine::SplineRecipes
{

// What the pavings of a world hand the strips of their roads in one update.
struct PavedRoads
{
    // The arc length that the regions on screen take over, and a number that rises each time it changes.
    const PavingRoadTrims& Trims;
    uint64 TrimsVersion = 0;
    // The roads, sorted, whose region waits for picking data, and those whose region is being built. Their strips keep
    // their pieces.
    std::span<const ECS::EntityHandle> Held;
    std::span<const ECS::EntityHandle> Pending;
    // The trims of finished regions that wait for the strips of the pending roads, so that both land in one update. Null
    // when none waits. OfferVersion rises each time the offer changes.
    const PavingRoadTrims* Offered = nullptr;
    uint64 OfferVersion = 0;
};

} // namespace GameEngine::SplineRecipes
