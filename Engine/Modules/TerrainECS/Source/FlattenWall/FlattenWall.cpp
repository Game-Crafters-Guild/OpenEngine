#include "TerrainECS/FlattenWall/FlattenWall.h"

#include "Types/FormatNumber.h"

#include <string>

namespace GameEngine::TerrainECS
{
namespace
{

// The slope in whole degrees, with one decimal when the whole number reads as the limit.
std::string FormatSlopeDegrees(float32 degrees)
{
    const std::string whole = FormatFixed(degrees, 0);
    if (whole != FormatFixed(kFlattenWallSlopeLimitDegrees, 0))
        return whole;
    return FormatFixed(degrees, 1);
}

// The drop in whole meters, with one decimal under 1 m.
std::string FormatDrop(float32 meters)
{
    return FormatMeters(meters, meters < 1.0f ? 1 : 0);
}

// The second sentence: what makes the wall, and the wall. The drop at the edge when it alone makes the wall; else the
// ground that the ramp meets.
std::string DescribeWallCause(const FlattenWall& wall)
{
    const std::string falloff = FormatMeters(wall.RampMeters, 1);
    std::string text;
    if (wall.DropMakesWall)
    {
        text = wall.SplineShape ? "This corridor " : "This volume ";
        text += wall.Cut ? "cuts " + FormatDrop(wall.DropMeters) + " below the ground"
                         : "raises the ground " + FormatDrop(wall.DropMeters);
        text += " with a " + falloff + " falloff";
    }
    else
    {
        text = wall.SplineShape ? "The " + falloff + " falloff of this corridor meets "
                                : "The " + falloff + " falloff of this volume meets ";
        text += wall.Cut ? "ground that rises" : "ground that falls away";
    }
    text += ", which makes a wall of " + FormatSlopeDegrees(wall.SlopeDegrees) +
            " degrees that the terrain cannot draw cleanly.";
    return text;
}

// The last sentence: the target that keeps the ground near where it is. It is the other fix when a Falloff removes the
// wall, and the only one when none does. It fixes only a wall that the drop makes (FlattenWall::DropMakesWall).
std::string DescribeWallFix(const FlattenWall& wall)
{
    const bool other = wall.FalloffClears;
    std::string text;
    if (wall.RelativeToVolume)
    {
        if (wall.SplineShape)
            text = other ? "Or put the spline's points on the ground" : "Put the spline's points on the ground";
        else
            text = other ? "Or move the volume to the ground" : "Move the volume to the ground";
        text += wall.Cut ? " and set Height Offset to the depth that you want (for example -3 m)."
                         : " and set Height Offset to the height that you want (for example 3 m).";
    }
    else
    {
        text = other ? "Or set Target Height" : "Set Target Height";
        text += " closer to the ground, which is at " + FormatMeters(wall.GroundMeters, 0) + " here.";
    }
    return text;
}

} // namespace

std::string DescribeFlattenWallFalloff(const FlattenWall& wall)
{
    const std::string falloff = FormatMeters(wall.FalloffNeededMeters, 0);
    return wall.FalloffClears ? "Set Falloff to " + falloff + " to remove this wall."
                              : "Even a Falloff of " + falloff + " leaves this wall.";
}

std::string DescribeFlattenWall(const FlattenWall& wall)
{
    std::string text = DescribeFlattenWallFalloff(wall) + " " + DescribeWallCause(wall);
    if (wall.DropMakesWall)
        text += " " + DescribeWallFix(wall);
    else if (!wall.FalloffClears)
        text += " A narrower Falloff that stops before the slope removes this wall.";
    return text;
}

} // namespace GameEngine::TerrainECS
