#include "SceneView/ReflectionProbeGizmo.h"

#include <algorithm>
#include <cmath>

#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/Query.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Types/Color.h"

namespace GameEngine::Editor::SceneTools
{

using GameEngine::Components::ReflectionProbe;
using GameEngine::Components::WorldTransform;
using GameEngine::Mathematics::Vector3;

namespace
{

constexpr float kMinProbeExtent = 0.0001f;
constexpr int kEllipseSegments = 48;

// The probe's oriented box around its transform's position.
struct ProbeVolume
{
    Vector3 AxisX{1.0f, 0.0f, 0.0f};
    Vector3 AxisY{0.0f, 1.0f, 0.0f};
    Vector3 AxisZ{0.0f, 0.0f, 1.0f};
    Vector3 HalfExtents{0.0f, 0.0f, 0.0f};
    bool Valid = false;
};

ProbeVolume ExtractProbeVolume(const WorldTransform& xf)
{
    ProbeVolume volume{};

    const Vector3 ax(xf.Basis[0]);
    const Vector3 ay(xf.Basis[1]);
    const Vector3 az(xf.Basis[2]);
    const float sx = ax.Length();
    const float sy = ay.Length();
    const float sz = az.Length();
    if (sx <= kMinProbeExtent || sy <= kMinProbeExtent || sz <= kMinProbeExtent)
        return volume;

    volume.AxisX = ax / sx;
    volume.AxisY = ay / sy;
    volume.AxisZ = az / sz;
    volume.HalfExtents = Vector3(sx, sy, sz) * 0.5f;
    volume.Valid = true;
    return volume;
}

// Rotation-only probe frame relative to the probe's position: unit axes as columns, no translation.
Mathematics::Matrix4x4 MakeVolumeRotation(const ProbeVolume& volume)
{
    Mathematics::Matrix4x4 transform;
    transform[0] = glm::vec4(volume.AxisX.x, volume.AxisX.y, volume.AxisX.z, 0.0f);
    transform[1] = glm::vec4(volume.AxisY.x, volume.AxisY.y, volume.AxisY.z, 0.0f);
    transform[2] = glm::vec4(volume.AxisZ.x, volume.AxisZ.y, volume.AxisZ.z, 0.0f);
    transform[3] = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    return transform;
}

void DrawProbeIcon(GizmoRenderContext& ctx,
                   const GizmoPoint& pos,
                   const Vector3& right,
                   const Vector3& up,
                   float radius,
                   const Color& color,
                   float thickness)
{
    GizmoLineBatch batch(ctx, color, thickness);

    DrawCircleInto(batch, pos, right, radius, up, radius, 32);
    DrawCircleInto(batch, pos, right, radius * 0.58f, up, radius, 24);

    auto point = [&](float x, float y)
    {
        return pos + right * x * radius + up * y * radius;
    };

    batch.AddLine(point(-0.78f, 0.0f), point(0.78f, 0.0f));
    batch.AddLine(point(0.0f, -0.78f), point(0.0f, 0.78f));

    batch.AddLine(point(-0.35f, 0.35f), point(0.35f, -0.35f));
    batch.AddLine(point(-0.35f, -0.35f), point(0.35f, 0.35f));
}

} // namespace

void ReflectionProbeGizmo::SetSelection(const std::vector<GameEngine::ECS::EntityHandle>& entities)
{
    m_SelectedEntities = entities;
}

void ReflectionProbeGizmo::SetHovered(GameEngine::ECS::EntityHandle entity)
{
    m_HoveredEntity = entity;
}

void ReflectionProbeGizmo::Render(GizmoRenderContext& context)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.ReflectionProbes");
    GameEngine::ECS::World* world = context.GetWorld();
    if (!world)
        return;

    const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition();
    if (!eye)
        return;
    const GizmoPoint camPos = context.ToDrawFrame(*eye);
    const float orthoHeight = (context.HasOrthoHeight() && context.GetOrthoHeight() > 0.0f)
                                  ? context.GetOrthoHeight()
                                  : 0.0f;

