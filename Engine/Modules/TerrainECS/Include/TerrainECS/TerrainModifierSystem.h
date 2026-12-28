#pragma once

#include "Mathematics/Interpolation.h"
#include "TerrainECS/AreaFlatten/AreaReferenceSurfaceCache.h"
#include "TerrainECS/TerrainColorMap/TerrainColorMapBaker.h"
#include "TerrainECS/TerrainSurface/TerrainSurfacePageDriver.h"
#include "TerrainECS/BakeWarningLatch.h"
#include "TerrainECS/ModifierBakeInputs.h"
#include "TerrainECS/TileCompose.h"
#include "TerrainECS/TerrainService.h"
#include "PageStreaming/PageSampleRect.h"
#include "TerrainECS/TerrainRoutePolyline.h"
#include "TerrainECS/Erosion/ErosionFilter.h"
#include "TerrainECS/ModifierStack/TerrainModifierStack.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "ECS/ChangeFilter.h"
#include "ECS/Systems.h"
#include "ECS/ECS.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldBounds.h"
#include "Mathematics/YawRotation.h"
#include "Spline/SplineData.h"
#include "Types/Color.h"
#include "Types/FlatMap.h"
#include "Types/Color.h"
#include "Types/FlatSet.h"
#include "Types/StringId.h"
#include "AssetCore/GUID.h"
#include "JobSystem/CoalescedJobs.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine { class SceneLoadTracker; }
namespace GameEngine::Mathematics { struct AABB; struct Vector2; }
namespace GameEngine::Components { struct WorldTransform; }

namespace GameEngine::PageStreaming
{
struct PageAddress;
struct PageStoreLevel;
enum class PageFieldFormat : uint8;
enum class PageFieldKind : uint8;
} // namespace GameEngine::PageStreaming

namespace GameEngine::TerrainECS
{
class AreaReferenceSurface;
struct BakeBandRegion;
class RuleRowWeights;
class RuleRowWeightsByThread;
enum class ShortLastBand : uint8;
struct TerrainColorGroundWrite;
struct TerrainSurfaceBakeInputs;
struct TerrainGrassComposeRequest;
struct TerrainGrassComposeTarget;
class TerrainModifierStackFrames;
struct FrameGroundDirt;
struct GroundBox;

// ---- Shape falloff ---------------------------------------------------------

// Shape weight [0,1] for a sample `distFromEdge` metres from the shape edge,
// signed POSITIVE INSIDE.
//
// `falloff` and `falloffInward` are the two halves of ONE ramp, not two
// independent bands: the weight leaves 0 at `falloff` metres outside the edge,
// rises monotonically THROUGH the edge, and reaches 1 at `falloffInward` metres
// inside it. Evaluating both halves from a single normalized parameter is what
// keeps them from disagreeing at the edge they share — a rim with both set is
// continuous, with no step at the boundary.
//
// Either half may be 0, collapsing that endpoint onto the edge itself:
// `falloffInward` = 0 gives the flat interior every pre-volume modifier has,
// `falloff` = 0 gives a hard outer edge, and both 0 is a binary in/out mask.
// Those three cases evaluate the same expressions they always have, so a
// single-falloff bake is unchanged to the bit.
inline float32 ShapeFalloffWeight(float32 distFromEdge, float32 falloff, float32 falloffInward)
{
    // Cubic smoothstep on an already-clamped [0,1] parameter.
    auto smooth = [](float32 t) { return t * t * (3.0f - 2.0f * t); };

    if (falloff > 0.0f && falloffInward > 0.0f)
    {
        // One ramp across [-falloff, +falloffInward], the edge falling wherever
        // the two widths put it rather than at a fixed parameter value.
        const float32 t = (distFromEdge + falloff) / (falloff + falloffInward);
        return smooth(Math::Clamp01(t));
    }
    if (distFromEdge <= 0.0f)
    {
        // Outside the shape, or exactly on the edge.
        if (falloff <= 0.0f)
            return 0.0f;
        return smooth(Math::Clamp01(1.0f + distFromEdge / falloff));
    }
    if (falloffInward <= 0.0f)
        return 1.0f;
    return smooth(Math::Clamp01(distFromEdge / falloffInward));
}

// ---- World position -> sample index ----------------------------------------

// Bound on any sample index this conversion produces. Far past the largest
// heightfield the engine can allocate, and small enough that the +1 and the
// small pads the call sites add on top cannot overflow int32.
constexpr int32 kMaxModifierSampleIndex = 1 << 24;

// A region bound past every grid: the bake passes clamp it to the grid they work on.
constexpr int32 kRegionUnbounded = std::numeric_limits<int32>::max();

// Heightfield/splatmap sample index for a world coordinate, clamped in FLOAT
// space before the cast.
//
// float -> int32 conversion is UNDEFINED once the value leaves int32's range,
// and a Shape::Global volume's world bounds are infinite by construction, so
// this clamp is what lets an unbounded footprint flow through the same index
// arithmetic a finite one uses. Truncation is toward zero, matching the bare
// cast bit-for-bit across every index a real terrain can address. A NaN — an
// unresolved spline leaves inverted bounds behind — lands on the low bound.
inline int32 ModifierSampleIndex(float32 world, float32 origin, float32 spacing)
{
    const float32 t = (world - origin) / spacing;
    if (!(t > static_cast<float32>(-kMaxModifierSampleIndex)))
        return -kMaxModifierSampleIndex;
    if (t > static_cast<float32>(kMaxModifierSampleIndex))
        return kMaxModifierSampleIndex;
    return static_cast<int32>(t);
}

// ---- World Y -> normalized height ------------------------------------------

// The Y analogue of ModifierSampleIndex: the heightfield value a WORLD-space Y
// lands on, for a terrain whose entity sits at `terrainOriginY`.
//
// Every consumer of a heightfield sample — CBT's surface (cbt_layout.glsl), the
// editor height query, the collider — reads it as
// `world = normalized * heightScale + terrainOriginY`, so anything AUTHORED in
// world Y has to come back through this inverse before it can be blended into a
// sample. Dropping the origin term is invisible on a terrain at Y = 0 and wrong
// by exactly the terrain's own translation everywhere else.
inline float32 NormalizedHeightForWorldY(float32 worldY, float32 terrainOriginY,
                                         float32 heightScale)
{
    return (worldY - terrainOriginY) / heightScale;
}

// ---- Effect payloads -------------------------------------------------------
// One struct per kind of thing a modifier can DO to a terrain sample. Named (not
// anonymous inside the union) so a resolved effect's payload can be passed and
// filled on its own.
//
// BlendSmoothing is the SmoothMin / SmoothMax blend radius in metres of height;
// the other modes ignore it.

struct ModifierFlattenParams
{
    // PLANAR bake: a true world-space target Y, or — when UseVolumeHeight is set
    // — an offset from the volume's per-sample reference height, itself a world
    // Y (the volume entity's for circle/rectangle volumes, the route's own Y at
    // the nearest station for a SplinePath volume, the area's reference surface
    // for a closed SplineArea one). Either way the resolved target is a world Y,
    // which the bake converts with NormalizedHeightForWorldY.
    //
    // SPHERE bake: read radially instead (FillSphereFlattenEffect) — a planet has
    // no single up for a Y to mean anything.
    float32 TargetHeight;
    bool UseVolumeHeight;
    Components::TerrainModifierBlend Blend;
    float32 BlendSmoothing;

    // Pooling. PoolGroup is read ONLY when Blend is Average: the hash of the
    // authored name (kDefaultHeightPool when unnamed). RespectClaims applies in
    // EVERY blend mode, masking this member's own contribution by (1 - claim).
    // StationSpacing is not here — the geometry belongs to the volume.
    StringId PoolGroup;
    bool RespectClaims;
};

struct ModifierHeightOffsetParams
{
    float32 Offset; // world units, scaled by the volume weight
    Components::TerrainModifierBlend Blend;
    float32 BlendSmoothing;
    // Pooling, same meaning as the flatten's. The pooled value is a
    // DISPLACEMENT, so the pool ADDS the weighted average rather than lerping
    // the ground toward it.
    StringId PoolGroup;
    bool RespectClaims;
};

struct ModifierNoiseParams
{
    // The fBM's first-octave frequency in cycles per meter: 1 / the effect's Feature Size. Every arm
    // (the tiled and untiled bakes, the planet, the GPU row) multiplies a position in meters by it.
    float32 CyclesPerMeter; float32 Amplitude; uint32 Octaves; uint32 Seed;
    float32 Lacunarity; float32 Persistence;
    Components::TerrainModifierBlend Blend;
    float32 BlendSmoothing;
    // Strength 0 means the bake takes the plain fBM path. This is a union
    // member — every fill site sets it explicitly, including to a zeroed
    // ErosionParams when the source component authors no erosion.
    Erosion::ErosionParams Erosion;
    // Pooling, same meaning as the flatten's. The pooled value is a
    // DISPLACEMENT, so overlapping members CROSSFADE between their noise fields
    // instead of summing into twice the roughness.
    StringId PoolGroup;
    bool RespectClaims;
};

/// A decoded stamp mask: R-channel texels in [0, 1], row-major. Immutable once decoded; a stack keeps the masks it
/// reads.
struct DecodedStampMask
{
    std::vector<float32> Texels;
    uint32 Width = 0;
    uint32 Height = 0;
    uint64 ContentVersion = 0;
    bool LoadFailed = false; ///< A negative cache entry: no gather decodes it again until a reload evicts it.
};

struct ModifierStampParams
{
    float32 HeightScale; float32 Rotation;
    Components::TerrainModifierBlend Blend;
    float32 BlendSmoothing;
    // Decoded mask, kept by the ModifierStack that holds this effect. Null = flat white.
    const float32* MaskTexels;
    uint32 MaskWidth; uint32 MaskHeight;
    // Identity + decoded-content version, folded into HashModifierState so mask
    // reassignments and hot-reloads re-bake the stamp's region.
    uint64 MaskGuidHash; uint64 MaskVersion;
    // Pooling, same meaning as the flatten's. The pooled value is a
    // DISPLACEMENT, so two overlapping craters average instead of stacking.
    StringId PoolGroup;
    bool RespectClaims;
};

struct ModifierPaintLayerParams
{
    uint32 LayerIndex; float32 Strength; bool Replace;
    // Masks this stroke's per-texel weight by (1 - claim), read at the slot the
    // effect paints in — the same ownership rule the height effects use.
    bool RespectClaims;
};

// Authored rule rows, resolved. A pointer, not a copy: the ~900-byte block inline would grow every effect that the
// per-texel walk strides over. Kept by the ModifierStack that holds this effect; null with Count 0 when there are no
// rows.
struct ModifierSurfaceRulesParams
{
    const Components::TerrainSurfaceRule* Rules; uint32 RuleCount;
    // Masks the volume weight every row is scaled by, so the whole block defers
    // together. Also refuses the GPU splat pack: the kernel has no ownership
    // buffer, so a packed claim-respecting block would disagree with the CPU.
    bool RespectClaims;
};

// The pool every pooled effect joins unless its author names one, and the id
// ResolvePoolGroup returns for a blank group name.
//
// Blending is the DEFAULT once Average is chosen: routes that cross share their
// ground, because that is what a junction is. Naming a group is how a region opts
// OUT into a system of its own — a road network that must not average with the
// footpaths around it.
//
// Shared by every poolable kind, which is safe because a pool is keyed by
// (kind, group): the default id collides across kinds by construction and the
// kind separates them.
inline constexpr StringId kDefaultHeightPool = 0;

// A ground claim: ownership, no height. Strength scales the volume's own shape
// weight; the bake takes the MAX across claimants.
struct ModifierGroundClaimParams
{
    float32 Strength;
};

struct ModifierSplineParams
{
    float32 HeightOffset; bool FlattenToSpline;
    bool DoPaintLayer; uint32 PaintLayerIndex; float32 PaintStrength;
    Components::TerrainModifierBlend Blend;
};

// The parameters of a zone's payload. ResolvedModifier::ZoneTexels holds the texels and their size. The view
// is empty when no payload is resident (none is assigned, or its decode failed), and then the zone changes nothing.
struct ModifierSculptZoneParams
{
    Components::TerrainModifierBlend Blend;
};

struct ModifierPaintZoneParams
{
    uint32 LayerIndex; float32 Strength;
};

// One entry of a modifier volume's effect stack: what to do, and where in the
// stack to do it. Deliberately carries no shape — the volume owns that, and the
// bake hands the effect a scalar weight (plus, for Flatten, a reference height).
struct ResolvedEffect
{
    // Count is a BOUND, never a value — no ResolvedEffect ever carries it. It
    // exists so that adding a kind MOVES a number, which HashModifierGeometry
    // static_asserts on: a new kind whose parameters are not folded into the
    // geometry hash edits silently and never re-bakes. Keep it last.
    enum class Kind : uint8 { Flatten, HeightOffset, Noise, Stamp, PaintLayer, Rules,
                              GroundClaim, Grass, Color, Count };

