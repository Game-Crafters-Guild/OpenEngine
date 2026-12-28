#include "ECS/Component/SceneKeys.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <limits>

namespace GameEngine::ECS
{
namespace
{
// How well a field fits a scene key, the best one last.
enum class KeyFit : std::uint8_t
{
    None,
    Name,    // the key starts with the name, but the field has no such element, or no save writes the field
    Element, // the field has the element, but the element has no line with the rest of the key
    Line,    // the key is of a line that a save can write for the field
};

// The fields of an element of `array`, an array of structs. The struct as in CountElementsWithKeys.
std::span<const FieldInfo> FieldsOfElement(const FieldInfo& array, std::span<const StructTable> structs)
{
    const auto table = std::ranges::find(structs, array.ElementStruct, &StructTable::Struct);
    return table != structs.end() ? std::span<const FieldInfo>(table->Fields)
                                  : ComponentFieldRegistry::Get(array.ElementStruct);
}

KeyFit FitOf(std::string_view key, const FieldInfo& field, std::span<const StructTable> structs)
{
    if (!StartsWithIgnoreCase(key, field.Name))
        return KeyFit::None;
    const bool isSaved = HasSceneLines(field, structs);
    const std::uint32_t count = CountElementsWithKeys(field, structs);
    if (key.size() == field.Name.size())
        return count == 0 && isSaved ? KeyFit::Line : KeyFit::Name;
    if (!IsAsciiDigit(key[field.Name.size()]))
        return KeyFit::None;
    const std::size_t dot = key.find('.');
    const std::optional<std::uint32_t> index = SceneKeyIndexAfter(key.substr(0, dot), field.Name);
    // The line of an asset ends at the index, and a line of a struct goes on with a field of it.
    const bool endsAtIndex = dot == std::string_view::npos;
    if (!index || *index >= count || !isSaved || endsAtIndex != (field.ElementStruct == 0))
        return KeyFit::Name;
    if (endsAtIndex)
        return KeyFit::Line;
    const std::string_view rest = key.substr(dot + 1);
    const auto hasLine = [rest, structs](const FieldInfo& ofElement)
    {
        // An array of assets inside an element has no line.
        const bool isAssetArray = ofElement.ElementStruct == 0 && CountElementsWithKeys(ofElement) != 0;
        return !isAssetArray && FitOf(rest, ofElement, structs) == KeyFit::Line;
    };
    return std::ranges::any_of(FieldsOfElement(field, structs), hasLine) ? KeyFit::Line : KeyFit::Element;
}
} // namespace

std::optional<std::uint32_t> SceneKeyIndexAfter(std::string_view segment, std::string_view name)
{
    if (segment.size() <= name.size() || !StartsWithIgnoreCase(segment, name))
        return std::nullopt;
    const std::string_view digits = segment.substr(name.size());
    if (digits.size() > 1 && digits.front() == '0')
        return std::nullopt;
    const std::optional<std::uint64_t> value = ParseUnsigned(digits);
    if (!value || *value > std::numeric_limits<std::uint32_t>::max())
        return std::nullopt;
    return static_cast<std::uint32_t>(*value);
}

std::uint32_t CountElementsWithKeys(const FieldInfo& field, std::span<const StructTable> structs)
{
    if (field.ElementStruct != 0)
    {
        const auto table = std::ranges::find(structs, field.ElementStruct, &StructTable::Struct);
        if (table != structs.end())
            return field.Size / table->Stride;
        StructArrayLayout layout;
        return ComponentFieldRegistry::ResolveStructArray(field, layout) ? layout.Count : 0;
    }
    const std::uint32_t elementSize = FieldElementSize(field.Type);
    return field.Type == FieldTypeId::AssetGuid && field.Size > elementSize ? field.Size / elementSize : 0;
}

bool HasSceneLines(const FieldInfo& field, std::span<const StructTable> structs)
{
    if (HasAnyFlag(field.Flags, FieldFlags::Transient) || HasAnyFlag(field.Flags, FieldFlags::Hidden))
        return false;
    if (field.ElementStruct != 0)
        return CountElementsWithKeys(field, structs) != 0;
    const std::uint32_t elementSize = FieldElementSize(field.Type);
    return elementSize != 0 && field.Type != FieldTypeId::Mat4 &&
           (field.Size <= elementSize || field.Size % elementSize == 0);
}

const FieldInfo* FieldOfSceneKey(std::string_view key, std::span<const FieldInfo> fields,
                                 std::span<const StructTable> structs)
{
    const FieldInfo* owner = nullptr;
    KeyFit ownerFit = KeyFit::None;
    for (const FieldInfo& field : fields)
    {
        const KeyFit fit = FitOf(key, field, structs);
        if (fit > ownerFit || (owner && fit == ownerFit && field.Name.size() > owner->Name.size()))
        {
            owner = &field;
            ownerFit = fit;
        }
    }
    return owner;
}

const FieldInfo* FieldNamedByKey(ComponentTypeId typeId, std::string_view key)
{
    const FieldInfo* const field = FieldOfSceneKey(key, ComponentFieldRegistry::Get(typeId));
    return field && EqualsIgnoreCase(field->Name, key) ? field : nullptr;
}

} // namespace GameEngine::ECS
