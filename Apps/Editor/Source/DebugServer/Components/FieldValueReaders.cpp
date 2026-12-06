#include "DebugServer/Components/FieldValueReaders.h"

#include "Components/MathReflectionTraits.h"
#include "Components/RenderLayerMaskReflectionTraits.h"
#include "Components/Transform.h"
#include "DebugServer/Components/ComponentValueReader.h"
#include "DebugServer/DebugServerReply.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Entity.h"
#include "ECS/FieldAccess.h"
#include "ECS/Reflection.h"
#include "Editor/Entities/EditorECSHelpers.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Scene/RenderLayerMaskText.h"
#include "Types/Color.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
std::string AcceptedForms(std::string_view key)
{
    return std::string(key) +
           " takes a list of layer numbers 0 to 31 in ascending order, as [1, 2] or \"[1, 2]\", or \"all\", or "
           "\"none\"";
}

std::string DeclaredEnumValues(const ECS::FieldInfo& field)
{
    std::string text = std::string(field.Name) + " takes one of ";
    for (std::size_t i = 0; i < field.EnumNames.size(); ++i)
    {
        text += (i ? ", " : "") + std::string(field.EnumNames[i].Name) + "=" +
                std::to_string(field.EnumNames[i].Value);
    }
    return text;
}

// ReflectedEnumNameDrift keeps the case-insensitive match unique: no reflected enum has two
// enumerators that differ only by case.
std::optional<std::int64_t> FindDeclaredEnumValue(const ECS::FieldInfo& field, const nlohmann::json& value)
{
    std::optional<std::int64_t> number;
    if (value.is_number_integer())
    {
        number = value.get<std::int64_t>();
    }
    else if (value.is_string())
    {
        const std::string& text = value.get_ref<const std::string&>();
        for (const ECS::EnumNameValue& enumerator : field.EnumNames)
        {
            if (EqualsIgnoreCase(enumerator.Name, text))
                return enumerator.Value;
        }
        number = ParseInt(text);
    }
    if (!number)
        return std::nullopt;
    for (const ECS::EnumNameValue& enumerator : field.EnumNames)
    {
        if (enumerator.Value == *number)
            return number;
    }
    return std::nullopt;
}

// A field with an enum table reads as "Enum"; any other field by its FieldTypeId name.
std::string_view FieldKindName(const ECS::FieldInfo& field)
{
    return field.EnumNames.empty() ? ECS::FieldTypeName(field.Type) : std::string_view("Enum");
}

// "Weights (Float, 4 elements)": the field, its kind and its element count, as a refusal names them.
std::string DescribeField(const ECS::FieldInfo& field, std::uint32_t count)
{
    return std::string(field.Name) + " (" + std::string(FieldKindName(field)) + ", " + std::to_string(count) +
           (count == 1 ? " element)" : " elements)");
}

// What a request held, for a refusal: the entry count of an array, else the JSON kind and its text.
std::string DescribeValue(const nlohmann::json& value)
{
    constexpr std::size_t kMaxText = 80;
    if (value.is_array())
        return "an array of " + std::to_string(value.size()) + (value.size() == 1 ? " entry" : " entries");
    std::string text = value.dump();
    if (text.size() > kMaxText)
        text = text.substr(0, kMaxText) + "...";
    return "a " + std::string(value.type_name()) + " " + text;
}

bool RefuseForm(std::string_view subject, std::string_view form, const nlohmann::json& value, std::string& outError)
{
    outError = std::string(subject) + " takes " + std::string(form) + "; the request held " + DescribeValue(value);
    return false;
}

// The number rounds to a finite float, so the read form of the largest float ("3.4028235e+38", above it
// as a double) writes back. NaN and the infinities fail the comparison.
bool FitsFloat(const nlohmann::json& number)
{
    constexpr double kFloatRoundingLimit = 0x1.ffffffp127; // halfway from the largest float to 2^128: rounds to 2^128
    return std::abs(number.get<double>()) < kFloatRoundingLimit;
}

constexpr std::string_view kFloatRange = "a number from -3.4028235e38 to 3.4028235e38";

