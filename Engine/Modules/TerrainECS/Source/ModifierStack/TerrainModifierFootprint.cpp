#include "ModifierStack/TerrainModifierFootprint.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/Vector2.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/TerrainModifierSystem.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine::TerrainECS
{

void ExtractXZScale(const Components::WorldTransform& xf, float32& scaleX, float32& scaleZ)
{
    scaleX = std::sqrt(xf.Basis[0].x * xf.Basis[0].x + xf.Basis[0].y * xf.Basis[0].y
                       + xf.Basis[0].z * xf.Basis[0].z);
    scaleZ = std::sqrt(xf.Basis[2].x * xf.Basis[2].x + xf.Basis[2].y * xf.Basis[2].y
                       + xf.Basis[2].z * xf.Basis[2].z);
}

Components::TerrainModifierShape VolumeShapeToModifierShape(Components::TerrainVolumeShape shape)
{
    switch (shape)
    {
    case Components::TerrainVolumeShape::Rectangle:
    case Components::TerrainVolumeShape::Global:
        return Components::TerrainModifierShape::Rectangle;
    case Components::TerrainVolumeShape::Circle:
        return Components::TerrainModifierShape::Circle;
    case Components::TerrainVolumeShape::SplinePath:
    case Components::TerrainVolumeShape::SplineArea:
        break;
    }
    return Components::TerrainModifierShape::Spline;
}

void SetVolumeFootprint(ResolvedModifier& mod, const Components::TerrainModifierVolume& volume,
                        const Components::WorldTransform& xf)
{
    mod.Shape = VolumeShapeToModifierShape(volume.Shape);
    mod.SplineFillInterior = volume.Shape != Components::TerrainVolumeShape::SplinePath;
    mod.GlobalScope = volume.Shape == Components::TerrainVolumeShape::Global;
    mod.Priority = volume.Priority;
    mod.Enabled = true;
    mod.ExactPosition = xf.GetPosition();
    mod.Position = xf.GetPosition() - Mathematics::WorldPosition{};
    mod.YawRadians = ExtractYaw(xf);
    mod.EntityBasis = xf.Basis;
    mod.Radius = volume.Radius;
    mod.RectHalfX = volume.RectHalfX;
    mod.RectHalfZ = volume.RectHalfZ;
    mod.Falloff = volume.Falloff;
    mod.FalloffInward = volume.FalloffInward;
    mod.Weight = volume.Weight;
    mod.StationSpacing = volume.StationSpacing;
}

void SetZoneFootprint(ResolvedModifier& mod, const Components::WorldTransform& xf, float32 extentX, float32 extentZ,
                      float32 falloff, float32 priority)
{
    float32 scaleX = 1.0f;
    float32 scaleZ = 1.0f;
    ExtractXZScale(xf, scaleX, scaleZ);
    mod.Shape = Components::TerrainModifierShape::Rectangle;
    mod.ExactPosition = xf.GetPosition();
    mod.Position = xf.GetPosition() - Mathematics::WorldPosition{};
    mod.YawRadians = ExtractYaw(xf);
    mod.RectHalfX = extentX * scaleX;
    mod.RectHalfZ = extentZ * scaleZ;
    mod.Falloff = falloff;
    mod.Priority = priority;
    mod.Enabled = true;
}

const Spline::SplineData* AppendWorldSpline(std::deque<Spline::SplineData>& storage, SplineECS::SplineService& service,
                                            const Components::SplineComponent& splineComp,
                                            const Components::WorldTransform& xf,
                                            const Mathematics::WorldPosition& anchor)
{
    const SplineECS::SplineHandle handle(splineComp.SplineDataIndex, splineComp.SplineDataGeneration);
    const auto* splineData = service.GetSplineData(handle);
    if (!splineData || !splineData->IsValid())
        return nullptr;

    const Mathematics::Matrix4x4 worldM = xf.ToMatrix4x4(xf.GetPosition() - anchor);

    Spline::SplineData& worldSpline = storage.emplace_back(*splineData);
    for (auto& pt : worldSpline.Points)
        pt.Position = worldM.TransformPoint(pt.Position);
    Spline::RebuildSplineCache(worldSpline);
    return &worldSpline;
}

namespace
{

struct FootprintBox
{
    float32 MinX, MinZ, MaxX, MaxZ;
};

// The box of the circle or the (turned) rectangle of `mod` about (px, pz), grown by the falloff.
FootprintBox ShapeBoxAbout(const ResolvedModifier& mod, float32 px, float32 pz)
{
    const float32 f = mod.Falloff;
    if (mod.Shape == Components::TerrainModifierShape::Circle)
    {
        const float32 r = mod.Radius + f;
        return {px - r, pz - r, px + r, pz + r};
    }
    // The box of the turned rectangle (conservative).
    const Math::SinAndCos yaw = Math::SinCos(mod.YawRadians);
    const float32 c = yaw.Cos;
    const float32 s = yaw.Sin;
    const float32 hx = mod.RectHalfX + f;
    const float32 hz = mod.RectHalfZ + f;
    const float32 extX = std::abs(c * hx) + std::abs(s * hz);
    const float32 extZ = std::abs(s * hx) + std::abs(c * hz);
    return {px - extX, pz - extZ, px + extX, pz + extZ};
}

// A bound of a gathered 32-bit box grown by two 32-bit steps past the near-origin band, where the bake reads it in
// another frame: a spline copy's points round in the transform and in the sum of the entity's position.
float32 GrownPastTheBand(float32 value, float32 toward)
{
    if (std::abs(value) <= Mathematics::kNearOriginFrameMeters)
        return value;
    return GrowByTwoSteps(value, toward);
}

} // namespace

float32 GrowByTwoSteps(float32 value, float32 toward)
{
    return std::nextafter(std::nextafter(value, toward), toward);
}

void SetFootprintFrame(ResolvedModifier& mod, const Mathematics::WorldPosition& anchor)
{
    const Mathematics::Vector3 position = mod.ExactPosition - Mathematics::WorldPosition{anchor.X, 0.0, anchor.Z};
    mod.Position.x = position.x;
    mod.Position.z = position.z;
    mod.FrameAnchorX = static_cast<float32>(anchor.X);
    mod.FrameAnchorZ = static_cast<float32>(anchor.Z);
}

Mathematics::WorldBounds ExactModifierBox(const ResolvedModifier& mod)
{
    if (mod.GlobalScope || mod.Shape == Components::TerrainModifierShape::Spline)
    {
        constexpr float32 inf = std::numeric_limits<float32>::infinity();
        return {{GrownPastTheBand(mod.BoundsMinX, -inf), 0.0, GrownPastTheBand(mod.BoundsMinZ, -inf)},
                {GrownPastTheBand(mod.BoundsMaxX, inf), 0.0, GrownPastTheBand(mod.BoundsMaxZ, inf)}};
    }
    const Mathematics::WorldPosition anchor = mod.ExactPosition.FrameAnchor();
    const Mathematics::Vector3 local = mod.ExactPosition - Mathematics::WorldPosition{anchor.X, 0.0, anchor.Z};
    const FootprintBox box = ShapeBoxAbout(mod, local.x, local.z);
    return {{anchor.X + box.MinX, 0.0, anchor.Z + box.MinZ}, {anchor.X + box.MaxX, 0.0, anchor.Z + box.MaxZ}};
}

void ComputeModifierBounds(ResolvedModifier& mod)
{
    const float32 f = mod.Falloff;

    if (mod.GlobalScope)
    {
        // Infinity, not a large finite number: no terrain at any origin or size is outside it. The
        // sample-index conversion clamps (ModifierSampleIndex), so an infinite box never reaches an
        // undefined float-to-int cast.
        constexpr float32 inf = std::numeric_limits<float32>::infinity();
        mod.BoundsMinX = -inf;
        mod.BoundsMinZ = -inf;
        mod.BoundsMaxX = inf;
        mod.BoundsMaxZ = inf;
        return;
    }

    if (mod.Shape == Components::TerrainModifierShape::Spline)
    {
        // The spline's own geometry is the region, not the entity position: the union of the world-space
        // segment boxes (each already grown by its swept radius in RebuildSplineCache), grown by the
        // falloff. An unresolved spline gives an inverted box, which every bake loop reads as no samples.
        mod.BoundsMinX = std::numeric_limits<float32>::max();
        mod.BoundsMinZ = std::numeric_limits<float32>::max();
        mod.BoundsMaxX = -std::numeric_limits<float32>::max();
        mod.BoundsMaxZ = -std::numeric_limits<float32>::max();
        if (!mod.ResolvedSpline)
            return;
        for (const auto& segBounds : mod.ResolvedSpline->SegmentBounds)
        {
            mod.BoundsMinX = std::min(mod.BoundsMinX, segBounds.min.x - f);
            mod.BoundsMinZ = std::min(mod.BoundsMinZ, segBounds.min.z - f);
            mod.BoundsMaxX = std::max(mod.BoundsMaxX, segBounds.max.x + f);
            mod.BoundsMaxZ = std::max(mod.BoundsMaxZ, segBounds.max.z + f);
        }
    }
    else
    {
        const FootprintBox box = ShapeBoxAbout(mod, mod.Position.x, mod.Position.z);
        mod.BoundsMinX = box.MinX;
        mod.BoundsMinZ = box.MinZ;
        mod.BoundsMaxX = box.MaxX;
        mod.BoundsMaxZ = box.MaxZ;
    }
}

bool ModifierBoundsOverlap(const ResolvedModifier& mod, float32 minX, float32 minZ, float32 maxX, float32 maxZ)
{
    return mod.BoundsMaxX >= minX && mod.BoundsMinX <= maxX && mod.BoundsMaxZ >= minZ && mod.BoundsMinZ <= maxZ;
}

bool IsSphereSupportedFootprint(const ResolvedModifier& mod)
{
    // SphereShapeWeight places circles and rectangles in the tangent plane. It has no spherical form of
    // the spline distance, and "everywhere on the planet" has no center direction or tangent frame.
    if (mod.Shape == Components::TerrainModifierShape::Spline || mod.GlobalScope)
        return false;
    return mod.ModType == ResolvedModifier::Type::Volume || mod.ModType == ResolvedModifier::Type::SculptZone;
}

bool HasSpherePath(ResolvedEffect::Kind kind, bool pooled)
{
    if (pooled)
        return false;
    return kind == ResolvedEffect::Kind::Noise || kind == ResolvedEffect::Kind::Flatten ||
           kind == ResolvedEffect::Kind::Stamp;
}

bool IsStackNoise(const Components::TerrainNoiseEffect& noise)
{
    return noise.Mode == Components::TerrainNoiseMode::Displace;
}

bool VolumeKeepsEffect(ResolvedEffect::Kind kind, bool globalScope)
{
    return !(globalScope && kind == ResolvedEffect::Kind::Stamp);
}

bool IsPoolableKind(ResolvedEffect::Kind kind)
{
    return kind == ResolvedEffect::Kind::Flatten || kind == ResolvedEffect::Kind::HeightOffset ||
           kind == ResolvedEffect::Kind::Noise || kind == ResolvedEffect::Kind::Stamp;
}

bool JoinsPool(ResolvedEffect::Kind kind, Components::TerrainModifierBlend blend)
{
    return IsPoolableKind(kind) && blend == Components::TerrainModifierBlend::Average;
}

namespace
{

// True when the footprint of `mod` is the band along its curve: a resolved spline that fills no closed loop, with a
// finite falloff.
bool HasSplineBandFootprint(const ResolvedModifier& mod)
{
    if (mod.GlobalScope || mod.Shape != Components::TerrainModifierShape::Spline || !mod.ResolvedSpline ||
        !mod.ResolvedSpline->IsValid() || !std::isfinite(mod.Falloff))
        return false;
    return !(mod.SplineFillInterior && mod.ResolvedSpline->IsEffectivelyClosed());
}

// Appends the boxes of segment `segment` of `spline`: the curve cut into stretches whose XZ chords are at most `step`,
// each box the chord's bounds grown by `grow`.
void AppendSegmentBoxes(const Spline::SplineData& spline, uint32 segment, float32 step, float32 grow,
                        std::vector<Mathematics::Rect>& boxes)
{
    constexpr float32 kFirstPiece = 1.0f / 16.0f;
    constexpr float32 kSmallestPiece = 1.0f / 1048576.0f;
    const float32 segments = static_cast<float32>(spline.GetSegmentCount());
    float32 start = 0.0f;
    float32 piece = kFirstPiece;
    Mathematics::Vector3 from = Spline::EvaluatePosition(spline, static_cast<float32>(segment) / segments);
    while (start < 1.0f)
    {
        const float32 end = std::min(start + piece, 1.0f);
        const Mathematics::Vector3 to = Spline::EvaluatePosition(spline, (static_cast<float32>(segment) + end) / segments);
        const Mathematics::Vector2 chord(to.x - from.x, to.z - from.z);
        if (Mathematics::Vector2::Dot(chord, chord) > step * step && piece > kSmallestPiece)
        {
            piece *= 0.5f;
            continue;
        }
        boxes.push_back(Mathematics::Rect::FromEdges(std::min(from.x, to.x) - grow, std::min(from.z, to.z) - grow,
                                                     std::max(from.x, to.x) + grow, std::max(from.z, to.z) + grow));
        start = end;
        from = to;
        piece *= 2.0f;
    }
}

} // namespace

bool AppendSplineBandBoxes(const ResolvedModifier& mod, float32 step, std::vector<Mathematics::Rect>& boxes)
{
    if (!HasSplineBandFootprint(mod))
        return false;
    // The weight is above zero only within the radius and the falloff of a point of the curve (SignedDistanceToSplineXZ);
    // a segment's radius is a blend of its two points' radii.
    const Spline::SplineData& spline = *mod.ResolvedSpline;
    const uint32 points = static_cast<uint32>(spline.Points.size());
    const float32 falloff = std::max(mod.Falloff, 0.0f);
    for (uint32 segment = 0; segment < spline.GetSegmentCount(); ++segment)
    {
        const uint32 next = spline.IsEffectivelyClosed() ? (segment + 1u) % points : std::min(segment + 1u, points - 1u);
        const float32 radius = std::max({spline.Points[segment].Radius, spline.Points[next].Radius, 0.0f});
        AppendSegmentBoxes(spline, segment, step, radius + falloff + step, boxes);
    }
    return true;
}

namespace
{

// Map a zone payload's texel rect (max exclusive) into a world-space AABB via the zone
// transform (RectHalfX/Z already fold the transform scale). The payload is width x height texels,
// each at least 2. The rect's X is world X and its Y is world Z.
Mathematics::Rect ZoneTexelsWorldRect(const ResolvedModifier& mod, const DirtyRegionLog::Region& texels,
                                      uint32 width, uint32 height)
{
    const float32 invW = 1.0f / static_cast<float32>(width - 1);
    const float32 invH = 1.0f / static_cast<float32>(height - 1);
    // Expand the texel rect by one texel (bilinear reach) before mapping to UV.
    const float32 u0 = Math::Clamp01((texels.MinX - 1) * invW);
    const float32 u1 = Math::Clamp01(texels.MaxX * invW);
    const float32 v0 = Math::Clamp01((texels.MinZ - 1) * invH);
    const float32 v1 = Math::Clamp01(texels.MaxZ * invH);

    // UV -> zone-local (the payload spans [-RectHalf, +RectHalf] in each axis), padded by the falloff as the zone's
    // bounds are, so an edge dab bakes the whole falloff skirt.
    const Mathematics::Rect local =
        Mathematics::Rect::FromEdges((2.0f * u0 - 1.0f) * mod.RectHalfX, (2.0f * v0 - 1.0f) * mod.RectHalfZ,
                                     (2.0f * u1 - 1.0f) * mod.RectHalfX, (2.0f * v1 - 1.0f) * mod.RectHalfZ)
            .Inflated(mod.Falloff);

    const Mathematics::YawRotation turn = Mathematics::YawRotation::FromRadians(mod.YawRadians);
    float32 minX = std::numeric_limits<float32>::max();
    float32 minZ = std::numeric_limits<float32>::max();
    float32 maxX = -std::numeric_limits<float32>::max();
    float32 maxZ = -std::numeric_limits<float32>::max();
    for (const float32 lx : {local.X, local.Right()})
        for (const float32 lz : {local.Y, local.Bottom()})
        {
            const Mathematics::Vector2 offset = turn.ToWorld(lx, lz);
            const float32 wx = mod.Position.x + offset.x;
            const float32 wz = mod.Position.z + offset.y;
            minX = std::min(minX, wx);
            minZ = std::min(minZ, wz);
            maxX = std::max(maxX, wx);
            maxZ = std::max(maxZ, wz);
        }

    return Mathematics::Rect::FromEdges(minX, minZ, maxX, maxZ);
}

// True when the two control points give a band the same course and width. Only a Bezier curve reads the tangents.
bool ShapesTheBandAlike(const Spline::SplineControlPoint& a, const Spline::SplineControlPoint& b, bool bezier)
{
    return Mathematics::SameVector(a.Position, b.Position) && a.Radius == b.Radius &&
           (!bezier || (Mathematics::SameVector(a.TangentIn, b.TangentIn) &&
                       Mathematics::SameVector(a.TangentOut, b.TangentOut)));
}

float32 WidestRadius(const Spline::SplineData& spline)
{
    float32 widest = 0.0f;
    for (const Spline::SplineControlPoint& point : spline.Points)
        widest = std::max(widest, point.Radius);
    return widest;
}

// True when a control point that shapes segment `segment` differs. A segment reads its two ends and, on a Catmull-Rom
// curve, one point past each.
bool SegmentChanged(const Spline::SplineData& before, const Spline::SplineData& after, uint32 segment)
{
    const int64 points = static_cast<int64>(after.Points.size());
    const bool bezier = after.Type == Spline::SplineType::CubicBezier;
    for (int64 point = static_cast<int64>(segment) - 1; point <= static_cast<int64>(segment) + 2; ++point)
    {
        const int64 held = after.IsEffectivelyClosed() ? (point + points) % points : std::clamp<int64>(point, 0, points - 1);
        const auto index = static_cast<std::size_t>(held);
        if (!ShapesTheBandAlike(before.Points[index], after.Points[index], bezier))
            return true;
    }
    return false;
}

} // namespace

bool AppendChangedBandBoxes(const ResolvedModifier& before, const ResolvedModifier& after, float32 step,
                            std::vector<Mathematics::Rect>& beforeBoxes, std::vector<Mathematics::Rect>& afterBoxes)
{
    if (!HasSplineBandFootprint(before) || !HasSplineBandFootprint(after))
        return false;
    const Spline::SplineData& old = *before.ResolvedSpline;
    const Spline::SplineData& now = *after.ResolvedSpline;
    if (old.Points.size() != now.Points.size() || old.Type != now.Type ||
        old.IsEffectivelyClosed() != now.IsEffectivelyClosed())
        return false;
    const float32 falloff = std::max({before.Falloff, after.Falloff, 0.0f});
    const float32 grow = std::max(WidestRadius(old), WidestRadius(now)) + falloff + step;
    for (uint32 segment = 0; segment < now.GetSegmentCount(); ++segment)
        if (SegmentChanged(old, now, segment))
        {
            AppendSegmentBoxes(old, segment, step, grow, beforeBoxes);
            AppendSegmentBoxes(now, segment, step, grow, afterBoxes);
        }
    return true;
}

Mathematics::WorldBounds ZoneTexelsBox(const ResolvedModifier& zone, const DirtyRegionLog::Region& texels, uint32 width,
                                       uint32 height)
{
    const Mathematics::Rect rect = ZoneTexelsWorldRect(zone, texels, width, height);
    if (zone.ExactPosition.FrameAnchor().X == 0.0 && zone.ExactPosition.FrameAnchor().Z == 0.0)
        return {{rect.X, 0.0, rect.Y}, {rect.Right(), 0.0, rect.Bottom()}};
    // The rect is about the zone's 32-bit position. Far out it moves by the rounding of that position and grows by two
    // 32-bit steps for its own rounding.
    constexpr float32 inf = std::numeric_limits<float32>::infinity();
    const float64 shiftX = zone.ExactPosition.X - zone.Position.x;
    const float64 shiftZ = zone.ExactPosition.Z - zone.Position.z;
    return {{GrowByTwoSteps(rect.X, -inf) + shiftX, 0.0, GrowByTwoSteps(rect.Y, -inf) + shiftZ},
            {GrowByTwoSteps(rect.Right(), inf) + shiftX, 0.0, GrowByTwoSteps(rect.Bottom(), inf) + shiftZ}};
}

} // namespace GameEngine::TerrainECS
