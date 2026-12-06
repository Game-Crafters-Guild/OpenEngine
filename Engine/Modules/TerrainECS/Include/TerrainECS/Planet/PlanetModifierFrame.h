#pragma once

#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Types.h"

namespace GameEngine::TerrainECS
{

/// The frame of a terrain modifier on a planet: the unit direction from the planet's center to the modifier and a
/// tangent pair at it, in double. A footprint's local meters are (l0, l1) = R * (dot(d, TangentX), dot(d, TangentZ))
/// for a unit surface direction d. The planet modifier bake and the editor's footprint ring both read this frame.
struct PlanetModifierFrame
{
    /// An empty frame: not Valid.
    PlanetModifierFrame() = default;
    /// The frame of a modifier at `modifier` on the planet centered at `planetCenter`, both exact world positions.
    /// The offset is subtracted in double and nothing rounds to float, so a move under a 32-bit step at an Earth
    /// radius moves the frame. A modifier at the center gives a frame that is not Valid.
    PlanetModifierFrame(const Mathematics::WorldPosition& modifier, const Mathematics::WorldPosition& planetCenter);

    Mathematics::Vector3F64 Direction{0.0, 1.0, 0.0};
    Mathematics::Vector3F64 TangentX{1.0, 0.0, 0.0}; ///< CBTTerrain::AnyTangent(Direction): the footprint's local X
    Mathematics::Vector3F64 TangentZ{0.0, 0.0, 1.0}; ///< Direction x TangentX: the footprint's local Z
    float64 CenterDistance = 0.0;                    ///< meters from the planet's center to the modifier
    bool Valid = false;                              ///< false for a modifier at the planet's center
};

} // namespace GameEngine::TerrainECS
