#include "Scene/SceneValue.h"

#include "Mathematics/Curve.h"
#include "Mathematics/WorldPosition.h"
#include "QuoteScan.h"
#include "SceneSectionHeader.h"
#include "Types/FormatNumber.h"
#include "Types/InlineVector.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <format>
#include <limits>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{
namespace
{
// The parts of a tuple or list value, as views into its text. A tuple of up to four parts stays
// inside the vector; a longer one, such as a Transform basis, takes one heap block.
using ValueParts = InlineVector<std::string_view, 4>;

static bool SplitCsvTuple(std::string_view inner, ValueParts& outParts)
{
    outParts.Clear();
    std::string_view s = inner;
    while (true)
    {
        const size_t comma = s.find(',');
        if (comma == std::string_view::npos)
        {
            outParts.PushBack(TrimSceneWhitespace(s));
            break;
        }
        outParts.PushBack(TrimSceneWhitespace(s.substr(0, comma)));
        s = s.substr(comma + 1);
    }
    return !outParts.Empty();
}

static bool IsIdentChar(char c)
{
    return IsAsciiAlphanumeric(c) || c == '_' || c == '-' || c == '.';
}

// The place of the first character of `stops` in `text`, from `start` on, that is in no text, parentheses or brackets.
size_t FindTopLevel(std::string_view text, std::string_view stops, size_t start)
{
    QuoteScan quotes(text);
    int depthParen = 0;
    int depthBracket = 0;
    for (size_t i = start; i < text.size(); ++i)
    {
        if (quotes.IsInText(i))
            continue;
        const char c = text[i];
        if (c == '(') { ++depthParen; continue; }
        if (c == ')') { --depthParen; continue; }
        if (c == '[') { ++depthBracket; continue; }
        if (c == ']') { --depthBracket; continue; }
        if (depthParen == 0 && depthBracket == 0 && stops.find(c) != std::string_view::npos)
            return i;
    }
    return std::string_view::npos;
}

void SplitTopLevelList(std::string_view inner, ValueParts& outParts)
{
    outParts.Clear();
    inner = TrimSceneWhitespace(inner);
    if (inner.empty())
        return;

    size_t start = 0;
    size_t comma = FindTopLevel(inner, ",", start);
    while (comma != std::string_view::npos)
    {
        outParts.PushBack(TrimSceneWhitespace(inner.substr(start, comma - start)));
        start = comma + 1;
        comma = FindTopLevel(inner, ",", start);
    }
    outParts.PushBack(TrimSceneWhitespace(inner.substr(start)));
}

bool Refuse(std::string* outError, std::string_view why)
{
    if (outError)
        *outError = why;
    return false;
}

// The most lists and tuples that can be in each other: each one more takes a part of the stack of the reader.
constexpr int kMaxNestedLists = 32;

bool ParseNestedValue(std::string_view s, SceneValue& out, int depth, std::string* outError);

// Reads the items of the list or tuple `inner`, without its brackets, into `out`. An empty item gives none. `depth`
// lists are around it, and the message of a refusal names the outermost one as `kind`.
bool ParseItems(std::string_view inner, std::string_view kind, SceneValue& out, int depth, std::string* outError)
{
    if (depth >= kMaxNestedLists)
        return Refuse(outError, std::format("more than {} lists are in each other; write a value with fewer brackets",
                                            kMaxNestedLists));
    ValueParts parts;
    SplitTopLevelList(inner, parts);
    out.Items.clear();
    out.Items.reserve(parts.Size());
    for (const std::string_view part : parts)
    {
        if (part.empty())
            continue;
        SceneValue item{};
        std::string error;
        if (!ParseNestedValue(part, item, depth + 1, &error))
            return Refuse(outError, depth == 0 ? std::format("Invalid {} element: {}", kind, error) : error);
        out.Items.push_back(std::move(item));
    }
    return true;
}
} // namespace

bool IsGuidText(std::string_view s)
{
    constexpr size_t kGuidTextLength = 36; // 32 hex digits + 4 dashes
    if (s.size() != kGuidTextLength)
        return false;
    for (size_t i = 0; i < kGuidTextLength; ++i)
    {
        const char c = s[i];
        if (i == 8 || i == 13 || i == 18 || i == 23)
        {
            if (c != '-')
                return false;
        }
        else if (!std::isxdigit(static_cast<unsigned char>(c)))
        {
            return false;
        }
    }
    return true;
}

