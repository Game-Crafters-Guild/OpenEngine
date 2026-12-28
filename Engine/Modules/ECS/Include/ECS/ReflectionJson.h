#pragma once

// ReflectionJson.h — JSON dump driven by reflected field tables.
//
// Emits {"Field": value, ...} with real field names and decoded values instead of an opaque
// byte blob, for any type carrying a field table. Two entry points: a compile-time one over
// Reflection<T>::Fields, and a runtime one over a ComponentFieldRegistry span for callers that
// only know a ComponentTypeId. Only the runtime tables carry enum name/value bindings, so only
// that form emits enumerator names. Header-only and side-effect-free so it is trivially
// unit-testable.

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECS.h"
#include "ECS/FieldAccess.h"
#include "ECS/Reflection.h"
#include "Types/FormatNumber.h"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace GameEngine {
namespace ECS {

namespace Detail {

// Locale-independent, round-trip-exact number formatting. std::to_string is
// avoided: it honours the global C locale (a comma decimal separator would emit
// invalid JSON) and formats floats with lossy fixed precision. Non-finite values
// (NaN/Inf) have no JSON literal, so they become null.
template <class T>
void AppendNumber(std::string& out, T value)
{
    if constexpr (std::is_floating_point_v<T>)
    {
        if (!std::isfinite(value)) { out += "null"; return; }
    }
    char buffer[32];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    if (result.ec == std::errc{})
        out.append(buffer, result.ptr);
    else
        out += "null";
}

// The bytes as one JSON string of lowercase hex digits, two digits per byte.
inline void AppendHexString(std::string& out, const std::byte* bytes, std::uint32_t count)
{
    out += '"';
    AppendHexBytes(out, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes), count));
    out += '"';
}

inline bool IsAllZero(const std::byte* bytes, std::uint32_t count)
{
    for (std::uint32_t i = 0; i < count; ++i)
        if (bytes[i] != std::byte{0})
            return false;
    return true;
}

// An opaque field — one whose type has no JSON form — as {"size": N, "data": "<hex>"}. The shape
// is what says "raw bytes": a bare hex string is indistinguishable from a GUID at 16 bytes, and
// from an ordinary string at any length.
inline void AppendOpaqueBytes(std::string& out, const std::byte* bytes, std::uint32_t count)
{
    out += "{\"size\":";
    AppendNumber(out, count);
    out += ",\"data\":";
    AppendHexString(out, bytes, count);
    out += '}';
}

// `count` packed values of T as one JSON array.
template <class T>
void AppendNumbers(std::string& out, const std::byte* bytes, std::uint32_t count)
{
    out += '[';
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (i) out += ',';
        AppendNumber(out, ReadUnaligned<T>(bytes + i * sizeof(T)));
    }
    out += ']';
}