    // Effects that only touch the splatmap, never the height. Both bake arms read this: the
    // HEIGHT pack skips these kinds rather than refusing on them (they contribute no height at
    // all), and the SPLAT packer walks exactly this set to decide what the kernel must reproduce.
    static bool IsSplat(Kind k) { return k == Kind::PaintLayer || k == Kind::Rules; }

    struct GrassParams
    {
        float32 HeightScale;
        float32 DensityScale;
        float32 GroundDarkeningScale;
    };

    // Linear colour and strength, each [0,1]: composed into the colour map only. The colour's alpha is unused.
    struct ColorParams
    {
        ColorLinear Linear;
        float32 Strength;
    };

    Kind EffectKind = Kind::Flatten;
    int32 StackOrder = 0;

    union
    {
        ModifierFlattenParams Flatten;
        ModifierHeightOffsetParams HeightOffset;
        ModifierNoiseParams Noise;
        ModifierStampParams Stamp;
        ModifierPaintLayerParams PaintLayer;
        ModifierSurfaceRulesParams Rules;
        ModifierGroundClaimParams GroundClaim;
        GrassParams Grass;
        ColorParams Color;
    };

    ResolvedEffect() : Flatten{} {}
};

// A stamp's mask-sampling basis, made once per modifier: the picture's turn (the entity's yaw plus the
// stamp's Rotation, both in the entity's sense) and the inverse extents (shape plus falloff) onto
// [0,1]² mask UV. Params is null when the modifier has no stamp.
struct StampSampleBasis
{
    const ModifierStampParams* Params = nullptr;
    bool HasMask = false;
    Mathematics::YawRotation Turn;
    float32 InvExtX = 0.0f, InvExtZ = 0.0f;
};

// Resolved modifier data: type-erased snapshot of a modifier component
// combined with its world-space transform. Built once per frame from ECS queries.
struct ResolvedModifier
{
    // A ColorZone never enters the height and splat bake's stack: it composes into the
    // colour map only (TerrainColorMap.h), as a volume's Color effect does.
    enum class Type : uint8 { SculptZone, PaintZone, Volume, ColorZone };

    static bool IsZone(Type t) { return t == Type::SculptZone || t == Type::PaintZone || t == Type::ColorZone; }
    // Zones that only touch the splatmap, never the height.
    static bool IsSplatOnly(Type t) { return t == Type::PaintZone; }

    // Source entity, used to match modifiers across bakes for region diffing.
    ECS::EntityHandle Entity{};
    // The place of the record in the bake order (BakesBefore), written from Priority and
    // Entity before the gather sorts. Never the query's archetype order.
    TerrainBakeOrderKey Order;

    Type ModType;
    Components::TerrainModifierShape Shape;
    float32 Priority;
    bool Enabled;

    // The modifier entity's exact world position; the change hash and the store key read it.
    Mathematics::WorldPosition ExactPosition;
    // The position in the stack's bake frame: ExactPosition minus the anchor, rounded once. The frame's anchor in
    // 32 bits is FrameAnchorX/Z, 0 in the gathered stack; the world-anchored noise reads anchor + frame position.
    Mathematics::Vector3 Position;
    float32 FrameAnchorX = 0.0f;
    float32 FrameAnchorZ = 0.0f;
    // This entry in the frame of ExactPosition.FrameAnchor(): the gathered entry itself in the world frame, else its
    // copy in ModifierStack::OwnFrameModifiers. A sample past the near band evaluates it (SampleFrameOf). Null in a
    // copy and in an entry that no gather made.
    const ResolvedModifier* OwnFrame = nullptr;
    float32 YawRadians; // The entity's turn about +Y: +yaw sends +Z toward +X (YawRotation).
    // A volume entity's basis (turn and scale). A spline-shaped entry's copy reads all of it, so the hashes read it.
    Mathematics::Matrix3x3 EntityBasis;

    // Shape parameters (resolved from component).
    float32 Radius;
    float32 RectHalfX;
    float32 RectHalfZ;
    float32 Falloff;

    // Volume-only shape refinements. FalloffInward is the inner half of the
    // ShapeFalloffWeight ramp Falloff opens (0 = the flat interior every
    // pre-volume modifier has); Weight is the volume's master strength;
    // SplineFillInterior records TerrainVolumeShape::SplineArea (fill a closed
    // loop) against SplinePath (band only); both shapes take their footprint
    // from the analytic curve. StationSpacing is the arc-length step the route
    // below is resampled at — the route feeds only a pooled flatten's
    // per-station heights. Defaults reproduce the pre-volume behaviour exactly.
    float32 FalloffInward = 0.0f;
    float32 Weight = 1.0f;
    float32 StationSpacing = 0.5f;
    bool SplineFillInterior = true;

    // TerrainVolumeShape::Global: no footprint, weight 1 at every sample of
    // every terrain. Carried alongside Shape rather than inside it because
    // Shape is the pre-volume TerrainModifierShape, which has no global member —
    // the same reason SplineFillInterior sits here.
    //
    // The consumers that branch on Shape test this FIRST: the weight ramp
    // (ComputeWeight), the world AABB (ComputeModifierBounds), GPU-bake
    // eligibility (PackModifiersForGpuBake) and sphere support
    // (IsSphereSupportedModifier). Two deliberately do not, because a global
    // never reaches them: MakeStampBasis — the gather refuses a Stamp effect
    // inside a global volume, and the basis carries a defensive guard anyway —
    // and ModifierFootprintRadius, which only sphere-supported modifiers read.
    bool GlobalScope = false;

    // AABB in the stack's bake frame (computed from shape + position + falloff). Infinite on
    // both axes for a global-scoped modifier, which is what makes every
    // footprint-driven consumer — dirty region, tile eligibility, streamed-tile
    // arrival — include it without a special case of its own.
    float32 BoundsMinX, BoundsMinZ;
    float32 BoundsMaxX, BoundsMaxZ;

    // Type-specific data (union-like, selected by ModType). Unused for
    // Type::Volume, whose payload is the Effects stack below, and for Type::ColorZone, whose payload is ZoneTexels.
    union
    {
        ModifierSculptZoneParams SculptZone;
        ModifierPaintZoneParams PaintZone;
    };

    // Type::Volume only: the entity's effect components in stack order. Empty
    // for every other type. Allocated during the (change-gated) gather, so the
    // per-texel bake reads a contiguous, already-ordered span.
    std::vector<ResolvedEffect> Effects;

    // True when this modifier contributes nothing to the heightfield — a paint
    // zone, and a volume whose whole stack is paint effects.
    bool IsSplatOnlyModifier() const
    {
        if (ModType != Type::Volume)
            return IsSplatOnly(ModType);
        if (Effects.empty())
            return true;
        for (const auto& fx : Effects)
            if (!ResolvedEffect::IsSplat(fx.EffectKind))
                return false;
        return true;
    }

    // True when this modifier writes the splatmap at all.
    bool TouchesSplat() const
    {
        if (ModType == Type::Volume)
        {
            for (const auto& fx : Effects)
                if (ResolvedEffect::IsSplat(fx.EffectKind))
                    return true;
            return false;
        }
        return IsSplatOnly(ModType);
    }

    // For Spline modifiers: the resolved spline, kept by the ModifierStack that holds this entry.
    // Not inside the union because it's a pointer alongside the value data.
    const Spline::SplineData* ResolvedSpline = nullptr;

    // A SplinePath volume's resampled route with its per-station heights, kept by the ModifierStack that holds this
    // entry; null for every other volume. Only a pooled flatten reads it (ClosestStationXZ); the footprint stays on
    // ResolvedSpline.
    const RoutePolyline* Route = nullptr;

    // A closed SplineArea volume's reference surface, shared with the modifier system's
    // AreaReferenceSurfaceCache: a rebuild or a removal there frees none that an entry holds.
    // Non-null for exactly the areas whose flatten grades to the volume's height.
    std::shared_ptr<const AreaReferenceSurface> AreaSurface;

    // ---- Zone change tracking (non-union: applies only to zones) ----
    // DataVersion mirrors the store payload's version; the region diff folds it
    // separately from the geometry hash so a pure brush stroke (same transform,
    // new payload) re-bakes only its footprint, not the whole zone (§3.2).
    uint64 DataVersion = 0; // 0 for non-zone modifiers and for a zone with no payload
    GUID PayloadGuid{};     // the payload the region diff asks for the texels to repair