bool TryReadIntValue(const SceneValue& value, long long& out)
{
    if (value.Kind == SceneValueKind::Int)
    {
        out = value.IntValue;
        return true;
    }
    if (value.Kind == SceneValueKind::Float && value.FloatValue == 0.0 && std::signbit(value.FloatValue))
    {
        out = 0;
        return true;
    }
    return false;
}

bool ParseQuotedString(std::string_view s, std::string& out, std::string* outError)
{
    s = TrimSceneWhitespace(s);
    if (s.starts_with(kEscapedTextStart))
        return ParseEscaped(s.substr(1), out, outError);
    if (s.size() < 2 || s.front() != '"' || s.back() != '"')
        return Refuse(outError, "Expected a text in double quotes");
    out.assign(s.substr(1, s.size() - 2));
    return true;
}

bool TakeEscaped(std::string_view& text, std::string& out, std::string* outError)
{
    const std::string_view quoted = TrimSceneWhitespace(text);
    if (!quoted.starts_with('"'))
        return Refuse(outError, "A text must be in double quotes");
    std::string read;
    for (size_t i = 1; i < quoted.size(); ++i)
    {
        const char c = quoted[i];
        if (c == '"')
        {
            text = quoted.substr(i + 1);
            out = std::move(read);
            return true;
        }
        if (c != '\\')
        {
            read.push_back(c);
            continue;
        }
        if (++i == quoted.size())
            break;
        switch (quoted[i])
        {
        case '\\': read.push_back('\\'); break;
        case '"': read.push_back('"'); break;
        case 'n': read.push_back('\n'); break;
        case 'r': read.push_back('\r'); break;
        default: return Refuse(outError, "A text has an unknown escape; only \\\\ \\\" \\n \\r are read");
        }
    }
    return Refuse(outError, "A text has no closing quote; write a quote inside it as \\\"");
}

bool ParseEscaped(std::string_view text, std::string& out, std::string* outError)
{
    std::string read;
    if (!TakeEscaped(text, read, outError))
        return false;
    if (!text.empty())
        return Refuse(outError, "A text has more after its closing quote; write a quote inside it as \\\"");
    out = std::move(read);
    return true;
}

// The whole token is the number, read the same way on every platform and in every locale. The words the writer
// gives a value that is not finite (ParseNonFiniteWord) read too, so every tuple the engine writes loads.
bool ParseFloat(std::string_view s, float& out, std::string* outError)
{
    const std::string_view token = TrimSceneWhitespace(s);
    double nonFinite = 0.0;
    if (ParseNonFiniteWord(token, nonFinite))
    {
        out = static_cast<float>(nonFinite);
        return true;
    }
    if (ParseStrictDecimalFloat(token, out))
        return true;
    if (outError)
        *outError = "Expected a numeric value";
    return false;
}

bool ClampFiniteFloat(float value, float& out, float minValue, float maxValue, std::string* outError)
{
    if (!std::isfinite(value))
    {
        if (outError)
            *outError = "Expected a finite number";
        return false;
    }
    out = std::clamp(value, minValue, maxValue);
    return true;
}

bool ParseClampedFloat(std::string_view s, float& out, float minValue, float maxValue, std::string* outError)
{
    float parsed = 0.0f;
    if (!ParseFloat(s, parsed, outError))
        return false;
    return ClampFiniteFloat(parsed, out, minValue, maxValue, outError);
}

bool ParseFiniteFloat(std::string_view s, float& out, std::string* outError)
{
    return ParseClampedFloat(s, out, std::numeric_limits<float>::lowest(), std::numeric_limits<float>::max(), outError);
}

bool ParseFloat3(std::string_view s, Float3& out)
{
    s = TrimSceneWhitespace(s);
    if (s.size() < 5 || s.front() != '(' || s.back() != ')')
        return false;
    const std::string_view inner = s.substr(1, s.size() - 2);
    ValueParts parts;
    SplitCsvTuple(inner, parts);
    if (parts.Size() != 3)
        return false;
    return ParseFloat(parts[0], out.X) && ParseFloat(parts[1], out.Y) && ParseFloat(parts[2], out.Z);
}

bool ParseFloat4(std::string_view s, Float4& out)
{
    s = TrimSceneWhitespace(s);
    if (s.size() < 7 || s.front() != '(' || s.back() != ')')
        return false;
    const std::string_view inner = s.substr(1, s.size() - 2);
    ValueParts parts;
    SplitCsvTuple(inner, parts);
    if (parts.Size() != 4)
        return false;
    return ParseFloat(parts[0], out.X) && ParseFloat(parts[1], out.Y) && ParseFloat(parts[2], out.Z) && ParseFloat(parts[3], out.W);
}

