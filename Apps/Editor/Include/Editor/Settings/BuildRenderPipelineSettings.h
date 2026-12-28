#pragma once

#include "Editor/Settings/EditorSettingsRegistry.h"

#include <string>
#include <vector>

namespace GameEngine {

class AssetManager;

inline constexpr const char* kDefaultBuildRenderPipelinePath = "RenderPipelines/ForwardPlus.rendergraph";

std::string LoadBuildGlobalRenderPipeline();
void SaveBuildGlobalRenderPipeline(const std::string& path);

bool LoadBuildPlatformUseGlobalRenderPipeline(const std::string& platformName);
void SaveBuildPlatformUseGlobalRenderPipeline(const std::string& platformName, bool useGlobal);

std::string LoadBuildPlatformRenderPipeline(const std::string& platformName);
void SaveBuildPlatformRenderPipeline(const std::string& platformName, const std::string& path);

std::string ResolveBuildGlobalRenderPipeline();
std::string ResolveBuildRenderPipelineForPlatform(const std::string& platformName);

/// The entries of a build render pipeline dropdown: one for each render pipeline asset under an asset root of
/// `assetManager`, sorted by label. Each value is the asset's path under its root, and each label is its file stem,
/// both as UTF-8 text like the build settings.
/// When no entry has the value `selectedPath`, an entry "<stem> (missing)" with that value is added, so that the page
/// does not silently change the build's pipeline.
std::vector<Editor::SettingsFieldDescriptor::DropdownField::Option> CollectBuildRenderPipelineOptions(
    const AssetManager& assetManager, const std::string& selectedPath);

} // namespace GameEngine