// Append element `element` of `field` from the component bytes `bytes`; the caller has checked that the element lies
// inside both. A composite is an array of its numbers, an entity its text ("5123:1") or null. A kind whose C++ type the
// ECS cannot name (the Mathematics types, GUID, RenderLayerMask) is read as its raw floats, doubles or words.
inline void AppendScalar(std::string& out, const FieldInfo& field, std::span<const std::byte> bytes,
                         std::uint32_t element)
{
    const std::byte* raw = bytes.data() + field.Offset + element * FieldElementSize(field.Type);
    switch (field.Type)
    {
        case FieldTypeId::Bool:
        {
            bool value = false;
            ReadFieldElement(field, bytes, element, value);
            out += value ? "true" : "false";
            break;
        }
        case FieldTypeId::Int8:
        case FieldTypeId::Int16:
        case FieldTypeId::Int32:
        case FieldTypeId::Int64:
        {
            std::int64_t value = 0;
            ReadFieldInteger(field, bytes, element, value);
            AppendNumber(out, value);
            break;
        }
        case FieldTypeId::UInt8:
        case FieldTypeId::UInt16:
        case FieldTypeId::UInt32:
        case FieldTypeId::UInt64:
        {
            std::int64_t value = 0;
            ReadFieldInteger(field, bytes, element, value);
            AppendNumber(out, static_cast<std::uint64_t>(value));
            break;
        }
        case FieldTypeId::Float:
        {
            float value = 0.0f;
            ReadFieldElement(field, bytes, element, value);
            AppendNumber(out, value);
            break;
        }
        case FieldTypeId::Double:
        {
            double value = 0.0;
            ReadFieldElement(field, bytes, element, value);
            AppendNumber(out, value);
            break;
        }
        case FieldTypeId::EntityHandle:
        {
            const auto entity = ReadUnaligned<EntityHandle>(raw);
            if (entity.IsValid())
                out += '"' + entity.ToString() + '"';
            else
                out += "null";
            break;
        }
        // The layer word as one number (bit i = layer i); the scene text is the bracketed layer list.
        case FieldTypeId::RenderLayerMask: AppendNumber(out, ReadUnaligned<std::uint32_t>(raw)); break;
        case FieldTypeId::Vec2:   AppendNumbers<float>(out, raw, 2); break;
        case FieldTypeId::Vec3:   AppendNumbers<float>(out, raw, 3); break;
        case FieldTypeId::Vec4:
        case FieldTypeId::Quat:
        case FieldTypeId::Color:  AppendNumbers<float>(out, raw, 4); break;
        case FieldTypeId::Mat4:   AppendNumbers<float>(out, raw, 16); break;
        // [x, y, z] in meters, each the shortest text that reads back as the same double.
        case FieldTypeId::WorldPosition: AppendNumbers<double>(out, raw, 3); break;
        // An all-zero GUID is an UNSET reference, and its hex form is not a value any writer
        // accepts back (it parses as neither a GUID nor an asset path), so a default component
        // could not be read and written back. "" is what the hand-written asset-ref serializers
        // already emit for unset, and it round-trips.
        case FieldTypeId::AssetGuid:
            if (IsAllZero(raw, 16))
                out += "\"\"";
            else
                AppendHexString(out, raw, 16);
            break;
        case FieldTypeId::String:
        case FieldTypeId::Unknown:
        case FieldTypeId::Bytes:
        case FieldTypeId::Text:
        default:                  out += "null"; break;
    }
}

inline void AppendString(std::string& out, const std::byte* bytes, std::uint32_t maxSize)
{
    out += '"';
    for (std::uint32_t i = 0; i < maxSize; ++i)
    {
        const auto uc = static_cast<unsigned char>(bytes[i]);
        if (uc == '\0') break;
        switch (uc)
        {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (uc < 0x20)  // remaining control chars must be \u-escaped (RFC 8259)
                {
                    out += "\\u00";
                    AppendHexBytes(out, std::span<const std::uint8_t>(&uc, 1));
                }
                else
                {
                    out += static_cast<char>(uc);
                }
                break;
        }
    }
    out += '"';
}

inline void AppendFieldValue(std::string& out, const FieldInfo& field, std::span<const std::byte> bytes,
                             std::uint32_t depth = 0);

// Append visible fields of one element struct as a JSON object.
inline void AppendStructFields(std::string& out, std::span<const FieldInfo> fields, std::span<const std::byte> bytes,
                               std::uint32_t depth)
{
    out += '{';
    bool wroteField = false;
    for (const FieldInfo& field : fields)
    {
        if (HasAnyFlag(field.Flags, FieldFlags::Hidden))
            continue;
        if (field.Offset > bytes.size() || field.Size > bytes.size() - field.Offset)
            continue;
        if (wroteField)
            out += ',';
        wroteField = true;
        out += '"';
        out.append(field.Name);
        out += "\":";
        AppendFieldValue(out, field, bytes, depth);
    }
    out += '}';
}

