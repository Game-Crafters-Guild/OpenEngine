#include "Lexical.h"

namespace GameEngine::ComponentScanner::Lexical
{

std::string TrimEnd(std::string_view text)
{
    std::size_t end = text.size();
    while (end > 0 && IsWhiteSpace(text[end - 1]))
        --end;
    return std::string(text.substr(0, end));
}

bool ContainsWord(std::string_view text, std::string_view word)
{
    std::size_t pos = text.find(word);
    while (pos != std::string_view::npos)
    {
        const bool boundaryBefore = pos == 0 || !IsIdentifierChar(text[pos - 1]);
        const std::size_t after = pos + word.size();
        const bool boundaryAfter = after >= text.size() || !IsIdentifierChar(text[after]);
        if (boundaryBefore && boundaryAfter)
            return true;
        pos = text.find(word, pos + 1);
    }
    return false;
}

std::vector<std::string> SplitWhitespace(std::string_view text)
{
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < text.size())
    {
        while (i < text.size() && IsWhiteSpace(text[i]))
            ++i;
        const std::size_t start = i;
        while (i < text.size() && !IsWhiteSpace(text[i]))
            ++i;
        if (i > start)
            tokens.emplace_back(text.substr(start, i - start));
    }
    return tokens;
}

std::vector<std::string> TokenizeDeclarator(std::string_view text)
{
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < text.size())
    {
        const char c = text[i];
        if (IsIdentifierStart(c))
        {
            const std::size_t start = i;
            while (i < text.size() && (IsIdentifierChar(text[i]) || text[i] == ':'))
                ++i;
            tokens.emplace_back(text.substr(start, i - start));
            continue;
        }
        if (c == '*' || c == '&')
            tokens.emplace_back(1, c);
        ++i;
    }
    return tokens;
}

std::string FirstToken(std::string_view text)
{
    const std::string_view trimmed = TrimAnyOfView(text, kWhiteSpace);
    if (trimmed.empty() || !IsIdentifierStart(trimmed[0]))
        return "";
    std::size_t end = 1;
    while (end < trimmed.size() && IsIdentifierChar(trimmed[end]))
        ++end;
    return std::string(trimmed.substr(0, end));
}

std::string_view LastScopeSegment(std::string_view text)
{
    const std::size_t scope = text.rfind("::");
    return scope == std::string_view::npos ? text : text.substr(scope + 2);
}

std::vector<std::string_view> ScopeSegments(std::string_view name)
{
    std::vector<std::string_view> segments;
    if (name.starts_with("::"))
        name.remove_prefix(2);
    std::size_t start = 0;
    while (true)
    {
        const std::size_t separator = name.find("::", start);
        segments.push_back(name.substr(start, separator == std::string_view::npos ? std::string_view::npos : separator - start));
        if (separator == std::string_view::npos)
            break;
        start = separator + 2;
    }
    return segments;
}

bool LessIgnoreCase(std::string_view a, std::string_view b)
{
    const std::size_t n = a.size() < b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < n; ++i)
    {
        const unsigned char ca = static_cast<unsigned char>(ToUpper(a[i]));
        const unsigned char cb = static_cast<unsigned char>(ToUpper(b[i]));
        if (ca != cb)
            return ca < cb;
    }
    return a.size() < b.size();
}

} // namespace GameEngine::ComponentScanner::Lexical
