#include "Scene/SavedContentMark.h"

#include "Components/Hierarchy.h"
#include "Components/PrefabInstance.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostParent.h"
#include "Components/SceneLostPrefab.h"
#include "Components/SceneSubsceneInstance.h"
#include "ECS/Archetype/ArchetypeTable.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scene/SceneSchemaRegistry.h"
#include "SplineECS/SplineService.h"

#include <algorithm>
#include <cstddef>
#include <span>
#include <vector>

namespace GameEngine::Scene
{
namespace
{

// The component types that a save reads, sorted: those that a schema writes, the other types that its lines come from,
// and those of a section's header.
std::vector<ECS::ComponentTypeId> ListTypesThatASaveReads()
{
    std::vector<ECS::ComponentTypeId> types = SceneSchemaRegistry::GetSavedComponentTypes();
    for (const ISceneComponentSchema* schema : SceneSchemaRegistry::GetAllSorted())
    {
        const std::span<const ECS::ComponentTypeId> others = schema->GetOtherSourceTypes();
        types.insert(types.end(), others.begin(), others.end());
    }
    types.push_back(ECS::GetComponentTypeId<Components::Parent>());
    types.push_back(ECS::GetComponentTypeId<Components::SceneEntityTag>());
    types.push_back(ECS::GetComponentTypeId<Components::PrefabInstance>());
    types.push_back(ECS::GetComponentTypeId<Components::SceneSubsceneInstance>());
    types.push_back(ECS::GetComponentTypeId<Components::SceneLostParent>());
    types.push_back(ECS::GetComponentTypeId<Components::SceneLostPrefab>());
    std::sort(types.begin(), types.end());
    return types;
}

} // namespace

SavedContentMark ReadSavedContentMark(const ECS::World& world)
{
    const std::vector<ECS::ComponentTypeId> types = ListTypesThatASaveReads();
    SavedContentMark mark{.WorldId = world.GetWorldId()};
    for (const ECS::Archetype* archetype : world.GetAllArchetypes())
    {
        if (!archetype || archetype->GetEntityCount() == 0 ||
            archetype->GetSignature().Contains(ECS::GetComponentTypeId<Components::RuntimeOnlyEntity>()))
            continue;
        const ECS::ArchetypeTable& table = archetype->GetTable();
        mark.EntityCount += table.GetEntityCount();
        for (std::size_t column = 0; column < table.GetColumnCount(); ++column)
        {
            if (!std::binary_search(types.begin(), types.end(), table.GetLayout().Columns[column].TypeId))
                continue;
            for (std::size_t chunk = 0; chunk < table.GetChunkCount(); ++chunk)
                mark.NewestWrite = std::max(mark.NewestWrite, table.GetColumnVersion(chunk, column));
        }
    }
    if (const SplineECS::SplineService* splines = SplineECS::SplineService::TryGet())
        mark.SplineEdits = splines->GetEditEpoch();
    return mark;
}

} // namespace GameEngine::Scene
