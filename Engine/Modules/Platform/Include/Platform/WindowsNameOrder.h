#pragma once

#if defined(_WIN32)

#include <compare>
#include <string_view>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace GameEngine::Platform
{

/// The order in which Windows has two names, of files or of environment variables. Two spellings of one name are equal:
/// Windows pairs capital and small letters by its own table, so "É" is "é", but "ß" is not "ss". Header-only, so that a
/// module below Platform can call it.
inline std::weak_ordering CompareWindowsNames(std::wstring_view left, std::wstring_view right)
{
    if (left.empty() || right.empty())
        return left.size() <=> right.size();
    return ::CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                  static_cast<int>(right.size()), TRUE) <=> CSTR_EQUAL;
}

/// Two spellings of one name, as in CompareWindowsNames.
inline bool IsSameWindowsName(std::wstring_view left, std::wstring_view right)
{
    return CompareWindowsNames(left, right) == 0;
}

} // namespace GameEngine::Platform

#endif // _WIN32
