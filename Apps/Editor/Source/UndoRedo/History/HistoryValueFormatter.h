#pragma once

#include "ECS/Component/ComponentFieldRegistry.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Editor
{
// Formats captured values without reading or modifying the live document.
class HistoryValueFormatter
{
public:
    /// One line per changed field: "Position: (0, 3, 0) -> (7, 3, 0)".
    static std::string DescribeComponent(ECS::ComponentTypeId typeId, std::span<const std::uint8_t> before,
                                         std::span<const std::uint8_t> after);
    static std::string DescribeMaterial(std::span<const std::uint8_t> before, std::span<const std::uint8_t> after,
                                        const std::filesystem::path& path);
    /// The labels of the fields that DescribeComponent and DescribeMaterial list, in the same order.
    static std::vector<std::string> ChangedComponentFields(ECS::ComponentTypeId typeId,
                                                           std::span<const std::uint8_t> before,
                                                           std::span<const std::uint8_t> after);
    static std::vector<std::string> ChangedMaterialFields(std::span<const std::uint8_t> before,
                                                          std::span<const std::uint8_t> after,
                                                          const std::filesystem::path& path);
    /// A history row's title: "Sun: Position, Scale". Either part may be empty.
    static std::string Title(std::string_view subject, std::span<const std::string> fields);
    /// The objects a step names: "Rock_03", or "Rock_03 and 2 more"; empty for none.
    static std::string ObjectList(std::span<const std::string> names);
    /// The files a step names, as UTF-8: "Rock.material", or "Rock.material and 2 more"; empty for none.
    static std::string FileNames(std::span<const std::filesystem::path> paths);
};
} // namespace GameEngine::Editor
