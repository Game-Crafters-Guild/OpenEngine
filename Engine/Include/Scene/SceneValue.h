#pragma once

#include "Types/StringUtils.h"

#include <charconv>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::Math
{
template <std::uint8_t N>
struct CurveBase;
using Curve = CurveBase<32>;
} // namespace GameEngine::Math

namespace GameEngine::Mathematics
{
struct WorldPosition;
} // namespace GameEngine::Mathematics

namespace GameEngine::Scene
{

enum class SceneValueKind
{
    Bool,
    Int,
    Float,
    String,
    Tuple,
    Array,
    FileRef,     // @"path"
    ResourceRef, // #id
    EntityRef,   // $id
    GuidRef,     // &{guid}
    AssetRef,    // [path="<p>" guid="<g>"] — either field may be omitted, at least one required
    Identifier   // bare identifier
};

struct SceneValue
{
    SceneValueKind Kind = SceneValueKind::Identifier;

    bool BoolValue = false;
    long long IntValue = 0;
    double FloatValue = 0.0;
    std::string StringValue;       // String / Identifier / FileRef / ResourceRef / EntityRef / GuidRef payload
    // Tuple / Array elements. AssetRef stores Items[0]=FileRef(path) and
    // Items[1]=GuidRef(guid) — consumers should use AssetRefPath /
    // AssetRefGuid below rather than indexing this directly.
    std::vector<SceneValue> Items;
};

// Accessors for SceneValueKind::AssetRef. Asset references are encoded as
// `[path="..." guid="..."]`; either field may be empty but at least one is
// non-empty (the parser rejects fully-empty AssetRefs). Both helpers return
// an empty string_view when the value is not an AssetRef so callers can
// branch on `Kind` once and read both fields without re-checking.
std::string_view AssetRefPath(const SceneValue& v);
std::string_view AssetRefGuid(const SceneValue& v);

struct Float3
{
    float X = 0, Y = 0, Z = 0;
};

struct Float4
{
    float X = 0, Y = 0, Z = 0, W = 1;
};

// True for canonical GUID text — 8-4-4-4-12 lowercase/uppercase hex, the form
// GUID::ToString emits. GUID's string constructor accepts anything and silently
// yields a NULL guid on garbage, so schema parsers gate on this first to reject a
// malformed reference instead of quietly clearing the field.
bool IsGuidText(std::string_view s);

// Why a decimal-integer token was refused. OutOfRange separates "this is not an integer" from
// "this is an integer the destination cannot hold" — different things to tell the user.
enum class IntegerTokenResult
{
    Ok,
    Malformed,
    OutOfRange
};

// `text` without scene whitespace at either end: space, tab, CR and LF only, compared by value, so a vertical tab or a
// form feed stays in any locale. LF belongs here as much as CR does: a value read from a CRLF file, or the last one
// before the terminator, arrives with its line ending attached.
inline std::string_view TrimSceneWhitespace(std::string_view text) noexcept
{
    return TrimAnyOfView(text, " \t\r\n");
}

// The scene grammar for a decimal integer: scene whitespace around it, one optional '+' (or '-' for a signed T), then
// decimal digits only, read in T's own type. `value` is written only on Ok. Inline, so a native package instantiates
// it for any integral T.
template <class T>
inline IntegerTokenResult ParseIntegerToken(std::string_view text, T& value)
{
    text = TrimSceneWhitespace(text);
    // from_chars leaves '+' out of its grammar; scene decimal integers have always accepted one.
    if (!text.empty() && text.front() == '+')
    {
        text.remove_prefix(1);
        // One sign only — from_chars would read the remainder of "+-1" as -1.
        if (!text.empty() && (text.front() == '+' || text.front() == '-'))
            return IntegerTokenResult::Malformed;
    }
    if (text.empty())
        return IntegerTokenResult::Malformed;

    T parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed, 10);
    if (error == std::errc::result_out_of_range)
        return IntegerTokenResult::OutOfRange;
    if (error != std::errc{} || end != text.data() + text.size())
        return IntegerTokenResult::Malformed;
    value = parsed;
    return IntegerTokenResult::Ok;
}

// Read a scene decimal-integer token into `out` via ParseIntegerToken, writing a human-readable
// error to `outError` when refused. Shared by scene schemas so every integer field agrees on the
// same grammar and destination bounds.
template <class T>
inline bool ParseInteger(std::string_view text, T& out, std::string* outError = nullptr)
{
    switch (ParseIntegerToken(text, out))
    {
    case IntegerTokenResult::Ok:
        return true;
    case IntegerTokenResult::OutOfRange:
        if (outError)
            *outError = "Integer value out of range";
        return false;
    case IntegerTokenResult::Malformed:
        break;
    }
    if (outError)
        *outError = "Expected an integer value";
    return false;
}

// Read an integer from a parsed SceneValue: an Int, or any negative-zero float, which reads as 0.
// Any other float is refused and `out` is not changed.
bool TryReadIntValue(const SceneValue& value, long long& out);

