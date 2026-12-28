#pragma once

#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Types/NearestName.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

// Reading authored JSON without throwing. A decode reports a file it cannot read by refusing it,
// with the reason, and never by throwing: the web build links without exception catching, so a
// throw there aborts the module.

namespace GameEngine::Serialization
{
/// The most bytes of authored text a refusal quotes; longer text is cut there and its length given.
inline constexpr size_t kQuotedTextLimit = 64u;

/// `text` as a JSON string literal: quoted and escaped, on one line.
inline std::string JsonStringLiteral(std::string_view text)
{
    return nlohmann::json(std::string(text)).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

/// Authored text as a refusal quotes it: a JSON string literal of at most kQuotedTextLimit bytes of
/// it, followed by its length when it is longer. A refusal never carries an unbounded or unescaped
/// excerpt of a file: a line break in it would split the log line.
inline std::string Quoted(std::string_view text)
{
    if (text.size() <= kQuotedTextLimit)
        return JsonStringLiteral(text);
    return std::format("{}... ({} bytes)", JsonStringLiteral(text.substr(0, kQuotedTextLimit)), text.size());
}

/// Whether `// ...` and `/* ... */` may stand in a JSON text.
enum class JsonComments : uint8_t
{
    Refused,
    Ignored,
};

/// Parses `text` as JSON without throwing. Returns false when it is not JSON, with `outError`
/// naming where and why ("parse error at line 3, column 7: syntax error ..."), the text it last
/// read quoted and bounded. A syntax error quotes the last bytes it read, which end where the parse
/// stopped; a number overflow quotes the start of the number.
inline bool ParseJson(std::string_view text, nlohmann::json& outDocument, std::string& outError,
                      JsonComments comments = JsonComments::Refused)
{
    const bool ignoresComments = comments == JsonComments::Ignored;
    outDocument =
        nlohmann::json::parse(text.begin(), text.end(), nullptr, /*allow_exceptions=*/false, ignoresComments);
    if (!outDocument.is_discarded())
        return true;

    // The DOM parse keeps no reason; a second pass through a SAX recorder reads it.
    class ParseErrorRecorder final : public nlohmann::json_sax<nlohmann::json>
    {
      public:
        explicit ParseErrorRecorder(std::string_view text) : m_Text(text) {}
        bool null() override { return true; }
        bool boolean(bool) override { return true; }
        bool number_integer(number_integer_t) override { return true; }
        bool number_unsigned(number_unsigned_t) override { return true; }
        bool number_float(number_float_t, const string_t&) override { return true; }
        bool string(string_t&) override { return true; }
        bool binary(binary_t&) override { return true; }
        bool start_object(std::size_t) override { return true; }
        bool key(string_t&) override { return true; }
        bool end_object() override { return true; }
        bool start_array(std::size_t) override { return true; }
        bool end_array() override { return true; }
        bool parse_error(std::size_t position, const std::string& lastToken,
                         const nlohmann::detail::exception& error) override
        {
            // what() starts with a bracketed id, such as "[json.exception.parse_error.101] " or
            // "[json.exception.out_of_range.406] "; the id means nothing to an author.
            std::string_view message = error.what();
            const size_t idEnd = message.find("] ");
            if (idEnd != std::string_view::npos)
                message.remove_prefix(idEnd + 2);
            Error = BoundToken(message, lastToken);
            // A number overflow names no place; `position` is one past the number.
            constexpr std::string_view kPlace = "parse error at line ";
            if (!Error.starts_with(kPlace))
                Error = std::format("{}{}: {}", kPlace, Place(position), Error);
            return false;
        }
        std::string Error;

      private:
        // `token` as Quoted() quotes it, but a long token keeps its last bytes. The last-read token
        // starts at the last string or number and ends at the byte where the parse stopped.
        static std::string QuotedEnd(std::string_view token)
        {
            if (token.size() <= kQuotedTextLimit)
                return JsonStringLiteral(token);
            return std::format("...{} ({} bytes)", JsonStringLiteral(token.substr(token.size() - kQuotedTextLimit)),
                               token.size());
        }

        // `message` with the token that it quotes whole bounded: the last-read token by its end, an
        // overflowing number by its start. The token of an unterminated string runs to the end of the text.
        static std::string BoundToken(std::string_view message, std::string_view token)
        {
            constexpr std::string_view kLastRead = "; last read: '";
            constexpr std::array<std::string_view, 2> kLeadIns = {kLastRead, "number overflow parsing '"};
            for (const std::string_view leadIn : kLeadIns)
            {
                const size_t at = message.find(leadIn);
                if (at == std::string_view::npos)
                    continue;
                const size_t tokenBegin = at + leadIn.size();
                const size_t tokenEnd = tokenBegin + token.size();
                if (message.substr(tokenBegin, token.size()) != token || message.substr(tokenEnd, 1) != "'")
                    continue;
                const std::string quoted = leadIn == kLastRead ? QuotedEnd(token) : Quoted(token);
                return std::format("{}{}{}", message.substr(0, tokenBegin - 1), quoted, message.substr(tokenEnd + 1));
            }
            return std::string(message);
        }

        // "<line>, column <column>" of the byte `position` of the text, counted as the parser counts:
        // lines from 1, and the column as the bytes read on that line.
        std::string Place(size_t position) const
        {
            const std::string_view read = m_Text.substr(0, position);
            const size_t lineBreak = read.rfind('\n');
            const size_t lineStart = lineBreak == std::string_view::npos ? 0 : lineBreak + 1;
            return std::format("{}, column {}", std::count(read.begin(), read.end(), '\n') + 1,
                               read.size() - lineStart);
        }

        std::string_view m_Text;
    };
    ParseErrorRecorder recorder(text);
    nlohmann::json::sax_parse(text.begin(), text.end(), &recorder, nlohmann::json::input_format_t::json,
                              /*strict=*/true, ignoresComments);
    outError = recorder.Error.empty() ? std::string("the text is not JSON") : std::move(recorder.Error);
    outDocument = nlohmann::json();
    return false;
}

/// The first key written twice in one object of `text`, or empty. JSON leaves a repeated key to the
/// reader, which keeps the last; a format that refuses it loses no definition unseen.
inline std::string FirstRepeatedKey(std::string_view text)
{
    std::vector<std::vector<std::string>> objects;
    std::string repeated;
    const auto callback = [&](int, nlohmann::json::parse_event_t event, nlohmann::json& parsed) {
        if (event == nlohmann::json::parse_event_t::object_start)
            objects.emplace_back();
        else if (event == nlohmann::json::parse_event_t::object_end && !objects.empty())
            objects.pop_back();
        else if (event == nlohmann::json::parse_event_t::key && !objects.empty() && repeated.empty())
        {
            const std::string key = parsed.get<std::string>();
            std::vector<std::string>& seen = objects.back();
            if (std::find(seen.begin(), seen.end(), key) != seen.end())
                repeated = key;
            seen.push_back(key);
        }
        return true;
    };
    // Only the callback is wanted. GCC does not let a void cast drop a warn_unused_result value.
    std::ignore = nlohmann::json::parse(text, callback, false);
    return repeated;
}

/// Whether a reader refuses an absent field (Required) or gives the caller's fallback (Optional).
/// Use Required for a field that has no correct default, such as a position in a save file.
enum class FieldPresence : uint8_t
{
    Optional,
    Required,
};

/**
 * @brief Reads the fields of JSON objects into C++ values without throwing.
 *
 * A value the field cannot hold is refused: the field keeps its value, and the first refusal is
 * kept for the caller to report ("'globals.maxDistance' is a string; write it as a number").
 * Strings take strings, booleans take true or false, integers take JSON integers, written with no
 * decimal point or exponent, within the type's range, and floating-point fields take JSON numbers
 * that round to a finite value.
 */
class JsonFieldReader
{
  public:
    /// Field names in refusals start with `context` ("elements[2].").
    void SetContext(std::string context) { m_Context = std::move(context); }

    /// Reads field `key` of `object` into `out` when it is present. `object` itself is refused
    /// when it is not a JSON object.
    template <typename T>
    void Read(const nlohmann::json& object, std::string_view key, T& out)
    {
        if (!object.is_object())
        {
            Refuse(std::format("{} is {}; write it as an object", ContextName(), DescribeJsonValue(object)));
            return;
        }
        const auto field = object.find(key);
        if (field != object.end())
            ReadValue(*field, key, out);
    }

    /// Reads `value` into `out`; a refusal names it `name` after the context.
    template <typename T>
    void ReadValue(const nlohmann::json& value, std::string_view name, T& out)
    {
        if constexpr (std::is_same_v<T, std::string>)
        {
            if (value.is_string())
                out = value.get_ref<const std::string&>();
            else
                RefuseValue(value, name, "a string");
        }
        else if constexpr (std::is_same_v<T, bool>)
        {
            if (value.is_boolean())
                out = value.get<bool>();
            else
                RefuseValue(value, name, "true or false");
        }
        else if constexpr (std::is_floating_point_v<T>)
        {
            if (!value.is_number())
            {
                RefuseValue(value, name, "a number");
                return;
            }
            const double number = value.get<double>();
            if constexpr (std::is_same_v<T, float>)
            {
                if (RoundsToFiniteFloat(number))
                    out = static_cast<float>(number);
                else
                    RefuseNumber(value, name, FloatRangeForm());
            }
            else
            {
                if (std::isfinite(number))
                    out = static_cast<T>(number);
                else
                    RefuseNumber(value, name, "a finite number");
            }
        }
        else
        {
            static_assert(kIsIntegerType<T>, "JsonFieldReader reads strings, booleans and numbers");
            if (value.is_number_unsigned())
            {
                if (const uint64_t number = value.get<uint64_t>(); std::in_range<T>(number))
                {
                    out = static_cast<T>(number);
                    return;
                }
            }
            else if (value.is_number_integer())
            {
                if (const int64_t number = value.get<int64_t>(); std::in_range<T>(number))
                {
                    out = static_cast<T>(number);
                    return;
                }
            }
            if (value.is_number())
            {
                const bool explainIntegerForm = value.is_number_float() && std::isfinite(value.get<double>());
                RefuseNumber(value, name, WholeNumberRangeForm<T>(explainIntegerForm));
            }
            else
            {
                RefuseValue(value, name, WholeNumberRangeForm<T>());
            }
        }
    }

    /// Field `key` of `object` as an array of at least three numbers (x, y, z). Gives `fallback` when
    /// `object` is not an object or the field is absent (refused when `presence` is Required), and
    /// refuses a field of another shape; a non-number element is refused and keeps the fallback value.
    Mathematics::Vector3 ReadVector3(const nlohmann::json& object, std::string_view key,
                                     const Mathematics::Vector3& fallback,
                                     FieldPresence presence = FieldPresence::Optional)
    {
        const nlohmann::json* array = ArrayField(object, key, 3, "[x, y, z]", presence);
        if (array == nullptr)
            return fallback;
        Mathematics::Vector3 values = fallback;
        for (size_t i = 0; i < 3; ++i)
            ReadValue((*array)[i], std::format("{}[{}]", key, i), values[i]);
        return values;
    }

    /// Field `key` of `object` as an array of at least four numbers, written w, x, y, z. Gives
    /// `fallback` when `object` is not an object, the field is absent (refused when `presence` is
    /// Required), or the reader has refused anything. A field of another shape is refused.
    Mathematics::Quaternion ReadQuaternion(const nlohmann::json& object, std::string_view key,
                                           const Mathematics::Quaternion& fallback,
                                           FieldPresence presence = FieldPresence::Optional)
    {
        const nlohmann::json* array = ArrayField(object, key, 4, "[w, x, y, z]", presence);
        if (array == nullptr)
            return fallback;
        // The four components in the order the file writes them: w, x, y, z.
        Mathematics::Vector4 components;
        for (size_t i = 0; i < 4; ++i)
            ReadValue((*array)[i], std::format("{}[{}]", key, i), components[i]);
        if (Refused())
            return fallback;
        return Mathematics::Quaternion(components[0], components[1], components[2], components[3]);
    }

    /// Refuses the first field of `object` that the list `allowed` does not name, for a format that has no place for
    /// other fields. `kind` says what the object is ("a clip"). `object` itself is refused when it is not a JSON object.
    template <typename Range>
    void RefuseUnknownFields(const nlohmann::json& object, const Range& allowed, std::string_view kind)
    {
        if (!object.is_object())
        {
            Refuse(std::format("{} is {}; write it as an object", ContextName(), DescribeJsonValue(object)));
            return;
        }
        for (const auto& item : object.items())
        {
            const std::string& key = item.key();
            if (std::find(allowed.begin(), allowed.end(), key) != allowed.end())
                continue;
            const std::string where = m_Context.empty() ? std::string() : " in " + ContextName();
            Refuse(std::format("{}{} is not a field of {}{}; the fields are: {}", Quoted(key), where, kind,
                               NearestNameSuffix(key, allowed), Join(allowed, ", ")));
            return;
        }
    }

    /// Refuses `value`, named `name` after the context, with `expected` as the form to write. For a
    /// field whose caller checks the value's type itself, such as one that takes several types.
    void RefuseValue(const nlohmann::json& value, std::string_view name, std::string_view expected)
    {
        Refuse(std::format("{} is {}; write it as {}", QualifiedName(name), DescribeJsonValue(value), expected));
    }

    /// Refuses `text`, the value of the string field `name` after the context, for a word that the field does not take. The
    /// refusal quotes it.
    void RefuseText(std::string_view text, std::string_view name, std::string_view expected)
    {
        Refuse(std::format("{} is {}; write it as {}", QualifiedName(name), Quoted(text), expected));
    }

    bool Refused() const { return !m_Refusal.empty(); }
    const std::string& Refusal() const { return m_Refusal; }

  private:
    /// True when `T` is a signed or unsigned integer type accepted by std::in_range.
    template <typename T>
    static constexpr bool kIsIntegerType =
        std::is_integral_v<T> && !std::is_same_v<T, bool> && !std::is_same_v<T, char> &&
        !std::is_same_v<T, wchar_t> && !std::is_same_v<T, char8_t> && !std::is_same_v<T, char16_t> &&
        !std::is_same_v<T, char32_t>;

    /// The expected range phrasing for an integer field of type `T`. When `explainIntegerForm` is
    /// true (the input was a finite JSON float such as 4.0 or 1e2), also states how to write it.
    template <typename T>
    static std::string WholeNumberRangeForm(bool explainIntegerForm = false)
    {
        const std::string_view kind =
            explainIntegerForm ? "a whole number with no decimal point or exponent, from" : "a whole number from";
        if constexpr (std::is_signed_v<T>)
        {
            return std::format("{} {} to {}", kind,
                               static_cast<int64_t>(std::numeric_limits<T>::min()),
                               static_cast<int64_t>(std::numeric_limits<T>::max()));
        }
        else
        {
            return std::format("{} {} to {}", kind,
                               static_cast<uint64_t>(std::numeric_limits<T>::min()),
                               static_cast<uint64_t>(std::numeric_limits<T>::max()));
        }
    }

    /// Refuses a JSON number `value`, named `name` after the context, showing the number as the JSON library prints it
    /// (1e2 prints as 100.0), or "a non-finite number" for an in-memory infinity or NaN, which JSON prints as null.
    void RefuseNumber(const nlohmann::json& value, std::string_view name, std::string_view expected)
    {
        Refuse(std::format("{} is {}; write it as {}", QualifiedName(name), DescribeNumber(value), expected));
    }

    /// How a refusal names a JSON number: its text when finite, or "a non-finite number" when an
    /// in-memory document holds infinity or NaN (nlohmann::json::dump writes those as "null").
    static std::string DescribeNumber(const nlohmann::json& value)
    {
        if (value.is_number_float() && !std::isfinite(value.get<double>()))
            return "a non-finite number";
        return value.dump();
    }

    /// The expected range phrasing for a 32-bit float field.
    static std::string FloatRangeForm()
    {
        return std::format("a number from {:.1e} to {:.1e}",
                           std::numeric_limits<float>::lowest(),
                           std::numeric_limits<float>::max());
    }

    /// Field `key` of `object` when it is an array of at least `minimumSize` elements; null when
    /// `object` is not an object or the field is absent. A field of another shape, or an absent
    /// Required one, is refused, with `expected` as the form to write, and gives null.
    const nlohmann::json* ArrayField(const nlohmann::json& object, std::string_view key, size_t minimumSize,
                                     std::string_view expected, FieldPresence presence)
    {
        if (!object.is_object())
            return nullptr;
        const auto field = object.find(key);
        if (field == object.end())
        {
            if (presence == FieldPresence::Required)
                Refuse(std::format("{} is missing; write it as {}", QualifiedName(key), expected));
            return nullptr;
        }
        if (!field->is_array())
        {
            RefuseValue(*field, key, expected);
            return nullptr;
        }
        if (field->size() < minimumSize)
        {
            Refuse(std::format("{} is an array of {} {}; write it as {}", QualifiedName(key), field->size(),
                               field->size() == 1 ? "element" : "elements", expected));
            return nullptr;
        }
        return &*field;
    }

    /// Field `name` after the context, quoted as a refusal quotes it.
    std::string QualifiedName(std::string_view name) const { return FieldName(m_Context + std::string(name)); }

    /// How a refusal names the JSON value an author wrote: "a string", "an array", "true or false".
    static std::string_view DescribeJsonValue(const nlohmann::json& value)
    {
        switch (value.type())
        {
        case nlohmann::json::value_t::null: return "null";
        case nlohmann::json::value_t::object: return "an object";
        case nlohmann::json::value_t::array: return "an array";
        case nlohmann::json::value_t::string: return "a string";
        case nlohmann::json::value_t::boolean: return "true or false";
        case nlohmann::json::value_t::binary: return "binary data";
        case nlohmann::json::value_t::discarded: return "not a value";
        default: return "a number";
        }
    }

    /// The field the context names, quoted; the file's JSON itself when the context is empty.
    std::string ContextName() const
    {
        std::string_view name = m_Context;
        if (name.ends_with('.'))
            name.remove_suffix(1);
        return name.empty() ? std::string("the file's JSON") : FieldName(name);
    }

    /// A field's name as a refusal quotes it: in single quotes, its authored keys escaped and its
    /// length bounded as Quoted() bounds them.
    static std::string FieldName(std::string_view name)
    {
        const std::string literal = Quoted(name);
        const size_t closing = literal.rfind('"');
        return "'" + literal.substr(1, closing - 1) + "'" + literal.substr(closing + 1);
    }

    /// Keeps `refusal` unless one was kept before.
    void Refuse(std::string refusal)
    {
        if (m_Refusal.empty())
            m_Refusal = std::move(refusal);
    }

    std::string m_Context;
    std::string m_Refusal;
};
} // namespace GameEngine::Serialization
