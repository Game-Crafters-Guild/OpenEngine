#include "Scene/SavedComponentSchemas.h"

#include "Components/Hierarchy.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Components.h"
#include "ECS/World.h"
#include "Scene/SceneSchemaRegistry.h"

#include <algorithm>

namespace GameEngine::Scene
{

// Whether the schema can write lines for an entity with `signature`. A save can write a place for an entity that has
// no HierarchyOrder (SceneWriteContext::PlacesToWrite).
static bool WritesFor(const SavedComponentSchemas::HandWritten& handWritten, const ECS::ComponentSignature& signature)
{
    return signature.Contains(handWritten.Type) ||
           handWritten.Type == ECS::GetComponentTypeId<Components::HierarchyOrder>() ||
           std::ranges::any_of(handWritten.Schema->GetOtherSourceTypes(),
                               [&signature](ECS::ComponentTypeId type) { return signature.Contains(type); });
}

SavedComponentSchemas::SavedComponentSchemas()
{
    const std::vector<const ISceneComponentSchema*> schemas = SceneSchemaRegistry::GetAllSorted();
    m_HandWritten.reserve(schemas.size());
    for (const ISceneComponentSchema* schema : schemas)
    {
        if (schema)
            m_HandWritten.push_back({schema, schema->GetOwnedComponentType()});
    }
}

SavedComponentSchemas::TypeEntry SavedComponentSchemas::Find(ECS::ComponentTypeId typeId)
{
    if (const auto it = m_Types.find(typeId); it != m_Types.end())
        return it->second;
    TypeEntry entry{};
    if (const ISceneComponentSchema* handWritten = SceneSchemaRegistry::FindForComponentType(typeId))
    {
        entry.Schema = handWritten;
    }
    else if (const ISceneComponentSchema* reflection = SceneSchemaRegistry::ReflectionSchemaForUnhandledType(typeId))
    {
        entry.Schema = reflection;
        entry.Reflected = true;
    }
    entry.LinesFollowBytes = entry.Schema && entry.Schema->LinesFollowComponentBytes();
    const ECS::ComponentRegistry::ComponentInfo* info = ECS::ComponentRegistry::GetComponentInfo(typeId);
    if (info && ECS::ComponentRegistry::SwitchesThroughDisabledTag(typeId))
        entry.SwitchTag = ECS::ComponentDisabledTypeId(info->Name);
    m_Types.emplace(typeId, entry);
    return entry;
}

const SavedComponentSchemas::EntitySchemas& SavedComponentSchemas::FindForArchetype(const ECS::Archetype& archetype)
{
    const auto [found, isNew] = m_Archetypes.try_emplace(&archetype);
    EntitySchemas& chosen = found->second;
    if (!isNew)
        return chosen;
    const ECS::ComponentSignature& signature = archetype.GetSignature();
    for (const HandWritten& handWritten : m_HandWritten)
    {
        if (WritesFor(handWritten, signature))
            chosen.Schemas.push_back(handWritten.Schema);
    }
    for (const ECS::ComponentTypeId typeId : signature.GetComponents())
    {
        const TypeEntry entry = Find(typeId);
        if (entry.Reflected)
            chosen.Schemas.push_back(entry.Schema);
        if (entry.Schema && entry.SwitchTag != 0 && signature.Contains(entry.SwitchTag))
            chosen.SwitchedOff.push_back(entry.Schema->GetComponentName());
    }
    return chosen;
}

} // namespace GameEngine::Scene
