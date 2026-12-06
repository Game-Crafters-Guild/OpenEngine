#pragma once

#include "BenchMesh.h"

#include <cstdint>

namespace GameEngine::ForestBench
{

/// A crate: a 0.5 m box standing on y = 0.
BenchMesh MakeCrateMesh();

/// A pole: a tube 2.5 m tall and 0.12 m across, standing on y = 0.
BenchMesh MakePoleMesh();

/// A lamp: a 0.3 m box standing on y = 0, drawn with the emissive lamp material.
BenchMesh MakeLampMesh();

/// The authored levels of the building, LOD0 included.
inline constexpr std::uint32_t kBuildingLevelCount = 4;

/// Level `level` of the building: a 12 m x 15 m x 12 m block with two ledges that shade the wall below
/// them, a row of thin fins along every roof edge and a lattice mast 8 m tall on the roof. Each coarser
/// level keeps the block and the ledges and drops fine detail: half the fins and braces at level 1,
/// a quarter of the fins and no braces at level 2, no fins and no mast at level 3.
BenchMesh MakeBuildingLevel(std::uint32_t level);

} // namespace GameEngine::ForestBench
