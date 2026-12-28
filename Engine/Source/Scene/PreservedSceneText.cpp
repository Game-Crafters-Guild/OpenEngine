#include "Scene/PreservedSceneText.h"

#include "Scene/SceneSectionHeader.h"
#include "Types/StringUtils.h"

#include <optional>
#include <utility>

namespace GameEngine::Scene
{
namespace
{

// Neighboring lines, as a view of the text.
struct LineRun
{
    const char* Begin = nullptr;
    const char* End = nullptr;

    // Makes the run end with `line`, and start with it when the run is empty.
    void ExtendTo(std::string_view line)
    {
        if (!Begin)
            Begin = line.data();
        End = line.data() + line.size();
    }

    std::string Text() const { return End ? std::string(Begin, End) + '\n' : std::string(); }
};

std::string AttributeText(const SectionAttributes& attributes, std::string_view key)
{
    return std::string(FindAttribute(attributes, key).value_or(std::string_view{}));
}

std::string ResourceKeyOf(const SectionAttributes& attributes)
{
    if (const std::string guid = AttributeText(attributes, "guid"); !guid.empty())
        return "guid:" + guid;
    return "path:" + AttributeText(attributes, "path");
}

// The key of the comments before a section. The writer looks up the comments of an entity by its id, of a resource by
// its GUID or path, and of an include by its path.
std::string CommentKeyOf(const std::string& type, const SectionAttributes& attributes)
{
    if (type == "resource")
    {
        if (const std::string key = ResourceKeyOf(attributes); key != "path:")
            return "resource:" + key;
    }
    if (type == "include")
    {
        if (const std::string path = AttributeText(attributes, "path"); !path.empty())
            return "include:path:" + path;
    }
    if ((type == "scene" || type == "prefab") && FindAttribute(attributes, "version"))
        return type + ":__header__";
    const std::string id = AttributeText(attributes, "id");
    return type + ":" + (id.empty() ? std::string(kNoSectionId) : id);
}

} // namespace

std::string_view PreservedSceneText::FindCommentsBefore(std::string_view type, std::string_view id) const
{
    if (CommentsBySection.empty())
        return {};
    std::string key;
    key.reserve(type.size() + 1 + id.size());
    key.append(type).append(1, ':').append(id);
    const auto comments = CommentsBySection.find(key);
    return comments == CommentsBySection.end() ? std::string_view{} : std::string_view(comments->second);
}

PreservedSceneText ParsePreservedSceneText(std::string_view keptLines)
{
    PreservedSceneText kept;
    LineRun comments; // the comment lines since the last line of another kind; blank lines between them are in the run
    LineRun body; // of the section that the current line is in, when a save keeps its body
    std::string* bodyTarget = nullptr; // the text in `kept` that gets the body; null in another section
    bool isBeforeFirstSection = true;
    const auto endSection = [&]
    {
        if (bodyTarget)
            bodyTarget->append(body.Text());
        bodyTarget = nullptr;
        body = {};
    };
    const auto endPreamble = [&]
    {
        if (!isBeforeFirstSection)
            return;
        isBeforeFirstSection = false;
        if (comments.End)
            kept.Preamble = comments.Text() + '\n';
    };

    std::string type;
    for (std::string_view rest = keptLines; !rest.empty();)
    {
        const std::size_t lineEnd = rest.find('\n');
        const std::string_view line = rest.substr(0, lineEnd);
        rest = lineEnd == std::string_view::npos ? std::string_view{} : rest.substr(lineEnd + 1);

        const std::string_view trimmed = TrimLineSpace(line);
        const bool isHeader = !trimmed.empty() && IsSectionHeaderLine(trimmed);
        if (bodyTarget && !isHeader)
        {
            if (!body.Begin)
                body.Begin = line.data();
            if (!IsBlankOrCommentLine(line))
                body.ExtendTo(line);
        }
        if (trimmed.empty())
            continue;
        if (trimmed.front() == ';')
        {
            comments.ExtendTo(line);
            continue;
        }
        endPreamble();
        if (!isHeader)
        {
            comments = {};
            continue;
        }

        endSection();
        SectionAttributes attributes;
        const bool isParsed = ParseSectionHeader(trimmed, type, attributes);
        if (isParsed && !IsKnownSectionType(type))
        {
            // Two of these sections can have one type and id, so the comments stay with the section.
            kept.UnknownSections.push_back(comments.Text().append(trimmed).append(1, '\n'));
            bodyTarget = &kept.UnknownSections.back();
        }
        else if (isParsed)
        {
            if (comments.End)
                kept.CommentsBySection.try_emplace(CommentKeyOf(type, attributes), comments.Text());
            if (type == "include")
            {
                kept.Includes.emplace_back(trimmed);
            }
            else if (type == "resource")
            {
                std::string id = AttributeText(attributes, "id");
                std::string lineWithoutId(id.empty() ? trimmed : std::string_view{});
                kept.Resources.push_back({ResourceKeyOf(attributes), std::move(id), AttributeText(attributes, "path"),
                                          AttributeText(attributes, "guid"), std::move(lineWithoutId)});
            }
            else if (type == "embed")
            {
                kept.Embeds.push_back({AttributeText(attributes, "id"), std::string(trimmed), {}});
                bodyTarget = &kept.Embeds.back().Body;
            }
        }
        comments = {};
    }
    endSection();
    if (isBeforeFirstSection)
        endPreamble();
    else
        kept.CommentsAtEnd = comments.Text();
    return kept;
}

} // namespace GameEngine::Scene
