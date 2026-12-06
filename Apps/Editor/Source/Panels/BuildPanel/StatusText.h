#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace GameEngine
{
class AssetRegistry;
struct BuildProgress;
}

namespace GameEngine::Editor
{

// The Build panel's status line after a failed build: the first line of the first error,
// else of the status message. The log keeps every line.
std::string DescribeFailedBuild(const BuildProgress& progress);

// The Build panel's status line after a build that did not fail. The log lists the warnings.
std::string DescribeCompletedBuild(std::size_t warningCount);

// The Build panel's refusal to start a build while the project's startup asset scan runs,
// or empty when no scan runs. A build during the scan can miss assets that are not registered yet.
std::string DescribeStartupScanRefusal(const AssetRegistry& registry);

// The Build panel's refusal of a build with no scene. `sceneList` names the list the platform reads.
// `nestedFix` and `startupScene` are empty when the project's startup scene setting has no defect to name.
std::string DescribeMissingBuildScene(std::string_view sceneList, std::string_view nestedFix,
                                      std::string_view startupScene);

} // namespace GameEngine::Editor
