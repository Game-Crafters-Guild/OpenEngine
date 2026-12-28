#pragma once

// The reading of C++ sources that the tests of a rule over the source tree share.

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace GameEngine::EditorTesting
{

/// Empty for a file that cannot be read.
inline std::string ReadSourceFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

/// Blanks the comments and the contents of the literals, so a name in prose or in a string is no code. Each offset
/// stays. A literal ends at the end of its line, so the lines of a raw string read as code.
inline std::string StripCommentsAndLiterals(const std::string& src)
{
    std::string out = src;
    enum class Scan
    {
        Code,
        LineComment,
        BlockComment,
        String,
        Char
    };
    Scan scan = Scan::Code;
    for (size_t i = 0; i < out.size(); ++i)
    {
        const char c = out[i];
        const char next = (i + 1 < out.size()) ? out[i + 1] : '\0';
        switch (scan)
        {
        case Scan::Code:
            if (c == '/' && next == '/')
            {
                scan = Scan::LineComment;
                out[i] = out[i + 1] = ' ';
                ++i;
            }
            else if (c == '/' && next == '*')
            {
                scan = Scan::BlockComment;
                out[i] = out[i + 1] = ' ';
                ++i;
            }
            else if (c == '"')
                scan = Scan::String;
            else if (c == '\'' && (i == 0 || !std::isxdigit(static_cast<unsigned char>(out[i - 1])))) // no 1'000
                scan = Scan::Char;
            break;
        case Scan::LineComment:
            if (c == '\n')
                scan = Scan::Code;
            else
                out[i] = ' ';
            break;
        case Scan::BlockComment:
            if (c == '*' && next == '/')
            {
                scan = Scan::Code;
                out[i] = out[i + 1] = ' ';
                ++i;
            }
            else if (c != '\n')
                out[i] = ' ';
            break;
        case Scan::String:
            if (c == '\\')
            {
                out[i] = ' ';
                if (i + 1 < out.size() && out[i + 1] != '\n')
                    out[i + 1] = ' ';
                ++i;
            }
            else if (c == '"' || c == '\n')
                scan = Scan::Code;
            else
                out[i] = ' ';
            break;
        case Scan::Char:
            if (c == '\\')
            {
                out[i] = ' ';
                if (i + 1 < out.size() && out[i + 1] != '\n')
                    out[i + 1] = ' ';
                ++i;
            }
            else if (c == '\'' || c == '\n')
                scan = Scan::Code;
            else
                out[i] = ' ';
            break;
        }
    }
    return out;
}

/// The line of `offset`, from 1.
inline size_t LineOfOffset(const std::string& src, size_t offset)
{
    size_t line = 1;
    for (size_t i = 0; i < offset && i < src.size(); ++i)
        if (src[i] == '\n')
            ++line;
    return line;
}

inline bool IsIdentifierCharacter(char c)
{
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

} // namespace GameEngine::EditorTesting
