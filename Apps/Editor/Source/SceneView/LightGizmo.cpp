#include "SceneView/LightGizmo.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <optional>

#include "Core/Engine.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/Query.h"
#include "Components/Rendering/Light.h"
#include "Components/Transform.h"
#include "Editor/Settings/SceneViewSettings.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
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

constexpr float kPi      = 3.14159265358979323846f;
constexpr float kTwoPi   = 6.28318530717958647693f;
constexpr int   kRingSegments = 32;

float ComputeIconScale(const GizmoPoint& pos, const GizmoPoint& camPos, const GizmoRenderContext& context)
{
    const float orthoH = (context.HasOrthoHeight() && context.GetOrthoHeight() > 0.0f) ? context.GetOrthoHeight() : 0.0f;
    return ComputeGizmoIconWorldRadius(pos - camPos, orthoH);
}

// Unit `side` and `perp` axes perpendicular to `dir`, seeded from world up
// (world X when `dir` is near vertical).
void BuildPerpendicularBasis(const Vector3& dir, Vector3& side, Vector3& perp)
{
    const Vector3 seed = (std::fabs(Vector3::Dot(dir, Vector3(0.0f, 1.0f, 0.0f))) > 0.95f)
                             ? Vector3(1.0f, 0.0f, 0.0f)
                             : Vector3(0.0f, 1.0f, 0.0f);
    side = Vector3::Cross(dir, seed).NormalizeOrZero();
    perp = Vector3::Cross(dir, side).NormalizeOrZero();
}

// A point of the point-light icon: `iconPoint` in icon units on the camera-facing plane at `position`, scaled by `radius`.
GizmoPoint BulbPoint(const GizmoPoint& position, const Vector3& right, const Vector3& up, float radius, const Vector2& iconPoint)
{
    return position + right * iconPoint.x * radius + up * iconPoint.y * radius;
}

// One line of the point-light icon, from `from` to `to` in icon units.
void AddBulbSegment(GizmoLineBatch& batch, const GizmoPoint& position, const Vector3& right, const Vector3& up, float radius,
                    const Vector2& from, const Vector2& to)
{
    batch.AddLine(BulbPoint(position, right, up, radius, from), BulbPoint(position, right, up, radius, to));
}

// A point on the circle of `radius` around `center` in the (side, perpendicular) plane, at `angle` radians from `side`.
GizmoPoint RimPoint(const GizmoPoint& center, const Vector3& side, const Vector3& perpendicular, float radius, float angle)
{
    const float cosine = std::cos(angle);
    const float sine = std::sin(angle);
    return center + side * cosine * radius + perpendicular * sine * radius;
}

// The point at `x` meters along `right` and `y` meters along `up` from `center`.
GizmoPoint PlanePoint(const GizmoPoint& center, const Vector3& right, const Vector3& up, float x, float y)
{
    return center + right * x + up * y;
}

// Sun-style billboard icon: a center disc made of a small ring + 8 short
// rays radiating outward. Drawn in the camera-facing (right, up) plane at
// `pos` with overall radius `r`. ~32 lines total, all batched into a
// single DrawColoredLines submission via GizmoLineBatch.
void DrawDirectionalIcon(GizmoRenderContext& context,
                         const GizmoPoint& pos,
                         const Vector3& right, const Vector3& up,
                         float r,
                         const Color& color,
                         float thickness)
{
    constexpr int kRayCount = 8;
    GizmoLineBatch batch(context, color, thickness);

    DrawCircleInto(batch, pos, right, r * 0.45f, up, r * 0.45f, 24);

    const float inner = r * 0.55f;
    const float outer = r * 1.0f;
    for (int i = 0; i < kRayCount; ++i)
    {
        const float a = (static_cast<float>(i) / static_cast<float>(kRayCount)) * kTwoPi;
        const float ca = std::cos(a);
        const float sa = std::sin(a);
        const Vector3 dir = right * ca + up * sa;
        batch.AddLine(pos + dir * inner, pos + dir * outer);
    }
}

