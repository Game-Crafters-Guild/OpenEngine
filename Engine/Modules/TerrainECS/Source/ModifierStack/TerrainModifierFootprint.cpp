#include "ModifierStack/TerrainModifierFootprint.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Transcendental.h"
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

} // namespace GameEngine::TerrainECS
