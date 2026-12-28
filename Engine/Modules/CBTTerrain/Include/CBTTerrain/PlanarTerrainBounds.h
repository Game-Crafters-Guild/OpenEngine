#pragma once

namespace GameEngine::CBTTerrain
{

/// Planar terrain footprint and height transform read when planning clipmap bakes.
struct PlanarTerrainBounds
{
    double TerrainX = 0.0;
    double TerrainZ = 0.0;
    double BaseY = 0.0;
    float SizeX = 0.0f;
    float SizeZ = 0.0f;
    float CasterSizeX = 0.0f;
    float CasterSizeZ = 0.0f;
    float HeightScale = 0.0f;

    bool IsValid() const { return SizeX > 0.0f && SizeZ > 0.0f && CasterSizeX > 0.0f && CasterSizeZ > 0.0f; }
};

} // namespace GameEngine::CBTTerrain
