#pragma once

#include "Types/StringUtils.h"

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine {

// Single-quote a string for safe interpolation into a POSIX /bin/sh command line.
// Everything inside single quotes is literal (no $, backtick, or backslash expansion),
// and an embedded single quote is emitted as the standard '\'' escape. Use this for
// EVERY path/value interpolated into a shell-out (iconutil, sips, codesign,
// install_name_tool, ditto, PlistBuddy, …) — double quotes are NOT safe because sh
// still expands $(...), backticks, and \ inside them, which turns an attacker- or
// typo-influenced build path into arbitrary command execution.
inline std::string ShellQuote(const std::string& s)
{
    std::string out = "'";
    for (char c : s)
    {
        if (c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += "'";
    return out;
}

inline std::string ShellQuote(const std::filesystem::path& p)
{
    return ShellQuote(p.string());
}

// A tool's command for a log line, for reading only (it starts nothing): the words with a space between them, and a
// word with a space or a double quote shown in double quotes, with each double quote in it as \".
inline std::string CommandForLog(const std::string& executable, const std::vector<std::string>& arguments)
{
    std::vector<std::string> words;
    words.reserve(arguments.size() + 1);
    for (std::size_t index = 0; index <= arguments.size(); ++index)
    {
        const std::string& word = index == 0 ? executable : arguments[index - 1];
        if (word.find_first_of(" \"") == std::string::npos)
            words.push_back(word);
        else
            words.push_back('"' + ReplaceAll(word, "\"", "\\\"") + '"');
    }
    return Join(words, " ");
}

} // namespace GameEngine
