#include "SceneView/Gizmos/DDGIVolumeGizmo.h"

#include <algorithm>
#include <cmath>

#include "Components/Rendering/DDGIVolume.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/Query.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Types/Color.h"

namespace GameEngine::Editor::SceneTools
{

using GameEngine::Components::DDGIVolume;
using GameEngine::Components::WorldTransform;
using GameEngine::Mathematics::Vector3;

namespace
{

// Visualization-only cap: at Divisions=32 on a cubical volume the grid
// is up to 32^3 = 32768 probes, and drawing one marker per probe every frame
// while selected would be a real editor hitch. Subsample with a stride
// instead of drawing every probe past this cap — an authoring preview, not a
// claim about the actual traced probe count (the inspector's Divisions
// field is that source of truth).
constexpr int kMaxDrawnProbeMarkers = 4096;
constexpr float kProbeMarkerHalfExtent = 0.06f;

// A point of the volume icon: (x, y) in icon units on the camera-facing plane at `position`, scaled by `radius`.
GizmoPoint VolumeIconPoint(const GizmoPoint& position, const Vector3& right, const Vector3& up, float radius, float x, float y)
{
    return position + right * x * radius + up * y * radius;
}

// A small diamond-in-a-square icon — visually distinct from
// ReflectionProbeGizmo's circular icon at a glance.
void DrawVolumeIcon(GizmoRenderContext& context, const GizmoPoint& pos, const Vector3& right, const Vector3& up,
                    float radius, const Color& color, float thickness)
{
    GizmoLineBatch batch(context, color, thickness);

    const GizmoPoint corners[4] = {
        VolumeIconPoint(pos, right, up, radius, -0.8f, -0.8f),
        VolumeIconPoint(pos, right, up, radius, 0.8f, -0.8f),
        VolumeIconPoint(pos, right, up, radius, 0.8f, 0.8f),
        VolumeIconPoint(pos, right, up, radius, -0.8f, 0.8f)};
    for (int i = 0; i < 4; ++i)
        batch.AddLine(corners[i], corners[(i + 1) % 4]);

    const GizmoPoint diamond[4] = {
        VolumeIconPoint(pos, right, up, radius, 0.0f, -0.9f),
        VolumeIconPoint(pos, right, up, radius, 0.9f, 0.0f),
        VolumeIconPoint(pos, right, up, radius, 0.0f, 0.9f),
        VolumeIconPoint(pos, right, up, radius, -0.9f, 0.0f)};
    for (int i = 0; i < 4; ++i)
        batch.AddLine(diamond[i], diamond[(i + 1) % 4]);
}

void DrawProbeMarker(GizmoLineBatch& batch, const GizmoPoint& pos, float halfExtent)
{
    const Vector3 alongX(halfExtent, 0.0f, 0.0f);
    const Vector3 alongY(0.0f, halfExtent, 0.0f);
    const Vector3 alongZ(0.0f, 0.0f, halfExtent);
    batch.AddLine(pos - alongX, pos + alongX);
    batch.AddLine(pos - alongY, pos + alongY);
    batch.AddLine(pos - alongZ, pos + alongZ);
}

} // namespace

void DDGIVolumeGizmo::SetSelection(const std::vector<GameEngine::ECS::EntityHandle>& entities)
{
    m_SelectedEntities = entities;
}

void DDGIVolumeGizmo::SetHovered(GameEngine::ECS::EntityHandle entity)
{
    m_HoveredEntity = entity;
}

void DDGIVolumeGizmo::Render(GizmoRenderContext& context)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.DDGIVolumes");
    GameEngine::ECS::World* world = context.GetWorld();
    if (!world)
        return;

    const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition();
    if (!eye)
        return;
    const GizmoPoint camPos = context.ToDrawFrame(*eye);
    // DDGIVolumeSystem fits a followed volume to the eye in 32-bit world space: the gizmo draws that center
    // from the world origin.
    const Vector3 eyeFromWorldOrigin = *eye - Mathematics::WorldPosition{};
    const GizmoPoint worldOrigin = context.ToDrawFrame(Mathematics::WorldPosition{});
    const float orthoHeight = (context.HasOrthoHeight() && context.GetOrthoHeight() > 0.0f)
                                  ? context.GetOrthoHeight()
                                  : 0.0f;

