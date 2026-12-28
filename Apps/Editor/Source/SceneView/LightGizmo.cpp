#include "SceneView/LightGizmo.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "Components/Rendering/Light.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/Query.h"
#include "Editor/Settings/SceneViewSettings.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/VectorOps.h"
#include "SceneView/Gizmos/GizmoLineShape.h"
#include "SceneView/Gizmos/GizmoUnitCircle.h"
#include "Types/Color.h"

namespace GameEngine::Editor::SceneTools
{

using GameEngine::Components::Light;
using GameEngine::Components::LightType;
using GameEngine::Components::WorldTransform;
using GameEngine::Mathematics::Vector2;
using GameEngine::Mathematics::Vector3;

namespace
{

constexpr int kRingSegments = 32;
// The lengths of the aim arrows, in icon radii.
constexpr float kDirectionalArrowLength = 6.0f;
constexpr float kAreaArrowLength = 3.0f;

const Vector3 kUnitX(1.0f, 0.0f, 0.0f);
const Vector3 kUnitY(0.0f, 1.0f, 0.0f);
const Vector3 kUnitZ(0.0f, 0.0f, 1.0f);

void AppendLine(std::vector<Vector3>& lines, const Vector3& from, const Vector3& to)
{
    lines.push_back(from);
    lines.push_back(to);
}

// Appends the open path through `points` in the xy plane.
void AppendPath(std::vector<Vector3>& lines, std::span<const Vector2> points)
{
    for (std::size_t i = 1; i < points.size(); ++i)
        AppendLine(lines, Vector3(points[i - 1].x, points[i - 1].y, 0.0f), Vector3(points[i].x, points[i].y, 0.0f));
}

// Appends an arrow from the origin to `length` along +z: the shaft and a head of four lines.
void AppendArrow(std::vector<Vector3>& lines, float length)
{
    const Vector3 tip = kUnitZ * length;
    const Vector3 headBase = kUnitZ * (length - length * 0.18f);
    const float headWidth = length * 0.08f;
    AppendLine(lines, Vector3(), tip);
    for (const Vector3& side : {kUnitX * -headWidth, kUnitX * headWidth, kUnitY * -headWidth, kUnitY * headWidth})
        AppendLine(lines, tip, headBase + side);
}

// A directional light's icon in the xy plane, a sun: a ring and eight rays. The unit is the icon radius.
std::vector<Vector3> SunIconLines()
{
    constexpr int kRayCount = 8;
    std::vector<Vector3> lines;
    AppendEllipseLines(lines, Vector3(), kUnitX * 0.45f, kUnitY * 0.45f, 24);
    for (const Vector2& ray : UnitCircle(kRayCount).first(kRayCount))
        AppendLine(lines, Vector3(ray.x, ray.y, 0.0f) * 0.55f, Vector3(ray.x, ray.y, 0.0f));
    return lines;
}

// A point light's icon in the xy plane, an Edison bulb. The unit is the icon radius.
std::vector<Vector3> BulbIconLines()
{
    // The glass and the neck, clockwise from the top. The glass narrows into the neck, so the contour reads as a
    // bulb with a screw base and not as a circle on a stick.
    const std::array<Vector2, 16> silhouette = {{{0.00f, 0.95f},
                                                 {0.28f, 0.88f},
                                                 {0.46f, 0.66f},
                                                 {0.50f, 0.40f},
                                                 {0.42f, 0.18f},
                                                 {0.30f, 0.05f},
                                                 {0.20f, -0.05f},
                                                 {0.20f, -0.45f},
                                                 {-0.20f, -0.45f},
                                                 {-0.20f, -0.05f},
                                                 {-0.30f, 0.05f},
                                                 {-0.42f, 0.18f},
                                                 {-0.50f, 0.40f},
                                                 {-0.46f, 0.66f},
                                                 {-0.28f, 0.88f},
                                                 {0.00f, 0.95f}}};
    // The filament tells the bulb from a plain ring at a small icon size.
    const std::array<Vector2, 2> filament = {{{-0.18f, 0.45f}, {0.18f, 0.45f}}};
    const std::array<Vector2, 5> threads = {
        {{0.20f, -0.45f}, {-0.20f, -0.55f}, {0.20f, -0.65f}, {-0.20f, -0.75f}, {0.20f, -0.85f}}};
    const std::array<Vector2, 2> baseContact = {{{-0.12f, -0.95f}, {0.12f, -0.95f}}};

    std::vector<Vector3> lines;
    AppendPath(lines, silhouette);
    AppendPath(lines, filament);
    AppendPath(lines, threads);
    AppendPath(lines, baseContact);
    return lines;
}

// Appends four lines along z between the circles of `fromRadius` at `fromZ` and `toRadius` at `toZ`.
void AppendTubeLines(std::vector<Vector3>& lines, float fromRadius, float fromZ, float toRadius, float toZ)
{
    for (const Vector3& side : {kUnitX, kUnitY, kUnitX * -1.0f, kUnitY * -1.0f})
        AppendLine(lines, side * fromRadius + kUnitZ * fromZ, side * toRadius + kUnitZ * toZ);
}

// A spot light's icon, a flashlight that shines along +z: the lens is at the light and the body behind it, so the icon
// shows the light's aim. The unit is the icon radius.
std::vector<Vector3> FlashlightIconLines()
{
    constexpr float kHeadRadius = 0.42f;
    constexpr float kBodyRadius = 0.22f;
    constexpr float kBezelZ = -0.32f;
    constexpr float kBodyStartZ = kBezelZ - 0.12f;
    constexpr float kBodyEndZ = kBodyStartZ - 1.40f;
    // Half of the glint line across the lens: it keeps the icon legible as a light at a small size.
    constexpr float kGlintX = kHeadRadius * 0.35f * 0.70710678f;

    std::vector<Vector3> lines;
    AppendEllipseLines(lines, Vector3(), kUnitX * kHeadRadius, kUnitY * kHeadRadius, 16);
    AppendEllipseLines(lines, kUnitZ * kBezelZ, kUnitX * kHeadRadius, kUnitY * kHeadRadius, 16);
    AppendEllipseLines(lines, kUnitZ * kBodyStartZ, kUnitX * kBodyRadius, kUnitY * kBodyRadius, 12);
    AppendEllipseLines(lines, kUnitZ * kBodyEndZ, kUnitX * kBodyRadius, kUnitY * kBodyRadius, 12);
    AppendTubeLines(lines, kHeadRadius, 0.0f, kHeadRadius, kBezelZ);
    AppendTubeLines(lines, kHeadRadius, kBezelZ, kBodyRadius, kBodyStartZ);
    AppendTubeLines(lines, kBodyRadius, kBodyStartZ, kBodyRadius, kBodyEndZ);
    AppendLine(lines, Vector3(kGlintX, kGlintX, 0.0f), Vector3(-kGlintX, -kGlintX, 0.0f));
    return lines;
}

// An ambient light's icon, a half sun that stands upright in the world: a horizon ring in the xz plane, four arcs over
// it, eight rays 45 degrees above the ring and one straight up. The unit is the icon radius.
std::vector<Vector3> HalfSunIconLines()
{
    constexpr std::size_t kArcCount = 4;
    constexpr std::size_t kArcSegments = 18;
    constexpr float kRayReach = 1.40f;
    constexpr float kDiagonal = 0.70710678f; // the sine and the cosine of 45 degrees

    std::vector<Vector3> lines;
    AppendEllipseLines(lines, Vector3(), kUnitX, kUnitZ, 28);
    // Eight compass points: opposite points share an arc, and each has a ray.
    const std::span<const Vector2> compass = UnitCircle(2 * static_cast<int>(kArcCount)).first(2u * kArcCount);
    const std::span<const Vector2> halfCircle = UnitCircle(2 * static_cast<int>(kArcSegments)).first(kArcSegments + 1u);
    for (const Vector2& across : compass.first(kArcCount))
        for (std::size_t i = 1; i < halfCircle.size(); ++i)
            AppendLine(lines,
                       Vector3(across.x * halfCircle[i - 1].x, halfCircle[i - 1].y, across.y * halfCircle[i - 1].x),
                       Vector3(across.x * halfCircle[i].x, halfCircle[i].y, across.y * halfCircle[i].x));
    for (const Vector2& outward : compass)
    {
        const Vector3 ray(outward.x * kDiagonal, kDiagonal, outward.y * kDiagonal);
        AppendLine(lines, ray, ray * kRayReach);
    }
    AppendLine(lines, kUnitY, kUnitY * kRayReach);
    return lines;
}

// An area light's emitter in the xy plane: its rectangle and the two lines through its center. The unit is half of the
// width in x and half of the height in y.
std::vector<Vector3> AreaEmitterLines()
{
    std::vector<Vector3> lines;
    const std::array<Vector2, 5> outline = {
        {{-1.0f, -1.0f}, {1.0f, -1.0f}, {1.0f, 1.0f}, {-1.0f, 1.0f}, {-1.0f, -1.0f}}};
    AppendPath(lines, outline);
    AppendLine(lines, kUnitX * -1.0f, kUnitX);
    AppendLine(lines, kUnitY * -1.0f, kUnitY);
    return lines;
}

// An area light's aim along +z: an arrow and a small cross near its start. The unit is the icon radius.
std::vector<Vector3> AreaAimLines()
{
    constexpr float kCrossZ = 0.25f;
    constexpr float kCrossHalfWidth = 0.28f;
    std::vector<Vector3> lines;
    for (const Vector3& side : {kUnitX * kCrossHalfWidth, kUnitY * kCrossHalfWidth})
        AppendLine(lines, kUnitZ * kCrossZ - side, kUnitZ * kCrossZ + side);
    AppendArrow(lines, kAreaArrowLength);
    return lines;
}

// A directional light's aim along +z. The unit is the icon radius.
std::vector<Vector3> DirectionalAimLines()
{
    std::vector<Vector3> lines;
    AppendArrow(lines, kDirectionalArrowLength);
    return lines;
}

// Three rings of radius 1 around the origin, one in each axis plane.
std::vector<Vector3> RangeSphereLines()
{
    std::vector<Vector3> lines;
    AppendEllipseLines(lines, Vector3(), kUnitX, kUnitY, kRingSegments);
    AppendEllipseLines(lines, Vector3(), kUnitY, kUnitZ, kRingSegments);
    AppendEllipseLines(lines, Vector3(), kUnitZ, kUnitX, kRingSegments);
    return lines;
}

// A cone with its apex at the origin: the base ring of radius 1 at z = 1 and four lines from the apex to it.
std::vector<Vector3> RangeConeLines()
{
    std::vector<Vector3> lines;
    AppendEllipseLines(lines, kUnitZ, kUnitX, kUnitY, kRingSegments);
    AppendTubeLines(lines, 0.0f, 0.0f, 1.0f, 1.0f);
    return lines;
}

// The shapes of the light gizmos, each built on the first drawn frame. The faint ranges lie under every icon.
struct LightShapes
{
    static constexpr std::int32_t kIconLayer = 1;