// Bulb-style billboard icon for point lights: an Edison-bulb silhouette
// (round glass top tapering into a narrow neck) with zig-zag screw threads
// and a base contact, drawn in the camera-facing plane. 21 lines total
// batched via GizmoLineBatch into one DrawColoredLines submission.
void DrawPointIcon(GizmoRenderContext& context,
                   const GizmoPoint& pos,
                   const Vector3& right, const Vector3& up,
                   float r,
                   const Color& color,
                   float thickness)
{
    // Bulb + neck silhouette (clockwise from the top). Round glass top
    // (y~0.95..0.40) narrowing into a short neck (y~0.05..-0.45) so the
    // contour reads as a screw-base bulb rather than just a circle on a stick.
    static const std::array<Vector2, 16> kSilhouette = {{
        {  0.00f,  0.95f },
        {  0.28f,  0.88f },
        {  0.46f,  0.66f },
        {  0.50f,  0.40f },
        {  0.42f,  0.18f },
        {  0.30f,  0.05f },
        {  0.20f, -0.05f },
        {  0.20f, -0.45f },
        { -0.20f, -0.45f },
        { -0.20f, -0.05f },
        { -0.30f,  0.05f },
        { -0.42f,  0.18f },
        { -0.50f,  0.40f },
        { -0.46f,  0.66f },
        { -0.28f,  0.88f },
        {  0.00f,  0.95f }
    }};

    // Screw threads: zig-zag down from the neck bottom.
    static const std::array<Vector2, 5> kThreads = {{
        {  0.20f, -0.45f },
        { -0.20f, -0.55f },
        {  0.20f, -0.65f },
        { -0.20f, -0.75f },
        {  0.20f, -0.85f }
    }};

    // Inner highlight: a small filament-style horizontal stroke inside the
    // glass to differentiate from a plain ring at low icon sizes.
    static const std::array<Vector2, 2> kFilament = {{ { -0.18f, 0.45f }, { 0.18f, 0.45f } }};

    // Base contact stub at the bottom.
    static const std::array<Vector2, 2> kBaseContact = {{ { -0.12f, -0.95f }, { 0.12f, -0.95f } }};

    GizmoLineBatch batch(context, color, thickness);

    for (std::size_t i = 0; i + 1 < kSilhouette.size(); ++i)
        AddBulbSegment(batch, pos, right, up, r, kSilhouette[i], kSilhouette[i + 1]);

    AddBulbSegment(batch, pos, right, up, r, kFilament[0], kFilament[1]);

    for (std::size_t i = 0; i + 1 < kThreads.size(); ++i)
        AddBulbSegment(batch, pos, right, up, r, kThreads[i], kThreads[i + 1]);

    AddBulbSegment(batch, pos, right, up, r, kBaseContact[0], kBaseContact[1]);
}

// 3-D flashlight icon for spot lights. The flashlight body is oriented in
// world space along `dir` so it instantly communicates the light's aim.
// The lens disc sits at `pos` (the apex), and the body extends behind it.
// The separate DrawWireConeOpen call in Render() shows the emission cone.
void DrawSpotIcon3D(GizmoRenderContext& context,
                    const GizmoPoint& pos,
                    const Vector3& dir,
                    float r,
                    const Color& color,
                    float thickness)
{
    // Orthonormal basis perpendicular to the light direction.
    Vector3 side;
    Vector3 perp;
    BuildPerpendicularBasis(dir, side, perp);

    const float kHeadRadius = r * 0.42f;
    const float kHeadLen    = r * 0.32f;
    const float kBodyRadius = r * 0.22f;
    const float kBodyLen    = r * 1.40f;
    const float kTaper      = r * 0.12f;

    // Ring centres at increasing distance behind pos (opposite to dir).
    const GizmoPoint headBackCenter = pos - dir * kHeadLen;
    const GizmoPoint taperEndCenter = pos - dir * (kHeadLen + kTaper);
    const GizmoPoint bodyEndCenter  = pos - dir * (kHeadLen + kTaper + kBodyLen);

    // ~77 lines total (4 rings + 12 longitudinal + glint), all sharing color
    // and thickness — single batched submission.
    GizmoLineBatch batch(context, color, thickness);

    // Lens cap ring (at pos, facing along dir).
    DrawCircleInto(batch, pos,           side, kHeadRadius, perp, kHeadRadius, 16);
    // Bezel ring (back of flared head).
    DrawCircleInto(batch, headBackCenter, side, kHeadRadius, perp, kHeadRadius, 16);
    // Body start ring (after short taper).
    DrawCircleInto(batch, taperEndCenter, side, kBodyRadius, perp, kBodyRadius, 12);
    // End cap ring.
    DrawCircleInto(batch, bodyEndCenter,  side, kBodyRadius, perp, kBodyRadius, 12);

    // Four longitudinal lines along the head cylinder.
    for (int i = 0; i < 4; ++i)
    {
        const float a = (static_cast<float>(i) / 4.0f) * kTwoPi;
        batch.AddLine(RimPoint(pos, side, perp, kHeadRadius, a), RimPoint(headBackCenter, side, perp, kHeadRadius, a));
    }

    // Four taper lines from head bezel to body.
    for (int i = 0; i < 4; ++i)
    {
        const float a = (static_cast<float>(i) / 4.0f) * kTwoPi;
        batch.AddLine(RimPoint(headBackCenter, side, perp, kHeadRadius, a), RimPoint(taperEndCenter, side, perp, kBodyRadius, a));
    }

    // Four longitudinal lines along the body cylinder.
    for (int i = 0; i < 4; ++i)
    {
        const float a = (static_cast<float>(i) / 4.0f) * kTwoPi;
        batch.AddLine(RimPoint(taperEndCenter, side, perp, kBodyRadius, a), RimPoint(bodyEndCenter, side, perp, kBodyRadius, a));
    }

    // Glint line inside the lens face so it still reads as "light" when small.
    batch.AddLine(RimPoint(pos, side, perp, kHeadRadius * 0.35f, kPi * 0.25f),
                  RimPoint(pos, side, perp, kHeadRadius * 0.35f, -kPi * 0.75f));
}