// The integer that `number` gives a field of kind T: a whole number that T holds, else nullopt. A UInt64
// above INT64_MAX comes back as its bit pattern, the form ReadFieldInteger and WriteFieldInteger use.
template <class T>
std::optional<std::int64_t> WholeNumberIn(const nlohmann::json& number)
{
    using Limits = std::numeric_limits<T>;
    if (number.is_number_unsigned())
    {
        const auto whole = number.get<std::uint64_t>();
        if (whole > static_cast<std::uint64_t>(Limits::max()))
            return std::nullopt;
        return static_cast<std::int64_t>(whole);
    }
    if (number.is_number_integer())
    {
        const auto whole = number.get<std::int64_t>();
        const bool outside = whole < 0 ? whole < static_cast<std::int64_t>(Limits::min())
                                       : static_cast<std::uint64_t>(whole) > static_cast<std::uint64_t>(Limits::max());
        if (outside)
            return std::nullopt;
        return whole;
    }
    // A JSON float: the range [-2^digits, 2^digits) or [0, 2^digits) has bounds that a double holds exactly.
    const double value = number.get<double>();
    const double end = std::ldexp(1.0, Limits::digits);
    const double lowest = Limits::is_signed ? -end : 0.0;
    if (value != std::trunc(value) || value < lowest || value >= end)
        return std::nullopt;
    if constexpr (Limits::is_signed)
        return static_cast<std::int64_t>(value);
    else
        return static_cast<std::int64_t>(static_cast<std::uint64_t>(value));
}

// An integer element takes a whole number that its kind holds; 1.5, or 300 for a UInt8, is refused.
template <class T>
bool WriteIntegerElement(const nlohmann::json& value, const ECS::FieldInfo& field, std::uint32_t element,
                         std::span<std::byte> bytes, std::string_view subject, std::string& outError)
{
    using Limits = std::numeric_limits<T>;
    const std::optional<std::int64_t> whole = value.is_number() ? WholeNumberIn<T>(value) : std::nullopt;
    if (!whole)
    {
        const std::string form =
            "a whole number from " + std::to_string(Limits::min()) + " to " + std::to_string(Limits::max());
        return RefuseForm(subject, form, value, outError);
    }
    return ECS::WriteFieldInteger(field, bytes, element, *whole);
}

// One vector, quaternion or color element in its storage order, the order the read side emits. With
// `keepUnnamed`, a short array of at least one number replaces the leading components; else the array
// gives every component.
template <class TElement>
bool WriteFloatComponents(const nlohmann::json& value, const ECS::FieldInfo& field, std::uint32_t element,
                          bool keepUnnamed, std::span<std::byte> bytes)
{
    static_assert(sizeof(TElement) % sizeof(float) == 0);
    constexpr std::size_t kComponents = sizeof(TElement) / sizeof(float);
    if (!value.is_array() || value.empty() || value.size() > kComponents || (!keepUnnamed && value.size() != kComponents))
        return false;
    if (!std::all_of(value.begin(), value.end(),
                     [](const nlohmann::json& entry) { return entry.is_number() && FitsFloat(entry); }))
        return false;
    TElement composite{};
    if (!ECS::ReadFieldElement(field, std::span<const std::byte>(bytes), element, composite))
        return false;
    std::array<float, kComponents> components{};
    std::memcpy(components.data(), &composite, sizeof(TElement));
    for (std::size_t i = 0; i < value.size(); ++i)
        components[i] = value[i].get<float>();
    std::memcpy(&composite, components.data(), sizeof(TElement));
    return ECS::WriteFieldElement(field, bytes, element, composite);
}

constexpr std::string_view kAssetForms =
    "a GUID string, {\"guid\": \"...\"}, an asset path, \"\" to clear the reference, or null to keep it";

bool WriteAssetElement(const nlohmann::json& value, const ECS::FieldInfo& field, std::uint32_t element,
                       const AssetPathResolver& resolveAssetPath, std::span<std::byte> bytes,
                       std::string_view subject, std::string& outError)
{
    if (value.is_null())
        return true;
    const nlohmann::json* text = value.is_string() ? &value
                                 : (value.is_object() && value.contains("guid")) ? &value.at("guid")
                                                                                 : nullptr;
    if (!text || !text->is_string())
        return RefuseForm(subject, kAssetForms, value, outError);
    const std::string& name = text->get_ref<const std::string&>();
    // "" is what a read emits for an unset reference, so it clears the reference.
    if (name.empty())
        return ECS::WriteFieldElement(field, bytes, element, GUID::Null());
    // A string that is not a GUID gives the null GUID; it is then read as an asset path.
    GUID guid{name};
    if (guid.IsNull() && resolveAssetPath)
        guid = resolveAssetPath(name);
    if (guid.IsNull())
    {
        outError = std::string(subject) + " takes " + std::string(kAssetForms) + "; no asset is " + value.dump();
        return false;
    }
    return ECS::WriteFieldElement(field, bytes, element, guid);
}

