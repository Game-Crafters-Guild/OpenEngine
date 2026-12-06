#pragma once

#include "CBTTerrain/CBTLayout.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"

#include <cstdint>

namespace GameEngine::Rendering
{
struct CameraData;
}

namespace GameEngine::CBTTerrainECS
{

/// The anchor of cube face `face` (cbt_planet_page.glsl): the projection on the face of `eye`, the eye from the
/// planet's center, as a level-0 lattice point in texels of a face of `samples` a side, split by
/// TerrainECS::SplitLatticeCoordinate. The texel is signed: an eye past the face's edge gives a point off the face.
CBTTerrain::CBTPlanetPageAnchor PlanetPageAnchor(uint32_t face, const Mathematics::Vector3F64& eye, uint32_t samples);

/// The planet page tail of the surface params: the eye (from `planetCenter`, and relative to the render origin) and
/// the anchor of every face of `samples` a side, all from the camera's exact eye. `planetCenter` is the planet
/// entity's exact world position.
void FillPlanetPageParams(const Rendering::CameraData& cam, const Mathematics::WorldPosition& planetCenter,
                          uint32_t samples, CBTTerrain::CBTSurfaceParams& out);

/// The camera's altitude in meters over a sphere of `radius` about `planetCenter`, the planet entity's exact
/// world position, from the camera's exact eye: the classify's near-bias input (CBTNearBias.h).
float PlanetCameraAltitude(const Rendering::CameraData& camera, const Mathematics::WorldPosition& planetCenter,
                           float radius);

} // namespace GameEngine::CBTTerrainECS