    // A zone's texels as the gather took them; not loaded for a volume and for a zone with no payload.
    // A brush write after the gather goes to a new table, so this one never changes.
    ZoneTexelView ZoneTexels;
};

/// Two hashes of what one modifier writes, both without the version of a zone's payload.
struct ModifierHashes
{
    uint64 Geometry = 0;       ///< Every input.
    uint64 ApartFromCurve = 0; ///< Every input but the curve of a spline shape.
};

/// What one gather resolved: the stacks and all that their entries point at. Each gather makes a new one and writes it
/// only before it gives it out, so a bake that holds it reads the same bytes while later gathers, cache evictions and
/// scene edits run. The Terrain panel's list is another type (TerrainModifierStackEntry, CollectTerrainModifierStack).
/// The gathered stack is in the bake frame of anchor 0; TerrainModifierStackFrames makes the stack of another anchor.
struct ModifierStack
{
    std::vector<ResolvedModifier> AppliedModifiers; ///< The height and splat stack, in bake order.
    /// The volumes that carry grass effects, with those effects only. Apart from the applied stack, so that a
    /// grass-only change does not dirty physics or materials.
    std::vector<ResolvedModifier> GrassModifiers;
    std::vector<ResolvedModifier> ColorZones; ///< The colour writers, in bake order.
    uint64 ColorZonesStamp = 0;               ///< The state of every colour writer, hashed into one value.
    /// The hashes of each entry of the three lists, in the same order. Only the gathered stack holds them.
    std::vector<ModifierHashes> AppliedHashes;
    std::vector<ModifierHashes> GrassHashes;
    std::vector<ModifierHashes> ColorZoneHashes;
    /// What ResolvedSpline, the rule effects and Route point into. Deques: an append moves no earlier entry.
    std::deque<Spline::SplineData> TransformedSplines;
    std::deque<Components::TerrainSurfaceRulesEffect> ResolvedRuleBlocks;
    std::deque<RoutePolyline> RoutePolylines;
    /// The decoded masks that the stamp effects' MaskTexels point into. An eviction from the cache frees none of them.
    std::vector<std::shared_ptr<const DecodedStampMask>> StampMasks;
    /// What ResolvedModifier::OwnFrame of a moved entry points into: one copy in its own frame for each entry of the
    /// three lists whose own frame is not the world frame. Only the gathered stack holds them; it is not resized after
    /// the pointers are set.
    std::vector<ResolvedModifier> OwnFrameModifiers;
    /// A stack in another frame: the gathered stack whose rule blocks, stamp masks and zone tables its entries point
    /// into. Null for the gathered stack.
    std::shared_ptr<const ModifierStack> Gathered;
};

// GPU splat gate + packer, in one call because the answer and the payload come from the same
// walk: the kernel reproduces the procedural classification (slope + altitude) plus any authored
// SURFACE RULE rows, and nothing else.
//
// Returns false — the caller then keeps the byte-identical CPU splat — when the bake carries a
// splat writer the kernel has no twin for: paint of any kind (a PaintLayer/PaintZone component, a
// paint effect on a volume, or a spline painting its path), or a rules volume on a SPLINE shape,
// whose signed-distance field the kernel cannot evaluate, or a rules volume whose box leaves the near
// band of the bake frame. On false the out params are left empty.
//
// On true, `outRules` holds one flattened row per authored rule, each carrying its volume's scope,
// in the order ApplySplatModifiers walks them: modifier priority, then effect stack order. Row
// conditions live in `outConditions`, addressed by the row's ConditionBase — never as an array
// member of the row, which is what keeps the kernel's dynamic index off per-invocation scratch.
bool PackSurfaceRulesForGpuSplat(const std::vector<ResolvedModifier>& mods,
                                 std::vector<SurfaceRuleGpu>& outRules,
                                 std::vector<SurfaceRuleConditionGpu>& outConditions);

// The shape ramp over an already-resolved signed distance from the shape's edge, times the
// volume's master strength — the tail every branch of ComputeWeight shares.
//
// Named because the bake also needs it directly: a SplinePath volume's texel pays one
// O(stations) polyline scan for a sample that carries its GRADE as well as its distance, so the
// bake scans once and finishes the weight here rather than asking ComputeWeight to scan again.
inline float32 VolumeShapeWeight(const ResolvedModifier& mod, float32 distFromEdge)
{
    return ShapeFalloffWeight(distFromEdge, mod.Falloff, mod.FalloffInward) * mod.Weight;
}

// The weight (0-1) a modifier's SCOPE contributes at a world-space XZ position: the shape ramp
// (ShapeFalloffWeight over the shape's signed distance from its edge) times the volume's master
// strength, or the master strength alone for a global, which has no edge for a ramp to cross.
//
// A free function beside the other two, not a member: it reads nothing but its arguments, and the
// GPU splat kernel's GE_SurfaceRuleShapeWeight mirrors it expression for expression — which the
// parity gate can only assert by calling it.
float32 ComputeWeight(const ResolvedModifier& mod, float32 worldX, float32 worldZ);

// The entity's yaw in radians from its world basis: atan2 of the turned +Z's X and Z, so +yaw sends
// +Z toward +X. The bake, the footprint outline and the zone brush all read the turn through it.
float32 ExtractYaw(const Components::WorldTransform& xf);

// The world position of each column and row of a splat grid, and the grid's spacing. A surface
// page takes each texel's position from the tile that owns the sample, so it matches the tile bake.
struct SplatTexelLattice
{
    std::vector<float32> WorldX; // one per texel column
    std::vector<float32> WorldZ; // one per texel row
    // The same columns and rows in world meters, exact: a texel past the near band evaluates each modifier in its
    // own frame from them (SampleFrameOf).
    std::vector<float64> ExactX;
    std::vector<float64> ExactZ;
    float32 SpacingX = 0.0f;
    float32 SpacingZ = 0.0f;
};

// The lattice of a grid of width x height texels that spans the world rect at (originX, originZ) in the bake frame,
// whose first texel is at `exactOrigin` in world meters (Y unused).
SplatTexelLattice MakeGridSplatLattice(float32 originX, float32 originZ, const Mathematics::WorldPosition& exactOrigin,
                                       float32 worldSizeX, float32 worldSizeZ, uint32 width, uint32 height);

// The heights the surface rules of a splat bake measure, and where the splat lies in them. The
// rules' border box shrinks only at the edge of `Field`, so a window that reaches past the splat's
// edge gives the splat a border that goes on across that edge.
struct SurfaceRuleHeights
{
    const Terrain::HeightfieldData* Field = nullptr; // normalized heights
    const SplatTexelLattice* Lattice = nullptr;      // the world position and spacing of each Field sample
    int32 SplatX = 0; // the Field column of splat column 0; negative when Field starts inside the splat
    int32 SplatZ = 0;
};

// Level-0 heights over a rect of a tiled terrain's lattice, normalized as the tiles hold them.
struct SurfaceHeightWindow
{
    PageStreaming::PageSampleRect Rect; // inclusive
    std::vector<float32> Heights;       // row-major over Rect
};

// The samples past its stride on each side that a surface page of `format` reads at a level of
// `spacingMeters`: one for the slope's central difference, and for the splat (Rgba8) and the color
// made from it (Rgba8Srgb) the reach of a rule row's border box too.
uint32 SurfaceHeightReach(PageStreaming::PageFieldFormat format, float32 spacingMeters);

// The sample spacing in meters of page level `level` of a tiled terrain, on the finer of its two
// axes: the axis on which a rule row's border box reaches the most samples.
float32 SurfacePageSpacingMeters(const TiledTerrainConfig& config, uint32 level);

// The heights surface page (pageX, pageZ) of `format` reads at a level shaped `level` with samples
// `spacingMeters` apart: the page's stride and SurfaceHeightReach samples on each side, clipped to the level.
PageStreaming::PageSampleRect SurfaceHeightRect(const PageStreaming::PageStoreLevel& level, uint32 pageX, uint32 pageZ,
                                                PageStreaming::PageFieldFormat format, float32 spacingMeters);

// Bakes the normal of surface page `address` of a level shaped `level`: per texel of the Bc5 stride,
// the central difference of `heights` (over SurfaceHeightRect) at the level's spacing and the component's
// `heightScale`, as the tile bake makes it, stored by EncodeNormalSample. False when the window does not match.
bool BakeSurfaceNormalPage(const TiledTerrainConfig& config, float32 heightScale,
                           const PageStreaming::PageAddress& address, const PageStreaming::PageStoreLevel& level,
                           const SurfaceHeightWindow& heights, std::vector<uint8>& outTexels);

// ECS system that discovers terrain modifier entities, resolves their parameters,
// and applies them to the heightfield and splatmap of affected terrains.
// Scheduled after TransformHierarchy and SplineExtraction (declared edges) and
// BEFORE TerrainExtraction, which depends on it — so a ground edit reaches the
// GPU in the same frame it is made. A grass edit composes off the frame and
// reaches it at the start of the first update after its job finishes.
class TerrainModifierSystem : public ECS::ISystem
{
public:
    TerrainModifierSystem();
    ~TerrainModifierSystem() override;

