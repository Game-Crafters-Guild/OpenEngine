#include "TerrainECS/TerrainModifierSystem.h"
#include "AreaFlatten/AreaReferenceSurface.h"
#include "Mathematics/Interpolation.h"
#include "TerrainGrass/TerrainGrassCompose.h"
#include "TerrainRowBands.h"
#include "TerrainBakeKeyBuilder.h"
#include "ModifierStack/TerrainModifierBakeOrder.h"
#include "ModifierStack/TerrainModifierFootprint.h"
#include "ModifierStack/TerrainModifierStack/TerrainModifierStackFrames.h"
#include "TileStreamDebug.h"
#include "TerrainECS/ModifierStack/TerrainModifierStack.h"
#include "TerrainECS/TerrainColorMap/TerrainColorMapBaker.h"
#include "TerrainECS/TerrainModifierComponents.h" // the canonical set the gather reads (change gate)
#include "TerrainECS/TerrainAtlas.h" // shared coarse field lattice
#include "TerrainECS/TerrainEntityProvisioning.h" // the default rows the first composed range places
#include "TerrainECS/TerrainSizingPlan.h" // same unified/atlas engagement rule as extraction
#include "TerrainSurface/TerrainRuleRowWeights/TerrainRuleRowWeights.h"
#include "TerrainSurface/TerrainRuleRowWeights/TerrainRuleRowWeightsByThread.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h"   // per-texel rule row evaluation
#include "Noise/FractalNoise.h"
#include "TerrainECS/TerrainRuleNoise.h"
#include "TerrainECS/TerrainSplatComposite.h"    // the RGBA8 splat write paint and rules share
#include "Planet/PlanetLayerCap.h"
#include "TerrainECS/Planet/PlanetModifierFrame.h"
#include "TerrainECS/Planet/PlanetPageRequester.h" // PlanetFaceSamples
#include "CBTTerrain/CBTPlanetShading.h"  // PlanetRelief (the flatten cancels the base relief)
#include "Components/Terrain/Terrain.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/YawRotation.h"
#include "Spline/SplineData.h"
#include "Terrain/TerrainTypes.h" // kMaxTerrainMaterialLayers (the paint-layer clamp bound)
#include "Spline/SplineEvaluator.h"
#include "SplineECS/SplineService.h"
#include "Core/Engine.h"
#include "Core/CpuProfiler.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "Assets/AssetManager.h"
#include "Assets/TextureAsset.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/ParallelAlgorithms.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <utility>

namespace GameEngine::TerrainECS
{
namespace
{

// Simple hash combine for change detection.
uint64 HashCombine(uint64 seed, uint64 value)
{
    return seed ^ (value + 0x9e3779b9 + (seed << 6) + (seed >> 2));
}

// A pooled effect's value is an absolute candidate HEIGHT for the flatten and a
// DISPLACEMENT for every other poolable kind. The pool LERPS the ground toward
// the first and ADDS the second; that is the only difference between the two
// arms, and everything else about a pool — the accumulation, the coverage clamp,
// the claim mask — is shared.
//
// Applying the height arm to a displacement would drag the ground toward the
// displacement's magnitude as if it were an altitude: a +5 m embankment pooled
// as a height would pull 100 m terrain down to 5 m.
bool PooledValueIsHeight(ResolvedEffect::Kind kind)
{
    return kind == ResolvedEffect::Kind::Flatten;
}

// The blend and pooling fields live in the UNION, so every kind-general reader
// goes through these rather than naming one member and silently reading a
// neighbour's bytes. Valid only for a poolable kind; the callers all establish
// that first.
Components::TerrainModifierBlend EffectBlend(const ResolvedEffect& fx)
{
    switch (fx.EffectKind)
    {
    case ResolvedEffect::Kind::Flatten:      return fx.Flatten.Blend;
    case ResolvedEffect::Kind::HeightOffset: return fx.HeightOffset.Blend;
    case ResolvedEffect::Kind::Noise:        return fx.Noise.Blend;
    case ResolvedEffect::Kind::Stamp:        return fx.Stamp.Blend;
    default:
        assert(false && "EffectBlend read on a kind that carries no blend");
        return Components::TerrainModifierBlend::Add;
    }
}

float32 EffectBlendSmoothing(const ResolvedEffect& fx)
{
    switch (fx.EffectKind)
    {
    case ResolvedEffect::Kind::Flatten:      return fx.Flatten.BlendSmoothing;
    case ResolvedEffect::Kind::HeightOffset: return fx.HeightOffset.BlendSmoothing;
    case ResolvedEffect::Kind::Noise:        return fx.Noise.BlendSmoothing;
    case ResolvedEffect::Kind::Stamp:        return fx.Stamp.BlendSmoothing;
    default:
        assert(false && "EffectBlendSmoothing read on a kind that carries no blend");
        return 0.0f;
    }
}

StringId EffectPoolGroup(const ResolvedEffect& fx)
{
    switch (fx.EffectKind)
    {
    case ResolvedEffect::Kind::Flatten:      return fx.Flatten.PoolGroup;
    case ResolvedEffect::Kind::HeightOffset: return fx.HeightOffset.PoolGroup;
    case ResolvedEffect::Kind::Noise:        return fx.Noise.PoolGroup;
    case ResolvedEffect::Kind::Stamp:        return fx.Stamp.PoolGroup;
    default:
        assert(false && "EffectPoolGroup read on a kind that cannot pool");
        return kDefaultHeightPool;
    }
}

// The kinds that carry a RespectClaims flag: the four height kinds and the two
// splat kinds. The ground claim itself does not — a claim does not defer to a
// claim.
bool EffectCanRespectClaims(ResolvedEffect::Kind kind)
{
    return IsPoolableKind(kind) || ResolvedEffect::IsSplat(kind);
}

bool EffectRespectClaims(const ResolvedEffect& fx)
{
    switch (fx.EffectKind)
    {
    case ResolvedEffect::Kind::Flatten:      return fx.Flatten.RespectClaims;
    case ResolvedEffect::Kind::HeightOffset: return fx.HeightOffset.RespectClaims;
    case ResolvedEffect::Kind::Noise:        return fx.Noise.RespectClaims;
    case ResolvedEffect::Kind::Stamp:        return fx.Stamp.RespectClaims;
    case ResolvedEffect::Kind::PaintLayer:   return fx.PaintLayer.RespectClaims;
    case ResolvedEffect::Kind::Rules:        return fx.Rules.RespectClaims;
    default:
        assert(false && "EffectRespectClaims read on a kind that carries no claim flag");
        return false;
    }
}

// Fold one volume's ownership into the claim buffer at one texel.
//
// MAX, never sum: two claimants cannot own more than all of it, and the operator
// is idempotent under overlap so the claim does not depend on how many volumes
// happen to cover a texel. Saturated at 1 HERE, where ownership enters the
// buffer, so every reader gets a mask in [0, 1]: a reader weights itself by
// 1 - owned, and a Strength above 1 would otherwise make that negative and push
// its effect the wrong way instead of holding it back harder.
//
// ONE implementation, called by the height pass and the splat pass on their own
// grids. Two implementations of one operator is exactly what let a claim invert
// the blend on a single path in an earlier slice.
void AccumulateGroundClaim(float32& owned, float32 strength, float32 shapeWeight)
{
    owned = std::min(1.0f, std::max(owned, strength * shapeWeight));
}

// The effect's name as an author sees it in the inspector. Only the warnings use
// it, and they must name the section the author has to go and change.
const char* EffectKindName(ResolvedEffect::Kind kind)
{
    switch (kind)
    {
    case ResolvedEffect::Kind::Flatten:      return "Flatten";
    case ResolvedEffect::Kind::HeightOffset: return "Height Offset";
    case ResolvedEffect::Kind::Noise:        return "Noise";
    case ResolvedEffect::Kind::Stamp:        return "Stamp";
    case ResolvedEffect::Kind::PaintLayer:   return "Paint Layer";
    case ResolvedEffect::Kind::Rules:        return "Surface Rules";
    case ResolvedEffect::Kind::GroundClaim:  return "Ground Claim";
    default:                                 return "effect";
    }
}

// An effect that joins a POOL rather than writing at its own stack position.
// The one predicate every consumer asks — the planar bake that accumulates it,
// the GPU packer and the sphere path that refuse it, the warnings that reason
// about its claim masking — so none of them can disagree about what pooling is.
bool IsPooled(const ResolvedEffect& fx)
{
    // The first test keeps EffectBlend off a kind that has no blend.
    return IsPoolableKind(fx.EffectKind) && JoinsPool(fx.EffectKind, EffectBlend(fx));
}

bool ModifierHasKind(const ResolvedModifier& mod, ResolvedEffect::Kind kind)
{
    return std::any_of(mod.Effects.begin(), mod.Effects.end(),
                       [kind](const ResolvedEffect& fx) { return fx.EffectKind == kind; });
}

const ResolvedEffect* FindEffectOfKind(const ResolvedModifier& mod, ResolvedEffect::Kind kind)
{
    for (const auto& fx : mod.Effects)
        if (fx.EffectKind == kind)
            return &fx;
    return nullptr;
}

// Footprint overlap in XZ, on the gathered AABBs. Both claim warnings ask it.
bool ModifiersOverlapXZ(const ResolvedModifier& a, const ResolvedModifier& b)
{
    return a.BoundsMinX <= b.BoundsMaxX && b.BoundsMinX <= a.BoundsMaxX
        && a.BoundsMinZ <= b.BoundsMaxZ && b.BoundsMinZ <= a.BoundsMaxZ;
}

// True when any effect in this modifier's stack is pooled.
bool HasPooledEffect(const ResolvedModifier& mod)
{
    if (mod.ModType != ResolvedModifier::Type::Volume)
        return false;
    for (const auto& fx : mod.Effects)
        if (IsPooled(fx))
            return true;
    return false;
}

// The pooled FLATTEN in a modifier's stack, or null. Distinct from the general
// predicate above and deliberately kept: the per-station route grade is the
// flatten's alone, so the polyline scan is conditioned on this rather than on
// pooling in general. One component of a type per entity, so a volume carries at
// most one flatten and therefore at most one pooled flatten.
const ResolvedEffect* FindPooledFlatten(const ResolvedModifier& mod)
{
    if (mod.ModType != ResolvedModifier::Type::Volume)
        return nullptr;
    for (const auto& fx : mod.Effects)
        if (fx.EffectKind == ResolvedEffect::Kind::Flatten && IsPooled(fx))
            return &fx;
    return nullptr;
}

// The authored bound and the bound the fBM loop actually enforces have to be the
// same number, or a count between them would clamp at the gather and then sum a
// different number of octaves than the author asked for.
static_assert(Components::kMaxNoiseOctaves == Noise::kMaxOctaves,
              "the authored octave cap and the noise module's loop backstop must agree");

// Polynomial smooth-min (the SDF union with a blend radius): C1 everywhere, so two masses
// meeting produce a rounded saddle instead of a crease. `k` is in the same units as a and b.
// Undefined at k <= 0 — callers guard.
float32 PolynomialSmoothMin(float32 a, float32 b, float32 k)
{
    const float32 t = Math::Clamp01(0.5f + 0.5f * (b - a) / k);
    return (b + (a - b) * t) - k * t * (1.0f - t);
}

// The whole blend algebra, in normalized height. `value` is the effect's contribution:
// a DISPLACEMENT for Add/Subtract, a candidate HEIGHT for Set and the union operators.
// Every arm is weight-feathered so a volume's falloff skirt never steps.
//
// Add is the default arm, so any value outside the enum reaching a component still bakes
// as Add. Add/Subtract/Set keep their literal shipped expressions rather than a common
// lerp rewrite, because (h + v) - h is not h's neighbour in float and the migration-parity
// bakes compare bytes.
//
// `smoothingNorm` is the SmoothMin/SmoothMax blend radius already divided by the height
// scale; a non-positive radius degenerates to the hard operator.
float32 BlendHeight(float32 current, float32 value, float32 weight,
                    Components::TerrainModifierBlend blend, float32 smoothingNorm)
{
    switch (blend)
    {
    case Components::TerrainModifierBlend::Subtract:
        return current - value * weight;
    case Components::TerrainModifierBlend::Set:
        return current + (value - current) * weight;
    case Components::TerrainModifierBlend::Min:
        return current + (std::min(current, value) - current) * weight;
    case Components::TerrainModifierBlend::Max:
        return current + (std::max(current, value) - current) * weight;
    case Components::TerrainModifierBlend::SmoothMin:
    {
        const float32 unioned = smoothingNorm > 0.0f
            ? PolynomialSmoothMin(current, value, smoothingNorm)
            : std::min(current, value);
        return current + (unioned - current) * weight;
    }
    case Components::TerrainModifierBlend::SmoothMax:
    {
        // smoothMax(a, b, k) == -smoothMin(-a, -b, k).
        const float32 unioned = smoothingNorm > 0.0f
            ? -PolynomialSmoothMin(-current, -value, smoothingNorm)
            : std::max(current, value);
        return current + (unioned - current) * weight;
    }
    case Components::TerrainModifierBlend::Add:
    default:
        return current + value * weight;
    }
}

// The refusal for a volume effect kind the kernel has no row for.
GpuHeightBakeRefusalReason HeightEffectRefusal(ResolvedEffect::Kind kind)
{
    switch (kind)
    {
    case ResolvedEffect::Kind::HeightOffset: return GpuHeightBakeRefusalReason::HeightOffset;
    case ResolvedEffect::Kind::Stamp:        return GpuHeightBakeRefusalReason::Stamp;
    case ResolvedEffect::Kind::GroundClaim:  return GpuHeightBakeRefusalReason::GroundClaim;
    default:                                 return GpuHeightBakeRefusalReason::OtherEffect;
    }
}

// Why the kernel cannot compute `modifier` as a whole, or None. Checked in this order: shape, global
// scope, modifier kind, inward feather or weight.
GpuHeightBakeRefusalReason ModifierGpuRefusal(const ResolvedModifier& modifier)
{
    using Reason = GpuHeightBakeRefusalReason;
    if (modifier.Shape == Components::TerrainModifierShape::Spline)
        return Reason::SplineShape;
    // The kernel's ComputeWeight knows circles and rectangles only, and a global volume packed as
    // either would bake its authored half-extents as a footprint instead of covering the world.
    if (modifier.GlobalScope)
        return Reason::GlobalVolume;
    // A zone's payload has no kernel twin.
    if (modifier.ModType != ResolvedModifier::Type::Volume)
        return modifier.ModType == ResolvedModifier::Type::SculptZone ? Reason::SculptZone : Reason::OtherEffect;
    // A volume packs one record per height effect, which is exact only for the plain outward
    // falloff. The kernel has no inward feather (one ramp across the edge) and no master weight.
    if (modifier.FalloffInward > 0.0f || modifier.Weight != 1.0f)
        return Reason::InwardFeatherOrWeight;
    return Reason::None;
}

// Why the kernel cannot compute one height effect of a volume, or None. Checked in this order:
// pooling, height from the volume, erosion, effect kind.
GpuHeightBakeRefusalReason EffectGpuRefusal(const ResolvedEffect& fx)
{
    using Reason = GpuHeightBakeRefusalReason;
    // Pooling adds the values of several modifiers, then applies the average once. The kernel reads one
    // record per texel and has no scratch to add into, and it has no Average id: a packed pooled effect
    // bakes as Add. Every poolable kind refuses.
    if (IsPooled(fx))
        return Reason::PooledBlend;
    switch (fx.EffectKind)
    {
    case ResolvedEffect::Kind::Flatten:
        // The kernel has no reference-height lookup: only an absolute target is expressible.
        return fx.Flatten.UseVolumeHeight ? Reason::HeightFromVolume : Reason::None;
    case ResolvedEffect::Kind::Noise:
        // The kernel has no erosion twin (no erosion_filter.glsl).
        return fx.Noise.Erosion.Strength > 0.0f ? Reason::Erosion : Reason::None;
    default:
        return HeightEffectRefusal(fx.EffectKind);
    }
}

// Writes the own frame of `modifier` (ResolvedModifier::OwnFrame) into a kernel row, which a sample past the near band
// reads (SampleFrameOf). A modifier with no own frame leaves HasOwnFrame 0: the kernel reads it at the frame values.
template <typename GpuRow>
void PackOwnFrame(const ResolvedModifier& modifier, GpuRow& row)
{
    if (modifier.OwnFrame == nullptr)
        return;
    // The frame's anchor is a sector origin, so its split is the sector with no offset.
    const GpuSectorSplit anchor = SplitForGpuBake(
        Mathematics::WorldPosition{modifier.OwnFrame->FrameAnchorX, 0.0, modifier.OwnFrame->FrameAnchorZ});
    row.HasOwnFrame = 1u;
    row.OwnCenterX = modifier.OwnFrame->Position.x;
    row.OwnCenterZ = modifier.OwnFrame->Position.z;
    row.OwnSectorX = anchor.SectorX;
    row.OwnSectorZ = anchor.SectorZ;
}

// The kernel row of a volume's flatten or noise effect that EffectGpuRefusal accepts.
ModifierGpu PackEffectRow(const ResolvedModifier& modifier, const ResolvedEffect& fx)
{
    ModifierGpu row{};
    row.Shape = (modifier.Shape == Components::TerrainModifierShape::Circle)
                    ? static_cast<uint32>(ModifierGpuShape::Circle)
                    : static_cast<uint32>(ModifierGpuShape::Rectangle);
    row.CenterX = modifier.Position.x;
    row.CenterZ = modifier.Position.z;
    PackOwnFrame(modifier, row);
    row.Yaw = modifier.YawRadians;
    row.Radius = modifier.Radius;
    row.RectHalfX = modifier.RectHalfX;
    row.RectHalfZ = modifier.RectHalfZ;
    row.Falloff = modifier.Falloff;
    if (fx.EffectKind == ResolvedEffect::Kind::Flatten)
    {
        row.Type = static_cast<uint32>(ModifierGpuType::Flatten);
        row.Blend = static_cast<uint32>(fx.Flatten.Blend);
        row.BlendSmoothing = fx.Flatten.BlendSmoothing;
        row.NoiseFreqOrTarget = fx.Flatten.TargetHeight;
        return row;
    }
    row.Type = static_cast<uint32>(ModifierGpuType::Noise);
    row.Blend = static_cast<uint32>(fx.Noise.Blend);
    row.BlendSmoothing = fx.Noise.BlendSmoothing;
    row.Octaves = fx.Noise.Octaves;
    row.NoiseFreqOrTarget = fx.Noise.CyclesPerMeter;
    row.NoiseAmp = fx.Noise.Amplitude;
    row.NoiseLacunarity = fx.Noise.Lacunarity;
    row.NoisePersistence = fx.Noise.Persistence;
    row.Seed = fx.Noise.Seed;
    return row;
}

// Keeps the first refusal in `first` and counts each later one in `others`.
void NoteGpuRefusal(GpuHeightBakeRefusal& first, uint32& others, GpuHeightBakeRefusalReason reason,
                    ECS::EntityHandle entity)
{
    if (first.Reason == GpuHeightBakeRefusalReason::None)
        first = GpuHeightBakeRefusal{reason, entity};
    else
        ++others;
}

// Packs the priority-sorted modifiers into the GPU height kernel's rows. Returns the first modifier
// the kernel cannot compute and why (None when all pack), and counts the refusing effects after it in
// `outOtherRefusals`. `out` is empty on a refusal.
GpuHeightBakeRefusal PackModifiersForGpuBake(const std::vector<ResolvedModifier>& mods, std::vector<ModifierGpu>& out,
                                             uint32& outOtherRefusals)
{
    using Reason = GpuHeightBakeRefusalReason;
    out.clear();
    out.reserve(mods.size());
    outOtherRefusals = 0;
    GpuHeightBakeRefusal first;
    for (const auto& modifier : mods)
    {
        if (modifier.IsSplatOnlyModifier())
            continue; // paint layer / paint zone / paint-only volume — no height contribution
        if (const Reason reason = ModifierGpuRefusal(modifier); reason != Reason::None)
        {
            NoteGpuRefusal(first, outOtherRefusals, reason, modifier.Entity);
            continue;
        }
        for (const auto& fx : modifier.Effects)
        {
            // Splat-only effects contribute nothing to the heightfield — ApplySplatModifiers
            // owns them, on whichever arm runs the splat — so they neither pack a row nor
            // refuse the height bake.
            if (ResolvedEffect::IsSplat(fx.EffectKind))
                continue;
            if (const Reason reason = EffectGpuRefusal(fx); reason != Reason::None)
                NoteGpuRefusal(first, outOtherRefusals, reason, modifier.Entity);
            else if (first.Reason == Reason::None)
                out.push_back(PackEffectRow(modifier, fx));
        }
    }
    if (first.Reason != Reason::None)
        out.clear();
    return first;
}

// The heights of a tile the modifier bake has applied every modifier to, or null when the tile is
// not resident at full detail, not baked yet, or not on the terrain's tile grid.
const Terrain::HeightfieldData* BakedTileHeights(const TiledTerrainData& tiled, const TileCoord& coord)
{
    const auto it = tiled.Tiles.find(coord);
    if (it == tiled.Tiles.end() || !it->second)
        return nullptr;
    const TerrainTileData& tile = *it->second;
    if (tile.LodState != TileLodState::Full || !tile.ModifiersApplied ||
        tile.Heightfield().GetWidth() != tiled.Config.TileConfig.HeightmapWidth ||
        tile.Heightfield().GetHeight() != tiled.Config.TileConfig.HeightmapHeight)
        return nullptr;
    return &tile.Heightfield();
}

// True when the bake can divide an effect value by `heightScale`: a normal float. Zero, a subnormal value,
// infinity and NaN fail. A negative normal scale passes.
bool CanDivideByHeightScale(float32 heightScale)
{
    return std::isnormal(heightScale);
}

// The terrain gates of the GPU height bake, in check order. The kernel writes only through the
// atlas slot table of a whole-resident terrain and composes only the Generated noise base. The kernel
// divides by `heightScale`, so a scale the bake cannot divide by stays on the CPU, where the guard holds.
GpuHeightBakeRefusalReason GpuHeightBakeTerrainRefusal(const TiledTerrainData& tiled, float32 heightScale)
{
    if (!IsGpuHeightBakeEnabled())
        return GpuHeightBakeRefusalReason::Disabled;
    if (!tiled.AtlasGpuBakeEligible)
        return GpuHeightBakeRefusalReason::TextureLayout;
    if (!tiled.Config.Base.Noise)
        return GpuHeightBakeRefusalReason::BaseSource;
    if (!CanDivideByHeightScale(heightScale))
        return GpuHeightBakeRefusalReason::HeightScale;
    return GpuHeightBakeRefusalReason::None;
}

// Stores the bake decision on the terrain's report. Each change increases the report's revision and
// logs the decision once, so a drag does not log every step.
void RecordHeightBakeDecision(TiledTerrainData& tiled, ECS::EntityHandle terrainEntity,
                              GpuHeightBakeRefusalReason terrainRefusal, const GpuHeightBakeRefusal& modifierRefusal,
                              uint32 otherModifierRefusals)
{
    TerrainHeightBakeReport& report = tiled.HeightBakeReport;
    const TerrainHeightBakePath path =
        terrainRefusal == GpuHeightBakeRefusalReason::None && modifierRefusal.Reason == GpuHeightBakeRefusalReason::None
            ? TerrainHeightBakePath::Gpu
            : TerrainHeightBakePath::Cpu;
    const bool changed = report.Path != path || report.TerrainRefusal != terrainRefusal ||
                         report.ModifierRefusal != modifierRefusal ||
                         report.OtherModifierRefusals != otherModifierRefusals;
    if (!changed)
        return;
    report.Path = path;
    report.TerrainRefusal = terrainRefusal;
    report.ModifierRefusal = modifierRefusal;
    report.OtherModifierRefusals = otherModifierRefusals;
    ++report.Revision;
    if (path == TerrainHeightBakePath::Gpu)
    {
        Logger::Log::Info("Terrain.HeightBakePath terrain={} path=gpu", terrainEntity.ToString());
        return;
    }
    if (terrainRefusal != GpuHeightBakeRefusalReason::None)
    {
        // A reason on the terrain itself names no volume; get_terrain_stats names the modifier one.
        Logger::Log::Info("Terrain.HeightBakePath terrain={} path=cpu refusal=\"{}\" modifierRefusal=\"{}\"",
                          terrainEntity.ToString(), GpuHeightBakeRefusalName(terrainRefusal),
                          GpuHeightBakeRefusalName(modifierRefusal.Reason));
        return;
    }
    Logger::Log::Info("Terrain.HeightBakePath terrain={} path=cpu refusal=\"{}\" entity={} otherRefusals={}",
                      terrainEntity.ToString(), GpuHeightBakeRefusalName(modifierRefusal.Reason),
                      modifierRefusal.Entity.ToString(), otherModifierRefusals);
}

// Record one tile's sample rect into the GPU bake batch (slice-1b/1c) so the extraction
// system can dispatch the height evaluation on the GPU. The caller only calls this when the
// GPU eval-skip path is active (flag on + eligible + modifiers bakeable).
void RecordGpuBakeTile(TiledTerrainData& tiled, const TileCoord& coord, float32 tileSize, int32 minX, int32 minZ,
                       int32 maxX, int32 maxZ)
{
    GpuHeightBakeTileRequest r{};
    r.TileX = coord.X;
    r.TileZ = coord.Z;
    r.RectMinX = minX;
    r.RectMinZ = minZ;
    r.RectMaxX = maxX;
    r.RectMaxZ = maxZ;
    r.TileSize = tileSize;
    const Mathematics::WorldPosition& exactCorner = tiled.BakeFrame().ExactCorner();
    r.ExactOrigin = SplitForGpuBake(ExactTileCorner(exactCorner, tileSize, coord));
    r.ExactEnd = SplitForGpuBake(ExactTileCorner(exactCorner, tileSize, TileCoord{coord.X + 1, coord.Z + 1}));
    tiled.GpuBakeBatch.Tiles.push_back(r);
}

constexpr float32 kDegToRad = 0.01745329251994329577f;

// The splat's slope term reads the adjacent heights, so a splat rect is the height rect plus this.
constexpr int32 kSplatSlopePad = 2;

// The samples a splat rect grows past the height rect it follows, at samples `spacingMeters` apart:
// the slope's pad and the reach of a rule row's border box, into the tiles around an edit too.
int32 SplatDirtyPad(float32 spacingMeters)
{
    return kSplatSlopePad + static_cast<int32>(SurfaceRuleBorderRadius(spacingMeters));
}

// The heights a splat's rules measure when they lie on the splat's own grid. Heights on another
// grid get no lattice, so the bake warns and skips the rules.
SurfaceRuleHeights SameGridRuleHeights(const Terrain::HeightfieldData& field, const SplatTexelLattice& splatLattice)
{
    const bool sameGrid =
        field.GetWidth() == splatLattice.WorldX.size() && field.GetHeight() == splatLattice.WorldZ.size();
    return SurfaceRuleHeights{&field, sameGrid ? &splatLattice : nullptr, 0, 0};
}

// Bilinear sample of a single-channel mask at UV in [0,1] (clamped), texel
// centers aligned to the UV corners (heightfield-style edge mapping).
float32 SampleMaskBilinear(const float32* texels, uint32 width, uint32 height,
                           float32 u, float32 v)
{
    u = Math::Clamp01(u);
    v = Math::Clamp01(v);

    const float32 fx = u * static_cast<float32>(width - 1);
    const float32 fz = v * static_cast<float32>(height - 1);
    const uint32 x0 = static_cast<uint32>(fx);
    const uint32 z0 = static_cast<uint32>(fz);
    const uint32 x1 = std::min(x0 + 1, width - 1);
    const uint32 z1 = std::min(z0 + 1, height - 1);
    const float32 tx = fx - static_cast<float32>(x0);
    const float32 tz = fz - static_cast<float32>(z0);

    const float32 s00 = texels[static_cast<size_t>(z0) * width + x0];
    const float32 s10 = texels[static_cast<size_t>(z0) * width + x1];
    const float32 s01 = texels[static_cast<size_t>(z1) * width + x0];
    const float32 s11 = texels[static_cast<size_t>(z1) * width + x1];

    const float32 s0 = s00 + tx * (s10 - s00);
    const float32 s1 = s01 + tx * (s11 - s01);
    return s0 + tz * (s1 - s0);
}

// A pooled effect's pool id: the authored group name hashed, or the DEFAULT
// POOL for the (usual) unnamed case.
//
// kDefaultHeightPool rather than the hash of the empty string, so that a name
// someone does author can never collide with the pool every unnamed member
// shares. Blending is the default and the name is the opt-OUT: leaving it blank
// is how a route says "I am part of the same ground as everything else".
//
// The id alone is NOT the pool key — the bake pairs it with the effect kind, so
// two kinds sharing a name stay in separate pools.
template <typename TEffect>
StringId ResolvePoolGroup(const TEffect& effect)
{
    const std::string_view name = Components::EffectPoolName(effect);
    if (name.empty())
        return kDefaultHeightPool;
    const StringId id = HashStringId(name);
    // A named group that hashed onto the sentinel would silently join the shared
    // pool instead of separating from it — the one failure this scheme can have,
    // and one displaced name is a better answer than one silent merge.
    return id == kDefaultHeightPool ? id + 1 : id;
}

// Map a zone payload's texel rect (max exclusive) into a world-space AABB via the zone
// transform (RectHalfX/Z already fold the transform scale). The falloff pads the zone-local rect
// before the rotation, as the zone's bounds do, so an edge dab re-bakes the whole falloff skirt.
// The payload is width x height texels, each at least 2. The rect's X is world X and its Y is world Z.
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

    // UV -> zone-local (the payload spans [-RectHalf, +RectHalf] in each axis).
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

// True when the bake of a planar terrain with `frame` and a size of (sizeX, sizeZ) meters reads the exact corner: its
// lattice leaves the near band (SampleFrameOf). The state hash and the surface store keys hash the exact corner then.
bool PlanarBakeReadsExactCorner(const TerrainBakeFrame& frame, float32 sizeX, float32 sizeZ)
{
    return !LatticeInNearBand(frame.CornerX(), frame.CornerZ(), sizeX, sizeZ);
}

// The state of one terrain that a full bake of it reads: a change of it bakes that terrain whole.
uint64 TerrainStateHashOf(ECS::World& world, TerrainService& terrainService, ECS::EntityHandle entity,
                          const Components::Terrain& terrain, const Components::WorldTransform& worldXf)
{
    auto hashFloat = [](float32 f) -> uint64 {
        uint32 u;
        std::memcpy(&u, &f, sizeof(u));
        return static_cast<uint64>(u);
    };

    uint64 hash = 0;
    // What the bake reads of the position: the frame's anchor and corner and the 32-bit Y. A lattice inside the near
    // band reads the 32-bit corner, so a move under its step bakes nothing. A planar lattice past the band also reads
    // the exact corner (SampleFrameOf).
    const TerrainBakeFrame frame(worldXf.GetPosition(), terrain.SizeX, terrain.SizeZ);
    hash = HashCombine(hash, std::bit_cast<uint64>(frame.Anchor().X));
    hash = HashCombine(hash, std::bit_cast<uint64>(frame.Anchor().Z));
    hash = HashCombine(hash, hashFloat(frame.CornerX()));
    hash = HashCombine(hash, hashFloat(frame.CornerZ()));
    if (terrain.Domain != Components::TerrainDomain::Spherical &&
        PlanarBakeReadsExactCorner(frame, terrain.SizeX, terrain.SizeZ))
    {
        hash = HashCombine(hash, std::bit_cast<uint64>(frame.ExactCorner().X));
        hash = HashCombine(hash, std::bit_cast<uint64>(frame.ExactCorner().Z));
    }
    hash = HashCombine(hash, hashFloat((worldXf.GetPosition() - Mathematics::WorldPosition{}).y));
    hash = HashCombine(hash, hashFloat(terrain.SizeX));
    hash = HashCombine(hash, hashFloat(terrain.SizeZ));
    hash = HashCombine(hash, hashFloat(terrain.HeightScale));
    hash = HashCombine(hash, hashFloat(terrain.SamplesPerMeter));

    // A planet's radius sets every modifier's angular footprint, so it is part of the state. A planar terrain does
    // not use the radius, so it does not hash it.
    hash = HashCombine(hash, static_cast<uint64>(terrain.Domain));
    if (terrain.Domain == Components::TerrainDomain::Spherical)
    {
        hash = HashCombine(hash, hashFloat(terrain.PlanetRadius));
        // A flatten cancels the base relief, so the relief is state; an absent component hashes as the default one.
        const auto* reliefPtr = world.GetComponent<Components::TerrainPlanetRelief>(entity);
        const Components::TerrainPlanetRelief relief =
            reliefPtr ? *reliefPtr : Components::TerrainPlanetRelief{};
        hash = HashCombine(hash, hashFloat(relief.Amplitude));
        hash = HashCombine(hash, hashFloat(relief.Frequency));
        hash = HashCombine(hash, static_cast<uint64>(relief.Octaves));
    }

    // The base source, heightmap and content version: a base change needs a full bake. The version lookup never
    // decodes.
    hash = HashCombine(hash, static_cast<uint64>(terrain.BaseSource));
    if (terrain.BaseSource == Components::TerrainBaseSource::HeightmapAsset
        && !terrain.TerrainAssetGuid.IsNull())
    {
        const GUID heightmapGuid = terrain.TerrainAssetGuid.ToGuid();
        hash = HashCombine(hash, static_cast<uint64>(std::hash<GUID>{}(heightmapGuid)));
        hash = HashCombine(hash, terrainService.GetHeightmapContentVersion(heightmapGuid));
    }

    hash = HashCombine(hash, static_cast<uint64>(terrain.TerrainDataHandle));
    hash = HashCombine(hash, static_cast<uint64>(terrain.TerrainDataGeneration));
    hash = HashCombine(hash, static_cast<uint64>(terrain.TiledTerrainHandle));
    hash = HashCombine(hash, static_cast<uint64>(terrain.TiledTerrainGeneration));

    TerrainHandle handle{terrain.TerrainDataHandle, terrain.TerrainDataGeneration};
    if (const auto* data = terrainService.GetTerrainData(handle))
    {
        hash = HashCombine(hash, static_cast<uint64>(data->Heightfield.GetWidth()));
        hash = HashCombine(hash, static_cast<uint64>(data->Heightfield.GetHeight()));
        hash = HashCombine(hash, static_cast<uint64>(data->Config.LODLevels));
        hash = HashCombine(hash, static_cast<uint64>(data->Config.PatchGridSize));
    }
    else
    {
        hash = HashCombine(hash, 0x4d495353494e4748ULL); // Missing heightfield handle.
    }

    TiledTerrainHandle tiledHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
    if (const auto* tiled = terrainService.GetTiledTerrainData(tiledHandle))
    {
        // Tile residency (Revision, Tiles.size) is not in this hash: a streamed tile wakes a
        // bake of that tile only (BakeTiledStreamedTiles). Only a config change that needs a
        // full bake (tile count, tile world size) is folded here.
        hash = HashCombine(hash, static_cast<uint64>(tiled->Config.TilesPerAxisX));
        hash = HashCombine(hash, static_cast<uint64>(tiled->Config.TilesPerAxisZ));
        hash = HashCombine(hash, hashFloat(tiled->Config.TileWorldSize));
    }
    return hash;
}

// Every terrain's TerrainStateHashOf, folded.
uint64 ComputeTerrainStateHash(ECS::World& world, TerrainService& terrainService)
{
    uint64 hash = 0;
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity,
                  const Components::Terrain& terrain,
                  const Components::WorldTransform& worldXf)
        { hash = HashCombine(hash, TerrainStateHashOf(world, terrainService, entity, terrain, worldXf)); });
    return hash;
}

// Writes the corner of each tiled set from its entity's transform: the corner of tile (0, 0), in world meters.
void WriteTiledTerrainCorners(ECS::World& world, TerrainService& terrainService)
{
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [&terrainService](ECS::EntityHandle, const Components::Terrain& terrain,
                          const Components::WorldTransform& worldXf)
        {
            const TiledTerrainHandle handle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
            TiledTerrainData* tiled =
                handle == TiledTerrainHandle{} ? nullptr : terrainService.GetTiledTerrainData(handle);
            if (!tiled)
                return;
            tiled->SetCorner(terrain, worldXf);
        });
}

// True when the table of every zone in `stack` is shared, so a brush write after the gather makes a new table.
[[maybe_unused]] bool EveryZoneTableIsShared(std::span<const ResolvedModifier> stack)
{
    return std::all_of(stack.begin(), stack.end(), [](const ResolvedModifier& mod) {
        return !mod.ZoneTexels.IsLoaded() || mod.ZoneTexels.Table()->IsShared();
    });
}

// True when any enabled tiled terrain has a tile whose authored modifiers have not been
// applied yet — i.e. a tile just streamed in. Covers BOTH LODs: a Full arrival needs its
// height + splat bake, and a COARSE arrival needs the surface rules composited over its
// coarse splat, or the distant ring renders the unbaked base and pops on upgrade. Owes a
// bake (ConsumeChangeGate) and forces a bake pass (Update) even though the terrain-
// state hash is unchanged (residency is deliberately out of that hash). The bake
// scopes to the un-applied tiles alone (BakeTiledStreamedTiles), so a stream-in
// costs one tile's bake — never a full re-bake / collider re-cook of every tile.
// O(resident tiles) flag scan, short-circuits on the first hit; touches no
// samples (the idle-scan perf oracle is unaffected).
bool AnyTiledTileNeedsModifierBake(ECS::World& world, TerrainService& terrainService)
{
    bool needs = false;
    world.Query<ECS::Read<Components::Terrain>>()
        .Each([&](ECS::EntityHandle /*entity*/, const Components::Terrain& terrain)
        {
            if (needs)
                return;
            if (terrain.TiledTerrainHandle == 0 && terrain.TiledTerrainGeneration == 0)
                return;
            TiledTerrainHandle handle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
            const auto* tiled = terrainService.GetTiledTerrainData(handle);
            if (!tiled)
                return;
            for (const auto& [coord, tilePtr] : tiled->Tiles)
            {
                if (!tilePtr)
                    continue;
                const bool fullNeedsBake =
                    tilePtr->LodState == TileLodState::Full && !tilePtr->ModifiersApplied;
                const bool coarseNeedsRules =
                    tilePtr->LodState == TileLodState::Coarse && !tilePtr->CoarseSplatBaked;
                if (fullNeedsBake || coarseNeedsRules)
                {
                    needs = true;
                    return;
                }
            }
        });
    return needs;
}

// True when an enabled tiled terrain has height pages but its height page overlay is not built yet
// (TiledTerrainData::AwaitsPageOverlay): owes a bake that reads the last gather. O(terrains).
bool AnyTiledTerrainAwaitsPageOverlay(ECS::World& world, TerrainService& terrainService)
{
    bool awaits = false;
    world.Query<ECS::Read<Components::Terrain>>()
        .Each([&](ECS::EntityHandle /*entity*/, const Components::Terrain& terrain)
        {
            if (awaits || (terrain.TiledTerrainHandle == 0 && terrain.TiledTerrainGeneration == 0))
                return;
            const auto* tiled = terrainService.GetTiledTerrainData(
                TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
            awaits = tiled && tiled->AwaitsPageOverlay();
        });
    return awaits;
}

// Component-level base-source inputs only: BaseSource, heightmap GUID, and
// decoded-content version per enabled terrain. Deliberately handle- and
// creation-independent (unlike ComputeTerrainStateHash) so the modifier-free
// re-fill trigger doesn't fire when extraction merely creates terrain data —
// the creation fill already applies the correct base, and startup must stay
// bake-free.
uint64 ComputeBaseInputHash(ECS::World& world, TerrainService& terrainService)
{
    uint64 hash = 0;
    world.Query<ECS::Read<Components::Terrain>>()
        .Each([&](ECS::EntityHandle /*entity*/, const Components::Terrain& terrain)
        {
            hash = HashCombine(hash, static_cast<uint64>(terrain.BaseSource));
            if (terrain.BaseSource == Components::TerrainBaseSource::HeightmapAsset
                && !terrain.TerrainAssetGuid.IsNull())
            {
                const GUID heightmapGuid = terrain.TerrainAssetGuid.ToGuid();
                hash = HashCombine(hash, static_cast<uint64>(std::hash<GUID>{}(heightmapGuid)));
                hash = HashCombine(hash, terrainService.GetHeightmapContentVersion(heightmapGuid));
            }
        });
    return hash;
}

// Reduction seeds for a heightfield min/max scan: min starts above any real
// height, max below, so the first sample replaces both. Named so the sentinel
// isn't a bare literal propagated into cached ranges.
constexpr float32 kHeightRangeSeedMin = 1e30f;
constexpr float32 kHeightRangeSeedMax = -1e30f;

// Monotonic count of per-tile min/max full scans, for the perf-regression oracle
// (GetTileHeightRescanCountForTests). Idle frames must not increment it; a region
// edit must increment it by the touched-tile count, never the resident-tile count.
std::atomic<uint64> g_TileHeightRescanCount{0};

// Monotonic count of GatherModifiers runs (GetGatherCount): the quiet-frame oracle of the tests and
// the Terrain panel's refresh. An idle frame, a streamed tile's bake or a settle bake must not increment it.
std::atomic<uint64> g_GatherCount{0};

// Kill switch for the incremental per-tile height range (block grid).
// GE_TERRAIN_INCREMENTAL_MINMAX=0 forces every region range refresh back to a full
// O(tile-samples) rescan — the pre-change behavior and the A/B measurement lever.
// Default ON.
bool IncrementalTileRangeEnabled()
{
    static const bool enabled = []
    {
        const char* v = std::getenv("GE_TERRAIN_INCREMENTAL_MINMAX");
        return !(v && v[0] == '0');
    }();
    return enabled;
}

// Kill switch for fanning the large-region modifier bake (per-tile base + modifier
// + splat re-eval) across the job pool. GE_TERRAIN_MODIFIER_PARALLEL=0 forces the
// serial per-tile path — the A/B lever + safety valve. Default ON.
bool ModifierParallelBakeEnabled()
{
    static const bool enabled = []
    {
        const char* v = std::getenv("GE_TERRAIN_MODIFIER_PARALLEL");
        return !(v && v[0] == '0');
    }();
    return enabled;
}

// GE_TERRAIN_BAKE_TIMING=1 logs the per-bake CPU cost split (height + splat pass
// ms, touched-tile count, parallel/serial). The engine-side GE_CPU_PROFILE scopes
// record to a CpuProfiler instance the editor's reader can't see across the
// static-lib singleton boundary, so this is the only editor-side attribution.
bool BakeTimingEnabled()
{
    static const bool enabled = []
    {
        const char* v = std::getenv("GE_TERRAIN_BAKE_TIMING");
        return v && v[0] != '0';
    }();
    return enabled;
}

// Blocks-per-axis of the coarse per-tile height min/max grid (TerrainTileData::
// HeightBlock*). 8x8 = 64 blocks per tile: a 48x48 sculpt dab on a 1025^2 tile
// overlaps ~1-2 of the 128x128 blocks, so a region range refresh rescans ~2 blocks
// (~32k reads) instead of the full ~1M-sample tile — the profiled ~4.6 ms/dab hitch
// collapses to ~0.2 ms while the tile CachedMin/MaxH stays byte-identical to a full
// scan (blocks partition the tile exactly). Larger dims shrink the rescan but grow
// the O(dim^2) aggregate; 8 balances a single-tile brush against a tile-spanning drag.
static constexpr uint32 kHeightRangeBlockDim = 8;

// Sample-column [x0,x1) spanned by block index b along an axis of `dim` samples
// partitioned into `blocks` blocks. Integer split covers [0,dim) exactly (no gaps,
// no overlap), so summing the per-block extremes reproduces a full-tile min/max.
static inline void HeightBlockSampleSpan(uint32 b, uint32 blocks, uint32 dim,
                                         uint32& x0, uint32& x1)
{
    x0 = static_cast<uint32>(static_cast<uint64>(b) * dim / blocks);
    x1 = static_cast<uint32>(static_cast<uint64>(b + 1) * dim / blocks);
}

// The range helpers serve a resident tile (TerrainTileData) and a compose's result (ComposedTile): both hold the block
// grid under the same names, and TileHeights gives the heights of each.
static const Terrain::HeightfieldData& TileHeights(const TerrainTileData& tile)
{
    return tile.Heightfield();
}

static const Terrain::HeightfieldData& TileHeights(const ComposedTile& tile)
{
    return tile.Heightfield;
}

// Rescan one block's cell rectangle and store its min/max into the grid slot.
template <typename HeightTile>
static void RescanTileHeightBlock(HeightTile& tile, uint32 bx, uint32 bz)
{
    const auto& hf = TileHeights(tile);
    const uint32 w = hf.GetWidth();
    const uint32 h = hf.GetHeight();
    uint32 x0, x1, z0, z1;
    HeightBlockSampleSpan(bx, tile.HeightBlockDim, w, x0, x1);
    HeightBlockSampleSpan(bz, tile.HeightBlockDim, h, z0, z1);
    float32 lo = kHeightRangeSeedMin;
    float32 hi = kHeightRangeSeedMax;
    const float32* s = hf.GetRawSamples();
    for (uint32 z = z0; z < z1; ++z)
    {
        const float32* row = s + static_cast<std::size_t>(z) * w;
        for (uint32 x = x0; x < x1; ++x)
        {
            lo = std::min(lo, row[x]);
            hi = std::max(hi, row[x]);
        }
    }
    const std::size_t idx = static_cast<std::size_t>(bz) * tile.HeightBlockDim + bx;
    tile.HeightBlockMinH[idx] = lo;
    tile.HeightBlockMaxH[idx] = hi;
}

// Aggregate every block's cached min/max into the tile CachedMin/MaxH. O(blocks).
template <typename HeightTile>
static void AggregateTileHeightBlocks(HeightTile& tile)
{
    float32 lo = kHeightRangeSeedMin;
    float32 hi = kHeightRangeSeedMax;
    for (std::size_t i = 0; i < tile.HeightBlockMinH.size(); ++i)
    {
        lo = std::min(lo, tile.HeightBlockMinH[i]);
        hi = std::max(hi, tile.HeightBlockMaxH[i]);
    }
    tile.CachedMinH = lo;
    tile.CachedMaxH = hi;
}

// (Re)build the whole per-tile block grid from the current heights + aggregate the
// tile range. O(tile samples) — paid on the first edit of a tile, a heightfield
// resize, or a streamed-in tile whose grid is stale; NOT per dab.
template <typename HeightTile>
static void RebuildTileHeightBlocks(HeightTile& tile)
{
    const uint32 w = TileHeights(tile).GetWidth();
    const uint32 h = TileHeights(tile).GetHeight();
    const uint32 dim = std::min({kHeightRangeBlockDim, std::max(1u, w), std::max(1u, h)});
    tile.HeightBlockDim = dim;
    tile.HeightBlockMinH.assign(static_cast<std::size_t>(dim) * dim, kHeightRangeSeedMin);
    tile.HeightBlockMaxH.assign(static_cast<std::size_t>(dim) * dim, kHeightRangeSeedMax);
    for (uint32 bz = 0; bz < dim; ++bz)
        for (uint32 bx = 0; bx < dim; ++bx)
            RescanTileHeightBlock(tile, bx, bz);
    AggregateTileHeightBlocks(tile);
}

// Full-tile range refresh: rebuild the block grid + aggregate. ComposeTile runs it after
// it composes a whole tile's heights, where a targeted region isn't known.
template <typename HeightTile>
void RefreshTileHeightRange(HeightTile& tile)
{
    GE_CPU_PROFILE_SCOPE("Terrain.TileHeightRescan");
    g_TileHeightRescanCount.fetch_add(1, std::memory_order_relaxed);
    RebuildTileHeightBlocks(tile);
}

// Region-scoped range refresh: rescan only the grid blocks the edited sample rect
// [minX,maxX]x[minZ,maxZ] (inclusive) overlaps, then re-aggregate. Byte-identical
// to RefreshTileHeightRange (blocks partition the tile; unedited blocks keep their
// exact extremes). Falls back to a full rebuild when the grid is absent or its dim
// no longer matches the heightfield (resize) — the one case a full scan is owed.
void RefreshTileHeightRangeRegion(TerrainTileData& tile,
                                  int32 minX, int32 minZ, int32 maxX, int32 maxZ)
{
    GE_CPU_PROFILE_SCOPE("Terrain.TileHeightRescan");
    g_TileHeightRescanCount.fetch_add(1, std::memory_order_relaxed);
    if (!IncrementalTileRangeEnabled())
    {
        RebuildTileHeightBlocks(tile); // A/B lever: full rescan every refresh.
        return;
    }
    const uint32 w = TileHeights(tile).GetWidth();
    const uint32 h = TileHeights(tile).GetHeight();
    const uint32 wantDim = std::min({kHeightRangeBlockDim, std::max(1u, w), std::max(1u, h)});
    const std::size_t wantCount = static_cast<std::size_t>(wantDim) * wantDim;
    if (tile.HeightBlockDim != wantDim || tile.HeightBlockMinH.size() != wantCount)
    {
        RebuildTileHeightBlocks(tile);
        return;
    }
    minX = std::clamp(minX, 0, static_cast<int32>(w) - 1);
    maxX = std::clamp(maxX, 0, static_cast<int32>(w) - 1);
    minZ = std::clamp(minZ, 0, static_cast<int32>(h) - 1);
    maxZ = std::clamp(maxZ, 0, static_cast<int32>(h) - 1);
    if (minX > maxX || minZ > maxZ)
        return;
    const uint32 dim = tile.HeightBlockDim;
    const uint32 bx0 = static_cast<uint32>(minX) * dim / w;
    const uint32 bx1 = static_cast<uint32>(maxX) * dim / w;
    const uint32 bz0 = static_cast<uint32>(minZ) * dim / h;
    const uint32 bz1 = static_cast<uint32>(maxZ) * dim / h;
    for (uint32 bz = bz0; bz <= bz1 && bz < dim; ++bz)
        for (uint32 bx = bx0; bx <= bx1 && bx < dim; ++bx)
            RescanTileHeightBlock(tile, bx, bz);
    AggregateTileHeightBlocks(tile);
}

// The resident height bound (CachedGlobal*): the base's range (BaseNormalizedHeightRange) joined with the
// Full tiles' cached ranges, O(tiles). The noise base can rise 8.7 percent above its band
// (TerrainNoiseStack.cpp), so the bound can grow as more tiles become Full.
void ComputeResidentGlobalHeightRange(const TiledTerrainData& tiled,
                                      float32& outMinH, float32& outMaxH)
{
    const TerrainHeightRange baseRange = BaseNormalizedHeightRange(tiled.Config);
    outMinH = baseRange.Min;
    outMaxH = baseRange.Max;
    float32 fullMinH = 0.0f;
    float32 fullMaxH = 0.0f;
    if (!FullTileHeightRange(tiled, fullMinH, fullMaxH))
        return;
    outMinH = std::min(outMinH, fullMinH);
    outMaxH = std::max(outMaxH, fullMaxH);
}

// Kill switch for the modifier change gate: GE_TERRAIN_CHANGE_GATING=0
// restores the ungated per-frame gather + hash exactly (prefix-'0' parse,
// per the ChangeFilter::Enabled convention).
bool ChangeGatingEnabled()
{
    static const bool enabled = []
    {
        const char* v = std::getenv("GE_TERRAIN_CHANGE_GATING");
        return !(v && v[0] == '0');
    }();
    return enabled;
}

// Kill switch for interactive geometry-drag re-bake coalescing:
// GE_TERRAIN_MODIFIER_COALESCE=0 restores the pre-change per-frame full-footprint
// re-bake (the before/after measurement lever and the runtime A/B). Default ON.
bool ModifierCoalesceEnabled()
{
    static const bool enabled = []
    {
        const char* v = std::getenv("GE_TERRAIN_MODIFIER_COALESCE");
        return !(v && v[0] == '0');
    }();
    return enabled;
}

// A parameter edit stamps the modifier column, and a move stamps WorldTransform. The WorldTransform
// probe reads only the modifier archetypes, so both probes cost one compare per modifier chunk.
// Neither probe stamps.
template<typename CompT>
bool ModifierChunksChanged(ECS::World& world, ECS::ChangeGate& gate)
{
    return world.Query<ECS::Read<CompT>>().template ColumnChangedSince<CompT>(gate) ||
           world.Query<ECS::Read<CompT>, ECS::Read<Components::WorldTransform>>()
               .template ColumnChangedSince<Components::WorldTransform>(gate);
}

// Column-only probe for a component the gather reads as a passenger on a volume
// entity. An effect's region and transform belong to the volume, so its own
// column is the only part of it that can change independently — the volume's
// own probe above already covers the shared WorldTransform.
template<typename CompT>
bool EffectColumnChanged(ECS::World& world, ECS::ChangeGate& gate)
{
    return world.Query<ECS::Read<CompT>>().template ColumnChangedSince<CompT>(gate);
}

// Added/Removed/Disabled lifecycle probe for one modifier type. Removed<T> and
// GetDisabled<T> are the only detectors for a component that leaves the gather —
// removed, destroyed, or switched off (its own tag or its entity): the row leaves
// the queried archetypes, so the Changed<T> scans can't see it. Switching one
// back on stamps the chunk it lands in, which the scans do see.
template<typename CompT>
bool ModifierLifecycleChanged(ECS::World& world)
{
    return !world.GetAdded<CompT>().empty() || !world.GetRemoved<CompT>().empty() ||
           !world.GetDisabled<CompT>().empty();
}

// Fold each probe over the canonical component lists rather than restating them.
// `||` short-circuits, so a hit still skips the remaining scans.
template<typename... Ts>
bool AnyLifecycleChanged(ECS::World& world, ComponentTypeList<Ts...>)
{
    return (ModifierLifecycleChanged<Ts>(world) || ...);
}

template<typename... Ts>
bool AnyRootChunksChanged(ECS::World& world, ECS::ChangeGate& gate, ComponentTypeList<Ts...>)
{
    return (ModifierChunksChanged<Ts>(world, gate) || ...);
}

template<typename... Ts>
bool AnyEffectColumnsChanged(ECS::World& world, ECS::ChangeGate& gate, ComponentTypeList<Ts...>)
{
    return (EffectColumnChanged<Ts>(world, gate) || ...);
}

// ---- Spherical (planet) modifier bake helpers -------------------------------------------
// A local terrain modifier applies to a planet by projecting each atlas texel's WORLD DIRECTION
// into a tangent plane at the modifier's position on the sphere: the same shape falloff + value
// (noise / sculpt payload) the planar bake uses, evaluated in tangent-plane metres. Because the
// contribution is a pure function of world direction, two texels straddling a cube edge sample
// the same direction and get the identical offset — seam-free by construction (the #488/#490
// cross-face discipline). The sphere sculpt atlas stores WORLD METRES (additive over the base
// relief), so — unlike the planar heightfield's normalized [0,1] samples — there is no
// /heightScale here.

// The footprint first (IsSphereSupportedFootprint): a spline or global shape, a
// paint zone and a color zone join the unsupported set (one-shot warning and
// an Inspector notice). Keep it in step with the gizmo's `sphereSupported`
// flags (TerrainModifierGizmo.cpp) and the inspector's SphereUnsupported note.
bool IsSphereSupportedModifier(const ResolvedModifier& mod)
{
    if (!IsSphereSupportedFootprint(mod))
        return false;
    if (mod.ModType != ResolvedModifier::Type::Volume)
        return true;
    // A volume bakes on a planet when at least one of its effects has a sphere
    // path. AppendSpherePlacements skips and warns about the other effects.
    return std::any_of(mod.Effects.begin(), mod.Effects.end(),
                       [](const ResolvedEffect& fx) { return HasSpherePath(fx.EffectKind, IsPooled(fx)); });
}

// World-metre footprint radius of a modifier's shape (+ falloff) — the spherical cap extent.
//
// Only meaningful for a modifier with a footprint. A global volume has none, and
// the number this returns for one (its authored rect extents) is meaningless —
// safe today because every caller is behind IsSphereSupportedModifier, which
// refuses a global. The one unguarded call records it into ModifierBakeSnapshot,
// whose readers are the sphere region diff, gated by the snapshot's own
// SphereSupported flag. Anything that starts reading this on the planar path
// must test ResolvedModifier::GlobalScope first.
float32 ModifierFootprintRadius(const ResolvedModifier& mod)
{
    const float32 base = mod.Shape == Components::TerrainModifierShape::Circle
                             ? mod.Radius
                             : std::max(mod.RectHalfX, mod.RectHalfZ);
    return base + std::max(mod.Falloff, 0.0f);
}

// What a sphere placement applies inside its region. A volume yields one
// placement per height effect and a sculpt zone one for its payload, so this is
// an effect kind rather than a modifier type.
enum class SpherePlacementKind : uint8 { Flatten, Noise, Stamp, SculptZone };

// A modifier resolved onto the sphere: its frame + shape + value params.
struct SphereModifierPlacement
{
    SpherePlacementKind Type;
    // In double: a 32-bit frame is off by up to 2^-25 R, 0.19 m at an Earth radius.
    PlanetModifierFrame Frame;
    float32 CosYaw = 1.0f, SinYaw = 0.0f;
    Components::TerrainModifierShape Shape = Components::TerrainModifierShape::Circle;
    float32 Radius = 0.0f, RectHalfX = 0.0f, RectHalfZ = 0.0f, Falloff = 0.0f;
    // Volume shape refinements. FalloffInward is the inner half of the shared
    // ShapeFalloffWeight ramp; defaults = the pre-volume behaviour.
    float32 FalloffInward = 0.0f, MasterWeight = 1.0f;
    float32 PlanetRadius = 0.0f, FootprintRadius = 0.0f;
    // noise: CyclesPerMeter scales the tangent-plane position in meters, as on a planar terrain
    float32 CyclesPerMeter = 0.0f, Amplitude = 0.0f, Lacunarity = 2.0f, Persistence = 0.5f;
    uint32 Octaves = 1u, Seed = 1u;
    // Zeroed = disarmed, so a placement that never fills it bakes plain noise.
    Erosion::ErosionParams Erosion{};
    // sculpt-zone payload (offsets in world metres, sampled in tangent-plane UV)
    ZoneTexelView SculptTexels;
    // flatten: the radial target in meters above PlanetRadius that the base relief is leveled toward.
    float32 TargetHeight = 0.0f;
    // stamp: R mask (world-metre displacement = HeightScale * mask) sampled in tangent-plane UV
    // over the (Radius|RectHalf)+Falloff extent, rotated by yaw + the stamp's own rotation.
    const float32* StampMask = nullptr;
    uint32 StampWidth = 0u, StampHeight = 0u;
    float32 StampHeightScale = 0.0f;
    float32 StampCosRot = 1.0f, StampSinRot = 0.0f, StampExtentX = 0.0f, StampExtentZ = 0.0f;
    Components::TerrainModifierBlend StampBlend = Components::TerrainModifierBlend::Add;
};

// The shape/frame half of a placement: everything that comes from the region
// rather than from what is being applied inside it. Frame.Valid stays false for a
// modifier at the planet centre, which has no direction.
SphereModifierPlacement MakeSphereFrame(const ResolvedModifier& mod, float32 planetRadius,
                                        const Mathematics::WorldPosition& planetCenter)
{
    SphereModifierPlacement p{};
    p.PlanetRadius = planetRadius;
    p.Frame = PlanetModifierFrame(mod.ExactPosition, planetCenter);
    if (!p.Frame.Valid)
        return p;
    const Math::SinAndCos yaw = Math::SinCos(mod.YawRadians);
    p.CosYaw = yaw.Cos;
    p.SinYaw = yaw.Sin;
    p.Shape = mod.Shape;
    p.Radius = mod.Radius;
    p.RectHalfX = mod.RectHalfX;
    p.RectHalfZ = mod.RectHalfZ;
    p.Falloff = mod.Falloff;
    p.FalloffInward = mod.FalloffInward;
    p.MasterWeight = mod.Weight;
    p.FootprintRadius = ModifierFootprintRadius(mod);
    return p;
}

void FillSphereNoise(SphereModifierPlacement& p, const ModifierNoiseParams& params)
{
    p.Type = SpherePlacementKind::Noise;
    p.CyclesPerMeter = params.CyclesPerMeter;
    p.Amplitude = params.Amplitude;
    p.Octaves = params.Octaves;
    p.Seed = params.Seed != 0 ? params.Seed : 12345u;
    p.Lacunarity = params.Lacunarity;
    p.Persistence = params.Persistence;
    p.Erosion = params.Erosion;
}

// Radial analogue of planar flatten's target. UseVolumeHeight levels to the entity's distance from
// the planet centre — drag it in / out to raise / lower the pad, exactly like the planar entity-Y
// drag — plus TargetHeight as a signed radial offset; otherwise TargetHeight is measured from the
// nominal planet surface. (Spline volumes never reach here: Shape::Spline has no sphere analogue,
// so the reference is always the entity's own distance.)
void FillSphereFlattenEffect(SphereModifierPlacement& p, const ModifierFlattenParams& params)
{
    p.Type = SpherePlacementKind::Flatten;
    // The height above the radius, found in double and rounded once: at an Earth radius a 32-bit distance moves in
    // 0.5 m steps.
    p.TargetHeight = params.UseVolumeHeight
                         ? static_cast<float32>(p.Frame.CenterDistance - static_cast<float64>(p.PlanetRadius) +
                                                static_cast<float64>(params.TargetHeight))
                         : params.TargetHeight;
}

void FillSphereStamp(SphereModifierPlacement& p, const ResolvedModifier& mod,
                     const ModifierStampParams& params)
{
    // Same tangent-plane 2D sample as SculptZone, but scaled by HeightScale, rotated by the
    // stamp's own rotation (on top of the entity yaw), and Add/Subtract-blended. A null mask is
    // the documented flat-white fallback (a flat raise / lower disc — no asset needed).
    p.Type = SpherePlacementKind::Stamp;
    p.StampMask = params.MaskTexels;
    p.StampWidth = params.MaskWidth;
    p.StampHeight = params.MaskHeight;
    p.StampHeightScale = params.HeightScale;
    p.StampBlend = params.Blend;
    const float32 rot = mod.YawRadians + params.Rotation * kDegToRad;
    const Math::SinAndCos inverseRot = Math::SinCos(-rot);
    p.StampCosRot = inverseRot.Cos; // inverse-rotate the tangent-plane sample, mirror of the planar path
    p.StampSinRot = inverseRot.Sin;
    const bool circle = mod.Shape == Components::TerrainModifierShape::Circle;
    p.StampExtentX = (circle ? mod.Radius : mod.RectHalfX) + mod.Falloff;
    p.StampExtentZ = (circle ? mod.Radius : mod.RectHalfZ) + mod.Falloff;
}

void FillSphereSculptZone(SphereModifierPlacement& p, const ZoneTexelView& texels)
{
    p.Type = SpherePlacementKind::SculptZone;
    p.SculptTexels = texels;
}

// Every sphere placement one modifier contributes: one for a sculpt zone,
// one per sphere-bakeable effect for a volume (in stack order — the sphere store
// accumulates additively, but flatten's lerp-to-target is order-sensitive).
// `outUnsupported` is set when the modifier carries anything the sphere path
// cannot bake, so the caller's one-shot warning still fires for a volume whose
// stack is only partly bakeable.
void AppendSpherePlacements(const ResolvedModifier& mod, float32 planetRadius,
                            const Mathematics::WorldPosition& planetCenter,
                            std::vector<SphereModifierPlacement>& out, bool& outUnsupported)
{
    const SphereModifierPlacement region = MakeSphereFrame(mod, planetRadius, planetCenter);
    if (!region.Frame.Valid)
        return;

    if (mod.ModType != ResolvedModifier::Type::Volume)
    {
        if (mod.ModType != ResolvedModifier::Type::SculptZone)
        {
            outUnsupported = true;
            return;
        }
        SphereModifierPlacement p = region;
        FillSphereSculptZone(p, mod.ZoneTexels);
        out.push_back(p);
        return;
    }

    for (const auto& fx : mod.Effects)
    {
        // A pool accumulates across its members over a bake REGION and applies
        // once; the sphere bakes cube-face rects of a sculpt layer and has no
        // such region to accumulate into. Refused here, where the placement
        // would otherwise be filled: SphereModifierPlacement carries no blend
        // for a flatten at all, so a pooled one would bake as a plain radial
        // level — the silent wrong answer rather than an honest refusal.
        if (IsPooled(fx))
        {
            outUnsupported = true;
            continue;
        }

        SphereModifierPlacement p = region;
        switch (fx.EffectKind)
        {
        case ResolvedEffect::Kind::Noise:   FillSphereNoise(p, fx.Noise); break;
        case ResolvedEffect::Kind::Flatten: FillSphereFlattenEffect(p, fx.Flatten); break;
        case ResolvedEffect::Kind::Stamp:   FillSphereStamp(p, mod, fx.Stamp); break;
        // Splat, claim, grass and constant height-offset effects have no sphere
        // path yet. Never publish an uninitialized placement for them.
        case ResolvedEffect::Kind::PaintLayer:
        case ResolvedEffect::Kind::Rules:
        case ResolvedEffect::Kind::GroundClaim:
        case ResolvedEffect::Kind::Grass:
        case ResolvedEffect::Kind::Color:
        case ResolvedEffect::Kind::Count:
        case ResolvedEffect::Kind::HeightOffset:
            outUnsupported = true;
            continue;
        }
        out.push_back(p);
    }
}

// Shape falloff weight [0,1] at tangent-plane local coords (l0,l1) metres. Shares
// ShapeFalloffWeight with ComputeWeight, so a rim reads the same on a planet as on
// a plane by construction.
float32 SphereShapeWeight(const SphereModifierPlacement& p, float32 l0, float32 l1)
{
    float32 distFromEdge;
    if (p.Shape == Components::TerrainModifierShape::Circle)
    {
        distFromEdge = p.Radius - std::sqrt(l0 * l0 + l1 * l1);
    }
    else // Rectangle: rotate into the modifier's local frame (R(-yaw)).
    {
        const float32 lx = std::abs(p.CosYaw * l0 + p.SinYaw * l1);
        const float32 lz = std::abs(-p.SinYaw * l0 + p.CosYaw * l1);
        distFromEdge = std::min(p.RectHalfX - lx, p.RectHalfZ - lz);
    }
    return ShapeFalloffWeight(distFromEdge, p.Falloff, p.FalloffInward) * p.MasterWeight;
}

// Height offset (metres) this modifier contributes at unit direction `direction` from the planet's center. reliefAtDir
// is the closed-form base relief (metres) at this direction — used only by Flatten to cancel the
// relief so the pad lands flat; 0 is fine for the other types.
//
// BLEND SUPPORT ON THE SPHERE. Each placement contributes independently and the caller SUMS the
// results, so there is no accumulated height for an operator to read: only modes expressible as
// a self-contained offset work here. That is Add and Subtract; Set already falls through to Add
// on the stamp branch for exactly this reason, and Min / Max / SmoothMin / SmoothMax — whose
// operand IS the height already there — fall through the same way. Supporting them means turning
// the summation in BakeSphereFootprints into an ordered fold over a running
// height, which is a change to the sphere bake's contract, not to this function.
float32 EvaluateSpherePlacement(const SphereModifierPlacement& p, const Mathematics::Vector3F64& direction,
                                float32 reliefAtDir)
{
    if (!p.Frame.Valid)
        return 0.0f;
    // Reject the far hemisphere: only directions near the frame's direction project meaningfully into the tangent plane.
    if (Mathematics::Vector3F64::Dot(direction, p.Frame.Direction) <= 0.0)
        return 0.0f;
    // The tangent meters in double, rounded once: a 32-bit R * dot is off by up to about 2^-24 R.
    const float32 l0 = static_cast<float32>(p.PlanetRadius * Mathematics::Vector3F64::Dot(direction, p.Frame.TangentX));
    const float32 l1 = static_cast<float32>(p.PlanetRadius * Mathematics::Vector3F64::Dot(direction, p.Frame.TangentZ));
    const float32 weight = SphereShapeWeight(p, l0, l1);
    if (weight <= 0.0f)
        return 0.0f;
    if (p.Type == SpherePlacementKind::Flatten)
    {
        // The offset that gives lerp(relief, TargetHeight, weight) above the radius, as the planar
        // lerp(h, target, weight). reliefAtDir is the closed form that the GPU displaces with, so the
        // pad is flat to CPU/GPU float parity.
        return (p.TargetHeight - reliefAtDir) * weight;
    }
    if (p.Type == SpherePlacementKind::Noise)
    {
        // Same erosion gate as the planar bake: strength 0 keeps the untouched
        // fBM call so the sphere stays byte-identical when the block is off.
        // The tangent meters are the point in the placement's own frame, with no anchor.
        const Noise::NoiseFramePoint2D tangentPoint{{0.0f, 0.0f}, {l0, l1}};
        const float32 noiseVal = p.Erosion.Strength > 0.0f
            ? Erosion::ErodedFBMNoise2D(tangentPoint, p.CyclesPerMeter, p.Amplitude, p.Octaves, p.Seed,
                                      p.Lacunarity, p.Persistence, p.Erosion)
            : Noise::FBMNoise2D(tangentPoint, p.CyclesPerMeter, p.Amplitude, p.Octaves, p.Seed, p.Lacunarity,
                         p.Persistence);
        return noiseVal * weight;
    }
    if (p.Type == SpherePlacementKind::Stamp)
    {
        // Tangent-plane bilinear sample (mirror of SculptZone), extent-normalized and inverse-
        // rotated by the stamp rotation; null mask = flat white (a uniform disc). HeightScale scales
        // the [0,1] mask to world metres. Only Add / Subtract are honoured on the sphere; every
        // mode needing a base-height read falls through to Add (see the header comment).
        float32 maskValue = 1.0f;
        if (p.StampMask != nullptr && p.StampWidth != 0u && p.StampHeight != 0u)
        {
            const float32 slx = p.StampCosRot * l0 - p.StampSinRot * l1;
            const float32 slz = p.StampSinRot * l0 + p.StampCosRot * l1;
            const float32 invX = p.StampExtentX > 0.0f ? 1.0f / p.StampExtentX : 0.0f;
            const float32 invZ = p.StampExtentZ > 0.0f ? 1.0f / p.StampExtentZ : 0.0f;
            maskValue = SampleMaskBilinear(p.StampMask, p.StampWidth, p.StampHeight,
                                           0.5f + 0.5f * slx * invX, 0.5f + 0.5f * slz * invZ);
        }
        const float32 disp = p.StampHeightScale * maskValue * weight;
        return p.StampBlend == Components::TerrainModifierBlend::Subtract ? -disp : disp;
    }
    // SculptZone: sample the R32F offset payload (world metres) in tangent-plane UV.
    if (!p.SculptTexels.IsLoaded())
        return 0.0f;
    const float32 lx = p.CosYaw * l0 + p.SinYaw * l1;
    const float32 lz = -p.SinYaw * l0 + p.CosYaw * l1;
    const float32 invX = p.RectHalfX > 0.0f ? 1.0f / p.RectHalfX : 0.0f;
    const float32 invZ = p.RectHalfZ > 0.0f ? 1.0f / p.RectHalfZ : 0.0f;
    const float32 offset = p.SculptTexels.SampleOffset(0.5f + 0.5f * lx * invX, 0.5f + 0.5f * lz * invZ);
    return offset * weight;
}

// A footprint on a planet: a modifier's unit direction from the planet's center, found in double and rounded once
// (zero for a modifier at the center), and its footprint radius in meters.
struct SphereFootprint
{
    Mathematics::Vector3 Direction;
    float32 Radius = 0.0f;
};

// The footprint of `radius` meters of a modifier at the exact position `position` on the planet centered at `planetCenter`.
SphereFootprint SphereFootprintOf(const Mathematics::WorldPosition& position,
                                  const Mathematics::WorldPosition& planetCenter, float32 radius)
{
    const PlanetModifierFrame frame(position, planetCenter);
    return {frame.Valid ? static_cast<Mathematics::Vector3>(frame.Direction) : Mathematics::Vector3{}, radius};
}

// Replaces the modifier layer's values over each footprint of `dirty` with the sum of the placements
// that write the same level (PlanetLayerCap), evaluated at each lattice point of that level. Each
// placement writes the level of its own footprint, so the layer holds the sum of every placement and a
// planet-scale modifier stays a few pages a side.
void BakeSphereFootprints(PageStreaming::HeightPageLayer& layer, float32 planetRadius,
                          const Components::TerrainPlanetRelief& relief, bool anyFlatten,
                          std::span<const SphereModifierPlacement> placements, std::span<const SphereFootprint> dirty,
                          std::vector<PageStreaming::PageFaceRect>& changed)
{
    std::vector<uint32> levels(placements.size());
    for (std::size_t i = 0; i < placements.size(); ++i)
    {
        const SphereModifierPlacement& p = placements[i];
        levels[i] = PlanetLayerCap(layer, static_cast<Mathematics::Vector3>(p.Frame.Direction),
                                   p.FootprintRadius / planetRadius)
                        .Level();
    }
    std::vector<Mathematics::Vector3> directions;
    std::vector<float32> values;
    for (const SphereFootprint& footprint : dirty)
    {
        const PlanetLayerCap cap(layer, footprint.Direction, footprint.Radius / planetRadius);
        for (uint8 face = 0; face < PageStreaming::kPageStoreMaxFaces; ++face)
        {
            const std::optional<PageStreaming::PageSampleRect>& rect = cap.Rect(face);
            if (!rect)
                continue;
            cap.Directions(face, directions);
            values.assign(directions.size(), 0.0f);
            for (std::size_t sample = 0; sample < directions.size(); ++sample)
            {
                const Mathematics::Vector3& d = directions[sample];
                const float32 reliefAtDir =
                    anyFlatten ? CBTTerrain::PlanetRelief(d.x, d.y, d.z, relief.Amplitude, relief.Frequency, relief.Octaves)
                               : 0.0f;
                const Mathematics::Vector3F64 sampleDirection(d);
                for (std::size_t i = 0; i < placements.size(); ++i)
                    if (levels[i] == cap.Level())
                        values[sample] += EvaluateSpherePlacement(placements[i], sampleDirection, reliefAtDir);
            }
            changed.push_back(PageStreaming::PageFaceRect{face, layer.ReplaceAtLevel(face, cap.Level(), *rect, values)});
        }
    }
}

// The most cells from the origin on one world axis. Inside int32 and exact as a float, so the cast is defined.
constexpr float32 kAppliedGroundCellLimit = static_cast<float32>(1 << 30);

// The applied-ground cell that holds `metres` on one world axis.
int32 AppliedGroundCellOf(float32 metres, float32 cellMetres)
{
    return static_cast<int32>(
        std::clamp(std::floor(metres / cellMetres), -kAppliedGroundCellLimit, kAppliedGroundCellLimit));
}

// True when `worldReach` meets every applied-ground cell in XZ.
bool MeetsEveryAppliedGroundCell(const Mathematics::AABB& worldReach, float32 cellMetres)
{
    const float32 low = -kAppliedGroundCellLimit * cellMetres;
    const float32 high = (kAppliedGroundCellLimit + 1.0f) * cellMetres;
    return worldReach.min.x <= low && worldReach.max.x >= high && worldReach.min.z <= low && worldReach.max.z >= high;
}

// True when the cells [firstX, lastX] x [firstZ, lastZ] meet `worldReach` in XZ.
bool AppliedGroundCellsMeetReach(int32 firstX, int32 lastX, int32 firstZ, int32 lastZ,
                                 const Mathematics::AABB& worldReach, float32 cellMetres)
{
    return static_cast<float32>(firstX) * cellMetres <= worldReach.max.x &&
           static_cast<float32>(lastX + 1) * cellMetres >= worldReach.min.x &&
           static_cast<float32>(firstZ) * cellMetres <= worldReach.max.z &&
           static_cast<float32>(lastZ + 1) * cellMetres >= worldReach.min.z;
}

// True when the cells [firstA, lastA] and [firstB, lastB] of one axis have a cell in common.
bool AppliedGroundCellRangesShareACell(int32 firstA, int32 lastA, int32 firstB, int32 lastB)
{
    return firstA <= lastB && firstB <= lastA;
}

uint64 AppliedGroundCellKey(int32 cellX, int32 cellZ)
{
    return (static_cast<uint64>(static_cast<uint32>(cellX)) << 32) | static_cast<uint32>(cellZ);
}

} // anonymous namespace

uint64 TerrainModifierSystem::GetAppliedGroundRevisionIn(const Mathematics::AABB& worldReach) const
{
    // Each bake that moves ground raises its cells, a span or the floor to m_AppliedGroundRevision: it is the maximum.
    if (MeetsEveryAppliedGroundCell(worldReach, kAppliedGroundCellMetres))
        return m_AppliedGroundRevision;
    uint64 revision = m_AppliedGroundFloor;
    for (const AppliedGroundSpan& span : m_AppliedGroundSpans)
    {
        if (span.Revision > revision &&
            AppliedGroundCellsMeetReach(span.FirstX, span.LastX, span.FirstZ, span.LastZ, worldReach,
                                        kAppliedGroundCellMetres))
            revision = span.Revision;
    }
    for (const auto& [key, cellRevision] : m_AppliedGroundCells)
    {
        const int32 cellX = static_cast<int32>(key >> 32);
        const int32 cellZ = static_cast<int32>(key & 0xFFFFFFFFull);
        if (cellRevision > revision &&
            AppliedGroundCellsMeetReach(cellX, cellX, cellZ, cellZ, worldReach, kAppliedGroundCellMetres))
            revision = cellRevision;
    }
    return revision;
}

namespace
{
// `value` rounded to 32 bits toward `toward`: never past `value` on the other side.
float32 RoundToward(float64 value, float32 toward)
{
    const float32 rounded = static_cast<float32>(value);
    const bool past = toward < 0.0f ? rounded > value : rounded < value;
    return past ? std::nextafter(rounded, toward) : rounded;
}

// The XZ box [minX, maxX] x [minZ, maxZ] in world meters, Y 0.
Mathematics::WorldBounds XZBox(float64 minX, float64 minZ, float64 maxX, float64 maxZ)
{
    return Mathematics::WorldBounds{{minX, 0.0, minZ}, {maxX, 0.0, maxZ}};
}

// `rect`, a world rect about the 32-bit position of `zone` (ZoneTexelsWorldRect), in world meters. Near the origin it
// is the rect itself. Far out it moves by the rounding of the zone's position and grows by two 32-bit steps for its
// own rounding.
Mathematics::WorldBounds ZoneRectBox(const ResolvedModifier& zone, const Mathematics::Rect& rect)
{
    if (zone.ExactPosition.FrameAnchor().X == 0.0 && zone.ExactPosition.FrameAnchor().Z == 0.0)
        return XZBox(rect.X, rect.Y, rect.Right(), rect.Bottom());
    constexpr float32 inf = std::numeric_limits<float32>::infinity();
    const float64 shiftX = zone.ExactPosition.X - zone.Position.x;
    const float64 shiftZ = zone.ExactPosition.Z - zone.Position.z;
    return XZBox(GrowByTwoSteps(rect.X, -inf) + shiftX, GrowByTwoSteps(rect.Y, -inf) + shiftZ,
                 GrowByTwoSteps(rect.Right(), inf) + shiftX, GrowByTwoSteps(rect.Bottom(), inf) + shiftZ);
}
} // namespace

TerrainModifierSystem::DirtyUnion TerrainModifierSystem::WorldDirtyUnion::InFrame(const TerrainBakeFrame& frame) const
{
    constexpr float32 inf = std::numeric_limits<float32>::infinity();
    DirtyUnion local;
    local.Any = Any;
    local.MinX = RoundToward(Box.Min.X - frame.Anchor().X, -inf);
    local.MinZ = RoundToward(Box.Min.Z - frame.Anchor().Z, -inf);
    local.MaxX = RoundToward(Box.Max.X - frame.Anchor().X, inf);
    local.MaxZ = RoundToward(Box.Max.Z - frame.Anchor().Z, inf);
    return local;
}

void TerrainModifierSystem::RaiseAppliedGround(bool fullBake, const DirtyUnion& heightDirty)
{
    if (fullBake)
    {
        m_AppliedGroundFloor = m_AppliedGroundRevision;
        m_AppliedGroundCells.Clear();
        m_AppliedGroundSpans.clear();
        return;
    }
    const int32 firstX = AppliedGroundCellOf(heightDirty.MinX, kAppliedGroundCellMetres);
    const int32 lastX = AppliedGroundCellOf(heightDirty.MaxX, kAppliedGroundCellMetres);
    const int32 firstZ = AppliedGroundCellOf(heightDirty.MinZ, kAppliedGroundCellMetres);
    const int32 lastZ = AppliedGroundCellOf(heightDirty.MaxZ, kAppliedGroundCellMetres);
    const int64 cells = (static_cast<int64>(lastX) - firstX + 1) * (static_cast<int64>(lastZ) - firstZ + 1);
    if (cells > kMaxAppliedGroundCellsPerBake)
    {
        AppliedGroundSpan merged{firstX, lastX, firstZ, lastZ, m_AppliedGroundRevision};
        // A kept span that has a cell in common with the new span joins it. The union can then meet a further span.
        for (size_t spanIndex = 0; spanIndex < m_AppliedGroundSpans.size();)
        {
            const AppliedGroundSpan& span = m_AppliedGroundSpans[spanIndex];
            if (!AppliedGroundCellRangesShareACell(span.FirstX, span.LastX, merged.FirstX, merged.LastX) ||
                !AppliedGroundCellRangesShareACell(span.FirstZ, span.LastZ, merged.FirstZ, merged.LastZ))
            {
                ++spanIndex;
                continue;
            }
            merged.FirstX = std::min(merged.FirstX, span.FirstX);
            merged.LastX = std::max(merged.LastX, span.LastX);
            merged.FirstZ = std::min(merged.FirstZ, span.FirstZ);
            merged.LastZ = std::max(merged.LastZ, span.LastZ);
            m_AppliedGroundSpans.erase(m_AppliedGroundSpans.begin() + static_cast<std::ptrdiff_t>(spanIndex));
            spanIndex = 0;
        }
        if (m_AppliedGroundSpans.size() == kMaxAppliedGroundSpans)
        {
            m_AppliedGroundFloor = std::max(m_AppliedGroundFloor, m_AppliedGroundSpans.front().Revision);
            m_AppliedGroundSpans.erase(m_AppliedGroundSpans.begin());
        }
        m_AppliedGroundSpans.push_back(merged);
        return;
    }
    for (int32 z = firstZ; z <= lastZ; ++z)
    {
        for (int32 x = firstX; x <= lastX; ++x)
            m_AppliedGroundCells.InsertOrAssign(AppliedGroundCellKey(x, z), m_AppliedGroundRevision);
    }
}

TerrainModifierSystem::ChangeGateResult TerrainModifierSystem::ConsumeChangeGate(ECS::World& world,
                                                                                 TerrainService& terrainService)
{
    // Consume the asset-evict force flag before any early-out so it can't
    // stick across a gating toggle. A hot-reloaded mask/heightmap changes no
    // ECS state, so no Changed<> scan or lifecycle event can see it.
    const bool forceFromAssetEvict = m_ForceGatherAfterAssetEvict;
    m_ForceGatherAfterAssetEvict = false;

    if (!ChangeGatingEnabled() || !ECS::ChangeFilter::Enabled())
        return ChangeGateResult::InputsChanged;

    // M14 gate contract: entry-sample before the scans, write back the SAME
    // sample after — never an end-of-run resample (a concurrent writer's
    // stamp could land between and be skipped permanently).
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const uint64 swapGeneration = world.GetLifecycleSwapGeneration();
    const uint64 resetGeneration = world.GetLifecycleResetGeneration();

    bool anyChanged = forceFromAssetEvict;

    // Structural fallbacks force one full run: the first gated run (gate
    // zero-init would see everything anyway, but the lifecycle baselines are
    // meaningless), a lifecycle window gap > 1 (events were promoted and
    // discarded unseen — the swap-generation guard), and World::Clear (wipes
    // both event windows without per-entity events).
    if (!m_ChangeGateValid)
        anyChanged = true;
    else if (swapGeneration - m_LastLifecycleSwapGeneration > 1
             || resetGeneration != m_LastLifecycleResetGeneration)
        anyChanged = true;

    // Added/Removed lifecycle events for every component the gather reads.
    if (!anyChanged)
    {
        anyChanged = AnyLifecycleChanged(world, ModifierRootComponents{})
                  || AnyLifecycleChanged(world, ModifierEffectComponents{});
    }

    // Changed<> scans over the modifier archetypes. These see component and
    // transform edits only: column versions are per (chunk, column), so a spline
    // control-point edit — which mutates SplineService data and stamps no ECS
    // column at all — is invisible here. The spline edit epoch below is its
    // signal.
    if (!anyChanged)
    {
        anyChanged = AnyRootChunksChanged(world, m_ChangeGate, ModifierRootComponents{})
                  || AnyEffectColumnsChanged(world, m_ChangeGate, ModifierEffectComponents{});
    }

    // Terrain-side signal: config, handle and position changes. The gather reads no terrain
    // state, so a change owes a bake from the last gather, not a gather.
    const uint64 terrainStateHash = ComputeTerrainStateHash(world, terrainService);
    const bool terrainStateChanged = terrainStateHash != m_LastSeenTerrainStateHash;
    m_LastSeenTerrainStateHash = terrainStateHash;

    // Zone-payload edit epoch: a brush stroke changes the service store and no ECS component, so the
    // Changed<>/lifecycle scans above can't see it. The store moves the epoch on every change. The
    // gather takes it again after it reads the store (see UpdateBakes).
    const uint64 zonePayloadEpoch = terrainService.GetZonePayloadEditEpoch();
    if (!m_HasZonePayloadEpochBaseline || zonePayloadEpoch != m_LastSeenZonePayloadEpoch)
        anyChanged = true;
    m_LastSeenZonePayloadEpoch = zonePayloadEpoch;
    m_HasZonePayloadEpochBaseline = true;

    // Spline edit epoch: dragging a control point rewrites SplineService data and
    // no ECS component, so — exactly like a zone brush stroke — nothing above can
    // see it. SplineService bumps the epoch when a spline cache is actually
    // rebuilt, and the schedule runs SplineExtraction before this system so the
    // bump is visible on the same frame as the edit. Any spline edit wakes the
    // gather; the modifier hash then decides whether a bake follows, so splines
    // no modifier references cost one gather, not a bake.
    const uint64 splineEpoch =
        SplineECS::SplineService::TryGet() ? SplineECS::SplineService::Get().GetEditEpoch() : 0;
    if (!m_HasSplineEpochBaseline || splineEpoch != m_LastSeenSplineEpoch)
        anyChanged = true;
    m_LastSeenSplineEpoch = splineEpoch;
    m_HasSplineEpochBaseline = true;

    // Entry-sample write-back either way: if nothing changed, no stamp exists
    // in (gate, entry]; if the gather runs, it reads everything fresh, and
    // stamps landing during the run compare greater next frame. Short-
    // circuited scans are consumed the same way — safe, because a hit means
    // the full gather runs this frame anyway.
    m_ChangeGate.LastRunVersion = entryVersion;
    m_ChangeGateValid = true;
    m_LastLifecycleSwapGeneration = swapGeneration;
    m_LastLifecycleResetGeneration = resetGeneration;

    if (anyChanged)
        return ChangeGateResult::InputsChanged;

    // A terrain-state change, a tile that streamed in without its modifiers and a terrain that
    // waits for its height page overlay (TiledTerrainData::AwaitsPageOverlay) are no input of
    // the gather, so the bake reads the last gather.
    if (terrainStateChanged || AnyTiledTileNeedsModifierBake(world, terrainService)
        || AnyTiledTerrainAwaitsPageOverlay(world, terrainService))
        return ChangeGateResult::BakeOwed;
    return ChangeGateResult::Quiet;
}

uint64 TerrainModifierSystem::HashModifierState(const ResolvedModifier& mod)
{
    uint64 hash = HashModifierGeometry(mod);
    // Fold the zone payload version so a brush stroke (same transform, mutated
    // payload) still trips the combined change hash and bakes. The geometry
    // hash deliberately omits it so the region diff can scope a stroke to its
    // payload sub-rect (design §3.2).
    if (ResolvedModifier::IsZone(mod.ModType))
        hash = HashCombine(hash, mod.DataVersion);
    return hash;
}

namespace
{

// The version of the surface page bake. Bump it with every change that can alter a stored surface page for
// the same inputs: it is in every surface store key, so a bump makes each surface store again once.
constexpr uint32 kSurfaceStoreVersion = 1u;

// Feeds every input of one modifier's bake to `sink`, in a fixed order: the one
// field list behind both the in-session change hash (HashModifierGeometry) and the
// portable bake key (ModifierBakeKeySink). The sink decides how the three inputs
// that live outside the modifier are folded: the resolved spline, a stamp's mask
// and a zone's payload (the change hash folds their versions, the key their
// content). Numeric fields go through Value, floats through Float (raw bits). The
// position is the exact one, in double bits: a move under a 32-bit step far from the
// origin still bakes, and the frame value follows from it and the frame's anchor.
template <typename Sink>
void VisitModifierInputs(const ResolvedModifier& mod, Sink& sink)
{
    sink.Value(static_cast<uint64>(mod.ModType));
    sink.Value(static_cast<uint64>(mod.Shape));
    sink.Value(std::bit_cast<uint64>(mod.ExactPosition.X));
    sink.Value(std::bit_cast<uint64>(mod.ExactPosition.Y));
    sink.Value(std::bit_cast<uint64>(mod.ExactPosition.Z));
    sink.Float(mod.YawRadians);
    sink.Float(mod.Radius);
    sink.Float(mod.Falloff);
    sink.Float(mod.Priority);
    sink.Float(mod.RectHalfX);
    sink.Float(mod.RectHalfZ);

    // Volume-only shape refinements. Folded for every type; a zone leaves them
    // at their constant defaults.
    sink.Float(mod.FalloffInward);
    sink.Float(mod.Weight);
    sink.Value(static_cast<uint64>(mod.SplineFillInterior ? 1u : 0u));
    // The spacing decides the station polyline a SplinePath volume's whole bake
    // — weight, reference height and bounds alike — is evaluated against, so an
    // edit to it changes the output and must re-bake.
    sink.Float(mod.StationSpacing);
    // Global scope resolves to the same TerrainModifierShape as Rectangle, so
    // without this a rectangle switched to Global (or back) would hash
    // identically and the change gate would never re-bake it.
    sink.Value(static_cast<uint64>(mod.GlobalScope ? 1u : 0u));

    // Spline-region state belongs to the SHAPE, not the modifier type: any
    // modifier whose Shape is Spline gets its footprint from the resolved spline,
    // so an edit to that spline has to move the hash.
    if (mod.ResolvedSpline)
    {
        sink.Spline(*mod.ResolvedSpline);
        // The copy takes the entity's whole basis: a turn about a level axis keeps the yaw and the arc length.
        for (int32 column = 0; column < 3; ++column)
            for (int32 row = 0; row < 3; ++row)
                sink.Float(mod.EntityBasis[column][row]);
    }
    // A closed area's reference surface also reads the roads at its openings, so
    // an edit to one of those roads changes the area's output. The key is a
    // content hash of every input the surface reads.
    if (mod.AreaSurface)
        sink.Value(mod.AreaSurface->GetInputKey());

    // A volume's output is its whole ordered effect stack: every parameter, and
    // the order itself (two effects swapping StackOrder changes the result).
    //
    // A kind whose parameters are not folded below hashes only as its kind and
    // stack order, so editing any of its fields reproduces the previous bake's
    // hash and the change gate never re-bakes — silently, which is the class the
    // GlobalScope fold above was added to close.
    //
    // The assert is on Kind::Count, NOT on the last real enumerator: appending a
    // kind leaves every existing enumerator's value untouched, so asserting one
    // of those would pass for precisely the change it is meant to catch. MSVC's
    // unhandled-enumerator warning (C4062) is off by default, so the switch's
    // missing `default:` is not a guard on its own either.
    static_assert(static_cast<int32>(ResolvedEffect::Kind::Count) == 9,
                  "ResolvedEffect::Kind gained a member. Fold its parameters into the switch "
                  "below (and into the GPU packer), or edits to it will not re-bake.");

    if (mod.ModType == ResolvedModifier::Type::Volume)
    {
        for (const auto& fx : mod.Effects)
        {
            sink.Value(static_cast<uint64>(fx.EffectKind));
            sink.Value(static_cast<uint64>(static_cast<uint32>(fx.StackOrder)));
            switch (fx.EffectKind)
            {
            case ResolvedEffect::Kind::Flatten:
                sink.Float(fx.Flatten.TargetHeight);
                sink.Value(static_cast<uint64>(fx.Flatten.UseVolumeHeight ? 1u : 0u));
                sink.Value(static_cast<uint64>(fx.Flatten.Blend));
                sink.Float(fx.Flatten.BlendSmoothing);
                // Renaming a group re-partitions which effects average together,
                // and the claim mask is read per effect in every blend mode, so
                // both change the bake even where nothing else about the effect
                // moved.
                sink.Value(fx.Flatten.PoolGroup);
                sink.Value(static_cast<uint64>(fx.Flatten.RespectClaims ? 1u : 0u));
                break;
            case ResolvedEffect::Kind::HeightOffset:
                sink.Float(fx.HeightOffset.Offset);
                sink.Value(static_cast<uint64>(fx.HeightOffset.Blend));
                sink.Float(fx.HeightOffset.BlendSmoothing);
                sink.Value(fx.HeightOffset.PoolGroup);
                sink.Value(static_cast<uint64>(fx.HeightOffset.RespectClaims ? 1u : 0u));
                break;
            case ResolvedEffect::Kind::Noise:
                sink.Float(fx.Noise.CyclesPerMeter);
                sink.Float(fx.Noise.Amplitude);
                sink.Value(static_cast<uint64>(fx.Noise.Octaves));
                sink.Value(static_cast<uint64>(fx.Noise.Seed));
                sink.Float(fx.Noise.Lacunarity);
                sink.Float(fx.Noise.Persistence);
                sink.Value(static_cast<uint64>(fx.Noise.Blend));
                sink.Float(fx.Noise.BlendSmoothing);
                sink.Float(fx.Noise.Erosion.Strength);
                sink.Value(static_cast<uint64>(fx.Noise.Erosion.Octaves));
                sink.Float(fx.Noise.Erosion.Frequency);
                sink.Float(fx.Noise.Erosion.Detail);
                sink.Float(fx.Noise.Erosion.GullyWeight);
                sink.Float(fx.Noise.Erosion.EdgeRounding);
                sink.Float(fx.Noise.Erosion.Fade);
                sink.Value(fx.Noise.PoolGroup);
                sink.Value(static_cast<uint64>(fx.Noise.RespectClaims ? 1u : 0u));
                break;
            case ResolvedEffect::Kind::Stamp:
                sink.Float(fx.Stamp.HeightScale);
                sink.Float(fx.Stamp.Rotation);
                sink.Value(static_cast<uint64>(fx.Stamp.Blend));
                sink.Float(fx.Stamp.BlendSmoothing);
                sink.StampMask(fx.Stamp);
                sink.Value(fx.Stamp.PoolGroup);
                sink.Value(static_cast<uint64>(fx.Stamp.RespectClaims ? 1u : 0u));
                break;
            case ResolvedEffect::Kind::PaintLayer:
                sink.Value(static_cast<uint64>(fx.PaintLayer.LayerIndex));
                sink.Float(fx.PaintLayer.Strength);
                sink.Value(static_cast<uint64>(fx.PaintLayer.Replace));
                sink.Value(static_cast<uint64>(fx.PaintLayer.RespectClaims ? 1u : 0u));
                break;
            case ResolvedEffect::Kind::GroundClaim:
                sink.Float(fx.GroundClaim.Strength);
                break;
            case ResolvedEffect::Kind::Grass:
                sink.Float(fx.Grass.HeightScale);
                sink.Float(fx.Grass.DensityScale);
                sink.Float(fx.Grass.GroundDarkeningScale);
                break;
            case ResolvedEffect::Kind::Color:
                sink.Float(fx.Color.Linear.r);
                sink.Float(fx.Color.Linear.g);
                sink.Float(fx.Color.Linear.b);
                sink.Float(fx.Color.Strength);
                break;
            case ResolvedEffect::Kind::Count:
                break; // Sentinel, not an authored effect.
            case ResolvedEffect::Kind::Rules:
                // Every authored field of every live row: dragging one band
                // handle must move this hash, or the edit bakes never.
                sink.Value(static_cast<uint64>(fx.Rules.RespectClaims ? 1u : 0u));
                sink.Value(static_cast<uint64>(fx.Rules.RuleCount));
                for (uint32 r = 0; r < fx.Rules.RuleCount; ++r)
                {
                    const Components::TerrainSurfaceRule& rule = fx.Rules.Rules[r];
                    sink.Value(static_cast<uint64>(rule.MaterialSlot));
                    sink.Float(rule.Strength);
                    sink.Value(static_cast<uint64>(rule.Replace));
                    sink.Value(static_cast<uint64>(rule.ConditionCount));
                    for (uint32 c = 0; c < rule.ConditionCount; ++c)
                    {
                        const Components::TerrainRuleCondition& cond = rule.Conditions[c];
                        sink.Value(static_cast<uint64>(cond.Kind));
                        sink.Value(static_cast<uint64>(cond.FalloffCurve));
                        sink.Float(cond.Min);
                        sink.Float(cond.Max);
                        sink.Float(cond.Feather);
                        // Only where they are read — which is also the only
                        // place they are serialized. Folding them for a slope
                        // band would rebake on an edit that cannot change a
                        // texel, and would move the hash across a save/load
                        // round trip that legitimately drops them.
                        if (cond.Kind == Components::TerrainRuleConditionKind::Noise)
                        {
                            sink.Float(cond.NoiseFrequency);
                            sink.Value(static_cast<uint64>(cond.NoiseSeed));
                        }
                    }
                }
                break;
            }
        }
        return;
    }

    switch (mod.ModType)
    {
    case ResolvedModifier::Type::Volume:
        break; // handled above
    case ResolvedModifier::Type::SculptZone:
        sink.Value(static_cast<uint64>(mod.SculptZone.Blend));
        break;
    case ResolvedModifier::Type::PaintZone:
        sink.Value(static_cast<uint64>(mod.PaintZone.LayerIndex));
        sink.Float(mod.PaintZone.Strength);
        break;
    case ResolvedModifier::Type::ColorZone:
        break;
    }
    sink.Value(static_cast<uint64>(mod.ZoneTexels.Width()));
    sink.Value(static_cast<uint64>(mod.ZoneTexels.Height()));
    sink.ZonePayload(mod);
}

// The in-session change hash's sink: HashCombine over the values, with the spline,
// the stamp mask and the zone payload folded as their per-process versions.
struct ModifierChangeHashSink
{
    uint64 Hash = 0;
    void Value(uint64 value) { Hash = HashCombine(Hash, value); }
    void Float(float32 value)
    {
        uint32 bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        Value(bits);
    }
    // Version tracks edits to the authored points; TotalArcLength the copy's length. The visitor folds the
    // entity's basis and position beside them.
    void Spline(const Spline::SplineData& spline)
    {
        Value(spline.Version);
        Float(spline.TotalArcLength);
    }
    void StampMask(const ModifierStampParams& stamp)
    {
        Value(stamp.MaskGuidHash);
        Value(stamp.MaskVersion);
    }
    // The zone payload version is folded by HashModifierState, not here: the region
    // diff tells a moved zone from a pure brush stroke by this hash.
    void ZonePayload(const ResolvedModifier&) {}
};

// The portable bake key's sink: the same values, with the spline, the stamp mask
// and the zone payload folded as their content, so every process baking the same
// scene computes the same key.
struct ModifierBakeKeySink
{
    TerrainBakeKeyBuilder& Key;
    void Value(uint64 value) { Key.Value(value); }
    void Float(float32 value) { Key.Float(value); }
    void Spline(const Spline::SplineData& spline)
    {
        // Twelve 4-byte fields including the explicit, always-zero _Pad0: the
        // points' bytes are their values, with no compiler padding to vary.
        static_assert(sizeof(Spline::SplineControlPoint) == 72);
        Key.Value(static_cast<uint32>(spline.Type));
        Key.Value(static_cast<uint32>(spline.Closed ? 1u : 0u));
        Key.Value(spline.ArcLengthSamples);
        Key.Value(static_cast<uint64>(spline.Points.size()));
        Key.Bytes(spline.Points.data(), spline.Points.size() * sizeof(Spline::SplineControlPoint));
    }
    void StampMask(const ModifierStampParams& stamp)
    {
        const bool hasMask = stamp.MaskTexels != nullptr;
        Key.Value(hasMask ? stamp.MaskWidth : 0u);
        Key.Value(hasMask ? stamp.MaskHeight : 0u);
        if (hasMask)
            Key.Bytes(stamp.MaskTexels,
                      static_cast<std::size_t>(stamp.MaskWidth) * stamp.MaskHeight * sizeof(float32));
    }
    void ZonePayload(const ResolvedModifier& mod)
    {
        if (mod.ModType != ResolvedModifier::Type::SculptZone && mod.ModType != ResolvedModifier::Type::PaintZone
            && mod.ModType != ResolvedModifier::Type::ColorZone)
            return;
        const ZoneTexelView& texels = mod.ZoneTexels;
        Key.Value(texels.Width());
        Key.Value(texels.Height());
        if (!texels.IsLoaded())
            return;
        // One hash a cell, kept by its chunk: a key after a dab hashes only the cells the dab wrote.
        Key.Value(texels.Table()->ContentHash());
    }
};

// True when an enabled region of the grass stack, weighted above zero, reaches the XZ rectangle
// [minX, maxX] x [minZ, maxZ] with a height or density scale other than one.
bool AnyGrassRegionReaches(std::span<const ResolvedModifier> modifiers, float32 minX, float32 minZ, float32 maxX,
                           float32 maxZ)
{
    for (const ResolvedModifier& mod : modifiers)
    {
        const bool reaches =
            mod.Enabled && mod.Weight > 0 && ModifierBoundsOverlap(mod, minX, minZ, maxX, maxZ);
        if (!reaches)
            continue;
        for (const ResolvedEffect& fx : mod.Effects)
            if (fx.Grass.HeightScale != 1.0f || fx.Grass.DensityScale != 1.0f)
                return true;
    }
    return false;
}

// Writes each record's bake order key from its Priority and its entity. Runs after the
// last Priority write of the gather.
void AssignBakeOrder(const ECS::World& world, std::span<ResolvedModifier> modifiers)
{
    for (ResolvedModifier& mod : modifiers)
        mod.Order = MakeTerrainBakeOrderKey(world, mod.Entity, mod.Priority);
}

bool RecordBakesBefore(const ResolvedModifier& a, const ResolvedModifier& b)
{
    return BakesBefore(a.Order, b.Order);
}

} // namespace

uint64 TerrainModifierSystem::HashModifierGeometry(const ResolvedModifier& mod)
{
    ModifierChangeHashSink sink;
    VisitModifierInputs(mod, sink);
    return sink.Hash;
}

uint64 TerrainModifierSystem::SurfaceStoreKey(const TiledTerrainData& tiled, PageStreaming::PageFieldKind plane,
                                              uint64 heightKey, float32 heightScale, float32 originY,
                                              const TerrainColorGroundWrite& write) const
{
    const ModifierStack& stack = *StackInFrameOf(tiled);
    const bool colorWritten = write.Enabled || !stack.ColorZones.empty();
    if ((plane == PageStreaming::PageFieldKind::GrassControl && stack.GrassModifiers.empty()) ||
        (plane == PageStreaming::PageFieldKind::Color && !colorWritten))
        return 0u;
    TerrainBakeKeyBuilder key;
    key.Value(PageStreaming::kPageStoreFormatVersion);
    key.Value(kSurfaceStoreVersion);
    key.Value(static_cast<uint32>(plane));
    key.Value(heightKey);
    key.Value(tiled.Config.TilesPerAxisX);
    key.Value(tiled.Config.TilesPerAxisZ);
    key.Value(tiled.Config.TileConfig.HeightmapWidth);
    key.Float(tiled.Config.TileWorldSize);
    key.Float(heightScale);
    key.Float(tiled.BakeFrame().CornerX());
    key.Float(originY);
    key.Float(tiled.BakeFrame().CornerZ());
    key.Value(std::bit_cast<uint64>(tiled.BakeFrame().Anchor().X));
    key.Value(std::bit_cast<uint64>(tiled.BakeFrame().Anchor().Z));
    // A tiled terrain is planar. Inside the near band its pages read the 32-bit corner, so the key keeps its value.
    if (PlanarBakeReadsExactCorner(tiled.BakeFrame(), tiled.Config.WorldSizeX, tiled.Config.WorldSizeZ))
    {
        key.Value(std::bit_cast<uint64>(tiled.BakeFrame().ExactCorner().X));
        key.Value(std::bit_cast<uint64>(tiled.BakeFrame().ExactCorner().Z));
    }
    key.Value(static_cast<uint32>(write.Enabled ? 1u : 0u));
    if (write.Enabled)
    {
        key.Float(write.Amount);
        for (const float32 channel : write.SoilLinear)
            key.Float(channel);
        key.Value(write.GrassLayer);
        key.Float(write.MaskThreshold);
    }
    ModifierBakeKeySink sink{key};
    // The Splat and Normal bakes read no grass region, so a grass edit keeps their keys.
    const bool readsGrass =
        plane == PageStreaming::PageFieldKind::GrassControl || plane == PageStreaming::PageFieldKind::Color;
    for (const std::vector<ResolvedModifier>* set : {&stack.AppliedModifiers, &stack.GrassModifiers, &stack.ColorZones})
    {
        if (set == &stack.GrassModifiers && !readsGrass)
            continue;
        key.Value(static_cast<uint64>(set->size()));
        for (const ResolvedModifier& mod : *set)
        {
            key.Value(static_cast<uint32>(mod.Enabled ? 1u : 0u));
            VisitModifierInputs(mod, sink);
        }
    }
    // Zero means no store.
    return key.Key() == 0u ? 1u : key.Key();
}

void TerrainModifierSystem::ClampRuleCountsToCaps(Components::TerrainSurfaceRulesEffect& block,
                                                 ECS::EntityHandle entity)
{
    bool overflowed = false;

    if (block.RuleCount > Components::kMaxTerrainSurfaceRules)
    {
        if (m_RuleCapOverflowWarned.Insert(entity))
            Logger::Log::Error(
                "Terrain.SurfaceRules entity {} declares {} rules; the cap is {}. The extra rows "
                "are NOT baked. Split the rule set across a second rules modifier.",
                entity.ToString(), block.RuleCount, Components::kMaxTerrainSurfaceRules);
        block.RuleCount = Components::kMaxTerrainSurfaceRules;
        overflowed = true;
    }

    for (uint32 i = 0; i < block.RuleCount; ++i)
    {
        if (block.Rules[i].ConditionCount <= Components::kMaxTerrainRuleConditions)
            continue;
        if (!overflowed && m_RuleCapOverflowWarned.Insert(entity))
            Logger::Log::Error(
                "Terrain.SurfaceRules entity {} rule {} declares {} conditions; the cap is {}. The "
                "extra conditions are NOT evaluated, so the rule covers MORE ground than authored.",
                entity.ToString(), i, block.Rules[i].ConditionCount, Components::kMaxTerrainRuleConditions);
        block.Rules[i].ConditionCount = static_cast<uint8>(Components::kMaxTerrainRuleConditions);
        overflowed = true;
    }

    // Warn once per entity while it stays broken, but forget it the moment the
    // counts are legal again: dedupe that never resets reports the SECOND
    // breakage as clean, and that is the bake the author is looking at.
    if (!overflowed)
        m_RuleCapOverflowWarned.Erase(entity);
}

// Reading a new component type here means adding it to the canonical lists in
// TerrainModifierComponents.h — ConsumeChangeGate wakes the gather from those, so a
// type read here but absent there is a bake input the change gate cannot see.
// Two exceptions signal by other means: Components::Terrain via the terrain
// state hash, and SplineComponent via the spline epoch.
void TerrainModifierSystem::GatherModifiers(ECS::World& world,
                                             TerrainService& terrainService)
{
    const uint64 stackGeneration = g_GatherCount.fetch_add(1, std::memory_order_relaxed) + 1;
    // The gather fills a stack that nothing else holds and publishes it at its end. A published stack is never written.
    const auto gathered = std::make_shared<ModifierStack>();
    std::vector<ResolvedModifier>& outModifiers = gathered->AppliedModifiers;
    m_UnresolvedZonePayloads.clear();

    auto* splineService = SplineECS::SplineService::TryGet();

    // A spline-shaped volume takes its region from the SplineComponent on the
    // same entity. Returns false when the volume has no region: an entity with
    // no SplineComponent at all is a scene-authoring error (warned once, by
    // entity, so it is a diagnosis rather than a silent zero); an entity whose
    // spline is switched off or merely not built yet is skipped quietly.
    auto resolveShape = [&](ResolvedModifier& mod,
                            const Components::SplineComponent* splineComp,
                            bool splineSwitchedOff,
                            const Components::WorldTransform& xf) -> bool
    {
        if (mod.Shape != Components::TerrainModifierShape::Spline)
            return true;
        if (splineSwitchedOff)
            return false;
        if (!splineComp)
        {
            if (m_SplineShapeUnresolvedWarned.Insert(mod.Entity))
            {
                Logger::Log::Warning(
                    "TerrainModifierSystem: entity {} has a modifier with Shape=Spline but no "
                    "Spline component to define the path — add a Spline component to the entity, "
                    "or pick a Circle/Rectangle shape. The modifier is ignored.",
                    mod.Entity.ToString());
            }
            return false;
        }
        if (!splineService)
            return false;
        mod.ResolvedSpline =
            AppendWorldSpline(gathered->TransformedSplines, *splineService, *splineComp, xf, Mathematics::WorldPosition{});
        return mod.ResolvedSpline != nullptr;
    };

    // Collect a volume entity's effect components into stack order. An entity
    // holds at most one component of each type, so the stack is a permutation of
    // this fixed set; StackOrder (which the inspector writes from the visual
    // order of the effect sections) is what orders it. stable_sort keeps the
    // declaration order below for effects that share a StackOrder, so an
    // untouched stack is deterministic rather than merely usually-consistent.
    auto GatherVolumeEffects = [this, &gathered](ECS::World& w, ECS::EntityHandle e,
                                      std::vector<ResolvedEffect>& out)
    {
        out.clear();
        // One slot per effect kind: reserved up front so `add`'s returned
        // reference survives the pushes that follow it. Folded from the canonical
        // list rather than restated, because a literal that fell behind it would
        // reallocate mid-gather and leave every earlier `add` holding a dangling
        // reference — silent corruption, not a compile error.
        out.reserve(kTerrainEffectTypeCount);
        auto add = [&out](ResolvedEffect::Kind kind, int32 stackOrder) -> ResolvedEffect& {
            ResolvedEffect fx{};
            fx.EffectKind = kind;
            fx.StackOrder = stackOrder;
            out.push_back(fx);
            return out.back();
        };

        if (const auto* c = w.GetComponent<Components::TerrainFlattenEffect>(e); c && c->Enabled)
        {
            auto& fx = add(ResolvedEffect::Kind::Flatten, c->StackOrder);
            fx.Flatten.TargetHeight = c->TargetHeight;
            fx.Flatten.UseVolumeHeight = c->UseVolumeHeight;
            fx.Flatten.Blend = c->Blend;
            fx.Flatten.BlendSmoothing = c->BlendSmoothing;
            // Union member: resolved for every flatten, not only the pooled ones,
            // so the storage never carries a neighbour's bytes.
            fx.Flatten.PoolGroup = ResolvePoolGroup(*c);
            fx.Flatten.RespectClaims = c->RespectClaims;
        }
        if (const auto* c = w.GetComponent<Components::TerrainHeightOffsetEffect>(e); c && c->Enabled)
        {
            auto& fx = add(ResolvedEffect::Kind::HeightOffset, c->StackOrder);
            fx.HeightOffset.Offset = c->Offset;
            fx.HeightOffset.Blend = c->Blend;
            fx.HeightOffset.BlendSmoothing = c->BlendSmoothing;
            // Union member: resolved for every effect, not only the pooled ones,
            // so the storage never carries a neighbour's bytes.
            fx.HeightOffset.PoolGroup = ResolvePoolGroup(*c);
            fx.HeightOffset.RespectClaims = c->RespectClaims;
        }
        // A Generated noise is the base relief (ResolveGeneratedNoiseRelief), never a stack entry.
        if (const auto* c = w.GetComponent<Components::TerrainNoiseEffect>(e); c && c->Enabled &&
            IsStackNoise(*c))
        {
            auto& fx = add(ResolvedEffect::Kind::Noise, c->StackOrder);
            // The one division every arm reads. A Feature Size below the minimum, or NaN, bakes at the minimum.
            const float32 minimum = Components::kMinNoiseFeatureSizeMeters;
            const float32 featureSize = c->FeatureSize >= minimum ? c->FeatureSize : minimum;
            fx.Noise.CyclesPerMeter = 1.0f / featureSize;
            fx.Noise.Amplitude = c->Amplitude;
            // Scene text is untrusted — the parser takes any uint32 and the
            // per-texel octave loops are unbounded. Clamp at this one point,
            // where authored values become bake params, so the change hash, the
            // GPU packing and the CPU bake all agree on the count actually run.
            fx.Noise.Octaves = std::min(c->Octaves, Components::kMaxNoiseOctaves);
            fx.Noise.Seed = c->Seed;
            fx.Noise.Lacunarity = c->Lacunarity;
            fx.Noise.Persistence = c->Persistence;
            fx.Noise.Blend = c->Blend;
            fx.Noise.BlendSmoothing = c->BlendSmoothing;
            fx.Noise.Erosion.Strength = c->ErosionStrength;
            fx.Noise.Erosion.Octaves = std::min(c->ErosionOctaves, Components::kMaxNoiseOctaves);
            fx.Noise.Erosion.Frequency = c->ErosionFrequency;
            fx.Noise.Erosion.Detail = c->ErosionDetail;
            fx.Noise.Erosion.GullyWeight = c->ErosionGullyWeight;
            fx.Noise.Erosion.EdgeRounding = c->ErosionEdgeRounding;
            fx.Noise.Erosion.Fade = c->ErosionFade;
            // Union member: resolved for every effect, not only the pooled ones,
            // so the storage never carries a neighbour's bytes.
            fx.Noise.PoolGroup = ResolvePoolGroup(*c);
            fx.Noise.RespectClaims = c->RespectClaims;
        }
        if (const auto* c = w.GetComponent<Components::TerrainStampEffect>(e); c && c->Enabled)
        {
            auto& fx = add(ResolvedEffect::Kind::Stamp, c->StackOrder);
            fx.Stamp.HeightScale = c->HeightScale;
            fx.Stamp.Rotation = c->Rotation;
            fx.Stamp.Blend = c->Blend;
            fx.Stamp.BlendSmoothing = c->BlendSmoothing;
            fx.Stamp.MaskTexels = nullptr;
            fx.Stamp.MaskWidth = 0;
            fx.Stamp.MaskHeight = 0;
            fx.Stamp.MaskGuidHash = 0;
            fx.Stamp.MaskVersion = 0;
            // Union member: resolved for every effect, not only the pooled ones,
            // so the storage never carries a neighbour's bytes.
            fx.Stamp.PoolGroup = ResolvePoolGroup(*c);
            fx.Stamp.RespectClaims = c->RespectClaims;

            const GUID maskGuid = c->StampAssetGuid.ToGuid();
            if (!maskGuid.IsNull())
            {
                // Synchronous decode at gather, cached by GUID and evicted on
                // hot-reload — masks are small and the gather is change-gated.
                const std::shared_ptr<const DecodedStampMask> mask = ResolveStampMask(maskGuid);
                fx.Stamp.MaskGuidHash = static_cast<uint64>(std::hash<GUID>{}(maskGuid));
                fx.Stamp.MaskVersion = mask->ContentVersion;
                if (!mask->LoadFailed)
                {
                    fx.Stamp.MaskTexels = mask->Texels.data();
                    gathered->StampMasks.push_back(mask);
                    fx.Stamp.MaskWidth = mask->Width;
                    fx.Stamp.MaskHeight = mask->Height;
                }
            }
        }
        if (const auto* c = w.GetComponent<Components::TerrainPaintLayerEffect>(e); c && c->Enabled)
        {
            auto& fx = add(ResolvedEffect::Kind::PaintLayer, c->StackOrder);
            fx.PaintLayer.LayerIndex = c->LayerIndex;
            fx.PaintLayer.Strength = c->Strength;
            fx.PaintLayer.Replace = c->Replace;
            fx.PaintLayer.RespectClaims = c->RespectClaims;
        }
        if (const auto* c = w.GetComponent<Components::TerrainSurfaceRulesEffect>(e); c && c->Enabled)
        {
            auto& fx = add(ResolvedEffect::Kind::Rules, c->StackOrder);
            // The authored block is copied into frame storage rather than
            // pointed at in place: the bake can run after the ECS column has
            // moved, and the copy is the same shape a resolved stamp mask has.
            //
            // Scene text and script are untrusted: the counts are plain integer
            // fields, so clamp them at this one point — where authored values
            // become bake params — and say so, rather than indexing off the end
            // of a fixed array. The loaders reject an over-cap count outright;
            // this is the backstop for every other route in.
            Components::TerrainSurfaceRulesEffect& block = gathered->ResolvedRuleBlocks.emplace_back(*c);
            ClampRuleCountsToCaps(block, e);
            fx.Rules.Rules = block.Rules;
            fx.Rules.RuleCount = block.RuleCount;
            fx.Rules.RespectClaims = block.RespectClaims;
        }
        if (const auto* c = w.GetComponent<Components::TerrainGroundClaimEffect>(e); c && c->Enabled)
        {
            auto& fx = add(ResolvedEffect::Kind::GroundClaim, c->StackOrder);
            fx.GroundClaim.Strength = c->Strength;
        }
        if (const auto* c = w.GetComponent<Components::TerrainGrassEffect>(e); c && c->Enabled)
        {
            auto& fx = add(ResolvedEffect::Kind::Grass, c->StackOrder);
            fx.Grass.HeightScale = Components::ClampTerrainGrassEffectScale(c->HeightScale);
            fx.Grass.DensityScale = Components::ClampTerrainGrassEffectScale(c->DensityScale);
            fx.Grass.GroundDarkeningScale = Components::ClampTerrainGrassEffectScale(c->GroundDarkeningScale);
        }
        if (const auto* c = w.GetComponent<Components::TerrainColorEffect>(e); c && c->Enabled)
        {
            auto& fx = add(ResolvedEffect::Kind::Color, c->StackOrder);
            fx.Color.Linear = ColorLinear(Components::ClampTerrainColorEffectValue(c->Color.r),
                                          Components::ClampTerrainColorEffectValue(c->Color.g),
                                          Components::ClampTerrainColorEffectValue(c->Color.b));
            fx.Color.Strength = Components::ClampTerrainColorEffectValue(c->Strength);
        }

        std::stable_sort(out.begin(), out.end(),
                         [](const ResolvedEffect& a, const ResolvedEffect& b) {
                             return a.StackOrder < b.StackOrder;
                         });
    };

    // ---- Modifier volumes (design §2a) ----
    // One entity owns the region; its effect components stack on top, in
    // StackOrder, and never see the shape. The volume resolves to a SINGLE
    // record so the bake evaluates the shape once per texel and runs the whole
    // stack against it — the spline SDF in particular is O(segments), and N
    // separate records would pay it N times.
    world.Query<ECS::Read<Components::TerrainModifierVolume>,
                ECS::Read<Components::WorldTransform>,
                ECS::Optional<Components::SplineComponent>,
                ECS::Optional<ECS::ComponentDisabled<Components::SplineComponent>>>()
        .Each([&](ECS::EntityHandle e, const Components::TerrainModifierVolume& vol,
                  const Components::WorldTransform& xf,
                  const Components::SplineComponent* splineComp,
                  const ECS::ComponentDisabled<Components::SplineComponent>* splineOff)
        {
            ResolvedModifier mod{};
            mod.Entity = e;
            mod.ModType = ResolvedModifier::Type::Volume;
            SetVolumeFootprint(mod, vol, xf);

            if (!resolveShape(mod, splineComp, splineOff != nullptr, xf))
                return;

            GatherVolumeEffects(world, e, mod.Effects);

            // A Stamp projects a mask over the volume's footprint, and a global
            // volume has none. Left in, it would sample the mask through the
            // volume's authored rect extents and — because the mask UV clamps to
            // [0,1] — extrude the mask's border texel across the entire world at
            // full weight, with none of the four fields that control it shown in
            // the inspector. Refused here rather than skipped per texel: the
            // gather is the single-threaded place that can warn (the bake's rows
            // run across job workers), the effect then never reaches the hot
            // path, and dropping it moves the geometry hash, so removing the
            // stamp re-bakes exactly as any other effect edit does.
            if (mod.GlobalScope)
            {
                const auto stamp = std::remove_if(
                    mod.Effects.begin(), mod.Effects.end(), [&mod](const ResolvedEffect& fx) {
                        return !VolumeKeepsEffect(fx.EffectKind, mod.GlobalScope);
                    });
                if (stamp != mod.Effects.end())
                {
                    mod.Effects.erase(stamp, mod.Effects.end());
                    if (m_GlobalStampRefusedWarned.Insert(e))
                        Logger::Log::Warning(
                            "TerrainModifierSystem: entity {} has a Stamp effect on a "
                            "Shape=Global volume. A stamp projects its mask over a footprint and "
                            "a global volume has none, so the stamp is ignored. Give the volume a "
                            "Circle or Rectangle shape, or use a Height Offset / Noise effect for "
                            "a world-wide change.",
                            e.ToString());
                }
            }

            // A region with no effects has nothing to bake (CollectTerrainModifierStack lists it as skipped).
            if (mod.Effects.empty())
                return;

            // A route's grade, resampled by arc length ONCE per gather, not per
            // texel and not per frame. This is the polyline's whole job: it
            // carries the per-station HEIGHT a pooled flatten grades toward. The
            // footprint is the analytic curve for every spline shape, so the
            // polyline is never the volume's ramp or its bounds.
            //
            // SplinePath only: a SplineArea grades toward the region it fills,
            // which has no single route running through it.
            //
            // ResolvedSpline is non-null for every Shape::Spline volume that
            // reaches here (resolveShape returns false otherwise); the deref is
            // guarded where it happens rather than argued.
            if (vol.Shape == Components::TerrainVolumeShape::SplinePath && mod.ResolvedSpline)
            {
                RoutePolyline& polyline = gathered->RoutePolylines.emplace_back();
                BuildRoutePolyline(*mod.ResolvedSpline, mod.StationSpacing, mod.Falloff, polyline);
                mod.Route = &polyline;
            }

            ComputeModifierBounds(mod);
            outModifiers.push_back(std::move(mod));
        });

    // ---- Zone modifiers (sculpt/paint payloads, design §3.2) ----
    // Zones are rectangular and transform-aware: the entity's XZ scale
    // multiplies the local extents, so moving/rotating/scaling the entity moves
    // the effect. Mapped onto a Rectangle-shaped ResolvedModifier so the shared
    // ComputeWeight / ComputeModifierBounds machinery applies unchanged; the
    // payload is sampled in zone-local UV during the apply.
    world.Query<ECS::Read<Components::TerrainSculptZone>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle e, const Components::TerrainSculptZone& comp,
                  const Components::WorldTransform& xf)
        {
            ResolvedModifier mod{};
            mod.Entity = e;
            mod.ModType = ResolvedModifier::Type::SculptZone;
            SetZoneFootprint(mod, xf, comp.ExtentX, comp.ExtentZ, comp.Falloff, comp.Priority);
            // Union member: set every field explicitly.
            mod.SculptZone.Blend = comp.Blend;

            const GUID guid = comp.PayloadRef.ToGuid();
            if (!guid.IsNull())
            {
                mod.PayloadGuid = guid;
                const TerrainZonePayload* payload = ResolveGatheredZonePayload(terrainService, guid);
                if (payload && payload->IsSculpt() && payload->Width() > 0 && payload->Height() > 0)
                {
                    mod.ZoneTexels = payload->TexelView();
                    mod.DataVersion = payload->DataVersion;
                }
            }
            ComputeModifierBounds(mod);
            outModifiers.push_back(mod);
        });

    world.Query<ECS::Read<Components::TerrainPaintZone>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle e, const Components::TerrainPaintZone& comp,
                  const Components::WorldTransform& xf)
        {
            ResolvedModifier mod{};
            mod.Entity = e;
            mod.ModType = ResolvedModifier::Type::PaintZone;
            SetZoneFootprint(mod, xf, comp.ExtentX, comp.ExtentZ, comp.Falloff, comp.Priority);
            mod.PaintZone.LayerIndex = comp.LayerIndex;
            mod.PaintZone.Strength = comp.Strength;

            const GUID guid = comp.PayloadRef.ToGuid();
            if (!guid.IsNull())
            {
                mod.PayloadGuid = guid;
                const TerrainZonePayload* payload = ResolveGatheredZonePayload(terrainService, guid);
                if (payload && payload->Format() == ZonePayloadFormat::PaintMaskR8 && payload->Width() > 0
                    && payload->Height() > 0)
                {
                    mod.ZoneTexels = payload->TexelView();
                    mod.DataVersion = payload->DataVersion;
                }
            }
            ComputeModifierBounds(mod);
            outModifiers.push_back(mod);
        });

    world.Query<ECS::Read<Components::TerrainColorZone>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle e, const Components::TerrainColorZone& comp,
                  const Components::WorldTransform& xf)
        {
            ResolvedModifier mod{};
            mod.Entity = e;
            mod.ModType = ResolvedModifier::Type::ColorZone;
            SetZoneFootprint(mod, xf, comp.ExtentX, comp.ExtentZ, comp.Falloff, comp.Priority);

            const GUID guid = comp.PayloadRef.ToGuid();
            if (!guid.IsNull())
            {
                mod.PayloadGuid = guid;
                const TerrainZonePayload* payload = ResolveGatheredZonePayload(terrainService, guid);
                if (payload && payload->Format() == ZonePayloadFormat::ColorRGBA32F && payload->Width() > 0
                    && payload->Height() > 0)
                {
                    mod.ZoneTexels = payload->TexelView();
                    mod.DataVersion = payload->DataVersion;
                }
            }
            ComputeModifierBounds(mod);
            gathered->ColorZones.push_back(mod);
        });
    // The bake order (BakesBefore) is the same in every bake and every process that
    // loads the same scene. Stable: two records of one entity (a volume and a zone)
    // keep the fixed query sequence above.
    AssignBakeOrder(world, outModifiers);
    AssignBakeOrder(world, gathered->ColorZones);
    std::stable_sort(outModifiers.begin(), outModifiers.end(), RecordBakesBefore);

    // Every volume's bounds and route exist now, so each closed area can read the
    // roads at its openings.
    m_AreaSurfaces.Resolve(world, outModifiers, ModifierParallelBakeEnabled() ? m_JobPool : nullptr);

    // One gather owns the shapes and ordering, but grass has its own derived
    // field and invalidation. Removing it before the ground hash and bake keeps
    // grass edits on mixed volumes, value or presence, from re-cooking ground.
    for (auto& mod : outModifiers)
    {
        if (mod.ModType != ResolvedModifier::Type::Volume
            || std::none_of(mod.Effects.begin(), mod.Effects.end(), [](const auto& fx) {
                return fx.EffectKind == ResolvedEffect::Kind::Grass;
            })) continue;
        auto grass = mod;
        std::erase_if(grass.Effects, [](const ResolvedEffect& fx) {
            return fx.EffectKind != ResolvedEffect::Kind::Grass;
        });
        if (!grass.Effects.empty()) gathered->GrassModifiers.push_back(std::move(grass));
        std::erase_if(mod.Effects, [](const ResolvedEffect& fx) {
            return fx.EffectKind == ResolvedEffect::Kind::Grass;
        });
    }
    // A Color effect writes the colour map only, so it leaves the ground stack the same way and
    // joins the colour zones: the volume, carrying its Color effect alone, is one more writer.
    for (auto& mod : outModifiers)
    {
        if (mod.ModType != ResolvedModifier::Type::Volume) continue;
        const auto color = std::find_if(mod.Effects.begin(), mod.Effects.end(), [](const ResolvedEffect& fx) {
            return fx.EffectKind == ResolvedEffect::Kind::Color;
        });
        if (color == mod.Effects.end()) continue;
        ResolvedModifier writer = mod;
        writer.Effects = {*color};
        gathered->ColorZones.push_back(std::move(writer));
        mod.Effects.erase(color);
    }
    std::stable_sort(gathered->ColorZones.begin(), gathered->ColorZones.end(), RecordBakesBefore);
    for (const ResolvedModifier& zone : gathered->ColorZones)
        gathered->ColorZonesStamp =
            HashCombine(HashCombine(gathered->ColorZonesStamp, zone.Entity.Bits()), HashModifierState(zone));
    std::erase_if(outModifiers, [](const ResolvedModifier& mod) {
        return mod.ModType == ResolvedModifier::Type::Volume && mod.Effects.empty();
    });

    WarnOnClaimsThatCannotMask(outModifiers);
    WarnOnClaimedGroundWithNoPaint(outModifiers);
    m_StackFrames->MakeOwnFrames(*gathered, world, ModifierParallelBakeEnabled() ? m_JobPool : nullptr);
    // A gather that changes no entry (a spline scene gathers each frame) keeps the stacks of the far frames.
    uint64 contentStamp = gathered->ColorZonesStamp;
    for (const std::vector<ResolvedModifier>* list : {&outModifiers, &gathered->GrassModifiers})
        for (const ResolvedModifier& mod : *list)
            contentStamp = HashCombine(HashCombine(contentStamp, mod.Entity.Bits()), HashModifierState(mod));
    m_Stack = gathered;
    m_StackGeneration = stackGeneration;
    m_StackFrames->Reset(m_Stack, contentStamp);
    EnsureTerrainFrameStacks(world);
}

const TerrainZonePayload* TerrainModifierSystem::ResolveGatheredZonePayload(TerrainService& terrainService,
                                                                           const GUID& guid)
{
    const TerrainZonePayload* payload = terrainService.ResolveZonePayload(guid);
    if (!payload && std::find(m_UnresolvedZonePayloads.begin(), m_UnresolvedZonePayloads.end(), guid)
                        == m_UnresolvedZonePayloads.end())
        m_UnresolvedZonePayloads.push_back(guid);
    return payload;
}

bool TerrainModifierSystem::GrassStackMatches(const std::vector<GrassBakeSnapshot>& snapshot) const
{
    if (m_Stack->GrassModifiers.size() != snapshot.size()) return false;
    for (size_t i = 0; i < m_Stack->GrassModifiers.size(); ++i)
        if (m_Stack->GrassModifiers[i].Entity != snapshot[i].Entity || HashModifierState(m_Stack->GrassModifiers[i]) != snapshot[i].Hash)
            return false;
    return true;
}

void TerrainModifierSystem::BakeGrassFields(ECS::World& world, TerrainService& service)
{
    // A compose of another stack or terrain set than this gather's is out of date: its result is dropped. Either
    // way one request follows, which also reaches a field that appeared meanwhile (a tile streamed in).
    const uint64 terrainHash = ComputeTerrainStateHash(world, service);
    if (terrainHash != m_RequestedGrassBaseline.TerrainHash || !GrassStackMatches(m_RequestedGrassBaseline.Snapshot))
        m_GrassCompose.Abort(GrassComposeKey::EveryTerrain);
    m_GrassGatherTerrainHash = terrainHash;
    RequestGrassCompose(world, service);
    m_GrassGatherTerrainHash.reset();
}

void TerrainModifierSystem::RequestGrassCompose(ECS::World& world, TerrainService& service)
{
    if (!m_JobPool)
    {
        StartGrassCompose(world, service);
        return;
    }
    // The request builds its inputs when it starts: now, or in the first update after the running compose ends.
    m_GrassCompose.Request(*m_JobPool, GrassComposeKey::EveryTerrain,
                           [this, &world] { return StartGrassCompose(world, TerrainService::Get()); });
}

TerrainModifierSystem::GrassComposeJobs::Job TerrainModifierSystem::StartGrassCompose(ECS::World& world,
                                                                                    TerrainService& service)
{
    const uint64 terrainHash =
        m_GrassGatherTerrainHash ? *m_GrassGatherTerrainHash : ComputeTerrainStateHash(world, service);
    // Re-entering/created terrain must reconcile even an empty current stack:
    // a disabled owner may still hold pixels from a region removed meanwhile.
    if (m_Stack->GrassModifiers.empty() && m_LastGrassSnapshot.empty()
        && m_HasGrassBaseline && terrainHash == m_LastGrassTerrainHash) return {};
    GE_CPU_PROFILE_SCOPE("Terrain.GrassCompose.Request");
    // Spline scenes can gather every frame. Compare the stable ordered stack
    // once before allocating a diff or searching for changed/removed owners.
    // Continue through fields below: streaming may replace/introduce tile data
    // without changing either the authored terrain or modifier stack.
    // The diff is against the APPLIED stack, so a request whose result was dropped is covered by the
    // next one.
    const bool unchanged = m_HasGrassBaseline && GrassStackMatches(m_LastGrassSnapshot);
    std::vector<GrassBakeSnapshot> next;
    uint64 hash = m_LastGrassHash;
    WorldDirtyUnion dirty;
    bool full = !m_HasGrassBaseline || terrainHash != m_LastGrassTerrainHash;
    if (!unchanged)
    {
        hash = 0;
        next.reserve(m_Stack->GrassModifiers.size());
        for (const auto& mod : m_Stack->GrassModifiers)
        {
            const uint64 value = HashModifierState(mod);
            hash = HashCombine(hash, value);
            next.push_back({mod.Entity, value, ExactModifierBox(mod)});
            const auto old = std::find_if(m_LastGrassSnapshot.begin(), m_LastGrassSnapshot.end(),
                                         [&](const auto& entry) { return entry.Entity == mod.Entity; });
            if (old == m_LastGrassSnapshot.end() || old->Hash != value)
            {
                dirty.Add(next.back().Box);
                if (old != m_LastGrassSnapshot.end()) dirty.Add(old->Box);
            }
        }
        for (const auto& old : m_LastGrassSnapshot)
            if (std::none_of(next.begin(), next.end(), [&](const auto& entry) { return entry.Entity == old.Entity; }))
                dirty.Add(old.Box);
        std::vector<ECS::EntityHandle> oldOrder, newOrder;
        for (const auto& old : m_LastGrassSnapshot)
            if (std::any_of(next.begin(), next.end(), [&](const auto& entry) { return entry.Entity == old.Entity; }))
                oldOrder.push_back(old.Entity);
        for (const auto& current : next)
            if (std::any_of(m_LastGrassSnapshot.begin(), m_LastGrassSnapshot.end(),
                           [&](const auto& entry) { return entry.Entity == current.Entity; }))
                newOrder.push_back(current.Entity);
        // An unrelated archetype removal can swap equal-priority survivors. Its
        // removed footprint does not describe the changed overlap elsewhere.
        full = full || oldOrder != newOrder;
    }
    const auto requestStart = std::chrono::steady_clock::now();
    auto request = std::make_shared<TerrainGrassComposeRequest>();
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>()
        .Each([&](const Components::Terrain& terrain, const Components::WorldTransform& xf)
        {
            // TerrainGrass is planar-only; this effect cannot enable planet grass.
            if (terrain.Domain != Components::TerrainDomain::Planar) return;
            if (terrain.TiledTerrainHandle != 0 || terrain.TiledTerrainGeneration != 0)
            {
                const TiledTerrainHandle tiledHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
                auto* tiled = service.GetTiledTerrainData(tiledHandle);
                if (!tiled) return;
                // The fields compose in the terrain's bake frame, from the stack in that frame.
                const DirtyUnion frameDirty = dirty.InFrame(tiled->BakeFrame());
                if (full || frameDirty.Any)
                    PublishGrassSurfaceChanged(*tiled, full, frameDirty);
                const float32 ox = tiled->BakeFrame().CornerX();
                const float32 oz = tiled->BakeFrame().CornerZ();
                // The renderer covers whole tiles, including a partial authored
                // edge tile. Its UVs use that extent, not the requested size.
                const auto extent = ComputeTiledRenderExtent(tiled->Config);
                const float32 sizeX = extent.WorldSizeX, sizeZ = extent.WorldSizeZ;
                TerrainGrassComposeTarget target;
                target.Tiled = tiledHandle;
                target.Stack = StackInFrameOf(*tiled);
                target.RegionsActive = AnyGrassRegionReaches(target.Stack->GrassModifiers, ox, oz, ox + sizeX, oz + sizeZ);
                const Mathematics::WorldPosition& exactCorner = tiled->BakeFrame().ExactCorner();
                if (extent.UnifiedWidth <= kMaxUnifiedTiledResolution && extent.UnifiedHeight <= kMaxUnifiedTiledResolution)
                {
                    // This route already owns full-size unified terrain textures.
                    // Compose controls on the same global lattice, independently of
                    // which height tiles have streamed in.
                    target.Owner = TerrainGrassFieldOwner::TiledUnified;
                    AddGrassComposeTarget(*request, target, tiled->GrassUnifiedField, extent.UnifiedWidth,
                                          extent.UnifiedHeight, sizeX, sizeZ, ox, oz, exactCorner, full, frameDirty);
                    return;
                }
                // Evaluate on the terrain's global lattice, including tiles that have
                // never streamed. Residency cannot erase a suppression region.
                target.Owner = TerrainGrassFieldOwner::TiledCoarse;
                AddGrassComposeTarget(*request, target, tiled->GrassCoarseField, kAtlasCoarseFieldDim,
                                      kAtlasCoarseFieldDim, sizeX, sizeZ, ox, oz, exactCorner, full, frameDirty);
                target.Owner = TerrainGrassFieldOwner::TiledTile;
                for (auto& [coord, tile] : tiled->Tiles)
                {
                    if (!tile || tile->LodState == TileLodState::Empty) continue;
                    const float32 size = tiled->Config.TileWorldSize;
                    target.Tile = coord;
                    AddGrassComposeTarget(*request, target, tile->GrassField, tiled->Config.TileConfig.HeightmapWidth,
                                          tiled->Config.TileConfig.HeightmapHeight, size, size,
                                          TileWorldOrigin(ox, coord.X, size), TileWorldOrigin(oz, coord.Z, size),
                                          ExactTileCorner(exactCorner, size, coord), full,
                                          frameDirty);
                }
            }
            else if (auto* data = service.GetTerrainData({terrain.TerrainDataHandle, terrain.TerrainDataGeneration}))
            {
                const TerrainBakeFrame frame(xf.GetPosition(), terrain.SizeX, terrain.SizeZ);
                TerrainGrassComposeTarget target;
                target.Owner = TerrainGrassFieldOwner::Single;
                target.Terrain = {terrain.TerrainDataHandle, terrain.TerrainDataGeneration};
                target.Stack = m_StackFrames->Find(frame.Anchor());
                AddGrassComposeTarget(*request, target, data->GrassField, data->Heightfield.GetWidth(),
                                      data->Heightfield.GetHeight(), data->Config.WorldSizeX, data->Config.WorldSizeZ,
                                      frame.CornerX(), frame.CornerZ(), frame.ExactCorner(), full,
                                      dirty.InFrame(frame));
            }
        });
    m_RequestedGrassBaseline.Snapshot = unchanged ? m_LastGrassSnapshot : std::move(next);
    m_RequestedGrassBaseline.Hash = hash;
    m_RequestedGrassBaseline.TerrainHash = terrainHash;
    const bool composes = std::any_of(request->Targets.begin(), request->Targets.end(),
                                      [](const TerrainGrassComposeTarget& target) { return target.Compose; });
    m_GrassComposeRequestedAt = requestStart;
    // The compose's row bands go to the pool like the ground bake's (RunRowBands), under the same switch.
    JobSystem::WorkStealingThreadPool* const composeJobs = ModifierParallelBakeEnabled() ? m_JobPool : nullptr;
    // An empty stack composes nothing but a clear (O(1)), so it stays in place: a terrain with no
    // grass regions never waits for a job before its grass draws.
    if (composes && m_JobPool && !m_Stack->GrassModifiers.empty())
    {
        if (BakeTimingEnabled())
            Logger::Log::Info("Terrain.BakeTiming grass request ms={} targets={}",
                              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                        requestStart).count(),
                              request->Targets.size());
        m_FirstGrassFieldsInJob = static_cast<uint32>(
            std::count_if(request->Targets.begin(), request->Targets.end(), [](const TerrainGrassComposeTarget& target) {
                return target.Compose && !target.SourceInitialized;
            }));
        // Off the frame: the job owns its request, and the result swaps in at the start of the first
        // update after it finishes (TakeFinished in Update).
        return [request, composeJobs](const std::atomic<bool>& abort) {
            ComposeTerrainGrassRequest(*request, composeJobs, abort);
            return request;
        };
    }
    // No pool (headless), an empty stack or nothing to compose: in place, this update, from the
    // gather's stack.
    const std::atomic<bool> notAborted{false};
    ComposeTerrainGrassRequest(*request, composeJobs, notAborted);
    ApplyGrassCompose(service, *request);
    return {};
}

void TerrainModifierSystem::AddGrassComposeTarget(TerrainGrassComposeRequest& request, TerrainGrassComposeTarget target,
                                                  const TerrainGrassField& field, uint32 w, uint32 h, float32 sizeX,
                                                  float32 sizeZ, float32 originX, float32 originZ,
                                                  const Mathematics::WorldPosition& exactOrigin, bool full,
                                                  const DirtyUnion& dirty) const
{
    if (w < 2 || h < 2 || sizeX <= 0 || sizeZ <= 0) return;
    target.SourceVersion = field.Version;
    target.SourceInitialized = field.Initialized;
    target.Width = w; target.Height = h;
    target.SizeX = sizeX; target.SizeZ = sizeZ; target.OriginX = originX; target.OriginZ = originZ;
    target.Entire = full || !field.Initialized || field.Width != w || field.Height != h
                    || field.AppliedHash != m_LastGrassHash;
    target.Compose = target.Entire || (dirty.Any && dirty.MaxX >= originX && dirty.MinX <= originX + sizeX
                                       && dirty.MaxZ >= originZ && dirty.MinZ <= originZ + sizeZ);
    if (target.Compose && !target.Entire)
    {
        // The dirty bounds' samples, one more on each side, inside the field.
        target.MinX = std::max(0, AxisSample(dirty.MinX, originX, sizeX, w, false) - 1);
        target.MinZ = std::max(0, AxisSample(dirty.MinZ, originZ, sizeZ, h, false) - 1);
        target.MaxX = std::min(static_cast<int32>(w - 1), AxisSample(dirty.MaxX, originX, sizeX, w, true) + 1);
        target.MaxZ = std::min(static_cast<int32>(h - 1), AxisSample(dirty.MaxZ, originZ, sizeZ, h, true) + 1);
    }
    if (target.Compose)
    {
        // The job composes a copy; the live field keeps drawing until the result swaps in.
        target.Field = field;
        target.Field.Dirty = false;
        FillExactGridAxes(originX, originZ, sizeX, sizeZ, exactOrigin, w, h, target.ExactX, target.ExactZ);
    }
    request.Targets.push_back(std::move(target));
}

void TerrainModifierSystem::WaitForGrassComposeForTests()
{
    m_GrassCompose.WaitForRunningJobsForTests();
}

bool TerrainModifierSystem::ApplyGrassCompose(TerrainService& service, TerrainGrassComposeRequest& request)
{
    GE_CPU_PROFILE_SCOPE("Terrain.GrassCompose.Apply");
    bool composed = false;
    bool current = true;
    for (TerrainGrassComposeTarget& target : request.Targets)
    {
        TerrainGrassField* live = FindTerrainGrassField(service, target);
        if (!live) continue; // its terrain or tile is gone
        if (live->Version != target.SourceVersion || live->Initialized != target.SourceInitialized)
        {
            // Replaced meanwhile, for example a tile that streamed out and back in. Nothing aborts that compose:
            // tile residency is not in the terrain state hash. The request that follows composes it whole.
            current = false;
            continue;
        }
        // The terrain's flag describes the fields it shows, so it changes with them.
        if (target.Owner == TerrainGrassFieldOwner::TiledUnified || target.Owner == TerrainGrassFieldOwner::TiledCoarse)
            service.GetTiledTerrainData(target.Tiled)->GrassRegionsActive = target.RegionsActive;
        if (target.Compose)
        {
            const uint64 versionBefore = live->Version;
            ApplyTerrainGrassComposeTarget(target, *live);
            composed = true;
            if (BakeTimingEnabled())
                Logger::Log::Info("Terrain.BakeTiming grass ms={} samples={}x{} entire={} modifiers={} changed={}",
                                  target.ComposeTime.count(), target.Width, target.Height, target.Entire ? 1 : 0,
                                  m_RequestedGrassBaseline.Snapshot.size(), live->Version != versionBefore ? 1 : 0);
        }
        live->AppliedHash = m_RequestedGrassBaseline.Hash;
    }
    m_LastGrassSnapshot = std::move(m_RequestedGrassBaseline.Snapshot);
    m_LastGrassHash = m_RequestedGrassBaseline.Hash;
    m_LastGrassTerrainHash = m_RequestedGrassBaseline.TerrainHash;
    m_HasGrassBaseline = true;
    if (composed && BakeTimingEnabled())
        Logger::Log::Info("Terrain.BakeTiming grass applied request-to-apply ms={}",
                          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                    m_GrassComposeRequestedAt).count());
    return current;
}

// A claim-respecting effect reads the claim buffer at the slot it APPLIES in —
// its own, the slot it accumulates in when pooled — so a claim holds ground
// against it only if the claim's own slot comes FIRST. Position in this sorted
// list is the rule exactly — including ties, which the stable sort resolves by
// gather order, the same order the bake loop walks — so the test is "is the
// claim at a later index than this effect", not a priority comparison.
//
// Per EFFECT, not per pool and not per volume: the mask is applied to each
// effect's own weight, so one effect's ordering says nothing about another's,
// and the entity worth naming is the one that ends up unmasked.
//
// Warned here rather than at the bake: the gather is single-threaded and is the
// one place that can name the entity, and a claim that masks nothing is an
// authoring mistake the scene cannot fix for itself.
void TerrainModifierSystem::WarnOnClaimsThatCannotMask(
    const std::vector<ResolvedModifier>& modifiers)
{
    for (std::size_t i = 0; i < modifiers.size(); ++i)
    {
        const ResolvedModifier& mod = modifiers[i];
        if (mod.ModType != ResolvedModifier::Type::Volume)
            continue;

        // The FIRST claim-respecting effect on this volume, whatever it blends
        // with — masking is per effect and blend-independent. One report per
        // entity either way: the fix is the same for every such effect on it, and
        // the warn sets are keyed by entity.
        const ResolvedEffect* respecting = nullptr;
        for (const auto& fx : mod.Effects)
            if (EffectCanRespectClaims(fx.EffectKind) && EffectRespectClaims(fx))
            {
                respecting = &fx;
                break;
            }
        if (!respecting)
            continue;

        const char* const kindName = EffectKindName(respecting->EffectKind);

        // A same-entity claim is legal — a run that owns its ground and claims it
        // afterwards is the intended shape. It only silences the effect when the
        // claim runs FIRST: effects apply in stack order within one volume, so a
        // claim below the effect is already in the buffer when the effect reads
        // it, and the effect holds itself off its own ground.
        const ResolvedEffect* const ownClaim =
            FindEffectOfKind(mod, ResolvedEffect::Kind::GroundClaim);
        if (ownClaim && ownClaim->StackOrder < respecting->StackOrder
            && m_EffectSelfClaimWarned.Insert(mod.Entity))
        {
            Logger::Log::Warning(
                "TerrainModifierSystem: entity {} carries a Ground Claim below a {} that stops "
                "at claimed ground, so it holds its own ground back and shapes nothing. A region "
                "that owns the ground it shapes or paints must not defer to a claim: turn Stops "
                "at Claimed Ground off on it, drag the claim above the effect, or move the claim "
                "to a separate volume.",
                mod.Entity.ToString(), kindName);
        }

        for (std::size_t claimIndex = i + 1; claimIndex < modifiers.size(); ++claimIndex)
        {
            const ResolvedModifier& claim = modifiers[claimIndex];
            if (!ModifierHasKind(claim, ResolvedEffect::Kind::GroundClaim))
                continue;
            if (!ModifiersOverlapXZ(mod, claim))
                continue;

            if (m_ClaimAboveEffectWarned.Insert(mod.Entity))
                Logger::Log::Warning(
                    "TerrainModifierSystem: the {} on entity {} stops at claimed "
                    "ground, but the Ground Claim on entity {} it overlaps has priority {} "
                    "against the priority {} the effect applies at. A claim is only in place for "
                    "effects that apply AFTER it, so this one holds no ground back. Give the claim "
                    "a lower priority than every region that must stop at it.",
                    kindName, mod.Entity.ToString(), claim.Entity.ToString(), claim.Priority, mod.Priority);
            break; // One report per effect; the fix is the same for all of them.
        }
    }
}

// THE LAYER-0 TRAP, and it is the companion the splat claim needs to be safe.
//
// Masking a splat effect off claimed ground preserves the claimant's material
// only if the claimant PAINTS that material. The height pass has a meaningful
// "what is already there" — the base heightfield plus every earlier modifier —
// and the splat pass does not: it starts from an all-zero splatmap every bake,
// and an all-zero texel resolves to channel 0, the FIRST material, by shipped
// convention. So a volume that claims but paints nothing does not preserve
// anything; it cuts a patch of the default material out of the surface around
// it, which reads as a bug in the mask rather than as a missing paint effect.
//
// Reported on the CLAIMANT, because that is the entity that has to change, and
// only when something that applies after it actually stops at it — a claim
// nothing defers to leaves no patch. Once per entity, same lifetime as the sets
// above.
void TerrainModifierSystem::WarnOnClaimedGroundWithNoPaint(
    const std::vector<ResolvedModifier>& modifiers)
{
    const auto anySplatEffectRespectsClaims = [](const ResolvedModifier& mod) {
        return std::any_of(mod.Effects.begin(), mod.Effects.end(), [](const ResolvedEffect& fx) {
            return ResolvedEffect::IsSplat(fx.EffectKind) && EffectRespectClaims(fx);
        });
    };

    for (std::size_t i = 0; i < modifiers.size(); ++i)
    {
        const ResolvedModifier& claimant = modifiers[i];
        if (claimant.ModType != ResolvedModifier::Type::Volume)
            continue;
        if (!ModifierHasKind(claimant, ResolvedEffect::Kind::GroundClaim))
            continue;
        // It paints, so the mask preserves what it painted. This is the shape the
        // feature is FOR, and it must stay silent.
        if (claimant.TouchesSplat())
            continue;

        for (std::size_t j = i + 1; j < modifiers.size(); ++j)
        {
            const ResolvedModifier& deferring = modifiers[j];
            if (!anySplatEffectRespectsClaims(deferring))
                continue;
            if (!ModifiersOverlapXZ(claimant, deferring))
                continue;

            if (m_ClaimWithoutPaintWarned.Insert(claimant.Entity))
                Logger::Log::Warning(
                    "TerrainModifierSystem: entity {} claims ground that a splat effect on "
                    "entity {} stops at, but entity {} paints nothing. The splatmap starts EMPTY "
                    "every bake and an empty texel resolves to material channel 0, so the claimed "
                    "ground will come out as channel 0 — the first material — not as this "
                    "region's. Add a Paint Layer or Surface Rules effect to entity {} that paints "
                    "the material this ground should keep, or turn Stops at Claimed Ground off on "
                    "entity {}.",
                    claimant.Entity.ToString(), deferring.Entity.ToString(), claimant.Entity.ToString(),
                    claimant.Entity.ToString(), deferring.Entity.ToString());
            break; // One report per claimant; the fix is the same for all of them.
        }
    }
}

float32 ExtractYaw(const Components::WorldTransform& xf)
{
    return Math::Atan2(xf.Basis[2].x, xf.Basis[2].z);
}

float32 ComputeWeight(const ResolvedModifier& mod, float32 worldX, float32 worldZ)
{
    if (mod.GlobalScope)
    {
        // No edge, so no ramp: the shape contributes 1 at every sample and the
        // volume's master strength is the whole of the weight. Falloff and
        // FalloffInward are ignored rather than applied to a boundary that does
        // not exist.
        return mod.Weight;
    }

    const float32 dx = worldX - mod.Position.x;
    const float32 dz = worldZ - mod.Position.z;

    float32 distFromEdge = 0.0f;

    if (mod.Shape == Components::TerrainModifierShape::Spline)
    {
        // A modifier footprint is a top-down mask, so the weight comes from the
        // XZ distance to the spline's ground-plane projection: a road authored
        // 200 m up covers exactly the ground a road at sea level does. Its Y is
        // data (the flatten target), never part of the distance.
        //
        // The FOOTPRINT is the analytic curve for every spline shape, while a
        // pooled flatten's per-station HEIGHT comes from the resampled polyline
        // (ComputeVolumeReferenceHeight). Two evaluators for two different
        // quantities, not two answers to one: the polyline exists to carry a
        // route's grade, and a swept band around it cannot describe the region a
        // closed loop encloses. Keeping the ramp analytic is also what holds the
        // documented invariant that the two spline shapes are identical on an
        // open spline.
        if (!mod.ResolvedSpline)
            return 0.0f;
        // SplineFillInterior chooses "inside this loop" (SplineArea) over "along
        // this loop" (SplinePath); on an open spline the two agree.
        //
        // The ramp is exactly zero once the signed distance reaches the outer
        // falloff (ShapeFalloffWeight), so a sample whose segment bounds are all
        // that far away skips the curve search: most of a winding route's box is
        // far from its band, and every one of those samples would otherwise
        // refine the route. A NaN falloff leaves the cutoff NaN, which never cuts.
        const float32 cutoff = std::max(mod.Falloff, 0.0f);
        const float32 sd = mod.SplineFillInterior
            ? Spline::SignedDistanceToSplineXZ(*mod.ResolvedSpline, worldX, worldZ, cutoff)
            : Spline::SignedDistanceToSplineBandXZ(*mod.ResolvedSpline, worldX, worldZ, cutoff);
        distFromEdge = -sd;
    }
    else if (mod.Shape == Components::TerrainModifierShape::Circle)
    {
        const float32 dist = std::sqrt(dx * dx + dz * dz);
        distFromEdge = mod.Radius - dist;
    }
    else // Rectangle
    {
        // The sample in the entity's frame.
        const Mathematics::Vector2 local = Mathematics::YawRotation::FromRadians(mod.YawRadians).ToLocal(dx, dz);
        const float32 distX = mod.RectHalfX - std::abs(local.x);
        const float32 distZ = mod.RectHalfZ - std::abs(local.y);
        distFromEdge = std::min(distX, distZ);
    }

    // The volume's master strength multiplies the shape ramp; a zone leaves it
    // at 1, so the multiply is exact there.
    return VolumeShapeWeight(mod, distFromEdge);
}

float32 TerrainModifierSystem::ComputeVolumeReferenceHeight(const ResolvedModifier& mod,
                                                            const RouteSample* routeSample,
                                                            float32 worldX, float32 worldZ)
{
    if (routeSample)
    {
        // The station polyline is the volume's geometry, so the grade the caller
        // already measured against it IS the reference — one object, one answer.
        return routeSample->Height;
    }
    if (mod.AreaSurface)
    {
        // A closed area grades to the surface its rim and its openings define,
        // built once per edit; a sample here is a bilinear read.
        return mod.AreaSurface->Sample(worldX, worldZ);
    }
    if (mod.Shape == Components::TerrainModifierShape::Spline && mod.ResolvedSpline)
    {
        // The path point above/below this sample — found in XZ, so a sloped road
        // flattens to its own profile instead of being pulled along the curve
        // toward whichever part of it happens to run nearest the y = 0 plane.
        return Spline::FindClosestPointXZ(*mod.ResolvedSpline, worldX, worldZ).Position.y;
    }
    return mod.Position.y;
}

StampSampleBasis TerrainModifierSystem::MakeStampBasis(const ResolvedModifier& mod)
{
    StampSampleBasis basis{};
    if (mod.ModType == ResolvedModifier::Type::Volume)
    {
        for (const auto& fx : mod.Effects)
            if (fx.EffectKind == ResolvedEffect::Kind::Stamp)
            {
                basis.Params = &fx.Stamp;
                break;
            }
    }
    if (!basis.Params)
        return basis;

    basis.HasMask = basis.Params->MaskTexels != nullptr
        && basis.Params->MaskWidth > 0 && basis.Params->MaskHeight > 0;
    if (!basis.HasMask)
        return basis;

    // A global volume has no extents to project a mask through, and the UV clamp
    // in SampleMaskBilinear would smear the mask's border texel over the world.
    // The gather drops Stamp effects from a global volume (with a one-shot
    // warning naming the entity), so this is unreachable through it; the guard
    // keeps the invariant at the point of use, where the consequence is silent.
    if (mod.GlobalScope)
    {
        basis.HasMask = false;
        return basis;
    }

    basis.Turn = Mathematics::YawRotation::FromRadians(mod.YawRadians + basis.Params->Rotation * kDegToRad);
    const bool circle = mod.Shape == Components::TerrainModifierShape::Circle;
    const float32 extentX = (circle ? mod.Radius : mod.RectHalfX) + mod.Falloff;
    const float32 extentZ = (circle ? mod.Radius : mod.RectHalfZ) + mod.Falloff;
    basis.InvExtX = extentX > 0.0f ? 1.0f / extentX : 0.0f;
    basis.InvExtZ = extentZ > 0.0f ? 1.0f / extentZ : 0.0f;
    return basis;
}

bool TerrainModifierSystem::HeightEffectValue(const ResolvedModifier& mod,
                                              const ResolvedEffect& effect,
                                              float32 worldX, float32 worldZ, float32 heightScale,
                                              float32 terrainOriginY,
                                              const StampSampleBasis& stampBasis,
                                              const RouteSample* routeSample,
                                              float32& outValueNorm)
{
    switch (effect.EffectKind)
    {
    case ResolvedEffect::Kind::Flatten:
    {
        // Both branches resolve to a world Y — an absolute target, or the volume's
        // own world reference height plus the authored offset — so both come back
        // through the same inverse of the sample -> world map, terrain translation
        // included. The GPU kernel's flatten branch mirrors this expression.
        //
        // routeSample is the pooled path's per-station grade and null everywhere
        // else; ComputeVolumeReferenceHeight falls back to the curve or the entity
        // when it is null, which is what the in-place arm has always passed.
        const float32 targetWorldY = effect.Flatten.UseVolumeHeight
            ? ComputeVolumeReferenceHeight(mod, routeSample, worldX, worldZ)
                  + effect.Flatten.TargetHeight
            : effect.Flatten.TargetHeight;
        outValueNorm = NormalizedHeightForWorldY(targetWorldY, terrainOriginY, heightScale);
        return true;
    }
    case ResolvedEffect::Kind::HeightOffset:
        outValueNorm = effect.HeightOffset.Offset / heightScale;
        return true;
    case ResolvedEffect::Kind::Noise:
    {
        const uint32 seed = effect.Noise.Seed != 0 ? effect.Noise.Seed : 12345u;
        const float32 amp = effect.Noise.Amplitude / heightScale;
        // The noise is world-anchored: it reads the frame's anchor and the frame position without rounding their sum.
        const Noise::NoiseFramePoint2D point{{mod.FrameAnchorX, mod.FrameAnchorZ}, {worldX, worldZ}};
        // Erosion strength 0 keeps the untouched fBM call, so arming and
        // disarming the block is byte-exact rather than merely close.
        outValueNorm = effect.Noise.Erosion.Strength > 0.0f
            ? Erosion::ErodedFBMNoise2D(point, effect.Noise.CyclesPerMeter, amp, effect.Noise.Octaves, seed,
                                      effect.Noise.Lacunarity, effect.Noise.Persistence, effect.Noise.Erosion)
            : Noise::FBMNoise2D(point, effect.Noise.CyclesPerMeter, amp, effect.Noise.Octaves, seed,
                         effect.Noise.Lacunarity, effect.Noise.Persistence);
        return true;
    }
    case ResolvedEffect::Kind::Stamp:
    {
        // A stamp needs a footprint to project into; a global volume has none.
        // The gather drops the effect (warning once, by entity), so this is
        // unreachable through it — but the guard has to be HERE as well as in
        // MakeStampBasis, because a basis with no mask falls through to the
        // flat-white branch below, which would turn a refused stamp into a
        // silent world-wide raise.
        //
        // NO CONTRIBUTION, not a zero value: a pooled member contributing weight
        // with value 0 would drag its pool's average toward zero instead of
        // standing aside.
        if (mod.GlobalScope)
            return false;

        // Mask value at this sample. Grayscale masks use the R channel; no mask
        // (or a failed decode) is flat white — the documented flat raise/lower.
        float32 maskValue = 1.0f;
        if (stampBasis.HasMask)
        {
            const Mathematics::Vector2 local =
                stampBasis.Turn.ToLocal(worldX - mod.Position.x, worldZ - mod.Position.z);
            maskValue = SampleMaskBilinear(
                stampBasis.Params->MaskTexels, stampBasis.Params->MaskWidth,
                stampBasis.Params->MaskHeight,
                0.5f + 0.5f * local.x * stampBasis.InvExtX,
                0.5f + 0.5f * local.y * stampBasis.InvExtZ);
        }
        outValueNorm = effect.Stamp.HeightScale * maskValue / heightScale;
        return true;
    }
    case ResolvedEffect::Kind::PaintLayer:
    case ResolvedEffect::Kind::Rules:
    case ResolvedEffect::Kind::GroundClaim:
        return false; // splat-only, or ownership without height
    default:
        return false;
    }
}

void TerrainModifierSystem::ApplyHeightEffectSample(const ResolvedModifier& mod,
                                                    const ResolvedEffect& effect,
                                                    float32& currentHeight, float32 weight,
                                                    float32 worldX, float32 worldZ, float32 heightScale,
                                                    float32 terrainOriginY,
                                                    const StampSampleBasis& stampBasis)
{
    // A pooled effect writes ONCE, at its pool's slot; writing here as well would
    // apply it twice. Guarded at the point of use, where the mistake would be
    // silent — BlendHeight's fall-through arm bakes an unhandled mode as Add, so
    // a double-applied route would read as an odd raise rather than a wrong
    // branch.
    if (IsPooled(effect))
    {
        assert(false && "a pooled effect writes through its pool, never in place");
        return;
    }

    // The in-place arm never has a route sample: the per-station grade is read
    // only where a pooled flatten accumulates.
    float32 valueNorm = 0.0f;
    if (!HeightEffectValue(mod, effect, worldX, worldZ, heightScale, terrainOriginY,
                           stampBasis, nullptr, valueNorm))
        return;

    // Every effect drives the same algebra; only the value it contributes differs.
    // BlendSmoothing is metres of height, so it normalizes by the same height scale.
    currentHeight = BlendHeight(currentHeight, valueNorm, weight, EffectBlend(effect),
                                EffectBlendSmoothing(effect) / heightScale);
}

void TerrainModifierSystem::ApplyHeightModifiers(Terrain::HeightfieldData& heightfield,
                                                  float32 worldSizeX, float32 worldSizeZ,
                                                  float32 heightScale,
                                                  float32 terrainOriginX,
                                                  float32 terrainOriginY,
                                                  float32 terrainOriginZ,
                                                  const Mathematics::WorldPosition& exactOrigin,
                                                  const std::vector<ResolvedModifier>& modifiers,
                                                  int32 regionMinX, int32 regionMinZ,
                                                  int32 regionMaxX, int32 regionMaxZ)
{
    const uint32 w = heightfield.GetWidth();
    const uint32 h = heightfield.GetHeight();
    // Every effect value divides by the height scale. At a scale the bake cannot divide by, no height effect
    // applies, and the heights keep their base values.
    if (w == 0 || h == 0 || !CanDivideByHeightScale(heightScale))
        return;

    const float32 spacingX = worldSizeX / static_cast<float32>(w - 1);
    const float32 spacingZ = worldSizeZ / static_cast<float32>(h - 1);

    float32* samples = heightfield.GetMutableSamples();

    // ---- Cross-modifier scratch ---------------------------------------------
    //
    // The loop below is modifier-major (outer loop over modifiers, inner over
    // that modifier's own AABB), which is what makes a region bake cheap. The two
    // composition operators are the only things in the stack that need to see
    // ACROSS modifiers, so they are the only things that need scratch: a claim
    // has to outlive the modifier that wrote it, and a group's members have to
    // accumulate before any of them applies.
    //
    // Both are local to this call. ApplyHeightModifiers runs per tile and tiles
    // are baked across job workers, so anything held on the system would be
    // shared mutable state between them.
    const int32 scratchMinX = std::max(0, regionMinX);
    const int32 scratchMinZ = std::max(0, regionMinZ);
    const int32 scratchMaxX = std::min(static_cast<int32>(w - 1), regionMaxX);
    const int32 scratchMaxZ = std::min(static_cast<int32>(h - 1), regionMaxZ);
    const bool scratchRegionEmpty = scratchMinX > scratchMaxX || scratchMinZ > scratchMaxZ;

    // Ownership per sample of the bake region, accumulated by MAX as claiming
    // volumes apply and read by every later height effect that respects claims,
    // whatever it blends with. Allocated only when a claim is actually authored,
    // so a scene without one pays nothing and takes the byte-identical path it
    // always did.
    std::vector<float32> claim;
    const bool anyClaim = !scratchRegionEmpty
        && std::any_of(modifiers.begin(), modifiers.end(), [](const ResolvedModifier& m) {
               return m.ModType == ResolvedModifier::Type::Volume
                   && std::any_of(m.Effects.begin(), m.Effects.end(), [](const ResolvedEffect& fx) {
                          return fx.EffectKind == ResolvedEffect::Kind::GroundClaim;
                      });
           });
    const int32 scratchWidth = scratchMaxX - scratchMinX + 1;
    if (anyClaim)
        claim.assign(static_cast<std::size_t>(scratchWidth)
                         * static_cast<std::size_t>(scratchMaxZ - scratchMinZ + 1),
                     0.0f);

    const auto scratchIndex = [&](int32 sx, int32 sz) {
        return static_cast<std::size_t>(sz - scratchMinZ) * static_cast<std::size_t>(scratchWidth)
             + static_cast<std::size_t>(sx - scratchMinX);
    };

    // One accumulator per POOL: the weighted value sum, the weight sum, and the
    // CLAIM-MASKED weight sum, over the union of the pool's member footprints.
    // Every pooled effect has one — an unnamed member joins the default pool, and
    // a lone one is a pool of one whose accumulator holds a single term.
    //
    // A pool is keyed by (Kind, Group), not by the group name alone. A pool
    // averages ONE quantity, and a flatten's is an absolute candidate height
    // while a height offset's, a noise's and a stamp's are displacements, so a
    // Noise pool named "dunes" and a Flatten pool named "dunes" must not merge.
    //
    // One path, not a fast path beside it. A pool of one with no claim reduces
    // algebraically to the in-place operator ((w*v)/w = v, blend = min(w,1)) —
    // the lerp for a height-valued kind, the plain Add for a displacement-valued
    // one — and the reduction is asserted rather than implemented twice: two
    // implementations of one operator is what let a claim invert the blend on
    // exactly one of them in slice 1.
    struct HeightPoolAccum
    {
        ResolvedEffect::Kind Kind = ResolvedEffect::Kind::Flatten;
        StringId Group = 0;
        // Selects the flush arm: lerp the ground toward the average, or add it.
        bool ValueIsHeight = true;
        int32 MinX = 0, MinZ = 0, MaxX = 0, MaxZ = 0;
        int32 Width = 0;
        std::size_t LastMember = 0;
        // Tie-break when two pools share a last member, which a volume carrying
        // two pooled effects of different kinds produces: they apply in the stack
        // order of the effects that own them, exactly as in-place effects do.
        int32 LastMemberStackOrder = 0;
        bool HasRect = false;
        bool Applied = false;
        std::vector<float32> Acc;
        std::vector<float32> Wsum;
        // sum of w * (member respects claims ? 1 - claim : 1). The masking is per
        // MEMBER, so an owning run grades its ground while the path beside it
        // stops at the claim; the coverage clamp still reads the UNMASKED Wsum,
        // so three routes over a half-owned texel still move it half way.
        std::vector<float32> MaskedWsum;
    };
    // A handful of groups at most, so a flat vector with a linear find beats a
    // hash map on both lookup cost and allocation.
    std::vector<HeightPoolAccum> groups;

    if (!scratchRegionEmpty)
    {
        for (std::size_t i = 0; i < modifiers.size(); ++i)
        {
            const ResolvedModifier& mod = modifiers[i];
            if (mod.ModType != ResolvedModifier::Type::Volume)
                continue;

            const int32 minX = std::max(scratchMinX,
                ModifierSampleIndex(mod.BoundsMinX, terrainOriginX, spacingX));
            const int32 minZ = std::max(scratchMinZ,
                ModifierSampleIndex(mod.BoundsMinZ, terrainOriginZ, spacingZ));
            const int32 maxX = std::min(scratchMaxX,
                ModifierSampleIndex(mod.BoundsMaxX, terrainOriginX, spacingX) + 1);
            const int32 maxZ = std::min(scratchMaxZ,
                ModifierSampleIndex(mod.BoundsMaxZ, terrainOriginZ, spacingZ) + 1);

            // One component of a type per entity, so a volume contributes at most
            // one member to any one pool — but it can carry a pooled effect of
            // each poolable kind, and those join four different pools.
            for (const ResolvedEffect& fx : mod.Effects)
            {
                if (!IsPooled(fx))
                    continue;

                const StringId group = EffectPoolGroup(fx);
                auto it = std::find_if(groups.begin(), groups.end(),
                                       [&](const HeightPoolAccum& g) {
                                           return g.Kind == fx.EffectKind && g.Group == group;
                                       });
                if (it == groups.end())
                {
                    HeightPoolAccum fresh{};
                    fresh.Kind = fx.EffectKind;
                    fresh.Group = group;
                    fresh.ValueIsHeight = PooledValueIsHeight(fx.EffectKind);
                    groups.push_back(std::move(fresh));
                    it = groups.end() - 1;
                }
                // A member whose footprint misses this bake region contributes no
                // rect — unioning its inverted box in would grow the accumulator
                // to cover ground no member actually reaches.
                if (minX <= maxX && minZ <= maxZ)
                {
                    if (!it->HasRect)
                    {
                        it->MinX = minX; it->MinZ = minZ; it->MaxX = maxX; it->MaxZ = maxZ;
                        it->HasRect = true;
                    }
                    else
                    {
                        it->MinX = std::min(it->MinX, minX);
                        it->MinZ = std::min(it->MinZ, minZ);
                        it->MaxX = std::max(it->MaxX, maxX);
                        it->MaxZ = std::max(it->MaxZ, maxZ);
                    }
                }
                // The group occupies ONE slot in the priority order, at its
                // highest-priority member — which, after the stable sort by
                // Priority, is simply the last member seen.
                it->LastMember = i;
                it->LastMemberStackOrder = fx.StackOrder;
            }
        }

        // Flush order. The main loop applies every pool whose last member is
        // behind it, walking `groups` in vector order, so ordering the vector by
        // (last member, that member's stack order) IS the apply order: pools
        // sharing a last member then compose in the stack order of the effects
        // that own them, exactly as two in-place effects on one volume do.
        std::stable_sort(groups.begin(), groups.end(),
                         [](const HeightPoolAccum& a, const HeightPoolAccum& b) {
                             if (a.LastMember != b.LastMember)
                                 return a.LastMember < b.LastMember;
                             return a.LastMemberStackOrder < b.LastMemberStackOrder;
                         });

        for (HeightPoolAccum& group : groups)
        {
            if (!group.HasRect)
                continue;
            group.Width = group.MaxX - group.MinX + 1;
            const std::size_t count = static_cast<std::size_t>(group.Width)
                * static_cast<std::size_t>(group.MaxZ - group.MinZ + 1);
            group.Acc.assign(count, 0.0f);
            group.Wsum.assign(count, 0.0f);
            group.MaskedWsum.assign(count, 0.0f);
        }
    }

    // A pool's ONE slot in the priority order: every member has contributed, so
    // the accumulated (sum w*value, sum w) becomes a single weighted-average
    // value applied with a single blend.
    //
    // Two routes overlapping at full strength land on the average of their
    // grades; what the stack gives without this is that the later one overwrites
    // the earlier and leaves a step where its blend band ends.
    //
    // The blend is min(wsum, 1) * (maskedWsum / wsum): the CLAMP reads the
    // unmasked coverage — the weights are per-member coverage, and three routes
    // overlapping do not make the ground three times more strongly theirs — while
    // the ratio is the share of that coverage whose owner asked to be let through.
    // A pool with no claim-respecting member has maskedWsum == wsum, so the ratio
    // is exactly 1 and the expression reduces to the unmasked blend.
    //
    // Two arms, one for each thing a pooled value can BE. A height-valued pool
    // (the flatten) lerps the ground toward the average, which is what levelling
    // means. A displacement-valued pool (height offset, noise, stamp) ADDS the
    // average, so two overlapping members contribute their mean displacement
    // rather than their sum — the crossfade, not the pile-up. Lerping toward a
    // displacement would drag the ground to the displacement's magnitude as if it
    // were an altitude.
    const auto applyHeightPool = [&](HeightPoolAccum& group) {
        group.Applied = true;
        if (group.Width <= 0)
            return;
        for (int32 sz = group.MinZ; sz <= group.MaxZ; ++sz)
        {
            for (int32 sx = group.MinX; sx <= group.MaxX; ++sx)
            {
                const std::size_t gi = static_cast<std::size_t>(sz - group.MinZ)
                        * static_cast<std::size_t>(group.Width)
                    + static_cast<std::size_t>(sx - group.MinX);
                const float32 wsum = group.Wsum[gi];
                if (wsum <= 0.0f)
                    continue;

                const float32 blend = std::min(wsum, 1.0f) * (group.MaskedWsum[gi] / wsum);
                if (blend <= 0.0f)
                    continue;

                const float32 value = group.Acc[gi] / wsum;
                float32& currentHeight = samples[static_cast<size_t>(sz) * w + sx];
                if (group.ValueIsHeight)
                    currentHeight += (value - currentHeight) * blend;
                else
                    currentHeight += value * blend;
            }
        }
    };

    for (std::size_t modIndex = 0; modIndex < modifiers.size(); ++modIndex)
    {
        // Pools flush at the TOP of the iteration after their last member, not
        // at the bottom of that member's own. The member's footprint can miss
        // this bake region while an earlier member's does not, and the loop below
        // skips such a modifier outright — the pool would then accumulate and
        // never apply. Nothing runs between the two positions, so the order is
        // the same one and this one is reachable.
        for (HeightPoolAccum& group : groups)
            if (!group.Applied && group.LastMember < modIndex)
                applyHeightPool(group);

        const auto& mod = modifiers[modIndex];
        if (mod.IsSplatOnlyModifier())
            continue; // No height contribution — ApplySplatModifiers handles it.

        // Convert modifier AABB to heightfield sample range, clamped to the
        // bake region. During a region bake only region samples were reset to
        // the base — writing outside would double-apply onto baked heights.
        const int32 minSX = std::max({0, regionMinX,
                                      ModifierSampleIndex(mod.BoundsMinX, terrainOriginX, spacingX)});
        const int32 minSZ = std::max({0, regionMinZ,
                                      ModifierSampleIndex(mod.BoundsMinZ, terrainOriginZ, spacingZ)});
        const int32 maxSX = std::min({static_cast<int32>(w - 1), regionMaxX,
                                      ModifierSampleIndex(mod.BoundsMaxX, terrainOriginX, spacingX) + 1});
        const int32 maxSZ = std::min({static_cast<int32>(h - 1), regionMaxZ,
                                      ModifierSampleIndex(mod.BoundsMaxZ, terrainOriginZ, spacingZ) + 1});

        if (minSX > maxSX || minSZ > maxSZ)
            continue;

        // Stamp mask sampling basis, once per modifier (a modifier carries at
        // most one stamp: one component of a type per entity).
        const StampSampleBasis stampBasis = MakeStampBasis(mod);

        // Sculpt-zone payload UV basis: the zone's turn into its own frame, then [-RectHalf, +RectHalf]
        // onto [0,1] UV. The payload spans the rect without the falloff: the skirt samples the edge texels.
        const bool zoneHasPayload = mod.ModType == ResolvedModifier::Type::SculptZone
            && mod.ZoneTexels.IsLoaded()
            && mod.ZoneTexels.Width() > 0 && mod.ZoneTexels.Height() > 0;
        Mathematics::YawRotation zoneTurn;
        float32 zoneInvExtX = 0.0f;
        float32 zoneInvExtZ = 0.0f;
        if (zoneHasPayload)
        {
            zoneTurn = Mathematics::YawRotation::FromRadians(mod.YawRadians);
            zoneInvExtX = mod.RectHalfX > 0.0f ? 1.0f / mod.RectHalfX : 0.0f;
            zoneInvExtZ = mod.RectHalfZ > 0.0f ? 1.0f / mod.RectHalfZ : 0.0f;
        }

        // Pool state, hoisted: the accumulator each poolable kind in this volume's
        // stack feeds, indexed by kind so the texel loop resolves it with one
        // indexed load instead of a search. A volume carries at most one effect of
        // each kind, so one slot per kind is exact.
        //
        // Non-null for every pooled effect present: the pool's rect for this
        // member is built from the SAME clamped expressions as the texel bounds
        // below, so a member that has texels to walk contributed a rect, and a
        // pool with a rect has a positive Width.
        HeightPoolAccum* poolForKind[static_cast<std::size_t>(ResolvedEffect::Kind::Count)] = {};
        if (mod.ModType == ResolvedModifier::Type::Volume)
        {
            for (const ResolvedEffect& fx : mod.Effects)
            {
                if (!IsPooled(fx))
                    continue;
                const StringId group = EffectPoolGroup(fx);
                const auto it = std::find_if(groups.begin(), groups.end(),
                                             [&](const HeightPoolAccum& g) {
                                                 return g.Kind == fx.EffectKind && g.Group == group;
                                             });
                if (it != groups.end() && it->Width > 0)
                    poolForKind[static_cast<std::size_t>(fx.EffectKind)] = &*it;
                // Hoisted out of the texel loop, where it would cost a branch per
                // sample.
                assert(poolForKind[static_cast<std::size_t>(fx.EffectKind)] != nullptr
                       && "a pooled effect reaching the texel loop must have a pool accumulator");
            }
        }

        // The per-station route grade is the FLATTEN's alone — no other poolable
        // kind grades along a route — so the polyline scan is conditioned on this,
        // not on pooling in general.
        const ResolvedEffect* const pooledFlatten = FindPooledFlatten(mod);

        // A modifier whose samples all lie in the near band evaluates each at its frame value, with no test per
        // sample. Past the band a sample evaluates the modifier in its own frame (SampleFrameOf).
        const bool samplesInBand = BoxInNearBand(terrainOriginX + static_cast<float32>(minSX) * spacingX,
                                                 terrainOriginZ + static_cast<float32>(minSZ) * spacingZ,
                                                 terrainOriginX + static_cast<float32>(maxSX) * spacingX,
                                                 terrainOriginZ + static_cast<float32>(maxSZ) * spacingZ);

        for (int32 sz = minSZ; sz <= maxSZ; ++sz)
        {
            const float32 worldZ = terrainOriginZ + static_cast<float32>(sz) * spacingZ;
            const float64 exactZ = ExactGridPosition(exactOrigin.Z, spacingZ, sz);
            for (int32 sx = minSX; sx <= maxSX; ++sx)
            {
                const float32 worldX = terrainOriginX + static_cast<float32>(sx) * spacingX;
                // The entry and the position each evaluator below reads.
                float32 sampleX = worldX;
                float32 sampleZ = worldZ;
                const ResolvedModifier& evaluated =
                    samplesInBand
                        ? mod
                        : SampleFrameOf(mod, worldX, worldZ, ExactGridPosition(exactOrigin.X, spacingX, sx), exactZ,
                                        sampleX, sampleZ);

                // The FOOTPRINT is the analytic curve for every shape, so the
                // weight always comes from ComputeWeight. The polyline is scanned
                // only for what only it can answer — the route grade a POOLED
                // flatten grades toward — which is why the scan is conditioned on
                // the pool rather than on the route existing. Weighting a spline
                // volume by the polyline instead would make a SplinePath volume
                // disagree with a SplineArea one over the same open spline, which
                // is pinned bytewise.
                const float32 weight = ComputeWeight(evaluated, sampleX, sampleZ);
                if (weight <= 0.0f)
                    continue;

                RouteSample routeSample{};
                const bool wantsRoute = pooledFlatten != nullptr && evaluated.Route != nullptr;
                if (wantsRoute)
                    routeSample = ClosestStationXZ(*evaluated.Route, sampleX, sampleZ);
                const RouteSample* const routeRef = wantsRoute ? &routeSample : nullptr;

                const size_t idx = static_cast<size_t>(sz) * w + sx;
                float32& currentHeight = samples[idx];

                if (mod.ModType == ResolvedModifier::Type::Volume)
                {
                    // The volume owns the region; its effects run in stack order
                    // over the one weight it produced, and never see the shape.
                    for (const auto& fx : mod.Effects)
                    {
                        if (ResolvedEffect::IsSplat(fx.EffectKind))
                            continue;

                        if (fx.EffectKind == ResolvedEffect::Kind::GroundClaim)
                        {
                            // Ownership only — no height is written here, which is
                            // what makes a claim safe to lay over finished ground.
                            // The splat pass folds the same operator on its own
                            // grid.
                            if (!claim.empty())
                                AccumulateGroundClaim(claim[scratchIndex(sx, sz)],
                                                      fx.GroundClaim.Strength, weight);
                            continue;
                        }

                        // The claim is read HERE, at the slot this effect applies
                        // in — the slot it accumulates in when pooled — never at a
                        // pool's flush: the mask is this effect's own answer to
                        // ownership, so a claim that lands later holds nothing back
                        // from it.
                        //
                        // The blend mode does not enter it. Ownership is about WHO
                        // holds the ground, and the operator a region happens to
                        // compose with says nothing about that; masking the WEIGHT
                        // is the one expression both arms need, because a pooled
                        // member's masked weight is its share of the pool and
                        // BlendHeight at weight 0 returns the ground unchanged in
                        // every operator. An effect that does not respect claims,
                        // or a bake with none authored, multiplies by exactly 1.0f
                        // and is bit-identical to the unmasked path.
                        const float32 claimMask = (EffectRespectClaims(fx) && !claim.empty())
                            ? 1.0f - claim[scratchIndex(sx, sz)]
                            : 1.0f;

                        if (IsPooled(fx))
                        {
                            // The same value the in-place arm would blend — one
                            // implementation, so a pooled noise and an unpooled one
                            // cannot evaluate different fields. routeRef is the
                            // per-station grade and is read by the flatten alone.
                            float32 valueNorm = 0.0f;
                            if (!HeightEffectValue(evaluated, fx, sampleX, sampleZ,
                                                   heightScale, terrainOriginY, stampBasis,
                                                   routeRef, valueNorm))
                                continue; // contributes nothing here, not zero

                            // Accumulate now, apply once at the pool's slot. No
                            // in-place arm beside this one: a pooled effect writes
                            // no height at its own slot, whether it shares its pool
                            // with twelve regions or with none.
                            HeightPoolAccum* const pool =
                                poolForKind[static_cast<std::size_t>(fx.EffectKind)];
                            const std::size_t gi =
                                static_cast<std::size_t>(sz - pool->MinZ)
                                    * static_cast<std::size_t>(pool->Width)
                                + static_cast<std::size_t>(sx - pool->MinX);
                            pool->Acc[gi] += weight * valueNorm;
                            pool->Wsum[gi] += weight;
                            // The coverage clamp reads the UNMASKED Wsum: three
                            // routes over a half-owned texel still move it half way.
                            pool->MaskedWsum[gi] += weight * claimMask;
                            continue;
                        }

                        ApplyHeightEffectSample(evaluated, fx, currentHeight, weight * claimMask,
                                                sampleX, sampleZ, heightScale,
                                                terrainOriginY, stampBasis);
                    }
                    continue;
                }

                switch (mod.ModType)
                {
                case ResolvedModifier::Type::SculptZone:
                {
                    if (!zoneHasPayload)
                        break;
                    // Inverse-transform the world sample into zone-local, map to
                    // payload UV, sample the R32F offset (world units), blend.
                    const Mathematics::Vector2 local =
                        zoneTurn.ToLocal(sampleX - evaluated.Position.x, sampleZ - evaluated.Position.z);
                    const float32 offsetWorld = mod.ZoneTexels.SampleOffset(
                        0.5f + 0.5f * local.x * zoneInvExtX,
                        0.5f + 0.5f * local.y * zoneInvExtZ);
                    const float32 offsetNorm = offsetWorld / heightScale;
                    if (mod.SculptZone.Blend == Components::TerrainModifierBlend::Set)
                        currentHeight = currentHeight + (offsetNorm - currentHeight) * weight;
                    else
                        currentHeight += offsetNorm * weight;
                    break;
                }
                default:
                    break;
                }
            }
        }
    }

    // Every pool whose last member was the final modifier in the stack.
    for (HeightPoolAccum& group : groups)
        if (!group.Applied)
            applyHeightPool(group);
}

bool PackSurfaceRulesForGpuSplat(const std::vector<ResolvedModifier>& mods,
                                 std::vector<SurfaceRuleGpu>& outRules,
                                 std::vector<SurfaceRuleConditionGpu>& outConditions)
{
    outRules.clear();
    outConditions.clear();

    for (const auto& mod : mods)
    {
        if (!mod.TouchesSplat())
            continue;

        // Every splat writer that is not a volume is paint — a PaintLayer/PaintZone component or
        // a spline painting its path — and the kernel has no mask sampler, no zone payload and no
        // spline SDF to reproduce any of them.
        if (mod.ModType != ResolvedModifier::Type::Volume)
        {
            outRules.clear();
            outConditions.clear();
            return false;
        }
        // A global volume resolves to Rectangle and is handled by scope, never by footprint; any
        // other spline-shaped volume needs the SDF the kernel does not have.
        if (!mod.GlobalScope && mod.Shape == Components::TerrainModifierShape::Spline)
        {
            outRules.clear();
            outConditions.clear();
            return false;
        }
        for (const auto& fx : mod.Effects)
        {
            if (fx.EffectKind == ResolvedEffect::Kind::PaintLayer)
            {
                outRules.clear();
                outConditions.clear();
                return false;
            }
            if (fx.EffectKind != ResolvedEffect::Kind::Rules)
                continue; // a height effect on the same volume; the splat pass ignores it
            // Claim masking is a CPU-side accumulate ACROSS the modifier stack —
            // ownership folded in at each claiming volume's own slot — and the
            // kernel evaluates one rule row per texel with no such buffer to
            // read. Refused rather than packed, mirroring the height packer's
            // refusal of a pool: a packed claim-respecting block would paint
            // straight through claimed ground on the GPU and stop at it on the
            // CPU, and the settle re-splat would then disagree with the frame
            // the author was looking at.
            //
            // Checked ahead of the empty-row early-out below, so the refusal does
            // not depend on whether this particular block happens to carry rows.
            if (fx.Rules.RespectClaims)
            {
                outRules.clear();
                outConditions.clear();
                return false;
            }
            if (fx.Rules.Rules == nullptr || fx.Rules.RuleCount == 0)
                continue; // mirrors applyRules' own early-out for an empty row set

            // Counts are already capped at the gather (ClampRuleCountsToCaps, which is where the
            // author hears about it); the mins here are a backstop that agrees whenever it did.
            const uint32 ruleCount =
                std::min<uint32>(fx.Rules.RuleCount, Components::kMaxTerrainSurfaceRules);
            for (uint32 r = 0; r < ruleCount; ++r)
            {
                const Components::TerrainSurfaceRule& rule = fx.Rules.Rules[r];

                SurfaceRuleGpu g{};
                // The same clamp applyRules' clampLayer applies. Silent here because the CPU
                // re-splat at settle runs the same rows through the warning path.
                g.MaterialSlot = std::min<uint32>(rule.MaterialSlot,
                                                  Terrain::kMaxTerrainMaterialLayers - 1u);
                g.Strength = rule.Strength;
                g.Replace = rule.Replace ? 1u : 0u;
                g.ConditionCount = std::min<uint32>(rule.ConditionCount,
                                                    Components::kMaxTerrainRuleConditions);
                g.ConditionBase = static_cast<uint32>(outConditions.size());
                g.Shape = static_cast<uint32>(
                    mod.GlobalScope
                        ? SurfaceRuleGpuShape::Global
                        : (mod.Shape == Components::TerrainModifierShape::Circle
                               ? SurfaceRuleGpuShape::Circle
                               : SurfaceRuleGpuShape::Rectangle));
                g.CenterX = mod.Position.x;
                g.CenterZ = mod.Position.z;
                g.Yaw = mod.YawRadians;
                g.Radius = mod.Radius;
                g.RectHalfX = mod.RectHalfX;
                g.RectHalfZ = mod.RectHalfZ;
                g.Falloff = mod.Falloff;
                g.FalloffInward = mod.FalloffInward;
                g.VolumeWeight = mod.Weight;
                PackOwnFrame(mod, g);

                for (uint32 c = 0; c < g.ConditionCount; ++c)
                {
                    const Components::TerrainRuleCondition& cond = rule.Conditions[c];
                    SurfaceRuleConditionGpu cg{};
                    cg.Kind = static_cast<uint32>(cond.Kind);
                    cg.Curve = static_cast<uint32>(cond.FalloffCurve);
                    cg.Min = cond.Min;
                    cg.Max = cond.Max;
                    cg.Feather = cond.Feather;
                    cg.NoiseFrequency = cond.NoiseFrequency;
                    cg.NoiseSeed = cond.NoiseSeed;
                    outConditions.push_back(cg);
                }
                outRules.push_back(g);
            }
        }
    }
    return true;
}

SplatTexelLattice MakeGridSplatLattice(float32 originX, float32 originZ, const Mathematics::WorldPosition& exactOrigin,
                                       float32 worldSizeX, float32 worldSizeZ, uint32 width, uint32 height)
{
    SplatTexelLattice lattice;
    if (width == 0u || height == 0u)
        return lattice;
    lattice.SpacingX = worldSizeX / static_cast<float32>(width - 1u);
    lattice.SpacingZ = worldSizeZ / static_cast<float32>(height - 1u);
    lattice.WorldX.resize(width);
    lattice.WorldZ.resize(height);
    for (uint32 x = 0; x < width; ++x)
        lattice.WorldX[x] = originX + static_cast<float32>(x) * lattice.SpacingX;
    for (uint32 z = 0; z < height; ++z)
        lattice.WorldZ[z] = originZ + static_cast<float32>(z) * lattice.SpacingZ;
    lattice.ExactX = ExactGridPositions(exactOrigin.X, lattice.SpacingX, width);
    lattice.ExactZ = ExactGridPositions(exactOrigin.Z, lattice.SpacingZ, height);
    return lattice;
}

namespace
{
// The splat lattice of a width x height splat on tile `coord` of `tiled`, in its bake frame and exact.
SplatTexelLattice TileSplatLattice(const TiledTerrainData& tiled, TileCoord coord, uint32 width, uint32 height)
{
    const float32 tileSize = tiled.Config.TileWorldSize;
    return MakeGridSplatLattice(TileWorldOrigin(tiled.BakeFrame().CornerX(), coord.X, tileSize),
                                TileWorldOrigin(tiled.BakeFrame().CornerZ(), coord.Z, tileSize),
                                ExactTileCorner(tiled.BakeFrame().ExactCorner(), tileSize, coord),
                                tileSize, tileSize, width, height);
}

// The entry that evaluates texel (sx, sz) of `lattice` for `mod`, and the texel's position in that entry's frame. A
// modifier whose texels all lie in the near band (`texelsInBand`) evaluates each at its frame value.
const ResolvedModifier& TexelFrameOf(const ResolvedModifier& mod, const SplatTexelLattice& lattice, bool texelsInBand,
                                     int32 sx, int32 sz, float32& outX, float32& outZ)
{
    const float32 frameX = lattice.WorldX[static_cast<std::size_t>(sx)];
    const float32 frameZ = lattice.WorldZ[static_cast<std::size_t>(sz)];
    if (texelsInBand)
    {
        outX = frameX;
        outZ = frameZ;
        return mod;
    }
    return SampleFrameOf(mod, frameX, frameZ, lattice.ExactX[static_cast<std::size_t>(sx)],
                         lattice.ExactZ[static_cast<std::size_t>(sz)], outX, outZ);
}
} // namespace

uint64 TerrainModifierSystem::ApplySplatModifiers(std::vector<uint8>& splatmap,
                                                 uint32 splatmapWidth, uint32 splatmapHeight,
                                                 const SurfaceRuleHeights& ruleHeights,
                                                 const SplatTexelLattice& lattice,
                                                 float32 heightScale,
                                                 const std::vector<ResolvedModifier>& modifiers,
                                                 int32 regionMinX, int32 regionMinZ,
                                                 int32 regionMaxX, int32 regionMaxZ,
                                                 RuleRowWeights& rowWeights,
                                                 BakeWarningLatch& layerClampWarnings,
                                                 BakeWarningLatch& unaddressableRulesWarnings)
{
    if (splatmap.empty())
        return 0u;

    const uint32 w = splatmapWidth;
    const uint32 h = splatmapHeight;
    if (w == 0 || h == 0)
        return 0u;

    assert(lattice.WorldX.size() == w && lattice.WorldZ.size() == h && lattice.ExactX.size() == w &&
           lattice.ExactZ.size() == h);
    const float32 spacingX = lattice.SpacingX;
    const float32 spacingZ = lattice.SpacingZ;

    // ---- Ground claims, on the SPLAT's own grid --------------------------------
    //
    // Evaluated here rather than borrowed from the height pass: the claim field is
    // a function of (modifier set, world XZ), and the splat grid and the
    // heightfield grid are not guaranteed to be the same size — the rules path
    // already checks exactly that and disables rules alone when they differ.
    //
    // Local to this call, like the height pass's: ApplySplatModifiers runs per
    // tile and tiles bake across job workers, so anything held on the system
    // would be shared mutable state between them. Allocated only when a claim is
    // actually authored, so a scene without one pays nothing.
    const int32 claimMinX = std::max(0, regionMinX);
    const int32 claimMinZ = std::max(0, regionMinZ);
    const int32 claimMaxX = std::min(static_cast<int32>(w - 1), regionMaxX);
    const int32 claimMaxZ = std::min(static_cast<int32>(h - 1), regionMaxZ);
    const bool claimRegionEmpty = claimMinX > claimMaxX || claimMinZ > claimMaxZ;

    // Surface rules measure `ruleHeights` under the region. Paint needs none of it, so heights that
    // do not cover the region disable rules alone rather than dropping the whole pass.
    const Terrain::HeightfieldData* ruleField = ruleHeights.Field;
    const bool rulesAddressable =
        ruleField != nullptr && ruleHeights.Lattice != nullptr &&
        ruleHeights.Lattice->WorldX.size() == ruleField->GetWidth() &&
        ruleHeights.Lattice->WorldZ.size() == ruleField->GetHeight() &&
        (claimRegionEmpty ||
         (claimMinX + ruleHeights.SplatX >= 0 && claimMinZ + ruleHeights.SplatZ >= 0 &&
          claimMaxX + ruleHeights.SplatX < static_cast<int32>(ruleField->GetWidth()) &&
          claimMaxZ + ruleHeights.SplatZ < static_cast<int32>(ruleField->GetHeight())));

    std::vector<float32> claim;
    if (!claimRegionEmpty
        && std::any_of(modifiers.begin(), modifiers.end(), [](const ResolvedModifier& m) {
               return m.ModType == ResolvedModifier::Type::Volume
                   && ModifierHasKind(m, ResolvedEffect::Kind::GroundClaim);
           }))
    {
        claim.assign(static_cast<std::size_t>(claimMaxX - claimMinX + 1)
                         * static_cast<std::size_t>(claimMaxZ - claimMinZ + 1),
                     0.0f);
    }
    const int32 claimWidth = claimMaxX - claimMinX + 1;
    const auto claimIndex = [&](int32 sx, int32 sz) {
        return static_cast<std::size_t>(sz - claimMinZ) * static_cast<std::size_t>(claimWidth)
             + static_cast<std::size_t>(sx - claimMinX);
    };
    // 1 where nothing is owned, or where this effect does not defer. Exactly
    // 1.0f, so an effect that ignores claims multiplies by a value that changes
    // no bits and composites byte-identically to the unmasked path.
    const auto claimMaskAt = [&](bool respectClaims, int32 sx, int32 sz) {
        return (respectClaims && !claim.empty()) ? 1.0f - claim[claimIndex(sx, sz)] : 1.0f;
    };

    // Out of range clamps to the last channel and says so. Skipping instead would drop the
    // WHOLE modifier, so a hand-edited or scripted scene got a silently inert paint stroke
    // with nothing in the log to explain it.
    auto clampLayer = [&](uint32 layerIdx, const char* what) {
        if (layerIdx < Terrain::kMaxTerrainMaterialLayers)
            return layerIdx;
        if (layerClampWarnings.First(layerIdx))
        {
            Logger::Log::Warning(
                "Terrain.Paint layer index {} is out of range (max {}); clamping. Check the "
                "{} setting.",
                layerIdx, Terrain::kMaxTerrainMaterialLayers - 1u, what);
        }
        return Terrain::kMaxTerrainMaterialLayers - 1u;
    };

    uint64 measuredSamples = 0;
    for (const auto& mod : modifiers)
    {
        const bool isPaintZone = (mod.ModType == ResolvedModifier::Type::PaintZone);
        const bool isVolume = (mod.ModType == ResolvedModifier::Type::Volume);
        // A claim-only volume writes no splat and would otherwise be skipped
        // here — but its ownership has to reach the buffer at ITS slot, or a
        // claim would only ever hold back effects on volumes that happen to
        // paint as well.
        const bool volumeClaims =
            isVolume && !claim.empty() && ModifierHasKind(mod, ResolvedEffect::Kind::GroundClaim);
        if (!isPaintZone && !(isVolume && (mod.TouchesSplat() || volumeClaims)))
            continue;

        // Paint-zone mask basis: the zone's turn into zone-local, map the rect
        // onto [0,1] mask UV (same convention as the sculpt payload).
        const bool zoneHasMask = isPaintZone && mod.ZoneTexels.IsLoaded()
            && mod.ZoneTexels.Width() > 0 && mod.ZoneTexels.Height() > 0;
        Mathematics::YawRotation zoneTurn;
        float32 zoneInvExtX = 0.0f;
        float32 zoneInvExtZ = 0.0f;
        if (zoneHasMask)
        {
            zoneTurn = Mathematics::YawRotation::FromRadians(mod.YawRadians);
            zoneInvExtX = mod.RectHalfX > 0.0f ? 1.0f / mod.RectHalfX : 0.0f;
            zoneInvExtZ = mod.RectHalfZ > 0.0f ? 1.0f / mod.RectHalfZ : 0.0f;
        }
        // A paint zone with no resident mask paints nothing (unlike stamps,
        // there is no flat-white fallback — an empty mask means "not authored").
        if (isPaintZone && !zoneHasMask)
            continue;

        // Clamp to the bake region: only region texels were regenerated from
        // the fresh heightfield — painting outside would double-apply.
        const int32 minSX = std::max({0, regionMinX,
                                      ModifierSampleIndex(mod.BoundsMinX, lattice.WorldX.front(), spacingX)});
        const int32 minSZ = std::max({0, regionMinZ,
                                      ModifierSampleIndex(mod.BoundsMinZ, lattice.WorldZ.front(), spacingZ)});
        const int32 maxSX = std::min({static_cast<int32>(w - 1), regionMaxX,
                                      ModifierSampleIndex(mod.BoundsMaxX, lattice.WorldX.front(), spacingX) + 1});
        const int32 maxSZ = std::min({static_cast<int32>(h - 1), regionMaxZ,
                                      ModifierSampleIndex(mod.BoundsMaxZ, lattice.WorldZ.front(), spacingZ) + 1});

        if (minSX > maxSX || minSZ > maxSZ)
            continue;

        // A modifier whose texels all lie in the near band evaluates each at its frame value, with no test per
        // texel. Past the band a texel evaluates the modifier in its own frame (SampleFrameOf).
        const bool texelsInBand =
            BoxInNearBand(lattice.WorldX[static_cast<std::size_t>(minSX)], lattice.WorldZ[static_cast<std::size_t>(minSZ)],
                          lattice.WorldX[static_cast<std::size_t>(maxSX)], lattice.WorldZ[static_cast<std::size_t>(maxSZ)]);

        // Fold this volume's ownership into the claim buffer at its own slot, so
        // effects that apply AFTER it stop at it and effects before it do not.
        auto accumulateClaim = [&](float32 strength) {
            for (int32 sz = minSZ; sz <= maxSZ; ++sz)
            {
                for (int32 sx = minSX; sx <= maxSX; ++sx)
                {
                    float32 worldX = 0.0f;
                    float32 worldZ = 0.0f;
                    const ResolvedModifier& evaluated =
                        TexelFrameOf(mod, lattice, texelsInBand, sx, sz, worldX, worldZ);
                    const float32 weight = ComputeWeight(evaluated, worldX, worldZ);
                    if (weight <= 0.0f)
                        continue;
                    AccumulateGroundClaim(claim[claimIndex(sx, sz)], strength, weight);
                }
            }
        };

        // One paint write over the modifier's clamped region.
        auto applyPaint = [&](uint32 layerIdx, float32 strength, bool replace,
                              bool respectClaims) {
            for (int32 sz = minSZ; sz <= maxSZ; ++sz)
            {
                for (int32 sx = minSX; sx <= maxSX; ++sx)
                {
                    float32 worldX = 0.0f;
                    float32 worldZ = 0.0f;
                    const ResolvedModifier& evaluated =
                        TexelFrameOf(mod, lattice, texelsInBand, sx, sz, worldX, worldZ);
                    // Claimed ground keeps what the claimant painted: masked to
                    // zero, the weight composites nothing and the texel is left
                    // exactly as it was.
                    float32 weight = ComputeWeight(evaluated, worldX, worldZ) * strength
                                   * claimMaskAt(respectClaims, sx, sz);
                    if (zoneHasMask)
                    {
                        const Mathematics::Vector2 local =
                            zoneTurn.ToLocal(worldX - evaluated.Position.x, worldZ - evaluated.Position.z);
                        weight *= mod.ZoneTexels.SampleMask(
                            0.5f + 0.5f * local.x * zoneInvExtX,
                            0.5f + 0.5f * local.y * zoneInvExtZ);
                    }
                    if (weight <= 0.0f)
                        continue;

                    CompositeSplatTexel(&splatmap[(static_cast<size_t>(sz) * w + sx) * 4],
                                        layerIdx, weight, replace);
                }
            }
        };

        // One rules effect over the same region: each texel measured once, then
        // every row composited in authored order.
        auto applyRules = [&](const ModifierSurfaceRulesParams& rules) {
            if (rules.RuleCount == 0)
                return;
            if (!rulesAddressable)
            {
                const uint32 fieldW = ruleField ? ruleField->GetWidth() : 0u;
                const uint32 fieldH = ruleField ? ruleField->GetHeight() : 0u;
                if (unaddressableRulesWarnings.First(HashCombine(HashCombine(HashCombine(w, h), fieldW), fieldH)))
                {
                    Logger::Log::Warning(
                        "Terrain.SurfaceRules splatmap is {}x{} but the heights the rules measure are {}x{}; "
                        "the rules cannot measure slope or height and are SKIPPED for this bake.",
                        w, h, fieldW, fieldH);
                }
                return;
            }

            // The box reaches past the area's edge, so the rows composite over the area grown by its radius.
            const int32 reachX = static_cast<int32>(SurfaceRuleBorderRadius(spacingX));
            const int32 reachZ = static_cast<int32>(SurfaceRuleBorderRadius(spacingZ));
            const int32 rulesMinX = std::max({0, regionMinX, minSX - reachX});
            const int32 rulesMinZ = std::max({0, regionMinZ, minSZ - reachZ});
            const int32 rulesMaxX = std::min({static_cast<int32>(w - 1), regionMaxX, maxSX + reachX});
            const int32 rulesMaxZ = std::min({static_cast<int32>(h - 1), regionMaxZ, maxSZ + reachZ});
            const uint32 ruleCount = std::min(rules.RuleCount, Components::kMaxTerrainSurfaceRules);
            rowWeights.Begin(std::span<const Components::TerrainSurfaceRule>(rules.Rules, ruleCount), ruleHeights,
                             heightScale, rulesMinX, rulesMinZ, rulesMaxX, rulesMaxZ, &mod);
            measuredSamples += rowWeights.MeasuredSamples();
            // The weights of each rule on the texel row, from rulesMinX; null where none is above 0.
            std::array<const float32*, Components::kMaxTerrainSurfaceRules> ruleRow{};
            while (rowWeights.NextRow())
            {
                const int32 sz = rowWeights.RowZ();
                bool anyRule = false;
                for (uint32 r = 0; r < ruleCount; ++r)
                {
                    const std::span<const float32> row = rowWeights.Row(r);
                    ruleRow[r] = row.empty() ? nullptr : row.data();
                    anyRule = anyRule || !row.empty();
                }
                if (!anyRule)
                    continue;
                for (int32 sx = rulesMinX; sx <= rulesMaxX; ++sx)
                {
                    // The claim mask is per texel: every row's weight is scaled by it once.
                    const float32 claimMask = claimMaskAt(rules.RespectClaims, sx, sz);
                    if (claimMask <= 0.0f)
                        continue;

                    uint8* pixel = &splatmap[(static_cast<size_t>(sz) * w + sx) * 4];
                    const std::size_t column = static_cast<std::size_t>(sx - rulesMinX);
                    for (uint32 r = 0; r < ruleCount; ++r)
                    {
                        if (ruleRow[r] == nullptr)
                            continue;
                        const Components::TerrainSurfaceRule& rule = rules.Rules[r];
                        const float32 weight = ruleRow[r][column] * claimMask;
                        if (weight <= 0.0f)
                            continue;
                        CompositeSplatTexel(pixel, clampLayer(rule.MaterialSlot, "rule's Material"),
                                            weight, rule.Replace);
                    }
                }
            }
        };

        if (isVolume)
        {
            // Stack order is the whole point: a rules row and a paint stroke on
            // one volume composite in the order the inspector shows them — and a
            // claim on the same volume takes effect for the effects stacked
            // above it, exactly as it does on the height side.
            for (const auto& fx : mod.Effects)
            {
                if (fx.EffectKind == ResolvedEffect::Kind::GroundClaim)
                {
                    if (!claim.empty())
                        accumulateClaim(fx.GroundClaim.Strength);
                }
                else if (fx.EffectKind == ResolvedEffect::Kind::PaintLayer)
                    applyPaint(clampLayer(fx.PaintLayer.LayerIndex, "paint modifier's Layer"),
                               fx.PaintLayer.Strength, fx.PaintLayer.Replace,
                               fx.PaintLayer.RespectClaims);
                else if (fx.EffectKind == ResolvedEffect::Kind::Rules)
                    applyRules(fx.Rules);
            }
        }
        else // PaintZone
        {
            // Zones accumulate + renormalize (PaintLayer math).
            applyPaint(clampLayer(mod.PaintZone.LayerIndex, "paint zone's Layer"),
                       mod.PaintZone.Strength, false, /*respectClaims=*/false);
        }
    }

    if (claimRegionEmpty)
        return measuredSamples;
    for (int32 sz = claimMinZ; sz <= claimMaxZ; ++sz)
        for (int32 sx = claimMinX; sx <= claimMaxX; ++sx)
            FillSplatRemainder(&splatmap[(static_cast<size_t>(sz) * w + sx) * 4]);
    return measuredSamples;
}

void TerrainModifierSystem::ComposeTileHeights(Terrain::HeightfieldData& field,
                                               const TiledTerrainConfig& config,
                                               float32 terrainWorldOriginX,
                                               float32 terrainWorldOriginZ,
                                               float32 noiseAnchorX,
                                               float32 noiseAnchorZ,
                                               float32 tileWorldOriginX,
                                               float32 tileWorldOriginZ,
                                               const Mathematics::WorldPosition& exactTileOrigin,
                                               float32 heightScale, float32 terrainOriginY,
                                               const std::vector<ResolvedModifier>& modifiers,
                                               int32 minX, int32 minZ, int32 maxX, int32 maxZ)
{
    const float32 tileWorldSize = config.TileWorldSize;
    FillTiledBaseRegion(field, config, terrainWorldOriginX, terrainWorldOriginZ, noiseAnchorX, noiseAnchorZ,
                        tileWorldOriginX, tileWorldOriginZ, tileWorldSize, tileWorldSize,
                        minX, minZ, maxX, maxZ, 0.0f);
    ApplyHeightModifiers(field, tileWorldSize, tileWorldSize, heightScale, tileWorldOriginX,
                         terrainOriginY, tileWorldOriginZ, exactTileOrigin, modifiers, minX, minZ, maxX, maxZ);
}

bool TerrainModifierSystem::ComposeTiledGroundBlock(const TiledTerrainData& tiled,
                                                    float32 heightScale, float32 terrainOriginY,
                                                    int64 firstLatticeX, int64 firstLatticeZ,
                                                    uint32 countX, uint32 countZ,
                                                    std::vector<float32>& outNormalized) const
{
    uint64 composedSamples = 0;
    outNormalized.resize(static_cast<std::size_t>(countX) * countZ);
    return BuildLatticeBlock(tiled.GetPlacement(), /*bakedTiles*/ nullptr, heightScale, terrainOriginY,
                             StackInFrameOf(tiled)->AppliedModifiers, firstLatticeX, firstLatticeZ, countX, countZ, TileCoord{},
                             nullptr, outNormalized, composedSamples);
}

uint32 TerrainModifierSystem::ComposedRangeStride(const TiledTerrainConfig& config)
{
    const uint32 intervalsX = std::max(config.TileConfig.HeightmapWidth, 2u) - 1u;
    const uint32 intervalsZ = std::max(config.TileConfig.HeightmapHeight, 2u) - 1u;
    const uint64 longerSide = std::max(static_cast<uint64>(config.TilesPerAxisX) * intervalsX,
                                       static_cast<uint64>(config.TilesPerAxisZ) * intervalsZ);
    uint32 stride = 1;
    while (longerSide / stride > kComposedRangeSamplesPerSide && intervalsX % (2u * stride) == 0u &&
           intervalsZ % (2u * stride) == 0u)
        stride *= 2u;
    return stride;
}

void TerrainModifierSystem::ComposeGridTileRanges(const TiledTerrainPlacement& placement, float32 heightScale,
                                                  float32 terrainOriginY,
                                                  const std::vector<ResolvedModifier>& modifiers, uint32 stride,
                                                  std::size_t firstTile, std::size_t endTile,
                                                  std::span<TerrainHeightRange> outTileRanges)
{
    const TiledTerrainConfig& config = placement.Config;
    const uint32 countX = (config.TileConfig.HeightmapWidth - 1u) / stride + 1u;
    const uint32 countZ = (config.TileConfig.HeightmapHeight - 1u) / stride + 1u;
    const float32 tileSize = config.TileWorldSize;
    // The spacing of both steps comes from the field's size, so a field of every stride-th sample over the tile's
    // extent holds the tile bake's values at those samples.
    Terrain::HeightfieldData grid;
    grid.Resize(countX, countZ, 0.0f);
    for (std::size_t tile = firstTile; tile < endTile; ++tile)
    {
        const TileCoord coord{static_cast<int32>(tile % config.TilesPerAxisX),
                              static_cast<int32>(tile / config.TilesPerAxisX)};
        ComposeTileHeights(grid, config, placement.WorldOriginX, placement.WorldOriginZ, placement.NoiseAnchorX,
                           placement.NoiseAnchorZ, TileWorldOrigin(placement.WorldOriginX, coord.X, tileSize),
                           TileWorldOrigin(placement.WorldOriginZ, coord.Z, tileSize),
                           ExactTileCorner(placement.ExactCorner, tileSize, coord), heightScale, terrainOriginY,
                           modifiers, 0, 0, static_cast<int32>(countX) - 1, static_cast<int32>(countZ) - 1);
        const std::span<const float32> samples(grid.GetRawSamples(), static_cast<std::size_t>(countX) * countZ);
        const auto [lowest, highest] = std::minmax_element(samples.begin(), samples.end());
        outTileRanges[tile] = {*lowest, *highest};
    }
}

std::optional<TerrainHeightRange> TerrainModifierSystem::ComposedNormalizedRange(
    const TiledTerrainPlacement& placement, float32 heightScale, float32 terrainOriginY,
    const std::vector<ResolvedModifier>& modifiers, JobSystem::WorkStealingThreadPool* pool)
{
    const TiledTerrainConfig& config = placement.Config;
    const std::size_t tileCount = static_cast<std::size_t>(config.TilesPerAxisX) * config.TilesPerAxisZ;
    if (tileCount == 0 || config.TileConfig.HeightmapWidth < 2u || config.TileConfig.HeightmapHeight < 2u ||
        !(config.TileWorldSize > 0.0f))
        return std::nullopt;
    const uint32 stride = ComposedRangeStride(config);
    std::vector<TerrainHeightRange> tileRanges(tileCount);
    JobSystem::ParallelFor(
        pool, tileCount,
        [&](std::size_t firstTile, std::size_t endTile) {
            ComposeGridTileRanges(placement, heightScale, terrainOriginY, modifiers, stride, firstTile, endTile,
                                  tileRanges);
        },
        1);
    // Min and max are exact, so the order of the tiles and of the threads cannot change the result.
    TerrainHeightRange range = tileRanges.front();
    for (const TerrainHeightRange& tile : tileRanges)
        range = {std::min(range.Min, tile.Min), std::max(range.Max, tile.Max)};
    return range;
}

uint64 TerrainModifierSystem::ComposedGroundKeyOf(uint64 terrainStateHash) const
{
    uint64 key = terrainStateHash;
    for (const ResolvedModifier& mod : m_Stack->AppliedModifiers)
        if (!mod.IsSplatOnlyModifier())
            key = HashCombine(key, HashModifierState(mod));
    return key == 0 ? 1 : key;
}

bool TerrainModifierSystem::EvaluateFirstComposedRange(ECS::World& world, TerrainService& terrainService,
                                                       ECS::EntityHandle entity, const Components::Terrain& terrain,
                                                       const Components::WorldTransform& worldXf)
{
    TiledTerrainData* tiled = terrainService.GetTiledTerrainData(
        TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
    if (!tiled || tiled->ComposedGroundKey != 0)
        return false;
    const float32 originY = (worldXf.GetPosition() - Mathematics::WorldPosition{}).y;
    if (const std::optional<TerrainHeightRange> range =
            ComposedNormalizedRange(tiled->GetPlacement(), terrain.HeightScale, originY,
                                    StackInFrameOf(*tiled)->AppliedModifiers, m_JobPool))
        tiled->ComposedGroundNormalizedRange = *range;
    tiled->ComposedGroundKey = ComposedGroundKeyOf(TerrainStateHashOf(world, terrainService, entity, terrain, worldXf));
    tiled->ComposedGroundRequestedKey = tiled->ComposedGroundKey;
    return true;
}

void TerrainModifierSystem::RequestComposedRange(TiledTerrainData& tiled, TiledTerrainHandle handle,
                                                 float32 heightScale, float32 terrainOriginY, uint64 key)
{
    tiled.ComposedGroundRequestedKey = key;
    const TiledTerrainPlacement placement = tiled.GetPlacement();
    const std::shared_ptr<const ModifierStack> stack = StackInFrameOf(tiled);
    if (!m_JobPool)
    {
        if (const std::optional<TerrainHeightRange> range =
                ComposedNormalizedRange(placement, heightScale, terrainOriginY, stack->AppliedModifiers, nullptr))
            tiled.ComposedGroundNormalizedRange = *range;
        tiled.ComposedGroundKey = key;
        return;
    }
    JobSystem::WorkStealingThreadPool* pool = m_JobPool;
    const uint64 jobKey = (static_cast<uint64>(handle.Index) << 32) | handle.Generation;
    m_ComposedRanges.Request(*pool, jobKey, [placement, stack, heightScale, terrainOriginY, key, handle, pool] {
        return ComposedRangeJobs::Job([placement, stack, heightScale, terrainOriginY, key, handle,
                                       pool](const std::atomic<bool>&) {
            return ComposedRangeResult{handle, key,
                                       ComposedNormalizedRange(placement, heightScale, terrainOriginY,
                                                               stack->AppliedModifiers, pool)};
        });
    });
}

void TerrainModifierSystem::DeliverComposedRange(TerrainService& terrainService, ComposedRangeResult&& result)
{
    // The jobs of one set run in request order, so a finished range is never older than the one it replaces. A set
    // made again since the request takes nothing; the requested key decides only whether to ask again.
    TiledTerrainData* tiled = terrainService.GetTiledTerrainData(result.Handle);
    if (!tiled)
        return;
    if (result.Range)
        tiled->ComposedGroundNormalizedRange = *result.Range;
    tiled->ComposedGroundKey = result.Key;
}

void TerrainModifierSystem::WaitForComposedRangesForTests()
{
    m_ComposedRanges.WaitForRunningJobsForTests();
}

uint32 TerrainModifierSystem::EvaluateFirstComposedRanges(ECS::World& world, TerrainService& terrainService)
{
    uint32 evaluated = 0;
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle entity, const Components::Terrain& terrain, const Components::WorldTransform& worldXf) {
            evaluated += EvaluateFirstComposedRange(world, terrainService, entity, terrain, worldXf) ? 1u : 0u;
        });
    return evaluated;
}

bool TerrainModifierSystem::BuildLatticeBlock(const TiledTerrainPlacement& placement,
                                              const TiledTerrainData* bakedTiles, float32 heightScale,
                                              float32 terrainOriginY,
                                              const std::vector<ResolvedModifier>& modifiers,
                                              int64 firstLatticeX, int64 firstLatticeZ, uint32 countX,
                                              uint32 countZ, TileCoord heldCoord,
                                              const Terrain::HeightfieldData* heldHeights,
                                              std::span<float32> outNormalized,
                                              uint64& outComposedSamples)
{
    outComposedSamples = 0;
    const uint32 tileW = placement.Config.TileConfig.HeightmapWidth;
    const uint32 tileH = placement.Config.TileConfig.HeightmapHeight;
    const float32 tileSize = placement.Config.TileWorldSize;
    if (tileW < 2u || tileH < 2u || !(tileSize > 0.0f) || countX == 0u || countZ == 0u)
        return false;

    // Adjacent tiles SHARE their edge sample, so the global lattice advances by
    // (dim - 1) per tile: global index g sits on tile g / interior at in-tile
    // index g % interior. A g exactly on a seam resolves to the lower tile's last
    // sample or the upper tile's first; both name the same world position, and the
    // base and the modifier stack both read world position, so they agree.
    const int64 interiorX = static_cast<int64>(tileW) - 1;
    const int64 interiorZ = static_cast<int64>(tileH) - 1;
    const auto floorDiv = [](int64 a, int64 b) -> int64
    {
        return a >= 0 ? a / b : -(((-a) + b - 1) / b);
    };

    assert(outNormalized.size() == static_cast<std::size_t>(countX) * countZ);
    std::fill(outNormalized.begin(), outNormalized.end(), 0.0f);

    const int64 lastLatticeX = firstLatticeX + static_cast<int64>(countX) - 1;
    const int64 lastLatticeZ = firstLatticeZ + static_cast<int64>(countZ) - 1;
    // Start one tile LOW on each axis: a block beginning exactly on a seam divides
    // to the upper tile, but that sample is also the lower tile's last column — and
    // when the upper tile is off the grid (a block starting on the terrain's far
    // edge) the lower one is the only tile that holds it. The sub-rect clamp below
    // rejects any tile that turns out not to overlap, so the extra step costs
    // nothing but removes the edge case.
    const int64 firstTileX = floorDiv(firstLatticeX, interiorX) - 1;
    const int64 lastTileX = floorDiv(lastLatticeX, interiorX);
    const int64 firstTileZ = floorDiv(firstLatticeZ, interiorZ) - 1;
    const int64 lastTileZ = floorDiv(lastLatticeZ, interiorZ);

    // One scratch tile, reused, made at the first tile the block composes. The composition needs
    // the tile's FULL dimensions even when only a sub-rect is filled: both steps derive their spacing
    // from tileSize / (dim - 1), so a smaller grid would sample a different lattice.
    Terrain::HeightfieldData scratch;

    for (int64 tz = firstTileZ; tz <= lastTileZ; ++tz)
    {
        if (tz < 0 || tz >= static_cast<int64>(placement.Config.TilesPerAxisZ))
            continue;
        for (int64 tx = firstTileX; tx <= lastTileX; ++tx)
        {
            if (tx < 0 || tx >= static_cast<int64>(placement.Config.TilesPerAxisX))
                continue;

            // The block's slice of this tile, in the tile's own sample indices.
            const int64 tileFirstGlobalX = tx * interiorX;
            const int64 tileFirstGlobalZ = tz * interiorZ;
            const int32 minIx = static_cast<int32>(
                std::max<int64>(0, firstLatticeX - tileFirstGlobalX));
            const int32 maxIx = static_cast<int32>(
                std::min<int64>(interiorX, lastLatticeX - tileFirstGlobalX));
            const int32 minIz = static_cast<int32>(
                std::max<int64>(0, firstLatticeZ - tileFirstGlobalZ));
            const int32 maxIz = static_cast<int32>(
                std::min<int64>(interiorZ, lastLatticeZ - tileFirstGlobalZ));
            if (minIx > maxIx || minIz > maxIz)
                continue;

            // A resident tile the bake applied the modifiers to holds this composition already:
            // the bake ran the same ComposeTileHeights over it.
            const Terrain::HeightfieldData* heights = nullptr;
            const TileCoord coord{static_cast<int32>(tx), static_cast<int32>(tz)};
            if (heldHeights && heldCoord == coord)
                heights = heldHeights;
            else if (bakedTiles)
                heights = BakedTileHeights(*bakedTiles, coord);
            if (!heights)
            {
                if (scratch.GetWidth() != tileW || scratch.GetHeight() != tileH)
                    scratch.Resize(tileW, tileH, 0.0f);
                const float32 tileOriginX = TileWorldOrigin(placement.WorldOriginX, coord.X, tileSize);
                const float32 tileOriginZ = TileWorldOrigin(placement.WorldOriginZ, coord.Z, tileSize);

                // The tile bake's own function. A pass clamped to the sub-rect equals a full pass
                // inside it, because each sample resolves on its own world position.
                ComposeTileHeights(scratch, placement.Config, placement.WorldOriginX, placement.WorldOriginZ,
                                   placement.NoiseAnchorX, placement.NoiseAnchorZ, tileOriginX, tileOriginZ,
                                   ExactTileCorner(placement.ExactCorner, tileSize, coord),
                                   heightScale, terrainOriginY, modifiers, minIx,
                                   minIz, maxIx, maxIz);
                heights = &scratch;
                outComposedSamples +=
                    static_cast<uint64>(maxIx - minIx + 1) * static_cast<uint64>(maxIz - minIz + 1);
            }

            const std::size_t rowSamples = static_cast<std::size_t>(maxIx - minIx + 1);
            const int64 outX = tileFirstGlobalX + minIx - firstLatticeX;
            for (int32 iz = minIz; iz <= maxIz; ++iz)
            {
                const int64 outZ = tileFirstGlobalZ + iz - firstLatticeZ;
                std::memcpy(&outNormalized[static_cast<std::size_t>(outZ) * countX + static_cast<std::size_t>(outX)],
                            heights->GetRawSamples() + static_cast<std::size_t>(iz) * heights->GetWidth() +
                                static_cast<std::size_t>(minIx),
                            rowSamples * sizeof(float32));
            }
        }
    }
    return true;
}

void TerrainModifierSystem::BuildTileRuleHeights(const TiledTerrainPlacement& placement,
                                                 const TiledTerrainData* bakedTiles, TileCoord coord,
                                                 const Terrain::HeightfieldData& heights, float32 heightScale,
                                                 float32 terrainOriginY,
                                                 const std::vector<ResolvedModifier>& modifiers, int32 minX,
                                                 int32 minZ, int32 maxX, int32 maxZ, TileRuleHeights& out)
{
    GE_CPU_PROFILE_SCOPE("Terrain.SplatRuleHeights");
    out.View = SurfaceRuleHeights{};
    out.ComposedSamples = 0;
    const uint32 tileW = placement.Config.TileConfig.HeightmapWidth;
    const uint32 tileH = placement.Config.TileConfig.HeightmapHeight;
    // A splat on another grid than the tile lattice cannot be measured: the bake warns and skips the rules.
    if (tileW < 2u || tileH < 2u || heights.GetWidth() != tileW || heights.GetHeight() != tileH || minX > maxX ||
        minZ > maxZ ||
        std::none_of(modifiers.begin(), modifiers.end(), [](const ResolvedModifier& m) {
            return ModifierHasKind(m, ResolvedEffect::Kind::Rules);
        }))
        return;

    const float32 tileSize = placement.Config.TileWorldSize;
    const int64 interiorX = static_cast<int64>(tileW) - 1;
    const int64 interiorZ = static_cast<int64>(tileH) - 1;
    out.Lattice.SpacingX = tileSize / static_cast<float32>(interiorX);
    out.Lattice.SpacingZ = tileSize / static_cast<float32>(interiorZ);
    // The box's reach and the one sample past it that the slope's central difference reads.
    const int64 reachX = 1 + static_cast<int64>(SurfaceRuleBorderRadius(out.Lattice.SpacingX));
    const int64 reachZ = 1 + static_cast<int64>(SurfaceRuleBorderRadius(out.Lattice.SpacingZ));
    const int64 tileFirstX = static_cast<int64>(coord.X) * interiorX;
    const int64 tileFirstZ = static_cast<int64>(coord.Z) * interiorZ;
    const int64 firstX = std::max<int64>(0, tileFirstX + minX - reachX);
    const int64 firstZ = std::max<int64>(0, tileFirstZ + minZ - reachZ);
    const int64 lastX = std::min<int64>(static_cast<int64>(placement.Config.TilesPerAxisX) * interiorX,
                                        tileFirstX + maxX + reachX);
    const int64 lastZ = std::min<int64>(static_cast<int64>(placement.Config.TilesPerAxisZ) * interiorZ,
                                        tileFirstZ + maxZ + reachZ);
    // A window inside the tile reads the tile's own heights in place. BuildLatticeBlock gives a sample
    // on the seam after the tile to the next tile, so a window that ends on that seam is inside only
    // when no next tile exists.
    const bool insideX = firstX >= tileFirstX && (lastX < tileFirstX + interiorX ||
                                                  (lastX == tileFirstX + interiorX &&
                                                   static_cast<uint32>(coord.X) + 1u >= placement.Config.TilesPerAxisX));
    const bool insideZ = firstZ >= tileFirstZ && (lastZ < tileFirstZ + interiorZ ||
                                                  (lastZ == tileFirstZ + interiorZ &&
                                                   static_cast<uint32>(coord.Z) + 1u >= placement.Config.TilesPerAxisZ));
    if (insideX && insideZ)
    {
        // The lattice spans the tile, and only the window's positions are made: the rules read no other.
        const std::vector<float32> windowX = OwnerTilePositions(static_cast<uint32>(firstX), static_cast<uint32>(lastX), 0u,
                                                                tileW, placement.Config.TilesPerAxisX, placement.WorldOriginX, tileSize);
        const std::vector<float32> windowZ = OwnerTilePositions(static_cast<uint32>(firstZ), static_cast<uint32>(lastZ), 0u,
                                                                tileH, placement.Config.TilesPerAxisZ, placement.WorldOriginZ, tileSize);
        const std::vector<float64> exactX = OwnerTileExactPositions(static_cast<uint32>(firstX), static_cast<uint32>(lastX), 0u,
                                                                    tileW, placement.Config.TilesPerAxisX, placement.ExactCorner.X, tileSize);
        const std::vector<float64> exactZ = OwnerTileExactPositions(static_cast<uint32>(firstZ), static_cast<uint32>(lastZ), 0u,
                                                                    tileH, placement.Config.TilesPerAxisZ, placement.ExactCorner.Z, tileSize);
        out.Lattice.WorldX.assign(tileW, 0.0f);
        out.Lattice.WorldZ.assign(tileH, 0.0f);
        out.Lattice.ExactX.assign(tileW, 0.0);
        out.Lattice.ExactZ.assign(tileH, 0.0);
        std::copy(windowX.begin(), windowX.end(), out.Lattice.WorldX.begin() + (firstX - tileFirstX));
        std::copy(windowZ.begin(), windowZ.end(), out.Lattice.WorldZ.begin() + (firstZ - tileFirstZ));
        std::copy(exactX.begin(), exactX.end(), out.Lattice.ExactX.begin() + (firstX - tileFirstX));
        std::copy(exactZ.begin(), exactZ.end(), out.Lattice.ExactZ.begin() + (firstZ - tileFirstZ));
        out.View = SurfaceRuleHeights{&heights, &out.Lattice, 0, 0};
        return;
    }

    const uint32 countX = static_cast<uint32>(lastX - firstX + 1);
    const uint32 countZ = static_cast<uint32>(lastZ - firstZ + 1);
    out.Field.Resize(countX, countZ);
    if (!BuildLatticeBlock(placement, bakedTiles, heightScale, terrainOriginY, modifiers, firstX, firstZ,
                           countX, countZ, coord, &heights,
                           std::span<float32>(out.Field.GetMutableSamples(), out.Field.GetSampleCount()),
                           out.ComposedSamples))
    {
        out.Field = {};
        return;
    }
    out.Lattice.WorldX = OwnerTilePositions(static_cast<uint32>(firstX), static_cast<uint32>(lastX), 0u, tileW,
                                            placement.Config.TilesPerAxisX, placement.WorldOriginX, tileSize);
    out.Lattice.WorldZ = OwnerTilePositions(static_cast<uint32>(firstZ), static_cast<uint32>(lastZ), 0u, tileH,
                                            placement.Config.TilesPerAxisZ, placement.WorldOriginZ, tileSize);
    out.Lattice.ExactX = OwnerTileExactPositions(static_cast<uint32>(firstX), static_cast<uint32>(lastX), 0u, tileW,
                                                 placement.Config.TilesPerAxisX, placement.ExactCorner.X, tileSize);
    out.Lattice.ExactZ = OwnerTileExactPositions(static_cast<uint32>(firstZ), static_cast<uint32>(lastZ), 0u, tileH,
                                                 placement.Config.TilesPerAxisZ, placement.ExactCorner.Z, tileSize);
    out.View = SurfaceRuleHeights{&out.Field, &out.Lattice, static_cast<int32>(tileFirstX - firstX),
                                  static_cast<int32>(tileFirstZ - firstZ)};
}

void TerrainModifierSystem::BuildTileRuleHeights(const TiledTerrainData& tiled, const TerrainTileData& tile,
                                                 float32 heightScale, float32 terrainOriginY,
                                                 const std::vector<ResolvedModifier>& modifiers, int32 minX,
                                                 int32 minZ, int32 maxX, int32 maxZ, TileRuleHeights& out)
{
    // A splat on another grid than the tile lattice cannot be measured: the bake warns and skips the rules.
    if (tile.SplatmapWidth != tile.Heightfield().GetWidth() || tile.SplatmapHeight != tile.Heightfield().GetHeight())
    {
        out.View = SurfaceRuleHeights{};
        out.ComposedSamples = 0;
        return;
    }
    // A neighbor's heights are read only while the CPU bake holds them current, the rule of the height
    // page overlay. No writer runs while the bands read: TerrainExtraction (streaming, unload, readback)
    // runs after TerrainModifiers, the height pass has ended, and the splat forks join before the bake returns.
    const TiledTerrainData* bakedTiles =
        GpuHeightBakeTerrainRefusal(tiled, heightScale) != GpuHeightBakeRefusalReason::None ? &tiled : nullptr;
    BuildTileRuleHeights(tiled.GetPlacement(), bakedTiles, tile.Coord, tile.Heightfield(), heightScale, terrainOriginY,
                         modifiers, minX, minZ, maxX, maxZ, out);
}

// A coarse tile that has no rules splat yet (CoarseSplatBaked) and a heightfield to read it from.
static bool NeedsCoarseSplat(const TerrainTileData* tile)
{
    return tile != nullptr && tile->LodState == TileLodState::Coarse && !tile->CoarseSplatBaked &&
           tile->Heightfield().GetWidth() >= 2 && tile->Heightfield().GetHeight() >= 2;
}

// Sizes `splatmap` to `heights` when its size differs. A splat of the right size keeps its rows.
static void SizeSplatmapToHeights(const Terrain::HeightfieldData& heights, std::vector<uint8>& splatmap,
                                  uint32& splatmapWidth, uint32& splatmapHeight)
{
    const uint32 width = heights.GetWidth();
    const uint32 height = heights.GetHeight();
    if (splatmapWidth != width || splatmapHeight != height ||
        splatmap.size() != static_cast<std::size_t>(width) * height * 4u)
        ResetSplatmap(heights, splatmap, splatmapWidth, splatmapHeight);
}

uint64 TerrainModifierSystem::ComposeSplatRows(std::vector<uint8>& splatmap, const Terrain::HeightfieldData& heights,
                                               const SurfaceRuleHeights& ruleHeights, const SplatTexelLattice& lattice,
                                               const ModifierBakeInputs& inputs, RuleRowWeights& rowWeights,
                                               int32 minX, int32 maxX, int32 z0, int32 z1)
{
    ResetSplatmapRegion(heights, splatmap, minX, z0, maxX, z1);
    return ApplySplatModifiers(splatmap, heights.GetWidth(), heights.GetHeight(), ruleHeights, lattice,
                               inputs.HeightScale, inputs.Stack->AppliedModifiers, minX, z0, maxX, z1, rowWeights,
                               inputs.LayerClampWarnings, inputs.UnaddressableRulesWarnings);
}

const ModifierBakeInputs& TerrainModifierSystem::FrameBakeInputs(const TiledTerrainData& tiled, float32 heightScale,
                                                                 float32 terrainOriginY)
{
    FillModifierBakeInputs(tiled.GetPlacement(), heightScale, terrainOriginY, StackInFrameOf(tiled), m_FrameBakeInputs);
    return m_FrameBakeInputs;
}

void TerrainModifierSystem::EnsureTerrainFrameStacks(ECS::World& world)
{
    JobSystem::WorkStealingThreadPool* jobs = ModifierParallelBakeEnabled() ? m_JobPool : nullptr;
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [this, &world, jobs](ECS::EntityHandle, const Components::Terrain& terrain, const Components::WorldTransform& xf) {
            if (terrain.Domain == Components::TerrainDomain::Planar)
                m_StackFrames->Ensure(world, TerrainBakeFrame(xf.GetPosition(), terrain.SizeX, terrain.SizeZ).Anchor(),
                                     jobs);
        });
}

const std::shared_ptr<const ModifierStack>& TerrainModifierSystem::StackInFrameOf(const TiledTerrainData& tiled) const
{
    return m_StackFrames->Find(tiled.BakeFrame().Anchor());
}

// True when the owner of the compose cancelled it: the compose stops and leaves the tile's maps incomplete.
static bool IsComposeCancelled(const TileComposeRequest& request)
{
    return request.CancelRequested != nullptr && request.CancelRequested->load(std::memory_order_relaxed);
}

// The coord of the tile whose world corner `request` names. The lattice puts tile (x, z) at the terrain's corner plus
// x and z tile sizes.
static TileCoord TileCoordAtOrigin(const ModifierBakeInputs& inputs, const TileComposeRequest& request)
{
    const float32 tileWorldSize = inputs.Config.TileWorldSize;
    return TileCoord{static_cast<int32>(std::lround((request.TileWorldOriginX - inputs.WorldOriginX) / tileWorldSize)),
                     static_cast<int32>(std::lround((request.TileWorldOriginZ - inputs.WorldOriginZ) / tileWorldSize))};
}

void ComposeTile(const ModifierBakeInputs& inputs, const TileComposeRequest& request, ComposedTile& tile,
                 JobSystem::WorkStealingThreadPool* pool)
{
    assert(inputs.Stack != nullptr &&
           "ComposeTile needs inputs with a stack: a tiled terrain has none until its first modifier update");
    assert(!std::isnan(inputs.HeightScale) && "ComposeTile needs inputs with the terrain component's height scale");
    const std::vector<ResolvedModifier>& modifiers = inputs.Stack->AppliedModifiers;
    const float32 tileWorldSize = inputs.Config.TileWorldSize;
    const Terrain::TerrainConfig& tileConfig = inputs.Config.TileConfig;
    if (request.Heights && (tile.Heightfield.GetWidth() != tileConfig.HeightmapWidth ||
                            tile.Heightfield.GetHeight() != tileConfig.HeightmapHeight))
        tile.Heightfield.Resize(tileConfig.HeightmapWidth, tileConfig.HeightmapHeight, 0.0f);
    const uint32 width = tile.Heightfield.GetWidth();
    const uint32 height = tile.Heightfield.GetHeight();
    assert(width >= 2 && height >= 2 && "ComposeTile without the heights reads a Heightfield of at least 2 x 2 samples");
    tile.HeightBands = 0;
    tile.SplatBands = 0;
    if (IsComposeCancelled(request))
        return;
    const Mathematics::WorldPosition exactTileOrigin =
        ExactTileCorner(inputs.ExactCorner, tileWorldSize, TileCoordAtOrigin(inputs, request));
    if (request.Heights)
    {
        const BakeBandRegion whole{0, 0, static_cast<int32>(width) - 1, static_cast<int32>(height) - 1};
        tile.HeightBands = RunRowBands(
            pool, std::span<const BakeBandRegion>(&whole, 1), kBakeBandRows, ShortLastBand::Kept,
            [&inputs, &request, &tile, &modifiers, &exactTileOrigin](std::size_t, int32 minX, int32 maxX, int32 z0,
                                                                     int32 z1) {
                TerrainModifierSystem::ComposeTileHeights(
                    tile.Heightfield, inputs.Config, inputs.WorldOriginX, inputs.WorldOriginZ, inputs.NoiseAnchorX,
                    inputs.NoiseAnchorZ, request.TileWorldOriginX, request.TileWorldOriginZ, exactTileOrigin,
                    inputs.HeightScale, inputs.WorldOriginY, modifiers, minX, z0, maxX, z1);
            },
            request.CancelRequested);
        if (IsComposeCancelled(request))
            return;
        RefreshTileHeightRange(tile);
    }
    if (request.Splat)
    {
        assert((request.Coarse || (width == tileConfig.HeightmapWidth && height == tileConfig.HeightmapHeight)) &&
               "ComposeTile measures a full tile's rules on the tile lattice: give it tile-sized heights or set Coarse");
        SizeSplatmapToHeights(tile.Heightfield, tile.Splatmap, tile.SplatmapWidth, tile.SplatmapHeight);
        const BakeBandRegion rows{0, 0, static_cast<int32>(width) - 1, static_cast<int32>(height) - 1};
        const SplatTexelLattice lattice = MakeGridSplatLattice(request.TileWorldOriginX, request.TileWorldOriginZ,
                                                               exactTileOrigin, tileWorldSize, tileWorldSize, width,
                                                               height);
        // The rules read a window past the tile's edge that the compose makes from its inputs, never from a resident
        // tile. A coarse tile's rules measure only its own grid.
        TerrainModifierSystem::TileRuleHeights window;
        if (!request.Coarse)
            TerrainModifierSystem::BuildTileRuleHeights(
                TiledTerrainPlacement{inputs.Config, inputs.WorldOriginX, inputs.WorldOriginZ, inputs.NoiseAnchorX,
                                      inputs.NoiseAnchorZ, inputs.ExactCorner},
                /*bakedTiles*/ nullptr,
                TileCoordAtOrigin(inputs, request), tile.Heightfield, inputs.HeightScale, inputs.WorldOriginY,
                modifiers, rows.MinX, rows.MinZ, rows.MaxX, rows.MaxZ, window);
        const SurfaceRuleHeights ruleHeights = request.Coarse ? SameGridRuleHeights(tile.Heightfield, lattice) : window.View;
        RuleRowWeightsByThread scratch(pool);
        // The heights are final by now, so the bands give the bytes of one call.
        tile.SplatBands = RunRowBands(
            pool, std::span<const BakeBandRegion>(&rows, 1), SplatBandRows(SurfaceRuleBorderRadius(lattice.SpacingZ)),
            ShortLastBand::JoinsPrevious,
            [&inputs, &tile, &ruleHeights, &lattice, &scratch](std::size_t, int32 minX, int32 maxX, int32 z0, int32 z1) {
                TerrainModifierSystem::ComposeSplatRows(tile.Splatmap, tile.Heightfield, ruleHeights, lattice, inputs,
                                                        scratch.OfThisThread(), minX, maxX, z0, z1);
            },
            request.CancelRequested);
    }
    if (IsComposeCancelled(request))
        return;
    if (request.Normals)
        GenerateNormalmapFromHeightfield(tile.Heightfield, tileWorldSize, tileWorldSize, inputs.HeightScale,
                                         tile.Normalmap, tile.NormalmapWidth, tile.NormalmapHeight);
}

// Composes the parts of a resident tile that `request` names in the tile's own buffers, which move into the compose and
// back, so nothing allocates a map. The request takes the tile's corner from its Coord and the inputs' terrain corner.
// The flags and the dirty marks stay the caller's.
static void ComposeResidentTile(TerrainTileData& tile, const ModifierBakeInputs& inputs, TileComposeRequest request)
{
    request.TileWorldOriginX = TileWorldOrigin(inputs.WorldOriginX, tile.Coord.X, inputs.Config.TileWorldSize);
    request.TileWorldOriginZ = TileWorldOrigin(inputs.WorldOriginZ, tile.Coord.Z, inputs.Config.TileWorldSize);
    ComposedTile composed;
    composed.Heightfield = tile.TakeHeightfield();
    composed.Splatmap = std::move(tile.Splatmap);
    composed.SplatmapWidth = tile.SplatmapWidth;
    composed.SplatmapHeight = tile.SplatmapHeight;
    composed.HeightBlockMinH = std::move(tile.HeightBlockMinH);
    composed.HeightBlockMaxH = std::move(tile.HeightBlockMaxH);
    composed.HeightBlockDim = tile.HeightBlockDim;
    composed.CachedMinH = tile.CachedMinH;
    composed.CachedMaxH = tile.CachedMaxH;
    ComposeTile(inputs, request, composed, nullptr);
    tile.SetHeightfield(std::move(composed.Heightfield));
    tile.Splatmap = std::move(composed.Splatmap);
    tile.SplatmapWidth = composed.SplatmapWidth;
    tile.SplatmapHeight = composed.SplatmapHeight;
    tile.HeightBlockMinH = std::move(composed.HeightBlockMinH);
    tile.HeightBlockMaxH = std::move(composed.HeightBlockMaxH);
    tile.HeightBlockDim = composed.HeightBlockDim;
    tile.CachedMinH = composed.CachedMinH;
    tile.CachedMaxH = composed.CachedMaxH;
}

void TerrainModifierSystem::BakeTiledFull(TiledTerrainData& tiled, float32 heightScale,
                                          float32 terrainOriginY,
                                          std::vector<TileCoord>& outBakedTiles, bool gpuEvalSkip)
{
    const float32 tileSize = tiled.Config.TileWorldSize;

    // GPU eval-skip (slice-1c): the GPU produces every tile's height into the atlas; the CPU
    // heightfield stays stale until the settle readback refreshes it, so skip ALL CPU height
    // work (fill / modifiers / range / splat) and only record the tiles to dispatch.
    if (gpuEvalSkip)
    {
        for (auto& [coord, tilePtr] : tiled.Tiles)
        {
            if (!tilePtr || tilePtr->LodState != TileLodState::Full) continue;
            if (tilePtr->Heightfield().GetWidth() < 2 || tilePtr->Heightfield().GetHeight() < 2) continue;
            RecordGpuBakeTile(tiled, coord, tileSize, 0, 0,
                              static_cast<int32>(tilePtr->Heightfield().GetWidth()) - 1,
                              static_cast<int32>(tilePtr->Heightfield().GetHeight()) - 1);
            outBakedTiles.push_back(coord);
        }
        // With no Full tile dispatched, no settle readback runs, so the resident tile set needs no whole-terrain splat pass.
        if (tiled.GpuBakeBatch.Tiles.empty())
            tiled.ResidentSplatsBaked = true;
        return;
    }

    // Scheduler dependencies keep this tile set stable throughout the caller's modifier-access
    // scope and both joins. Workers own distinct tiles; shared range/publication state stays here.
    std::vector<std::pair<TileCoord, TerrainTileData*>> fullTiles;
    uint64 totalTexels = 0;
    for (auto& [coord, tilePtr] : tiled.Tiles)
    {
        if (!tilePtr || tilePtr->LodState != TileLodState::Full) continue;
        fullTiles.emplace_back(coord, tilePtr.get());
        totalTexels += tilePtr->Heightfield().GetSampleCount();
    }
    const bool parallel = ModifierParallelBakeEnabled() && m_JobPool != nullptr &&
                          fullTiles.size() > 1u && totalTexels >= kParallelBakeMinTexels;
    auto runTiles = [&](auto&& tileFn) {
        if (!parallel)
        {
            for (const auto& [coord, tile] : fullTiles)
                tileFn(*tile);
            return;
        }
        // One unit per tile; legal when this system already runs on a worker inside a
        // scheduler wave.
        JobSystem::ParallelFor(m_JobPool, fullTiles.size(),
                               [&tileFn, &fullTiles](std::size_t i) { tileFn(*fullTiles[i].second); });
    };

    // Pass 1: regenerate the base + apply height modifiers on every Full tile.
    // The compose also keeps each tile's cached range current, so the O(tiles) global aggregate below
    // (ComputeResidentGlobalHeightRange) never scans all tile samples again.
    const auto heightStart = std::chrono::steady_clock::now();
    const ModifierBakeInputs& inputs = FrameBakeInputs(tiled, heightScale, terrainOriginY);
    runTiles([&](TerrainTileData& tile) {
        ComposeResidentTile(tile, inputs, TileComposeRequest{.Splat = false});
    });
    const auto heightEnd = std::chrono::steady_clock::now();

    float32 globalMinH, globalMaxH;
    ComputeResidentGlobalHeightRange(tiled, globalMinH, globalMaxH);

    // Pass 2: all heights are final before any splat worker samples them. Each splat vector
    // and its dimensions belong to one tile exclusively.
    const auto splatStart = std::chrono::steady_clock::now();
    runTiles([&](TerrainTileData& tile) {
        // The rules read the baked heights of the tiles next to this one. ComposeTile composes those heights instead,
        // so this pass stays the bake's own code.
        ResetSplatmap(
            tile.Heightfield(), tile.Splatmap, tile.SplatmapWidth, tile.SplatmapHeight);
        TileRuleHeights ruleHeights;
        BuildTileRuleHeights(tiled, tile, heightScale, terrainOriginY, inputs.Stack->AppliedModifiers, 0, 0,
                             static_cast<int32>(tile.SplatmapWidth) - 1, static_cast<int32>(tile.SplatmapHeight) - 1,
                             ruleHeights);
        RuleRowWeights rowWeights;
        ApplySplatModifiers(tile.Splatmap, tile.SplatmapWidth, tile.SplatmapHeight, ruleHeights.View,
                            TileSplatLattice(tiled, tile.Coord, tile.SplatmapWidth, tile.SplatmapHeight),
                            heightScale, inputs.Stack->AppliedModifiers, 0, 0, kRegionUnbounded, kRegionUnbounded,
                            rowWeights, inputs.LayerClampWarnings, inputs.UnaddressableRulesWarnings);
    });
    const auto splatEnd = std::chrono::steady_clock::now();
    for (const auto& [coord, tile] : fullTiles)
    {
        tile->MarkFullDirty();
        tile->MarkSplatChanged();
        tile->MarkModifiersApplied();
        outBakedTiles.push_back(coord);
    }
    if (BakeTimingEnabled() && !fullTiles.empty())
        Logger::Log::Info("Terrain.BakeTiming full heightMs={} splatMs={} tiles={} parallel={}",
            std::chrono::duration<double, std::milli>(heightEnd - heightStart).count(),
            std::chrono::duration<double, std::milli>(splatEnd - splatStart).count(),
            fullTiles.size(), parallel ? 1 : 0);

    tiled.ResidentSplatsBaked = true;
    tiled.CachedGlobalMinH = globalMinH;
    tiled.CachedGlobalMaxH = globalMaxH;

    ++tiled.Revision;
}

// Whole-terrain cost (reset + rule evaluation per texel): only the first splat bake runs it.
void TerrainModifierSystem::BakeAllTileSplats(TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                                              const std::vector<ResolvedModifier>& modifiers,
                                              std::vector<TileCoord>& outBakedTiles)
{
    GE_CPU_PROFILE_SCOPE("Terrain.SplatBakeAll");
    TileRuleHeights ruleHeights;
    RuleRowWeights rowWeights;
    for (auto& [coord, tilePtr] : tiled.Tiles)
    {
        if (!tilePtr || tilePtr->LodState != TileLodState::Full) continue;
        ResetSplatmap(
            tilePtr->Heightfield(),
            tilePtr->Splatmap, tilePtr->SplatmapWidth, tilePtr->SplatmapHeight);
        BuildTileRuleHeights(tiled, *tilePtr, heightScale, terrainOriginY, modifiers, 0, 0,
                             static_cast<int32>(tilePtr->SplatmapWidth) - 1,
                             static_cast<int32>(tilePtr->SplatmapHeight) - 1, ruleHeights);
        ApplySplatModifiers(tilePtr->Splatmap, tilePtr->SplatmapWidth, tilePtr->SplatmapHeight, ruleHeights.View,
                            TileSplatLattice(tiled, coord, tilePtr->SplatmapWidth, tilePtr->SplatmapHeight),
                            heightScale,
                            modifiers, 0, 0, kRegionUnbounded, kRegionUnbounded, rowWeights,
                            m_FrameBakeInputs.LayerClampWarnings, m_FrameBakeInputs.UnaddressableRulesWarnings);
        tilePtr->MarkSplatChanged();
        outBakedTiles.push_back(coord);
    }
    tiled.ResidentSplatsBaked = true;
}

bool TerrainModifierSystem::RunBakeRowBands(
    std::span<const BakeBandRegion> regions, int32 bandRows, ShortLastBand shortLastBand,
    const std::function<void(std::size_t, int32, int32, int32, int32)>& rowFn)
{
    m_LastBakeBandCount = RunRowBands(ModifierParallelBakeEnabled() ? m_JobPool : nullptr, regions, bandRows,
                                      shortLastBand, rowFn);
    return m_LastBakeBandCount != 0;
}

namespace
{
// Counts one more rule-height window held, and keeps the most held at once.
void HoldSplatWindow(std::atomic<uint32>& held, std::atomic<uint32>& peak)
{
    const uint32 now = held.fetch_add(1u, std::memory_order_relaxed) + 1u;
    uint32 most = peak.load(std::memory_order_relaxed);
    while (now > most && !peak.compare_exchange_weak(most, now, std::memory_order_relaxed))
    {
    }
}
} // namespace

void TerrainModifierSystem::BakeSplatRegion(const TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                                            const std::vector<ResolvedModifier>& modifiers, TerrainTileData& tile,
                                            const BakeBandRegion& rect, int32 bandRows,
                                            RuleRowWeightsByThread& scratch, SplatPassTally& tally)
{
    TileRuleHeights ruleHeights;
    BuildTileRuleHeights(tiled, tile, heightScale, terrainOriginY, modifiers, rect.MinX, rect.MinZ, rect.MaxX,
                         rect.MaxZ, ruleHeights);
    const bool holdsWindow = ruleHeights.View.Field != nullptr;
    if (holdsWindow)
        HoldSplatWindow(tally.WindowsHeld, tally.WindowPeak);
    tally.ComposedSamples += ruleHeights.ComposedSamples;
    const SplatTexelLattice lattice = TileSplatLattice(tiled, tile.Coord, tile.SplatmapWidth, tile.SplatmapHeight);
    // The rules' slope term reads the (already-final) heights of the adjacent band, so the bands are
    // byte-identical to one call.
    tally.Bands += RunRowBands(ModifierParallelBakeEnabled() ? m_JobPool : nullptr, {&rect, 1}, bandRows,
                               ShortLastBand::JoinsPrevious,
                               [&](std::size_t, int32 minX, int32 maxX, int32 z0, int32 z1) {
                                   GE_CPU_PROFILE_SCOPE("Terrain.SplatBand");
                                   ResetSplatmapRegion(tile.Heightfield(), tile.Splatmap, minX, z0, maxX, z1);
                                   tally.MeasuredSamples += ApplySplatModifiers(
                                       tile.Splatmap, tile.SplatmapWidth, tile.SplatmapHeight, ruleHeights.View,
                                       lattice, heightScale, modifiers, minX, z0, maxX, z1, scratch.OfThisThread(),
                                       m_FrameBakeInputs.LayerClampWarnings, m_FrameBakeInputs.UnaddressableRulesWarnings);
                               });
    if (holdsWindow)
        tally.WindowsHeld.fetch_sub(1u, std::memory_order_relaxed);
}

bool TerrainModifierSystem::BakeSplatRegions(const TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                                             const std::vector<ResolvedModifier>& modifiers,
                                             std::span<TerrainTileData* const> tiles,
                                             std::span<const BakeBandRegion> rects)
{
    GE_CPU_PROFILE_SCOPE("Terrain.SplatBakeRegions");
    const uint32 tileRows = tiled.Config.TileConfig.HeightmapHeight;
    const float32 spacingZ = tileRows > 1u ? tiled.Config.TileWorldSize / static_cast<float32>(tileRows - 1u) : 0.0f;
    const int32 bandRows = SplatBandRows(SurfaceRuleBorderRadius(spacingZ));
    uint64 texels = 0;
    for (const BakeBandRegion& rect : rects)
        texels += static_cast<uint64>(rect.MaxX - rect.MinX + 1) * static_cast<uint64>(rect.MaxZ - rect.MinZ + 1);

    SplatPassTally tally;
    JobSystem::WorkStealingThreadPool* pool = ModifierParallelBakeEnabled() ? m_JobPool : nullptr;
    RuleRowWeightsByThread scratch(pool);
    const bool tilesInJobs = pool != nullptr && rects.size() > 1u && texels >= kParallelBakeMinTexels;
    if (tilesInJobs)
        JobSystem::ParallelFor(pool, rects.size(), [&](std::size_t i) {
            BakeSplatRegion(tiled, heightScale, terrainOriginY, modifiers, *tiles[i], rects[i], bandRows, scratch,
                            tally);
        });
    else
        for (std::size_t i = 0; i < rects.size(); ++i)
            BakeSplatRegion(tiled, heightScale, terrainOriginY, modifiers, *tiles[i], rects[i], bandRows, scratch,
                            tally);

    m_LastBakeBandCount = tally.Bands.load();
    m_LastSplatBakeCounts =
        SplatBakeCounts{texels, tally.MeasuredSamples.load(), tally.WindowPeak.load(), tally.ComposedSamples.load()};
    return tilesInJobs || m_LastBakeBandCount != 0;
}

bool TerrainModifierSystem::BakeSingleTerrainHeights(TerrainData& data, Components::TerrainBaseSource baseSource,
                                                     const Terrain::HeightfieldData* baseHeightmap, float32 originX,
                                                     float32 originY, float32 originZ,
                                                     const Mathematics::WorldPosition& exactOrigin,
                                                     const std::vector<ResolvedModifier>& modifiers, int32 minX,
                                                     int32 minZ, int32 maxX, int32 maxZ)
{
    const BakeBandRegion rect{minX, minZ, maxX, maxZ};
    return RunBakeRowBands({&rect, 1}, kBakeBandRows, ShortLastBand::Kept, [&](std::size_t, int32 x0, int32 x1, int32 z0, int32 z1) {
        FillHeightfieldBaseRegion(data.Heightfield, baseSource, baseHeightmap, x0, z0, x1, z1);
        ApplyHeightModifiers(data.Heightfield, data.Config.WorldSizeX, data.Config.WorldSizeZ,
                             data.Config.HeightScale, originX, originY, originZ, exactOrigin, modifiers, x0, z0, x1,
                             z1);
    });
}

void TerrainModifierSystem::BakeSingleTerrainSplat(TerrainData& data, float32 originX, float32 originZ,
                                                   const Mathematics::WorldPosition& exactOrigin,
                                                   bool resetRect,
                                                   const std::vector<ResolvedModifier>& modifiers, int32 minX,
                                                   int32 minZ, int32 maxX, int32 maxZ)
{
    const BakeBandRegion rect{minX, minZ, maxX, maxZ};
    const SplatTexelLattice lattice = MakeGridSplatLattice(originX, originZ, exactOrigin, data.Config.WorldSizeX,
                                                           data.Config.WorldSizeZ, data.SplatmapWidth,
                                                           data.SplatmapHeight);
    const SurfaceRuleHeights ruleHeights = SameGridRuleHeights(data.Heightfield, lattice);
    std::atomic<uint64> measuredSamples{0};
    RuleRowWeightsByThread scratch(ModifierParallelBakeEnabled() ? m_JobPool : nullptr);
    RunBakeRowBands({&rect, 1}, SplatBandRows(SurfaceRuleBorderRadius(lattice.SpacingZ)), ShortLastBand::JoinsPrevious,
                    [&](std::size_t, int32 x0, int32 x1, int32 z0, int32 z1) {
                        if (resetRect)
                            ResetSplatmapRegion(data.Heightfield, data.Splatmap, x0, z0, x1, z1);
                        measuredSamples += ApplySplatModifiers(data.Splatmap, data.SplatmapWidth,
                                                               data.SplatmapHeight, ruleHeights, lattice,
                                                               data.Config.HeightScale, modifiers, x0, z0, x1, z1,
                                                               scratch.OfThisThread(), m_FrameBakeInputs.LayerClampWarnings,
                                                               m_FrameBakeInputs.UnaddressableRulesWarnings);
                    });
    const uint64 texels = static_cast<uint64>(maxX - minX + 1) * static_cast<uint64>(maxZ - minZ + 1);
    m_LastSplatBakeCounts = SplatBakeCounts{texels, measuredSamples.load(), 0u, 0u};
}

void TerrainModifierSystem::BakeTiledRegion(TiledTerrainData& tiled, float32 heightScale,
                                            float32 terrainOriginY,
                                            const std::vector<ResolvedModifier>& modifiers,
                                            const DirtyUnion& heightDirty, const DirtyUnion& splatDirty,
                                            std::vector<TileCoord>& outBakedTiles, bool gpuEvalSkip)
{
    const float32 tileSize = tiled.Config.TileWorldSize;

    // Clamp a world dirty rect to a tile's local sample rect [min,max]
    // (inclusive), padded by `pad`. False when the tile doesn't intersect it.
    // `neighborReach` samples of the pad also reach a tile the rect does not touch.
    auto tileSampleRect = [&](const TerrainTileData& tile, const DirtyUnion& d, int32 pad, int32 neighborReach,
                              int32& outMinX, int32& outMinZ, int32& outMaxX, int32& outMaxZ) -> bool
    {
        if (!d.Any) return false;
        const uint32 w = tile.Heightfield().GetWidth();
        const uint32 h = tile.Heightfield().GetHeight();
        if (w < 2 || h < 2) return false;
        const float32 originX = TileWorldOrigin(tiled.BakeFrame().CornerX(), tile.Coord.X, tileSize);
        const float32 originZ = TileWorldOrigin(tiled.BakeFrame().CornerZ(), tile.Coord.Z, tileSize);
        const float32 spacingX = tileSize / static_cast<float32>(w - 1);
        const float32 spacingZ = tileSize / static_cast<float32>(h - 1);
        const float32 reachX = static_cast<float32>(neighborReach) * spacingX;
        const float32 reachZ = static_cast<float32>(neighborReach) * spacingZ;
        if (d.MaxX + reachX < originX || d.MinX - reachX > originX + tileSize ||
            d.MaxZ + reachZ < originZ || d.MinZ - reachZ > originZ + tileSize)
            return false; // disjoint
        outMinX = std::max(0, ModifierSampleIndex(d.MinX, originX, spacingX) - pad);
        outMinZ = std::max(0, ModifierSampleIndex(d.MinZ, originZ, spacingZ) - pad);
        outMaxX = std::min(static_cast<int32>(w - 1),
                           ModifierSampleIndex(d.MaxX, originX, spacingX) + 1 + pad);
        outMaxZ = std::min(static_cast<int32>(h - 1),
                           ModifierSampleIndex(d.MaxZ, originZ, spacingZ) + 1 + pad);
        return outMinX <= outMaxX && outMinZ <= outMaxZ;
    };
    const uint32 tileSamples =
        std::max(tiled.Config.TileConfig.HeightmapWidth, tiled.Config.TileConfig.HeightmapHeight);
    const int32 splatPad = SplatDirtyPad(tileSamples > 1u ? tileSize / static_cast<float32>(tileSamples - 1u) : 0.0f);

    // The height pass runs each tile's sample rect through RunBakeRowBands and the splat pass through
    // BakeSplatRegions: row bands fanned across workers for a wide edit, whole and serial for a dab. `heights[i]` is
    // region i's writable heights, taken once on this thread: the bands of one tile write them on several workers.
    struct BakeRegionRect { TerrainTileData* Tile; TileCoord Coord; int32 MinX, MinZ, MaxX, MaxZ; };
    bool bakeWasParallel = false;
    auto runRegionBands = [this, &bakeWasParallel](const std::vector<BakeRegionRect>& regions,
                                                   const std::vector<Terrain::HeightfieldData*>& heights,
                                                   auto&& rowFn) {
        std::vector<BakeBandRegion> rects;
        rects.reserve(regions.size());
        for (const auto& r : regions)
            rects.push_back(BakeBandRegion{r.MinX, r.MinZ, r.MaxX, r.MaxZ});
        bakeWasParallel |= RunBakeRowBands(rects, kBakeBandRows, ShortLastBand::Kept,
            [&regions, &heights, &rowFn](std::size_t i, int32 minX, int32 maxX, int32 z0, int32 z1) {
                rowFn(std::as_const(*regions[i].Tile), *heights[i], minX, maxX, z0, z1);
            });
    };

    // Pass 1: region-rebake heights on tiles intersecting the height dirty rect.
    // Reset the region to the base, then apply ALL modifiers clamped to it —
    // untouched samples keep their previous bake, which matches a full bake
    // everywhere because the base + unchanged modifiers are deterministic.
    double heightPassMs = 0.0; // GE_TERRAIN_BAKE_TIMING attribution
    if (heightDirty.Any)
    {
        GE_CPU_PROFILE_SCOPE("Terrain.RegionHeight");
        const auto tHeight0 = std::chrono::steady_clock::now();
        // Collect the tiles the height dirty rect intersects. GPU-eval-skip tiles are
        // recorded here and excluded from the CPU per-texel pass below.
        std::vector<BakeRegionRect> heightRegions;
        std::vector<Terrain::HeightfieldData*> heightWrites;
        for (auto& [coord, tilePtr] : tiled.Tiles)
        {
            if (!tilePtr || tilePtr->LodState != TileLodState::Full) continue;
            if (gpuEvalSkip)
            {
                // The GPU bakes this region's height into the atlas; the CPU heightfield stays stale until the settle
                // readback. The splat pass shares the rect, grown by a rule row's border box into the tiles around it.
                int32 gpuMinX, gpuMinZ, gpuMaxX, gpuMaxZ;
                if (!tileSampleRect(*tilePtr, heightDirty, splatPad, splatPad, gpuMinX, gpuMinZ, gpuMaxX, gpuMaxZ))
                    continue;
                RecordGpuBakeTile(tiled, coord, tileSize, gpuMinX, gpuMinZ, gpuMaxX, gpuMaxZ);
                outBakedTiles.push_back(coord);
                continue;
            }
            int32 minX, minZ, maxX, maxZ;
            if (!tileSampleRect(*tilePtr, heightDirty, 1, 0, minX, minZ, maxX, maxZ))
                continue;
            heightRegions.push_back(BakeRegionRect{tilePtr.get(), coord, minX, minZ, maxX, maxZ});
            heightWrites.push_back(&tilePtr->WritableHeightfield());
        }

        // Reset each region to the base then re-apply the modifier stack. Fanned
        // across workers for a wide edit; whole-and-serial for a dab.
        const TiledTerrainPlacement placement = tiled.GetPlacement();
        runRegionBands(heightRegions, heightWrites,
            [&](const TerrainTileData& tp, Terrain::HeightfieldData& heights, int32 minX, int32 maxX, int32 z0,
                int32 z1) {
                ComposeTileHeights(heights, placement.Config, placement.WorldOriginX,
                                   placement.WorldOriginZ, placement.NoiseAnchorX, placement.NoiseAnchorZ,
                                   TileWorldOrigin(placement.WorldOriginX, tp.Coord.X, tileSize),
                                   TileWorldOrigin(placement.WorldOriginZ, tp.Coord.Z, tileSize),
                                   ExactTileCorner(placement.ExactCorner, tileSize, tp.Coord),
                                   heightScale, terrainOriginY, modifiers, minX, z0, maxX, z1);
            });

        // Per-tile range refresh + dirty bookkeeping: cheap, and they touch shared
        // state (the baked-tiles signal), so keep them serial after the parallel
        // height pass has produced the final samples.
        for (const auto& r : heightRegions)
        {
            // A region height edit can move this tile's min/max in either direction,
            // so refresh its cached range. Incremental: only the block-grid cells the
            // edited rect overlaps are rescanned (O(region)), not the whole tile —
            // byte-identical to a full scan but off the per-dab O(tile-samples) hitch.
            RefreshTileHeightRangeRegion(*r.Tile, r.MinX, r.MinZ, r.MaxX, r.MaxZ);
            r.Tile->MarkRegionDirty(r.MinX, r.MinZ, r.MaxX + 1, r.MaxZ + 1);
            outBakedTiles.push_back(r.Coord);
        }
        heightPassMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - tHeight0).count();
    }

    // GPU eval-skip: the CPU heights are stale until the settle readback, so the splat and the
    // global height range cannot update here. The readback records each tile's ReadbackSplatRegion,
    // and BakeTiledReadbackSplats updates the splat and the range on the next update.
    if (gpuEvalSkip)
        return;

    // The splat rules read heights in meters, not a resident range, so a region splat of the
    // touched tiles is exact. The first splat bake covers every resident tile.
    double splatPassMs = 0.0; // GE_TERRAIN_BAKE_TIMING attribution
    if (!tiled.ResidentSplatsBaked)
    {
        BakeAllTileSplats(tiled, heightScale, terrainOriginY, modifiers, outBakedTiles);
    }
    else if (splatDirty.Any)
    {
        GE_CPU_PROFILE_SCOPE("Terrain.RegionSplat");
        const auto tSplat0 = std::chrono::steady_clock::now();
        std::vector<BakeRegionRect> splatRegions;
        for (auto& [coord, tilePtr] : tiled.Tiles)
        {
            if (!tilePtr || tilePtr->LodState != TileLodState::Full) continue;
            const uint32 w = tilePtr->Heightfield().GetWidth();
            if (tilePtr->SplatmapWidth != w || tilePtr->Splatmap.empty())
                continue; // never splat-baked; the full bake owns first generation
            int32 minX, minZ, maxX, maxZ;
            if (!tileSampleRect(*tilePtr, splatDirty, splatPad, splatPad, minX, minZ, maxX, maxZ))
                continue;
            splatRegions.push_back(BakeRegionRect{tilePtr.get(), coord, minX, minZ, maxX, maxZ});
        }
        std::vector<TerrainTileData*> splatTiles;
        std::vector<BakeBandRegion> splatRects;
        splatTiles.reserve(splatRegions.size());
        splatRects.reserve(splatRegions.size());
        for (const BakeRegionRect& r : splatRegions)
        {
            splatTiles.push_back(r.Tile);
            splatRects.push_back(BakeBandRegion{r.MinX, r.MinZ, r.MaxX, r.MaxZ});
        }
        bakeWasParallel |= BakeSplatRegions(tiled, heightScale, terrainOriginY, modifiers, splatTiles, splatRects);
        for (const auto& r : splatRegions)
        {
            r.Tile->MarkSplatChanged();
            outBakedTiles.push_back(r.Coord);
        }
        splatPassMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - tSplat0).count();
    }

    // Only a height edit moves the global range or the collider heights — a
    // paint-only edit touches neither, so it must not bump Revision.
    if (heightDirty.Any)
    {
        ComputeResidentGlobalHeightRange(tiled, tiled.CachedGlobalMinH, tiled.CachedGlobalMaxH);
        ++tiled.Revision;
    }

    // De-duplicate tiles that were both height- and splat-baked (one line per
    // tile in the runtime signal).
    std::sort(outBakedTiles.begin(), outBakedTiles.end());
    outBakedTiles.erase(std::unique(outBakedTiles.begin(), outBakedTiles.end()),
                        outBakedTiles.end());

    if (BakeTimingEnabled() && (heightPassMs > 0.0 || splatPassMs > 0.0))
        Logger::Log::Info("Terrain.BakeTiming region heightMs={} splatMs={} tiles={} parallel={} "
                          "pool={} worker={} splatTexels={} splatMeasuredSamples={} splatWindowPeak={} "
                          "splatComposedSamples={}",
                          heightPassMs, splatPassMs, outBakedTiles.size(),
                          bakeWasParallel ? 1 : 0, m_JobPool != nullptr ? 1 : 0,
                          m_JobPool ? static_cast<int64>(m_JobPool->GetCurrentWorkerId()) : -1,
                          m_LastSplatBakeCounts.Texels, m_LastSplatBakeCounts.MeasuredSamples,
                          m_LastSplatBakeCounts.WindowPeak, m_LastSplatBakeCounts.ComposedSamples);
}

void TerrainModifierSystem::BakeTiledStreamedTiles(TiledTerrainData& tiled, float32 heightScale,
                                                   float32 terrainOriginY,
                                                   const std::vector<ResolvedModifier>& modifiers,
                                                   std::vector<TileCoord>& outBakedTiles)
{
    const float32 tileSize = tiled.Config.TileWorldSize;

    // Does any modifier's world AABB overlap this tile's footprint? A tile that no
    // modifier touches needs NO bake — its streamed base + job splat are already
    // final. Marking it applied without touching data is the zero-work path that
    // keeps modifier-free (and far-from-edit) streaming cheap: no whole-tile base
    // re-fill, no version bump, no re-upload.
    auto anyModifierIntersects = [&](const TerrainTileData& t, bool heightWritersOnly) -> bool {
        const float32 x0 = TileWorldOrigin(tiled.BakeFrame().CornerX(), t.Coord.X, tileSize), x1 = x0 + tileSize;
        const float32 z0 = TileWorldOrigin(tiled.BakeFrame().CornerZ(), t.Coord.Z, tileSize), z1 = z0 + tileSize;
        for (const auto& mod : modifiers)
            if ((!heightWritersOnly || !mod.IsSplatOnlyModifier()) && ModifierBoundsOverlap(mod, x0, z0, x1, z1))
                return true;
        return false;
    };

    // Collect streamed-in tiles (Full, modifiers not yet applied). Tiles no modifier touches
    // (and on-band terrains) are marked applied here and cost nothing further.
    std::vector<TileCoord> bakeTiles;
    bool anyCoarseSplat = false;
    for (auto& [coord, tilePtr] : tiled.Tiles)
    {
        anyCoarseSplat = anyCoarseSplat || NeedsCoarseSplat(tilePtr.get());
        if (!tilePtr || tilePtr->LodState != TileLodState::Full || tilePtr->ModifiersApplied)
            continue;
        if (anyModifierIntersects(*tilePtr, false))
            bakeTiles.push_back(coord);
        else
            // No modifier reaches this tile, so the UNBAKED base is already its final splat:
            // material comes only from authored rows, and none of them cover it. Marking it
            // applied costs nothing and skips a bake that would write the same zeros back.
            // (A Shape::Global rules volume has infinite bounds, so on a terrain carrying the
            // default rows this branch does not fire — every tile intersects and bakes.)
            tilePtr->MarkModifiersApplied();
    }
    if (bakeTiles.empty() && !anyCoarseSplat)
        return;

    const ModifierBakeInputs& inputs = FrameBakeInputs(tiled, heightScale, terrainOriginY);
    // A coarse tile composes its rules splat once, on its own coarse grid, so the streaming edge shows its material
    // before the upgrade. ModifiersApplied stays false, so the full bake runs when the tile upgrades.
    for (auto& [coarseCoord, coarsePtr] : tiled.Tiles)
    {
        if (!NeedsCoarseSplat(coarsePtr.get()))
            continue;
        ComposeResidentTile(*coarsePtr, inputs, TileComposeRequest{.Heights = false, .Coarse = true});
        coarsePtr->MarkSplatChanged();
        coarsePtr->CoarseSplatBaked = true;
    }
    if (bakeTiles.empty())
        return;

    // Pass 1, on an arrival's first bake frame: the base + height modifiers on the arrivals a
    // HEIGHT-writing modifier reaches, then refresh each one's cached range. Re-filling the
    // deterministic base makes this bit-identical to how BakeTiledFull treats it. An arrival only
    // splat writers reach (the scene's global surface rules reach every tile) still holds exactly
    // that base, as the streaming job filled it with the same FillTiledBaseRegion, so its heights,
    // their cached range and their dirty state are left alone: a re-fill would rewrite the same
    // samples and re-trigger the height upload and the normal regen for nothing.
    // One RunBakeRowBands composes every arrival's heights, so the frame's texels decide the fan-out. Each band runs
    // ComposeTile's band body on its own rows of one tile. The ranges refresh after the join.
    // Each arrival's writable heights, taken once on this thread: the bands of one arrival write them on several workers.
    std::vector<TerrainTileData*> composeTiles;
    std::vector<Terrain::HeightfieldData*> composeHeights;
    std::vector<BakeBandRegion> composeRects;
    for (const TileCoord coord : bakeTiles)
    {
        auto* t = tiled.Tiles[coord].get();
        if (t->ArrivalHeightsComposed)
            continue;
        t->ArrivalHeightsComposed = true;
        if (!anyModifierIntersects(*t, true))
            continue;
        composeTiles.push_back(t);
        composeHeights.push_back(&t->WritableHeightfield());
        composeRects.push_back(BakeBandRegion{0, 0, static_cast<int32>(t->Heightfield().GetWidth()) - 1,
                                              static_cast<int32>(t->Heightfield().GetHeight()) - 1});
    }
    if (!composeTiles.empty())
    {
        RunBakeRowBands(
            composeRects, kBakeBandRows, ShortLastBand::Kept,
            [&composeTiles, &composeHeights, &inputs](std::size_t i, int32 minX, int32 maxX, int32 z0, int32 z1) {
                const TerrainTileData& composed = *composeTiles[i];
                const float32 tileWorldSize = inputs.Config.TileWorldSize;
                ComposeTileHeights(*composeHeights[i], inputs.Config, inputs.WorldOriginX, inputs.WorldOriginZ,
                                   inputs.NoiseAnchorX, inputs.NoiseAnchorZ,
                                   TileWorldOrigin(inputs.WorldOriginX, composed.Coord.X, tileWorldSize),
                                   TileWorldOrigin(inputs.WorldOriginZ, composed.Coord.Z, tileWorldSize),
                                   ExactTileCorner(inputs.ExactCorner, tileWorldSize, composed.Coord),
                                   inputs.HeightScale, inputs.WorldOriginY, inputs.Stack->AppliedModifiers, minX, z0,
                                   maxX, z1);
            });
        m_LastArrivalHeightBandCount = m_LastBakeBandCount;
        for (TerrainTileData* t : composeTiles)
        {
            RefreshTileHeightRange(*t);
            t->MarkFullDirty();
        }
    }

    // Only the arrivals splat here: a stream-in changes no other tile. Past its edge an arrival's rules read
    // a baked neighbor's heights or compose them (BuildTileRuleHeights), with the same bytes. At most
    // kArrivalSplatRowsPerFrame rows a frame: the heights are final, so the bytes equal one call per tile.
    std::vector<TerrainTileData*> splatTiles;
    std::vector<BakeBandRegion> splatRects;
    std::vector<SplatTexelLattice> splatLattices;
    uint32 rowBudget = kArrivalSplatRowsPerFrame;
    for (const TileCoord coord : bakeTiles)
    {
        if (rowBudget == 0)
            break;
        auto* t = tiled.Tiles[coord].get();
        SizeSplatmapToHeights(t->Heightfield(), t->Splatmap, t->SplatmapWidth, t->SplatmapHeight);
        const uint32 rows = std::min(rowBudget, t->SplatmapHeight - t->ArrivalSplatNextRow);
        splatTiles.push_back(t);
        splatRects.push_back(BakeBandRegion{0, static_cast<int32>(t->ArrivalSplatNextRow),
                                            static_cast<int32>(t->SplatmapWidth) - 1,
                                            static_cast<int32>(t->ArrivalSplatNextRow + rows) - 1});
        splatLattices.push_back(TileSplatLattice(tiled, coord, t->SplatmapWidth, t->SplatmapHeight));
        rowBudget -= rows;
    }
    // One RunBakeRowBands runs the frame's splat rows, so the frame's texels decide the fan-out. Each tile's rule heights
    // are made before it and live until it joins.
    std::vector<TileRuleHeights> arrivalWindows(splatTiles.size());
    SplatBakeCounts arrivalCounts;
    for (std::size_t i = 0; i < splatTiles.size(); ++i)
    {
        const BakeBandRegion& rect = splatRects[i];
        BuildTileRuleHeights(tiled, *splatTiles[i], heightScale, terrainOriginY, inputs.Stack->AppliedModifiers,
                             rect.MinX, rect.MinZ, rect.MaxX, rect.MaxZ, arrivalWindows[i]);
        arrivalCounts.Texels +=
            static_cast<uint64>(rect.MaxX - rect.MinX + 1) * static_cast<uint64>(rect.MaxZ - rect.MinZ + 1);
        arrivalCounts.WindowPeak += arrivalWindows[i].View.Field != nullptr ? 1u : 0u;
        arrivalCounts.ComposedSamples += arrivalWindows[i].ComposedSamples;
    }
    const uint32 tileRows = tiled.Config.TileConfig.HeightmapHeight;
    const float32 rowSpacing = tileRows > 1u ? tileSize / static_cast<float32>(tileRows - 1u) : 0.0f;
    RuleRowWeightsByThread arrivalScratch(ModifierParallelBakeEnabled() ? m_JobPool : nullptr);
    std::atomic<uint64> arrivalMeasured{0};
    RunBakeRowBands(
        splatRects, SplatBandRows(SurfaceRuleBorderRadius(rowSpacing)), ShortLastBand::JoinsPrevious,
        [&splatTiles, &arrivalWindows, &splatLattices, &inputs, &arrivalScratch, &arrivalMeasured](
            std::size_t i, int32 minX, int32 maxX, int32 z0, int32 z1) {
            arrivalMeasured += ComposeSplatRows(splatTiles[i]->Splatmap, splatTiles[i]->Heightfield(),
                                                arrivalWindows[i].View, splatLattices[i], inputs,
                                                arrivalScratch.OfThisThread(), minX, maxX, z0, z1);
        });
    arrivalCounts.MeasuredSamples = arrivalMeasured.load();
    m_LastSplatBakeCounts = arrivalCounts;

    static const bool kTileStreamDebug = IsTileStreamDebugEnabled();
    for (std::size_t i = 0; i < splatTiles.size(); ++i)
    {
        TerrainTileData* t = splatTiles[i];
        t->ArrivalSplatNextRow = static_cast<uint32>(splatRects[i].MaxZ) + 1u;
        if (t->ArrivalSplatNextRow < t->SplatmapHeight)
            continue;
        t->MarkSplatChanged();
        t->MarkModifiersApplied();
        outBakedTiles.push_back(t->Coord);

        if (kTileStreamDebug)
            Logger::Log::Info("Terrain.TileStream in frame={} tile=({},{}) bake=region", TileDebugFrameIndex(),
                              t->Coord.X, t->Coord.Z);
    }

    // An edited streamed tile can extend the global height range; keep the
    // global aggregate in sync WITHOUT re-baking any existing tile (the same
    // bookkeeping the streaming integration does on load). Revision tracks
    // tile-content changes, so bump it here too (RevisionTracksTileMutations).
    float32 globalMinH, globalMaxH;
    ComputeResidentGlobalHeightRange(tiled, globalMinH, globalMaxH);
    tiled.CachedGlobalMinH = std::min(tiled.CachedGlobalMinH, globalMinH);
    tiled.CachedGlobalMaxH = std::max(tiled.CachedGlobalMaxH, globalMaxH);
    ++tiled.Revision;
}

void TerrainModifierSystem::BakeGpuReadbackSplats(ECS::World& world, TerrainService& terrainService)
{
    GE_CPU_PROFILE_SCOPE("Terrain.ReadbackSplat");
    // Runs outside the change gate, so the retained stack is gathered here first.
    GatherModifiers(world, terrainService);
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle /*entity*/, const Components::Terrain& terrain,
            const Components::WorldTransform& worldXf) {
            if (terrain.TiledTerrainHandle == 0 && terrain.TiledTerrainGeneration == 0)
                return;
            auto* tiled = terrainService.GetTiledTerrainData(
                TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
            // The terrain's own world Y, as the bakes measure world-authored effect targets against it.
            const float32 originY = (worldXf.GetPosition() - Mathematics::WorldPosition{}).y;
            if (tiled != nullptr)
                BakeTiledReadbackSplats(*tiled, terrain.HeightScale, originY,
                                        StackInFrameOf(*tiled)->AppliedModifiers);
        });
}

void TerrainModifierSystem::BakeTiledReadbackSplats(TiledTerrainData& tiled, float32 heightScale,
                                                    float32 terrainOriginY,
                                                    const std::vector<ResolvedModifier>& modifiers)
{
    const float32 tileSize = tiled.Config.TileWorldSize;
    if (!tiled.ResidentSplatsBaked)
    {
        // A GPU bake ran before any CPU splat bake: the first splat bake covers every tile,
        // and the resident height bound follows the readback heights.
        std::vector<TileCoord> bakedTiles;
        BakeAllTileSplats(tiled, heightScale, terrainOriginY, modifiers, bakedTiles);
        for (auto& [coord, tilePtr] : tiled.Tiles)
            if (tilePtr)
                tilePtr->ReadbackSplatRegion = {};
        ComputeResidentGlobalHeightRange(tiled, tiled.CachedGlobalMinH, tiled.CachedGlobalMaxH);
        return;
    }
    bool heightsReplaced = false;
    const uint32 tileSamples =
        std::max(tiled.Config.TileConfig.HeightmapWidth, tiled.Config.TileConfig.HeightmapHeight);
    const int32 splatPad = SplatDirtyPad(tileSamples > 1u ? tileSize / static_cast<float32>(tileSamples - 1u) : 0.0f);
    TileRuleHeights ruleHeights;
    RuleRowWeights rowWeights;
    for (auto& [coord, tilePtr] : tiled.Tiles)
    {
        if (!tilePtr || tilePtr->ReadbackSplatRegion.IsEmpty())
            continue;
        heightsReplaced = true;
        TerrainTileData& tile = *tilePtr;
        const DirtyRegionLog::Region region = tile.ReadbackSplatRegion;
        tile.ReadbackSplatRegion = {};
        const int32 w = static_cast<int32>(tile.Heightfield().GetWidth());
        const int32 h = static_cast<int32>(tile.Heightfield().GetHeight());
        // A tile with no baked splat gets its first splat from the full bake.
        if (tile.LodState != TileLodState::Full || tile.Splatmap.empty() ||
            tile.SplatmapWidth != static_cast<uint32>(w) || tile.SplatmapHeight != static_cast<uint32>(h))
            continue;
        const int32 minX = std::max(0, region.MinX - splatPad);
        const int32 minZ = std::max(0, region.MinZ - splatPad);
        const int32 maxX = std::min(w - 1, region.MaxX - 1 + splatPad);
        const int32 maxZ = std::min(h - 1, region.MaxZ - 1 + splatPad);
        ResetSplatmapRegion(tile.Heightfield(), tile.Splatmap, minX, minZ, maxX, maxZ);
        BuildTileRuleHeights(tiled, tile, heightScale, terrainOriginY, modifiers, minX, minZ, maxX, maxZ,
                             ruleHeights);
        ApplySplatModifiers(tile.Splatmap, tile.SplatmapWidth, tile.SplatmapHeight, ruleHeights.View,
                            TileSplatLattice(tiled, coord, tile.SplatmapWidth, tile.SplatmapHeight),
                            heightScale, modifiers, minX, minZ, maxX, maxZ, rowWeights,
                            m_FrameBakeInputs.LayerClampWarnings, m_FrameBakeInputs.UnaddressableRulesWarnings);
        tile.MarkSplatChanged();
    }
    // The readback refreshed each tile's CachedMinH/MaxH; the resident height bound follows them.
    if (heightsReplaced)
        ComputeResidentGlobalHeightRange(tiled, tiled.CachedGlobalMinH, tiled.CachedGlobalMaxH);
}

void TerrainModifierSystem::BakeSphereModifiers(TerrainService& terrainService, ECS::EntityHandle planet,
                                                uint32 faceSamples, float32 planetRadius,
                                                const Mathematics::WorldPosition& planetCenter,
                                                const Components::TerrainPlanetRelief& relief,
                                                const std::vector<ResolvedModifier>& modifiers,
                                                const std::vector<uint64>& modifierGeometryHashes,
                                                bool fullBake)
{
    // Resolve every sphere-supported modifier onto the sphere (sorted by priority already), and
    // flag any unsupported type for the one-shot warning.
    std::vector<SphereModifierPlacement> placements;
    placements.reserve(modifiers.size());
    bool anyUnsupported = false;
    for (const auto& mod : modifiers)
    {
        // Pooling has no meaning on a planet: the pool accumulates across its
        // members over a planar bake region and applies once, and the sphere
        // bakes cube-face rects with no such region. Named here because this is
        // the one place that has the entity, and because an author who reaches
        // for Average on a planet needs to be told which operator to use instead.
        if (HasPooledEffect(mod) && m_SpherePooledEffectWarned.Insert(mod.Entity))
        {
            const char* kindName = "effect";
            for (const auto& fx : mod.Effects)
                if (IsPooled(fx))
                {
                    kindName = EffectKindName(fx.EffectKind);
                    break;
                }
            Logger::Log::Warning(
                "TerrainModifierSystem: entity {} has a {} effect whose blend is Average on a "
                "spherical terrain. Pooled averaging is planar-only — a planet has no bake region "
                "for a pool to accumulate into — so the effect is ignored there. Use Set, Min or "
                "Max on a planet (Add for a height offset, noise or stamp).",
                mod.Entity.ToString(), kindName);
        }

        if (!IsSphereSupportedModifier(mod))
        {
            anyUnsupported = true; // paint / spline type, or a spline or global shape: no sphere path yet
            continue;
        }
        // A volume contributes one placement per sphere-bakeable effect; every
        // other modifier contributes exactly one.
        AppendSpherePlacements(mod, planetRadius, planetCenter, placements, anyUnsupported);
    }

    if (anyUnsupported && !m_SphereUnsupportedWarned)
    {
        m_SphereUnsupportedWarned = true;
        Logger::Log::Warning(
            "TerrainModifierSystem: a spherical terrain carries modifiers not yet baked onto "
            "planets (Noise, Flatten, Stamp and Sculpt zones bake with a circle or rectangle "
            "shape; Paint and Spline modifiers, surface-rules, ground-claim and grass effects, "
            "and any volume with Shape=Spline Path/Area or "
            "Shape=Global, do not yet); those modifiers are ignored on the sphere.");
    }

    // A layer made for another lattice (the radius or Samples Per Meter changed) is baked again whole.
    const TerrainService::PlanetPageOverlay* overlay = terrainService.FindPlanetPageOverlay(planet);
    const bool fresh = fullBake || !overlay || !overlay->Modifiers ||
                       !overlay->Modifiers->FitsLevels(PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples));

    // The footprints to bake again. A full bake bakes every current modifier's footprint into a new
    // layer; a region bake takes each changed modifier's old and new footprint (the sphere analogue
    // of the planar old and new bounds diff). Each is taken from the planet's center.
    std::vector<SphereFootprint> dirty;
    if (fresh)
    {
        for (const auto& mod : modifiers)
            if (IsSphereSupportedModifier(mod))
                dirty.push_back(SphereFootprintOf(mod.ExactPosition, planetCenter, ModifierFootprintRadius(mod)));
    }
    else
    {
        std::vector<bool> matched(m_LastBakeSnapshot.size(), false);
        for (size_t i = 0; i < modifiers.size(); ++i)
        {
            const auto& mod = modifiers[i];
            if (!IsSphereSupportedModifier(mod))
                continue;
            const ModifierBakeSnapshot* prev = nullptr;
            for (size_t j = 0; j < m_LastBakeSnapshot.size(); ++j)
                if (!matched[j] && m_LastBakeSnapshot[j].Entity == mod.Entity &&
                    m_LastBakeSnapshot[j].ModType == mod.ModType)
                {
                    matched[j] = true;
                    prev = &m_LastBakeSnapshot[j];
                    break;
                }
            if (!prev)
            {
                dirty.push_back(SphereFootprintOf(mod.ExactPosition, planetCenter, ModifierFootprintRadius(mod))); // added
            }
            else if (prev->GeometryHash != modifierGeometryHashes[i] || prev->PayloadVersion != mod.DataVersion
                     || prev->PayloadGuid != mod.PayloadGuid)
            {
                // Moved, re-parameterized, brush-stroked or reading another payload: where it was and where it is.
                dirty.push_back(SphereFootprintOf(prev->Position, planetCenter, prev->FootprintRadius));
                dirty.push_back(SphereFootprintOf(mod.ExactPosition, planetCenter, ModifierFootprintRadius(mod)));
            }
        }
        for (size_t j = 0; j < m_LastBakeSnapshot.size(); ++j)
            if (!matched[j] && m_LastBakeSnapshot[j].SphereSupported)
                dirty.push_back(SphereFootprintOf(m_LastBakeSnapshot[j].Position, planetCenter,
                                                  m_LastBakeSnapshot[j].FootprintRadius)); // removed
    }

    // A region bake with an empty diff is quiescent (idle planets bake nothing). A full bake still
    // makes its new layer on an empty footprint set, so the pages lose a removed modifier.
    if (!fresh && dirty.empty())
        return;
    if (!(planetRadius > 0.0f))
        return;

    // Flatten cancels the base relief per sample, so it needs the closed-form relief at each
    // direction; the other types do not, so the relief is found only when a flatten is present.
    bool anyFlatten = false;
    for (const SphereModifierPlacement& p : placements)
        anyFlatten = anyFlatten || p.Type == SpherePlacementKind::Flatten;

    terrainService.WritePlanetModifierLayer(
        planet, faceSamples, fresh,
        [&](PageStreaming::HeightPageLayer& layer, std::vector<PageStreaming::PageFaceRect>& changed) {
            BakeSphereFootprints(layer, planetRadius, relief, anyFlatten, placements, dirty, changed);
        });

    static const bool kEditDebug = std::getenv("GE_TERRAIN_ZONE_DEBUG") != nullptr;
    if (kEditDebug)
        Logger::Log::Info("Planet.ModifierBake footprints={} mods={} full={}", dirty.size(), placements.size(),
                          fresh ? 1 : 0);
}

struct TerrainModifierSystem::GrassLoadReport
{
    static SceneLoadTracker::GateReport Evaluate(const TerrainModifierSystem& system);

    SceneLoadTracker::Category Category;
    SceneLoadTracker::Gate Gate;
};

TerrainModifierSystem::TerrainModifierSystem()
    : m_StackFrames(std::make_unique<TerrainModifierStackFrames>())
{
    m_StackFrames->Reset(m_Stack, 0);
}

TerrainModifierSystem::~TerrainModifierSystem()
{
    // The gate reads this system: revoke it before any member goes. Revoke waits for a Tick that evaluates it.
    m_GrassLoadReport.reset();
}

void TerrainModifierSystem::ReportLoadingWork(SceneLoadTracker& tracker)
{
    auto report = std::make_unique<GrassLoadReport>();
    report->Category = tracker.RegisterCategory({.Id = "terrain.grass", .Label = "Placing the grass"});
    report->Gate = report->Category.RegisterGate([this] { return GrassLoadReport::Evaluate(*this); });
    m_GrassLoadReport = std::move(report);
}

SceneLoadTracker::GateReport TerrainModifierSystem::GrassLoadReport::Evaluate(const TerrainModifierSystem& system)
{
    const uint32 composing = system.m_FirstGrassFieldsComposing.load(std::memory_order_relaxed);
    if (composing == 0)
        return {};
    return {.State = SceneLoadTracker::GateState::Waiting,
            .Reason = "grass fields compose for the first time",
            .Pending = composing};
}

void TerrainModifierSystem::BakeAwaitedPageOverlays(ECS::World& world, TerrainService& terrainService)
{
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle /*entity*/, const Components::Terrain& terrain,
                  const Components::WorldTransform& worldXf)
        {
            if (terrain.TiledTerrainHandle == 0 && terrain.TiledTerrainGeneration == 0)
                return;
            auto* tiled = terrainService.GetTiledTerrainData(
                TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration});
            if (tiled && tiled->AwaitsPageOverlay())
                BakeHeightPageOverlay(*tiled, terrain.HeightScale,
                                      (worldXf.GetPosition() - Mathematics::WorldPosition{}).y,
                                      StackInFrameOf(*tiled)->AppliedModifiers, false, DirtyUnion{},
                                      GpuHeightBakeTerrainRefusal(*tiled, terrain.HeightScale) !=
                                          GpuHeightBakeRefusalReason::None);
        });
}

void TerrainModifierSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    const TerrainService::CallerScope caller(TerrainService::TryGet(), "TerrainModifiers");
    if (auto* terrainService = TerrainService::TryGet())
    {
        WriteTiledTerrainCorners(world, *terrainService);
        // A terrain whose anchor changed since the gather bakes from the stack in its new frame.
        EnsureTerrainFrameStacks(world);
        // A composed range that finished since the last update lands here, so the default rows of this update read it.
        m_ComposedRanges.TakeFinished([terrainService](const uint64&, ComposedRangeResult&& result) {
            DeliverComposedRange(*terrainService, std::move(result));
        });
    }
    if (!m_GrassLoadReport && EngineCore::GetInstance().IsInitialized())
        ReportLoadingWork(EngineCore::GetInstance().GetSceneLoadTracker());
    UpdateBakes(world);
    // The grass key is busy while its job runs, its end is not taken yet, or a request waits. UpdateBakes'
    // TakeFinished takes every ended job, also one without a result, so the gate clears.
    m_FirstGrassFieldsComposing.store(m_GrassCompose.IsBusy(GrassComposeKey::EveryTerrain) ? m_FirstGrassFieldsInJob : 0,
                                      std::memory_order_relaxed);
    if (auto* terrainService = TerrainService::TryGet())
    {
        m_ColorMapBaker.Update(world, *terrainService, *m_StackFrames);
        m_SurfacePages.Update(world, *terrainService, *this, m_JobPool);
        PublishGatheredStack(world, *terrainService);
    }
    m_ComposedRanges.StartWaitingRequests();
}

void TerrainModifierSystem::PublishGatheredStack(ECS::World& world, TerrainService& terrainService)
{
    // With change gating on, the gate hashes each terrain's state each update: a quiet update costs three compares
    // here. With it off, every update gathers again, so G moves and the walk runs each update.
    // W is read at this walk, not at the gather: the keys name the world whose sets this walk writes.
    const uint64 worldGeneration = world.GetLifecycleResetGeneration();
    if (m_PublishedStackGeneration == m_StackGeneration && m_PublishedWorldGeneration == worldGeneration
        && m_PublishedTerrainStateHash == m_LastSeenTerrainStateHash)
        return;
    // A gather marks every zone table it takes, and a published stack never changes: a job may take it at any time.
    assert(EveryZoneTableIsShared(m_Stack->AppliedModifiers) && EveryZoneTableIsShared(m_Stack->GrassModifiers)
           && EveryZoneTableIsShared(m_Stack->ColorZones) && "a job took a zone table that no second holder marked");
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [&](ECS::EntityHandle entity, const Components::Terrain& terrain, const Components::WorldTransform& worldXf)
        { PublishGatheredStackToTiledTerrain(world, terrainService, entity, terrain, worldXf, worldGeneration); });
    m_PublishedStackGeneration = m_StackGeneration;
    m_PublishedWorldGeneration = worldGeneration;
    m_PublishedTerrainStateHash = m_LastSeenTerrainStateHash;
}

void TerrainModifierSystem::PublishGatheredStackToTiledTerrain(ECS::World& world, TerrainService& terrainService,
                                                               ECS::EntityHandle entity,
                                                               const Components::Terrain& terrain,
                                                               const Components::WorldTransform& worldXf,
                                                               uint64 worldGeneration)
{
    const TiledTerrainHandle handle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
    TiledTerrainData* tiled = handle == TiledTerrainHandle{} ? nullptr : terrainService.GetTiledTerrainData(handle);
    if (!tiled)
        return;
    const uint64 terrainStateHash = TerrainStateHashOf(world, terrainService, entity, terrain, worldXf);
    tiled->GatheredModifierStack = StackInFrameOf(*tiled);
    tiled->GatheredModifierKeys = {
        .StackGeneration = m_StackGeneration, .TerrainStateHash = terrainStateHash, .WorldGeneration = worldGeneration};
    // After the first range, an edit of a height modifier or of the terrain asks again; the newest key wins.
    const uint64 groundKey = ComposedGroundKeyOf(terrainStateHash);
    if (tiled->ComposedGroundKey != 0 && groundKey != tiled->ComposedGroundRequestedKey)
        RequestComposedRange(*tiled, handle, terrain.HeightScale,
                             (worldXf.GetPosition() - Mathematics::WorldPosition{}).y, groundKey);
}

void TerrainModifierSystem::UpdateBakes(ECS::World& world)
{
    GE_CPU_PROFILE_SCOPE("Terrain.Modifier");
    auto* terrainService = TerrainService::TryGet();
    if (!terrainService)
        return;

    // Capture the World's pool for the large-region bake fan-out. Null in contexts
    // with no pool (headless tests) → the bake runs serially.
    m_JobPool = world.GetJobSystem();

    // Every splat pass of this update (any terrain, tile or row band) shares one
    // warning per distinct problem; the next update reports what it meets again.
    m_FrameBakeInputs.LayerClampWarnings.Reset();
    m_FrameBakeInputs.UnaddressableRulesWarnings.Reset();

    // Hot-reload lane: evict decoded mask/heightmap caches for assets whose
    // reload events were enqueued (possibly on the watcher thread) since last
    // frame, before the gate decides whether to look.
    DrainAssetInvalidations(*terrainService);

    // A scene switch (World::Clear or a snapshot restore) drops every grass compose asked for before it.
    const uint64 worldReset = world.GetLifecycleResetGeneration();
    if (worldReset != m_GrassComposeWorldReset)
    {
        m_GrassCompose.AbortAll();
        m_ComposedRanges.AbortAll();
        m_GrassComposeWorldReset = worldReset;
    }
    // A grass compose that finished since the last update swaps in first, before this update's gather can ask
    // for another. A request that waited for it starts after the gather (StartWaitingRequests below).
    m_GrassCompose.TakeFinished([this, &world, terrainService](const GrassComposeKey&,
                                                              std::shared_ptr<TerrainGrassComposeRequest>&& request) {
        if (!ApplyGrassCompose(*terrainService, *request)) RequestGrassCompose(world, *terrainService);
    });

    // A GPU-bake settle readback refreshed tile heights last frame: the splat follows them.
    if (terrainService->TakeGpuReadbackSplatPending())
        BakeGpuReadbackSplats(world, *terrainService);

    // Interactive geometry-drag coalescing (see the header). `interactiveDrag` is
    // set while the editor drives a modifier/zone transform gizmo; the deferred
    // re-bake is finished by the settle bake the moment it clears.
    const bool coalesceEnabled = ModifierCoalesceEnabled();
    const bool interactiveDrag = coalesceEnabled && terrainService->IsInteractiveModifierEdit();
    // A drag that just ended (flag cleared) with a deferred bake owed must run its
    // settle bake now even though the change gate is quiet — no new ECS stamp lands
    // on the frame the mouse is released.
    const bool forceSettleBake = coalesceEnabled && m_GeometryBakePending && !interactiveDrag;

    // Drag rising edge: reset the live-preview throttle so each drag starts its
    // cadence fresh — the baseline clock is re-taken on the first bake-worthy
    // frame, the adaptive interval returns to base, and the per-drag preview
    // counter zeroes. Runs before any early return so the edge is never missed.
    if (interactiveDrag && !m_WasInteractiveDrag)
    {
        m_HasPreviewBakeBaseline = false;
        if (!m_PreviewIntervalPinned)
            m_PreviewIntervalMs = kBasePreviewIntervalMs;
        m_DragPreviewBakeCount = 0;
    }
    m_WasInteractiveDrag = interactiveDrag;

    // A quiet frame with no settle bake skips the gather and the hash: the last bake is still correct.
    // The hash decides whether a bake runs; the gate decides only whether to look.
    const ChangeGateResult gate = ConsumeChangeGate(world, *terrainService);
    if (gate == ChangeGateResult::Quiet && !forceSettleBake)
    {
        // Nothing changed: a grass request that waited starts from the last gather's stack.
        m_GrassCompose.StartWaitingRequests();
        return;
    }

    // ComposeTiledGroundBlock answers off-camera ground queries from this stack, so it must describe
    // the state this bake applies. Apart from the readback splat above, only an input change gathers
    // again: an owed bake (a terrain-state change included) or a settle bake reads the last gather.
    if (gate == ChangeGateResult::InputsChanged)
    {
        GatherModifiers(world, *terrainService);
        // A payload this gather decoded took its version from the edit epoch, and this gather read it:
        // the gate saw every earlier change, so it does not wake for the decode.
        m_LastSeenZonePayloadEpoch = terrainService->GetZonePayloadEditEpoch();
    }
    // A tiled set made since the last update takes its composed range, and the default rows their place from it,
    // ahead of every bake of this update: no splat is made from rows that move at once.
    if (EvaluateFirstComposedRanges(world, *terrainService) > 0 && PlaceProvisionedSurfaceRules(world) > 0)
    {
        GatherModifiers(world, *terrainService);
        m_LastSeenZonePayloadEpoch = terrainService->GetZonePayloadEditEpoch();
    }
    // A terrain whose height a modifier may touch pages only once its height page overlay holds
    // the gathered set (TerrainHeightIsPaged).
    terrainService->SetHeightModifiersPresent(!m_Stack->AppliedModifiers.empty());
    BakeGrassFields(world, *terrainService);
    // Every path out starts the waiting requests; this update's request on a free key has already started.
    m_GrassCompose.StartWaitingRequests();
    const std::vector<ResolvedModifier>& modifiers = m_Stack->AppliedModifiers;

    // Hash per-modifier state; fold into the combined change-detection hash.
    // The geometry hash (no zone payload version) is recorded in the snapshot so
    // the region diff can tell a moved/param edit (dirty old ∪ new bounds) from
    // a pure brush stroke (dirty the payload sub-rect) — design §3.2.
    std::vector<uint64> modifierHashes;
    std::vector<uint64> modifierGeometryHashes;
    modifierHashes.reserve(modifiers.size());
    modifierGeometryHashes.reserve(modifiers.size());
    uint64 hash = 0;
    for (const auto& mod : modifiers)
    {
        const uint64 modHash = HashModifierState(mod);
        modifierHashes.push_back(modHash);
        modifierGeometryHashes.push_back(HashModifierGeometry(mod));
        hash = HashCombine(hash, modHash);
    }

    const uint64 terrainStateHash = ComputeTerrainStateHash(world, *terrainService);
    const bool terrainStateChanged = terrainStateHash != m_LastTerrainStateHash;
    const uint64 modifierStackHash = hash;
    // An empty modifier list keeps the 0 sentinel so startup with no modifiers
    // never bakes; the first Update after the last modifier is removed bakes
    // once (base reset through the normal apply path below).
    hash = modifiers.empty() ? 0 : HashCombine(hash, terrainStateHash);

    // Tiles that streamed in since the last bake need their modifiers applied
    // even when neither the modifier set nor the terrain config changed (tile
    // residency is intentionally not in either hash — see ComputeTerrainStateHash).
    // Their bake is scoped to the new tiles (BakeTiledStreamedTiles) so the rest
    // of the terrain is never re-baked or version-bumped during streaming flight.
    const bool newTilesNeedBake = AnyTiledTileNeedsModifierBake(world, *terrainService);

    // Modifier-free base re-fill: with the hash pinned to the 0 sentinel, a
    // base-source delta (heightmap hot-reload evict, BaseSource/GUID edit)
    // would otherwise no-op — the natural authoring state for pure-heightmap
    // terrains. Compare the component-level base inputs against their own
    // baseline instead. The baseline seeds on the first gather WITHOUT baking
    // and re-baselines post-bake alongside the modifier hash (#405 idle-loop
    // discipline); it never folds handles, so extraction creating terrain
    // data doesn't trip it.
    const uint64 baseInputHash = ComputeBaseInputHash(world, *terrainService);
    const bool baseRefillNeeded = m_HasBaseInputBaseline
        && modifiers.empty()
        && baseInputHash != m_LastBaseInputHash;
    if (!m_HasBaseInputBaseline)
    {
        m_LastBaseInputHash = baseInputHash;
        m_HasBaseInputBaseline = true;
    }

    if (hash == m_LastModifierHash && !baseRefillNeeded && !newTilesNeedBake)
    {
        // A coalesced drag whose net change is nil (e.g. dragged back to the last
        // baked position, or a settle frame after a discrete edit already baked)
        // needs no bake — drop the pending flag so the gate can go quiet again.
        m_GeometryBakePending = false;
        // A terrain that started to page since the last bake (its store opened) still needs
        // the overlay of the unchanged modifier set.
        BakeAwaitedPageOverlays(world, *terrainService);
        return; // Nothing changed.
    }

    // A PURE streamed-tile wake: neither the modifier set nor the terrain config
    // changed, we are here only to bake tiles that streamed in. It must NEVER take
    // the full-bake path (which re-bakes + version-bumps every resident tile — the
    // E6-review#3 churn, and also the redundant whole-tile re-fill in a modifier-
    // free streaming scene). The scoped BakeTiledStreamedTiles handles it, applying
    // modifiers only to tiles that actually intersect one and leaving the rest
    // (including all tiles in a modifier-free scene) as their already-final
    // streamed base.
    const bool streamedTileWakeOnly =
        newTilesNeedBake && hash == m_LastModifierHash && !baseRefillNeeded;

    // Decide bake scope. A region re-bake is exact when a previous bake exists
    // to diff against, on every terrain whose own state is unchanged (the bake
    // loop gives the others a full bake). The dirty region is the union of old
    // AND new bounds of every modifier whose state changed (a moved stamp
    // dirties both where it was and where it is; the base is deterministic per
    // sample, so re-baking just the region reproduces a full bake exactly).
    //
    // Height and splat dirt are tracked separately: PaintLayer modifiers only
    // touch the splatmap, and a paint-only change must NOT re-bake heights or
    // bump HeightfieldVersion (which would re-cook the physics collider every
    // paint-drag frame). Every height change also dirties the splat (slope-
    // and height-based weights follow the heights).
    bool fullBake = !streamedTileWakeOnly;
    // In world meters; each terrain takes them in its bake frame.
    WorldDirtyUnion heightDirty;
    WorldDirtyUnion splatDirty;
    // Classify what drove this frame's diff: a geometry change (a modifier/zone
    // moved, rotated, scaled, a param edit, or was added/removed) vs a pure
    // payload edit (a brush stroke). Only pure-geometry drags are coalesced.
    bool anyGeometryChange = false;
    bool anyPayloadChange = false;
    auto addDirtyBounds = [&](bool splatOnly, const Mathematics::WorldBounds& box) {
        splatDirty.Add(box);
        // Splat-only modifiers (PaintLayer, PaintZone, a paint-only volume)
        // never touch heights.
        if (!splatOnly)
            heightDirty.Add(box);
    };

    if (!streamedTileWakeOnly && m_HasBaselineBake)
    {
        fullBake = false;

        // Match current modifiers against the last bake by (entity, type).
        std::vector<bool> matched(m_LastBakeSnapshot.size(), false);
        for (size_t i = 0; i < modifiers.size(); ++i)
        {
            const auto& mod = modifiers[i];
            const ModifierBakeSnapshot* prev = nullptr;
            for (size_t j = 0; j < m_LastBakeSnapshot.size(); ++j)
            {
                const auto& snap = m_LastBakeSnapshot[j];
                if (!matched[j] && snap.Entity == mod.Entity && snap.ModType == mod.ModType)
                {
                    matched[j] = true;
                    prev = &snap;
                    break;
                }
            }

            if (!prev)
            {
                // Added modifier: dirty its bounds.
                anyGeometryChange = true;
                addDirtyBounds(mod.IsSplatOnlyModifier(), ExactModifierBox(mod));
            }
            else if (prev->GeometryHash != modifierGeometryHashes[i])
            {
                // Moved / rotated / scaled / re-parameterized: dirty where it
                // was AND where it is (a zone's move rides this exactly like the
                // existing modifiers — old ∪ new bounds).
                anyGeometryChange = true;
                addDirtyBounds(mod.IsSplatOnlyModifier(), prev->Box);
                addDirtyBounds(mod.IsSplatOnlyModifier(), ExactModifierBox(mod));
            }
            else if (prev->PayloadVersion != mod.DataVersion || prev->PayloadGuid != mod.PayloadGuid)
            {
                anyPayloadChange = true;
                // Only the payload changed: dirty the world footprint of the texels changed since the last
                // bake read it (all of them after a whole replacement), or the whole zone when the zone reads
                // another payload or its payload is absent.
                TerrainService::ZonePayloadRepair repair;
                repair.Whole = true;
                if (prev->PayloadGuid == mod.PayloadGuid)
                    repair = terrainService->ZonePayloadRepairSince(mod.PayloadGuid, prev->PayloadVersion);
                if (repair.Whole || repair.Width < 2 || repair.Height < 2)
                {
                    addDirtyBounds(mod.IsSplatOnlyModifier(), ExactModifierBox(mod));
                }
                else if (!repair.Texels.IsEmpty())
                {
                    const Mathematics::Rect footprint =
                        ZoneTexelsWorldRect(mod, repair.Texels, repair.Width, repair.Height);
                    addDirtyBounds(mod.IsSplatOnlyModifier(), ZoneRectBox(mod, footprint));
                }
            }
        }
        for (size_t j = 0; j < m_LastBakeSnapshot.size(); ++j)
        {
            if (matched[j])
                continue;
            // Removed modifier: dirty where it was.
            anyGeometryChange = true;
            const auto& snap = m_LastBakeSnapshot[j];
            addDirtyBounds(snap.SplatOnly, snap.Box);
        }

        // Combined hash changed but no per-modifier difference was found
        // (fold collision): fall back to a full bake rather than skip work.
        // A wake for streamed-in tiles only (the modifier hash is unchanged) keeps the
        // region path (BakeTiledStreamedTiles). The compare takes the terrain state of
        // the last bake: a terrain-state change alone is no collision.
        const uint64 hashAtLastTerrainState =
            modifiers.empty() ? 0 : HashCombine(modifierStackHash, m_LastTerrainStateHash);
        if (!splatDirty.Any && hashAtLastTerrainState != m_LastModifierHash)
            fullBake = true;
    }

    // Throttled live preview of a pure-geometry drag: while the editor signals an
    // interactive transform drag, re-bake the affected old∪new region at a bounded
    // wall-clock cadence instead of every frame, so the modifier's effect updates
    // live as it is placed. The mouse-up settle bake (forced above the moment the
    // drag ends) lands the final position byte-identically. Never coalesce a frame
    // that also edited a payload (a stroke needs live, region-scoped feedback), a
    // full / streaming bake (those must land promptly), or the settle bake itself.
    bool previewBakeThisFrame = false;
    if (interactiveDrag && anyGeometryChange && !anyPayloadChange && !forceSettleBake
        && !fullBake && !terrainStateChanged && !streamedTileWakeOnly && !newTilesNeedBake)
    {
        m_GeometryBakePending = true;
        const auto now = PreviewNow();
        if (!m_HasPreviewBakeBaseline)
        {
            // First bake-worthy frame of the drag: start the cadence clock and
            // defer once, so grabbing a gizmo never hitches on frame one (and the
            // synchronous #530 settle oracle, whose whole drag spans far less than
            // one interval, still observes no mid-drag re-bake).
            m_PreviewBakeBaseline = now;
            m_HasPreviewBakeBaseline = true;
            return;
        }
        const float32 elapsedMs =
            std::chrono::duration<float32, std::milli>(now - m_PreviewBakeBaseline).count();
        if (elapsedMs < m_PreviewIntervalMs)
        {
            return; // Throttled: the previous preview stays on screen this frame.
        }
        // Interval elapsed — bake a live preview this frame. The bake below updates
        // the snapshot to this position; the settle diff then spans last-preview ∪
        // final, still an exact region bake, so the released result is unchanged.
        previewBakeThisFrame = true;
    }

    // Bake-cost timer for the adaptive backoff (used only for a preview bake).
    const auto previewBakeStart = PreviewNow();

    // Everything past here re-bakes. Ground moves on a full bake or on region dirt
    // that carries height; a splat-only pass leaves every height byte-identical, so
    // it must not bump this and make composed-ground consumers rebuild for nothing.
    if (fullBake || terrainStateChanged || heightDirty.Any)
    {
        ++m_AppliedGroundRevision;
        // The applied-ground cells are in world 32 bits: the frame of the anchor 0.
        RaiseAppliedGround(fullBake || terrainStateChanged, heightDirty.InFrame(TerrainBakeFrame{}));
    }

    // A Flat terrain's base relief, as the extraction system provisions it (CompareTiledTerrainConfig).
    const std::optional<GeneratedNoiseRelief> generatedNoise = ResolveGeneratedNoiseRelief(world);
    FlatMap<ECS::EntityHandle, TerrainBakeRecord> bakeRecords;

    // Apply modifiers to all active terrains.
    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity,
                  const Components::Terrain& terrain,
                  const Components::WorldTransform& worldXf)
        {
            const Mathematics::Vector3 position = worldXf.GetPosition() - Mathematics::WorldPosition{};
            // The bake frame of the current transform. For a tiled terrain it equals the frame that the first step
            // of Update stored (WriteTiledTerrainCorners).
            const TerrainBakeFrame frame(worldXf.GetPosition(), terrain.SizeX, terrain.SizeZ);
            const float32 originX = frame.CornerX();
            const float32 originZ = frame.CornerZ();
            // The terrain's own world Y: heightfield samples are read back as
            // `normalized * HeightScale + originY`, so world-authored effect
            // targets have to be measured against it.
            const float32 originY = position.y;

            // A terrain whose own state changed since its last bake, or that missed bakes, takes a full bake; the
            // others keep this bake's scope.
            const uint64 terrainState = TerrainStateHashOf(world, *terrainService, entity, terrain, worldXf);
            const TerrainBakeRecord* lastBake = m_TerrainBakeRecords.Find(entity);
            const bool terrainFullBake = fullBake || (lastBake && lastBake->Retiring) ||
                                         (!streamedTileWakeOnly && (!lastBake || lastBake->StateHash != terrainState));
            TerrainBakeRecord& bakeRecord = bakeRecords.GetOrInsert(entity);
            bakeRecord = {.Tiled = TiledTerrainHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration},
                          .StateHash = terrainState};

            // ---- Spherical (planet) path ----
            // A planet has no heightfield: its stack bakes into its modifier height page layer about the entity's
            // exact position, and ignores the planar SizeX/Z origin above.
            if (terrain.Domain == Components::TerrainDomain::Spherical)
            {
                // Flatten cancels the base relief per texel, so it must read the SAME closed-form
                // params the renderer/collider use (via the entity's TerrainPlanetRelief, or the
                // default when absent — the pre-relief-component surface).
                const auto* reliefPtr = world.GetComponent<Components::TerrainPlanetRelief>(entity);
                const Components::TerrainPlanetRelief relief =
                    reliefPtr ? *reliefPtr : Components::TerrainPlanetRelief{};
                const float32 texel = terrain.SamplesPerMeter > 0.0f ? 1.0f / terrain.SamplesPerMeter : 0.0f;
                const uint32 faceSamples = PlanetFaceSamples(terrain.PlanetRadius, texel);
                if (faceSamples == 0u)
                    return; // the planet streams no height pages (TerrainHeightPageDriver logs why)
                BakeSphereModifiers(*terrainService, entity, faceSamples, terrain.PlanetRadius,
                                    worldXf.GetPosition(), relief, modifiers, modifierGeometryHashes,
                                    terrainFullBake);
                return;
            }

            // A planar terrain bakes the stack and the dirty area in its own frame.
            const ModifierStack& frameStack = *m_StackFrames->Find(frame.Anchor());
            const std::vector<ResolvedModifier>& frameModifiers = frameStack.AppliedModifiers;
            const DirtyUnion frameHeightDirty = heightDirty.InFrame(frame);
            const DirtyUnion frameSplatDirty = splatDirty.InFrame(frame);
            const uint64 frameZonesStamp = TerrainColorMapBaker::FrameZonesStamp(frameStack.ColorZonesStamp, frame);

            // ---- Tiled terrain path ----
            if ((terrain.TiledTerrainHandle != 0 || terrain.TiledTerrainGeneration != 0))
            {
                TiledTerrainHandle tiledHandle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
                auto* tiled = terrainService->GetTiledTerrainData(tiledHandle);
                if (!tiled)
                    return;

                // The extraction system replaces a set whose config stops matching its component (a base change at
                // once, a size or density change once it settles). Until then, a set that matched at its last bake is
                // on screen and bakes only its tiles that have no bake yet; the terrain's next bake is full.
                const TiledTerrainEdit configEdit =
                    terrainService->CompareTiledTerrainConfig(tiled->Config, terrain, generatedNoise);
                bakeRecord.ConfigMatched = !configEdit.BaseChanged && !configEdit.Structural();
                if (!bakeRecord.ConfigMatched && lastBake && lastBake->Tiled == tiledHandle && lastBake->ConfigMatched)
                {
                    bakeRecord = *lastBake;
                    bakeRecord.Retiring = true;
                    // A base change destroys the set in this frame (StepTiledReprovision): it bakes nothing.
                    if (configEdit.BaseChanged)
                        return;
                    std::vector<TileCoord> arrivals;
                    BakeTiledStreamedTiles(*tiled, terrain.HeightScale, originY, frameModifiers, arrivals);
                    if (tiled->AwaitsPageOverlay())
                        BakeHeightPageOverlay(*tiled, terrain.HeightScale, originY, frameModifiers, false, DirtyUnion{},
                                              GpuHeightBakeTerrainRefusal(*tiled, terrain.HeightScale) !=
                                                  GpuHeightBakeRefusalReason::None);
                    return;
                }

                // Region-scoped tiled bake (E6): only tiles intersecting an
                // edit's dirty rects re-bake, each at region cost. A full bake
                // (first bake, tile streamed in, terrain-set change) still walks
                // every resident tile. Both are bit-exact — the world-space base
                // and region-clamped modifiers are deterministic per sample.
                //
                // GPU height bake (slice-1c, GE_TERRAIN_GPU_BAKE): when the flag is on, this
                // terrain is whole-resident (extraction set AtlasGpuBakeEligible last frame), and
                // every height modifier is a slice-1 GPU type, SKIP the CPU per-texel eval — the
                // bake functions only record the affected tiles into GpuBakeBatch, the extraction
                // system dispatches them, and the stroke-settle readback refreshes the CPU store.
                //
                // The kernel composes the tile noise as its base (BaseFreq/BaseGain/... below), so a
                // terrain with any other base keeps the CPU bake, which fills from that base.
                std::vector<ModifierGpu> gpuMods;
                const GpuHeightBakeRefusalReason terrainRefusal =
                    GpuHeightBakeTerrainRefusal(*tiled, terrain.HeightScale);
                uint32 otherModifierRefusals = 0;
                const GpuHeightBakeRefusal modifierRefusal =
                    PackModifiersForGpuBake(frameModifiers, gpuMods, otherModifierRefusals);
                const bool gpuEvalSkip = terrainRefusal == GpuHeightBakeRefusalReason::None &&
                                         modifierRefusal.Reason == GpuHeightBakeRefusalReason::None;
                RecordHeightBakeDecision(*tiled, entity, terrainRefusal, modifierRefusal, otherModifierRefusals);
                tiled->GpuBakeBatch.Clear();

                std::vector<TileCoord> bakedTiles;
                if (terrainFullBake)
                {
                    BakeTiledFull(*tiled, terrain.HeightScale, originY, bakedTiles, gpuEvalSkip);
                }
                else
                {
                    BakeTiledRegion(*tiled, terrain.HeightScale, originY, frameModifiers,
                                    frameHeightDirty, frameSplatDirty, bakedTiles, gpuEvalSkip);
                    // Streamed-in tiles always take the CPU bake (their atlas slot may not be
                    // assigned yet); the GPU eval-skip covers only the edit's dirty region.
                    BakeTiledStreamedTiles(*tiled, terrain.HeightScale, originY, frameModifiers,
                                           bakedTiles);
                    // A streamed tile can also intersect a modifier's dirty rect
                    // in the same frame; keep one line per tile in the signal.
                    std::sort(bakedTiles.begin(), bakedTiles.end());
                    bakedTiles.erase(std::unique(bakedTiles.begin(), bakedTiles.end()),
                                     bakedTiles.end());
                }
                // The height pages carry the same modifiers as the tiles (Q1 (a)): what they add
                // to the base pages, over the whole terrain, not only its resident tiles.
                if (terrainFullBake || frameHeightDirty.Any || tiled->AwaitsPageOverlay())
                    BakeHeightPageOverlay(*tiled, terrain.HeightScale, originY, frameModifiers, terrainFullBake, frameHeightDirty,
                                          terrainRefusal != GpuHeightBakeRefusalReason::None);
                if (terrainFullBake || frameHeightDirty.Any || frameSplatDirty.Any)
                    PublishSurfaceChanged(*tiled, terrainFullBake, frameHeightDirty, frameSplatDirty);

                // Falsifiable runtime signal (GE_TERRAIN_TILE_DEBUG): one line
                // per edit frame naming the tiles baked + the world dirty rect.
                // A region bake that touched no tile (edit outside the terrain)
                // and every idle frame (gated out before reaching here) stay
                // silent — the same discipline as CBT.Edit.
                static const bool kTileBakeDebug = IsTileStreamDebugEnabled();
                if (kTileBakeDebug && !bakedTiles.empty())
                {
                    // Signed (x,z) pairs — tile coords can be negative, so a
                    // linear Z*width+X id would print garbage for those.
                    std::string ids;
                    for (size_t i = 0; i < bakedTiles.size(); ++i)
                    {
                        if (i != 0) ids += ',';
                        ids += '(' + std::to_string(bakedTiles[i].X) + ','
                             + std::to_string(bakedTiles[i].Z) + ')';
                    }
                    if (frameHeightDirty.Any || frameSplatDirty.Any)
                    {
                        const DirtyUnion& r = frameHeightDirty.Any ? frameHeightDirty : frameSplatDirty;
                        Logger::Log::Info("Terrain.TileBake tiles=[{}] region=({},{},{},{})",
                                          ids, r.MinX, r.MinZ, r.MaxX, r.MaxZ);
                    }
                    else
                    {
                        Logger::Log::Info("Terrain.TileBake tiles=[{}] region=full", ids);
                    }
                }

                // GPU height bake (slice-1b, GE_TERRAIN_GPU_BAKE): the bake above recorded each
                // baked tile's rect into GpuBakeBatch.Tiles (when the flag + this-frame eligibility
                // held). If every height modifier is a slice-1 GPU type, pack the modifier rows so
                // the extraction system re-runs the SAME height evaluation on the GPU (write-through
                // into the atlas slots). The CPU bake above stays authoritative for physics / normal
                // / splat; the GPU produces the sampled atlas height.
                if (gpuEvalSkip && !tiled->GpuBakeBatch.Tiles.empty())
                {
                    tiled->GpuBakeBatch.Modifiers = std::move(gpuMods);
                    tiled->GpuBakeBatch.HeightScale = terrain.HeightScale;
                    tiled->GpuBakeBatch.TerrainOriginY = originY;
                    const Terrain::TerrainNoiseStack& noise = *tiled->Config.Base.Noise;
                    tiled->GpuBakeBatch.BaseFreq = noise.TopFrequency;
                    tiled->GpuBakeBatch.BaseGain = noise.Gain;
                    tiled->GpuBakeBatch.BaseOctaves = noise.Octaves;
                    tiled->GpuBakeBatch.BaseSeed = noise.TopSeed;
                    tiled->GpuBakeBatch.BaseAmplitude = noise.Amplitude;
                    // GPU splat: the kernel derives the procedural classification and composites
                    // the authored surface-rule rows on top, so the pass runs whenever the packer
                    // can express every splat writer in the bake. A PAINT modifier still cannot be
                    // expressed — the CPU splat is then a procedural-plus-paint composite the GPU
                    // would overwrite — so a paint-carrying bake keeps the CPU splat until settle.
                    tiled->GpuBakeBatch.SplatEligible = PackSurfaceRulesForGpuSplat(
                        frameModifiers, tiled->GpuBakeBatch.SurfaceRules,
                        tiled->GpuBakeBatch.SurfaceRuleConditions);
                    // Eval-skip left the CPU heightfield stale — the readback of every dispatched
                    // tile is load-bearing (refreshes physics / normal / splat at settle).
                    tiled->GpuBakeBatch.Settle = true;
                    tiled->GpuBakeBatch.Pending = true;
                }
                return;
            }

            // ---- Single-terrain path ----
            TerrainHandle handle{terrain.TerrainDataHandle, terrain.TerrainDataGeneration};
            auto* data = terrainService->GetTerrainData(handle);
            if (!data)
                return;

            const uint32 w = data->Heightfield.GetWidth();
            const uint32 h = data->Heightfield.GetHeight();
            if (w < 2 || h < 2)
                return;

            // Stage-A base source (§3.1), resolved once per terrain. The
            // decoded heightmap is GUID-cached in the service, so region
            // fills sample exactly the data a full fill does.
            std::shared_ptr<const Terrain::HeightfieldData> baseHeightmap;
            if (terrain.BaseSource == Components::TerrainBaseSource::HeightmapAsset
                && !terrain.TerrainAssetGuid.IsNull())
            {
                baseHeightmap = terrainService->ResolveHeightmapAsset(terrain.TerrainAssetGuid.ToGuid());
            }

            if (!terrainFullBake)
            {
                // Convert the world-space dirty unions to sample regions using
                // the same mapping as the apply helpers (min: trunc, max:
                // trunc + 1), padded against boundary rounding. The splat
                // region gets one extra sample of padding because splat texels
                // read neighbor heights (central-difference slope).
                const float32 spacingX = data->Config.WorldSizeX / static_cast<float32>(w - 1);
                const float32 spacingZ = data->Config.WorldSizeZ / static_cast<float32>(h - 1);
                auto toSampleRect = [&](const DirtyUnion& u, int32 pad,
                                        int32& outMinX, int32& outMinZ,
                                        int32& outMaxX, int32& outMaxZ) -> bool {
                    if (!u.Any)
                        return false;
                    outMinX = std::max(0, ModifierSampleIndex(u.MinX, originX, spacingX) - pad);
                    outMinZ = std::max(0, ModifierSampleIndex(u.MinZ, originZ, spacingZ) - pad);
                    outMaxX = std::min(static_cast<int32>(w - 1),
                                       ModifierSampleIndex(u.MaxX, originX, spacingX) + 1 + pad);
                    outMaxZ = std::min(static_cast<int32>(h - 1),
                                       ModifierSampleIndex(u.MaxZ, originZ, spacingZ) + 1 + pad);
                    return outMinX <= outMaxX && outMinZ <= outMaxZ;
                };

                int32 hMinX = 0, hMinZ = 0, hMaxX = 0, hMaxZ = 0;
                const bool heightsInRegion = toSampleRect(frameHeightDirty, 1, hMinX, hMinZ, hMaxX, hMaxZ);
                int32 sMinX = 0, sMinZ = 0, sMaxX = 0, sMaxZ = 0;
                const bool splatInRegion = toSampleRect(frameSplatDirty, 2, sMinX, sMinZ, sMaxX, sMaxZ);
                if (!heightsInRegion && !splatInRegion)
                    return; // Dirty region doesn't touch this terrain.

                // The height range after this frame's edit: the data range from the
                // region-patched quadtree root (O(1)), widened to the nominal band. Only a
                // height edit can move it, so a paint-only change keeps the committed range.
                float32 newMinH = data->HeightRangeMinH;
                float32 newMaxH = data->HeightRangeMaxH;
                if (heightsInRegion)
                {
                    // Region re-bake: reset the region to the base source,
                    // then apply ALL modifiers clamped to it. Samples outside
                    // kept their previous bake, and every modifier covering
                    // them is unchanged, so the result matches a full bake
                    // everywhere.
                    BakeSingleTerrainHeights(*data, terrain.BaseSource, baseHeightmap.get(), originX, originY,
                                             originZ, frame.ExactCorner(), frameModifiers, hMinX, hMinZ, hMaxX, hMaxZ);

                    // Node min/max must follow the height changes. Patch only the
                    // quadtree nodes over the edited rect instead of a full
                    // O(all-samples) rebuild — bit-identical for unchanged nodes —
                    // and take the new global range from the tree root. Falls back
                    // to a full sample scan only when the finest level can't tile
                    // the field (a resolution clamped below its LOD-implied size).
                    if (!terrainService->PatchQuadtreeRegion(handle, hMinX, hMinZ, hMaxX, hMaxZ,
                                                             newMinH, newMaxH))
                    {
                        newMinH = kHeightRangeSeedMin;
                        newMaxH = kHeightRangeSeedMax;
                        for (uint32 sz = 0; sz < h; ++sz)
                            for (uint32 sx = 0; sx < w; ++sx)
                            {
                                const float32 s = data->Heightfield.GetSample(sx, sz);
                                newMinH = std::min(newMinH, s);
                                newMaxH = std::max(newMaxH, s);
                            }
                    }
                    WidenToNominalHeightBand(newMinH, newMaxH, kNominalHeightBandTop);
                }

                const bool splatBaked = data->SplatmapWidth == w && data->SplatmapHeight == h
                                        && !data->Splatmap.empty();

                // The splat rules read heights in meters, so a region splat of the touched rect
                // is exact. A first splat bake or a size change generates the whole splat, and
                // ResetSplatmapAndCommitRange sets SplatmapFullDirty for a full-texture upload.
                const bool splatWasFull = !splatBaked || !data->HeightRangeValid;
                if (splatWasFull)
                {
                    data->ResetSplatmapAndCommitRange();
                    BakeSingleTerrainSplat(*data, originX, originZ, frame.ExactCorner(), /*resetRect*/ false, frameModifiers, 0, 0,
                                           static_cast<int32>(data->SplatmapWidth) - 1,
                                           static_cast<int32>(data->SplatmapHeight) - 1);
                }
                else
                {
                    if (splatInRegion)
                        BakeSingleTerrainSplat(*data, originX, originZ, frame.ExactCorner(), /*resetRect*/ true, frameModifiers,
                                               sMinX, sMinZ, sMaxX, sMaxZ);
                    if (heightsInRegion)
                    {
                        data->HeightRangeMinH = newMinH;
                        data->HeightRangeMaxH = newMaxH;
                    }
                }
                if (splatWasFull)
                    data->MarkSplatChanged();
                else if (splatInRegion && splatBaked)
                    data->MarkSplatChanged({sMinX, sMinZ, sMaxX + 1, sMaxZ + 1});
                else
                    data->SplatmapDirty = true;

                if (heightsInRegion)
                {
                    // Heights changed: mark the upload rect and bump
                    // HeightfieldVersion (max is exclusive, like MarkFullDirty).
                    // Paint-only changes skip this entirely so splat drags never
                    // re-cook the physics heightfield.
                    data->MarkRegionDirty(hMinX, hMinZ, hMaxX + 1, hMaxZ + 1);
                }
                return;
            }

            const auto heightStart = std::chrono::steady_clock::now();
            const bool heightParallel =
                BakeSingleTerrainHeights(*data, terrain.BaseSource, baseHeightmap.get(), originX, originY, originZ,
                                         frame.ExactCorner(), frameModifiers, 0, 0, static_cast<int32>(w - 1),
                                         static_cast<int32>(h - 1));
            const auto splatStart = std::chrono::steady_clock::now();
            data->ResetSplatmapAndCommitRange();
            BakeSingleTerrainSplat(*data, originX, originZ, frame.ExactCorner(), /*resetRect*/ false, frameModifiers, 0, 0, static_cast<int32>(data->SplatmapWidth) - 1,
                                   static_cast<int32>(data->SplatmapHeight) - 1);
            if (BakeTimingEnabled())
                Logger::Log::Info("Terrain.BakeTiming single heightMs={} splatMs={} samples={} parallel={}",
                    std::chrono::duration<double, std::milli>(splatStart - heightStart).count(),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - splatStart).count(),
                    static_cast<uint64>(w) * h, heightParallel ? 1 : 0);

            data->MarkFullDirty();
            data->MarkSplatChanged();
            // The colour map follows the splat it was composed over: it is composed now.
            std::vector<float64> colorExactX;
            std::vector<float64> colorExactZ;
            FillExactGridAxes(originX, originZ, data->Config.WorldSizeX, data->Config.WorldSizeZ, frame.ExactCorner(),
                              data->Heightfield.GetWidth(), data->Heightfield.GetHeight(), colorExactX, colorExactZ);
            const TerrainColorComposeInputs colorInputs = TerrainColorMapBaker::SingleTerrainInputs(
                *data, originX, originZ, colorExactX, colorExactZ, TerrainColorMapBaker::ResolveGroundWrite(world, entity),
                frameStack.ColorZones);
            TerrainColorMapBaker::UpdateSingle(
                *data, colorInputs,
                TerrainColorMapBaker::InputsStamp(colorInputs, data->GrassField.Version, frameZonesStamp));
            terrainService->RebuildQuadtree(handle);
        });

    // Record the applied bake for the next region diff. A bake does not change ComputeTerrainStateHash,
    // so the post-bake hash equals the pre-bake one. The per-tile ModifiersApplied flags that the bakes
    // above set keep the next frame quiet for tile streaming.
    m_TerrainBakeRecords = std::move(bakeRecords);
    const uint64 postBakeTerrainStateHash = ComputeTerrainStateHash(world, *terrainService);
    uint64 postBakeHash = 0;
    for (const uint64 modifierHash : modifierHashes)
        postBakeHash = HashCombine(postBakeHash, modifierHash);
    postBakeHash = modifiers.empty() ? 0 : HashCombine(postBakeHash, postBakeTerrainStateHash);

    m_LastModifierHash = postBakeHash;
    m_LastTerrainStateHash = postBakeTerrainStateHash;
    // Keep ConsumeChangeGate's baseline in sync so the gate is also quiet next frame.
    m_LastSeenTerrainStateHash = postBakeTerrainStateHash;
    // Base inputs are bake-invariant (component fields + content versions),
    // so the pre-bake value is the post-bake baseline.
    m_LastBaseInputHash = baseInputHash;
    m_HasBaseInputBaseline = true;
    m_HasBaselineBake = true;
    m_LastBakeSnapshot.clear();
    m_LastBakeSnapshot.reserve(modifiers.size());
    for (size_t i = 0; i < modifiers.size(); ++i)
    {
        const auto& mod = modifiers[i];
        m_LastBakeSnapshot.push_back(ModifierBakeSnapshot{
            mod.Entity, mod.ModType, modifierGeometryHashes[i], mod.DataVersion, mod.PayloadGuid,
            ExactModifierBox(mod), mod.ExactPosition, ModifierFootprintRadius(mod),
            mod.IsSplatOnlyModifier(), IsSphereSupportedModifier(mod)});
    }

    // A bake ran this frame. Keep the pending flag only while a drag is still in
    // progress (a mid-drag preview) so the release still fires a settle — clear it
    // once the drag ended (settle bake) or this bake wasn't a coalesced drag at
    // all, so the gate can go quiet.
    if (!interactiveDrag)
        m_GeometryBakePending = false;

    // Live-preview throttle bookkeeping: only a mid-drag preview bake re-times the
    // cadence and drives the adaptive backoff. Re-baseline from the END of the bake
    // so the bake's own duration isn't charged against the next interval, then set
    // the next interval from the measured main-thread bake cost (kPreviewBudget-
    // Fraction): a cheap bake floors to ~every-other-frame; an expensive CPU bake
    // widens toward the cap so the drag can never collapse back to the #530 per-
    // frame single-digit fps.
    if (previewBakeThisFrame)
    {
        const float32 bakeMs =
            std::chrono::duration<float32, std::milli>(PreviewNow() - previewBakeStart).count();
        m_PreviewBakeBaseline = PreviewNow();
        if (!m_PreviewIntervalPinned)
            m_PreviewIntervalMs = std::clamp(bakeMs * kPreviewBudgetFraction,
                                             kMinPreviewIntervalMs, kMaxPreviewIntervalMs);
        ++m_DragPreviewBakeCount;
    }
}

std::shared_ptr<const DecodedStampMask> TerrainModifierSystem::ResolveStampMask(const GUID& guid)
{
    if (const std::shared_ptr<const DecodedStampMask>* cached = m_StampMaskCache.Find(guid))
        return *cached;

    DecodedStampMask mask;
    mask.ContentVersion = m_StampMaskVersions.GetOrInsert(guid);
    mask.LoadFailed = true;

    auto& engine = EngineCore::GetInstance();
    if (engine.IsInitialized())
    {
        AssetMetadata meta{};
        if (engine.GetAssetManager().GetRegistry().TryGetAssetMetadata(guid, meta) && !meta.Path.empty())
        {
            TextureAsset texture(guid, meta.Path);
            if (texture.Load() && texture.GetPixelData() != nullptr
                && texture.GetWidth() > 0 && texture.GetHeight() > 0)
            {
                // R-channel decode into normalized floats. 8-bit integer
                // sources are the accepted v1 path (blend modes hide most
                // banding at sane HeightScale); float sources (EXR/HDR,
                // decoded to *32F) are the high-precision path. 16F and
                // block-compressed formats fall back to flat white.
                const uint32 width = texture.GetWidth();
                const uint32 height = texture.GetHeight();
                const uint32 channels = std::max(1u, texture.GetChannels());
                const std::size_t texelCount = static_cast<std::size_t>(width) * height;

                switch (texture.GetFormat())
                {
                case TextureFormat::R8:
                case TextureFormat::RG8:
                case TextureFormat::RGB8:
                case TextureFormat::RGBA8:
                {
                    const uint8* pixels = texture.GetPixelData();
                    constexpr float32 kInv255 = 1.0f / 255.0f;
                    mask.Texels.resize(texelCount);
                    for (std::size_t i = 0; i < texelCount; ++i)
                        mask.Texels[i] = static_cast<float32>(pixels[i * channels]) * kInv255;
                    mask.Width = width;
                    mask.Height = height;
                    mask.LoadFailed = false;
                    break;
                }
                case TextureFormat::R32F:
                case TextureFormat::RG32F:
                case TextureFormat::RGB32F:
                case TextureFormat::RGBA32F:
                {
                    const auto* pixels = reinterpret_cast<const float32*>(texture.GetPixelData());
                    mask.Texels.resize(texelCount);
                    for (std::size_t i = 0; i < texelCount; ++i)
                        mask.Texels[i] = pixels[i * channels];
                    mask.Width = width;
                    mask.Height = height;
                    mask.LoadFailed = false;
                    break;
                }
                default:
                    break;
                }
            }
        }

        if (mask.LoadFailed)
        {
            Logger::Log::Warning("TerrainStampEffect: failed to decode stamp mask {} — using flat white",
                                 guid.ToString());
        }
    }

    return m_StampMaskCache.InsertOrAssign(guid, std::make_shared<const DecodedStampMask>(std::move(mask)));
}

void TerrainModifierSystem::SeedDecodedStampMaskForTests(const GUID& guid,
                                                         std::vector<float32> texels,
                                                         uint32 width, uint32 height)
{
    DecodedStampMask mask;
    mask.Texels = std::move(texels);
    mask.Width = width;
    mask.Height = height;
    mask.ContentVersion = m_StampMaskVersions.GetOrInsert(guid);
    mask.LoadFailed = false;
    m_StampMaskCache.InsertOrAssign(guid, std::make_shared<const DecodedStampMask>(std::move(mask)));
}

void TerrainModifierSystem::SetPreviewClockForTests(std::chrono::steady_clock::time_point now)
{
    m_HasTestClock = true;
    m_TestClockNow = now;
}

void TerrainModifierSystem::AdvancePreviewClockForTests(float32 milliseconds)
{
    m_HasTestClock = true;
    m_TestClockNow += std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float32, std::milli>(milliseconds));
}

void TerrainModifierSystem::SetPreviewIntervalForTests(float32 milliseconds)
{
    m_PreviewIntervalMs = milliseconds;
    m_PreviewIntervalPinned = true;
}

uint64 TerrainModifierSystem::GetTileHeightRescanCountForTests()
{
    return g_TileHeightRescanCount.load(std::memory_order_relaxed);
}

uint64 TerrainModifierSystem::GetGatherCount()
{
    return g_GatherCount.load(std::memory_order_relaxed);
}

void TerrainModifierSystem::DrainAssetInvalidations(TerrainService& terrainService)
{
    for (const GUID& guid : terrainService.TakePendingAssetInvalidations())
    {
        bool relevant = false;

        if (m_StampMaskVersions.Contains(guid))
        {
            m_StampMaskCache.Erase(guid);
            ++m_StampMaskVersions.GetOrInsert(guid);
            relevant = true;
        }

        relevant |= terrainService.EvictDecodedHeightmap(guid);
        relevant |= terrainService.EvictZonePayload(guid);
        // A payload the last gather could not resolve is not in the store: its event is the only wake.
        relevant |= std::find(m_UnresolvedZonePayloads.begin(), m_UnresolvedZonePayloads.end(), guid)
                    != m_UnresolvedZonePayloads.end();

        if (relevant)
            m_ForceGatherAfterAssetEvict = true;
    }
}

} // namespace GameEngine::TerrainECS