// Writes element `element` of `field` from its JSON value. A refusal names `subject` and the form.
// `wholeElement` is false only for a field of one element, where a short vector keeps its other components.
bool WriteElementValue(const nlohmann::json& value, const ECS::FieldInfo& field, std::uint32_t element,
                       bool wholeElement, const ECS::World& world, const AssetPathResolver& resolveAssetPath,
                       std::span<std::byte> bytes, std::string_view subject, std::string& outError)
{
    using ECS::FieldTypeId;
    // A reflected enum field has the integer Type of its underlying type and an EnumNames table.
    if (!field.EnumNames.empty())
    {
        std::int64_t enumerator = 0;
        return ReadEnumFieldValue(value, field, enumerator, outError) &&
               ECS::WriteFieldInteger(field, bytes, element, enumerator);
    }
    constexpr std::string_view kNumber = "a number";
    const std::string_view vectorForm = wholeElement ? "an array of every component, each a number within float's range"
                                                     : "an array of 1 to its component count of numbers within float's "
                                                       "range; a component the array does not give keeps its value";
    switch (field.Type)
    {
    case FieldTypeId::Bool:
        if (!value.is_boolean() && !value.is_number())
            return RefuseForm(subject, "true, false or a number", value, outError);
        return ECS::WriteFieldElement(field, bytes, element,
                                      value.is_boolean() ? value.get<bool>() : value.get<double>() != 0.0);
    case FieldTypeId::Int8: return WriteIntegerElement<std::int8_t>(value, field, element, bytes, subject, outError);
    case FieldTypeId::UInt8: return WriteIntegerElement<std::uint8_t>(value, field, element, bytes, subject, outError);
    case FieldTypeId::Int16: return WriteIntegerElement<std::int16_t>(value, field, element, bytes, subject, outError);
    case FieldTypeId::UInt16:
        return WriteIntegerElement<std::uint16_t>(value, field, element, bytes, subject, outError);
    case FieldTypeId::Int32: return WriteIntegerElement<std::int32_t>(value, field, element, bytes, subject, outError);
    case FieldTypeId::UInt32:
        return WriteIntegerElement<std::uint32_t>(value, field, element, bytes, subject, outError);
    case FieldTypeId::Int64: return WriteIntegerElement<std::int64_t>(value, field, element, bytes, subject, outError);
    case FieldTypeId::UInt64:
        return WriteIntegerElement<std::uint64_t>(value, field, element, bytes, subject, outError);
    case FieldTypeId::Float:
        if (!value.is_number())
            return RefuseForm(subject, kNumber, value, outError);
        if (!FitsFloat(value))
            return RefuseForm(subject, kFloatRange, value, outError);
        return ECS::WriteFieldElement(field, bytes, element, value.get<float>());
    case FieldTypeId::Double:
        if (!value.is_number())
            return RefuseForm(subject, kNumber, value, outError);
        return ECS::WriteFieldElement(field, bytes, element, value.get<double>());
    case FieldTypeId::Vec2:
        return WriteFloatComponents<Mathematics::Vector2>(value, field, element, !wholeElement, bytes) ||
               RefuseForm(subject, vectorForm, value, outError);
    case FieldTypeId::Vec3:
        return WriteFloatComponents<Mathematics::Vector3>(value, field, element, !wholeElement, bytes) ||
               RefuseForm(subject, vectorForm, value, outError);
    case FieldTypeId::Vec4:
        return WriteFloatComponents<Mathematics::Vector4>(value, field, element, !wholeElement, bytes) ||
               RefuseForm(subject, vectorForm, value, outError);
    case FieldTypeId::Quat:
        return WriteFloatComponents<Mathematics::Quaternion>(value, field, element, !wholeElement, bytes) ||
               RefuseForm(subject, vectorForm, value, outError);
    case FieldTypeId::Color:
        return WriteFloatComponents<ColorLinear>(value, field, element, !wholeElement, bytes) ||
               RefuseForm(subject, vectorForm, value, outError);
    case FieldTypeId::RenderLayerMask:
    {
        Rendering::RenderLayerMask layers;
        return ReadRenderLayerMaskValue(value, field.Name, layers, outError) &&
               ECS::WriteFieldElement(field, bytes, element, layers);
    }
    case FieldTypeId::EntityHandle:
    {
        ECS::EntityHandle handle;
        return ReadEntityFieldValue(value, field.Name, world, handle, outError) &&
               ECS::WriteFieldElement(field, bytes, element, handle);
    }
    case FieldTypeId::AssetGuid:
        return WriteAssetElement(value, field, element, resolveAssetPath, bytes, subject, outError);
    case FieldTypeId::WorldPosition:
    {
        Mathematics::WorldPosition position;
        return ReadWorldPositionValue(value, field.Name, position, outError) &&
               ECS::WriteFieldElement(field, bytes, element, position);
    }
    default:
        outError = std::string(subject) + " has no JSON form here";
        return false;
    }
}

