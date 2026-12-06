#include "TerrainECS/Planet/PlanetModifierFrame.h"

#include "CBTTerrain/CBTPlanetShading.h"

namespace GameEngine::TerrainECS
{

PlanetModifierFrame::PlanetModifierFrame(const Mathematics::WorldPosition& modifier,
                                         const Mathematics::WorldPosition& planetCenter)
{
    const Mathematics::Vector3F64 offset = modifier.ExactOffsetFrom(planetCenter);
    const float64 distance = offset.Length();
    if (!(distance > 0.0))
        return;
    Direction = offset / distance;
    TangentX = CBTTerrain::AnyTangent(Direction);
    TangentZ = Mathematics::Vector3F64::Cross(Direction, TangentX);
    CenterDistance = distance;
    Valid = true;
}

} // namespace GameEngine::TerrainECS
