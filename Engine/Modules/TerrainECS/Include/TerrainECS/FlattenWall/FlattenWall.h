#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <optional>
#include <string>

// A flatten volume whose target is far from the ground under it makes a wall that a height field cannot draw
// cleanly. TerrainModifierSystem measures each flatten volume's wall at edit time (FindFlattenWalls), and the
// Editor and the log show the walls steeper than the limit with the fix.

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::TerrainECS
{

/// The steepest wall, in degrees, that a flatten volume can make with no warning. A height field holds one height
/// for each sample: at 65 degrees a wall rises 2.1 sample spacings between two neighbors and a top-down texture
/// stretches 2.4 times (1 / cos 65). Steeper faces show streaks of stretched texture. At one sample a meter, a 2 m
/// hard step stays under it.
inline constexpr float32 kFlattenWallSlopeLimitDegrees = 65.0f;

/// The worst wall that one flatten volume makes on one terrain (the one that needs the widest Falloff), where it is
/// steeper than kFlattenWallSlopeLimitDegrees and steeper than the ground was before the volume.
struct FlattenWall
{
    ECS::EntityHandle Volume{};
    /// True when the volume lowers the ground there; false when it raises it. When DropMakesWall is false, "there" is
    /// the place of the wall in the ramp.
    bool Cut = true;
    /// True when DropMeters over RampMeters alone makes a wall steeper than the limit. False when the ramp meets
    /// ground that rises (a cut) or falls (a fill) steeply enough to make the wall, with a smaller drop at the edge.
    bool DropMakesWall = true;
    /// True when the volume follows a spline: the fix moves the spline's points.
    bool SplineShape = false;
    /// The flatten's Relative To Volume (UseVolumeHeight): the target is an offset from the volume's height.
    bool RelativeToVolume = true;
    /// How far the volume moves the ground just inside its edge, in meters (always positive).
    float32 DropMeters = 0.0f;
    /// The width of the edge ramp, in meters: Falloff plus Falloff Inward.
    float32 RampMeters = 0.0f;
    /// The wall's slope across one sample spacing of the terrain, in degrees.
    float32 SlopeDegrees = 0.0f;
    /// The world Y of the ground just inside the edge before the volume, in meters.
    float32 GroundMeters = 0.0f;
    /// When FalloffClears: a whole Falloff, in meters, that the measure read with no wall at any place of the edge: the
    /// lowest Falloff of the run of clearing Falloffs that the search finds above the authored one. Else the widest
    /// Falloff tried, which makes a wall.
    float32 FalloffNeededMeters = 0.0f;
    /// False when no Falloff that the measure tried removes the wall: on ground that climbs about as steeply as the
    /// limit, each wider ramp reaches higher ground and asks for more.
    bool FalloffClears = true;
};

/// What `wall` does and how to fix it, in the words of the Inspector's fields. The Inspector, the Terrain panel and
/// the log show this text.
std::string DescribeFlattenWall(const FlattenWall& wall);

/// The first sentence of DescribeFlattenWall: the Falloff that removes `wall`, or the widest that the measure tried.
/// The Inspector shows it alone for each further volume of a selection.
std::string DescribeFlattenWallFalloff(const FlattenWall& wall);

/// The worst wall that a terrain of `world` reports for `volume` (the one that needs the widest Falloff), or none.
std::optional<FlattenWall> FindFlattenWall(ECS::World& world, ECS::EntityHandle volume);

/// A count that rises each time a terrain of this process stores a new measure of its flatten walls (also a terrain
/// made again). A reader compares it with the value it read last. Any thread.
uint64 FlattenWallRevision();

} // namespace GameEngine::TerrainECS
