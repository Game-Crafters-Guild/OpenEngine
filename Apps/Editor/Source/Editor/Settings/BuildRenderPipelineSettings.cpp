#include "Editor/Settings/BuildRenderPipelineSettings.h"

#include "Editor/Settings/BuildSettingsStore.h"
#include "Editor/Settings/Render/RenderPipelineSettings.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <filesystem>
#include <optional>

namespace GameEngine {
namespace {

using Editor::LoadBuildBoolSetting;
using Editor::LoadBuildStringSetting;
using Editor::SaveBuildBoolSetting;
using Editor::SaveBuildStringSetting;

constexpr const char* kGlobalBuildRenderPipelinePrefKey = "build.globalRenderPipeline";

std::string PlatformUseGlobalRenderPipelinePrefKey(const std::string& platformName)
{
    return "build.platform." + platformName + ".useGlobalRenderPipeline";
}

std::string PlatformRenderPipelinePrefKey(const std::string& platformName)
{
    return "build.platform." + platformName + ".renderPipeline";
}

} // namespace

std::string LoadBuildGlobalRenderPipeline()
{
    return LoadBuildStringSetting(kGlobalBuildRenderPipelinePrefKey);
}

void SaveBuildGlobalRenderPipeline(const std::string& path)
{
    SaveBuildStringSetting(kGlobalBuildRenderPipelinePrefKey, path);
}

bool LoadBuildPlatformUseGlobalRenderPipeline(const std::string& platformName)
{
    return LoadBuildBoolSetting(PlatformUseGlobalRenderPipelinePrefKey(platformName), true);
}

void SaveBuildPlatformUseGlobalRenderPipeline(const std::string& platformName, bool useGlobal)
{
    SaveBuildBoolSetting(PlatformUseGlobalRenderPipelinePrefKey(platformName), useGlobal);
}

std::string LoadBuildPlatformRenderPipeline(const std::string& platformName)
{
    return LoadBuildStringSetting(PlatformRenderPipelinePrefKey(platformName));
}

void SaveBuildPlatformRenderPipeline(const std::string& platformName, const std::string& path)
{
    SaveBuildStringSetting(PlatformRenderPipelinePrefKey(platformName), path);
}

std::string ResolveBuildGlobalRenderPipeline()
{
    const std::string configured = LoadBuildGlobalRenderPipeline();
    if (!configured.empty())
        return configured;

    const auto& workspaceRoot = EngineCore::GetInstance().GetWorkspaceRoot();
    const std::string editorPipeline =
        PathToUtf8(Editor::LoadActiveRenderPipelinePathFromProjectSettings(workspaceRoot));
    if (!editorPipeline.empty())
        return editorPipeline;

    return kDefaultBuildRenderPipelinePath;
}

std::string ResolveBuildRenderPipelineForPlatform(const std::string& platformName)
{
    if (LoadBuildPlatformUseGlobalRenderPipeline(platformName))
        return ResolveBuildGlobalRenderPipeline();

    const std::string platformPipeline = LoadBuildPlatformRenderPipeline(platformName);
    if (!platformPipeline.empty())
        return platformPipeline;

    if (ToLowerAscii(platformName) == "steam")
        return kDefaultBuildRenderPipelinePath;

    return ResolveBuildGlobalRenderPipeline();
}

std::vector<Editor::SettingsFieldDescriptor::DropdownField::Option> CollectBuildRenderPipelineOptions(
    const AssetManager& assetManager, const std::string& selectedPath)
{
    using Option = Editor::SettingsFieldDescriptor::DropdownField::Option;

    const AssetRegistry& registry = assetManager.GetRegistry();

    std::vector<Option> options;
    const auto guids = registry.GetAssetsByType(AssetType::RenderPipeline);
    options.reserve(guids.size() + 2);
    const std::string selectedKey = AssetPathKey(PathFromUtf8IfValid(selectedPath).value_or(std::filesystem::path{}));

    for (const GUID& guid : guids)
    {
        AssetMetadata metadata{};
        if (!registry.TryGetAssetMetadata(guid, metadata))
            continue;
        if (metadata.Type != AssetType::RenderPipeline)
            continue;

        const std::string value = registry.GetPathInSource(metadata.Path);
        if (value.empty())
            continue;

        // The setting can name the file in other letters. Its option has them, so that the dropdown finds it.
        const bool isSelected = AssetPathKey(PathFromUtf8(value)) == selectedKey;
        options.push_back(Option{isSelected ? selectedPath : value, PathToUtf8(metadata.Path.OnDisk().stem())});
    }

    std::sort(options.begin(), options.end(),
              [](const Option& a, const Option& b) { return a.Value < b.Value; });
    options.erase(std::unique(options.begin(), options.end(),
                              [](const Option& a, const Option& b) { return a.Value == b.Value; }),
                  options.end());
    std::sort(options.begin(), options.end(),
              [](const Option& a, const Option& b) { return a.Label < b.Label; });

    // A configured pipeline whose asset is gone stays selectable and is marked,
    // so opening the page cannot silently retarget the build.
    if (!selectedPath.empty())
    {
        const bool found = std::any_of(options.begin(), options.end(),
                                       [&](const Option& option) { return option.Value == selectedPath; });
        if (!found)
        {
            const std::optional<std::filesystem::path> selected = PathFromUtf8IfValid(selectedPath);
            const std::string name = selected ? PathToUtf8(selected->stem()) : selectedPath;
            options.push_back(Option{selectedPath, name + " (missing)"});
        }
    }

    if (options.empty())
        options.push_back(Option{kDefaultBuildRenderPipelinePath, "ForwardPlus"});

    return options;
}

} // namespace GameEngine
