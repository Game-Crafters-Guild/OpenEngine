#pragma once

#include "Mathematics/WorldPosition.h"
#include "TerrainECS/SurfaceHeightQuery.h"

namespace GameEngine::PathfindingECS
{

struct NavigationBounds;

// The terrain a surface bakes: the terrain under the surface's origin, as TerrainECS resolves it.
struct NavigationTerrainSource
{
    // The planar query, or the planet's spherical query (IsSpherical) when the planet is streamed.
    TerrainECS::SurfaceHeightQuery Query;
    // The terrain under the surface's origin is a planet. A planet covers every point but its center.
    bool Spherical = false;
    // The planet's relief shell from its center, TerrainECS::PlanetReliefShellOf.
    TerrainECS::PlanetReliefShell PlanetRelief;
    // The planet's center: its entity's exact world position.
    Mathematics::WorldPosition PlanetCenter{};
    // There is no query and no planet under the origin, and the first terrain is planar: its
    // heightfield has not been built yet.
    bool Loading = false;

    // True when the planar terrain's footprint touches the XZ rectangle from `min` to `max`.
    bool OverlapsXZ(const Mathematics::WorldPosition& min, const Mathematics::WorldPosition& max) const;
    // True when the terrain is a planet and `bounds` holds a point of its relief: the bake refuses
    // such a surface. Bounds away from the relief read the static geometry only.
    bool ReachesPlanetRelief(const NavigationBounds& bounds) const;
};

} // namespace GameEngine::PathfindingECS