bool ParseFloatTuple(std::string_view s, std::span<float> out)
{
    s = TrimSceneWhitespace(s);
    if (s.size() < 2 || s.front() != '(' || s.back() != ')')
        return false;
    ValueParts parts;
    SplitCsvTuple(s.substr(1, s.size() - 2), parts);
    if (parts.Size() != out.size())
        return false;
    for (std::size_t index = 0; index < out.size(); ++index)
    {
        if (!ParseFloat(parts[index], out[index]))
            return false;
    }
    return true;
}

bool IsIdentifier(std::string_view s)
{
    if (s.empty())
        return false;
    for (char c : s)
    {
        if (!IsIdentChar(c))
            return false;
    }
    return true;
}

bool ParseIdentifier(std::string_view s, std::string& out)
{
    s = TrimSceneWhitespace(s);
    if (!IsIdentifier(s))
        return false;
    out.assign(s);
    return true;
}

static bool ParseInt64(std::string_view s, long long& out)
{
    std::int64_t v = 0;
    if (ParseIntegerToken(s, v) != IntegerTokenResult::Ok)
        return false;
    out = v;
    return true;
}

// The whole token is the number: "0.25,1.4" is a list, not 0.25. Read as ParseFloat reads.
static bool ParseDouble(std::string_view s, double& out)
{
    const std::string_view token = TrimSceneWhitespace(s);
    return ParseNonFiniteWord(token, out) || ParseStrictDecimal(token, out);
}

bool ParseWorldPosition(std::string_view s, Mathematics::WorldPosition& out)
{
    s = TrimSceneWhitespace(s);
    if (s.size() < 5 || s.front() != '(' || s.back() != ')')
        return false;
    ValueParts parts;
    SplitCsvTuple(s.substr(1, s.size() - 2), parts);
    if (parts.Size() != 3)
        return false;
    return ParseDouble(parts[0], out.X) && ParseDouble(parts[1], out.Y) && ParseDouble(parts[2], out.Z);
}

// The value of an Int or a Float item; false for another kind or a value that is not finite.
static bool ReadFiniteNumber(const SceneValue& item, double& out)
{
    if (item.Kind == SceneValueKind::Int)
        out = static_cast<double>(item.IntValue);
    else if (item.Kind == SceneValueKind::Float)
        out = item.FloatValue;
    else
        return false;
    return std::isfinite(out);
}

bool ReadWorldPosition(const SceneValue& tuple, Mathematics::WorldPosition& out)
{
    if (tuple.Kind != SceneValueKind::Tuple || tuple.Items.size() != 3)
        return false;
    Mathematics::WorldPosition read;
    if (!ReadFiniteNumber(tuple.Items[0], read.X) || !ReadFiniteNumber(tuple.Items[1], read.Y) ||
        !ReadFiniteNumber(tuple.Items[2], read.Z))
        return false;
    out = read;
    return true;
}

bool ParseValue(std::string_view s, SceneValue& out, std::string* outError)
{
    return ParseNestedValue(s, out, 0, outError);
}

