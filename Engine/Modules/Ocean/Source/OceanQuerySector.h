#pragma once

#include "Ocean/OceanQuery.h"

#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"

namespace GameEngine::Ocean
{

/// A query point split for the samplers: the origin of its own sector on X and Z, in meters, and the point
/// relative to that origin in 32 bits. Within 512 m of the world origin the sector origin is 0 and the
/// relative point is the 32-bit world point.
struct OceanQuerySectorPoint
{
    float64 SectorOriginX = 0.0;
    float64 SectorOriginZ = 0.0;
    float32 LocalX = 0.0f;
    float32 LocalZ = 0.0f;
};

/// Splits the X and Z of a query point with WorldPosition::ToSector. The query reads no Y, so the split
/// takes Y as 0: a Y out of the sector range does not stop the query.
inline OceanQuerySectorPoint SplitOceanQueryPoint(const Mathematics::WorldPosition& point)
{
    Mathematics::Vector3Int sector;
    Mathematics::Vector3 local;
    Mathematics::WorldPosition{point.X, 0.0, point.Z}.ToSector(sector, local);
    return OceanQuerySectorPoint{static_cast<float64>(sector.x) * Mathematics::kWorldSectorSize,
                                 static_cast<float64>(sector.z) * Mathematics::kWorldSectorSize, local.x, local.z};
}

/// The world point of (relativeX, y, relativeZ), whose X and Z are relative to the sector of `point`.
/// Exact: a sector origin plus a 32-bit value is a double sum that does not round.
inline Mathematics::WorldPosition ComposeOceanQueryPosition(const OceanQuerySectorPoint& point, float32 relativeX,
                                                            float32 y, float32 relativeZ)
{
    return Mathematics::WorldPosition{point.SectorOriginX + relativeX, y, point.SectorOriginZ + relativeZ};
}

/// A valid sample at `height` over the query point, with the given normal and no horizontal displacement.
inline OceanSurfaceSample MakeOceanSurfaceSample(const OceanParamsGPU& params, const OceanQuerySectorPoint& point,
                                                 float32 height, float32 normalX, float32 normalY, float32 normalZ,
                                                 OceanQuerySource source)
{
    OceanSurfaceSample sample;
    sample.Valid = true;
    sample.Source = source;
    sample.PositionWS = ComposeOceanQueryPosition(point, point.LocalX, height, point.LocalZ);
    sample.NormalWS[0] = normalX;
    sample.NormalWS[1] = normalY;
    sample.NormalWS[2] = normalZ;
    sample.DisplacementWS[1] = height - params.SeaLevel;
    sample.Height = height;
    sample.SeaLevel = params.SeaLevel;
    return sample;
}

} // namespace GameEngine::Ocean
