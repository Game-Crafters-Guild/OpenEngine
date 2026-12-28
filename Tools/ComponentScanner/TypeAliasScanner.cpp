#include "TypeAliasScanner.h"

#include "Lexical.h"

#include <utility>

namespace GameEngine::ComponentScanner::TypeAliasScanner
{
namespace
{

using namespace Lexical;

constexpr std::size_t kNoMatch = std::string_view::npos;
constexpr std::string_view kUsing = "using";
constexpr std::string_view kTypedef = "typedef";

std::size_t SkipWhitespace(std::string_view src, std::size_t pos)
{
    while (pos < src.size() && IsWhiteSpace(src[pos]))
        ++pos;
    return pos;
}

// "using Name = Target;" at `pos`; Target runs to the ';' and holds no ';', '{' or '}'.
// Returns the index just past the ';' or npos.
std::size_t MatchAlias(std::string_view src, std::size_t pos, TypeAlias& outAlias)
{
    if (pos > 0 && IsIdentifierChar(src[pos - 1]))
        return kNoMatch;
    if (src.substr(pos, kUsing.size()) != kUsing)
        return kNoMatch;
    std::size_t i = pos + kUsing.size();
    if (i >= src.size() || !IsWhiteSpace(src[i]))
        return kNoMatch;
    i = SkipWhitespace(src, i);
    if (i >= src.size() || !IsIdentifierStart(src[i]))
        return kNoMatch;
    const std::size_t nameStart = i;
    while (i < src.size() && IsIdentifierChar(src[i]))
        ++i;
    const std::string_view name = src.substr(nameStart, i - nameStart);
    i = SkipWhitespace(src, i);
    if (i >= src.size() || src[i] != '=')
        return kNoMatch;
    const std::size_t afterEquals = i + 1;
    i = SkipWhitespace(src, afterEquals);
    const std::size_t targetStart = i;
    while (i < src.size() && src[i] != ';' && src[i] != '{' && src[i] != '}')
        ++i;
    // At least one character between '=' and ';', whitespace included.
    if (i == afterEquals || i >= src.size() || src[i] != ';')
        return kNoMatch;
    outAlias.Name.assign(name);
    outAlias.Target = std::string(TrimAnyOfView(src.substr(targetStart, i - targetStart), kWhiteSpace));
    outAlias.Offset = pos;
    return i + 1;
}

// "typedef Target Name;" at `pos`. A function pointer and an array give no alias.
// Returns the index just past the ';' or npos.
std::size_t MatchTypedef(std::string_view src, std::size_t pos, TypeAlias& outAlias)
{
    const std::size_t begin = pos + kTypedef.size();
    const std::size_t end = src.find_first_of(";{}", begin);
    if (FindWord(src, kTypedef, pos) != pos || end == kNoMatch || src[end] != ';')
        return kNoMatch;
    const std::string_view text = TrimAnyOfView(src.substr(begin, end - begin), kWhiteSpace);
    std::size_t nameStart = text.size();
    while (nameStart > 0 && IsIdentifierChar(text[nameStart - 1]))
        --nameStart;
    if (nameStart == text.size())
        return kNoMatch;
    outAlias.Name.assign(text.substr(nameStart));
    outAlias.Target.assign(TrimAnyOfView(text.substr(0, nameStart), kWhiteSpace));
    outAlias.Offset = pos;
    return end + 1;
}

void AddAliases(std::string_view src, std::string_view keyword,
                std::size_t (*match)(std::string_view, std::size_t, TypeAlias&), std::vector<TypeAlias>& aliases)
{
    LineCounter lines(src);
    std::size_t pos = src.find(keyword);
    while (pos != kNoMatch)
    {
        TypeAlias alias;
        const std::size_t end = match(src, pos, alias);
        if (end == kNoMatch)
        {
            pos = src.find(keyword, pos + 1);
            continue;
        }
        alias.Line = lines.LineAt(pos);
        aliases.push_back(std::move(alias));
        pos = src.find(keyword, end);
    }
}

} // namespace

std::vector<TypeAlias> Scan(std::string_view strippedSource)
{
    std::vector<TypeAlias> aliases;
    AddAliases(strippedSource, kUsing, MatchAlias, aliases);
    AddAliases(strippedSource, kTypedef, MatchTypedef, aliases);
    return aliases;
}

} // namespace GameEngine::ComponentScanner::TypeAliasScanner
