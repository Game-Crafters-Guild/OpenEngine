#include "Markups/ConvertMarkupShapeCommand.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "EditorChangeNotifications.h"
#include "Markups/MarkupPathPort.h"
#include "Markups/MarkupPresentation.h"
#include "Markups/MarkupRegion/MarkupRegionPort.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "SceneView/SceneViewProjection.h"
#include "SplineECS/SplineService.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

// The world pose of the entity's parent; none for a root.
std::optional<Components::WorldTransform> ParentPose(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    if (!parent || !world.IsValid(parent->Entity))
        return std::nullopt;
    return MarkupPose(world, parent->Entity);
}

} // namespace

ConvertMarkupShapeCommand::ConvertMarkupShapeCommand(std::string label, ECS::World& world, ECS::EntityHandle entity,
                                                     EditorChangeNotifications* notifications, Shape shape)
    : m_Label(std::move(label)),
      m_World(world),
      m_Entity(entity),
      m_Notifications(notifications),
      m_Shape(std::move(shape))
{
    if (const auto* transform = world.GetComponent<Components::Transform>(entity))
        m_TransformBefore = *transform;
    if (const auto* placed = world.GetComponent<Components::WorldTransform>(entity))
        m_WorldBefore = *placed;
    else
    {
        m_WorldBefore.Position = m_TransformBefore.Position;
        m_WorldBefore.Basis = m_TransformBefore.Basis;
    }
    if (const auto* volume = world.GetComponent<Components::MarkupVolume>(entity))
        m_VolumeBefore = *volume;
}

ConvertMarkupShapeCommand::~ConvertMarkupShapeCommand()
{
    if (!m_Made || m_Applied)
        return;
    if (auto* splines = SplineECS::SplineService::TryGet())
        splines->DestroySpline(SplineECS::SplineHandle(m_Spline.SplineDataIndex, m_Spline.SplineDataGeneration));
}

void ConvertMarkupShapeCommand::MakeShape()
{
    const std::optional<Components::WorldTransform> parent = ParentPose(m_World, m_Entity);
    const Components::WorldTransform* parentPose = parent ? &*parent : nullptr;
    if (const auto* region = std::get_if<ConvertedRegion>(&m_Shape))
    {
        // The region stands where the volume's base stood. The volume is read in the sector of its position,
        // the world origin in sector (0,0,0).
        const Mathematics::WorldPosition frame = SceneTools::PointerAnchorOf(m_WorldBefore.GetPosition());
        const Mathematics::Vector3 inFrame = m_WorldBefore.GetPosition() - frame;
        const std::optional<MarkupWorldVolume> volume =
            MarkupWorldVolumeFromMatrix(m_VolumeBefore.Shape, frame, m_WorldBefore.ToMatrix4x4(inFrame));
        const float64 baseY = frame.Y + (volume ? 2.0f * volume->FrameCenter.y - volume->FrameTopY : inFrame.y);
        const RegionPlacement placement = NewRegionPlacement(region->Outline, parentPose, baseY);
        m_TransformAfter = placement.Local;
        m_WorldAfter = placement.World;
        m_World.AddComponentImmediate(m_Entity, m_TransformAfter);
        AddRegionParts(m_World, m_Entity, m_WorldAfter, region->Outline, region->Type, region->ExtrudeHeight);
        m_Region = *m_World.GetComponent<Components::MarkupRegion>(m_Entity);
        m_IsRegion = true;
    }
    else
    {
        const ConvertedPath& path = std::get<ConvertedPath>(m_Shape);
        const Components::Transform placed = NewPathPlacement(path.Points);
        m_WorldAfter.Position = placed.Position;
        m_WorldAfter.Basis = placed.Basis;
        m_TransformAfter = Components::LocalTransformUnder(m_WorldAfter, parentPose);
        m_World.AddComponentImmediate(m_Entity, m_TransformAfter);
        AddPathParts(m_World, m_Entity, m_WorldAfter, path.Points, path.Type);
    }
    m_Spline = *m_World.GetComponent<Components::SplineComponent>(m_Entity);
    m_Made = true;
}

void ConvertMarkupShapeCommand::Do()
{
    if (!m_World.IsValid(m_Entity))
        return;
    m_World.RemoveComponentImmediate<Components::MarkupVolume>(m_Entity);
    if (!m_Made)
    {
        MakeShape();
    }
    else
    {
        m_World.AddComponentImmediate(m_Entity, m_TransformAfter);
        m_World.AddComponentImmediate(m_Entity, m_WorldAfter);
        m_World.AddComponentImmediate(m_Entity, m_Spline);
        if (m_IsRegion)
            m_World.AddComponentImmediate(m_Entity, m_Region);
    }
    m_Applied = true;
    Announce();
}

void ConvertMarkupShapeCommand::Undo()
{
    if (!m_World.IsValid(m_Entity))
        return;
    m_World.RemoveComponentImmediate<Components::SplineComponent>(m_Entity);
    if (m_IsRegion)
        m_World.RemoveComponentImmediate<Components::MarkupRegion>(m_Entity);
    m_World.AddComponentImmediate(m_Entity, m_VolumeBefore);
    m_World.AddComponentImmediate(m_Entity, m_TransformBefore);
    m_World.AddComponentImmediate(m_Entity, m_WorldBefore);
    m_Applied = false;
    Announce();
}

// The entity's parts changed: the structure (panels, inspectors) and its transform, which the
// mark-up bridge stamps.
void ConvertMarkupShapeCommand::Announce()
{
    NotifyWorldStructure(m_Notifications, &m_World);
    if (m_Notifications)
        m_Notifications->NotifyComponentChange<Components::Transform>(&m_World, m_Entity,
                                                                      EditorChangeNotifications::ChangeKind::UndoRedo);
}

} // namespace GameEngine::Editor
