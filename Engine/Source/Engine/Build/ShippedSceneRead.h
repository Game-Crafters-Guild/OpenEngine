#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine
{
class AssetManager;
struct AssetManifest;

/// The export errors of the scenes of `manifest`. The game cannot load a scene that does not parse, or that has an
/// include that does not read. It loads a scene without the objects of a subscene, or without the parts of a prefab
/// instance, whose file does not read or is not in `manifest`: an error too, but a line in `outWarnings` for a subscene
/// that is switched off. Reads each scene as the game does, with no world. Call it with the complete manifest.
std::vector<std::string> DescribeScenesThatDoNotLoad(AssetManager& assets, const AssetManifest& manifest,
                                                     const std::filesystem::path& projectAssetRoot,
                                                     std::vector<std::string>& outWarnings);
} // namespace GameEngine
