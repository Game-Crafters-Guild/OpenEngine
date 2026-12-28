#include "VersionControl/SceneDiff/SceneSections.h"

#include "Types/Fnv1a.h"
#include "Types/StringHash.h"
#include "Types/StringUtils.h"

#include <cctype>

namespace GameEngine::Editor
{
namespace
{
constexpr std::string_view kSceneHeaderType = "scene";
constexpr std::string_view kHeaderWordEnds = " \t]";

std::string_view TakeLine(std::string_view& text)
{
    const size_t end = text.find('\n');
    const std::string_view line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    return line;
}

std::string_view WithoutCarriageReturn(std::string_view line)
{
    if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);
    return line;
}

// `text` up to the first of `ends`, or all of it when it has none of them.
std::string_view TextBefore(std::string_view text, std::string_view ends)
{
    const size_t end = text.find_first_of(ends);
    return text.substr(0, end);
}

// The value of `name`=value or `name`="value" in a header line; empty when the header has no such attribute.
// `nameAndEquals` holds the '=' too. The match starts at a word, so that "id=" is not found in "guid=".
std::string_view Attribute(std::string_view header, std::string_view nameAndEquals)
{
    for (size_t at = header.find(nameAndEquals); at != std::string_view::npos;
         at = header.find(nameAndEquals, at + nameAndEquals.size()))
    {
        const bool startsWord =
            at == 0 || std::isspace(static_cast<unsigned char>(header[at - 1])) || header[at - 1] == '[';
        if (!startsWord)
            continue;
        const std::string_view value = header.substr(at + nameAndEquals.size());
        return value.starts_with('"') ? TextBefore(value.substr(1), "\"") : TextBefore(value, kHeaderWordEnds);
    }
    return {};
}

// The type word of a header line: "[entity id=..." gives "entity". A header cut short still has one.
std::string_view HeaderType(std::string_view header)
{
    header.remove_prefix(1);
    return TextBefore(header, kHeaderWordEnds);
}
} // namespace

std::string SceneSectionKey::ToStableKey() const
{
    std::string key;
    key.reserve(Type.size() + 1 + Identity.size());
    key.append(Type).append(1, ':');
    return Identity.empty() ? key + std::to_string(Ordinal) : key.append(Identity);
}

uint64_t SceneSectionKeyHash::operator()(const SceneSectionKey& key) const noexcept
{
    // The odd multiplier keeps equal type and identity texts from cancelling out.
    return StringHash{}(key.Identity) ^ ((StringHash{}(key.Type) + key.Ordinal) * Hashing::kGoldenRatio64);
}

SceneSections::SceneSections(std::string_view content, const std::atomic<bool>& abort)
{
    FastHashMap<std::string_view, uint32_t, StringHash> anonymousCounts;
    // The text of the open section, extended line by line. Null before the first header and in the [scene] section.
    std::string_view* openText = nullptr;
    std::string_view rest = content;
    while (!rest.empty())
    {
        const char* const lineStart = rest.data();
        const std::string_view line = TakeTrimmedLine(rest);
        const size_t lineSize = static_cast<size_t>(rest.data() - lineStart);
        // A leading '[' always opens a section, also when the header is cut short: a property line starts with its
        // key. Folded into the section above, the object would be missing from the diff.
        if (!line.starts_with('['))
        {
            if (openText)
                *openText = {openText->data(), openText->size() + lineSize};
            continue;
        }
        if (abort.load(std::memory_order_relaxed))
            return;

        const std::string_view type = HeaderType(line);
        if (type == kSceneHeaderType)
        {
            openText = nullptr;
            continue;
        }
        const std::string_view id = Attribute(line, "id=");
        SceneSectionKey key{.Type = type, .Identity = !id.empty() ? id : Attribute(line, "path=")};
        if (key.Identity.empty())
            key.Ordinal = anonymousCounts[type]++;

        const std::string_view text{lineStart, lineSize};
        const auto [entry, inserted] = m_IndexByKey.try_emplace(key, m_Sections.size());
        if (inserted)
        {
            m_Sections.push_back({.Key = key,
                                  .Parent = Attribute(line, "parent="),
                                  .Text = text,
                                  .RepeatedTexts = {},
                                  .IsEntity = type == "entity" || type == "prefab" || type == "subscene"});
            openText = &m_Sections.back().Text;
        }
        else
        {
            openText = &m_Sections[entry->second].RepeatedTexts.emplace_back(text);
        }
    }
}

const SceneSection* SceneSections::Find(const SceneSectionKey& key) const
{
    const auto found = m_IndexByKey.find(key);
    return found == m_IndexByKey.end() ? nullptr : &m_Sections[found->second];
}

std::string_view TakeTrimmedLine(std::string_view& text)
{
    return TrimWhitespaceView(TakeLine(text));
}

bool HaveSameLines(std::string_view first, std::string_view second)
{
    if (first == second)
        return true;
    while (!first.empty() && !second.empty())
    {
        const std::string_view firstLine = WithoutCarriageReturn(TakeLine(first));
        const std::string_view secondLine = WithoutCarriageReturn(TakeLine(second));
        // Most lines differ in the line end only, so the trim runs for the rest.
        if (firstLine != secondLine && TrimWhitespaceView(firstLine) != TrimWhitespaceView(secondLine))
            return false;
    }
    return TrimWhitespaceView(first).empty() && TrimWhitespaceView(second).empty();
}

} // namespace GameEngine::Editor
