#pragma once

#include "Mathematics/Vector3.h"

#include <cstdint>
#include <vector>

namespace GameEngine::ForestBench
{

/// Meters between two neighboring grid points of a forest.
inline constexpr float kTreeSpacing = 6.0f;

/// One tree of a forest: its place on the ground (meters, y = 0), its turn about +Y in radians, its uniform
/// scale, and a draw in [0, 1) that picks its model.
struct TreePlacement
{
    Mathematics::Vector3 Position;
    float Yaw = 0.0f;
    float Scale = 1.0f;
    float ModelPick = 0.0f;
};

/// The trees of a forest of N trees: a square grid of Side x Side points kTreeSpacing apart, centered
/// on the origin and filled row by row from -Z, each tree moved by up to 1.5 m in X and Z. Every
/// forest of N trees has the same layout, whatever its models.
struct ForestLayout
{
    std::uint32_t Side = 0;
    /// The distance from the origin to the outer grid rows and columns, in meters.
    float HalfExtent = 0.0f;
    std::vector<TreePlacement> Trees;
};

ForestLayout LayoutForest(std::uint32_t treeCount);

} // namespace GameEngine::ForestBench
