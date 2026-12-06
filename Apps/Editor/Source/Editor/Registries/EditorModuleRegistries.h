#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace GameEngine::Editor
{

/// Coordinates module-lifecycle fan-out across every EditorSDK registry. Main thread only.
class EditorModuleRegistries
{
  public:
    /// Drops every entry stamped with `{moduleId, generation}` across all EditorSDK registries
    /// before a refused module image is unmapped. Returns the total count purged.
    static std::size_t PurgeModuleRegistrations(std::string_view moduleId, std::uint64_t generation);

    /// Returns a comma-separated description of every EditorSDK registration attributed to
    /// `moduleId`, or a fallback note when none is stamped.
    static std::string DescribeModulePins(std::string_view moduleId);
};

} // namespace GameEngine::Editor
