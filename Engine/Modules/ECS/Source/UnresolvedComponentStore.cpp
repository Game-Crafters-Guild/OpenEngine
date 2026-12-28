#include "ECS/UnresolvedComponentStore.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/SceneKeys.h"
#include "ECS/Entity.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <ranges>
#include <utility>

namespace GameEngine::ECS
{
namespace
{
// Whether `component` names an entity with an id that the lines of `other` have for another entity, or for none that
// their load found. In one component, both lines would get the entity of `component`.
bool NamesAnotherEntity(const PreservedComponent& component, const PreservedComponent& other)
{
    return std::ranges::any_of(component.NamedEntities, [&other](const auto& named)
    {
        const auto known = std::ranges::find_if(other.NamedEntities, [&named](const auto& entry)
                                                { return entry.first == named.first; });
        if (known != other.NamedEntities.end())
            return known->second != named.second;
        return std::ranges::any_of(other.Props,
                                   [&named](const auto& line) { return HasNamedId(line.second, named.first); });
    });
}
} // namespace

void PreservedComponent::TakeLines(PreservedComponent newer)
{
    for (auto& [property, value] : newer.Props)
    {
        const auto line = std::ranges::find_if(Props, [&property](const auto& other)
                                               { return EqualsIgnoreCase(other.first, property); });
        if (line == Props.end())
            Props.emplace_back(std::move(property), std::move(value));
        else
            line->second = std::move(value);
    }
    for (auto& named : newer.NamedEntities)
    {
        if (std::ranges::find(NamedEntities, named) == NamedEntities.end())
            NamedEntities.push_back(std::move(named));
    }
}

void UnresolvedComponentStore::Add(EntityHandle entity, PreservedComponent component)
{
    std::vector<PreservedComponent>& kept = m_ByEntity[entity];
    // The last one of the name: its lines apply after those of the others.
    const auto held = std::find_if(kept.rbegin(), kept.rend(), [&component](const PreservedComponent& other)
                                   { return EqualsIgnoreCase(other.Name, component.Name); });
    if (held == kept.rend() || NamesAnotherEntity(component, *held) || NamesAnotherEntity(*held, component))
        kept.push_back(std::move(component));
    else
        held->TakeLines(std::move(component));
}

bool UnresolvedComponentStore::Replace(EntityHandle entity, std::string_view componentName,
                                       std::vector<PreservedComponent> components)
{
    UnresolvedComponentStore joined;
    for (PreservedComponent& component : components)
        joined.Add(entity, std::move(component));
    std::vector<PreservedComponent>& next = joined.m_ByEntity[entity];

    std::vector<PreservedComponent>& kept = m_ByEntity[entity];
    const auto hasName = [componentName](const PreservedComponent& component)
    { return EqualsIgnoreCase(component.Name, componentName); };
    const auto place = std::ranges::find_if(kept, hasName) - kept.begin();
    std::vector<PreservedComponent> held;
    std::ranges::copy_if(kept, std::back_inserter(held), hasName);
    const bool isChanged = held != next;
    std::erase_if(kept, hasName);
    kept.insert(kept.begin() + place, std::make_move_iterator(next.begin()), std::make_move_iterator(next.end()));
    if (kept.empty())
        m_ByEntity.erase(entity);
    return isChanged;
}

const PreservedComponent* UnresolvedComponentStore::FindComponent(EntityHandle entity,
                                                                  std::string_view componentName) const
{
    const auto entry = m_ByEntity.find(entity);
    if (entry == m_ByEntity.end())
        return nullptr;
    const auto kept = std::ranges::find_if(entry->second, [componentName](const PreservedComponent& component)
                                           { return EqualsIgnoreCase(component.Name, componentName); });
    return kept == entry->second.end() ? nullptr : &*kept;
}

bool UnresolvedComponentStore::SetPropText(EntityHandle entity, std::string_view componentName,
                                           std::string_view propName, std::string text)
{
    const auto entry = m_ByEntity.find(entity);
    if (entry == m_ByEntity.end())
        return false;
    for (PreservedComponent& component : std::views::reverse(entry->second))
    {
        if (!EqualsIgnoreCase(component.Name, componentName))
            continue;
        const auto line = std::ranges::find_if(component.Props, [propName](const auto& other)
                                               { return EqualsIgnoreCase(other.first, propName); });
        if (line == component.Props.end())
            continue;
        line->second = std::move(text);
        return true;
    }
    return false;
}

PreservedField* UnresolvedComponentStore::FindAwaitedField(EntityHandle entity, ComponentTypeId typeId,
                                                           std::string_view authoredField)
{
    auto it = m_FieldsByEntity.find(entity);
    if (it == m_FieldsByEntity.end())
        return nullptr;
    for (PreservedField& field : it->second)
    {
        if (field.AwaitsField && field.TypeId == typeId && EqualsIgnoreCase(field.Field, authoredField))
            return &field;
    }
    return nullptr;
}

bool HasNamedId(std::string_view text, std::string_view id)
{
    const std::string quotedId = '"' + std::string(id);
    for (std::size_t at = text.find(quotedId); at != std::string_view::npos; at = text.find(quotedId, at + 1))
    {
        const std::string_view rest = text.substr(at + quotedId.size());
        if (rest.starts_with('"') || rest.starts_with('.'))
            return true;
    }
    return false;
}

bool CapturePreservedFieldBytes(const World& world, EntityHandle entity, const PreservedField& field,
                                std::vector<std::uint8_t>& out)
{
    out.clear();
    if (field.TypeId == 0 || field.FieldSize == 0)
        return false;
    const FieldInfo* info = FieldNamedByKey(field.TypeId, field.Field);
    if (!info || info->Size != field.FieldSize)
        return false;
    std::vector<std::uint8_t> bytes;
    if (!world.CaptureComponentBytes(entity, field.TypeId, bytes))
        return false;
    if (static_cast<std::size_t>(info->Offset) + info->Size > bytes.size())
        return false;
    out.assign(bytes.begin() + info->Offset, bytes.begin() + info->Offset + info->Size);
    return true;
}

bool IsPreservedFieldSuperseded(const World& world, EntityHandle entity, const PreservedField& field)
{
    if (field.FieldSize == 0 || !ComponentFieldRegistry::Has(field.TypeId))
        return false;
    std::vector<std::uint8_t> live;
    return !CapturePreservedFieldBytes(world, entity, field, live) || live != field.FallbackBytes;
}

} // namespace GameEngine::ECS
