#pragma once

#include "BenchMesh.h"

#include <cstdint>

namespace GameEngine::ForestBench
{

/// The number of detail levels a tree has: level 0 is full detail, levels 1 to 3 are the authored
/// coarser levels that a model writes as `Bark_LOD<N>` and `Leaves_LOD<N>`.
inline constexpr std::uint32_t kTreeLevelCount = 4;

/// One detail level of a tree: the trunk and branches, and the leaf cards along the outer branches.
struct TreeLevel
{
    BenchMesh Bark;
    BenchMesh Leaves;
};

/// Builds level `level` (0 to kTreeLevelCount - 1) of the tree with seed `seed`. All levels of one
/// seed share one trunk and branch layout. Level 0 has 3,144 bark and 15,600 leaf triangles.
TreeLevel BuildTreeLevel(std::uint64_t seed, std::uint32_t level);

} // namespace GameEngine::ForestBench