void DrawDirectionArrow(GizmoRenderContext& context,
                        const GizmoPoint& origin,
                        const Vector3& dir,
                        float length,
                        const Vector3& right, const Vector3& up,
                        const Color& color,
                        float thickness);

// Area emitter gizmo: a world-oriented rectangle in the light's local XY
// plane, plus a center normal arrow along the emitted-light direction (+Z).
void DrawAreaIcon3D(GizmoRenderContext& context,
                    const GizmoPoint& pos,
                    const Vector3& dir,
                    const Vector3& planeRight,
                    const Vector3& planeUp,
                    float width,
                    float height,
                    float fallbackRadius,
                    const Color& color,
                    float thickness)
{
    const Vector3 right = planeRight.NormalizeOrZero();
    const Vector3 up = planeUp.NormalizeOrZero();

    const float minSize = std::max(fallbackRadius * 1.75f, 0.001f);
    const float halfW = std::max(width, minSize) * 0.5f;
    const float halfH = std::max(height, minSize) * 0.5f;

    const GizmoPoint c0 = PlanePoint(pos, right, up, -halfW, -halfH);
    const GizmoPoint c1 = PlanePoint(pos, right, up,  halfW, -halfH);
    const GizmoPoint c2 = PlanePoint(pos, right, up,  halfW,  halfH);
    const GizmoPoint c3 = PlanePoint(pos, right, up, -halfW,  halfH);

    GizmoLineBatch batch(context, color, thickness);
    batch.AddLine(c0, c1);
    batch.AddLine(c1, c2);
    batch.AddLine(c2, c3);
    batch.AddLine(c3, c0);

    batch.AddLine(pos - right * halfW, pos + right * halfW);
    batch.AddLine(pos - up * halfH, pos + up * halfH);

    const GizmoPoint tickCenter = pos + dir * fallbackRadius * 0.25f;
    const Vector3 tickRight = right * fallbackRadius * 0.28f;
    const Vector3 tickUp = up * fallbackRadius * 0.28f;
    batch.AddLine(tickCenter - tickRight, tickCenter + tickRight);
    batch.AddLine(tickCenter - tickUp, tickCenter + tickUp);
    batch.Flush();

    DrawDirectionArrow(context, pos, dir, fallbackRadius * 3.0f, right, up, color, thickness);
}