// A String field is one text of at most Size - 1 bytes; a longer text is cut to fit.
bool WriteStringField(const nlohmann::json& value, const ECS::FieldInfo& field, std::span<std::byte> component,
                      std::string& outError)
{
    if (!value.is_string())
        return RefuseForm(std::string(field.Name) + " (String)", "a string", value, outError);
    if (field.Size == 0 || field.Offset + field.Size > component.size())
    {
        outError = std::string(field.Name) + " (String) has no storage in the component";
        return false;
    }
    const std::string& text = value.get_ref<const std::string&>();
    const std::size_t length = std::min<std::size_t>(text.size(), field.Size - 1);
    std::memcpy(component.data() + field.Offset, text.data(), length);
    component[field.Offset + length] = std::byte{0};
    return true;
}

bool WriteFieldValueAtDepth(const nlohmann::json& value, const ECS::FieldInfo& field, const ECS::World& world,
                            const AssetPathResolver& resolveAssetPath, std::span<std::byte> component,
                            std::string& outError, std::uint32_t depth);

std::string StructElementName(ECS::ComponentTypeId elementStruct)
{
    const std::string_view simple = UnqualifiedName(ECS::ComponentFieldRegistry::GetCanonicalName(elementStruct));
    return simple.empty() ? std::string("Struct") : std::string(simple);
}

std::string WritableStructFieldNames(std::span<const ECS::FieldInfo> fields)
{
    std::vector<std::string_view> names;
    for (const ECS::FieldInfo& subField : fields)
    {
        if (!ECS::HasAnyFlag(subField.Flags, ECS::FieldFlags::Hidden | ECS::FieldFlags::ReadOnly))
            names.push_back(subField.Name);
    }
    return Join(names, ", ");
}

const ECS::FieldInfo* FindStructSubField(std::span<const ECS::FieldInfo> fields, std::string_view key)
{
    for (const ECS::FieldInfo& subField : fields)
    {
        if (subField.Name == key || EqualsIgnoreCase(subField.Name, key))
            return &subField;
    }
    return nullptr;
}

// Resets every writable sub-field of `target` from `defaults`, leaving hidden, read-only and padding bytes intact.
void ResetWritableStructBytes(std::span<const ECS::FieldInfo> fields, std::span<const std::byte> defaults,
                              std::span<std::byte> target, std::uint32_t depth)
{
    for (const ECS::FieldInfo& subField : fields)
    {
        if (ECS::HasAnyFlag(subField.Flags, ECS::FieldFlags::Hidden | ECS::FieldFlags::ReadOnly))
            continue;
        if (subField.Offset > target.size() || subField.Size > target.size() - subField.Offset ||
            subField.Offset > defaults.size() || subField.Size > defaults.size() - subField.Offset)
            continue;
        if (subField.ElementStruct != 0 && depth < ECS::kMaxStructArrayDepth)
        {
            ECS::StructArrayLayout nested;
            if (ECS::ComponentFieldRegistry::ResolveStructArray(subField, nested))
            {
                for (std::uint32_t slot = 0; slot < nested.Count; ++slot)
                {
                    const std::size_t slotOffset = subField.Offset + static_cast<std::size_t>(slot) * nested.Stride;
                    ResetWritableStructBytes(nested.ElementFields, defaults.subspan(slotOffset, nested.Stride),
                                             target.subspan(slotOffset, nested.Stride), depth + 1);
                }
                continue;
            }
        }
        std::memcpy(target.data() + subField.Offset, defaults.data() + subField.Offset, subField.Size);
    }
}

