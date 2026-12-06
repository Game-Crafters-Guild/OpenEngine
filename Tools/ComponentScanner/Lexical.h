#pragma once

#include "Types/StringUtils.h"

#include <string>
#include <string_view>
#include <vector>

// Byte-level lexical helpers shared by the scanner's passes. The scanner works on the
// header bytes as read (UTF-8); every classification below is ASCII, which is what the
// identifiers, keywords and marker payloads it inspects are made of.
namespace GameEngine::ComponentScanner::Lexical
{

// The C++ white space: space, tab, line feed, carriage return, vertical tab and form feed. Each byte is compared by
// value, so the locale does not change what the scanner reads.
inline constexpr std::string_view kWhiteSpace = " \t\n\r\v\f";

inline bool IsWhiteSpace(char c)
{
    return kWhiteSpace.find(c) != std::string_view::npos;
}

inline bool IsUpper(char c)
{
    return c >= 'A' && c <= 'Z';
}

inline char ToLower(char c)
{
    return IsUpper(c) ? static_cast<char>(c - 'A' + 'a') : c;
}

inline char ToUpper(char c)
{
    return (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
}

// [A-Za-z_]
inline bool IsIdentifierStart(char c)
{
    return IsAsciiLetter(c) || c == '_';
}

// [A-Za-z0-9_]
inline bool IsIdentifierChar(char c)
{
    return IsIdentifierStart(c) || IsAsciiDigit(c);
}

std::string TrimEnd(std::string_view text);

// True when `word` occurs in `text` delimited by non-identifier characters on both sides
// (the \bword\b test).
bool ContainsWord(std::string_view text, std::string_view word);

// Whitespace-separated tokens, empty entries dropped.
std::vector<std::string> SplitWhitespace(std::string_view text);

// Identifiers with optional :: qualification, plus standalone '*' and '&' tokens; every
// other character is skipped ([A-Za-z_][A-Za-z0-9_:]*|\*|&).
std::vector<std::string> TokenizeDeclarator(std::string_view text);

// ^[A-Za-z_][A-Za-z0-9_]* of the text after leading whitespace, or "".
std::string FirstToken(std::string_view text);

// "A::B::C" -> "C"; a text without "::" is returned as is.
std::string_view LastScopeSegment(std::string_view text);

// "::A::B::C" and "A::B::C" -> {"A", "B", "C"}; every "::" after a leading one splits, so "" -> {""},
// "A::" -> {"A", ""} and "A::::B" -> {"A", "", "B"}. Each segment views `name`.
std::vector<std::string_view> ScopeSegments(std::string_view name);

template <TemporaryString Text>
std::vector<std::string_view> ScopeSegments(Text&& name) = delete;

// Ordinal comparison that folds ASCII letters to upper case first ('_' sorts after 'Z',
// before 'a' folds away): the order the header list is scanned in.
bool LessIgnoreCase(std::string_view a, std::string_view b);

} // namespace GameEngine::ComponentScanner::Lexical
