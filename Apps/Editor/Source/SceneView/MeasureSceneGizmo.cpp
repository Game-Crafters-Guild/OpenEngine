#include "SceneView/MeasureSceneGizmo.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Ray.h"
#include "Mathematics/Vector3.h"
#include "SceneView/SceneViewEvents.h"
#include "Types/Color.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace GameEngine::Editor::SceneTools
{
namespace
{
constexpr std::uint32_t kEndpointHitHandle = 1u;
constexpr float kEndpointPickRadius = 0.16f;
constexpr float kEndpointScreenWorldFactor = 0.0048f;
constexpr float kSelectedEndpointScale = 1.35f;
constexpr float kHoveredEndpointScale = 1.18f;
constexpr float kEndpointMinWorldRadius = 0.025f;
constexpr float kEndpointMaxWorldRadius = 0.25f;

using Mathematics::Vector3;

Color MeasureColor(const Components::MeasureComponent& measure, float alphaScale)
{
    return Color(Math::Clamp01(measure.Color[0]),
                 Math::Clamp01(measure.Color[1]),
                 Math::Clamp01(measure.Color[2]),
                 Math::Clamp01(measure.Color[3] * alphaScale));
}

void DrawDottedWorldLine(GizmoRenderContext& context,
                         const Mathematics::WorldPosition& from,
                         const Mathematics::WorldPosition& to,
                         const Color& color,
                         float thickness,
                         float segmentLength)
{
    const Vector3 span = to - from;
    const float length = span.Length();
    if (length <= 0.0001f)
        return;

    const GizmoPoint base = context.ToDrawFrame(from);
    const float period = std::max(segmentLength, 0.001f) * 2.0f;
    for (float d = 0.0f; d < length; d += period)
    {
        context.DrawColoredLine(base + span * (d / length), base + span * (std::min(d + segmentLength, length) / length),
                                color, thickness);
    }
}

float DistancePointToRaySq(const Vector3& point, const GizmoRay& ray, float& outRayT)
{
    const float t = std::max(0.0f, Vector3::Dot(point - ray.origin, ray.direction));
    outRayT = t;
    return (point - Mathematics::RayPointAt(ray, t)).LengthSquared();
}

// The measure end nearest the eye along the pointer ray, among the ends within the pick radius of the ray.
struct NearestEndpoint
{
    bool Found = false;
    float RayDistance = 0.0f;
    ECS::EntityHandle Entity{};
    std::uint8_t Endpoint = 0;
};

// Keeps the end at the exact `point` in `nearest` when the anchor ray of `event` passes within the pick radius of it
// and it is nearer along the ray. The end and the ray are offsets from the event's anchor.
void ConsiderEndpoint(NearestEndpoint& nearest, const ScenePointerEvent& event, float pickRadiusSq,
                      ECS::EntityHandle entity, std::uint8_t endpoint, const Mathematics::WorldPosition& point)
{
    float rayDistance = 0.0f;
    if (DistancePointToRaySq(point - event.Anchor, event.AnchorRay, rayDistance) > pickRadiusSq)
        return;
    if (!nearest.Found || rayDistance < nearest.RayDistance)
        nearest = {true, rayDistance, entity, endpoint};
}

bool GetMeasureEndpointPosition(ECS::World* world,
                                const Components::MeasureComponent& measure,
                                std::uint8_t endpoint,
                                Mathematics::WorldPosition& out)
{
    if (!world)
        return false;
    return MeasureSceneGizmo::EndWorldPosition(*world, MeasureSceneGizmo::EndEntity(*world, measure, endpoint), out);
}

bool GetMeasureEndpointPosition(ECS::World* world, ECS::EntityHandle entity, std::uint8_t endpoint,
                                Mathematics::WorldPosition& out)
{
    if (!world || !entity.IsValid() || !world->IsValid(entity))
        return false;

    const auto* measure = world->GetComponent<Components::MeasureComponent>(entity);
    if (!measure || !ECS::Entity(world, entity).IsEnabled<Components::MeasureComponent>())
        return false;

    return GetMeasureEndpointPosition(world, *measure, endpoint, out);
}

// The exact point where the anchor ray of `event` meets the plane through `origin`, solved in the anchor's frame.
bool IntersectEndpointDragPlane(const ScenePointerEvent& event,
                                const Mathematics::WorldPosition& origin,
                                const Vector3& normal,
                                Mathematics::WorldPosition& out)
{
    const Vector3 planeNormal = normal.LengthSquared() <= 1.0e-8f ? Vector3(0.0f, 0.0f, 1.0f) : normal;

    float t = 0.0f;
    Vector3 hit;
    if (!Mathematics::IntersectRayPlane(event.AnchorRay, origin - event.Anchor, planeNormal, t, hit))
        return false;
    out = event.Anchor + hit;
    return true;
}

float ComputeEndpointWorldRadius(const GizmoRenderContext& context, const GizmoPoint& point, bool selected)
{
    float radius = 0.055f;
    if (context.HasOrthoHeight())
    {
        radius = std::max(0.0001f, context.GetOrthoHeight()) * kEndpointScreenWorldFactor;
    }
    else if (const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition())
    {
        const float distance = (point - context.ToDrawFrame(*eye)).Length();
        radius = std::clamp(distance * kEndpointScreenWorldFactor,
                            kEndpointMinWorldRadius,
                            kEndpointMaxWorldRadius);
    }

    return selected ? radius * kSelectedEndpointScale : radius;
}

void DrawEndpointTick(GizmoRenderContext& context,
                      const GizmoPoint& center,
                      const Color& color,
                      float endpointRadius)
{
    const Vector3* cameraUp = context.GetCameraUp();
    const Vector3 up = cameraUp ? *cameraUp : Vector3(0.0f, 1.0f, 0.0f);
    const float halfLength = endpointRadius * 3.2f;
    context.DrawColoredLine(center - up * halfLength, center + up * halfLength, color, 1.5f);
}

} // namespace

ECS::EntityHandle MeasureSceneGizmo::EndEntity(const ECS::World& world, const Components::MeasureComponent& measure,
                                               std::uint8_t endpoint)
{
    const ECS::EntityHandle end = endpoint == 1u ? measure.StartEntity : measure.EndEntity;
    return end.IsValid() && world.IsValid(end) ? end : ECS::EntityHandle{};
}

bool MeasureSceneGizmo::EndWorldPosition(ECS::World& world, ECS::EntityHandle end, Mathematics::WorldPosition& out)
{
    if (!end.IsValid() || !world.IsValid(end))
        return false;
    if (world.GetComponent<Components::Transform>(end))
    {
        out = Components::ComputeWorldPose(world, end).GetPosition();
        return true;
    }
    if (const auto* worldTransform = world.GetComponent<Components::WorldTransform>(end))
    {
        out = worldTransform->GetPosition();
        return true;
    }
    return false;
}

MeasureSceneGizmo::MeasureSceneGizmo(ECS::World& world)
    : m_World(&world), m_WorldGeneration(world.GetLifecycleResetGeneration())
{
}

void MeasureSceneGizmo::RefreshSelection() const
{
    const uint64 generation = m_World->GetLifecycleResetGeneration();
    if (generation != m_WorldGeneration)
    {
        m_WorldGeneration = generation;
        m_Selection = {};
    }
}

void MeasureSceneGizmo::SetEndpointPickedCallback(EndpointPickedCallback callback)
{
    m_OnEndpointPicked = std::move(callback);
}

void MeasureSceneGizmo::SetEndpointDragStartedCallback(EndpointDragStartedCallback callback)
{
    m_OnEndpointDragStarted = std::move(callback);
}

void MeasureSceneGizmo::SetEndpointDraggedCallback(EndpointDraggedCallback callback)
{
    m_OnEndpointDragged = std::move(callback);
}

void MeasureSceneGizmo::SetEndpointDragEndedCallback(EndpointDragEndedCallback callback)
{
    m_OnEndpointDragEnded = std::move(callback);
}

void MeasureSceneGizmo::SetHovered(ECS::EntityHandle entity)
{
    m_HoveredEntity = entity;
}

void MeasureSceneGizmo::SetViewportScaleCompensation(float scale)
{
    m_ViewportScaleCompensation = std::max(0.1f, scale);
}

void MeasureSceneGizmo::Render(GizmoRenderContext& context)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.Measures");
    ECS::World* world = m_World;
    if (!world)
        return;

    const MeasureEndpointSelection selected = Selection();

    world->Query<ECS::Read<Components::MeasureComponent>>()
        .Each([&](ECS::EntityHandle entity, const Components::MeasureComponent& measure)
        {

            Mathematics::WorldPosition start;
            Mathematics::WorldPosition end;
            if (!GetMeasureEndpointPosition(world, measure, 1u, start) ||
                !GetMeasureEndpointPosition(world, measure, 2u, end))
            {
                return;
            }

            const Color lineColor = MeasureColor(measure, 1.0f);
            const Color controlDotColor(0.0f, 0.0f, 0.0f, 0.92f);
            const Color hoveredControlDotColor(0.08f, 0.07f, 0.04f, 1.0f);
            const Color selectedControlDotColor(0.08f, 0.08f, 0.08f, 1.0f);
            const Color controlDotCenterColor(1.0f, 0.78f, 0.22f, 1.0f);
            const Color hoveredControlDotCenterColor(1.0f, 0.92f, 0.38f, 1.0f);

            const bool measureHovered = m_HoveredEntity == entity;
            const GizmoPoint startPoint = context.ToDrawFrame(start);
            const GizmoPoint endPoint = context.ToDrawFrame(end);
            if (!measure.Is2D)
            {
                if (measureHovered)
                {
                    const Color hoverLineColor(lineColor.r + (1.0f - lineColor.r) * 0.35f,
                                               lineColor.g + (1.0f - lineColor.g) * 0.35f,
                                               lineColor.b + (1.0f - lineColor.b) * 0.35f,
                                               Math::Clamp01(lineColor.a * 1.15f));
                    DrawDottedWorldLine(context, start, end, hoverLineColor, 2.4f, 0.12f);
                }
                DrawDottedWorldLine(context, start, end, lineColor, 1.5f, 0.12f);
            }

            const bool startSelected = selected.Entity == entity && selected.Endpoint == 1u;
            const bool endSelected = selected.Entity == entity && selected.Endpoint == 2u;
            const bool startHovered =
                measureHovered ||
                (m_HoveredEntity == measure.StartEntity) ||
                (m_LastHit.Entity == entity && m_LastHit.Endpoint == 1u);
            const bool endHovered =
                measureHovered ||
                (m_HoveredEntity == measure.EndEntity) ||
                (m_LastHit.Entity == entity && m_LastHit.Endpoint == 2u);
            const float startRadius =
                ComputeEndpointWorldRadius(context, startPoint, startSelected) * m_ViewportScaleCompensation *
                (startHovered && !startSelected ? kHoveredEndpointScale : 1.0f);
            const float endRadius =
                ComputeEndpointWorldRadius(context, endPoint, endSelected) * m_ViewportScaleCompensation *
                (endHovered && !endSelected ? kHoveredEndpointScale : 1.0f);
            const Color& startControlColor = startSelected
                ? selectedControlDotColor
                : (startHovered ? hoveredControlDotColor : controlDotColor);
            const Color& endControlColor = endSelected
                ? selectedControlDotColor
                : (endHovered ? hoveredControlDotColor : controlDotColor);
            const Color& startCenterColor =
                startHovered ? hoveredControlDotCenterColor : controlDotCenterColor;
            const Color& endCenterColor =
                endHovered ? hoveredControlDotCenterColor : controlDotCenterColor;
            const float startCenterScale = startHovered ? 0.50f : 0.42f;
            const float endCenterScale = endHovered ? 0.50f : 0.42f;
            DrawEndpointTick(context, startPoint, startControlColor, startRadius);
            DrawEndpointTick(context, endPoint, endControlColor, endRadius);
            context.DrawSolidSphere(startPoint, startRadius, startControlColor);
            context.DrawSolidSphere(endPoint, endRadius, endControlColor);
            context.DrawSolidSphere(startPoint, startRadius * startCenterScale, startCenterColor);
            context.DrawSolidSphere(endPoint, endRadius * endCenterScale, endCenterColor);
        });
}

