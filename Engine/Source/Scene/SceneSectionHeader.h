#pragma once

// The reader of a scene or prefab file's section header ("[type key=value ...]"). Private to the scene
// sources: the scene load and the scene asset parser read a header with this one grammar.

#include "Types/InlineVector.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine::Scene
{

inline bool IsLineSpace(char character)
{
    return character == ' ' || character == '\t' || character == '\r';
}

// The scene text's trim: space, tab and carriage return only. TrimWhitespaceView also trims '\v' and
// '\f', which would change what a scene line reads as.
inline std::string_view TrimLineSpace(std::string_view text)
{
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && IsLineSpace(text[begin]))
        ++begin;
    while (end > begin && IsLineSpace(text[end - 1]))
        --end;
    return text.substr(begin, end - begin);
}

template <TemporaryString Text>
std::string_view TrimLineSpace(Text&& text) = delete;

// A run of blank and ';' comment lines before a section header belongs to that header.
inline bool IsBlankOrCommentLine(std::string_view line)
{
    const std::string_view text = TrimWhitespaceView(line);
    return text.empty() || text.front() == ';';
}

// A trimmed line that is not empty and reads as "[...]".
inline bool IsSectionHeaderLine(std::string_view line)
{
    return line.front() == '[' && line.back() == ']';
}

// True for a type that a load reads or refuses. A load ignores a section of another type, and a save writes it again as
// it is. Both ask this one list, so a new type needs its name here before a load can read it.
inline bool IsKnownSectionType(std::string_view type)
{
    return type == "scene" || type == "prefab" || type == "include" || type == "resource" || type == "embed" ||
           type == "entity" || type == "subscene" || type == "hierarchy_ui" || type == "editor_camera" ||
           type == "blueprint";
}

inline bool IsSectionKeyCharacter(char character)
{
    return IsAsciiAlphanumeric(character) || character == '_' || character == '.';
}

// True for a trimmed line that is not empty and is "[type" or "[type key=..." of a known section type, without a ']' at
// its end. A load refuses a file with such a line. Another text after a '[' is no header: it can be the rest of a text
// value with a line break, or an override of a prefab part whose id begins with '['.
inline bool LacksSectionHeaderEnd(std::string_view line)
{
    if (line.front() != '[' || line.back() == ']')
        return false;
    const std::string_view header = TrimLineSpace(line.substr(1));
    const auto typeEnd = std::ranges::find_if(header, IsLineSpace);
    if (!IsKnownSectionType(ToLowerAscii(std::string_view(header.begin(), typeEnd))))
        return false;
    const std::string_view rest = TrimLineSpace(std::string_view(typeEnd, header.end()));
    const auto keyEnd = std::ranges::find_if_not(rest, IsSectionKeyCharacter);
    return rest.empty() ||
           (keyEnd != rest.begin() && TrimLineSpace(std::string_view(keyEnd, rest.end())).starts_with('='));
}

// One key=value of a section header, as views of the header line. The key is as written; keys compare
// without case. A quoted value is held without its quotes.
struct SectionAttribute
{
    std::string_view key;
    std::string_view value;
};
using SectionAttributes = InlineVector<SectionAttribute, 4>;

// The value of the last attribute named `key`, compared without case: a header that repeats a key keeps the last.
inline std::optional<std::string_view> FindAttribute(const SectionAttributes& attrs, std::string_view key)
{
    for (std::size_t i = attrs.Size(); i-- > 0;)
    {
        if (EqualsIgnoreCase(attrs[i].key, key))
            return attrs[i].value;
    }
    return std::nullopt;
}

// True when the quoted value of a section header or of an asset reference can hold `text`. Such a value has no escape,
// so it ends at the next quotation mark, and its line at a line break. A load refuses an include for the other control
// characters.
inline bool FitsQuotedValue(std::string_view text)
{
    return text.find('"') == std::string_view::npos && !ContainsControlCharacter(text);
}

inline bool ParseSectionHeader(std::string_view line, std::string& outType, SectionAttributes& outAttrs)
{
    std::string_view t = TrimLineSpace(line);
    if (t.size() < 2 || t.front() != '[' || t.back() != ']')
        return false;
    t = TrimLineSpace(t.substr(1, t.size() - 2));
    if (t.empty())
        return false;

    // Split: first token = section type, then key=value tokens separated by spaces.
    // A value is quoted or runs to the next space. A quoted value has no escape: it ends at the next quote.
    size_t i = 0;
    while (i < t.size() && !std::isspace(static_cast<unsigned char>(t[i])))
        ++i;
    outType = ToLowerAscii(t.substr(0, i));

    while (i < t.size())
    {
        while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i])))
            ++i;
        if (i >= t.size())
            break;

        // key
        const size_t keyStart = i;
        while (i < t.size() && IsSectionKeyCharacter(t[i]))
            ++i;
        const std::string_view key = t.substr(keyStart, i - keyStart);
        while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i])))
            ++i;
        if (i >= t.size() || t[i] != '=' || key.empty())
            return false;
        ++i;
        while (i < t.size() && std::isspace(static_cast<unsigned char>(t[i])))
            ++i;
        if (i >= t.size())
            return false;

        // value: quoted string or identifier/number until whitespace
        std::string_view value;
        if (t[i] == '"')
        {
            ++i;
            const size_t valueStart = i;
            while (i < t.size() && t[i] != '"')
                ++i;
            if (i >= t.size())
                return false;
            value = t.substr(valueStart, i - valueStart);
            ++i;
        }
        else
        {
            const size_t valueStart = i;
            while (i < t.size() && !std::isspace(static_cast<unsigned char>(t[i])))
                ++i;
            value = t.substr(valueStart, i - valueStart);
        }

        outAttrs.PushBack({key, value});
    }
    return true;
}

} // namespace GameEngine::Scene
