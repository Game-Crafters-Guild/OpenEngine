#pragma once

#include "Serialization/JsonRead.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

// Editing authored JSON as text. An edit leaves every byte it does not change as it was: a hand-written
// file keeps its layout, the spelling of its numbers, its line ends and its byte order mark. An edit
// that cannot read its input refuses it whole and says why, so the caller leaves the file as it is.

namespace GameEngine::Serialization
{

/// The most levels of objects and arrays inside each other that an edit of JSON text takes, the top
/// level included. The check that a result reads as the edit recurses once per level on the caller's
/// stack; this limit stays far below the depth at which a 1 MiB stack runs out.
inline constexpr size_t kEditNestingLimit = 256u;

/// Why an edit of JSON text is refused.
enum class JsonTextRefusal
{
    None,            ///< The edit is done.
    NotJson,         ///< The text is not valid JSON, or its top level is not an object.
    TooDeep,         ///< The text, or the text with the edit, nests deeper than kEditNestingLimit.
    ObjectMissing,   ///< The object path names a key that the text does not hold.
    NotAnObject,     ///< The object path names a key whose value is not an object.
    KeyWrittenTwice, ///< An object on the object path, or the edited object, holds a key twice.
    ResultDiffers,   ///< The edited text would not read as the input with the edit applied.
};

/// The result of an edit of JSON text: the edited text, or why the edit is refused.
struct JsonTextEditResult
{
    /// The edited text. Empty when the edit is refused.
    std::string Text;
    /// Why the edit is refused: None when the edit is done.
    JsonTextRefusal Refusal = JsonTextRefusal::None;
    /// The object that the refusal names, as its keys from the top level: empty for the top level.
    std::vector<std::string> ObjectPath;
    /// The key in that object that is missing, is not an object or is written twice.
    std::string Key;
    /// Where and why the text is not valid JSON, as ParseJson gives it. Empty for any other refusal.
    std::string ParseError;

