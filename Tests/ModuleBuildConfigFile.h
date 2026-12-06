#pragma once
// Reads the key=value file that CMake writes beside a module build-load test (c10_config.txt,
// editorsdk_config.txt): the engine interface that the test's module builds against.

#include "Types/FlatMap.h"
#include "Types/StringUtils.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::TestUtils
{

using ModuleBuildConfigValues = FlatMap<std::string, std::string>;

/// The key=value lines of `path`, split at the first '='; a line with no '=' is skipped. Sets
/// `outError` when the file does not open.
inline ModuleBuildConfigValues ReadModuleBuildConfigFile(const std::filesystem::path& path, std::string& outError)
{
    ModuleBuildConfigValues values;
    std::ifstream in(path);
    if (!in)
    {
        outError = "cannot open config file " + path.string();
        return values;
    }
    std::string line;
    while (std::getline(in, line))
    {
        const std::size_t equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        values.InsertOrAssign(line.substr(0, equals), line.substr(equals + 1));
    }
    return values;
}

/// The value of `key`, or empty text when the file has no such key.
inline std::string ModuleBuildConfigValue(const ModuleBuildConfigValues& values, const char* key)
{
    const std::string* value = values.Find(key);
    return value ? *value : std::string();
}

/// The non-empty fields of the ';' list under `key` (a CMake list); none when the key is absent.
inline std::vector<std::string> ModuleBuildConfigList(const ModuleBuildConfigValues& values, const char* key)
{
    std::vector<std::string> fields;
    const std::string* value = values.Find(key);
    if (!value)
        return fields;
    for (const std::string_view field : Split(*value, ';'))
        if (!field.empty())
            fields.emplace_back(field);
    return fields;
}

} // namespace GameEngine::TestUtils