namespace
{
// Reads one value that `depth` lists and tuples are around.
bool ParseNestedValue(std::string_view s, SceneValue& out, int depth, std::string* outError)
{
    s = TrimSceneWhitespace(s);
    if (s.empty())
    {
        if (outError)
            *outError = "Empty value";
        return false;
    }

    // String
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
    {
        out.Kind = SceneValueKind::String;
        if (!ParseQuotedString(s, out.StringValue))
        {
            if (outError)
                *outError = "Invalid quoted string";
            return false;
        }
        return true;
    }
    if (s.starts_with(kEscapedTextStart))
    {
        out.Kind = SceneValueKind::String;
        return ParseEscaped(s.substr(1), out.StringValue, outError);
    }

    // Bool
    if (s == "true" || s == "false")
    {
        out.Kind = SceneValueKind::Bool;
        out.BoolValue = (s == "true");
        return true;
    }

    // Guid ref: &{...}
    if (s.size() >= 4 && s[0] == '&' && s[1] == '{' && s.back() == '}')
    {
        out.Kind = SceneValueKind::GuidRef;
        out.StringValue.assign(s.substr(2, s.size() - 3));
        return true;
    }

    // Bare GUID token: the sigil-free 8-4-4-4-12 form the debug server's set_component
    // hands a schema (it renders a JSON string as raw text). Must precede the number and
    // identifier fallbacks below, which would otherwise land every GUID shape as a bare
    // Identifier — something the schemas must then reject rather than resolve.
    if (IsGuidText(s))
    {
        out.Kind = SceneValueKind::GuidRef;
        out.StringValue.assign(s);
        return true;
    }

    // File ref: @"path"
    if (s.size() >= 2 && s[0] == '@')
    {
        if (s[1] != '"')
        {
            if (outError)
                *outError = "File ref must be @\"path\"";
            return false;
        }
        out.Kind = SceneValueKind::FileRef;
        std::string path;
        if (!ParseQuotedString(s.substr(1), path))
        {
            if (outError)
                *outError = "Invalid file ref";
            return false;
        }
        out.StringValue = std::move(path);
        return true;
    }

    // Resource ref: #id
    if (s.size() >= 2 && s[0] == '#')
    {
        out.Kind = SceneValueKind::ResourceRef;
        std::string id;
        if (!ParseIdentifier(s.substr(1), id))
        {
            if (outError)
                *outError = "Invalid resource ref";
            return false;
        }
        out.StringValue = std::move(id);
        return true;
    }

    // Entity ref: $id
    if (s.size() >= 2 && s[0] == '$')
    {
        out.Kind = SceneValueKind::EntityRef;
        std::string id;
        if (!ParseIdentifier(s.substr(1), id))
        {
            if (outError)
                *outError = "Invalid entity ref";
            return false;
        }
        out.StringValue = std::move(id);
        return true;
    }

    // Tuple: (a, b, ...)
    if (s.size() >= 2 && s.front() == '(' && s.back() == ')')
    {
        out.Kind = SceneValueKind::Tuple;
        return ParseItems(s.substr(1, s.size() - 2), "tuple", out, depth, outError);
    }

    // Bracket form — disambiguate AssetRef from Array.
    // AssetRef:  [path="..." guid="..."]   (whitespace-separated key="quoted" pairs)
    // Array:     [a, b, ...]               (comma-separated values)
    // Tell them apart by looking for `=` before any unquoted top-level `,`.
    if (s.size() >= 2 && s.front() == '[' && s.back() == ']')
    {
        const std::string_view inner = TrimSceneWhitespace(s.substr(1, s.size() - 2));
        const size_t separator = FindTopLevel(inner, "=,", 0);
        if (separator != std::string_view::npos && inner[separator] == '=')
        {
            // AssetRef: parse "key=\"value\"" pairs separated by whitespace.
            // Recognized keys: "path", "guid".  Unknown keys are an error.
            // Stored as items[0]=FileRef(path), items[1]=GuidRef(guid). Either
            // entry may be empty; at least one must be non-empty.
            out.Kind = SceneValueKind::AssetRef;
            out.Items.clear();
            out.Items.resize(2);
            out.Items[0].Kind = SceneValueKind::FileRef;
            out.Items[1].Kind = SceneValueKind::GuidRef;

            size_t i = 0;
            auto skipWs = [&]() { while (i < inner.size() && (inner[i] == ' ' || inner[i] == '\t')) ++i; };
            while (i < inner.size())
            {
                skipWs();
                if (i >= inner.size())
                    break;

                // key
                const size_t keyStart = i;
                while (i < inner.size() && IsIdentChar(inner[i]))
                    ++i;
                if (i == keyStart)
                {
                    if (outError)
                        *outError = "AssetRef: expected key (path or guid)";
                    return false;
                }
                const std::string_view key = inner.substr(keyStart, i - keyStart);

                skipWs();
                if (i >= inner.size() || inner[i] != '=')
                {
                    if (outError)
                        *outError = "AssetRef: expected '=' after key '" + std::string(key) + "'";
                    return false;
                }
                ++i;
                skipWs();
                if (i >= inner.size() || inner[i] != '"')
                {
                    if (outError)
                        *outError = "AssetRef: value for '" + std::string(key) + "' must be a quoted string";
                    return false;
                }
                const size_t valStart = ++i;
                while (i < inner.size() && inner[i] != '"')
                    ++i;
                if (i >= inner.size())
                {
                    if (outError)
                        *outError = "AssetRef: unterminated quoted string for '" + std::string(key) + "'";
                    return false;
                }
                const std::string_view val = inner.substr(valStart, i - valStart);
                ++i; // past closing quote

                if (key == "path")
                    out.Items[0].StringValue.assign(val);
                else if (key == "guid")
                    out.Items[1].StringValue.assign(val);
                else
                {
                    if (outError)
                        *outError = "AssetRef: unknown key '" + std::string(key) + "' (expected path or guid)";
                    return false;
                }
            }

            if (out.Items[0].StringValue.empty() && out.Items[1].StringValue.empty())
            {
                if (outError)
                    *outError = "AssetRef: at least one of path or guid must be specified";
                return false;
            }
            return true;
        }

        // Array: [a, b, ...]
        out.Kind = SceneValueKind::Array;
        return ParseItems(inner, "array", out, depth, outError);
    }

    // Number (int/float)
    {
        double nonFinite = 0.0;
        if (ParseNonFiniteWord(s, nonFinite))
        {
            out.Kind = SceneValueKind::Float;
            out.FloatValue = nonFinite;
            return true;
        }

        bool hasDotOrExp = false;
        for (char c : s)
        {
            if (c == '.' || c == 'e' || c == 'E')
            {
                hasDotOrExp = true;
                break;
            }
        }
        if (hasDotOrExp)
        {
            double parsedFloat = 0.0;
            if (ParseDouble(s, parsedFloat))
            {
                out.Kind = SceneValueKind::Float;
                out.FloatValue = parsedFloat;
                return true;
            }
        }
        else
        {
            long long parsedInt = 0;
            if (ParseInt64(s, parsedInt))
            {
                // Keep the negative sign of -0 so float fields do not reload it as +0.
                if (parsedInt == 0 && s.front() == '-')
                {
                    out.Kind = SceneValueKind::Float;
                    out.FloatValue = -0.0;
                    return true;
                }
                out.Kind = SceneValueKind::Int;
                out.IntValue = parsedInt;
                return true;
            }
        }
    }

    // Identifier fallback
    {
        std::string id;
        if (ParseIdentifier(s, id))
        {
            out.Kind = SceneValueKind::Identifier;
            out.StringValue = std::move(id);
            return true;
        }
    }

    if (outError)
        *outError = "Unrecognized value syntax";
    return false;
}
} // namespace

