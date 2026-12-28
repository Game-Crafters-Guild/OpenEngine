#include "ECS/Component/OwnedFieldTable.h"

#include "ECS/Component/ComponentFieldRegistry.h"

#include <algorithm>
#include <utility>

namespace GameEngine::ECS
{

OwnedFieldTable::OwnedFieldTable(ComponentTypeId typeId)
{
    const std::span<const FieldInfo> source = ComponentFieldRegistry::Get(typeId);
    Fields = CopyFields(source);
    AddStructsOf(source);
}

OwnedFieldTable::OwnedFieldTable(std::span<const FieldInfo> fields, std::span<const StructTable> structs)
{
    Fields = CopyFields(fields);
    Structs.reserve(structs.size());
    for (const StructTable& table : structs)
        Structs.push_back({table.Struct, CopyFields(table.Fields), table.Stride});
}

std::vector<FieldInfo> OwnedFieldTable::CopyFields(std::span<const FieldInfo> source)
{
    std::vector<FieldInfo> copy(source.begin(), source.end());
    for (FieldInfo& field : copy)
    {
        field.Name = Keep(field.Name);
        field.Tooltip = {};
        field.Label = {};
        if (field.EnumNames.empty())
            continue;
        std::vector<EnumNameValue>& enumerators = m_Enumerators.emplace_back();
        enumerators.reserve(field.EnumNames.size());
        for (const EnumNameValue& enumerator : field.EnumNames)
            enumerators.push_back({Keep(enumerator.Name), enumerator.Value});
        field.EnumNames = enumerators;
    }
    return copy;
}

void OwnedFieldTable::AddStructsOf(std::span<const FieldInfo> source)
{
    for (const FieldInfo& field : source)
    {
        StructArrayLayout layout;
        if (!ComponentFieldRegistry::ResolveStructArray(field, layout) ||
            std::any_of(Structs.begin(), Structs.end(),
                        [&field](const StructTable& table) { return table.Struct == field.ElementStruct; }))
            continue;
        Structs.push_back({field.ElementStruct, CopyFields(layout.ElementFields), layout.Stride});
        AddStructsOf(layout.ElementFields);
    }
}

} // namespace GameEngine::ECS