    world->Query<
             GameEngine::ECS::Read<DDGIVolume>,
             GameEngine::ECS::Read<WorldTransform>>()
        .Each(
            [&](GameEngine::ECS::EntityHandle e, const DDGIVolume& volume, const WorldTransform& xf)
            {
                const bool isHovered = m_HoveredEntity.IsValid() && e == m_HoveredEntity;
                const bool isSelected =
                    std::find(m_SelectedEntities.begin(), m_SelectedEntities.end(), e) !=
                    m_SelectedEntities.end();
                const bool emphasize = isHovered || isSelected;

                // Translation places the volume; its scale sizes it (unit cube
                // × transform scale — DDGIVolume.h's doc). v1 ignores rotation
                // only, so this is still a plain world-axis-aligned box and no
                // oriented-box math is needed.
                const GizmoPoint pos = context.ToDrawFrame(xf.GetPosition());

                Vector3 right;
                Vector3 up;
                BuildBillboardBasis(camPos - pos, right, up);
                const float iconRadius = ComputeGizmoIconWorldRadius(pos - camPos, orthoHeight);
                const Color iconColor(emphasize ? 1.0f : 0.85f, emphasize ? 0.65f : 0.45f, 0.15f,
                                      emphasize ? 1.0f : 0.78f);
                DrawVolumeIcon(context, pos, right, up, iconRadius, iconColor, emphasize ? 2.0f : 1.35f);

                // Selection must not force the lattice on. The only way to reach the
                // ShowProbes checkbox is to select the volume, so ORing selection in
                // here made the checkbox a no-op at exactly the moment it is used.
                // Selection still emphasises the icon and draws the bounds box below.
                const bool drawProbes = volume.ShowProbes;

                if (!emphasize && !drawProbes)
                    return;

                // Same derivation the extraction system feeds the GPU, so the
                // drawn box is exactly the sampled box.
                Vector3 halfExtents = Engine::Renderer::DDGIProbeFeature::ComputeVolumeHalfExtents(
                    xf.ToMatrix4x4(Vector3{}));

                // A following volume is not where its transform says it is, so
                // draw it where DDGIVolumeSystem::ApplyCameraFit puts it. The
                // gizmo cannot see that system's hysteresis state, so this
                // tracks the camera continuously while the runtime grid moves
                // in steps: the box is right whenever the camera is at rest,
                // which is when anyone reads it.
                GizmoPoint centre = pos;
                if (volume.Fit == Components::DDGIVolumeFit::FollowCamera)
                {
                    // A followed volume ignores the transform entirely: its size
                    // comes from FollowRange and its centre from the camera, by the
                    // same functions DDGIVolumeSystem::ApplyCameraFit calls.
                    const Vector3 gridSizeWS = Engine::Renderer::DDGIProbeFeature::ComputeFollowGridSize(
                        volume.FollowRange, volume.FollowHeightFraction);
                    halfExtents = gridSizeWS * 0.5f;
                    centre = worldOrigin + Engine::Renderer::DDGIProbeFeature::SnapToProbeGrid(
                                               eyeFromWorldOrigin, gridSizeWS, volume.Divisions)
                                               .CentreWS;
                }
                if (emphasize)
                {
                    const Color boxColor(1.0f, 0.72f, 0.2f, isSelected ? 0.85f : 0.55f);
                    context.DrawWireBox(centre, halfExtents, boxColor,
                                        isSelected ? 1.6f : 1.2f);
                }

                if (!drawProbes)
                    return;

                const Vector3 gridSizeWS = halfExtents * 2.0f;
                int32_t probeCount[3];
                Engine::Renderer::DDGIProbeFeature::ComputeProbeGridLayout(gridSizeWS, volume.Divisions,
                                                                           probeCount);
                const int32_t probeTotal = probeCount[0] * probeCount[1] * probeCount[2];
                const int32_t stride = std::max(1, probeTotal / kMaxDrawnProbeMarkers);

                const Color markerColor(0.35f, 0.85f, 1.0f, 0.7f);
                GizmoLineBatch batch(context, markerColor, 1.0f);
                const GizmoPoint gridMin = centre - halfExtents;
                for (int32_t idx = 0; idx < probeTotal; idx += stride)
                {
                    const int32_t x = idx % probeCount[0];
                    const int32_t y = (idx / probeCount[0]) % probeCount[1];
                    const int32_t z = idx / (probeCount[0] * probeCount[1]);
                    const Vector3 t(
                        probeCount[0] > 1 ? static_cast<float>(x) / static_cast<float>(probeCount[0] - 1)
                                          : 0.5f,
                        probeCount[1] > 1 ? static_cast<float>(y) / static_cast<float>(probeCount[1] - 1)
                                          : 0.5f,
                        probeCount[2] > 1 ? static_cast<float>(z) / static_cast<float>(probeCount[2] - 1)
                                          : 0.5f);
                    const GizmoPoint probePos =
                        gridMin + Vector3(t.x * gridSizeWS.x, t.y * gridSizeWS.y, t.z * gridSizeWS.z);
                    DrawProbeMarker(batch, probePos, kProbeMarkerHalfExtent);
                }
            });
}

} // namespace GameEngine::Editor::SceneTools