    world->Query<
             GameEngine::ECS::Read<ReflectionProbe>,
             GameEngine::ECS::Read<WorldTransform>>()
        .Each([&](GameEngine::ECS::EntityHandle e,
                  const ReflectionProbe& probe,
                  const WorldTransform& xf)
              {
                  const bool isHovered = m_HoveredEntity.IsValid() && e == m_HoveredEntity;
                  const bool isSelected = std::find(m_SelectedEntities.begin(),
                                                    m_SelectedEntities.end(),
                                                    e) != m_SelectedEntities.end();
                  const bool emphasize = isHovered || isSelected;

                  const ProbeVolume volume = ExtractProbeVolume(xf);
                  if (!volume.Valid)
                      return;

                  const GizmoPoint pos = context.ToDrawFrame(xf.GetPosition());
                  const float iconRadius = ComputeGizmoIconWorldRadius(pos - camPos, orthoHeight);
                  // A probe that is neither selected nor hovered draws its icon only.
                  if (!emphasize && !context.IsInView(pos, iconRadius))
                      return;
                  Vector3 right;
                  Vector3 up;
                  BuildBillboardBasis(camPos - pos, right, up);

                  const Color iconColor(emphasize ? 0.65f : 0.36f,
                                        emphasize ? 0.90f : 0.76f,
                                        1.0f,
                                        emphasize ? 1.0f : 0.78f);
                  DrawProbeIcon(context, pos, right, up, iconRadius, iconColor, emphasize ? 2.0f : 1.35f);

                  if (!emphasize)
                      return;

                  const Color influenceColor(0.28f, 0.78f, 1.0f, isSelected ? 0.82f : 0.55f);
                  const Color blendColor(0.28f, 0.78f, 1.0f, isSelected ? 0.32f : 0.22f);
                  const Vector3& halfExtents = volume.HalfExtents;

                  if (probe.BoxProjection)
                  {
                      const GizmoFrame volumeTransform = context.ToDrawFrame(xf.GetPosition(), MakeVolumeRotation(volume));
                      const Vector3 boxMin = halfExtents * -1.0f;
                      context.DrawTransformedWireBox(volumeTransform, boxMin, halfExtents, influenceColor,
                                                     isSelected ? 1.6f : 1.2f);

                      const float blend = std::clamp(
                          probe.BlendDistance,
                          0.0f,
                          std::min({halfExtents.x, halfExtents.y, halfExtents.z}));
                      if (blend > 0.0f)
                      {
                          const Vector3 innerMax(std::max(0.0f, halfExtents.x - blend),
                                                 std::max(0.0f, halfExtents.y - blend),
                                                 std::max(0.0f, halfExtents.z - blend));
                          if (innerMax.x > 0.0f && innerMax.y > 0.0f && innerMax.z > 0.0f)
                          {
                              const Vector3 innerMin = innerMax * -1.0f;
                              context.DrawTransformedWireBox(volumeTransform, innerMin, innerMax, blendColor,
                                                             1.0f);
                          }
                      }

                      const GizmoPoint origin = pos + volume.AxisX * probe.OriginOffsetX +
                                             volume.AxisY * probe.OriginOffsetY +
                                             volume.AxisZ * probe.OriginOffsetZ;
                      if (std::fabs(probe.OriginOffsetX) > 0.0001f ||
                          std::fabs(probe.OriginOffsetY) > 0.0001f ||
                          std::fabs(probe.OriginOffsetZ) > 0.0001f)
                      {
                          const Color originColor(1.0f, 0.82f, 0.28f, 0.86f);
                          context.DrawColoredLine(pos, origin, originColor, 1.2f);
                          context.DrawWireSphere(origin, iconRadius * 0.45f, originColor, 1.0f);
                      }
                      return;
                  }

                  DrawWireEllipsoid(context, pos, volume.AxisX, volume.AxisY, volume.AxisZ, halfExtents,
                                    influenceColor, isSelected ? 1.6f : 1.2f, kEllipseSegments);

                  const float influenceRadius = std::max({halfExtents.x, halfExtents.y, halfExtents.z});
                  const float blend = std::clamp(probe.BlendDistance, 0.0f, influenceRadius);
                  if (blend > 0.0f)
                  {
                      const Vector3 innerHalf(std::max(0.0f, halfExtents.x - blend),
                                              std::max(0.0f, halfExtents.y - blend),
                                              std::max(0.0f, halfExtents.z - blend));
                      if (innerHalf.x > 0.0f && innerHalf.y > 0.0f && innerHalf.z > 0.0f)
                          DrawWireEllipsoid(context, pos, volume.AxisX, volume.AxisY, volume.AxisZ,
                                            innerHalf, blendColor, 1.0f, kEllipseSegments);
                  }
              });
}

} // namespace GameEngine::Editor::SceneTools