// Writes a C array of a reflected struct from 0 to Count JSON objects. Every slot starts from its
// stored bytes so unnamed, hidden and read-only sub-fields keep their values; trailing slots past
// the input array reset their writable sub-fields to the element struct's defaults.
bool WriteStructArrayField(const nlohmann::json& value, const ECS::FieldInfo& field, const ECS::World& world,
                           const AssetPathResolver& resolveAssetPath, std::span<std::byte> component,
                           std::string& outError, std::uint32_t depth)
{
    ECS::StructArrayLayout layout;
    std::vector<std::uint8_t> elementDefaults;
    if (depth >= ECS::kMaxStructArrayDepth || !ECS::ComponentFieldRegistry::ResolveStructArray(field, layout) ||
        !ECS::ComponentFactory::GetDefaultBytes(field.ElementStruct, elementDefaults) ||
        elementDefaults.size() != layout.Stride)
    {
        outError = std::string(field.Name) + " (" + std::string(FieldKindName(field)) + ") has no JSON form here";
        return false;
    }
    const std::string elementName = StructElementName(field.ElementStruct);
    if (field.Offset > component.size() || field.Size > component.size() - field.Offset)
    {
        outError = std::string(field.Name) + " (" + elementName + ") has no storage in the component";
        return false;
    }

    const std::string subject = std::string(field.Name) + " (" + elementName + ", up to " +
                                std::to_string(layout.Count) + (layout.Count == 1 ? " element)" : " elements)");
    const std::string writableNames = WritableStructFieldNames(layout.ElementFields);
    const std::string objectForm =
        writableNames.empty() ? std::string("an object") : ("an object with fields " + writableNames);
    const std::string arrayForm = "an array of 0 to " + std::to_string(layout.Count) +
                                  (layout.Count == 1 ? " object" : " objects") +
                                  (writableNames.empty() ? std::string() : (" (fields: " + writableNames + ")"));
    if (!value.is_array() || value.size() > layout.Count)
        return RefuseForm(subject, arrayForm, value, outError);

    const std::span<const std::byte> existing = component.subspan(field.Offset, field.Size);
    std::vector<std::byte> staged(existing.begin(), existing.end());
    const auto defaultBytes = std::as_bytes(std::span<const std::uint8_t>(elementDefaults));
    for (std::size_t slot = value.size(); slot < layout.Count; ++slot)
    {
        ResetWritableStructBytes(layout.ElementFields, defaultBytes,
                                 std::span<std::byte>(staged.data() + slot * layout.Stride, layout.Stride),
                                 depth + 1);
    }

    for (std::size_t index = 0; index < value.size(); ++index)
    {
        const std::string elementSubject = subject + " element " + std::to_string(index);
        const nlohmann::json& entry = value[index];
        if (!entry.is_object())
            return RefuseForm(elementSubject, objectForm, entry, outError);

        const std::span<std::byte> elementBytes(staged.data() + index * layout.Stride, layout.Stride);
        for (auto item = entry.begin(); item != entry.end(); ++item)
        {
            const ECS::FieldInfo* subField = FindStructSubField(layout.ElementFields, item.key());
            if (!subField)
            {
                outError = elementSubject + " has no field named " + item.key() + "; " +
                           (writableNames.empty() ? std::string("no fields are writable")
                                                  : ("writable fields are " + writableNames));
                return false;
            }
            if (ECS::HasAnyFlag(subField->Flags, ECS::FieldFlags::Hidden | ECS::FieldFlags::ReadOnly))
            {
                outError = elementSubject + " field " + item.key() + " is not writable; " +
                           (writableNames.empty() ? std::string("no fields are writable")
                                                  : ("writable fields are " + writableNames));
                return false;
            }
            std::string subError;
            if (!WriteFieldValueAtDepth(item.value(), *subField, world, resolveAssetPath, elementBytes, subError,
                                        depth + 1))
            {
                outError = elementSubject + ": " + subError;
                return false;
            }
        }
    }

    std::memcpy(component.data() + field.Offset, staged.data(), staged.size());
    return true;
}