GizmoHitResult MeasureSceneGizmo::HitTest(const ScenePointerEvent& event)
{
    ECS::World* world = m_World;
    if (!world)
        return {};

    NearestEndpoint nearest;
    const float pickRadius = kEndpointPickRadius * m_ViewportScaleCompensation;
    const float pickRadiusSq = pickRadius * pickRadius;

    world->Query<ECS::Read<Components::MeasureComponent>>()
        .Each([&](ECS::EntityHandle entity, const Components::MeasureComponent& measure)
        {
            Mathematics::WorldPosition start;
            Mathematics::WorldPosition end;
            if (!GetMeasureEndpointPosition(world, measure, 1u, start) ||
                !GetMeasureEndpointPosition(world, measure, 2u, end))
            {
                return;
            }

            ConsiderEndpoint(nearest, event, pickRadiusSq, entity, 1u, start);
            ConsiderEndpoint(nearest, event, pickRadiusSq, entity, 2u, end);
        });

    if (!nearest.Found)
    {
        m_LastHit = {};
        return {};
    }

    m_LastHit = {nearest.Entity, nearest.Endpoint};
    GizmoHitResult result{};
    result.hit = true;
    result.info.distance = nearest.RayDistance;
    result.info.kind = GizmoHitKind::Custom;
    result.info.handleId = kEndpointHitHandle;
    return result;
}