    GizmoLineShape RangeSphere{RangeSphereLines()};
    GizmoLineShape RangeCone{RangeConeLines()};
    GizmoLineShape SunIcon{SunIconLines(), kIconLayer};
    GizmoLineShape BulbIcon{BulbIconLines(), kIconLayer};
    GizmoLineShape FlashlightIcon{FlashlightIconLines(), kIconLayer};
    GizmoLineShape HalfSunIcon{HalfSunIconLines(), kIconLayer};
    GizmoLineShape AreaEmitter{AreaEmitterLines(), kIconLayer};
    GizmoLineShape AreaAim{AreaAimLines(), kIconLayer};
    GizmoLineShape DirectionalAim{DirectionalAimLines(), kIconLayer};
};

const LightShapes& Shapes()
{
    static const LightShapes shapes;
    return shapes;
}

// Unit `side` and `perpendicular` axes perpendicular to `direction`, seeded from world up (world X when `direction` is
// near vertical).
void BuildPerpendicularBasis(const Vector3& direction, Vector3& side, Vector3& perpendicular)
{
    const Vector3 seed = std::fabs(Vector3::Dot(direction, kUnitY)) > 0.95f ? kUnitX : kUnitY;
    side = Vector3::Cross(direction, seed).NormalizeOrZero();
    perpendicular = Vector3::Cross(direction, side).NormalizeOrZero();
}

// Map a raw light color to a vivid icon color: normalize so the brightest
// channel saturates to 1, then lift to ensure a near-black light is still
// visible. Alpha is supplied separately. The icon shows the light's hue, not
// its brightness: a sky-driven sun at night carries moonlight in a color four
// orders of magnitude below 1, which normalizes to the moon's blue-white like
// any other color. Only a black light (nothing to normalize) falls back to grey.
Color IconColorFromLight(const float src[3], float alpha)
{
    constexpr float kBlackLightThreshold = 1e-12f;
    const float maxC = std::max({ src[0], src[1], src[2] });
    const float scale = maxC > kBlackLightThreshold ? 1.0f / maxC : 0.0f;
    // Lift toward white so very dim or pure-black lights still show.
    return Color(0.4f + 0.6f * Math::Clamp01(src[0] * scale),
                 0.4f + 0.6f * Math::Clamp01(src[1] * scale),
                 0.4f + 0.6f * Math::Clamp01(src[2] * scale),
                 alpha);
}

// Which light types draw their range or aim only while the light is selected (Scene View settings).
struct DetailSettings
{
    bool DirectionalOnlyOnSelection = false;
    bool PointOnlyOnSelection = false;
    bool SpotOnlyOnSelection = false;
};

// One light of the pass, placed in the drawn frame.
struct PlacedLight
{
    const Light& Source;
    const WorldTransform& Transform;
    GizmoPoint Position;
    Vector3 Direction;     // unit, the way the light shines
    float IconRadius = 0.0f; // meters
    bool Selected = false;
    bool Emphasized = false; // selected or hovered
};

// Draws a spot light's cone of half angle `angle` (radians) out to its range.
void DrawRangeCone(GizmoRenderContext& context, const PlacedLight& light, const Vector3& side,
                   const Vector3& perpendicular, float angle, const Color& color)
{
    const float range = light.Source.Range;
    const float baseRadius = range * std::tan(angle);
    context.DrawLineShape(Shapes().RangeCone, light.Position, side * baseRadius, perpendicular * baseRadius,
                          light.Direction * range, color);
}

void DrawSpotLight(GizmoRenderContext& context, const PlacedLight& light, const DetailSettings& details,
                   const Color& iconColor, const Color& volumeColor)
{
    Vector3 side;
    Vector3 perpendicular;
    BuildPerpendicularBasis(light.Direction, side, perpendicular);
    const float radius = light.IconRadius;
    context.DrawLineShape(Shapes().FlashlightIcon, light.Position, side * radius, perpendicular * radius,
                          light.Direction * radius, iconColor);

    if ((details.SpotOnlyOnSelection && !light.Selected) || light.Source.Range <= 0.0f)
        return;
    constexpr float kSmallestAngle = 0.001f;
    const float outerAngle =
        std::clamp(light.Source.OuterAngle, kSmallestAngle, Mathematics::Pi * 0.5f - kSmallestAngle);
    // The outer cone is a desaturated blue-grey, so it reads as the falloff's edge and not as the hot center.
    DrawRangeCone(context, light, side, perpendicular, outerAngle, Color(0.55f, 0.65f, 0.80f, volumeColor.a));
    // The inner cone, the full-intensity beam, keeps the light's own color.
    if (light.Source.InnerAngle > 0.0f && light.Source.InnerAngle < light.Source.OuterAngle)
        DrawRangeCone(context, light, side, perpendicular,
                      std::clamp(light.Source.InnerAngle, kSmallestAngle, outerAngle), volumeColor);
}

void DrawAreaLight(GizmoRenderContext& context, const PlacedLight& light, const Color& color)
{
    const Vector3 right = Vector3(light.Transform.Basis[0]).NormalizeOrZero();
    const Vector3 up = Vector3(light.Transform.Basis[1]).NormalizeOrZero();
    const float radius = light.IconRadius;
    // A far or small emitter still draws a rectangle that the eye can find.
    const float smallestSize = std::max(radius * 1.75f, 0.001f);
    const float halfWidth = std::max(light.Source.AreaWidth, smallestSize) * 0.5f;
    const float halfHeight = std::max(light.Source.AreaHeight, smallestSize) * 0.5f;
    context.DrawLineShape(Shapes().AreaEmitter, light.Position, right * halfWidth, up * halfHeight, Vector3(), color);
    context.DrawLineShape(Shapes().AreaAim, light.Position, right * radius, up * radius, light.Direction * radius,
                          color);
}

// Draws the light's icon, and its aim or its range where the settings and the selection show them.
void DrawLight(GizmoRenderContext& context, const PlacedLight& light, const Vector3& cameraFromLight,
               const DetailSettings& details)
{
    const float iconAlpha = light.Emphasized ? 1.0f : 0.85f;
    const float volumeAlpha = light.Emphasized ? 0.9f : 0.35f;
    const Color iconColor = IconColorFromLight(light.Source.Color, iconAlpha);
    const Color volumeColor = IconColorFromLight(light.Source.Color, volumeAlpha);
    const float radius = light.IconRadius;

    switch (light.Source.Type)
    {
        case LightType::Directional:
        {
            Vector3 right;
            Vector3 up;
            BuildBillboardBasis(cameraFromLight, right, up);
            context.DrawLineShape(Shapes().SunIcon, light.Position, right * radius, up * radius, Vector3(), iconColor);
            if (!details.DirectionalOnlyOnSelection || light.Selected)
                context.DrawLineShape(Shapes().DirectionalAim, light.Position, right * radius, up * radius,
                                      light.Direction * radius, volumeColor);
            break;
        }
        case LightType::Point:
        {
            // The bulb lies within its icon radius, so a light that fails this test needs no billboard axes.
            if (context.IsInView(light.Position, radius))
            {
                Vector3 right;
                Vector3 up;
                BuildBillboardBasis(cameraFromLight, right, up);
                context.DrawLineShape(Shapes().BulbIcon, light.Position, right * radius, up * radius, Vector3(),
                                      iconColor);
            }
            const float range = light.Source.Range;
            if ((!details.PointOnlyOnSelection || light.Selected) && range > 0.0f)
                context.DrawLineShape(Shapes().RangeSphere, light.Position, kUnitX * range, kUnitY * range,
                                      kUnitZ * range, volumeColor);
            break;
        }
        case LightType::Spot:
            DrawSpotLight(context, light, details, iconColor, volumeColor);
            break;
        case LightType::Area:
            DrawAreaLight(context, light, iconColor);
            break;
        case LightType::Ambient:
        default:
            context.DrawLineShape(Shapes().HalfSunIcon, light.Position, kUnitX * radius, kUnitY * radius,
                                  kUnitZ * radius, iconColor);
            break;
    }
}

// What one Render pass reads once for every light.
struct LightPass
{
    GizmoPoint Camera;
    float OrthoHeight = 0.0f; // 0 for a perspective view
    DetailSettings Details;
    std::span<const ECS::EntityHandle> Selected;
    ECS::EntityHandle Hovered{};
};

// Places the light in the drawn frame and draws it.
void DrawLightOf(GizmoRenderContext& context, const LightPass& pass, ECS::EntityHandle entity, const Light& light,
                 const WorldTransform& transform)
{
    const GizmoPoint position = context.ToDrawFrame(transform.GetPosition());
    const Vector3 lightFromCamera = position - pass.Camera;
    const bool selected = std::find(pass.Selected.begin(), pass.Selected.end(), entity) != pass.Selected.end();
    const PlacedLight placed{.Source = light,
                             .Transform = transform,
                             .Position = position,
                             .Direction = Vector3(transform.Basis[2]).NormalizeOrZero(),
                             .IconRadius = ComputeGizmoIconWorldRadius(lightFromCamera, pass.OrthoHeight),
                             .Selected = selected,
                             .Emphasized = selected || (pass.Hovered.IsValid() && entity == pass.Hovered)};
    DrawLight(context, placed, lightFromCamera * -1.0f, pass.Details);
}

} // namespace

void LightGizmo::SetSelection(const std::vector<GameEngine::ECS::EntityHandle>& entities)
{
    m_SelectedEntities = entities;
}

void LightGizmo::SetHovered(GameEngine::ECS::EntityHandle entity)
{
    m_HoveredEntity = entity;
}

void LightGizmo::Render(GizmoRenderContext& context)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.Lights");
    GameEngine::ECS::World* world = context.GetWorld();
    if (!world)
        return;

    const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition();
    if (!eye)
        return;
    const auto& settings = GameEngine::Editor::SceneViewSettings::Get();
    const LightPass pass{
        .Camera = context.ToDrawFrame(*eye),
        .OrthoHeight = context.HasOrthoHeight() ? std::max(context.GetOrthoHeight(), 0.0f) : 0.0f,
        .Details = {.DirectionalOnlyOnSelection = settings.GetDirectionalLightGizmoDetailsOnlyOnSelection(),
                    .PointOnlyOnSelection = settings.GetPointLightGizmoDetailsOnlyOnSelection(),
                    .SpotOnlyOnSelection = settings.GetSpotLightGizmoDetailsOnlyOnSelection()},
        .Selected = m_SelectedEntities,
        .Hovered = m_HoveredEntity};
    world->Query<GameEngine::ECS::Read<Light>, GameEngine::ECS::Read<WorldTransform>>().Each(
        [&](GameEngine::ECS::EntityHandle entity, const Light& light, const WorldTransform& transform)
        { DrawLightOf(context, pass, entity, light, transform); });
}

} // namespace GameEngine::Editor::SceneTools
