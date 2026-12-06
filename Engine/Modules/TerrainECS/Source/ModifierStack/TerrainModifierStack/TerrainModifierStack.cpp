#include "TerrainECS/ModifierStack/TerrainModifierStack.h"

#include "ModifierStack/TerrainModifierBakeOrder.h"
#include "ModifierStack/TerrainModifierFootprint.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/TerrainBakeFrame.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"

#include <algorithm>
#include <deque>
#include <type_traits>

namespace GameEngine::TerrainECS
{
namespace
{

// Where a terrain takes modifiers: the XZ rectangle of a planar terrain, or the whole of a planet.
struct TerrainReach
{
    bool Planet = false;
    // A planar terrain whose base is Flat takes the scene's Generated noise as its base.
    bool TakesBaseRelief = false;
    // The volume whose Generated noise is the base (FindGeneratedNoiseVolume); invalid when the terrain takes none.
    ECS::EntityHandle Base{};
    // The volume whose noise holds the base's place: the base when every modifier is on. A switch never moves a row.
    ECS::EntityHandle BaseSlot{};
    // The rectangle and the footprints are in the terrain's bake frame (TerrainBakeFrame), as the bake reads them.
    Mathematics::WorldPosition Anchor;
    float32 MinX = 0.0f;
    float32 MinZ = 0.0f;
    float32 MaxX = 0.0f;
    float32 MaxZ = 0.0f;
};

// The entity position is the center of a planar terrain; the reach starts at the corner of its bake frame.
TerrainReach ReachOf(const Components::Terrain& terrain, const Components::WorldTransform& xf)
{
    TerrainReach reach;
    reach.Planet = terrain.Domain == Components::TerrainDomain::Spherical;
    reach.TakesBaseRelief = !reach.Planet && terrain.BaseSource == Components::TerrainBaseSource::Flat;
    const TerrainBakeFrame frame(xf.GetPosition(), terrain.SizeX, terrain.SizeZ);
    reach.Anchor = frame.Anchor();
    const Mathematics::Vector3 center = xf.GetPosition() - reach.Anchor;
    reach.MinX = frame.CornerX();
    reach.MinZ = frame.CornerZ();
    reach.MaxX = center.x + terrain.SizeX * 0.5f;
    reach.MaxZ = center.z + terrain.SizeZ * 0.5f;
    return reach;
}

bool Reaches(const TerrainReach& reach, const ResolvedModifier& footprint)
{
    if (reach.Planet)
        return IsSphereSupportedFootprint(footprint);
    return ModifierBoundsOverlap(footprint, reach.MinX, reach.MinZ, reach.MaxX, reach.MaxZ);
}

// An entry and its place in the bake order. The query sorts these, then hands out the entries.
struct KeyedEntry
{
    TerrainBakeOrderKey Order;
    TerrainModifierStackEntry Entry;
    // The entry holds the base's place, first in the stack.
    bool BaseSlot = false;
};

struct StackEffect
{
    ECS::ComponentTypeId Type = 0;
    int32 StackOrder = 0;
};

// What the gather takes from the switched-on effects of one volume.
struct VolumeEffectRead
{
    // The volume reaches a planet: only an effect with a sphere path applies.
    bool Planet = false;
    // The volume is Shape::Global: the gather refuses a Stamp, which needs a footprint.
    bool Global = false;
    // The stack effects the bake applies, in ModifierEffectComponents order.
    std::vector<StackEffect> Applied;
    // A Generated noise, which is the base or nothing (never a stack effect).
    bool GeneratedNoise = false;
    // An effect that the volume refuses (VolumeKeepsEffect), or 0.
    ECS::ComponentTypeId Refused = 0;
};

// A Generated noise is the base relief (FindGeneratedNoiseVolume), never a stack effect.
template <typename TEffect>
bool IsBaseReliefEffect(const TEffect& effect)
{
    if constexpr (std::is_same_v<TEffect, Components::TerrainNoiseEffect>)
        return !IsStackNoise(effect);
    else
        return false;
}

// The kind the gather gives an effect component (TerrainModifierSystem::GatherModifiers).
template <typename TEffect>
constexpr ResolvedEffect::Kind GatheredKind()
{
    using Kind = ResolvedEffect::Kind;
    if constexpr (std::is_same_v<TEffect, Components::TerrainFlattenEffect>)
        return Kind::Flatten;
    else if constexpr (std::is_same_v<TEffect, Components::TerrainHeightOffsetEffect>)
        return Kind::HeightOffset;
    else if constexpr (std::is_same_v<TEffect, Components::TerrainNoiseEffect>)
        return Kind::Noise;
    else if constexpr (std::is_same_v<TEffect, Components::TerrainStampEffect>)
        return Kind::Stamp;
    else if constexpr (std::is_same_v<TEffect, Components::TerrainPaintLayerEffect>)
        return Kind::PaintLayer;
    else if constexpr (std::is_same_v<TEffect, Components::TerrainSurfaceRulesEffect>)
        return Kind::Rules;
    else if constexpr (std::is_same_v<TEffect, Components::TerrainGroundClaimEffect>)
        return Kind::GroundClaim;
    else if constexpr (std::is_same_v<TEffect, Components::TerrainGrassEffect>)
        return Kind::Grass;
    else
    {
        static_assert(std::is_same_v<TEffect, Components::TerrainColorEffect>, "an effect the gather does not read");
        return Kind::Color;
    }
}

// The planet bake's rule (HasSpherePath) for one effect component. An effect that blends by Average joins a pool.
template <typename TEffect>
bool PlanetPlacesEffect(const TEffect& effect)
{
    if constexpr (requires { effect.Blend; })
        return HasSpherePath(GatheredKind<TEffect>(), JoinsPool(GatheredKind<TEffect>(), effect.Blend));
    else
        return HasSpherePath(GatheredKind<TEffect>(), false);
}

template <typename TEffect>
void ReadStackEffect(const ECS::World& world, ECS::EntityHandle entity, VolumeEffectRead& read)
{
    const TEffect* effect = world.GetComponent<TEffect>(entity);
    if (!effect || !effect->Enabled)
        return;
    if (IsBaseReliefEffect(*effect))
    {
        read.GeneratedNoise = true;
        return;
    }
    if (!VolumeKeepsEffect(GatheredKind<TEffect>(), read.Global))
    {
        read.Refused = ECS::GetComponentTypeId<TEffect>();
        return;
    }
    if (read.Planet && !PlanetPlacesEffect(*effect))
        return;
    read.Applied.push_back({ECS::GetComponentTypeId<TEffect>(), effect->StackOrder});
}

template <typename... TEffects>
void ReadStackEffects(ComponentTypeList<TEffects...>, const ECS::World& world, ECS::EntityHandle entity,
                      VolumeEffectRead& read)
{
    (ReadStackEffect<TEffects>(world, entity, read), ...);
}

// Writes the effects the bake applies into `entry` in the gather's order: the ModifierEffectComponents order, then
// a stable sort by StackOrder.
void AppendVolumeEffects(const ECS::World& world, ECS::EntityHandle entity, VolumeEffectRead& read,
                         TerrainModifierStackEntry& entry)
{
    ReadStackEffects(ModifierEffectComponents{}, world, entity, read);
    std::stable_sort(read.Applied.begin(), read.Applied.end(),
                     [](const StackEffect& a, const StackEffect& b) { return a.StackOrder < b.StackOrder; });
    entry.Effects.reserve(read.Applied.size());
    for (const StackEffect& effect : read.Applied)
        entry.Effects.push_back(effect.Type);
}

// Holds the spline copies, in the terrain's bake frame, that the footprints of one collection point read.
struct FootprintScratch
{
    SplineECS::SplineService* Splines = nullptr;
    std::deque<Spline::SplineData> WorldSplines;
};

void AppendVolumeEntry(ECS::World& world, const TerrainReach& reach, FootprintScratch& scratch, ECS::EntityHandle entity,
                       const Components::TerrainModifierVolume& volume, const Components::WorldTransform& xf,
                       const Components::SplineComponent* spline, std::vector<KeyedEntry>& out)
{
    ResolvedModifier footprint{};
    footprint.Entity = entity;
    footprint.ModType = ResolvedModifier::Type::Volume;
    SetVolumeFootprint(footprint, volume, xf);
    SetFootprintFrame(footprint, reach.Anchor);
    bool splineOff = false;
    if (footprint.Shape == Components::TerrainModifierShape::Spline)
    {
        if (!spline || !scratch.Splines)
            return;
        footprint.ResolvedSpline =
            AppendWorldSpline(scratch.WorldSplines, *scratch.Splines, *spline, xf, reach.Anchor);
        splineOff = !world.IsComponentEnabled(entity, ECS::GetComponentTypeId<Components::SplineComponent>());
    }
    ComputeModifierBounds(footprint);
    if (!Reaches(reach, footprint))
        return;

    TerrainModifierStackEntry entry;
    entry.Entity = entity;
    entry.Kind = TerrainModifierStackKind::Volume;
    entry.Shape = volume.Shape;
    entry.Component = ECS::GetComponentTypeId<Components::TerrainModifierVolume>();
    entry.Enabled = world.IsComponentEnabled(entity, entry.Component);
    VolumeEffectRead read;
    read.Planet = reach.Planet;
    read.Global = volume.Shape == Components::TerrainVolumeShape::Global;
    AppendVolumeEffects(world, entity, read, entry);
    // A planet places a volume only through an effect with a sphere path.
    if (reach.Planet && entry.Effects.empty())
        return;
    const TerrainBakeOrderKey order = MakeTerrainBakeOrderKey(world, entity, volume.Priority);
    const ECS::ComponentTypeId noise = ECS::GetComponentTypeId<Components::TerrainNoiseEffect>();

    // The base is an entry of its own with the noise alone. The bake keeps the volume's other effects at its place.
    // The noise of the base slot keeps the first place while it is off; the base the bake then takes keeps its own.
    if (entity == reach.Base || entity == reach.BaseSlot)
    {
        TerrainModifierStackEntry base = entry;
        base.BaseRelief = entity == reach.Base;
        base.Effects.assign(1, noise);
        out.push_back({order, std::move(base), entity == reach.BaseSlot});
        if (entry.Effects.empty())
            return;
    }
    else if (read.GeneratedNoise && entry.Effects.empty())
    {
        // The bake drops a volume whose only effect is a Generated noise that is not the base.
        entry.Skip = reach.Base.IsValid() ? TerrainModifierSkip::BaseElsewhere : TerrainModifierSkip::BaseUnused;
        entry.Effects.assign(1, noise);
    }
    else if (entry.Effects.empty())
    {
        // The bake drops a volume with no effect to apply (the empty test in TerrainModifierSystem::GatherModifiers).
        entry.Skip = read.Refused ? TerrainModifierSkip::StampOnWholeTerrain : TerrainModifierSkip::NoEffect;
        if (read.Refused)
            entry.Effects.assign(1, read.Refused);
    }
    // The bake drops a spline volume whose spline is switched off before it reads the effects.
    if (splineOff)
        entry.Skip = TerrainModifierSkip::SplineOff;
    // A skip reason holds while the switch is on. The bake reads a switched-off volume as absent, so it picks the base
    // from the volumes that are on (FindGeneratedNoiseVolume), and a switched-off row says only that it is off.
    if (!entry.Enabled)
        entry.Skip = TerrainModifierSkip::None;
    out.push_back({order, std::move(entry)});
}

template <typename TZone>
constexpr ResolvedModifier::Type ZoneRecordType()
{
    if constexpr (std::is_same_v<TZone, Components::TerrainSculptZone>)
        return ResolvedModifier::Type::SculptZone;
    else if constexpr (std::is_same_v<TZone, Components::TerrainPaintZone>)
        return ResolvedModifier::Type::PaintZone;
    else
        return ResolvedModifier::Type::ColorZone;
}

template <typename TZone>
constexpr TerrainModifierStackKind ZoneStackKind()
{
    if constexpr (std::is_same_v<TZone, Components::TerrainSculptZone>)
        return TerrainModifierStackKind::HandSculpt;
    else if constexpr (std::is_same_v<TZone, Components::TerrainPaintZone>)
        return TerrainModifierStackKind::HandPaint;
    else
        return TerrainModifierStackKind::HandColor;
}

template <typename TZone>
void AppendZoneEntry(ECS::World& world, const TerrainReach& reach, ECS::EntityHandle entity, const TZone& zone,
                     const Components::WorldTransform& xf, std::vector<KeyedEntry>& out)
{
    ResolvedModifier footprint{};
    footprint.Entity = entity;
    footprint.ModType = ZoneRecordType<TZone>();
    SetZoneFootprint(footprint, xf, zone.ExtentX, zone.ExtentZ, zone.Falloff, zone.Priority);
    SetFootprintFrame(footprint, reach.Anchor);
    ComputeModifierBounds(footprint);
    if (!Reaches(reach, footprint))
        return;

    TerrainModifierStackEntry entry;
    entry.Entity = entity;
    entry.Kind = ZoneStackKind<TZone>();
    entry.Component = ECS::GetComponentTypeId<TZone>();
    entry.Enabled = world.IsComponentEnabled(entity, entry.Component);
    out.push_back({MakeTerrainBakeOrderKey(world, entity, zone.Priority), std::move(entry)});
}

// The zones of kind TZone that reach the terrain, switched on or off, in any order.
template <typename TZone>
void AppendZoneEntries(ECS::World& world, const TerrainReach& reach, std::vector<KeyedEntry>& out)
{
    world.Query<ECS::Read<TZone>, ECS::Read<Components::WorldTransform>>().IncludeDisabled().Each(
        [&world, &reach, &out](ECS::EntityHandle entity, const TZone& zone, const Components::WorldTransform& xf) {
            AppendZoneEntry(world, reach, entity, zone, xf, out);
        });
}

// The base's place first (the base when every modifier is on), then the bake order. Stable: the volume of an
// entity stays before its zones, as in the gather.
bool StackEntryBefore(const KeyedEntry& a, const KeyedEntry& b)
{
    if (a.BaseSlot != b.BaseSlot)
        return a.BaseSlot;
    return BakesBefore(a.Order, b.Order);
}

} // namespace

void CollectTerrainModifierStack(ECS::World& world, ECS::EntityHandle terrain,
                                 std::vector<TerrainModifierStackEntry>& out)
{
    GE_CPU_PROFILE_SCOPE("Terrain.CollectModifierStack");
    out.clear();
    const auto* terrainComponent = world.GetComponent<Components::Terrain>(terrain);
    const auto* terrainTransform = world.GetComponent<Components::WorldTransform>(terrain);
    if (!terrainComponent || !terrainTransform)
        return;
    TerrainReach reach = ReachOf(*terrainComponent, *terrainTransform);
    if (reach.TakesBaseRelief)
    {
        reach.Base = FindGeneratedNoiseVolume(world, GeneratedNoiseCandidates::SwitchedOn);
        reach.BaseSlot = FindGeneratedNoiseVolume(world, GeneratedNoiseCandidates::AsIfAllOn);
    }

    FootprintScratch scratch;
    scratch.Splines = SplineECS::SplineService::TryGet();
    std::vector<KeyedEntry> keyed;
    // The stable sort keeps this order on a full tie. The bake's color list takes the hand color zones before the
    // volumes' color writers; its ground stack takes the volumes before the sculpt and paint zones.
    static_assert(ZoneComponents::Size == 3, "a new zone kind takes its place in the bake order here");
    AppendZoneEntries<Components::TerrainColorZone>(world, reach, keyed);
    world.Query<ECS::Read<Components::TerrainModifierVolume>, ECS::Read<Components::WorldTransform>,
                ECS::Optional<Components::SplineComponent>>()
        .IncludeDisabled()
        .Each([&world, &reach, &scratch, &keyed](ECS::EntityHandle entity,
                                                 const Components::TerrainModifierVolume& volume,
                                                 const Components::WorldTransform& xf,
                                                 const Components::SplineComponent* spline) {
            AppendVolumeEntry(world, reach, scratch, entity, volume, xf, spline, keyed);
        });
    AppendZoneEntries<Components::TerrainSculptZone>(world, reach, keyed);
    AppendZoneEntries<Components::TerrainPaintZone>(world, reach, keyed);
    std::stable_sort(keyed.begin(), keyed.end(), StackEntryBefore);
    out.reserve(keyed.size());
    for (KeyedEntry& entry : keyed)
        out.push_back(std::move(entry.Entry));
}

} // namespace GameEngine::TerrainECS