// Ambient indicator: a 3-D half-sun. Flat horizon ring in the world XZ
// plane, four dome arcs rising to a crown, and rays fanning outward at 45°
// above the ring plus one straight-up crown ray. Always upright in world
// space (Y+ up), communicating "omnidirectional sky / hemisphere light".
void DrawAmbientIcon(GizmoRenderContext& context,
                     const GizmoPoint& pos,
                     const Vector3& /*right*/, const Vector3& /*up*/,
                     float r,
                     const Color& color,
                     float thickness)
{
    constexpr int kArcCount = 4;
    constexpr int kArcSegs  = 18;
    constexpr int kRayCount = 8;

    // ~108 lines: horizon (28) + 4 arcs (72) + 8 rays + crown ray = 109.
    GizmoLineBatch batch(context, color, thickness);

    // Horizon ring — full circle in the XZ plane.
    const Vector3 kAxisX(1.0f, 0.0f, 0.0f);
    const Vector3 kAxisZ(0.0f, 0.0f, 1.0f);
    DrawCircleInto(batch, pos, kAxisX, r, kAxisZ, r, 28);

    // Four great-circle arcs spanning the upper hemisphere, spaced 45° apart
    // in azimuth. Each arc goes from one horizon edge, arches up through the
    // crown, and comes back down to the opposite horizon edge.
    for (int arc = 0; arc < kArcCount; ++arc)
    {
        const float phi = (static_cast<float>(arc) / kArcCount) * kPi;
        const float cp = std::cos(phi);
        const float sp = std::sin(phi);
        // Horizontal axis (cp, 0, sp) of this arc's great-circle plane.
        std::optional<GizmoPoint> prev;
        for (int s = 0; s <= kArcSegs; ++s)
        {
            const float t  = (static_cast<float>(s) / kArcSegs) * kPi;
            // cos(t): -1→0→1 sweeps across the diameter.
            // sin(t):  0→1→0 gives the arch height.
            const GizmoPoint p = pos + Vector3(cp * std::cos(t) * r, std::sin(t) * r, sp * std::cos(t) * r);
            if (prev)
                batch.AddLine(*prev, p);
            prev = p;
        }
    }

    // Eight rays fanning outward at 45° elevation — one per octant around the
    // dome. Each ray starts just beyond the dome surface and extends outward.
    constexpr float kElevation = kPi * 0.25f;   // 45° above horizon
    const float ce = std::cos(kElevation);
    const float se = std::sin(kElevation);
    for (int i = 0; i < kRayCount; ++i)
    {
        const float phi = (static_cast<float>(i) / kRayCount) * kTwoPi;
        const float cp  = std::cos(phi);
        const float sp  = std::sin(phi);
        const Vector3 d(cp * ce, se, sp * ce);
        batch.AddLine(pos + d * r, pos + d * r * 1.40f);
    }

    // Crown ray — straight up from the top of the dome.
    batch.AddLine(pos + Vector3(0.0f, r, 0.0f), pos + Vector3(0.0f, r * 1.40f, 0.0f));
}

// Arrow along `dir` of `length` world units, with a small chevron head built
// from two short side lines in the camera-facing plane. 5 lines batched.
void DrawDirectionArrow(GizmoRenderContext& context,
                        const GizmoPoint& origin,
                        const Vector3& dir,
                        float length,
                        const Vector3& right, const Vector3& up,
                        const Color& color,
                        float thickness)
{
    GizmoLineBatch batch(context, color, thickness);

    const GizmoPoint tip = origin + dir * length;
    batch.AddLine(origin, tip);

    const float headLen = length * 0.18f;
    const float headWidth = length * 0.08f;
    const GizmoPoint back = tip - dir * headLen;
    batch.AddLine(tip, back - right * headWidth);
    batch.AddLine(tip, back + right * headWidth);
    batch.AddLine(tip, back - up * headWidth);
    batch.AddLine(tip, back + up * headWidth);
}

