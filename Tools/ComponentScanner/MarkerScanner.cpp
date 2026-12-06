#include "MarkerScanner.h"

#include "CommentStripper.h"
#include "Lexical.h"
#include "NumberFormat.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace GameEngine::ComponentScanner::MarkerScanner
{
namespace
{

using namespace Lexical;

constexpr std::string_view kNoAdd = "@ge-no-add";
constexpr std::string_view kEditorOnly = "@ge-editor-only";
constexpr std::string_view kEngineInternal = "@ge-engine-internal";
constexpr std::string_view kReadOnly = "@ge-readonly";
constexpr std::string_view kTag = "@ge-tag";
constexpr std::string_view kHidden = "@ge-hidden";
constexpr std::string_view kTooltip = "@ge-tooltip";
constexpr std::string_view kLabel = "@ge-label";
constexpr std::string_view kRange = "@ge-range";

// DoNotSerialize marker, matched case-insensitively. The canonical spelling is
// "[DoNotSerialize]"; [NonSerializable] / [DontSerialize] and the "@" forms are accepted
// aliases.
constexpr std::string_view kDoNotSerialize[] = {
    "[donotserialize]", "[nonserializable]", "[dontserialize]",
    "@donotserialize",  "@nonserializable",  "@dontserialize",
};

// Strip a leading ':' or '=' separator and the whitespace after it.
std::string_view StripSeparator(std::string_view text)
{
    if (!text.empty() && (text[0] == ':' || text[0] == '='))
    {
        text = text.substr(1);
        while (!text.empty() && IsWhiteSpace(text[0]))
            text = text.substr(1);
    }
    return text;
}

// "Min Max" or "Min" (open maximum), optionally followed by free text. A missing Min or a
// Max below Min is malformed.
std::optional<FieldRange> ParseRange(std::string_view payload)
{
    const std::string_view text = StripSeparator(TrimAnyOfView(payload, kWhiteSpace));
    const std::vector<std::string> tokens = SplitWhitespace(text);
    if (tokens.empty())
        return std::nullopt;
    const std::optional<double> min = NumberFormat::ParseDouble(tokens[0]);
    if (!min || !std::isfinite(*min))
        return std::nullopt;
    if (tokens.size() < 2)
        return FieldRange{*min, std::nullopt};
    const std::optional<double> max = NumberFormat::ParseDouble(tokens[1]);
    if (!max || !std::isfinite(*max))
        return FieldRange{*min, std::nullopt};
    if (*max < *min)
        return std::nullopt;
    return FieldRange{*min, max};
}

// The text of a "@ge-tooltip" or "@ge-label" marker: the rest of the line, or a quoted string.
std::string ParseMarkerText(std::string_view payload)
{
    const std::string_view text = StripSeparator(TrimAnyOfView(payload, kWhiteSpace));
    if (text.empty())
        return "";

    if (text[0] != '"')
        return std::string(TrimAnyOfView(text, kWhiteSpace));

    std::string result;
    bool escaped = false;
    for (std::size_t i = 1; i < text.size(); ++i)
    {
        const char c = text[i];
        if (escaped)
        {
            switch (c)
            {
            case 'n': result.push_back('\n'); break;
            case 'r': result.push_back('\r'); break;
            case 't': result.push_back('\t'); break;
            default: result.push_back(c); break;
            }
            escaped = false;
            continue;
        }
        if (c == '\\')
        {
            escaped = true;
            continue;
        }
        if (c == '"')
            return result;
        result.push_back(c);
    }
    return result;
}

// True when a comment's text starts with a marker: an @ge- word, matched with case as each marker kind is, or a
// DoNotSerialize alias, matched in `textLower` (the text in lower case).
bool StartsWithMarker(std::string_view text, std::string_view textLower)
{
    return text.starts_with("@ge-") || std::any_of(std::begin(kDoNotSerialize), std::end(kDoNotSerialize),
                                                   [textLower](std::string_view alias) { return textLower.starts_with(alias); });
}

} // namespace

MarkerLines Scan(const std::vector<std::string>& lines, std::vector<SourceWarning>& outWarnings)
{
    MarkerLines result;

    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        const std::string_view line = lines[i];
        const int lineNumber = static_cast<int>(i) + 1;
        const std::size_t slash = CommentStripper::LineCommentStart(line);
        if (slash == std::string_view::npos)
            continue;
        const std::string_view comment = line.substr(slash);
        // A documentation comment ("///", "///<", "//!", "//!<") carries no marker, so the scan states the fix.
        if (comment.starts_with("///") || comment.starts_with("//!"))
        {
            std::string_view doc = comment.substr(3);
            if (doc.starts_with("<"))
                doc.remove_prefix(1);
            doc = TrimAnyOfView(doc, kWhiteSpace);
            if (StartsWithMarker(doc, ToLowerAscii(doc)))
                outWarnings.push_back(SourceWarning{lineNumber, "a marker in a documentation comment (///, ///<, //!, //!<) has "
                                                                "no effect; write the marker on its own // line"});
            continue;
        }
        // A marker comment starts with a marker; prose that names a marker after other words carries none.
        const std::string_view text = TrimAnyOfView(comment.substr(2), kWhiteSpace);
        const std::string textLower = ToLowerAscii(text);
        if (!StartsWithMarker(text, textLower))
            continue;

        if (comment.find(kNoAdd) != std::string_view::npos)
            result.NoAdd.Insert(lineNumber);
        if (comment.find(kEditorOnly) != std::string_view::npos)
            result.EditorOnly.Insert(lineNumber);
        if (const std::size_t at = comment.find(kEngineInternal); at != std::string_view::npos)
        {
            result.EngineInternal.Insert(lineNumber);
            result.Writers.InsertOrAssign(lineNumber, std::string(TrimAnyOfView(StripSeparator(TrimAnyOfView(comment.substr(at + kEngineInternal.size()), kWhiteSpace)), kWhiteSpace)));
        }
        if (const std::size_t at = comment.find(kReadOnly); at != std::string_view::npos)
        {
            result.ReadOnly.Insert(lineNumber);
            result.Writers.InsertOrAssign(lineNumber, std::string(TrimAnyOfView(StripSeparator(TrimAnyOfView(comment.substr(at + kReadOnly.size()), kWhiteSpace)), kWhiteSpace)));
        }
        if (comment.find(kTag) != std::string_view::npos)
            result.Tag.Insert(lineNumber);
        if (comment.find(kHidden) != std::string_view::npos)
            result.Hidden.Insert(lineNumber);

        if (const std::size_t tooltip = comment.find(kTooltip); tooltip != std::string_view::npos)
            result.Tooltips.InsertOrAssign(lineNumber, ParseMarkerText(comment.substr(tooltip + kTooltip.size())));

        if (const std::size_t label = comment.find(kLabel); label != std::string_view::npos)
            result.Labels.InsertOrAssign(lineNumber, ParseMarkerText(comment.substr(label + kLabel.size())));

        if (const std::size_t range = comment.find(kRange); range != std::string_view::npos)
        {
            if (std::optional<FieldRange> parsed = ParseRange(comment.substr(range + kRange.size())))
                result.Ranges.InsertOrAssign(lineNumber, *parsed);
            else
                outWarnings.push_back(SourceWarning{lineNumber, "malformed @ge-range marker (expected 'Min [Max]')"});
        }

        for (std::string_view alias : kDoNotSerialize)
        {
            if (textLower.find(alias) != std::string::npos)
            {
                result.DoNotSerialize.Insert(lineNumber);
                break;
            }
        }
    }

    return result;
}

} // namespace GameEngine::ComponentScanner::MarkerScanner
