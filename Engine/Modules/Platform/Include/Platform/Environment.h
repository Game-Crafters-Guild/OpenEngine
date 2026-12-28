#pragma once

#include "Types/StringUtils.h"

#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine::Platform
{

/// Read a developer switch from the process environment.
///
/// Unset or empty returns `valueWhenUnset`. "0", "false", "off" and "no"
/// (case-insensitive) are off; any other value is on. The web build
/// reaches the same values through the query string
/// (Platform/WebEnvironment.h), so a switch works the same way on both.
inline bool EnvironmentSwitchEnabled(const char* name, bool valueWhenUnset)
{
    const char* value = std::getenv(name);
    if (value == nullptr || value[0] == '\0')
        return valueWhenUnset;
    for (const std::string_view off : {"0", "false", "off", "no"})
    {
        if (EqualsIgnoreCase(value, off))
            return false;
    }
    return true;
}

/// The value of the environment variable `name` (ASCII) as a path; nullopt when it is unset or empty. On Windows it
/// reads the wide environment, so a value with letters outside the code page keeps them.
inline std::optional<std::filesystem::path> EnvironmentPath(const char* name)
{
#if defined(_WIN32)
    const std::wstring wideName(name, name + std::char_traits<char>::length(name));
    const wchar_t* value = ::_wgetenv(wideName.c_str());
    if (value == nullptr || *value == L'\0')
        return std::nullopt;
    return std::filesystem::path(value);
#else
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0')
        return std::nullopt;
    return std::filesystem::path(value);
#endif
}

} // namespace GameEngine::Platform
