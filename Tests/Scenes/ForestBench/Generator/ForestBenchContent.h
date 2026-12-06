#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine::ForestBench
{

/// One file of the ForestBench project: its path below the project root ('/' separators) and its bytes.
struct GeneratedFile
{
    std::string Path;
    std::vector<std::uint8_t> Bytes;
};

/// Which scenes GenerateForestBench writes. Every set holds the models, textures, materials and prefabs.
enum class SceneSet : std::uint8_t
{
    /// The 1,000, 10,000 and 100,000 tree scenes, the prop scene and the building scene.
    Default,
    /// Only the 400,000 tree scene (forest_one_400000).
    Largest,
};

/// Generates the ForestBench project content: seven tree models, the bark and leaf textures, their
/// materials, a prefab per model, the prop and building models with their three materials, and the
/// scenes of `scenes`. The bytes depend only on the generator's code, the same on every platform.
std::vector<GeneratedFile> GenerateForestBench(SceneSet scenes);

/// Writes `files` below `projectRoot`, creating folders and replacing files.
/// @return False with `outError` set when a folder or a file cannot be written.
bool WriteGeneratedFiles(const std::filesystem::path& projectRoot, const std::vector<GeneratedFile>& files,
                         std::string& outError);

} // namespace GameEngine::ForestBench
