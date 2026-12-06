#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::TestLog
{

// Extract the temporary sibling file name from each failed FileSystem::PublishFile warning line.
inline std::vector<std::string> ExtractFailedPublishTemporaryNames(const std::vector<std::string>& warnings)
{
    constexpr std::string_view kPrefix = "FileSystem: could not publish '";
    constexpr std::string_view kSeparator = "' as '";
    std::vector<std::string> names;
    for (const std::string& line : warnings)
    {
        const std::size_t prefixPosition = line.find(kPrefix);
        if (prefixPosition == std::string::npos)
            continue;
        const std::size_t start = prefixPosition + kPrefix.size();
        const std::size_t end = line.find(kSeparator, start);
        if (end == std::string::npos)
            continue;
        const std::filesystem::path temporaryPath(line.substr(start, end - start));
        names.push_back(temporaryPath.filename().string());
    }
    return names;
}

} // namespace GameEngine::TestLog
