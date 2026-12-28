#include "MarkerScanner.h"

#include "ApiMarkerLines.h"
#include "CommentStripper.h"
#include "Lexical.h"
#include "NumberFormat.h"

#include "Types/NearestName.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace GameEngine::ComponentScanner::MarkerScanner
{
namespace
{

using namespace Lexical;

constexpr std::string_view kPrefix = "@ge-";
constexpr std::string_view kNoAdd = "@ge-no-add";
constexpr std::string_view kEditorOnly = "@ge-editor-only";
constexpr std::string_view kEngineInternal = "@ge-engine-internal";
constexpr std::string_view kReadOnly = "@ge-readonly";
constexpr std::string_view kTag = "@ge-tag";
constexpr std::string_view kHidden = "@ge-hidden";
constexpr std::string_view kTooltip = "@ge-tooltip";
constexpr std::string_view kLabel = "@ge-label";
constexpr std::string_view kRange = "@ge-range";

// Every component marker. A "@ge-" word that is not here is a mistake, and the warning names the nearest of these.
constexpr std::string_view kMarkerWords[] = {
    kNoAdd,
    kEditorOnly,
    kEngineInternal,
    kReadOnly,
    kTag,
    kHidden,
    kTooltip,
    kLabel,
    kRange,
};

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

// The length of the quoted string at the start of `text`, with its quotes, or all of `text` when no quote closes it.
std::size_t QuotedLength(std::string_view text)
{
    for (std::size_t i = 1; i < text.size(); ++i)
    {
        if (text[i] == '\\')
            ++i;
        else if (text[i] == '"')
            return i + 1;
    }
    return text.size();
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
    return text.starts_with(kPrefix) || std::any_of(std::begin(kDoNotSerialize), std::end(kDoNotSerialize),
                                                   [textLower](std::string_view alias) { return textLower.starts_with(alias); });
}

// The "@ge-" word that starts at `at`: the prefix and the letters, digits, '-' and '_' after it.
std::string_view MarkerWordAt(std::string_view text, std::size_t at)
{
    std::size_t end = at + kPrefix.size();
    while (end < text.size() && (IsIdentifierChar(text[end]) || text[end] == '-'))
        ++end;
    return text.substr(at, end - at);
}

// The position of `marker` as a whole word in `comment`, or npos: "@ge-tags" holds no @ge-tag.
std::size_t FindMarker(std::string_view comment, std::string_view marker)
{
    std::size_t at = comment.find(marker);
    while (at != std::string_view::npos && MarkerWordAt(comment, at) != marker)
        at = comment.find(marker, at + marker.size());
    return at;
}

std::string UnknownMarkerWarning(std::string_view word)
{
    const std::string nearest = NearestName(ToLowerAscii(word), kMarkerWords);
    return "unknown marker '" + std::string(word) + "' has no effect. Fix: " +
           (nearest.empty() ? "write one of " + Join(kMarkerWords, ", ") : "write '" + nearest + "'") + ", or delete the word.";
}

// The comment after the text of a tooltip or a label, which is a quoted string or the rest of the line.
std::string_view AfterMarkerText(std::string_view payload)
{
    const std::string_view text = StripSeparator(TrimAnyOfView(payload, kWhiteSpace));
    return text.starts_with('"') ? text.substr(QuotedLength(text)) : std::string_view();
}

// Records the first component marker of a marker comment and warns about each "@ge-" word that is no marker. The words
// in the text of a tooltip or a label are text.
void ReadMarkerWords(std::string_view comment, int lineNumber, MarkerLines& result, std::vector<SourceWarning>& outWarnings)
{
    for (std::size_t at = comment.find(kPrefix); at != std::string_view::npos; at = comment.find(kPrefix))
    {
        const std::string_view word = MarkerWordAt(comment, at);
        comment.remove_prefix(at + word.size());
        const auto known = std::find(std::begin(kMarkerWords), std::end(kMarkerWords), word);
        if (known != std::end(kMarkerWords))
        {
            if (!result.FirstWord.Contains(lineNumber))
                result.FirstWord.InsertOrAssign(lineNumber, *known);
            if (word == kTooltip || word == kLabel)
                comment = AfterMarkerText(comment);
        }
        else if (word != kPrefix && !ApiMarkerLines::IsMarker(word))
        {
            outWarnings.push_back(SourceWarning{lineNumber, UnknownMarkerWarning(word)});
        }
    }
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

        ReadMarkerWords(comment, lineNumber, result, outWarnings);
        if (FindMarker(comment, kNoAdd) != std::string_view::npos)
            result.NoAdd.Insert(lineNumber);
        if (FindMarker(comment, kEditorOnly) != std::string_view::npos)
            result.EditorOnly.Insert(lineNumber);
        if (const std::size_t at = FindMarker(comment, kEngineInternal); at != std::string_view::npos)
        {
            result.EngineInternal.Insert(lineNumber);
            result.Writers.InsertOrAssign(lineNumber, std::string(TrimAnyOfView(StripSeparator(TrimAnyOfView(comment.substr(at + kEngineInternal.size()), kWhiteSpace)), kWhiteSpace)));
        }
        if (const std::size_t at = FindMarker(comment, kReadOnly); at != std::string_view::npos)
        {
            result.ReadOnly.Insert(lineNumber);
            result.Writers.InsertOrAssign(lineNumber, std::string(TrimAnyOfView(StripSeparator(TrimAnyOfView(comment.substr(at + kReadOnly.size()), kWhiteSpace)), kWhiteSpace)));
        }
        if (FindMarker(comment, kTag) != std::string_view::npos)
            result.Tag.Insert(lineNumber);
        if (FindMarker(comment, kHidden) != std::string_view::npos)
            result.Hidden.Insert(lineNumber);

        if (const std::size_t tooltip = FindMarker(comment, kTooltip); tooltip != std::string_view::npos)
            result.Tooltips.InsertOrAssign(lineNumber, ParseMarkerText(comment.substr(tooltip + kTooltip.size())));

        if (const std::size_t label = FindMarker(comment, kLabel); label != std::string_view::npos)
            result.Labels.InsertOrAssign(lineNumber, ParseMarkerText(comment.substr(label + kLabel.size())));

        if (const std::size_t range = FindMarker(comment, kRange); range != std::string_view::npos)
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
