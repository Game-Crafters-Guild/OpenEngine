#pragma once

#include "ForestBenchContent.h"

#include <cstdint>
#include <string_view>
#include <vector>

namespace GameEngine::ForestBench
{

/// The building scene's half extent, in meters: its ground reaches 200 m past it, and every pose of its
/// Poses.json layout, whose "halfExtent" equals it, stands inside it.
inline constexpr float kBuildingSceneHalfExtent = 150.0f;

/// The tree prefab whose saplings the prop scene places, and the seed of that tree's model.
struct SaplingSource
{
    std::string_view PrefabPath;
    std::uint64_t TreeSeed = 0;
};

/// Appends the prop and building models with their materials and, for SceneSet::Default, the prop scene
/// and the building scene.
void AppendPropContent(std::vector<GeneratedFile>& files, SceneSet scenes, const SaplingSource& sapling);

} // namespace GameEngine::ForestBench
