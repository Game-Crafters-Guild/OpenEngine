#pragma once

// Portable environment-variable control for tests.
//
// An empty value means "remove the variable". That matches _putenv_s, where
// passing "" deletes the entry; setenv(name, "", 1) would instead leave the
// variable defined but empty, which any getenv-presence check reads as set.

#include "Types/PathUtils.h"

#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string_view>

namespace GameEngine::Testing
{
inline void SetEnvVar(const char* name, const char* value)
{
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    if (value && *value)
    {
        setenv(name, value, 1);
    }
    else
    {
        unsetenv(name);
    }
#endif
}

/// Sets an environment variable for the enclosing scope. On every exit path it restores the
/// former value, or removes the variable when it had none. `name` and `value` are UTF-8. On
/// Windows the guard uses the wide calls, so a value outside the active code page stays
/// unchanged. An empty value removes the variable, as SetEnvVar does.
class ScopedEnvVar
{
  public:
    ScopedEnvVar(std::string_view name, std::string_view value)
        : m_Name(PathFromUtf8(name).native())
        , m_Previous(Read(m_Name))
    {
        Write(m_Name, PathFromUtf8(value).native());
    }

    ~ScopedEnvVar() { Write(m_Name, m_Previous.value_or(NativeText{})); }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

  private:
    // UTF-16 on Windows and UTF-8 elsewhere, which are the encodings of the calls below.
    using NativeText = std::filesystem::path::string_type;

    static std::optional<NativeText> Read(const NativeText& name)
    {
#if defined(_WIN32)
        const wchar_t* value = _wgetenv(name.c_str());
#else
        const char* value = std::getenv(name.c_str());
#endif
        if (!value)
            return std::nullopt;
        return NativeText(value);
    }

    static void Write(const NativeText& name, const NativeText& value)
    {
#if defined(_WIN32)
        _wputenv_s(name.c_str(), value.c_str());
#else
        if (value.empty())
            unsetenv(name.c_str());
        else
            setenv(name.c_str(), value.c_str(), 1);
#endif
    }

    NativeText m_Name;
    std::optional<NativeText> m_Previous;
};
} // namespace GameEngine::Testing
