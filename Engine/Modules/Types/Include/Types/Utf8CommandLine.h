#pragma once

#ifdef _WIN32

#include "Types/PathUtils.h"

#include <string>
#include <vector>

namespace GameEngine
{

/// The command line of wmain or wWinMain as a narrow main's `argc` and `argv` in UTF-8, with a null entry at the end.
/// It never throws: half of a surrogate pair becomes U+FFFD.
class Utf8CommandLine
{
public:
    Utf8CommandLine(int argc, wchar_t** argv)
        : m_Arguments(Utf8Arguments(argc, argv))
    {
        m_Arguments.insert(m_Arguments.begin(), argc > 0 ? PathToNativeUtf8(argv[0]) : std::string());
        m_Values.reserve(m_Arguments.size() + 1);
        for (std::string& argument : m_Arguments)
            m_Values.push_back(argument.data());
        m_Values.push_back(nullptr);
    }

    // Values() points into this object's strings.
    Utf8CommandLine(const Utf8CommandLine&) = delete;
    Utf8CommandLine& operator=(const Utf8CommandLine&) = delete;

    /// The number of entries before the null entry: the `argc` of a narrow main.
    int Count() const { return static_cast<int>(m_Arguments.size()); }

    /// The entries and the null entry after them: the `argv` of a narrow main. Valid while this object lives.
    char** Values() { return m_Values.data(); }

private:
    std::vector<std::string> m_Arguments;
    std::vector<char*> m_Values;
};

} // namespace GameEngine

#endif
