#include "Panels/BuildPanel/StatusText.h"

#include "Assets/AssetRegistry.h"
#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/GameConfig.h"
#include "Projects/ProjectStartupScene.h"
#include "Types/StringUtils.h"

#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{

std::string DescribeFailedBuild(const BuildProgress& progress)
{
    // Some failed steps push no error line; their status message names the step.
    const std::string_view text = progress.errors.empty() ? std::string_view(progress.statusMessage)
                                                          : std::string_view(progress.errors.front());
    const std::vector<std::string_view> lines = Split(text, '\n');
    if (lines.empty() || lines.front().empty())
        return "Build failed. Check log for details.";
    return "Build failed: " + std::string(lines.front());
}

std::string DescribeCompletedBuild(std::size_t warningCount)
{
    if (warningCount == 0)
        return "Build complete!";
    return "Build complete with " + FormatCount(warningCount, "warning", "warnings") + ". The log lists them.";
}

std::string DescribeStartupScanRefusal(const AssetRegistry& registry)
{
    if (!registry.IsStartupScanRunning(kAssetSourceAliasProject))
        return {};
    return "The project's asset scan is still running, so the build may miss assets. Wait for the scan to end, "
           "then build again.";
}

std::string DescribeMissingBuildScene(std::string_view sceneList, std::string_view nestedFix,
                                      std::string_view startupScene)
{
    std::string message = "No scene to build. In Settings > Build, drop a scene on " + std::string(sceneList) + ".";
    if (!nestedFix.empty())
        return message + " " + std::string(nestedFix) + ".";
    if (!startupScene.empty())
        message += " The project's startup scene '" + std::string(startupScene) +
                   "' is not a scene file in the Assets folder: correct " + kProjectStartupSceneKey +
                   " in .Editor/ProjectSettings.json.";
    return message;
}

} // namespace GameEngine::Editor
