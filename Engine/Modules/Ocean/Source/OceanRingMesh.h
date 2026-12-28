#pragma once

#include "Mathematics/Vector4.h"
#include "Ocean/OceanTypes.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::Rendering { struct CameraData; }

namespace GameEngine::Ocean
{

/// CPU geometry of the camera-following ocean ring mesh: one dense 4 x 4 tile
/// square (LOD 0) and seven 12-tile rings, each twice the size of the last.
struct OceanRingMesh
{
    /// One per vertex: xy = ring-local X and Z in root-tile units, z = LOD index,
    /// w = footprint multiplier (larger on the outer horizon skirt).
    std::vector<Mathematics::Vector4> Vertices;
    std::vector<uint32> Indices;
    OceanRingIndexCounts IndexCounts{};
};

/// Builds the ring mesh with `cellsPerTile` cells per tile side (even, see
/// ResolveOceanRingCellsPerTile). The vertex stage places it (ocean_ring_layout.glsl).
OceanRingMesh BuildOceanRingMesh(uint32 cellsPerTile);

/// Shorten the single indexed draw only when every omitted ring lies outside the view.
uint32 OceanRingIndexCount(const OceanRingIndexCounts& counts, const OceanParamsGPU& params,
                           const Rendering::CameraData& camera);

/// The ring snap period for an eye `eyeHeightAboveSea` meters above the sea: the outermost ring's coarse cell
/// one octave above the eye's, in the 32-bit math of ocean_ring_layout.glsl. Every snap and morph width of the
/// eye's octave and its neighbors divides it, so a CPU and a GPU octave that differ by one share it.
float32 OceanRingSnapPeriod(float32 patchExtent, float32 cellsPerTile, float32 eyeHeightAboveSea);

} // namespace GameEngine::Ocean
