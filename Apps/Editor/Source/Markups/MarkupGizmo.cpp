#include "Markups/MarkupGizmo.h"

#include "Core/Application.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "Markups/MarkupEditorBridge.h"
#include "Markups/MarkupPresentation.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Types/Color.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Editor
{

using Components::MarkupVolumeShape;
using Mathematics::Vector3;
using SceneTools::GizmoRenderContext;

namespace
{

// The fill's opacity at rest and selected or hovered; the outline's at rest and highlighted.
constexpr float kFillAlpha = 0.18f;
constexpr float kSelectedFillAlpha = 0.3f;
constexpr float kOutlineAlpha = 0.9f;
constexpr float kHighlightOutlineAlpha = 1.0f;
// The selection's second outline sits this fraction of the bounding radius outside the first:
// the overlay pass draws every line one pixel wide, so a doubled outline is its "thicker".
constexpr float kSelectedOutlineGrow = 0.015f;
// A path's band: at least this many meters either side of its line, growing with the camera's
// distance (kPathWidthPerMeter of it) so the band keeps a few pixels' width; at the fill's opacity
// (stronger highlighted).
constexpr float kPathBandHalfWidth = MarkupECS::kPathEdgeOffsets.front(); // its ground is read there
constexpr float kPathWidthPerMeter = 0.012f;
// The line and the band stand kPathLiftPerMeter of the camera's distance above the ground they are
// sampled on (its ground carries no lift of its own), never under kPathMinLift. The ground is the
// terrain's full-detail height and the terrain draws coarser with distance, so the band needs a lift
// that grows with it to stay above the displayed surface at range, while near the camera 0.1 % is a
// pixel or two and does not stand the band visibly off a crest into the sky. A band projected onto
// the rendered depth would need no lift; until then this is the trade.
constexpr float kPathMinLift = 0.05f;
constexpr float kPathLiftPerMeter = 0.001f;
constexpr float kPathBandAlpha = 0.35f;
constexpr float kHighlightPathBandAlpha = 0.6f;
// The fills draw after the scene's opaque gizmo meshes (layer 0), sorted back to front.
constexpr std::int32_t kFillLayer = 1;
constexpr float kLineThickness = 1.0f;

Mathematics::Matrix4x4 BoxFrame(const MarkupWorldVolume& volume)
{
    Mathematics::Matrix4x4 frame;
    for (int axis = 0; axis < 3; ++axis)
        frame[axis] = {volume.Axes[axis].x, volume.Axes[axis].y, volume.Axes[axis].z, 0.0f};
    frame[3] = {volume.FrameCenter.x, volume.FrameCenter.y, volume.FrameCenter.z, 1.0f};
    return frame;
}

void DrawFill(GizmoRenderContext& context, const MarkupWorldVolume& volume, const Color& color)
{
    const SceneTools::GizmoPoint center = context.ToDrawFrame(volume.Anchor) + volume.FrameCenter;
    if (volume.Shape == MarkupVolumeShape::Sphere)
        context.DrawSolidSphere(center, volume.BoundingRadius, color);
    else
        context.DrawSolidOrientedBox(center, volume.HalfExtents, volume.Axes, color);
}

// The outline grown by `grow` meters; a sphere draws three rings when `rings`, else the one
// circle facing the world point `eye`.
void DrawOutline(GizmoRenderContext& context, const MarkupWorldVolume& volume, const Color& color, float grow,
                 bool rings, const Mathematics::WorldPosition& eye)
{
    if (volume.Shape == MarkupVolumeShape::Sphere)
    {
        const float radius = volume.BoundingRadius + grow;
        const SceneTools::GizmoPoint center = context.ToDrawFrame(volume.Anchor) + volume.FrameCenter;
        if (rings)
        {
            SceneTools::DrawWireEllipsoid(context, center, volume.Axes[0], volume.Axes[1], volume.Axes[2],
                                          Vector3(radius, radius, radius), color, kLineThickness);
            return;
        }
        const Vector3 toCamera = ((eye - volume.Anchor) - volume.FrameCenter).NormalizeOrZero();
        context.DrawWireCircle(center, toCamera.LengthSquared() > 0.0f ? toCamera : Vector3(0.0f, 1.0f, 0.0f),
                               radius, color, kLineThickness);
        return;
    }
    const Vector3 half = volume.HalfExtents + Vector3(grow, grow, grow);
    context.DrawTransformedWireBox(context.ToDrawFrame(volume.Anchor, BoxFrame(volume)), half * -1.0f, half, color,
                                   kLineThickness);
}

// A region's walls and lid as one triangle list, in its display's frame.
void DrawRegionFill(GizmoRenderContext& context, const MarkupECS::MarkupRegionDisplayCache::Entry& region,
                    const Color& color, std::vector<Vector3>& scratch)
{
    const MarkupECS::MarkupRegionMesh& mesh = region.Mesh;
    scratch.clear();
    scratch.reserve(mesh.Vertices.size());
    for (const MarkupECS::MarkupRegionVertex& vertex : mesh.Vertices)
        scratch.push_back(vertex.Position);
    if (!scratch.empty())
        context.DrawTriangles(context.ToDrawFrame(region.GroundKey.Anchor), scratch.data(), scratch.size(), color);
}

// The outward normal on the ground plane at ring point `i` (the ring counter-clockwise from
// above, not closed by a repeated point): the mean of its two edges' outward normals.
Vector3 RingOutward(std::span<const Vector3> ring, std::size_t i)
{
    const Vector3& previous = ring[(i + ring.size() - 1) % ring.size()];
    const Vector3& next = ring[(i + 1) % ring.size()];
    const Vector3 along = next - previous;
    return Vector3(along.z, 0.0f, -along.x).NormalizeOrZero();
}

// One sample of a path's band seen from `eye` (the display's frame): the line's point and the band's
// edges, lifted. The half width and the lift grow with the sample's distance, so a long path keeps a
// few pixels of band along its length.
struct PathBandSample
{
    Vector3 Left;
    Vector3 Center;
    Vector3 Right;
};

PathBandSample PathBandAt(const MarkupECS::MarkupRegionGround& ground, std::size_t i, const Vector3& eye)
{
    const Vector3& point = ground.Outline[i];
    const float distance = (point - eye).Length();
    const float halfWidth = std::max(kPathBandHalfWidth, distance * kPathWidthPerMeter);
    const float lift = std::max(kPathMinLift, distance * kPathLiftPerMeter);
    const Vector3 across = MarkupECS::PathAcross(ground.Outline, i) * halfWidth;
    const Vector3 left = point - across;
    const Vector3 right = point + across;
    return PathBandSample{Vector3(left.x, MarkupECS::PathEdgeHeight(ground, i, -1.0f, halfWidth) + lift, left.z),
                          point + Vector3(0.0f, lift, 0.0f),
                          Vector3(right.x, MarkupECS::PathEdgeHeight(ground, i, 1.0f, halfWidth) + lift, right.z)};
}

// A path's display `region`, seen from the world point `eye`: its line along the draped samples and
// a translucent band either side of it on the ground, all lifted off it, so the way reads as a
// glowing ribbon on the terrain; a selected path's line is doubled at the band's edges.
void DrawPath(GizmoRenderContext& context, const MarkupECS::MarkupRegionDisplayCache::Entry& region,
              const Mathematics::WorldPosition& eye, const Color& lineColor, const Color& bandColor, bool selected,
              std::vector<Vector3>& scratch)
{
    const MarkupECS::MarkupRegionGround& ground = region.Ground;
    const std::vector<Vector3>& line = ground.Outline;
    if (line.size() < 2)
        return;
    const SceneTools::GizmoPoint base = context.ToDrawFrame(region.GroundKey.Anchor);
    const Vector3 eyeInFrame = eye - region.GroundKey.Anchor;
    scratch.clear();
    PathBandSample a = PathBandAt(ground, 0, eyeInFrame);
    for (std::size_t i = 0; i + 1 < line.size(); ++i)
    {
        const PathBandSample b = PathBandAt(ground, i + 1, eyeInFrame);
        scratch.insert(scratch.end(), {a.Left, b.Left, b.Center, a.Left, b.Center, a.Center, a.Center, b.Center,
                                       b.Right, a.Center, b.Right, a.Right});
        a = b;
    }
    context.SetTriangleLayer(kFillLayer);
    context.DrawTriangles(base, scratch.data(), scratch.size(), bandColor);
    context.SetTriangleLayer(0);
    scratch.clear();
    a = PathBandAt(ground, 0, eyeInFrame);
    for (std::size_t i = 0; i + 1 < line.size(); ++i)
    {
        const PathBandSample b = PathBandAt(ground, i + 1, eyeInFrame);
        scratch.insert(scratch.end(), {a.Center, b.Center});
        if (selected)
            scratch.insert(scratch.end(), {a.Left, b.Left, a.Right, b.Right});
        a = b;
    }
    context.DrawColoredLines(base, scratch.data(), scratch.size() / 2, lineColor, kLineThickness);
}

// The region's rings at their base and along their top edge, `grow` meters out of each ring on
// the ground plane; an outline that is not closed, at its base only.
void DrawRegionOutline(GizmoRenderContext& context, const MarkupECS::MarkupRegionDisplayCache::Entry& region,
                       const Color& color, float grow, std::vector<Vector3>& scratch)
{
    const MarkupECS::MarkupRegionGround& ground = region.Ground;
    const bool closed = ground.Closed;
    const Vector3 lift(0.0f, region.ExtrudeHeight, 0.0f);
    scratch.clear();
    for (std::size_t r = 0; r < ground.GetRingCount(); ++r)
    {
        const std::span<const Vector3> ring = ground.GetRing(r);
        const std::size_t edges = closed ? ring.size() : ring.size() - 1;
        for (std::size_t i = 0; i < edges && ring.size() >= 2; ++i)
        {
            const std::size_t next = (i + 1) % ring.size();
            Vector3 from = ring[i];
            Vector3 to = ring[next];
            if (closed && grow > 0.0f)
            {
                from = from + RingOutward(ring, i) * grow;
                to = to + RingOutward(ring, next) * grow;
            }
            scratch.insert(scratch.end(), {from, to});
            if (closed)
                scratch.insert(scratch.end(), {from + lift, to + lift});
        }
    }
    if (!scratch.empty())
        context.DrawColoredLines(context.ToDrawFrame(region.GroundKey.Anchor), scratch.data(), scratch.size() / 2,
                                 color, kLineThickness);
}

} // namespace

void MarkupGizmo::SetViewFrustum(const MarkupViewFrustum* frustum)
{
    m_Frustum.reset();
    if (frustum)
        m_Frustum = *frustum;
}

Color MarkupGizmo::OutlineColor(const MarkupDrawItem& item)
{
    if (item.Hovered && !item.Selected)
        return Color(kMarkupAccentColor.r, kMarkupAccentColor.g, kMarkupAccentColor.b, kHighlightOutlineAlpha);
    const float alpha = item.Selected ? kHighlightOutlineAlpha : kOutlineAlpha;
    return Color(item.DisplayColor.r, item.DisplayColor.g, item.DisplayColor.b, alpha);
}

void MarkupGizmo::Render(GizmoRenderContext& context)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.Markups");
    const MarkupEditorBridge* bridge = MarkupEditorBridge::TryGet();
    ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    if (!bridge || !world)
        return;
    const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition();
    const Application* application = Application::Get();
    Draw(context, *world, *bridge, bridge->GetHighlight(), eye ? *eye : Mathematics::WorldPosition{},
         application ? application->GetFrameCount() : 0);
}

