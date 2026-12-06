#include "ForestLayout.h"

#include "ForestRandom.h"

#include <numbers>

namespace GameEngine::ForestBench
{
namespace
{

constexpr std::uint64_t kLayoutSeed = 6;
constexpr float kJitter = 1.5f;

// The smallest grid side whose square holds `treeCount` points.
std::uint32_t GridSide(std::uint32_t treeCount)
{
    std::uint32_t side = 0;
    while (static_cast<std::uint64_t>(side) * side < treeCount)
        ++side;
    return side;
}

} // namespace

ForestLayout LayoutForest(std::uint32_t treeCount)
{
    constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
    ForestLayout layout;
    layout.Side = GridSide(treeCount);
    layout.HalfExtent = static_cast<float>(layout.Side - 1) * kTreeSpacing * 0.5f;
    layout.Trees.reserve(treeCount);
    // One stream per tree: tree i keeps its draws whatever the other trees draw.
    for (std::uint32_t tree = 0; tree < treeCount; ++tree)
    {
        ForestRandom random(kLayoutSeed, tree);
        const float column = static_cast<float>(tree % layout.Side);
        const float row = static_cast<float>(tree / layout.Side);
        TreePlacement placement;
        const float x = column * kTreeSpacing - layout.HalfExtent + random.Range(-kJitter, kJitter);
        const float z = row * kTreeSpacing - layout.HalfExtent + random.Range(-kJitter, kJitter);
        placement.Position = Mathematics::Vector3(x, 0.0f, z);
        placement.Yaw = random.Range(0.0f, kTwoPi);
        placement.Scale = random.Range(0.85f, 1.15f);
        placement.ModelPick = random.Next();
        layout.Trees.push_back(placement);
    }
    return layout;
}

} // namespace GameEngine::ForestBench