// Parse helpers for the INI-style scene schema.
/// The text of a value that FormatQuoted writes: `"..."` holds it as it is, and in `e"..."` a backslash is an escape
/// (FormatEscaped). A refusal leaves `out` unchanged, and `outError` says why.
bool ParseQuotedString(std::string_view s, std::string& out, std::string* outError = nullptr);
/// Reads one FormatEscaped text from the front of `text` into `out`, and leaves in `text` what comes after its closing
/// quote. Refuses a missing quote and each other escape: `out` is then unchanged, and `outError` says why.
bool TakeEscaped(std::string_view& text, std::string& out, std::string* outError = nullptr);
/// Reads `text`, which is one FormatEscaped text and nothing more, as TakeEscaped does.
bool ParseEscaped(std::string_view text, std::string& out, std::string* outError = nullptr);
/// The whole token (spaces around it are trimmed) is a decimal number that rounds to a finite float, read the same
/// on every platform: no hex, no text after the number. The non-finite words the writer gives also read
/// (ParseNonFiniteWord, Types/ParseNumber.h). A refusal leaves `out` unchanged and writes a message to `outError`
/// when provided.
bool ParseFloat(std::string_view s, float& out, std::string* outError = nullptr);
/// Refuse a non-finite float with the one error message and leave `out` unchanged; otherwise clamp `value`
/// to [minValue, maxValue] (requires `minValue <= maxValue`, the `std::clamp` precondition) and store it
/// in `out`. Shared by reflected and hand-written schemas so a declared load range never admits NaN or
/// infinity.
bool ClampFiniteFloat(float value, float& out, float minValue, float maxValue, std::string* outError = nullptr);
/// Parse a float via ParseFloat and apply ClampFiniteFloat to [minValue, maxValue]. Refusal leaves `out`
/// unchanged.
bool ParseClampedFloat(std::string_view s, float& out, float minValue, float maxValue,
                       std::string* outError = nullptr);
/// Parse a float via ParseFloat and refuse any non-finite value via ClampFiniteFloat (full finite float range).
/// Used where bounds are applied by a separate pass (such as ClampFields) or a domain check. Refusal leaves
/// `out` unchanged.
bool ParseFiniteFloat(std::string_view s, float& out, std::string* outError = nullptr);
/// "(x, y, z)": each part is read as ParseFloat reads a token.
bool ParseFloat3(std::string_view s, Float3& out);
/// "(x, y, z, w)": each part is read as ParseFloat reads a token.
bool ParseFloat4(std::string_view s, Float4& out);
/// "(a, b, ...)" with exactly `out.size()` parts, each read as ParseFloat reads a token. False when the count differs
/// or a part does not read; `out` is then unspecified.
bool ParseFloatTuple(std::string_view s, std::span<float> out);
/// "(x, y, z)" read in double, each part by ParseFloat's rule in a double's range: a position keeps every digit the
/// scene text holds.
bool ParseWorldPosition(std::string_view s, Mathematics::WorldPosition& out);
/// Reads a parsed tuple of exactly three numbers, each an Int or a Float item, as a world position in double.
/// Returns false and leaves `out` unchanged for a value that is not a tuple, another item count, an item that
/// is not a number, or an axis that is not finite.
bool ReadWorldPosition(const SceneValue& tuple, Mathematics::WorldPosition& out);

/// Parse a generic value of the scene schema: bool, a number, where negative zero and the
/// non-finite spellings emitted by the writer read as the float kind, string, tuple, array,
/// asset reference, or bare identifier. Refuses tuples and arrays in each other deeper than 32.
bool ParseValue(std::string_view s, SceneValue& out, std::string* outError = nullptr);
/// The items of a list value "[a, b, ...]" as trimmed views into `s`, split at each comma outside quotes,
/// parentheses and brackets; "[]" gives no item, and an empty item stays in the list. False when `s` is not in
/// brackets.
bool SplitListItems(std::string_view s, std::vector<std::string_view>& outItems);
// True when `s` is a non-empty scene identifier (ASCII alphanumeric, '_', '-', '.'), without trimming.
bool IsIdentifier(std::string_view s);
bool ParseIdentifier(std::string_view s, std::string& out);

/// `s` as a text value that stays on its line: `"..."` holds it as it is, a backslash or a quote included. A text with
/// a line feed or a carriage return is `e"..."`, the mark and FormatEscaped.
std::string FormatQuoted(std::string_view s);
/// `text` in quotes, with \\ for a backslash, \" for a quote, \n for a line feed and \r for a carriage return.
std::string FormatEscaped(std::string_view text);
// Shortest round-trip form (std::to_chars): exact on reload, unlike ostream's 6-significant-digit
// default. The one scalar float serializer the scene schemas share with FormatFloat2/3/4.
std::string FormatFloat(float value);
std::string FormatFloat2(float x, float y);
std::string FormatFloat3(float x, float y, float z);
std::string FormatFloat4(float x, float y, float z, float w);
// "(a, b, ...)": each value as FormatFloat writes it.
std::string FormatFloatTuple(std::span<const float> values);
// "(x, y, z)" in the shortest form that reads back as the same doubles.
std::string FormatWorldPosition(const Mathematics::WorldPosition& position);

// A Math::Curve as one line of text, every field of every key: "t,v,inTan,outTan,interp,mode" per
// key, keys separated by ';'. The one format for a curve whose keys may be Smooth, with tangents
// (ValueCurve's shape, the sky's sun illuminance curve, a Day Cycle profile's tracks).
std::string FormatCurveKeys(const Math::Curve& curve);
// Parse FormatCurveKeys' line back into a curve. Missing trailing fields of a key read 0 / Linear /
// Auto, so the compact "time,value;..." form reads as Linear keys. An empty or garbage line gives an
// empty curve; the caller picks its own default for that. Keys are inserted in time order.
Math::Curve ParseCurveKeys(std::string_view value);

// Format an asset reference. Either argument may be empty; at least one
// must be non-empty. Output forms:
//   [path="<p>" guid="<g>"]  — both present
//   [guid="<g>"]              — guid only, also for a path with a quotation mark or a
//                               control character: the quoted form cannot hold it, and a
//                               load finds the asset by the guid
//   [path="<p>"]              — path only
std::string FormatAssetRef(std::string_view path, std::string_view guid);

} // namespace GameEngine::Scene