    const char* GetName() const override { return "TerrainModifierSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

    // Modifier-applied ground for a block of a tiled terrain's own sample lattice,
    // composed on demand — NO TILE NEEDS TO BE RESIDENT.
    //
    // Runs ComposeTileHeights per overlapped tile — the same function the bakes run,
    // over the modifier stack the last bake applied. It resolves purely from world
    // position, so a block equals what those tiles hold once they stream in and
    // bake, including for tiles the camera has streamed out, which the tile store
    // cannot answer for at all. Pinned by
    // TerrainRegionBake.TileHeightsDoNotDependOnNeighbourResidency.
    //
    // The block is addressed in GLOBAL lattice indices: sample (i, j) is world
    // (WorldOriginX + (firstLatticeX + i) * spacing, ...) where spacing is
    // TileWorldSize / (HeightmapWidth - 1). Heights come back NORMALIZED — the
    // units the tile heightfield stores — so a caller scales by HeightScale and
    // offsets by the terrain's world Y.
    //
    // Indices outside the tile grid are left untouched in `outNormalized`; the
    // caller owns "outside the footprint", which is a wall rather than a hole.
    // Returns false only when the terrain carries no usable lattice.
    //
    // `heightScale` and `terrainOriginY` are passed rather than read off the tiled
    // config so they are the SAME values the caller scales the result back through
    // — world-Y effects resolve against them, and a composition that normalized by
    // one scale while its reader multiplied by another would bend the ground.
    [[nodiscard]] bool ComposeTiledGroundBlock(const TiledTerrainData& tiled,
                                               float32 heightScale, float32 terrainOriginY,
                                               int64 firstLatticeX, int64 firstLatticeZ,
                                               uint32 countX, uint32 countZ,
                                               std::vector<float32>& outNormalized) const;

    // Monotonic count of bakes that moved GROUND — a full bake, or a region bake
    // carrying height dirt. A paint-only edit does not bump it, because it leaves
    // every height byte-identical.
    //
    // A consumer of COMPOSED ground must fold this into whatever it uses to decide
    // that the surface changed. Resident tile versions cannot stand in for it: an
    // edit whose footprint lies outside the streamed set moves no resident tile, so
    // a revision built only from tile versions is unchanged while the ground the
    // composition returns has in fact moved.
    [[nodiscard]] uint64 GetAppliedGroundRevision() const { return m_AppliedGroundRevision; }

    // The GetAppliedGroundRevision of the last bake that moved ground in `worldReach` (world XZ), 0
    // before one. It only rises: a bake away from the reach does not change it. A bake raises whole
    // cells (kAppliedGroundCellMetres), so a reach reads a bake up to one cell away.
    [[nodiscard]] uint64 GetAppliedGroundRevisionIn(const Mathematics::AABB& worldReach) const;

    // A copy of what the surface page bake of `tiled` reads (TerrainSurfaceBakeInputs): its lattice, the component's
    // `heightScale`, the ground `write` and the stacks the last bake applied. Main thread only.
    std::shared_ptr<const TerrainSurfaceBakeInputs> SnapshotSurfaceBake(const TiledTerrainData& tiled,
                                                                        float32 heightScale,
                                                                        const TerrainColorGroundWrite& write) const;

    // Bakes the splat of surface page `address` of a level shaped `level` from `heights` (SurfaceHeightRect)
    // under the stack of `inputs`: kPageSampleCount RGBA8 texels, apron included. False when the window
    // does not match. Safe on many threads at once.
    static bool BakeSurfaceSplatPage(const TerrainSurfaceBakeInputs& inputs, const PageStreaming::PageAddress& address,
                                     const PageStreaming::PageStoreLevel& level, const SurfaceHeightWindow& heights,
                                     std::vector<uint8>& outTexels);

    // Bakes the grass control of surface page `address` of a level shaped `level` under the grass
    // regions of `inputs`: kPageSampleCount Rg8 texels (the height and density targets), apron
    // included, by ComposeTerrainGrassField's rule. Reads no heights. Safe on many threads.
    static bool BakeSurfaceGrassPage(const TerrainSurfaceBakeInputs& inputs, const PageStreaming::PageAddress& address,
                                     const PageStreaming::PageStoreLevel& level, std::vector<uint8>& outTexels);

    // Bakes the color of surface page `address` of a level shaped `level` over its splat page
    // `splatTexels`: kPageSampleCount RGBA8 texels by ComposeTerrainColorMap's rule, with the ground
    // write, the grass regions and the color zones of `inputs`. Safe on many threads.
    static bool BakeSurfaceColorPage(const TerrainSurfaceBakeInputs& inputs, const PageStreaming::PageAddress& address,
                                     const PageStreaming::PageStoreLevel& level, std::span<const uint8> splatTexels,
                                     std::vector<uint8>& outTexels);

    // The bake key of `tiled`'s `plane` store: height source `heightKey`, the lattice, the component's `heightScale`,
    // the world Y `originY` and every writer the last bake applied. Zero when nothing writes the
    // plane (GrassControl needs a grass region, Color the ground `write` or a color zone).
    uint64 SurfaceStoreKey(const TiledTerrainData& tiled, PageStreaming::PageFieldKind plane, uint64 heightKey,
                           float32 heightScale, float32 originY, const TerrainColorGroundWrite& write) const;
    // The driver that keeps the surface stores of the tiled terrains current.
    const TerrainSurfacePageDriver& SurfacePages() const { return m_SurfacePages; }

    // Test seam: unit tests run without an AssetManager, so they inject
    // decoded masks directly. Runtime population goes through the gather-time
    // GUID -> path -> TextureAsset decode into the same cache.
    void SeedDecodedStampMaskForTests(const GUID& guid, std::vector<float32> texels,
                                      uint32 width, uint32 height);

    // Test seam: monotonically counts how many times a tile's full heightfield was
    // scanned for its min/max (RefreshTileHeightRange). The tiled global height range
    // is now an O(tiles) aggregate of cached per-tile ranges, so an IDLE tiled terrain
    // must produce ZERO new scans per frame and a region edit must scan only the tiles
    // it touched — never all resident tiles. A perf-regression oracle guards the class
    // of per-frame O(all-samples) rescan that tanked tiled idle fps.
    static uint64 GetTileHeightRescanCountForTests();

    /// The count of modifier gathers in this process, the readback splat's included. It rises when an input of the
    /// bake changes (a modifier, its world transform or an effect); an idle frame, a streamed tile's bake and a
    /// settle bake do not raise it. Any thread.
    static uint64 GetGatherCount();

    /// The Editor turns this on for its world in Edit: each tiled terrain then measures the walls of its flatten
    /// volumes after an edit and logs them (FlattenWall.h). Off by default, so a game measures and logs nothing, and
    /// off in the Editor's Play. A measure that runs when it turns off still lands. Main thread.
    void SetFlattenWallsMeasured(bool measured);

    // Test seam: blocks until every flatten-wall measure started so far has ended; the next Update delivers it.
    void WaitForFlattenWallsForTests();

    // Test seam: the edge of one cell of GetAppliedGroundRevisionIn, in meters.
    static constexpr float32 GetAppliedGroundCellMetresForTests() { return kAppliedGroundCellMetres; }
    // Test seam: the most cells of one changed box that GetAppliedGroundRevisionIn records cell by cell.
    static constexpr int64 GetMaxAppliedGroundCellsPerBoxForTests() { return kMaxAppliedGroundCellsPerBox; }
    // Test seam: the most wide-bake spans GetAppliedGroundRevisionIn keeps.
    static constexpr size_t GetMaxAppliedGroundSpansForTests() { return kMaxAppliedGroundSpans; }

    // Test seam: the closed areas' reference surfaces built since construction. A
    // gather whose areas' inputs did not change builds none.
    uint32 GetAreaSurfaceBuildCountForTests() const { return m_AreaSurfaces.GetBuildCountForTests(); }

    // Test seams for the interactive-drag live-preview throttle. The throttle
    // paces mid-drag preview re-bakes by wall-clock time; tests inject a
    // deterministic clock (and optionally pin the interval so the adaptive
    // backoff leaves it fixed) to drive the cadence without sleeping.
    // GetDragPreviewBakeCountForTests returns how many preview bakes landed
    // during the current or most-recent drag (reset on each drag's first frame).
    void SetPreviewClockForTests(std::chrono::steady_clock::time_point now);
    void AdvancePreviewClockForTests(float32 milliseconds);
    void SetPreviewIntervalForTests(float32 milliseconds);
    uint32 GetDragPreviewBakeCountForTests() const { return m_DragPreviewBakeCount; }
    // Row bands the last bake pass fanned out across the pool; 0 when it ran whole.
    uint32 GetLastBakeBandCountForTests() const { return m_LastBakeBandCount; }
    // The work of the last CPU splat pass of a single terrain or of a tiled terrain's regions: the
    // texels it baked, the samples its rules measured, the most tile rule-height windows it held at
    // once, the window samples it composed rather than read from a tile, and whether jobs of the pool baked it.
    // Terrain.BakeTiming reports the counts.
    struct SplatBakeCounts
    {
        uint64 Texels = 0;
        uint64 MeasuredSamples = 0;
        uint32 WindowPeak = 0;
        uint64 ComposedSamples = 0;
        bool OnPool = false;
    };
    SplatBakeCounts GetLastSplatBakeCountsForTests() const { return m_LastSplatBakeCounts; }
    // Row bands the last streamed arrival's height compose fanned out; 0 when it ran whole.
    uint32 GetLastArrivalHeightBandCountForTests() const { return m_LastArrivalHeightBandCount; }
    // Blocks until the grass compose in flight, if any, has finished; its result swaps in at the
    // start of the next update.
    void WaitForGrassComposeForTests();
    // Blocks until every composed-range evaluation in flight has finished; each result lands at the start of the
    // next update.
    void WaitForComposedRangesForTests();


    // Splat rows one terrain's streamed-in tiles composite a frame at most, across its arrivals. An eighth
    // of a 1025-row tile: on a single-thread build the whole-tile surface-rules splat measured
    // 72 ms (#3408), so a frame pays about 9 ms of it; a threaded build spreads the rows over the
    // pool. A tile shows its coarse splat until its last row is in (ArrivalSplatStandIn).
    static constexpr uint32 kArrivalSplatRowsPerFrame = 128;

private:
    friend struct TerrainModifierSystemTestAccess; // Tests/TerrainModifierSystemTestAccess.h
    // The tile compose runs the bake's own height and splat passes.
    friend void ComposeTile(const ModifierBakeInputs& inputs, const TileComposeRequest& request, ComposedTile& tile,
                            JobSystem::WorkStealingThreadPool* pool);

    // Writes the last gather's stack and its keys on each live tiled terrain, at the end of the update. Does nothing
    // when the stack, the world generation and the change gate's terrain-state hash are as it last wrote them.
    void PublishGatheredStack(ECS::World& world, TerrainService& terrainService);
    // Writes the last gather's stack and its keys on the terrain's tile set, and asks for its composed range again
    // when the height modifiers or the terrain's state changed. A terrain with no live set takes nothing.
    void PublishGatheredStackToTiledTerrain(ECS::World& world, TerrainService& terrainService, ECS::EntityHandle entity,
                                            const Components::Terrain& terrain,
                                            const Components::WorldTransform& worldXf, uint64 worldGeneration);

    // The most steps that the grid of ComposedNormalizedRange takes along the terrain's longer side.
    static constexpr uint32 kComposedRangeSamplesPerSide = 512;
    // The grid's step in bake samples: the smallest power of two that keeps the longer side at or below
    // kComposedRangeSamplesPerSide steps and divides a tile's sample intervals.
    static uint32 ComposedRangeStride(const TiledTerrainConfig& config);
    // The lowest and highest normalized height of the composed ground (ComposeTileHeights) at every stride-th bake
    // sample, tiles on `pool`; a peak or a pit narrower than the grid's spacing can be missed. None with no lattice.
    static std::optional<TerrainHeightRange>
    ComposedNormalizedRange(const TiledTerrainPlacement& placement, float32 heightScale, float32 terrainOriginY,
                            const std::vector<ResolvedModifier>& modifiers, JobSystem::WorkStealingThreadPool* pool);
    // The key of a terrain's composed ground: `terrainStateHash` (TerrainStateHashOf) and the height modifiers of the
    // last gather; a paint-only edit leaves it. Never 0.
    uint64 ComposedGroundKeyOf(uint64 terrainStateHash) const;
    // Evaluates ComposedNormalizedRange on this thread for each live tiled set that has none yet, from the last
    // gather's stack. Returns the count of sets evaluated.
    uint32 EvaluateFirstComposedRanges(ECS::World& world, TerrainService& terrainService);
    // EvaluateFirstComposedRanges for the terrain's tiled set; false when it has no live set or has a range.
    bool EvaluateFirstComposedRange(ECS::World& world, TerrainService& terrainService, ECS::EntityHandle entity,
                                    const Components::Terrain& terrain, const Components::WorldTransform& worldXf);
    // Asks for the set's composed range under `key` from the last gather's stack: a job on the pool (the newest
    // request of a set wins), or on this thread with no pool. The set keeps its range until that result lands.
    void RequestComposedRange(TiledTerrainData& tiled, TiledTerrainHandle handle, float32 heightScale,
                              float32 terrainOriginY, uint64 key);
    // The ranges of the tiles [firstTile, endTile) of the grid of ComposedNormalizedRange, one per tile in row-major
    // order, into `outTileRanges`.
    static void ComposeGridTileRanges(const TiledTerrainPlacement& placement, float32 heightScale,
                                      float32 terrainOriginY, const std::vector<ResolvedModifier>& modifiers,
                                      uint32 stride, std::size_t firstTile, std::size_t endTile,
                                      std::span<TerrainHeightRange> outTileRanges);

    // The flatten volumes of `modifiers` that make too steep a wall on the terrain at `placement`, worst first
    // (FlattenWall.h). Reads the composed ground at stations along each volume's edge (16 m apart on a spline), before
    // the volume and after it, never at every sample. RequestFlattenWalls calls it; it takes one volume after another.
    // Once `abort` is set, it stops between two stations or two readings and returns no walls.
    static std::vector<FlattenWall> FindFlattenWalls(const TiledTerrainPlacement& placement, float32 heightScale,
                                                     float32 terrainOriginY,
                                                     const std::vector<ResolvedModifier>& modifiers,
                                                     const std::atomic<bool>& abort);
    // The worst wall that the flatten volume modifiers[index] makes (the widest Falloff), or none: the ground that
    // the entries ahead of it compose against the ground with it, at its edge stations. A wall carries the Falloff that
    // removes it, found by reading the edge again at trial Falloffs. `scratch` is a reused 2 x 2 field.
    static std::optional<FlattenWall> MeasureFlattenWall(const TiledTerrainPlacement& placement, float32 spacing,
                                                         float32 heightScale, float32 terrainOriginY,
                                                         std::span<const ResolvedModifier> modifiers,
                                                         std::size_t index, Terrain::HeightfieldData& scratch,
                                                         const std::atomic<bool>& abort);
    // The world Y of the ground that `modifiers` compose at each frame position of `points`, into `outHeights`, by the
    // bake's two steps (FillTiledBaseRegion, ApplyHeightModifiers) on `scratch`, a field of one sample `spacing`.
    static void ComposeGroundAt(const TiledTerrainPlacement& placement, float32 spacing, float32 heightScale,
                                float32 terrainOriginY, std::span<const ResolvedModifier> modifiers,
                                std::span<const Mathematics::Vector2> points, std::span<float32> outHeights,
                                Terrain::HeightfieldData& scratch);

    // Cache lookup + synchronous decode on miss (masks are small and the
    // gather is already change-gated). Never returns null; failed decodes
    // negative-cache as flat white until the next hot-reload eviction.
    std::shared_ptr<const DecodedStampMask> ResolveStampMask(const GUID& guid);

    // Drain the service's pending asset invalidations (enqueued on the
    // watcher thread) on the main thread: evict decoded mask/heightmap cache
    // entries, bump their content versions, and force one gather so the
    // re-decoded content reaches the bake.
    void DrainAssetInvalidations(TerrainService& terrainService);
    // Gather all modifier components into a new stack, sorted, and publish it as m_Stack at the end.
    // The service resolves zone payloads. The last stack lives on while a bake holds it.
    void GatherModifiers(ECS::World& world, TerrainService& terrainService);

    // The gather's resolve of a zone payload. Records a GUID that resolves to null in
    // m_UnresolvedZonePayloads, so its asset event wakes the next gather.
    const TerrainZonePayload* ResolveGatheredZonePayload(TerrainService& terrainService, const GUID& guid);

    // Apply height-modifying modifiers to the heightfield. Application is
    // clamped to the sample region [regionMinX, regionMaxX] x
    // [regionMinZ, regionMaxZ] (inclusive); pass the full range for a full bake.
    //
    // `terrainOriginY` is the terrain entity's world Y — the offset every sample
    // is read back through — so effects authored in world Y (Flatten) resolve to
    // the height the author typed rather than to that height above the terrain.
    //
    // Static because it reads nothing but its arguments: every effect resolves at
    // terrainOrigin + index * spacing, so the result depends only on the world
    // positions the grid covers and the stack applied to them. That is what lets
    // ComposeTileHeights reproduce a tile the camera never streamed in.
    //
    // `exactOrigin` is the exact world position of sample (0, 0) (Y unused): a sample past the near band
    // evaluates each modifier in its own frame from it (SampleFrameOf).
    //
    // `modifiers` is a run of a stack in bake order: the whole stack, or the entries ahead of one volume, which gives
    // the ground that volume meets.
    static void ApplyHeightModifiers(Terrain::HeightfieldData& heightfield,
                                     float32 worldSizeX, float32 worldSizeZ,
                                     float32 heightScale,
                                     float32 terrainOriginX, float32 terrainOriginY,
                                     float32 terrainOriginZ,
                                     const Mathematics::WorldPosition& exactOrigin,
                                     std::span<const ResolvedModifier> modifiers,
                                     int32 regionMinX, int32 regionMinZ,
                                     int32 regionMaxX, int32 regionMaxZ);

    // THE tiled height composition: the terrain's base over `field` (the tile at
    // tileWorldOrigin, FillTiledBaseRegion), then the modifier stack, both clamped to
    // the same sub-rect (pass kRegionUnbounded for a whole tile — both steps clamp to
    // the field internally).
    //
    // Every producer of tiled ground goes through here — the full bake, the region
    // bake, the streamed-tile bake, and ComposeTiledGroundBlock's off-camera read —
    // so an off-camera query cannot drift from what the terrain renders. The seam
    // oracles compare a composed block against baked tiles, which only detects a
    // divergence the two paths could have; sharing the call pair removes the way
    // they could acquire one. `exactTileOrigin` is the tile's first sample in world meters, exact (ExactTileCorner).
    static void ComposeTileHeights(Terrain::HeightfieldData& field, const TiledTerrainConfig& config,
                                   float32 terrainWorldOriginX, float32 terrainWorldOriginZ, float32 noiseAnchorX,
                                   float32 noiseAnchorZ,
                                   float32 tileWorldOriginX, float32 tileWorldOriginZ,
                                   const Mathematics::WorldPosition& exactTileOrigin,
                                   float32 heightScale, float32 terrainOriginY,
                                   const std::vector<ResolvedModifier>& modifiers,
                                   int32 minX, int32 minZ, int32 maxX, int32 maxZ);

    // The normalized height under `modifiers` of each sample of a lattice block, row-major into `outNormalized`
    // (countX * countZ values); `outComposedSamples` counts the composed ones. Reads `heldHeights` (the tile at
    // `heldCoord`; null: none) and each baked tile of `bakedTiles` (null: none), which must hold `modifiers` with no
    // GPU bake writing them; composes the rest.
    static bool BuildLatticeBlock(const TiledTerrainPlacement& placement, const TiledTerrainData* bakedTiles,
                                  float32 heightScale, float32 terrainOriginY,
                                  const std::vector<ResolvedModifier>& modifiers, int64 firstLatticeX,
                                  int64 firstLatticeZ, uint32 countX, uint32 countZ, TileCoord heldCoord,
                                  const Terrain::HeightfieldData* heldHeights, std::span<float32> outNormalized,
                                  uint64& outComposedSamples);

    // The heights the surface rules of a tile's splat measure (SurfaceRuleHeights::Field and Lattice).
    struct TileRuleHeights
    {
        Terrain::HeightfieldData Field;
        SplatTexelLattice Lattice;
        SurfaceRuleHeights View;
        uint64 ComposedSamples = 0; // the samples of Field composed, not read from a tile
    };

    // The heights the rules of splat texels [minX, maxX] x [minZ, maxZ] of the tile at `coord` measure, grown by the
    // box and the slope's sample and clipped to the terrain: `heights` in place, or Field, which reads each tile of
    // `bakedTiles` (null: none) and composes the rest. Empty when no rule is measured or `heights` is not tile-sized.
    static void BuildTileRuleHeights(const TiledTerrainPlacement& placement, const TiledTerrainData* bakedTiles,
                                     TileCoord coord, const Terrain::HeightfieldData& heights, float32 heightScale,
                                     float32 terrainOriginY, const std::vector<ResolvedModifier>& modifiers,
                                     int32 minX, int32 minZ, int32 maxX, int32 maxZ, TileRuleHeights& out);
    // The frame's rule heights of `tile`: past its edge they read `tiled`'s baked tiles while the CPU bake holds them
    // current. Empty when the tile's splat is not on its heights' grid.
    static void BuildTileRuleHeights(const TiledTerrainData& tiled, const TerrainTileData& tile, float32 heightScale,
                                     float32 terrainOriginY, const std::vector<ResolvedModifier>& modifiers,
                                     int32 minX, int32 minZ, int32 maxX, int32 maxZ, TileRuleHeights& out);

    // Applies every splat effect to `splatmap` in stack order and returns the samples the rules measured. The rules
    // read `ruleHeights` (normalized: meters need `heightScale`) on `lattice` into `rowWeights`, the calling
    // thread's scratch, which a later call can reuse. Each problem warns once per latch Reset.
    static uint64 ApplySplatModifiers(std::vector<uint8>& splatmap,
                             uint32 splatmapWidth, uint32 splatmapHeight,
                             const SurfaceRuleHeights& ruleHeights,
                             const SplatTexelLattice& lattice,
                             float32 heightScale,
                             const std::vector<ResolvedModifier>& modifiers,
                             int32 regionMinX, int32 regionMinZ,
                             int32 regionMaxX, int32 regionMaxZ,
                             RuleRowWeights& rowWeights,
                             BakeWarningLatch& layerClampWarnings,
                             BakeWarningLatch& unaddressableRulesWarnings);

    // One row band of a tile's splat compose: the base layer, then the splat modifiers of `inputs`, on rows z0 to z1 of
    // `splatmap`, which has the size of `heights`. The rules measure `ruleHeights` into `rowWeights`. Returns the
    // samples they measured. ComposeTile and the arrival bake run their bands through it.
    static uint64 ComposeSplatRows(std::vector<uint8>& splatmap, const Terrain::HeightfieldData& heights,
                                   const SurfaceRuleHeights& ruleHeights, const SplatTexelLattice& lattice,
                                   const ModifierBakeInputs& inputs, RuleRowWeights& rowWeights, int32 minX,
                                   int32 maxX, int32 z0, int32 z1);
    // The inputs of the frame's bakes of `tiled`: its lattice, the given height scale and Y, the last gather's stack,
    // and this update's latches. The next call refills them, so a job that outlives the bake call takes its own
    // inputs.
    const ModifierBakeInputs& FrameBakeInputs(const TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY);
    // Makes the stack in the bake frame of each planar terrain (TerrainBakeFrame) of `world` that has none.
    void EnsureTerrainFrameStacks(ECS::World& world);
    // The last gather's stack in the bake frame that `tiled` holds (TiledTerrainData::BakeFrame).
    const std::shared_ptr<const ModifierStack>& StackInFrameOf(const TiledTerrainData& tiled) const;

    // Brings the tiled terrain's height page overlay (TiledTerrainData::PageOverlay) up to
    // `modifiers` after a bake: the composed height minus the base under each height modifier's
    // lattice bounds, written into the layer it holds over `heightDirty` only after an edit
    // (TerrainModifierPageOverlay.cpp). Builds nothing for a terrain with no overlay cap (one that
    // keeps its height texture) and refuses an overlay whose pages pass the cap (TiledTerrainData::PageOverlayByteCap).
    // `readBakedTiles`: the tiles' CPU heights are current, so the overlay reads them, not composes.
    void BakeHeightPageOverlay(TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                               const std::vector<ResolvedModifier>& modifiers, bool fullBake,
                               const FrameGroundDirt& heightDirty, bool readBakedTiles);
    // The height under `modifiers` (BuildLatticeBlock with `bakedTiles`) minus the composed base over band
    // [x0, x1] x [z0, z1] of lattice rect `write`, into `deltas` (row-major over `write`). Returns the samples
    // composed under `modifiers`; leaves `deltas` unchanged when the block does not build.
    static uint64 ComposeLatticeDeltaBand(const TiledTerrainPlacement& placement, const TiledTerrainData* bakedTiles,
                                          float32 heightScale, float32 terrainOriginY,
                                          const std::vector<ResolvedModifier>& modifiers,
                                          const PageStreaming::PageSampleRect& write, int32 x0, int32 x1, int32 z0,
                                          int32 z1, std::span<float32> deltas);

    // Publishes the level-0 rect a bake of `tiled` changed on its surface (TiledTerrainData::
    // SurfaceChanged): every sample on a full bake, else the samples the height and splat dirt reach. The dirt is in
    // the terrain's bake frame (GroundDirt::InFrame).
    static void PublishSurfaceChanged(TiledTerrainData& tiled, bool fullBake,
                                      const FrameGroundDirt& splatDirty);
    // Publishes the level-0 rect a grass compose of `tiled` changes on its grass planes
    // (TiledTerrainData::SurfaceChanged): every sample when `entire`, else the samples `dirty` reaches. `dirty` is in
    // the terrain's bake frame, as the grass compose is.
    static void PublishGrassSurfaceChanged(TiledTerrainData& tiled, bool entire, const FrameGroundDirt& dirty);

    // BakeHeightPageOverlay for every tiled terrain that awaits its overlay
    // (TiledTerrainData::AwaitsPageOverlay) under an unchanged modifier set, in the terrain's bake frame.
    void BakeAwaitedPageOverlays(ECS::World& world, TerrainService& terrainService);

    // Full re-bake of every resident (Full) tile of a tiled terrain: the
    // terrain's base + height modifiers, then a procedural splatmap over the
    // global height range + paint modifiers. Records the baked range so a later
    // region bake can tell whether the range shifted. Appends each baked tile's
    // coord to outBakedTiles (the runtime debug signal prints signed pairs).
    // gpuEvalSkip: when true, the per-texel height evaluation + all height-derived CPU work
    // (range, splat, quadtree, dirty marking) is SKIPPED — each affected tile is recorded into
    // TiledTerrainData::GpuBakeBatch and the GPU produces the height, with the settle readback
    // later refreshing the CPU store.
    // The bake composes from the last gather's stack (m_Stack).
    void BakeTiledFull(TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                       std::vector<TileCoord>& outBakedTiles, bool gpuEvalSkip);

    // Region-scoped re-bake of a tiled terrain (E6): only tiles intersecting the
    // world-space dirty rects are touched, each at region cost. Bit-exact with a
    // full bake for the same modifier state — the terrain's base and modifiers
    // clamped to the region are deterministic per world sample, so untouched
    // tiles keep their previous (already-correct) bake. A global height-range
    // shift forces a splat regen across all tiles (height-based layers depend on
    // it) without re-baking any untouched heights.
    void BakeTiledRegion(TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                         const std::vector<ResolvedModifier>& modifiers,
                         const FrameGroundDirt& heightDirty, const FrameGroundDirt& splatDirty,
                         std::vector<TileCoord>& outBakedTiles, bool gpuEvalSkip);

    // RunRowBands over m_JobPool; records the band count in m_LastBakeBandCount. Returns true when it fanned out.
    bool RunBakeRowBands(std::span<const BakeBandRegion> regions, int32 bandRows, ShortLastBand shortLastBand,
                         const std::function<void(std::size_t, int32, int32, int32, int32)>& rowFn);

    // The splat of each tile's texel rect: in its own job when there are several and a pool, the tile's
    // rule heights, then its rows in bands of at least SplatBandRows. A tile's rule heights live only while it
    // bakes. Records m_LastSplatBakeCounts and the bands in m_LastBakeBandCount; true when it fanned out.
    bool BakeSplatRegions(const TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                          const std::vector<ResolvedModifier>& modifiers, std::span<TerrainTileData* const> tiles,
                          std::span<const BakeBandRegion> rects);

    // The work of one splat pass, as BakeSplatRegions and BakeSingleTerrainSplat count it.
    struct SplatPassTally
    {
        std::atomic<uint32> Bands{0};
        std::atomic<uint32> WindowsHeld{0};
        std::atomic<uint32> WindowPeak{0};
        std::atomic<uint64> MeasuredSamples{0};
        std::atomic<uint64> ComposedSamples{0};
    };

    // One tile's part of BakeSplatRegions. Its bands measure into `scratch`.
    void BakeSplatRegion(const TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                         const std::vector<ResolvedModifier>& modifiers, TerrainTileData& tile,
                         const BakeBandRegion& rect, int32 bandRows, RuleRowWeightsByThread& scratch,
                         SplatPassTally& tally);

    // A single (untiled) terrain's height pass over an inclusive sample rect: reset
    // to the base source, then every modifier clamped to it, in row bands across the
    // pool for a large rect. True when it fanned out. `exactOrigin` is the terrain's exact corner (ApplyHeightModifiers).
    bool BakeSingleTerrainHeights(TerrainData& data, Components::TerrainBaseSource baseSource,
                                  const Terrain::HeightfieldData* baseHeightmap, float32 originX, float32 originY,
                                  float32 originZ, const Mathematics::WorldPosition& exactOrigin,
                                  const std::vector<ResolvedModifier>& modifiers, int32 minX, int32 minZ, int32 maxX,
                                  int32 maxZ);
    // A single terrain's splat pass over an inclusive texel rect, resetting the rect first
    // when resetRect is set, in row bands for a large rect.
    void BakeSingleTerrainSplat(TerrainData& data, float32 originX, float32 originZ,
                                const Mathematics::WorldPosition& exactOrigin, bool resetRect,
                                const std::vector<ResolvedModifier>& modifiers, int32 minX,
                                int32 minZ, int32 maxX, int32 maxZ);

    // Bake the splatmap of every resident Full tile and mark the resident splats baked.
    // The first splat bake of a tiled terrain.
    void BakeAllTileSplats(TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                           const std::vector<ResolvedModifier>& modifiers,
                           std::vector<TileCoord>& outBakedTiles);

    // Re-splat the ReadbackSplatRegion of every resident Full tile, the heights a GPU-bake
    // settle readback replaced, empty each region, and update the terrain's height range.
    void BakeGpuReadbackSplats(ECS::World& world, TerrainService& terrainService);
    void BakeTiledReadbackSplats(TiledTerrainData& tiled, float32 heightScale, float32 terrainOriginY,
                                 const std::vector<ResolvedModifier>& modifiers);

    // Apply the authored modifiers to tiles that streamed in since the last bake
    // (LodState Full but ModifiersApplied still false), scoped to those tiles.
    // A tile arrives from streaming with its base only, so its modifiers must
    // be baked in — but a stream-in must NOT re-bake or version-bump any already-
    // resident tile (the E6-review#3 stream-churn contract: no collider re-cook
    // storm during streaming flight). Bit-identical to how BakeTiledFull would
    // treat each new tile (same base fill + modifier application + global-range
    // splat), verified by parity oracle. Other tiles keep their splat; residual
    // global-range drift is reconciled by the next authored edit.
    void BakeTiledStreamedTiles(TiledTerrainData& tiled, float32 heightScale,
                                float32 terrainOriginY,
                                const std::vector<ResolvedModifier>& modifiers,
                                std::vector<TileCoord>& outBakedTiles);

    // The height a flatten levels toward under UseVolumeHeight: the route's Y at the nearest station
    // for a SplinePath volume, the area's reference surface for a closed SplineArea one, the curve's Y
    // at the closest XZ point for an open spline, and the entity's Y for every other shape.
    //
    // `routeSample` is the caller's already-computed polyline scan, non-null
    // exactly when mod.Route is: the SplinePath answer IS that sample's Height,
    // and re-scanning to fetch it would double the per-texel cost of the very
    // geometry this volume was resampled to make cheap.
    static float32 ComputeVolumeReferenceHeight(const ResolvedModifier& mod,
                                                const RouteSample* routeSample,
                                                float32 worldX, float32 worldZ);

    // The value ONE height effect contributes at ONE sample, in normalized
    // height. The single implementation of the four effect maths: the in-place
    // blend below and the pool accumulator both read it, so a pooled noise and an
    // unpooled one cannot evaluate different fields.
    //
    // Returns FALSE when the effect contributes nothing at all here — a splat-only
    // kind, a ground claim, or a stamp in a global volume. That is distinct from
    // contributing zero: a pooled member that contributed weight with value 0
    // would drag its pool's average toward zero instead of standing aside.
    //
    // `routeSample` is the pooled flatten's per-station grade and null everywhere
    // else; only the flatten reads it.
    static bool HeightEffectValue(const ResolvedModifier& mod, const ResolvedEffect& effect,
                                  float32 worldX, float32 worldZ, float32 heightScale,
                                  float32 terrainOriginY,
                                  const StampSampleBasis& stampBasis,
                                  const RouteSample* routeSample,
                                  float32& outValueNorm);

    // Apply ONE height effect to ONE heightfield sample (normalized height,
    // nominally [0,1] but accumulated UNCLAMPED across effects,
    // hence heightScale). Every height effect routes through it, so the CPU bake
    // has exactly one implementation of the per-texel maths.
    //
    // A POOLED effect never comes through here: its pool owns the one write it
    // makes, and a second in-place write would double-apply it. That is also why
    // no route reaches this function — the station polyline carries a ROUTE's
    // grade, and only a pooled flatten grades along one. An unpooled flatten on a
    // spline volume references the curve, as every spline footprint does.
    static void ApplyHeightEffectSample(const ResolvedModifier& mod, const ResolvedEffect& effect,
                                        float32& currentHeight, float32 weight,
                                        float32 worldX, float32 worldZ, float32 heightScale,
                                        float32 terrainOriginY,
                                        const StampSampleBasis& stampBasis);

    // The stamp basis for a modifier, or a Params-null basis when it has no
    // stamp. Reads the volume's stack (one effect of each kind per entity, so a
    // volume has at most one stamp).
    static StampSampleBasis MakeStampBasis(const ResolvedModifier& mod);

    // Bakes the Noise, Sculpt, Flatten (it reads `relief`) and Stamp modifiers of planet `planet` (its terrain entity)
    // into its modifier layer of `faceSamples` samples a side, each in its direction from `planetCenter`, the entity's
    // exact position; Paint and Spline get a notice. `fullBake` bakes every footprint, else only the changed ones.
    void BakeSphereModifiers(TerrainService& terrainService, ECS::EntityHandle planet, uint32 faceSamples,
                             float32 planetRadius, const Mathematics::WorldPosition& planetCenter,
                             const Components::TerrainPlanetRelief& relief,
                             const std::vector<ResolvedModifier>& modifiers,
                             bool fullBake);

    // What the change gate saw this frame.
    enum class ChangeGateResult : uint8
    {
        // No input of the gather changed, and no bake is owed.
        Quiet,
        // No input of the gather changed, but the terrain state changed, a streamed tile waits for its
        // modifier bake, or a terrain waits for its height page overlay. The bake reads the last gather.
        BakeOwed,
        // An input of the gather changed: gather again.
        InputsChanged,
    };

    // Returns InputsChanged when an input of the gather changed, BakeOwed when only a bake is owed (the
    // gather reads no terrain state), else Quiet. It scans the types of ModifierRootComponents and
    // ModifierEffectComponents, so it cannot drift from GatherModifiers.
    ChangeGateResult ConsumeChangeGate(ECS::World& world, TerrainService& terrainService);

    // Hash of all state that affects a modifier's output (fields + spline
    // version + zone payload version).
    static uint64 HashModifierState(const ResolvedModifier& mod);

    // Work-stealing pool captured from the World at Update entry, used to fan the
    // large-region bake's per-tile height/splat passes across workers. Null (no
    // pool) falls back to the serial path — the brush-dab regions run serially
    // regardless (they are below the parallel-dispatch threshold).
    JobSystem::WorkStealingThreadPool* m_JobPool = nullptr;

    // The update proper; Update runs it, then the colour map and the surface pages.
    void UpdateBakes(ECS::World& world);
    // Bands the last RunBakeRowBands fanned out across the pool; 0 when it ran whole.
    uint32 m_LastBakeBandCount = 0;
    SplatBakeCounts m_LastSplatBakeCounts;
    // The same count for the last streamed arrival's height compose.
    uint32 m_LastArrivalHeightBandCount = 0;
    // Every splat pass of an update reads these latches, so each problem warns once an update, however many terrains,
    // tiles and row bands meet it. They are reset at the top of Update. FrameBakeInputs refills the other fields.
    ModifierBakeInputs m_FrameBakeInputs;

    // The stack of the last gather, kept so that an off-camera ground query composes against what the last bake
    // applied. Only GatherModifiers replaces it, with a stack it filled first; no code writes a published stack.
    std::shared_ptr<const ModifierStack> m_Stack = std::make_shared<const ModifierStack>();
    // The gather count (GetGatherCount) of m_Stack's gather: the G of ModifierBakeKeys.
    uint64 m_StackGeneration = 0;
    // m_Stack in the bake frame of each terrain's anchor. Reset after each gather, which keeps the stacks while the
    // gathered content is unchanged; EnsureTerrainFrameStacks makes the stack of every planar terrain's anchor.
    std::unique_ptr<TerrainModifierStackFrames> m_StackFrames;
    // The stack generation, world generation and terrain-state hash (m_LastSeenTerrainStateHash) of the last publish.
    uint64 m_PublishedStackGeneration = 0;
    uint64 m_PublishedWorldGeneration = 0;
    uint64 m_PublishedTerrainStateHash = 0;
    TerrainColorMapBaker m_ColorMapBaker;
    // The surface stores of the tiled terrains, kept current after each bake.
    TerrainSurfacePageDriver m_SurfacePages;
    void BakeGrassFields(ECS::World& world, TerrainService& terrainService);
    // Adds one field's target to `request`: the whole field, the part of it `dirty` covers, or (when
    // the edit misses it) a record that it shows the requested stack. A lattice under 2 x 2 adds none.
    // `exactOrigin` is the exact world position of the field's sample (0, 0) (Y unused).
    void AddGrassComposeTarget(TerrainGrassComposeRequest& request, TerrainGrassComposeTarget target,
                               const TerrainGrassField& field, uint32 w, uint32 h, float32 sizeX, float32 sizeZ,
                               float32 originX, float32 originZ, const Mathematics::WorldPosition& exactOrigin,
                               bool full, const FrameGroundDirt& dirty) const;
    // A grass stack that the fields show or a request composes, and the terrain state it composes for.
    struct GrassBaseline
    {
        // Its GrassModifiers are the grass stack. The newest gather whose grass stack is the same one, so no older
        // gather stays alive.
        std::shared_ptr<const ModifierStack> Stack = std::make_shared<const ModifierStack>();
        uint64 Hash = 0; // the hashes folded into one
        uint64 TerrainHash = 0;
    };
    GrassBaseline m_LastGrassBaseline;
    bool m_HasGrassBaseline = false;
    // True when m_Stack->GrassModifiers is the stack `baseline` records, in order.
    bool GrassStackMatches(const GrassBaseline& baseline) const;
    // The grass compose runs as a job on m_JobPool, off the frame. m_LastGrassBaseline is the stack
    // the fields show; m_RequestedGrassBaseline is the one the newest request composes, and becomes
    // m_LastGrassBaseline when its result swaps in. A field keeps showing its last result meanwhile, and
    // one that never had a result holds its terrain's grass back (TerrainGrassField::GatesPlacement).
    GrassBaseline m_RequestedGrassBaseline;
    // One compose covers the grass fields of every terrain, so the grass jobs have one key.
    enum class GrassComposeKey : uint8 { EveryTerrain };
    using GrassComposeJobs = JobSystem::CoalescedJobs<GrassComposeKey, std::shared_ptr<TerrainGrassComposeRequest>>;
    // A request made while a compose runs waits for it, and the newest one wins. The jobs own what they read, so
    // none is waited for: the system may be destroyed on a pool worker, and the destructor aborts them.
    GrassComposeJobs m_GrassCompose;
    // The composed range of one tiled set as its job gives it: the set, the key of its inputs and the range.
    struct ComposedRangeResult
    {
        TiledTerrainHandle Handle;
        uint64 Key = 0;
        std::optional<TerrainHeightRange> Range;
    };
    // One composed-range job a tiled set, keyed by its handle; a request made while one runs waits, and the newest
    // one wins. A job holds its stack and placement, so none is waited for.
    using ComposedRangeJobs = JobSystem::CoalescedJobs<uint64, ComposedRangeResult>;
    ComposedRangeJobs m_ComposedRanges;
    // Writes a finished range on its set while the set lives.
    static void DeliverComposedRange(TerrainService& terrainService, ComposedRangeResult&& result);
    // The flatten walls of one tiled set, and its terrain entity, as its job gives them.
    struct FlattenWallResult
    {
        TiledTerrainHandle Handle;
        ECS::EntityHandle Terrain;
        std::vector<FlattenWall> Walls;
    };
    // One flatten-wall job for each tiled set, keyed by its handle, as m_ComposedRanges.
    using FlattenWallJobs = JobSystem::CoalescedJobs<uint64, FlattenWallResult>;
    FlattenWallJobs m_FlattenWallJobs;
    // SetFlattenWallsMeasured; the Editor sets it between frames, and the update reads it on its wave's thread.
    std::atomic<bool> m_FlattenWallsMeasured{false};
    // For each tiled set (by its job key), the volumes of the walls that its last log line counted. A world reset
    // clears it, so the next measure logs again.
    FlatMap<uint64, std::vector<ECS::EntityHandle>> m_FlattenWallsLogged;
    // Asks for the walls of the set of `terrain` under `key` from the last gather's stack: a job on the pool (the
    // newest request of a set wins and stops the running one), or on this thread with no pool. Nothing of the frame
    // or of a bake waits for it. Asks nothing while SetFlattenWallsMeasured is off.
    void RequestFlattenWalls(ECS::World& world, ECS::EntityHandle terrain, TiledTerrainData& tiled,
                             TiledTerrainHandle handle, float32 heightScale, float32 terrainOriginY, uint64 key);
    // Stores a measure's walls on its set. Logs one line for the terrain when a volume has a wall that its last line
    // did not count: how many volumes make one, and the worst.
    void TakeFlattenWalls(ECS::World& world, FlattenWallResult&& result, TiledTerrainData& tiled);
    // Stores a new measure of the flatten walls of `tiled`, worst first, and moves FlattenWallRevision on.
    static void StoreFlattenWalls(TiledTerrainData& tiled, std::vector<FlattenWall> walls);
    // The fields whose first result the newest started grass job composes. Update publishes it to
    // m_FirstGrassFieldsComposing while that job's key is busy, else 0; the load gate reads the atomic.
    uint32 m_FirstGrassFieldsInJob = 0;
    std::atomic<uint32> m_FirstGrassFieldsComposing{0};
    // Registers the "terrain.grass" gate: a scene is not ready to show while grass fields compose for the first
    // time. Update calls it with the engine's tracker.
    void ReportLoadingWork(SceneLoadTracker& tracker);
    struct GrassLoadReport;
    std::unique_ptr<GrassLoadReport> m_GrassLoadReport;
    std::chrono::steady_clock::time_point m_GrassComposeRequestedAt{};
    // The world's lifecycle reset generation when the update last took the grass results: a scene switch moves it.
    uint64 m_GrassComposeWorldReset = 0;
    // The terrain hash of the gather that asks for a compose, set only while BakeGrassFields asks. A request that
    // waits starts in a later update and hashes the terrain again.
    std::optional<uint64> m_GrassGatherTerrainHash;
    void RequestGrassCompose(ECS::World& world, TerrainService& terrainService);
    // Builds a request from the last gather's stack. Returns its job, or composes and applies it in place and
    // returns no job when it composes nothing, the stack is empty or no pool runs jobs.
    GrassComposeJobs::Job StartGrassCompose(ECS::World& world, TerrainService& terrainService);
    // Swaps a finished compose's fields in. False when a field was replaced meanwhile: a request of it is owed.
    bool ApplyGrassCompose(TerrainService& terrainService, TerrainGrassComposeRequest& request);

    // See GetAppliedGroundRevision.
    uint64 m_AppliedGroundRevision = 0;
    // The world XZ cell of GetAppliedGroundRevisionIn, from the world origin, in meters. 128 m holds
    // a 16 km terrain in 16384 cells.
    static constexpr float32 kAppliedGroundCellMetres = 128.0f;
    // The most cells one changed box raises cell by cell. A box over more cells is kept as one span.
    static constexpr int64 kMaxAppliedGroundCellsPerBox = 1024;
    // The most spans of wide boxes kept. A new span joins each kept span it has a cell in common with. When a new
    // span does not fit, the oldest span raises the floor.
    static constexpr size_t kMaxAppliedGroundSpans = 64;
    // The cells [FirstX, LastX] x [FirstZ, LastZ] that hold the wide boxes, each over more than
    // kMaxAppliedGroundCellsPerBox cells, whose cells overlap. Revision is that of the last of them.
    struct AppliedGroundSpan
    {
        int32 FirstX = 0;
        int32 LastX = 0;
        int32 FirstZ = 0;
        int32 LastZ = 0;
        uint64 Revision = 0;
    };
    // Records a bake that moved ground at m_AppliedGroundRevision: everywhere, or over `heightDirty`.
    void RaiseAppliedGround(bool fullBake, const FrameGroundDirt& heightDirty);
    void RaiseAppliedGroundIn(const GroundBox& box);
    // The applied-ground revision of every cell, of the edited cells by packed cell coordinate, and of the
    // wide bakes, oldest first. All only rise; a tile that arrives later reads the floor, a span or a cell.
    uint64 m_AppliedGroundFloor = 0;
    FlatMap<uint64, uint64> m_AppliedGroundCells;
    std::vector<AppliedGroundSpan> m_AppliedGroundSpans;

    // Track modifier state hash to avoid re-applying unchanged modifiers.
    uint64 m_LastModifierHash = 0;

    // One-shot: warn once when a spherical terrain carries modifier types the sphere bake does
    // not support yet (paint / flatten / stamp / spline), so it is never a silent no-op.
    bool m_SphereUnsupportedWarned = false;

    // Change-gating state. One gate shared by all of ConsumeChangeGate's scans:
    // like TransformHierarchySystem's serial gate, they feed a single
    // all-or-nothing decision and are written back to one entry sample
    // (M14 contract — entry-sample before the scans, write-back after).
    ECS::ChangeGate m_ChangeGate;
    bool m_ChangeGateValid = false;
    uint64 m_LastLifecycleSwapGeneration = 0;
    uint64 m_LastLifecycleResetGeneration = 0;
    // Terrain-side signal: the last terrain config, handle and position hash (ComputeTerrainStateHash;
    // tile residency is not in it). A change owes a bake from the last gather, not a gather.
    uint64 m_LastSeenTerrainStateHash = 0;

    // Region diffing state: what the last applied bake looked like. A region re-bake needs a
    // baseline bake (m_HasBaselineBake); a terrain whose own state changed since its last bake
    // takes a full bake instead (m_TerrainBakeRecords).
    // The newest gather whose applied modifiers are those that the ground shows, so no older gather stays alive.
    std::shared_ptr<const ModifierStack> m_BakedStack = std::make_shared<const ModifierStack>();
    uint64 m_LastTerrainStateHash = 0;
    bool m_HasBaselineBake = false;

    // What the last bake of one terrain saw: its tile set, its own terrain-state hash and whether
    // the set's config matched the component (TerrainService::CompareTiledTerrainConfig).
    struct TerrainBakeRecord
    {
        TiledTerrainHandle Tiled;
        uint64 StateHash = 0;
        bool ConfigMatched = true;
        // The set is being replaced: it bakes only its tiles that have no bake yet, and the next bake of the
        // terrain is full.
        bool Retiring = false;
    };
    // By terrain entity; the bake loop writes it again each bake.
    FlatMap<ECS::EntityHandle, TerrainBakeRecord> m_TerrainBakeRecords;

    // The closed areas' reference surfaces, kept across gathers and rebuilt when
    // an area's rim or a road at one of its openings changes.
    // ResolvedModifier::AreaSurface shares them.
    AreaReferenceSurfaceCache m_AreaSurfaces;

    // Entities already warned about a Shape::Spline with no SplineComponent to
    // resolve it against — a scene-authoring error that cannot fix itself, so it
    // is reported once per entity instead of every gather.
    FlatSet<ECS::EntityHandle> m_SplineShapeUnresolvedWarned;

    // Entities already warned about a Stamp effect on a Shape::Global volume.
    // Same reasoning as above — an authoring error the scene cannot resolve on
    // its own, reported once per entity rather than every gather. Warned from
    // the GATHER, which is single-threaded; the bake that would otherwise be the
    // natural site runs its rows across job workers.
    //
    // Never cleared, which is the trade both of these sets make: once-per-entity
    // -per-session means someone who fixes the shape and later reintroduces the
    // same mistake on that entity gets no second warning. Clearing on the fixing
    // edit would restore it, at the cost of re-warning every time a reload or an
    // undo walks back through the bad state — the noisier failure. The inspector
    // notice is recomputed from live component state, so it is the channel that
    // always tells the truth; this one is a log breadcrumb, not the UI.
    FlatSet<ECS::EntityHandle> m_GlobalStampRefusedWarned;

    // Entities already warned about a pooled flatten on a SPHERICAL terrain,
    // which has no bake region to accumulate a pool into. Same reasoning and
    // same lifetime as the two sets above.
    FlatSet<ECS::EntityHandle> m_SpherePooledEffectWarned;

    // A claim is accumulated at its OWN slot in the priority order and a
    // claim-respecting effect reads it at the slot that effect applies in, so a
    // claim that sorts after that slot is a silent no-op on it: the ordering is
    // load-bearing, and nothing in the authoring surface says so. The same pass
    // reports the other way a claim silences an effect — one written by the very
    // volume that shapes the ground, at a lower stack position. Reported once per
    // entity, same lifetime as the sets above.
    void WarnOnClaimsThatCannotMask(const std::vector<ResolvedModifier>& modifiers);
    FlatSet<ECS::EntityHandle> m_ClaimAboveEffectWarned;
    FlatSet<ECS::EntityHandle> m_EffectSelfClaimWarned;

    // The splat side's companion trap: the splatmap starts EMPTY every bake and
    // an empty texel resolves to material channel 0, so masking a splat effect
    // off claimed ground preserves the claimant's material only if the claimant
    // paints it. A claim with no paint under a deferring effect cuts a patch of
    // the DEFAULT material instead of preserving anything. Reported once per
    // claimant, same lifetime as the sets above.
    void WarnOnClaimedGroundWithNoPaint(const std::vector<ResolvedModifier>& modifiers);
    FlatSet<ECS::EntityHandle> m_ClaimWithoutPaintWarned;

    // Clamp a resolved rule block's counts to the caps, reporting once per
    // entity what was dropped. Reaching here means the value came in by a route
    // that is not the scene loader (which rejects an over-cap count outright) or
    // the editor — so it is a genuine authoring error, and silently baking the
    // first kMaxTerrainSurfaceRules rows would hide it.
    void ClampRuleCountsToCaps(Components::TerrainSurfaceRulesEffect& block,
                               ECS::EntityHandle entity);
    FlatSet<ECS::EntityHandle> m_RuleCapOverflowWarned;

    // Decoded stamp masks by GUID. Content versions survive eviction so
    // HashModifierState sees reloaded mask content as a state change. A stack keeps
    // each mask it points at, so an eviction frees none that a bake reads.
    FlatMap<GUID, std::shared_ptr<const DecodedStampMask>> m_StampMaskCache;
    FlatMap<GUID, uint64> m_StampMaskVersions;

    // Set by DrainAssetInvalidations when a referenced asset was evicted;
    // ConsumeChangeGate ORs it in (no ECS state changes on hot-reload, so the
    // Changed<> scans and lifecycle events can't see it).
    bool m_ForceGatherAfterAssetEvict = false;

    // The zone payloads the last gather named but could not resolve (not registered yet, or a failed
    // decode). The store caches no failure, so DrainAssetInvalidations wakes the gather on their events.
    std::vector<GUID> m_UnresolvedZonePayloads;

    // Zone-payload edit epoch baseline. A brush stroke mutates the service
    // store, not any ECS component, so ConsumeChangeGate wakes on an epoch change
    // (like the asset-evict flag). Seeded on the first gather; re-baselined
    // after every gather so the gate is quiet once the stroke is baked.
    uint64 m_LastSeenZonePayloadEpoch = 0;
    bool m_HasZonePayloadEpochBaseline = false;

    // Spline edit epoch baseline, the same shape as the zone-payload epoch above:
    // a control-point drag mutates SplineService and no ECS column, so the gate
    // wakes on an epoch change. Seeded on the first gather and re-sampled every
    // frame, so an idle spline scene stays quiet.
    uint64 m_LastSeenSplineEpoch = 0;
    bool m_HasSplineEpochBaseline = false;

    // ---- Interactive-drag live-preview throttle ----
    // TWO editor gestures re-parameterize a modifier every frame: dragging its
    // gizmo, and dragging an Inspector control that writes one (a surface-rule
    // condition band, its feather, a rule's strength). Both signal through
    // TerrainService::IsInteractiveModifierEdit, which is the OR of its sources —
    // the scene view writes its own source every frame from the gizmo's live
    // state, so one shared flag would have that write clear the Inspector's arm.
    // An Inspector drag on a GLOBAL-scoped volume is the worst case of the two:
    // its dirty rect is every resident tile, with no footprint to bound it.
    //
    // Dragging a modifier/zone gizmo changes its geometry every frame, and the
    // region diff dirties the full old∪new footprint — an O(region × tiles)
    // re-bake (base refill + all-modifier apply + per-tile min/max rescan +
    // atlas patch + collider re-cook) that, run every frame, dropped a 2 km atlas
    // terrain to single-digit fps. Rather than defer EVERY frame to one settle bake
    // (which gave no preview for a sub-2 s drag — "delayed until movement
    // finished"), the modifier system re-bakes the affected region at a bounded
    // wall-clock cadence while the editor signals an interactive drag
    // (TerrainService::IsInteractiveModifierEdit), so the modifier's effect updates
    // live as it is placed. Each throttled preview is itself an exact region bake,
    // so the release settle stays byte-identical to a fresh full bake of the final
    // position (settle diff = last-preview bounds ∪ final bounds). Payload edits
    // (brush strokes) are never coalesced (already sub-rect-scoped, and they need
    // live feedback).
    //
    // The cadence adapts to the measured main-thread bake cost (kPreviewBudget-
    // Fraction): a cheap bake (small terrain, or a GPU-eval-skip preview that only
    // records dirty tiles) floors near kMinPreviewIntervalMs (~every other frame);
    // an expensive CPU bake widens toward kMaxPreviewIntervalMs so a large-terrain
    // drag can never collapse back to the #530 per-frame single-digit fps.
    static constexpr float32 kBasePreviewIntervalMs = 150.0f; // first preview + pre-measurement cadence
    static constexpr float32 kMinPreviewIntervalMs = 33.0f;   // floor (~every other frame @ 60 fps)
    static constexpr float32 kMaxPreviewIntervalMs = 500.0f;  // cap (an expensive bake still steps >=2x/s)
    static constexpr float32 kPreviewBudgetFraction = 3.0f;   // hold bake work to <= 1/3 of the interval it drives

    // Still owed a settle bake: a drag deferred/threw previews and the mouse was
    // released with net movement, so the release frame (change gate quiet) must
    // still run the final bake. Cleared once that settle lands.
    bool m_GeometryBakePending = false;

    // Preview-throttle running state (reset on each drag's rising edge).
    bool m_WasInteractiveDrag = false;
    bool m_HasPreviewBakeBaseline = false;
    std::chrono::steady_clock::time_point m_PreviewBakeBaseline{};
    float32 m_PreviewIntervalMs = kBasePreviewIntervalMs;
    bool m_PreviewIntervalPinned = false; // test seam pins the interval (no adaptive backoff)
    uint32 m_DragPreviewBakeCount = 0;

    // Injected monotonic clock for deterministic throttle tests (see the seams).
    bool m_HasTestClock = false;
    std::chrono::steady_clock::time_point m_TestClockNow{};

    // Monotonic clock for the preview throttle: the injected test clock when set,
    // else steady_clock::now().
    std::chrono::steady_clock::time_point PreviewNow() const
    {
        return m_HasTestClock ? m_TestClockNow : std::chrono::steady_clock::now();
    }

    // Baseline for the modifier-free base re-fill trigger: component-level
    // base inputs only (BaseSource, heightmap GUID, decoded-content version).
    // With an empty modifier list the combined hash pins to the 0 sentinel,
    // so base deltas (heightmap hot-reload evict, BaseSource/GUID edits)
    // would otherwise never bake. Seeded on the first gather WITHOUT baking
    // (startup must stay bake-free — the extraction creation fill owns the
    // initial base) and re-baselined after every bake (#405 discipline).
    uint64 m_LastBaseInputHash = 0;
    bool m_HasBaseInputBaseline = false;
};

} // namespace GameEngine::TerrainECS