bool WriteFieldValueAtDepth(const nlohmann::json& value, const ECS::FieldInfo& field, const ECS::World& world,
                            const AssetPathResolver& resolveAssetPath, std::span<std::byte> component,
                            std::string& outError, std::uint32_t depth)
{
    using ECS::FieldTypeId;
    if (field.Type == FieldTypeId::String)
        return WriteStringField(value, field, component, outError);
    if (field.ElementStruct != 0)
        return WriteStructArrayField(value, field, world, resolveAssetPath, component, outError, depth);
    const std::uint32_t elementSize = ECS::FieldElementSize(field.Type);
    const std::uint32_t count = elementSize == 0 ? 0 : field.Size / elementSize;
    if (count == 0 || field.Type == FieldTypeId::Mat4)
    {
        outError = std::string(field.Name) + " (" + std::string(FieldKindName(field)) + ") has no JSON form here";
        return false;
    }

    // Every element goes to a copy first, so a refused element leaves the component as it was.
    std::vector<std::byte> staged(component.begin(), component.end());
    const std::string subject = DescribeField(field, count);
    if (count == 1)
    {
        if (!WriteElementValue(value, field, 0, false, world, resolveAssetPath, staged, subject, outError))
            return false;
    }
    else
    {
        if (!value.is_array() || value.size() != count)
        {
            outError = subject + " takes an array of " + std::to_string(count) +
                       " elements, as get_entity_components shows it; the request held " + DescribeValue(value);
            return false;
        }
        for (std::uint32_t element = 0; element < count; ++element)
        {
            const std::string elementSubject = subject + " element " + std::to_string(element);
            if (!WriteElementValue(value[element], field, element, true, world, resolveAssetPath, staged,
                                   elementSubject, outError))
            {
                // The enum, layer and entity readers name the field but not the element.
                if (!outError.starts_with(elementSubject))
                    outError = elementSubject + ": " + outError;
                return false;
            }
        }
    }
    std::copy(staged.begin(), staged.end(), component.begin());
    return true;
}

constexpr std::array<std::string_view, 3> kXyz{"x", "y", "z"};
constexpr std::array<std::string_view, 4> kWxyz{"w", "x", "y", "z"};

// True when `value` is an object whose keys are all in `names` and whose entries are numbers.
bool CheckNamedNumbers(const nlohmann::json& value, std::string_view key, std::span<const std::string_view> names,
                       std::string& outError)
{
    std::string form = "an object of the numbers ";
    for (std::size_t i = 0; i < names.size(); ++i)
        form += (i ? ", " : "") + std::string(names[i]);
    form += "; a number it does not give keeps its value";
    if (!value.is_object())
        return RefuseForm(key, form, value, outError);
    for (auto it = value.begin(); it != value.end(); ++it)
    {
        if (std::find(names.begin(), names.end(), it.key()) == names.end())
        {
            outError = std::string(key) + " takes " + form + "; " + it.key() + " is not one of them";
            return false;
        }
        if (!it.value().is_number())
            return RefuseForm(std::string(key) + "." + it.key(), "a number", it.value(), outError);
    }
    return true;
}
} // namespace

bool ReadRenderLayerMaskValue(const nlohmann::json& value, std::string_view key, Rendering::RenderLayerMask& out,
                              std::string& outError)
{
    std::string text;
    if (value.is_string())
    {
        text = value.get<std::string>();
    }
    else if (value.is_array())
    {
        // The JSON list goes through the scene text parser, so both forms obey one rule.
        text = "[";
        for (std::size_t i = 0; i < value.size(); ++i)
        {
            if (!value[i].is_number_integer())
            {
                outError = AcceptedForms(key) + "; element " + std::to_string(i) + " is not a layer number";
                return false;
            }
            text += (i ? ", " : "") + std::to_string(value[i].get<long long>());
        }
        text += "]";
    }
    else
    {
        outError = AcceptedForms(key) + "; a " + std::string(value.type_name()) + " is not one of them";
        return false;
    }

    std::string parseError;
    if (!Scene::ParseRenderLayerMask(text, key, out, &parseError))
    {
        outError = AcceptedForms(key) + ", not '" + text + "'";
        return false;
    }
    return true;
}