    explicit operator bool() const { return Refusal == JsonTextRefusal::None; }
};

namespace JsonTextDetail
{

inline constexpr std::string_view kByteOrderMark = "\xEF\xBB\xBF";

// One member of an object in the text: from its key's opening quote to the end of its value.
struct MemberSpan
{
    std::string Key;
    size_t Begin = 0;
    size_t ValueBegin = 0;
    size_t End = 0;
};

// One object in the text: the positions of its braces and its members in the text's order.
struct ObjectSpan
{
    size_t Open = 0;
    size_t Close = 0;
    std::vector<MemberSpan> Members;
};

inline bool IsSpace(char character)
{
    return character == ' ' || character == '\t' || character == '\n' || character == '\r';
}

inline size_t SkipSpace(std::string_view text, size_t at)
{
    while (at < text.size() && IsSpace(text[at]))
        ++at;
    return at;
}

// The position of the text after its byte order mark.
inline size_t BodyStart(std::string_view text)
{
    return text.starts_with(kByteOrderMark) ? kByteOrderMark.size() : 0;
}

// One past the closing quote of the string that opens at `at`, or npos.
inline size_t StringEnd(std::string_view text, size_t at)
{
    for (size_t index = at + 1; index < text.size(); ++index)
    {
        if (text[index] == '\\')
            ++index;
        else if (text[index] == '"')
            return index + 1;
    }
    return std::string_view::npos;
}

// The most levels of objects and arrays inside each other in the text, read without recursion. A
// bracket inside a string does not count; an open string ends the scan.
inline size_t NestingDepth(std::string_view text)
{
    size_t depth = 0;
    size_t deepest = 0;
    for (size_t index = 0; index < text.size(); ++index)
    {
        const char character = text[index];
        if (character == '"')
        {
            index = StringEnd(text, index);
            if (index == std::string_view::npos)
                break;
            --index;
        }
        else if (character == '{' || character == '[')
        {
            deepest = std::max(deepest, ++depth);
        }
        else if ((character == '}' || character == ']') && depth > 0)
        {
            --depth;
        }
    }
    return deepest;
}

// One past the end of the value that starts at `at`, or npos. The text is valid JSON (the caller
// checks), so a scalar ends at the first separator or space.
inline size_t ValueEnd(std::string_view text, size_t at)
{
    if (at >= text.size())
        return std::string_view::npos;
    if (text[at] == '"')
        return StringEnd(text, at);
    if (text[at] != '{' && text[at] != '[')
    {
        size_t end = at;
        while (end < text.size() && text[end] != ',' && text[end] != '}' && text[end] != ']' && !IsSpace(text[end]))
            ++end;
        return end;
    }
    int depth = 0;
    for (size_t index = at; index < text.size(); ++index)
    {
        const char character = text[index];
        if (character == '"')
        {
            index = StringEnd(text, index);
            if (index == std::string_view::npos)
                return index;
            --index;
        }
        else if (character == '{' || character == '[')
        {
            ++depth;
        }
        else if ((character == '}' || character == ']') && --depth == 0)
        {
            return index + 1;
        }
    }
    return std::string_view::npos;
}

// The members of the object that opens at `open`, and the position of its closing brace. False when
// the text there is not an object.
inline bool ReadMembers(std::string_view text, size_t open, std::vector<MemberSpan>& members, size_t& close)
{
    size_t at = SkipSpace(text, open + 1);
    if (at < text.size() && text[at] == '}')
    {
        close = at;
        return true;
    }
    while (at < text.size())
    {
        if (text[at] != '"')
            return false;
        const size_t keyEnd = StringEnd(text, at);
        if (keyEnd == std::string_view::npos)
            return false;
        const nlohmann::json key = nlohmann::json::parse(text.substr(at, keyEnd - at), nullptr, false);
        const size_t colon = SkipSpace(text, keyEnd);
        if (!key.is_string() || colon >= text.size() || text[colon] != ':')
            return false;
        const size_t valueBegin = SkipSpace(text, colon + 1);
        const size_t valueEnd = ValueEnd(text, valueBegin);
        if (valueEnd == std::string_view::npos)
            return false;
        members.push_back({key.get<std::string>(), at, valueBegin, valueEnd});
        at = SkipSpace(text, valueEnd);
        if (at < text.size() && text[at] == '}')
        {
            close = at;
            return true;
        }
        if (at >= text.size() || text[at] != ',')
            return false;
        at = SkipSpace(text, at + 1);
    }
    return false;
}

inline const MemberSpan* FindMember(const ObjectSpan& object, std::string_view key)
{
    const auto found = std::find_if(object.Members.begin(), object.Members.end(),
                                    [key](const MemberSpan& member) { return member.Key == key; });
    return found == object.Members.end() ? nullptr : &*found;
}

// The first member in the text's order that repeats an earlier key, or null. The keys are sorted once
// with their positions, so the check costs n log n in the members.
inline const MemberSpan* FindKeyWrittenTwice(const ObjectSpan& object)
{
    const std::vector<MemberSpan>& members = object.Members;
    std::vector<std::pair<std::string_view, size_t>> keys;
    keys.reserve(members.size());
    for (size_t index = 0; index < members.size(); ++index)
        keys.emplace_back(members[index].Key, index);
    std::sort(keys.begin(), keys.end());
    size_t repeat = members.size();
    for (size_t index = 1; index < keys.size(); ++index)
        if (keys[index].first == keys[index - 1].first)
            repeat = std::min(repeat, keys[index].second);
    return repeat == members.size() ? nullptr : &members[repeat];
}

inline JsonTextEditResult Refuse(JsonTextRefusal refusal, std::span<const std::string> objectPath, std::string key)
{
    JsonTextEditResult refused;
    refused.Refusal = refusal;
    refused.ObjectPath.assign(objectPath.begin(), objectPath.end());
    refused.Key = std::move(key);
    return refused;
}

// Parses `text` after its byte order mark into `document`, or returns the refusal: text that is not
// valid JSON, or valid JSON that nests deeper than kEditNestingLimit. The parse does not recurse.
inline JsonTextEditResult ParseText(std::string_view text, nlohmann::json& document)
{
    JsonTextEditResult refused;
    if (!ParseJson(text.substr(BodyStart(text)), document, refused.ParseError))
        refused.Refusal = JsonTextRefusal::NotJson;
    else if (NestingDepth(text) > kEditNestingLimit)
        return Refuse(JsonTextRefusal::TooDeep, {}, {});
    return refused;
}

// Reads the object at `objectPath` from the top level of `text` into `object`. A key written twice in
// an object on the path or in the object itself is refused: the reader takes the last copy, so an
// edit in place could change a copy that the reader does not take.
inline JsonTextEditResult ReadObjectAt(std::string_view text, std::span<const std::string> objectPath,
                                       ObjectSpan& object)
{
    object = {};
    object.Open = SkipSpace(text, BodyStart(text));
    if (object.Open >= text.size() || text[object.Open] != '{' ||
        !ReadMembers(text, object.Open, object.Members, object.Close))
        return Refuse(JsonTextRefusal::NotJson, {}, {});
    for (size_t depth = 0;; ++depth)
    {
        const std::span<const std::string> walked = objectPath.first(depth);
        if (const MemberSpan* twice = FindKeyWrittenTwice(object))
            return Refuse(JsonTextRefusal::KeyWrittenTwice, walked, twice->Key);
        if (depth == objectPath.size())
            return {};
        const MemberSpan* step = FindMember(object, objectPath[depth]);
        if (!step)
            return Refuse(JsonTextRefusal::ObjectMissing, walked, objectPath[depth]);
        if (text[step->ValueBegin] != '{')
            return Refuse(JsonTextRefusal::NotAnObject, walked, objectPath[depth]);
        ObjectSpan inner;
        inner.Open = step->ValueBegin;
        if (!ReadMembers(text, inner.Open, inner.Members, inner.Close))
            return Refuse(JsonTextRefusal::NotJson, {}, {});
        object = std::move(inner);
    }
}

// The line end of the line that holds `at`: CR LF when that line ends with one.
inline std::string_view LineEnd(std::string_view text, size_t at)
{
    const size_t lineBreak = text.find('\n', at);
    return lineBreak != std::string_view::npos && lineBreak > 0 && text[lineBreak - 1] == '\r' ? "\r\n" : "\n";
}

// The white space before `at` when only white space precedes it on its line, or nothing.
inline std::optional<std::string_view> LineIndent(std::string_view text, size_t at)
{
    const size_t lineBreak = at == 0 ? std::string_view::npos : text.rfind('\n', at - 1);
    if (lineBreak == std::string_view::npos)
        return std::nullopt;
    const std::string_view indent = text.substr(lineBreak + 1, at - lineBreak - 1);
    if (!std::all_of(indent.begin(), indent.end(), IsSpace))
        return std::nullopt;
    return indent;
}

// One step of the text's indent: the indent of its first top-level member that has a line of its
// own, or four spaces.
inline std::string_view IndentStep(std::string_view text)
{
    ObjectSpan root;
    ReadObjectAt(text, {}, root);
    for (const MemberSpan& member : root.Members)
        if (const std::optional<std::string_view> indent = LineIndent(text, member.Begin); indent && !indent->empty())
            return *indent;
    return "    ";
}

// Inserts `key` after the object's last member with the separator between the last two members, or
// after a single member on its own line with that line's end and indent. An empty object that spans
// lines takes the member on its own line, one indent step in from the closing brace.
inline void InsertMember(std::string& text, const ObjectSpan& object, std::string_view key, std::string_view valueText)
{
    const std::string member = JsonStringLiteral(key) + ": " + std::string(valueText);
    const std::vector<MemberSpan>& members = object.Members;
    if (members.empty())
    {
        const std::optional<std::string_view> closeIndent = LineIndent(text, object.Close);
        const std::string lineEnd(LineEnd(text, object.Open));
        const std::string interior =
            closeIndent ? lineEnd + std::string(*closeIndent) + std::string(IndentStep(text)) + member + lineEnd +
                              std::string(*closeIndent)
                        : member;
        text.replace(object.Open + 1, object.Close - object.Open - 1, interior);
        return;
    }
    const MemberSpan& last = members.back();
    std::string separator = ", ";
    if (members.size() > 1)
    {
        const MemberSpan& previous = members[members.size() - 2];
        separator = text.substr(previous.End, last.Begin - previous.End);
    }
    else if (const std::optional<std::string_view> indent = LineIndent(text, last.Begin))
    {
        separator = "," + std::string(LineEnd(text, last.End)) + std::string(*indent);
    }
    text.insert(last.End, separator + member);
}

// The parsed text's object at `objectPath`, made where it is missing.
inline nlohmann::json& ObjectIn(nlohmann::json& document, std::span<const std::string> objectPath)
{
    nlohmann::json* object = &document;
    for (const std::string& step : objectPath)
        object = &(*object)[step];
    return *object;
}

// The edited text when it reads as `expected`, or the refusal. nlohmann's == and != are both false
// when one side holds a value that did not parse, so the test uses ==.
inline JsonTextEditResult ReadsAs(std::string edited, const nlohmann::json& expected)
{
    if (!(nlohmann::json::parse(std::string_view(edited).substr(BodyStart(edited)), nullptr, false) == expected))
        return Refuse(JsonTextRefusal::ResultDiffers, {}, {});
    return {std::move(edited)};
}

} // namespace JsonTextDetail

/// `text` with the member `key` of the object at `objectPath` set to `valueText`, one JSON value. A new
/// member or a missing object on the path goes after the last member, written as its neighbors; every
/// other byte stays. A refusal carries its reason (JsonTextRefusal).
inline JsonTextEditResult SetObjectMember(std::string_view text, std::span<const std::string> objectPath,
                                          std::string_view key, std::string_view valueText)
{
    using namespace JsonTextDetail;
    // The value goes in below the top level and the objects of the path.
    if (objectPath.size() + 1 + NestingDepth(valueText) > kEditNestingLimit)
        return Refuse(JsonTextRefusal::TooDeep, {}, {});
    nlohmann::json expected;
    if (JsonTextEditResult parsed = ParseText(text, expected); !parsed)
        return parsed;
    std::string edited(text);
    ObjectSpan object;
    JsonTextEditResult read = ReadObjectAt(edited, objectPath, object);
    while (read.Refusal == JsonTextRefusal::ObjectMissing)
    {
        ObjectSpan parent;
        ReadObjectAt(edited, read.ObjectPath, parent);
        InsertMember(edited, parent, read.Key, "{}");
        read = ReadObjectAt(edited, objectPath, object);
    }
    if (!read)
        return read;
    if (const MemberSpan* member = FindMember(object, key))
        edited.replace(member->ValueBegin, member->End - member->ValueBegin, valueText);
    else
        InsertMember(edited, object, key, valueText);

    ObjectIn(expected, objectPath)[std::string(key)] = nlohmann::json::parse(valueText, nullptr, false);
    return ReadsAs(std::move(edited), expected);
}

/// `text` without the members that `memberKeys` name in the object at `objectPath`. Each removed member
/// takes one separator with it; every other byte stays. A refusal carries its reason (JsonTextRefusal).
inline JsonTextEditResult RemoveObjectMembers(std::string_view text, std::span<const std::string> objectPath,
                                              std::span<const std::string> memberKeys)
{
    using namespace JsonTextDetail;
    nlohmann::json expected;
    if (JsonTextEditResult parsed = ParseText(text, expected); !parsed)
        return parsed;
    ObjectSpan object;
    if (JsonTextEditResult read = ReadObjectAt(text, objectPath, object); !read)
        return read;
    const std::vector<MemberSpan>& members = object.Members;
    std::vector<size_t> kept;
    for (size_t index = 0; index < members.size(); ++index)
        if (std::find(memberKeys.begin(), memberKeys.end(), members[index].Key) == memberKeys.end())
            kept.push_back(index);
    if (kept.size() == members.size())
        return {std::string(text)};

    // A kept member keeps its text. Between two kept members stays the text that came before the
    // second in the input; around them, the text after the opening brace and before the closing one.
    std::string edited(text.substr(0, object.Open + 1));
    if (!kept.empty())
    {
        edited += text.substr(object.Open + 1, members.front().Begin - object.Open - 1);
        for (size_t position = 0; position < kept.size(); ++position)
        {
            const MemberSpan& member = members[kept[position]];
            if (position > 0)
            {
                const MemberSpan& previous = members[kept[position] - 1];
                edited += text.substr(previous.End, member.Begin - previous.End);
            }
            edited += text.substr(member.Begin, member.End - member.Begin);
        }
        edited += text.substr(members.back().End, object.Close - members.back().End);
    }
    edited += text.substr(object.Close);

    nlohmann::json& editedObject = ObjectIn(expected, objectPath);
    for (const std::string& key : memberKeys)
        editedObject.erase(key);
    return ReadsAs(std::move(edited), expected);
}

/// The refusal of `result` as a clause of a message that names its key and object, such as
/// `the key "roughness" is written twice in "properties"`. Empty when the edit is done.
inline std::string DescribeRefusal(const JsonTextEditResult& result)
{
    std::string dotted;
    for (const std::string& step : result.ObjectPath)
        dotted += (dotted.empty() ? "" : ".") + step;
    const std::string where = result.ObjectPath.empty() ? "at the top level" : "in " + Quoted(dotted);
    const std::string key = Quoted(result.Key);
    switch (result.Refusal)
    {
    case JsonTextRefusal::None:
        return {};
    case JsonTextRefusal::NotJson:
        return result.ParseError.empty() ? "the text does not hold an object at its top level"
                                         : "the text is not valid JSON (" + result.ParseError + ")";
    case JsonTextRefusal::TooDeep:
        return "the text nests objects and arrays more than " + std::to_string(kEditNestingLimit) + " levels deep";
    case JsonTextRefusal::ObjectMissing:
        return "there is no key " + key + " " + where;
    case JsonTextRefusal::NotAnObject:
        return "the key " + key + " " + where + " does not hold an object";
    case JsonTextRefusal::KeyWrittenTwice:
        return "the key " + key + " is written twice " + where;
    case JsonTextRefusal::ResultDiffers:
        return "the edit would change more of the text than the edited value";
    }
    return {};
}

} // namespace GameEngine::Serialization