void MarkupGizmo::Draw(GizmoRenderContext& context, ECS::World& world, const MarkupEditorBridge& bridge,
                       const MarkupHighlightState& highlight, const Mathematics::WorldPosition& eye, uint64 frame)
{
    std::size_t filled = m_CollectedBodies;
    if (!m_Collected)
        filled = CollectMarkupDrawItems(world, bridge, highlight, eye, m_Frustum ? &*m_Frustum : nullptr, frame,
                                        m_Items, m_ExcludedScratch);
    const std::vector<MarkupDrawItem>& items = m_Collected ? *m_Collected : m_Items;
    if (items.empty())
        return;

    context.SetTriangleLayer(kFillLayer);
    for (std::size_t index = 0; m_DrawsFills && index < filled; ++index)
    {
        const MarkupDrawItem& item = items[index];
        if (!item.DrawsBody() || item.Path)
            continue;
        const ColorSRGB body = item.Hovered ? MarkupHoverColor(item.DisplayColor) : item.DisplayColor;
        const Color color(body.r, body.g, body.b, item.Selected || item.Hovered ? kSelectedFillAlpha : kFillAlpha);
        if (item.Region)
            DrawRegionFill(context, *item.Region, color, m_Scratch);
        else
            DrawFill(context, item.Volume, color);
    }
    context.SetTriangleLayer(0);

    for (std::size_t index = 0; index < items.size(); ++index)
    {
        const MarkupDrawItem& item = items[index];
        if (item.Path)
        {
            const ColorSRGB band = item.Hovered ? MarkupHoverColor(item.DisplayColor) : item.DisplayColor;
            const bool highlighted = item.Selected || item.Hovered;
            DrawPath(context, *item.Region, eye, OutlineColor(item),
                     Color(band.r, band.g, band.b, highlighted ? kHighlightPathBandAlpha : kPathBandAlpha), item.Selected,
                     m_Scratch);
            continue;
        }
        if (item.Region)
        {
            DrawRegionOutline(context, *item.Region, OutlineColor(item), 0.0f, m_Scratch);
            if (item.Selected)
                DrawRegionOutline(context, *item.Region, OutlineColor(item),
                                  item.Volume.BoundingRadius * kSelectedOutlineGrow, m_Scratch);
            continue;
        }
        // A filled sphere draws its rings; under the glow, whose rim already draws its silhouette,
        // the one circle facing the camera, as past the cap. From inside a sphere no circle faces
        // the camera: it draws its rings.
        const bool rings = (m_DrawsFills && index < filled) || item.CameraInside;
        DrawOutline(context, item.Volume, OutlineColor(item), 0.0f, rings, eye);
        if (item.Selected)
            DrawOutline(context, item.Volume, OutlineColor(item), item.Volume.BoundingRadius * kSelectedOutlineGrow,
                        rings, eye);
    }
}

} // namespace GameEngine::Editor