bool ReadEnumFieldValue(const nlohmann::json& value, const ECS::FieldInfo& field, std::int64_t& out,
                        std::string& outError)
{
    if (const std::optional<std::int64_t> declared = FindDeclaredEnumValue(field, value))
    {
        out = *declared;
        return true;
    }
    outError = DeclaredEnumValues(field) + "; " + value.dump() + " is not one of them";
    return false;
}

bool ReadEntityFieldValue(const nlohmann::json& value, std::string_view key, const ECS::World& world,
                          ECS::EntityHandle& out, std::string& outError)
{
    if (value.is_null())
    {
        out = ECS::EntityHandle{};
        return true;
    }
    ECS::EntityHandle handle;
    if (!ReadEntityJson(value, key, handle, outError))
    {
        outError += "; null clears the field";
        return false;
    }
    // The World decides which handles are live; "0:0", the invalid handle, names none.
    if (!world.IsValid(handle))
    {
        outError = std::string(key) + " takes a live entity, or null to clear it; no live entity is " + value.dump();
        return false;
    }
    out = handle;
    return true;
}

bool ReadWorldPositionValue(const nlohmann::json& value, std::string_view key, Mathematics::WorldPosition& out,
                            std::string& outError)
{
    const std::string accepted = std::string(key) + " takes [x, y, z], three numbers in meters";
    if (!value.is_array() || value.size() != 3)
    {
        outError = accepted + "; " + value.dump() + " is not one";
        return false;
    }
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        // An out-of-range literal parses to infinity, so the number is checked as well as its kind.
        if (!value[i].is_number() || !std::isfinite(value[i].get<double>()))
        {
            outError = accepted + "; element " + std::to_string(i) + " is not a finite number";
            return false;
        }
    }
    out = Mathematics::WorldPosition{value[0].get<double>(), value[1].get<double>(), value[2].get<double>()};
    return true;
}

bool WriteFieldValue(const nlohmann::json& value, const ECS::FieldInfo& field, const ECS::World& world,
                     const AssetPathResolver& resolveAssetPath, std::span<std::byte> component, std::string& outError)
{
    return WriteFieldValueAtDepth(value, field, world, resolveAssetPath, component, outError, 0);
}

bool MergePositionValue(const nlohmann::json& value, std::string_view key, Mathematics::WorldPosition& inOut,
                        std::string& outError)
{
    if (!CheckNamedNumbers(value, key, kXyz, outError))
        return false;
    inOut = Mathematics::WorldPosition{value.value("x", inOut.X), value.value("y", inOut.Y), value.value("z", inOut.Z)};
    return true;
}

bool MergeRotationValue(const nlohmann::json& value, std::string_view key, Mathematics::Quaternion& inOut,
                        std::string& outError)
{
    if (!CheckNamedNumbers(value, key, kWxyz, outError))
        return false;
    const glm::quat& stored = inOut.GetGLM();
    inOut = Mathematics::Quaternion(value.value("w", stored.w), value.value("x", stored.x), value.value("y", stored.y),
                                    value.value("z", stored.z));
    return true;
}

bool MergeScaleValue(const nlohmann::json& value, std::string_view key, Mathematics::Vector3& inOut,
                     std::string& outError)
{
    if (!CheckNamedNumbers(value, key, kXyz, outError))
        return false;
    inOut = Mathematics::Vector3(value.value("x", inOut.x), value.value("y", inOut.y), value.value("z", inOut.z));
    return true;
}

bool MergeTransformValue(ComponentValueReader& fields, Components::Transform& inOut, std::string& outError)
{
    // A part that `fields` does not name keeps its stored value.
    Components::Transform merged = inOut;
    Mathematics::Quaternion rotation = inOut.GetRotation();
    Mathematics::Vector3 scale = inOut.GetScale();
    if (fields.Has("position") && !MergePositionValue(fields["position"], "position", merged.Position, outError))
        return false;
    const bool hasRotation = fields.Has("rotation");
    if (hasRotation && !MergeRotationValue(fields["rotation"], "rotation", rotation, outError))
        return false;
    const bool hasScale = fields.Has("scale");
    if (hasScale && !MergeScaleValue(fields["scale"], "scale", scale, outError))
        return false;

    if (hasRotation)
        merged.Basis = Components::Transform::FromTRS(merged.Position, rotation, scale).Basis;
    else if (hasScale)
        merged.Basis = BasisWithScale(inOut.Basis, scale);
    inOut = merged;
    return true;
}

} // namespace GameEngine::Editor
