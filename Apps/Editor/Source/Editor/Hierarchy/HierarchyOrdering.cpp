#include "Editor/Hierarchy/HierarchyOrdering.h"

#include "Editor/Hierarchy/HierarchyReparent.h"

#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace GameEngine {
namespace Editor {

ECS::EntityHandle MakeSceneEntity(ECS::World& world, std::string_view name, const Components::Transform& transform,
                                  ECS::EntityHandle parent)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    if (!entity.IsValid())
        return {};
    world.AddComponentImmediate(entity, transform);
    if (!name.empty())
        world.AddComponentImmediate(entity, Components::MakeName(name));
    if (parent.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parent});
    GivePlacesToNewRows(world, std::span(&entity, 1));
    return entity;
}

void GivePlacesToNewRows(ECS::World& world, std::span<const ECS::EntityHandle> last)
{
    std::vector<ECS::EntityHandle> rows = Components::EntitiesWithNoPlace(world);
    std::erase_if(rows, [last](ECS::EntityHandle row) { return std::ranges::find(last, row) != last.end(); });
    rows.insert(rows.end(), last.begin(), last.end());
    if (rows.empty())
        return;

    std::int32_t place = Components::HighestHierarchyOrder(world);
    for (const ECS::EntityHandle row : rows)
    {
        if (!world.IsValid(row) || world.HasComponent<Components::HierarchyOrder>(row))
            continue;
        place += Components::kHierarchyOrderStep;
        world.AddComponentImmediate(row, Components::HierarchyOrder{place});
    }
}

void SortByHierarchyOrder(ECS::World& world, std::vector<ECS::EntityHandle>& entities)
{
    std::sort(entities.begin(), entities.end(), [&world](const ECS::EntityHandle& a, const ECS::EntityHandle& b) {
        return Components::PrecedesAmongSiblings(world, a, b);
    });
}

std::vector<ECS::EntityHandle> ChildrenInHierarchyOrder(ECS::World& world, ECS::EntityHandle parent)
{
    std::vector<ECS::EntityHandle> children = world.GetAliveEntitiesSnapshot();
    std::erase_if(children, [&world, parent](ECS::EntityHandle entity)
                  { return GetEffectiveParent(world, entity) != parent; });
    SortByHierarchyOrder(world, children);
    return children;
}

void WriteSiblingOrder(ECS::World& world, std::span<const ECS::EntityHandle> siblings)
{
    for (std::size_t i = 0; i < siblings.size(); ++i)
    {
        const ECS::EntityHandle e = siblings[i];
        if (!e.IsValid() || !world.IsValid(e))
            continue;
        Components::HierarchyOrder o{};
        o.order = static_cast<std::int32_t>(i) * Components::kHierarchyOrderStep;
        world.AddComponentImmediate(e, o);
    }
}

} // namespace Editor
} // namespace GameEngine