bool MeasureSceneGizmo::HandlePointerEvent(const ScenePointerEvent& event, const GizmoHit& hit)
{
    if (hit.handleId != kEndpointHitHandle)
    {
        return false;
    }

    if (event.button == PointerButton::Left && event.phase == PointerPhase::Down && m_LastHit.Entity.IsValid())
    {
        Selection() = {m_LastHit.Entity, m_LastHit.Endpoint};
        if (m_OnEndpointPicked)
            m_OnEndpointPicked(m_LastHit.Entity, m_LastHit.Endpoint);

        ECS::World* world = m_World;
        if (GetMeasureEndpointPosition(world, m_LastHit.Entity, m_LastHit.Endpoint, m_DragPlaneOrigin))
        {
            m_DragPlaneNormal = event.CameraForward;
            if (!IntersectEndpointDragPlane(event, m_DragPlaneOrigin, m_DragPlaneNormal, m_LastDragHit))
                m_LastDragHit = m_DragPlaneOrigin;

            m_DraggingEndpoint = true;
            if (m_OnEndpointDragStarted)
                m_OnEndpointDragStarted(m_LastHit.Entity, m_LastHit.Endpoint);
        }
        return true;
    }

    if (!m_DraggingEndpoint)
        return false;

    if (event.phase == PointerPhase::Move)
    {
        Mathematics::WorldPosition hitPoint;
        if (!IntersectEndpointDragPlane(event, m_DragPlaneOrigin, m_DragPlaneNormal, hitPoint))
            return true;

        const Vector3 delta = hitPoint - m_LastDragHit;
        m_LastDragHit = hitPoint;

        if (m_OnEndpointDragged)
            m_OnEndpointDragged(delta);
        return true;
    }

    if (event.phase == PointerPhase::Up)
    {
        m_DraggingEndpoint = false;
        if (m_OnEndpointDragEnded)
            m_OnEndpointDragEnded();
        return true;
    }

    return false;
}

} // namespace GameEngine::Editor::SceneTools
