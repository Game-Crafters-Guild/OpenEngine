#pragma once

// The reader of a scene or prefab file's section header ("[type key=value ...]"). Private to the scene
// sources: the scene load and the scene asset parser read a header with this one grammar.

#include "Types/InlineVector.h"
#include "Types/StringUtils.h"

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
        while (i < t.size() && (std::isalnum(static_cast<unsigned char>(t[i])) || t[i] == '_' || t[i] == '.'))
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