// Wire cone with apex at `apex` opening along `dir` to a base circle of
// radius `baseRadius` at distance `length`. Drawn as the base ring plus
// 4 rim spokes from apex to the base.
void DrawWireConeOpen(GizmoRenderContext& context,
                      const GizmoPoint& apex,
                      const Vector3& dir,
                      float length,
                      float baseRadius,
                      const Color& color,
                      float thickness)
{
    if (length <= 0.0f || baseRadius <= 0.0f)
        return;

    // Build an orthonormal basis perpendicular to dir.
    Vector3 side;
    Vector3 other;
    BuildPerpendicularBasis(dir, side, other);

    const GizmoPoint baseCenter = apex + dir * length;

    constexpr int kSpokes = 4;
    GizmoLineBatch batch(context, color, thickness);

    DrawCircleInto(batch, baseCenter, side, baseRadius, other, baseRadius, kRingSegments);

    for (int i = 0; i < kSpokes; ++i)
    {
        const float a = (static_cast<float>(i) / static_cast<float>(kSpokes)) * kTwoPi;
        const float ca = std::cos(a);
        const float sa = std::sin(a);
        batch.AddLine(apex, baseCenter + side * ca * baseRadius + other * sa * baseRadius);
    }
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
    GameEngine::ECS::World* world = context.GetWorld();
    if (!world)
        return;

    const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition();
    if (!eye)
        return;
    const GizmoPoint camPos = context.ToDrawFrame(*eye);
    const auto& sceneViewSettings = GameEngine::Editor::SceneViewSettings::Get();
    const bool directionalDetailsOnlyOnSelection = sceneViewSettings.GetDirectionalLightGizmoDetailsOnlyOnSelection();
    const bool pointDetailsOnlyOnSelection = sceneViewSettings.GetPointLightGizmoDetailsOnlyOnSelection();
    const bool spotDetailsOnlyOnSelection = sceneViewSettings.GetSpotLightGizmoDetailsOnlyOnSelection();

    world->Query<
             GameEngine::ECS::Read<Light>,
             GameEngine::ECS::Read<WorldTransform>>()
        .Each([&](GameEngine::ECS::EntityHandle e,
                  const Light& light,
                  const WorldTransform& xf)
              {
                  const bool isHovered  = m_HoveredEntity.IsValid() && e == m_HoveredEntity;
                  const bool isSelected = std::find(m_SelectedEntities.begin(),
                                                    m_SelectedEntities.end(), e)
                                          != m_SelectedEntities.end();
                  const bool emphasize = isSelected || isHovered;

                  const GizmoPoint pos = context.ToDrawFrame(xf.GetPosition());

                  // Shine along entity forward (+Z column).
                  const Vector3 dir = Vector3(xf.Basis[2]).NormalizeOrZero();

                  Vector3 right;
                  Vector3 up;
                  BuildBillboardBasis(camPos - pos, right, up);

                  const float iconR = ComputeIconScale(pos, camPos, context);

                  const float iconAlpha   = emphasize ? 1.0f : 0.85f;
                  const float volumeAlpha = emphasize ? 0.9f : 0.35f;
                  const float iconThick   = emphasize ? 2.0f : 1.5f;
                  const float volumeThick = emphasize ? 1.5f : 1.0f;

                  const Color iconColor = IconColorFromLight(light.Color, iconAlpha);
                  const Color volumeColor = IconColorFromLight(light.Color, volumeAlpha);

                  switch (light.Type)
                  {
                      case LightType::Directional:
                      {
                          DrawDirectionalIcon(context, pos, right, up, iconR, iconColor, iconThick);
                          if (!directionalDetailsOnlyOnSelection || isSelected)
                          {
                              const float arrowLen = iconR * 6.0f;
                              DrawDirectionArrow(context, pos, dir, arrowLen, right, up,
                                                 volumeColor, volumeThick);
                          }
                          break;
                      }
                      case LightType::Point:
                      {
                          DrawPointIcon(context, pos, right, up, iconR, iconColor, iconThick);
                          if ((!pointDetailsOnlyOnSelection || isSelected) && light.Range > 0.0f)
                              context.DrawWireSphere(pos, light.Range, volumeColor, volumeThick);
                          break;
                      }
                      case LightType::Spot:
                      {
                          // 3-D flashlight icon oriented in world space along
                          // the light direction — no billboard basis needed.
                          DrawSpotIcon3D(context, pos, dir, iconR, iconColor, iconThick);
                          if ((!spotDetailsOnlyOnSelection || isSelected) && light.Range > 0.0f)
                          {
                              const float outerAngle = std::clamp(light.OuterAngle, 0.001f, kPi * 0.5f - 0.001f);
                              const float outerRadius = light.Range * std::tan(outerAngle);

                              // Outer cone: desaturated blue-grey so it reads
                              // as "falloff edge" rather than the hot center.
                              const Color outerConeColor(0.55f, 0.65f, 0.80f, volumeAlpha);

                              DrawWireConeOpen(context, pos, dir, light.Range, outerRadius,
                                               outerConeColor, volumeThick);

                              if (light.InnerAngle > 0.0f && light.InnerAngle < light.OuterAngle)
                              {
                                  const float innerAngle = std::clamp(light.InnerAngle, 0.001f, outerAngle);
                                  const float innerRadius = light.Range * std::tan(innerAngle);
                                  // Inner cone keeps the light's own color —
                                  // this is the full-intensity beam area.
                                  DrawWireConeOpen(context, pos, dir, light.Range, innerRadius,
                                                   volumeColor, volumeThick);
                              }
                          }
                          break;
                      }
                      case LightType::Area:
                      {
                          const Vector3 planeRight(xf.Basis[0]);
                          const Vector3 planeUp(xf.Basis[1]);
                          DrawAreaIcon3D(context, pos, dir, planeRight, planeUp,
                                         light.AreaWidth, light.AreaHeight,
                                         iconR, iconColor, iconThick);
                          break;
                      }
                      case LightType::Ambient:
                      default:
                      {
                          DrawAmbientIcon(context, pos, right, up, iconR, iconColor, iconThick);
                          break;
                      }
                  }
              });
}

} // namespace GameEngine::Editor::SceneTools
