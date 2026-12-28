#pragma once

// Rasters of a mesh and of its levels from fixed directions, for the LOD generator (MeshLODGenerator.cpp): the coverage
// of a level, and the widest patch of LOD0's visible surface that a level does not draw.

#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <array>
#include <cstddef>
#include <span>

namespace GameEngine {

struct Vertex;

// The cells on each side of a view.
inline constexpr int32 kLevelViewCells = 256;
// The three axes, the six face diagonals and the four upper cube diagonals.
inline constexpr size_t kLevelViewAxisCount = 13;

// The square that every view frames: LOD0's bounding sphere.
struct LevelViewFrame {
    Mathematics::Vector3 Center;
    float CellsPerUnit = 1.0f;
};

// The frame of a mesh whose box has the corners `low` and `high`.
LevelViewFrame MakeLevelViewFrame(const Mathematics::Vector3& low, const Mathematics::Vector3& high);

// The covered cells of the view along each axis.
using LevelCoverage = std::array<uint32, kLevelViewAxisCount>;

// The cells whose centers a level covers. Both sides of a triangle cover.
LevelCoverage RasterizeCoverage(std::span<const Vertex> vertices, std::span<const uint32> indices,
                                const LevelViewFrame& frame);

// The cells a level covers in all views per cell LOD0 covers in them: 1 when the level covers as much as LOD0 does. A
// view sees a mesh in proportion to its projected area, so a view in which a flat mesh is edge-on adds nothing.
float CoverageRatio(const LevelCoverage& level, const LevelCoverage& lod0);

// A level that MeasureMissingPatches compares with LOD0.
struct LevelSurface {
    std::span<const Vertex> Vertices;
    std::span<const uint32> Indices;
    // The welded part of LOD0 that each vertex belongs to; empty when the level does not know its parts.
    std::span<const uint32> PartOfVertex;
};

// For each level, the width in mesh units of the widest square patch of LOD0's visible surface, seen along each axis
// from both sides, that the level does not draw. A cell of a square of width w is gone when the level draws nothing in
// it, or draws w or more behind LOD0. The square is missing in one of two cases:
// - A quarter of its cells are gone, its middle cell is one of them, and the level draws nothing in the others: a piece
//   w long and at least w / 4 wide. A hole among leaves or between two rests of a strap counts its own size.
// - LOD0 draws one part in all of its cells, and the level draws that part in none of them.
// A surface that moves sideways by d misses a patch of width 2d along its edge.
Vector<float> MeasureMissingPatches(const LevelSurface& lod0, std::span<const LevelSurface> levels,
                                    const LevelViewFrame& frame);

} // namespace GameEngine