bool SplitListItems(std::string_view s, std::vector<std::string_view>& outItems)
{
    outItems.clear();
    s = TrimSceneWhitespace(s);
    if (s.size() < 2 || s.front() != '[' || s.back() != ']')
        return false;
    ValueParts parts;
    SplitTopLevelList(s.substr(1, s.size() - 2), parts);
    outItems.assign(parts.begin(), parts.end());
    return true;
}

std::string FormatQuoted(std::string_view s)
{
    if (s.find_first_of("\r\n") != std::string_view::npos)
        return "e" + FormatEscaped(s);
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    out.append(s);
    out.push_back('"');
    return out;
}

std::string FormatEscaped(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (const char c : text)
    {
        switch (c)
        {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        default: out.push_back(c); break;
        }
    }
    out.push_back('"');
    return out;
}

std::string FormatFloat(float value)
{
    std::string out;
    AppendFloat(out, value);
    return out;
}

std::string FormatFloat2(float x, float y)
{
    std::string out;
    out.reserve(24);
    out.push_back('(');
    AppendFloat(out, x); out += ", ";
    AppendFloat(out, y);
    out.push_back(')');
    return out;
}

std::string FormatFloat3(float x, float y, float z)
{
    std::string out;
    out.reserve(32);
    out.push_back('(');
    AppendFloat(out, x); out += ", ";
    AppendFloat(out, y); out += ", ";
    AppendFloat(out, z);
    out.push_back(')');
    return out;
}

std::string FormatFloat4(float x, float y, float z, float w)
{
    std::string out;
    out.reserve(40);
    out.push_back('(');
    AppendFloat(out, x); out += ", ";
    AppendFloat(out, y); out += ", ";
    AppendFloat(out, z); out += ", ";
    AppendFloat(out, w);
    out.push_back(')');
    return out;
}

std::string FormatFloatTuple(std::span<const float> values)
{
    std::vector<std::string> parts;
    parts.reserve(values.size());
    for (const float value : values)
        parts.push_back(FormatFloat(value));
    return "(" + Join(parts, ", ") + ")";
}