// Append the value of `field`, read from the component bytes `bytes`, which hold at least
// field.Offset + field.Size bytes.
inline void AppendFieldValue(std::string& out, const FieldInfo& field, std::span<const std::byte> bytes,
                             std::uint32_t depth)
{
    const std::byte* fieldBytes = bytes.data() + field.Offset;
    if (field.Type == FieldTypeId::String)
    {
        AppendString(out, fieldBytes, field.Size);
        return;
    }
    if (field.Type == FieldTypeId::Text)
    {
        const std::string_view text = ReadUnaligned<Memory::ProcessLifetimeText>(fieldBytes).View();
        AppendString(out, reinterpret_cast<const std::byte*>(text.data()), static_cast<std::uint32_t>(text.size()));
        return;
    }

    if (field.ElementStruct != 0 && depth < kMaxStructArrayDepth)
    {
        StructArrayLayout layout;
        if (ComponentFieldRegistry::ResolveStructArray(field, layout) && field.Offset <= bytes.size() &&
            field.Size <= bytes.size() - field.Offset)
        {
            out += '[';
            for (std::uint32_t index = 0; index < layout.Count; ++index)
            {
                if (index)
                    out += ',';
                const std::span<const std::byte> elementBytes(
                    fieldBytes + static_cast<std::size_t>(index) * layout.Stride, layout.Stride);
                AppendStructFields(out, layout.ElementFields, elementBytes, depth + 1);
            }
            out += ']';
            return;
        }
    }

    const std::uint32_t elementSize = FieldElementSize(field.Type);
    if (elementSize == 0)
    {
        AppendOpaqueBytes(out, fieldBytes, field.Size);
        return;
    }

    const std::uint32_t count = field.Size / elementSize;
    if (count == 0)
    {
        // Degenerate field (Size < element size); never read past its storage.
        out += "null";
        return;
    }
    if (count == 1)
    {
        // A scanner-bound enum emits its enumerator NAME, which is the form the scene format and
        // the reflected JSON writers accept back; an out-of-table value falls back to the raw
        // integer so a forward value still round-trips. Enumerator names are C++ identifiers, so
        // they need no JSON escaping. Empty for every field the scanner saw no enum for, and for
        // the constexpr tables (SetFieldEnum binds the table on the registry's copy), so this
        // branch is live exactly for callers driving ComponentFieldRegistry field tables.
        if (!field.EnumNames.empty())
        {
            std::int64_t value = 0;
            ReadFieldInteger(field, bytes, 0, value);
            for (const EnumNameValue& enumerator : field.EnumNames)
                if (enumerator.Value == value)
                {
                    out += '"';
                    out.append(enumerator.Name);
                    out += '"';
                    return;
                }
            AppendNumber(out, value);
            return;
        }
        AppendScalar(out, field, bytes, 0);
        return;
    }

    out += '[';
    for (std::uint32_t i = 0; i < count; ++i)
    {
        if (i) out += ',';
        AppendScalar(out, field, bytes, i);
    }
    out += ']';
}

} // namespace Detail

// Append {"Field": value, ...} for a reflected component to `out`.
template <HasReflection T>
void AppendComponentJson(std::string& out, const T& value)
{
    const auto* base = reinterpret_cast<const std::byte*>(&value);
    out += '{';
    const auto fields = GetReflectedFields<T>();
    for (std::size_t i = 0; i < fields.size(); ++i)
    {
        if (i) out += ',';
        out += '"';
        out.append(fields[i].Name);
        out += "\":";
        Detail::AppendFieldValue(out, fields[i], std::span<const std::byte>(base, sizeof(T)));
    }
    out += '}';
}

// Append {"Field": value, ...} for a component described by a RUNTIME field table
// (ComponentFieldRegistry::Get) over a copy of its bytes. The typed overload above is the
// compile-time form; this one serves callers that only know a ComponentTypeId — and it is the
// only form that sees registry-bound enum tables, since SetFieldEnum binds them on the
// registry's copy and never on the constexpr source.
inline void AppendComponentJson(std::string& out, std::span<const FieldInfo> fields,
                                const std::byte* bytes)
{
    out += '{';
    for (std::size_t i = 0; i < fields.size(); ++i)
    {
        if (i) out += ',';
        out += '"';
        out.append(fields[i].Name);
        out += "\":";
        Detail::AppendFieldValue(out, fields[i],
                                 std::span<const std::byte>(bytes, fields[i].Offset + fields[i].Size));
    }
    out += '}';
}

template <HasReflection T>
std::string ComponentToJson(const T& value)
{
    std::string out;
    AppendComponentJson(out, value);
    return out;
}

} // namespace ECS
} // namespace GameEngine
