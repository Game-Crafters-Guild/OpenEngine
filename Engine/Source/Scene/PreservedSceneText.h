#pragma once

// The text of the old scene file that a save carries over, because no component holds it. Private to the scene IO
// sources.

#include "Types/StringHash.h"
#include "Types/Types.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Scene
{

// The id of a section without one, for PreservedSceneText::FindCommentsBefore.
inline constexpr std::string_view kNoSectionId = "__noid__";

using SceneTextMap = FastHashMap<std::string, std::string, StringHash, std::equal_to<>>;

// Each text of lines ends with a line break, or is empty.
struct PreservedSceneText
{
    // A [resource] section.
    struct ResourceSection
    {
        std::string Key; // "guid:<GUID>", or "path:<path>" for a section with no GUID
        std::string Id;
        std::string Path;
        std::string Guid;
        std::string LineWithoutId; // the header as it is, when it has no id
    };

    // An [embed] section.
    struct EmbedSection
    {
        std::string Id;
        std::string HeaderLine;
        std::string Body; // to the last line that is not blank and not a comment
    };

    // The comments immediately before the section that `type` and `id` name; empty when there are none.
    std::string_view FindCommentsBefore(std::string_view type, std::string_view id) const;

    std::string Preamble; // the comments before the first section
    SceneTextMap CommentsBySection; // by "<type>:<id>", without the blank lines at the ends
    std::string CommentsAtEnd;      // the comments after the last section
    std::vector<std::string> Includes; // the header lines of the [include] sections
    std::vector<ResourceSection> Resources;
    std::vector<EmbedSection> Embeds;
    std::vector<std::string> UnknownSections; // of a type that no load reads: the comments before it, header and body
};

// Reads the lines that a save keeps (KeptSceneLines::Text) in one pass.
PreservedSceneText ParsePreservedSceneText(std::string_view keptLines);

} // namespace GameEngine::Scene
