#pragma once

#include "EnumScanner.h"
#include "Lexical.h"

#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <optional>
#include <string>
#include <vector>

namespace GameEngine::ComponentScanner
{

// Associates a marker comment (captured by line number in MarkerScanner) with the struct or
// field it annotates. A marker "attaches" when it sits on the declaration's own line(s) or
// on the contiguous comment/blank run immediately preceding it; a line of code ends that
// run, so a marker on a neighbouring declaration never leaks across.
//
// `lines` is the raw source split into 1-based-addressable lines (line N == lines[N-1]),
// shared with MarkerScanner so the split happens once per header.
namespace MarkerAttachment
{

// A line that contributes to an "attached leading comment" run: empty/whitespace, or a line
// whose only non-whitespace content is a "//" or single-line "/* ... */" comment. Interior
// lines of a multi-line /* */ block start without "//" so they break the run, which is
// acceptable since the marker convention is a // line comment.
inline bool IsBlankOrCommentLine(std::string_view line)
{
    const std::string_view t = TrimAnyOfView(line, Lexical::kWhiteSpace);
    if (t.empty())
        return true;
    if (t.starts_with("//"))
        return true;
    return t.starts_with("/*") && t.ends_with("*/");
}

// The marker line, if any, within the contiguous comment/blank run immediately above
// `declLine`; a line of code ends the run.
template <typename TFound>
std::optional<int> InPrecedingCommentRun(const std::vector<std::string>& lines, int declLine, TFound isMarkerLine)
{
    for (int line = declLine - 1; line >= 1; --line)
    {
        const std::string_view text = (static_cast<std::size_t>(line - 1) < lines.size()) ? std::string_view(lines[static_cast<std::size_t>(line - 1)]) : std::string_view();
        if (!IsBlankOrCommentLine(text))
            break;
        if (isMarkerLine(line))
            return line;
    }
    return std::nullopt;
}

// The line of the struct-level marker ("// @ge-no-add") that attaches to the struct whose
// declaration head sits on `declLine`: the declaration line itself, or a line of the contiguous
// comment/blank run immediately preceding it.
inline std::optional<int> StructMarkerLine(const std::vector<std::string>& lines, int declLine, const FlatSet<int>& markerLines)
{
    if (declLine < 1 || markerLines.Empty())
        return std::nullopt;
    if (markerLines.Contains(declLine))
        return declLine;
    return InPrecedingCommentRun(lines, declLine, [&](int line) { return markerLines.Contains(line); });
}

// True when a struct-level marker attaches to the struct whose declaration head sits on `declLine`.
inline bool StructMarkerAttached(const std::vector<std::string>& lines, int declLine, const FlatSet<int>& markerLines)
{
    return StructMarkerLine(lines, declLine, markerLines).has_value();
}

// True when a field-level marker ("// @ge-readonly" / "// @ge-hidden") attaches to a field
// whose declaration spans lines [declLine, endLine]: anywhere within that range (a trailing
// "// @ge-..." on the field's line, including the line of a multi-line initializer's
// terminating ';'), or on the preceding comment/blank run.
inline bool FieldMarkerAttached(const std::vector<std::string>& lines, int declLine, int endLine, const FlatSet<int>& markerLines)
{
    if (markerLines.Empty() || declLine < 1)
        return false;

    const int last = endLine >= declLine ? endLine : declLine;
    for (int line = declLine; line <= last; ++line)
        if (markerLines.Contains(line))
            return true;

    return InPrecedingCommentRun(lines, declLine, [&](int line) { return markerLines.Contains(line); }).has_value();
}

// The field-level marker payload ("// @ge-tooltip Text", "// @ge-range 0 1") attached to a
// field, using the same line-range / preceding-comment-run rules as FieldMarkerAttached.
template <typename TValue>
std::optional<TValue> FieldValueMarkerAttached(const std::vector<std::string>& lines, int declLine, int endLine,
                                               const FlatMap<int, TValue>& markerLines)
{
    if (markerLines.Empty() || declLine < 1)
        return std::nullopt;

    const int last = endLine >= declLine ? endLine : declLine;
    for (int line = declLine; line <= last; ++line)
        if (const TValue* value = markerLines.Find(line))
            return *value;

    if (std::optional<int> line = InPrecedingCommentRun(lines, declLine, [&](int l) { return markerLines.Contains(l); }))
        return *markerLines.Find(*line);
    return std::nullopt;
}

// The text of a value marker, or nullopt when the marker is absent or its text is blank.
inline std::optional<std::string> NonBlank(std::optional<std::string> text)
{
    if (text && TrimAnyOfView(*text, Lexical::kWhiteSpace).empty())
        return std::nullopt;
    return text;
}

// Attach each enumerator's "// @ge-label Text": on the enumerator's own line or in the comment
// run above it, the rules a field's markers follow.
inline void ReadEnumLabels(EnumDecl& decl, const std::vector<std::string>& lines, const FlatMap<int, std::string>& labels)
{
    for (EnumMember& member : decl.Members)
        member.Label = NonBlank(FieldValueMarkerAttached(lines, member.Line, member.Line, labels));
}

} // namespace MarkerAttachment

} // namespace GameEngine::ComponentScanner
