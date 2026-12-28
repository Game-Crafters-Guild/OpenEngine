#include "SceneView/SceneViewport/SceneViewportEdits.h"

#include "EditorChangeNotifications.h"
#include "SceneView/MeasureSceneGizmo.h"
#include "UndoRedo/DuplicateEntitiesCommand.h"
#include "UndoRedo/SceneViewDropUndoCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Components/TransformDirtyFeed.h"
#include "ECS/World.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Types/ColorUtils.h"

#include <memory>
#include <string>
#include <utility>

namespace GameEngine
{

namespace
{

Components::Transform MakeTransform(const Mathematics::WorldPosition& point)
{
    Components::Transform transform{};
    transform.Position = point;
    return transform;
}

void AddMeasureEndpoint(ECS::World& world,
                        ECS::EntityHandle endpoint,
                        ECS::EntityHandle root,
                        std::string_view name,
                        const Mathematics::WorldPosition& localPoint,
                        std::uint32_t order)
{
    Components::Parent parent{};
    parent.Entity = root;
    Components::HierarchyOrder hierarchyOrder{};
    hierarchyOrder.order = order;
    world.AddComponentImmediate(endpoint, Components::MakeName(name));
    world.AddComponentImmediate(endpoint, MakeTransform(localPoint));
    world.AddComponentImmediate(endpoint, parent);
    world.AddComponentImmediate(endpoint, hierarchyOrder);
}

} // namespace

SceneViewportEdits::SceneViewportEdits(ECS::World& world, const SceneViewportBinding& binding)
    : m_World(world)
    , m_Binding(binding)
{
}

ECS::EntityHandle SceneViewportEdits::CreateMeasure(const Mathematics::WorldPosition& start,
                                                    const Mathematics::WorldPosition& end,
                                                    bool is2D,
                                                    std::uint32_t colorArgb)
{
    if (m_Binding.Undo)
        m_Binding.Undo->CommitPendingEdit();
    constexpr float kMinLengthSquared = 1.0e-8f;
    if ((end - start).LengthSquared() < kMinLengthSquared)
        return {};

    ECS::World& world = m_World;
    // The center is exact in double; each end is its offset from it in double, so an end composes to its saved
    // point within one rounding of a double.
    const Mathematics::WorldPosition center = start + end.ExactOffsetFrom(start) * 0.5;
    const ECS::EntityHandle root = Editor::MakeSceneEntity(world, "Measure", MakeTransform(center));
    if (!root.IsValid())
        return {};

    const ECS::EntityHandle startEntity = world.CreateEntity();
    const ECS::EntityHandle endEntity = world.CreateEntity();
    if (!startEntity.IsValid() || !endEntity.IsValid())
        return root;
    AddMeasureEndpoint(world, startEntity, root, "Measure Start",
                       Mathematics::WorldPosition{} + start.ExactOffsetFrom(center), 0);
    AddMeasureEndpoint(world, endEntity, root, "Measure End",
                       Mathematics::WorldPosition{} + end.ExactOffsetFrom(center), 1);

    const ColorLinear color = ColorUtils::UnpackArgb(colorArgb);
    Components::MeasureComponent measure{};
    measure.Color[0] = color.r;
    measure.Color[1] = color.g;
    measure.Color[2] = color.b;
    measure.Color[3] = color.a;
    measure.Start = start;
    measure.End = end;
    measure.StartEntity = startEntity;
    measure.EndEntity = endEntity;
    measure.Is2D = is2D;
    world.AddComponentImmediate(root, measure);

    if (m_Binding.Undo)
    {
        m_Binding.Undo->CommitAlreadyApplied(std::make_unique<Editor::DuplicateEntitiesCommand>(
            "Create Measure", Editor::NewEntitiesKind::Created, &world, m_Binding.Notifications,
            std::vector<ECS::EntityHandle>{root, startEntity, endEntity}, nullptr, nullptr));
    }
    MarkStructureChanged();
    return root;
}

void SceneViewportEdits::MoveMeasureEnd(ECS::World& world, ECS::EntityHandle measureEntity, std::uint8_t endpoint,
                                        const Mathematics::WorldPosition& point)
{
    auto* measure = world.GetComponentForWrite<Components::MeasureComponent>(measureEntity);
    if (!measure)
        return;
    (endpoint == 1u ? measure->Start : measure->End) = point;
    const ECS::EntityHandle endEntity = Editor::SceneTools::MeasureSceneGizmo::EndEntity(world, *measure, endpoint);
    if (!endEntity.IsValid())
        return;

    if (auto* transform = world.GetComponentForWrite<Components::Transform>(endEntity))
        transform->Position = Components::LocalPositionUnder(Components::ComputeParentWorldPose(world, endEntity), point);
    if (auto* worldTransform = world.GetComponentForWrite<Components::WorldTransform>(endEntity))
    {
        worldTransform->Position = point;
        Components::BumpWorldTransform(world, endEntity, *worldTransform);
    }
}

void SceneViewportEdits::RecordDrop(std::vector<ECS::EntityHandle> roots,
                                    const DropSelection& before,
                                    const DropSelection& after,
                                    ApplySelectionFn applySelection)
{
    if (!m_Binding.Undo || roots.empty())
        return;
    std::string name = Editor::SceneViewDropUndoCommand::NameFor(m_World, roots);
    m_Binding.Undo->CommitAlreadyApplied(std::make_unique<Editor::SceneViewDropUndoCommand>(std::move(name),
                                                                                          &m_World,
                                                                                          m_Binding.Notifications,
                                                                                          std::move(roots),
                                                                                          before.Items,
                                                                                          before.Anchor,
                                                                                          after.Items,
                                                                                          after.Anchor,
                                                                                          std::move(applySelection)));
}

void SceneViewportEdits::MarkStructureChanged()
{
    Editor::NotifyWorldStructure(m_Binding.Notifications, &m_World);
    if (m_Binding.OnDirty)
        m_Binding.OnDirty();
}

} // namespace GameEngine