std::string FormatWorldPosition(const Mathematics::WorldPosition& position)
{
    const std::array<std::string, 3> axes{FormatDouble(position.X), FormatDouble(position.Y),
                                          FormatDouble(position.Z)};
    return "(" + Join(axes, ", ") + ")";
}

std::string_view AssetRefPath(const SceneValue& v)
{
    if (v.Kind != SceneValueKind::AssetRef || v.Items.size() < 1)
        return {};
    return v.Items[0].StringValue;
}

std::string_view AssetRefGuid(const SceneValue& v)
{
    if (v.Kind != SceneValueKind::AssetRef || v.Items.size() < 2)
        return {};
    return v.Items[1].StringValue;
}

std::string FormatCurveKeys(const Math::Curve& curve)
{
    std::string out;
    for (uint8_t i = 0; i < curve.KeyCount; ++i)
    {
        const Math::CurveKey& k = curve.Keys[i];
        if (i > 0)
            out += ';';
        out += FormatFloat(k.Time);
        out += ',';
        out += FormatFloat(k.Value);
        out += ',';
        out += FormatFloat(k.InTangent);
        out += ',';
        out += FormatFloat(k.OutTangent);
        out += ',';
        out += std::to_string(static_cast<int>(k.Interp));
        out += ',';
        out += std::to_string(static_cast<int>(k.TangentMode));
    }
    return out;
}

Math::Curve ParseCurveKeys(std::string_view value)
{
    Math::Curve curve{};
    size_t segStart = 0;
    while (segStart <= value.size() && curve.KeyCount < Math::Curve::Capacity)
    {
        const size_t segEnd = value.find(';', segStart);
        const std::string_view seg = value.substr(
            segStart, segEnd == std::string_view::npos ? value.size() - segStart : segEnd - segStart);
        if (!seg.empty())
        {
            float fields[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
            size_t fieldStart = 0;
            for (int f = 0; f < 6; ++f)
            {
                const size_t fieldEnd = seg.find(',', fieldStart);
                const std::string_view tok = seg.substr(
                    fieldStart,
                    fieldEnd == std::string_view::npos ? seg.size() - fieldStart : fieldEnd - fieldStart);
                SceneValue parsed{};
                if (ParseValue(tok, parsed, nullptr))
                {
                    if (parsed.Kind == SceneValueKind::Float)
                        fields[f] = static_cast<float>(parsed.FloatValue);
                    else if (parsed.Kind == SceneValueKind::Int)
                        fields[f] = static_cast<float>(parsed.IntValue);
                }
                if (fieldEnd == std::string_view::npos)
                    break;
                fieldStart = fieldEnd + 1;
            }
            Math::CurveKey key;
            key.Time = fields[0];
            key.Value = fields[1];
            key.InTangent = fields[2];
            key.OutTangent = fields[3];
            constexpr float kMaxCurveInterp = static_cast<float>(Math::CurveInterp::Step);
            constexpr float kMaxTangentMode = static_cast<float>(Math::CurveTangentMode::Mirrored);
            const int interpIndex =
                std::isfinite(fields[4]) ? static_cast<int>(std::clamp(fields[4], 0.0f, kMaxCurveInterp)) : 0;
            const int tangentModeIndex =
                std::isfinite(fields[5]) ? static_cast<int>(std::clamp(fields[5], 0.0f, kMaxTangentMode)) : 0;
            key.Interp = static_cast<Math::CurveInterp>(interpIndex);
            key.TangentMode = static_cast<Math::CurveTangentMode>(tangentModeIndex);
            curve.TryInsert(key);
        }
        if (segEnd == std::string_view::npos)
            break;
        segStart = segEnd + 1;
    }
    return curve;
}

std::string FormatAssetRef(std::string_view path, std::string_view guid)
{
    if (!guid.empty() && !FitsQuotedValue(path))
        path = {};
    // Brackets + `path=""` + ` ` + `guid=""` = 22 chars; round to 24 for slack.
    constexpr size_t kAssetRefBracketOverhead = 24;
    std::string out;
    out.reserve(path.size() + guid.size() + kAssetRefBracketOverhead);
    out.push_back('[');
    bool wroteAny = false;
    if (!path.empty())
    {
        out += "path=\"";
        out += path;
        out += "\"";
        wroteAny = true;
    }
    if (!guid.empty())
    {
        if (wroteAny)
            out.push_back(' ');
        out += "guid=\"";
        out += guid;
        out += "\"";
    }
    out.push_back(']');
    return out;
}

} // namespace GameEngine::Scene

