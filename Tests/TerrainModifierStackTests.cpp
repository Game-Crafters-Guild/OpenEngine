// The modifier stack of a terrain (CollectTerrainModifierStack): the modifiers and the hand layers that
// reach one terrain, in the order the bake applies them. The bake's own gathered stack
// (TerrainModifierSystem::SnapshotSurfaceBake) is the oracle for the order: the two must agree on every
// tie, for every shape, and keep a switched-off modifier at the place it takes when on.

#include <gtest/gtest.h>

#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Vector3.h"
#include "ModifierStack/TerrainModifierBakeOrder.h" // TerrainECS/Source
#include "ModifierStack/TerrainModifierFootprint.h" // TerrainECS/Source
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/ModifierStack/TerrainModifierStack.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceBakeInputs.h"
#include "TerrainTestHelpers.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

constexpr float32 kTerrainSize = 256.0f;
constexpr float32 kHeightScale = 64.0f;

struct ScopedServices
{
    ScopedServices()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        if (SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Shutdown();
        SplineECS::SplineService::Initialize();
    }
    ~ScopedServices()
    {
        if (SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Shutdown();
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
    }
};

Components::WorldTransform At(float32 x, float32 z)
{
    Components::WorldTransform xf{};
    xf.Position.X = x;
    xf.Position.Z = z;
    return xf;
}

// A resident tiled terrain of kTerrainSize with its corner at (originX, 0), and its entity, which stands at
// the terrain's center.
struct TiledTerrain
{
    TiledTerrainHandle Handle;
    ECS::EntityHandle Entity;
};

TiledTerrain CreateTiledTerrain(ECS::World& world, float32 originX,
                                Components::TerrainDomain domain = Components::TerrainDomain::Planar)
{
    TerrainService& service = TerrainService::Get();
    TiledTerrainConfig config{};
    config.Base = TerrainTests::GeneratedNoiseBase();
    config.WorldSizeX = kTerrainSize;
    config.WorldSizeZ = kTerrainSize;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = 0.5f;
    TiledTerrain terrain;
    terrain.Handle = service.CreateTiledTerrain(config);
    TiledTerrainData* tiled = service.GetTiledTerrainData(terrain.Handle);
    TerrainTests::PlaceTiledTerrainCorner(*tiled, originX, 0.0f);
    for (uint32 z = 0; z < tiled->Config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < tiled->Config.TilesPerAxisX; ++x)
            service.LoadTile(terrain.Handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                TileLodState::Full;

    terrain.Entity = world.CreateEntity();
    Components::Terrain component{};
    component.SizeX = kTerrainSize;
    component.SizeZ = kTerrainSize;
    component.HeightScale = kHeightScale;
    component.Domain = domain;
    component.BaseSource = Components::TerrainBaseSource::HeightmapAsset;
    component.TiledTerrainHandle = terrain.Handle.Index;
    component.TiledTerrainGeneration = terrain.Handle.Generation;
    world.AddComponentImmediate<Components::Terrain>(terrain.Entity, component);
    world.AddComponentImmediate<Components::WorldTransform>(
        terrain.Entity, At(originX + kTerrainSize * 0.5f, kTerrainSize * 0.5f));
    return terrain;
}

void Tag(ECS::World& world, ECS::EntityHandle entity, const char* text)
{
    world.AddComponentImmediate<Components::SceneEntityTag>(entity, Components::MakeSceneEntityTag(text));
}

// A volume of `shape` at (x, z) with one Add offset, so the bake keeps it.
ECS::EntityHandle CreateVolume(ECS::World& world, Components::TerrainVolumeShape shape, float32 priority, float32 x,
                               float32 z)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = shape;
    volume.Radius = 20.0f;
    volume.RectHalfX = 20.0f;
    volume.RectHalfZ = 10.0f;
    volume.Falloff = 2.0f;
    volume.Priority = priority;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(entity, volume);
    world.AddComponentImmediate<Components::WorldTransform>(entity, At(x, z));
    Components::TerrainHeightOffsetEffect offset{};
    offset.Offset = 1.0f;
    offset.Blend = Components::TerrainModifierBlend::Add;
    world.AddComponentImmediate<Components::TerrainHeightOffsetEffect>(entity, offset);
    return entity;
}

// A spline path volume along a straight local route from (-30, 0) to (30, 0), placed at (x, z).
ECS::EntityHandle CreateSplineVolume(ECS::World& world, float32 priority, float32 x, float32 z)
{
    SplineECS::SplineService& splines = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle handle = splines.CreateSpline(Spline::SplineType::CatmullRom, false);
    Spline::SplineData* data = splines.GetSplineData(handle);
    data->AddPoint(Mathematics::Vector3(-30.0f, 0.0f, 0.0f), 4.0f);
    data->AddPoint(Mathematics::Vector3(0.0f, 0.0f, 5.0f), 4.0f);
    data->AddPoint(Mathematics::Vector3(30.0f, 0.0f, 0.0f), 4.0f);
    splines.RebuildCache(handle);

    const ECS::EntityHandle entity = CreateVolume(world, Components::TerrainVolumeShape::SplinePath, priority, x, z);
    Components::SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    world.AddComponentImmediate<Components::SplineComponent>(entity, spline);
    return entity;
}

template <typename TZone>
ECS::EntityHandle CreateZone(ECS::World& world, float32 priority, float32 x, float32 z)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    TZone zone{};
    zone.ExtentX = 16.0f;
    zone.ExtentZ = 16.0f;
    zone.Priority = priority;
    world.AddComponentImmediate<TZone>(entity, zone);
    world.AddComponentImmediate<Components::WorldTransform>(entity, At(x, z));
    return entity;
}

std::vector<ECS::EntityHandle> StackEntities(ECS::World& world, ECS::EntityHandle terrain, bool enabledOnly)
{
    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain, stack);
    std::vector<ECS::EntityHandle> entities;
    for (const TerrainModifierStackEntry& entry : stack)
        if (!enabledOnly || (entry.Enabled && ECS::Entity(&world, entry.Entity).IsEnabled()))
            entities.push_back(entry.Entity);
    return entities;
}

// The entities of the entries the bake applies as stack records: on, on an active entity, not skipped, not the base.
std::vector<ECS::EntityHandle> AppliedEntities(ECS::World& world, ECS::EntityHandle terrain)
{
    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain, stack);
    std::vector<ECS::EntityHandle> entities;
    for (const TerrainModifierStackEntry& entry : stack)
        if (entry.Enabled && ECS::Entity(&world, entry.Entity).IsEnabled() && entry.Skip == TerrainModifierSkip::None &&
            !entry.BaseRelief)
            entities.push_back(entry.Entity);
    return entities;
}

// A Global volume whose one effect is a Generated noise, at `priority`.
ECS::EntityHandle CreateGeneratedNoiseVolume(ECS::World& world, float32 priority)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Global;
    volume.Priority = priority;
    world.AddComponentImmediate<Components::TerrainModifierVolume>(entity, volume);
    world.AddComponentImmediate<Components::WorldTransform>(entity, At(0.0f, 0.0f));
    Components::TerrainNoiseEffect noise{};
    noise.Mode = Components::TerrainNoiseMode::Generated;
    world.AddComponentImmediate<Components::TerrainNoiseEffect>(entity, noise);
    return entity;
}

// The entities of the bake's gathered height and material stack, in the order it applies them.
std::vector<ECS::EntityHandle> BakeEntities(ECS::World& world, const TiledTerrain& terrain)
{
    TerrainModifierSystem system;
    system.Update(world, 1.0f / 60.0f);
    const TiledTerrainData* tiled = TerrainService::Get().GetTiledTerrainData(terrain.Handle);
    // The snapshot is held: the loop reads a member of what it points at.
    const std::shared_ptr<const TerrainSurfaceBakeInputs> snapshot =
        system.SnapshotSurfaceBake(*tiled, tiled->Config.HeightScale, {});
    std::vector<ECS::EntityHandle> entities;
    for (const ResolvedModifier& record : snapshot->Stack->AppliedModifiers)
        entities.push_back(record.Entity);
    return entities;
}

// Ten modifiers of every shape at one Priority, half tagged in an order unlike their creation, and one each
// below and above. Every one reaches the terrain.
void AuthorTiedMixedStack(ECS::World& world)
{
    constexpr float32 kCenter = kTerrainSize * 0.5f;
    Tag(world, CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, kCenter, kCenter), "m-circle");
    CreateVolume(world, Components::TerrainVolumeShape::Rectangle, 0.0f, kCenter + 30.0f, kCenter);
    Tag(world, CreateSplineVolume(world, 0.0f, kCenter, kCenter - 40.0f), "a-spline");
    Tag(world, CreateVolume(world, Components::TerrainVolumeShape::Global, 0.0f, 0.0f, 0.0f), "z-global");
    CreateVolume(world, Components::TerrainVolumeShape::SplineArea, 0.0f, kCenter, kCenter);
    Tag(world, CreateZone<Components::TerrainSculptZone>(world, 0.0f, kCenter - 50.0f, kCenter), "q-sculpt");
    CreateZone<Components::TerrainPaintZone>(world, 0.0f, kCenter + 50.0f, kCenter);
    Tag(world, CreateVolume(world, Components::TerrainVolumeShape::Rectangle, 0.0f, kCenter, kCenter + 40.0f),
        "b-rect");
    CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, kCenter - 20.0f, kCenter - 20.0f);
    Tag(world, CreateZone<Components::TerrainSculptZone>(world, 0.0f, kCenter + 60.0f, kCenter + 60.0f), "c-sculpt");
    CreateVolume(world, Components::TerrainVolumeShape::Circle, 5.0f, kCenter, kCenter);
    Tag(world, CreateVolume(world, Components::TerrainVolumeShape::Global, -5.0f, 0.0f, 0.0f), "y-global");
}

// A bake order key with the given parts; the entity is version 1 of slot `entityIndex`.
TerrainBakeOrderKey Key(float32 priority, bool tagged, uint64 tagHash, uint32 entityIndex)
{
    TerrainBakeOrderKey key;
    key.Priority = priority;
    key.HasSceneId = tagged;
    key.SceneIdHash = tagHash;
    key.Entity = ECS::EntityHandle(entityIndex, 1);
    return key;
}

} // namespace

// The bake and the query share BakesBefore, so a test that compares the two cannot see a change to it. This test
// holds the rule itself.
TEST(TerrainModifierStack, BakesBeforeOrdersByPriorityThenTagThenTagHashThenEntity)
{
    EXPECT_TRUE(BakesBefore(Key(-1.0f, false, 0u, 9u), Key(0.0f, true, 1u, 1u))) << "lower Priority first";
    EXPECT_FALSE(BakesBefore(Key(0.0f, true, 1u, 1u), Key(-1.0f, false, 0u, 9u))) << "lower Priority first";
    EXPECT_TRUE(BakesBefore(Key(0.0f, true, 9u, 9u), Key(0.0f, false, 0u, 1u))) << "a tagged entity first";
    EXPECT_FALSE(BakesBefore(Key(0.0f, false, 0u, 1u), Key(0.0f, true, 9u, 9u))) << "a tagged entity first";
    EXPECT_TRUE(BakesBefore(Key(0.0f, true, 1u, 9u), Key(0.0f, true, 2u, 1u))) << "the lower tag hash first";
    EXPECT_TRUE(BakesBefore(Key(0.0f, false, 0u, 1u), Key(0.0f, false, 0u, 2u))) << "the lower entity handle first";
    EXPECT_FALSE(BakesBefore(Key(0.0f, false, 0u, 1u), Key(0.0f, false, 0u, 1u))) << "a strict order";
}

TEST(TerrainModifierStack, TheStackIsTheBakeOrderOnTiesOfEveryShape)
{
    ScopedServices services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrain terrain = CreateTiledTerrain(world, 0.0f);
    AuthorTiedMixedStack(world);
    // The spline area has no spline component, so neither the bake nor the stack takes it.
    const std::vector<ECS::EntityHandle> bake = BakeEntities(world, terrain);
    ASSERT_EQ(bake.size(), 11u) << "every modifier but the spline area without a spline reaches the bake";

    EXPECT_EQ(StackEntities(world, terrain.Entity, false), bake);
}

TEST(TerrainModifierStack, ASwitchedOffModifierKeepsItsPlaceAndTheRestIsTheBakeOrder)
{
    ScopedServices services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrain terrain = CreateTiledTerrain(world, 0.0f);
    AuthorTiedMixedStack(world);
    const std::vector<ECS::EntityHandle> allOn = StackEntities(world, terrain.Entity, false);
    ASSERT_GE(allOn.size(), 4u);

    const ECS::EntityHandle volume = allOn[1];
    const ECS::EntityHandle entity = allOn[2];
    world.SetComponentEnabledImmediate(volume, ECS::GetComponentTypeId<Components::TerrainModifierVolume>(), false);
    ECS::Entity(&world, entity).SetEnabled(false);

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain.Entity, stack);
    ASSERT_EQ(stack.size(), allOn.size());
    for (std::size_t index = 0; index < stack.size(); ++index)
        EXPECT_EQ(stack[index].Entity, allOn[index]) << "position " << index;
    EXPECT_FALSE(stack[1].Enabled) << "the stack reads the volume's switch";
    EXPECT_TRUE(stack[2].Enabled) << "an entity switched off keeps its component switch on";

    EXPECT_EQ(StackEntities(world, terrain.Entity, true), BakeEntities(world, terrain));
}

TEST(TerrainModifierStack, ATerrainListsWhatReachesItAndAGlobalReachesEveryTerrain)
{
    ScopedServices services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrain west = CreateTiledTerrain(world, 0.0f);
    const TiledTerrain east = CreateTiledTerrain(world, kTerrainSize + 100.0f);
    const ECS::EntityHandle inWest = CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 100.0f, 100.0f);
    // Circles of 20 m with 2 m of falloff in the 100 m gap: the first reaches 2 m into the west terrain through
    // its falloff, the second stops 2 m short of the east terrain.
    const ECS::EntityHandle nearWest =
        CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, kTerrainSize + 20.0f, 100.0f);
    const ECS::EntityHandle shortOfEast =
        CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, kTerrainSize + 76.0f, 100.0f);
    const ECS::EntityHandle global = CreateVolume(world, Components::TerrainVolumeShape::Global, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle eastPaint =
        CreateZone<Components::TerrainPaintZone>(world, 0.0f, kTerrainSize + 150.0f, 100.0f);

    const std::vector<ECS::EntityHandle> westStack = StackEntities(world, west.Entity, false);
    const std::vector<ECS::EntityHandle> eastStack = StackEntities(world, east.Entity, false);
    const auto contains = [](const std::vector<ECS::EntityHandle>& entities, ECS::EntityHandle entity) {
        return std::find(entities.begin(), entities.end(), entity) != entities.end();
    };
    EXPECT_TRUE(contains(westStack, inWest));
    EXPECT_FALSE(contains(eastStack, inWest));
    EXPECT_TRUE(contains(westStack, nearWest)) << "the falloff is part of the footprint";
    EXPECT_FALSE(contains(eastStack, nearWest));
    EXPECT_FALSE(contains(westStack, shortOfEast));
    EXPECT_FALSE(contains(eastStack, shortOfEast)) << "the circle stops short of the east terrain";
    EXPECT_TRUE(contains(westStack, global));
    EXPECT_TRUE(contains(eastStack, global));
    EXPECT_TRUE(contains(eastStack, eastPaint));
    EXPECT_FALSE(contains(westStack, eastPaint));
}

// The planet bake places a circle or rectangle volume through a Flatten, a Noise or a Stamp that joins no pool
// (IsSphereSupportedModifier), and a hand sculpt.
TEST(TerrainModifierStack, APlanetListsWhatItsBakePlaces)
{
    ScopedServices services;
    ECS::World world;
    const TiledTerrain planet = CreateTiledTerrain(world, 0.0f, Components::TerrainDomain::Spherical);
    const ECS::EntityHandle circle = CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 0.0f, 0.0f);
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(circle, Components::TerrainFlattenEffect{});
    CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 50.0f, 0.0f);
    const ECS::EntityHandle sculpt = CreateZone<Components::TerrainSculptZone>(world, 0.0f, 5000.0f, 0.0f);
    CreateVolume(world, Components::TerrainVolumeShape::Global, 0.0f, 0.0f, 0.0f);
    CreateSplineVolume(world, 0.0f, 0.0f, 0.0f);
    CreateZone<Components::TerrainPaintZone>(world, 0.0f, 0.0f, 0.0f);

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, planet.Entity, stack);
    std::vector<ECS::EntityHandle> listed;
    for (const TerrainModifierStackEntry& entry : stack)
        listed.push_back(entry.Entity);
    std::sort(listed.begin(), listed.end());
    std::vector<ECS::EntityHandle> expected{circle, sculpt};
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(listed, expected) << "a circle with only a Height Offset, a global, a spline and hand paint are not "
                                   "placed on a planet";

    const auto listedCircle = std::find_if(stack.begin(), stack.end(), [circle](const TerrainModifierStackEntry& entry) {
        return entry.Entity == circle;
    });
    ASSERT_NE(listedCircle, stack.end());
    EXPECT_EQ(listedCircle->Effects, std::vector<ECS::ComponentTypeId>{ECS::GetComponentTypeId<Components::TerrainFlattenEffect>()})
        << "the planet bake applies the Flatten and skips the Height Offset";
}

// An effect that blends by Average joins a pool, and the planet bake places no pooled effect (HasSpherePath).
TEST(TerrainModifierStack, APlanetDoesNotListAVolumeWhoseFlattenJoinsAPool)
{
    ScopedServices services;
    ECS::World world;
    const TiledTerrain planet = CreateTiledTerrain(world, 0.0f, Components::TerrainDomain::Spherical);
    const ECS::EntityHandle pooled = CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 0.0f, 0.0f);
    Components::TerrainFlattenEffect flatten{};
    flatten.Blend = Components::TerrainModifierBlend::Average;
    world.AddComponentImmediate<Components::TerrainFlattenEffect>(pooled, flatten);

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, planet.Entity, stack);
    EXPECT_TRUE(stack.empty()) << "neither the pooled Flatten nor the Height Offset has a sphere path";
}

TEST(TerrainModifierStack, TheGeneratedNoiseOfAFlatTerrainComesFirstAsItsBase)
{
    ScopedServices services;
    ECS::World world;
    const TiledTerrain terrain = CreateTiledTerrain(world, 0.0f);
    world.GetComponentForWrite<Components::Terrain>(terrain.Entity)->BaseSource = Components::TerrainBaseSource::Flat;
    const ECS::EntityHandle low = CreateVolume(world, Components::TerrainVolumeShape::Circle, -10.0f, 128.0f, 128.0f);
    const ECS::EntityHandle relief = CreateGeneratedNoiseVolume(world, 100.0f);

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain.Entity, stack);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(stack[0].Entity, relief) << "the base applies before every modifier, whatever its Priority";
    EXPECT_TRUE(stack[0].BaseRelief);
    ASSERT_EQ(stack[0].Effects.size(), 1u);
    EXPECT_EQ(stack[0].Effects[0], ECS::GetComponentTypeId<Components::TerrainNoiseEffect>());
    EXPECT_EQ(stack[1].Entity, low);

    world.GetComponentForWrite<Components::Terrain>(terrain.Entity)->BaseSource =
        Components::TerrainBaseSource::HeightmapAsset;
    CollectTerrainModifierStack(world, terrain.Entity, stack);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(stack[1].Entity, relief) << "on a heightmap terrain the volume sorts by its Priority";
    EXPECT_FALSE(stack[1].BaseRelief);
    EXPECT_EQ(stack[1].Skip, TerrainModifierSkip::BaseUnused) << "a heightmap terrain takes no base";
}

// The bake takes one base (FindGeneratedNoiseVolume: the highest Priority) and drops a second volume whose only
// effect is a Generated noise.
TEST(TerrainModifierStack, OneGeneratedNoiseIsTheBaseAndAnotherIsSkipped)
{
    ScopedServices services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrain terrain = CreateTiledTerrain(world, 0.0f);
    world.GetComponentForWrite<Components::Terrain>(terrain.Entity)->BaseSource = Components::TerrainBaseSource::Flat;
    const ECS::EntityHandle area = CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 128.0f, 128.0f);
    const ECS::EntityHandle ignored = CreateGeneratedNoiseVolume(world, 5.0f);
    const ECS::EntityHandle base = CreateGeneratedNoiseVolume(world, 10.0f);
    ASSERT_EQ(FindGeneratedNoiseVolume(world, GeneratedNoiseCandidates::SwitchedOn), base);

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain.Entity, stack);
    ASSERT_EQ(stack.size(), 3u);
    EXPECT_EQ(stack[0].Entity, base);
    EXPECT_TRUE(stack[0].BaseRelief);
    EXPECT_EQ(stack[1].Entity, area);
    EXPECT_EQ(stack[2].Entity, ignored) << "the skipped noise keeps the place of its Priority";
    EXPECT_FALSE(stack[2].BaseRelief);
    EXPECT_EQ(stack[2].Skip, TerrainModifierSkip::BaseElsewhere);
    EXPECT_EQ(AppliedEntities(world, terrain.Entity), BakeEntities(world, terrain));
}

// The base is its noise alone; the bake keeps the other effects of its volume at the volume's Priority.
TEST(TerrainModifierStack, TheOtherEffectsOfTheBaseVolumeApplyAtItsPriority)
{
    ScopedServices services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrain terrain = CreateTiledTerrain(world, 0.0f);
    world.GetComponentForWrite<Components::Terrain>(terrain.Entity)->BaseSource = Components::TerrainBaseSource::Flat;
    const ECS::EntityHandle below = CreateVolume(world, Components::TerrainVolumeShape::Circle, 5.0f, 128.0f, 128.0f);
    const ECS::EntityHandle above = CreateVolume(world, Components::TerrainVolumeShape::Circle, 15.0f, 100.0f, 100.0f);
    const ECS::EntityHandle base = CreateGeneratedNoiseVolume(world, 10.0f);
    Components::TerrainPaintLayerEffect paint{};
    paint.StackOrder = 1;
    world.AddComponentImmediate<Components::TerrainPaintLayerEffect>(base, paint);

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain.Entity, stack);
    ASSERT_EQ(stack.size(), 4u);
    EXPECT_EQ(stack[0].Entity, base);
    EXPECT_TRUE(stack[0].BaseRelief);
    EXPECT_EQ(stack[0].Effects, std::vector<ECS::ComponentTypeId>{ECS::GetComponentTypeId<Components::TerrainNoiseEffect>()})
        << "the base is the noise alone";
    EXPECT_EQ(stack[1].Entity, below);
    EXPECT_EQ(stack[2].Entity, base) << "the paint applies at the volume's Priority";
    EXPECT_FALSE(stack[2].BaseRelief);
    EXPECT_EQ(stack[2].Effects,
              std::vector<ECS::ComponentTypeId>{ECS::GetComponentTypeId<Components::TerrainPaintLayerEffect>()});
    EXPECT_EQ(stack[3].Entity, above);
    EXPECT_EQ(AppliedEntities(world, terrain.Entity), BakeEntities(world, terrain));
}

// The bake drops a spline volume whose Spline component is switched off; the stack lists it at its place and says why.
TEST(TerrainModifierStack, ASplineThatIsOffIsListedAsSkipped)
{
    ScopedServices services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrain terrain = CreateTiledTerrain(world, 0.0f);
    CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 128.0f, 128.0f);
    const ECS::EntityHandle road = CreateSplineVolume(world, 5.0f, 128.0f, 100.0f);
    world.SetComponentEnabledImmediate(road, ECS::GetComponentTypeId<Components::SplineComponent>(), false);

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain.Entity, stack);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(stack[1].Entity, road);
    EXPECT_TRUE(stack[1].Enabled) << "the volume's own switch is on";
    EXPECT_EQ(stack[1].Skip, TerrainModifierSkip::SplineOff);
    EXPECT_EQ(AppliedEntities(world, terrain.Entity), BakeEntities(world, terrain));
}

// The bake refuses a Stamp on a Global volume and drops a volume left with no effect.
TEST(TerrainModifierStack, AWholeTerrainVolumeWithOnlyAStampIsListedAsSkipped)
{
    ScopedServices services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrain terrain = CreateTiledTerrain(world, 0.0f);
    CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 128.0f, 128.0f);
    const ECS::EntityHandle stamped = CreateVolume(world, Components::TerrainVolumeShape::Global, 5.0f, 0.0f, 0.0f);
    world.GetComponentForWrite<Components::TerrainHeightOffsetEffect>(stamped)->Enabled = false;
    world.AddComponentImmediate<Components::TerrainStampEffect>(stamped, Components::TerrainStampEffect{});

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain.Entity, stack);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(stack[1].Entity, stamped);
    EXPECT_EQ(stack[1].Skip, TerrainModifierSkip::StampOnWholeTerrain);
    EXPECT_EQ(stack[1].Effects, std::vector<ECS::ComponentTypeId>{ECS::GetComponentTypeId<Components::TerrainStampEffect>()});
    EXPECT_EQ(AppliedEntities(world, terrain.Entity), BakeEntities(world, terrain));
}

// The bake drops a volume with no effect that is switched on.
TEST(TerrainModifierStack, AVolumeWithNoEffectOnIsListedAsSkipped)
{
    ScopedServices services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TiledTerrain terrain = CreateTiledTerrain(world, 0.0f);
    CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 128.0f, 128.0f);
    const ECS::EntityHandle empty = CreateVolume(world, Components::TerrainVolumeShape::Rectangle, 5.0f, 100.0f, 100.0f);
    world.GetComponentForWrite<Components::TerrainHeightOffsetEffect>(empty)->Enabled = false;

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain.Entity, stack);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(stack[1].Entity, empty);
    EXPECT_EQ(stack[1].Skip, TerrainModifierSkip::NoEffect);
    EXPECT_TRUE(stack[1].Effects.empty());
    EXPECT_EQ(AppliedEntities(world, terrain.Entity), BakeEntities(world, terrain));
}

// On a full tie (one entity at one Priority), the bake's color list takes the hand color zone before the volume's
// Color effect (TerrainModifierSystem::GatherModifiers appends the volumes' color writers after the zones).
TEST(TerrainModifierStack, AHandColorZoneComesBeforeAColorEffectOfTheSameEntity)
{
    ScopedServices services;
    ECS::World world;
    const TiledTerrain terrain = CreateTiledTerrain(world, 0.0f);
    const ECS::EntityHandle entity = CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 128.0f, 128.0f);
    world.AddComponentImmediate<Components::TerrainColorEffect>(entity, Components::TerrainColorEffect{});
    Components::TerrainColorZone zone{};
    zone.ExtentX = 16.0f;
    zone.ExtentZ = 16.0f;
    zone.Priority = 0.0f;
    world.AddComponentImmediate<Components::TerrainColorZone>(entity, zone);

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain.Entity, stack);
    ASSERT_EQ(stack.size(), 2u);
    EXPECT_EQ(stack[0].Kind, TerrainModifierStackKind::HandColor);
    EXPECT_EQ(stack[1].Kind, TerrainModifierStackKind::Volume);
}

namespace
{

// The entities and the Base marks of a terrain's stack, in order.
struct StackRow
{
    ECS::EntityHandle Entity;
    bool Base = false;
};

std::vector<StackRow> StackRows(ECS::World& world, ECS::EntityHandle terrain)
{
    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, terrain, stack);
    std::vector<StackRow> rows;
    for (const TerrainModifierStackEntry& entry : stack)
        rows.push_back({entry.Entity, entry.BaseRelief});
    return rows;
}

// A flat terrain with an area, a Generated noise at Priority 5 and one at Priority 10 (the base when all are on).
struct TwoNoises
{
    TiledTerrain Terrain;
    ECS::EntityHandle Area;
    ECS::EntityHandle Other;
    ECS::EntityHandle First;
};

TwoNoises AuthorTwoNoises(ECS::World& world)
{
    TwoNoises scene;
    scene.Terrain = CreateTiledTerrain(world, 0.0f);
    world.GetComponentForWrite<Components::Terrain>(scene.Terrain.Entity)->BaseSource =
        Components::TerrainBaseSource::Flat;
    scene.Area = CreateVolume(world, Components::TerrainVolumeShape::Circle, 0.0f, 128.0f, 128.0f);
    scene.Other = CreateGeneratedNoiseVolume(world, 5.0f);
    scene.First = CreateGeneratedNoiseVolume(world, 10.0f);
    return scene;
}

void SwitchVolume(ECS::World& world, ECS::EntityHandle entity, bool on)
{
    world.SetComponentEnabledImmediate(entity, ECS::GetComponentTypeId<Components::TerrainModifierVolume>(), on);
}

} // namespace

// The bake reads a switched-off volume as absent: with the base's volume off, it takes the other Generated noise as
// its base (FindGeneratedNoiseVolume). The off row keeps the base's place and says only that it is off; the new base
// keeps its own place and carries the Base mark there.
TEST(TerrainModifierStack, WithTheBaseSwitchedOffTheOtherGeneratedNoiseIsTheBase)
{
    ScopedServices services;
    ECS::World world;
    EnableTerrainModifierLifecycleEvents(world);
    const TwoNoises scene = AuthorTwoNoises(world);
    SwitchVolume(world, scene.First, false);
    ASSERT_EQ(FindGeneratedNoiseVolume(world, GeneratedNoiseCandidates::SwitchedOn), scene.Other)
        << "the bake's base";

    std::vector<TerrainModifierStackEntry> stack;
    CollectTerrainModifierStack(world, scene.Terrain.Entity, stack);
    ASSERT_EQ(stack.size(), 3u);
    EXPECT_EQ(stack[0].Entity, scene.First) << "the off noise keeps the base's place";
    EXPECT_FALSE(stack[0].Enabled);
    EXPECT_FALSE(stack[0].BaseRelief);
    EXPECT_EQ(stack[0].Skip, TerrainModifierSkip::None) << "a switched-off row says it is off, not why it is skipped";
    EXPECT_EQ(stack[2].Entity, scene.Other) << "the new base keeps its own place";
    EXPECT_TRUE(stack[2].BaseRelief);
}

// A switch never moves a row: switching the base off and on again keeps every row's index, and the Base mark moves
// to the other noise and back.
TEST(TerrainModifierStack, SwitchingTheBaseOffAndOnKeepsEveryRowInPlace)
{
    ScopedServices services;
    ECS::World world;
    const TwoNoises scene = AuthorTwoNoises(world);
    const std::vector<StackRow> on = StackRows(world, scene.Terrain.Entity);
    SwitchVolume(world, scene.First, false);
    const std::vector<StackRow> off = StackRows(world, scene.Terrain.Entity);
    SwitchVolume(world, scene.First, true);
    const std::vector<StackRow> again = StackRows(world, scene.Terrain.Entity);

    ASSERT_EQ(on.size(), 3u);
    ASSERT_EQ(off.size(), on.size());
    ASSERT_EQ(again.size(), on.size());
    for (size_t index = 0; index < on.size(); ++index)
    {
        EXPECT_EQ(off[index].Entity, on[index].Entity) << "row " << index << " moved when the base was switched off";
        EXPECT_EQ(again[index].Entity, on[index].Entity) << "row " << index << " moved when the base was switched on";
        EXPECT_EQ(again[index].Base, on[index].Base) << "row " << index;
    }
    EXPECT_EQ(on[0].Entity, scene.First);
    EXPECT_TRUE(on[0].Base);
    EXPECT_FALSE(off[0].Base) << "the off noise is not the base";
    EXPECT_TRUE(off[2].Base) << "the Base mark moves to the other noise";
}

// A switch never moves a row that is not the base either.
TEST(TerrainModifierStack, SwitchingAnAreaOffAndOnKeepsEveryRowInPlace)
{
    ScopedServices services;
    ECS::World world;
    const TwoNoises scene = AuthorTwoNoises(world);
    const std::vector<StackRow> on = StackRows(world, scene.Terrain.Entity);
    SwitchVolume(world, scene.Area, false);
    const std::vector<StackRow> off = StackRows(world, scene.Terrain.Entity);
    SwitchVolume(world, scene.Area, true);
    const std::vector<StackRow> again = StackRows(world, scene.Terrain.Entity);

    ASSERT_EQ(off.size(), on.size());
    ASSERT_EQ(again.size(), on.size());
    for (size_t index = 0; index < on.size(); ++index)
    {
        EXPECT_EQ(off[index].Entity, on[index].Entity) << "row " << index;
        EXPECT_EQ(again[index].Entity, on[index].Entity) << "row " << index;
    }
}

// A band's boxes hold every sample where it weighs more than zero, on a curve that bends 2.65 m out of the bounds of
// one of its 4 m chords: the boxes' growth by the chord length is what holds that bend.
TEST(TerrainModifierFootprint, ASplineBandsBoxesHoldEverySampleItWeighs)
{
    Spline::SplineData spline;
    spline.Type = Spline::SplineType::CatmullRom;
    for (const Mathematics::Vector3& point :
         {Mathematics::Vector3(-56.55f, 0.0f, -20.76f), Mathematics::Vector3(-60.18f, 0.0f, -18.66f),
          Mathematics::Vector3(15.01f, 0.0f, -2.14f), Mathematics::Vector3(-54.40f, 0.0f, 16.70f),
          Mathematics::Vector3(39.44f, 0.0f, -54.75f)})
        spline.AddPoint(point, 0.5f); // a 1 m band with no falloff: the weight is above zero within 0.5 m of the curve
    Spline::RebuildSplineCache(spline);
    ResolvedModifier band{};
    band.ModType = ResolvedModifier::Type::Volume;
    band.Shape = Components::TerrainModifierShape::Spline;
    band.SplineFillInterior = false;
    band.ResolvedSpline = &spline;
    band.Falloff = 0.0f;
    ComputeModifierBounds(band);
    constexpr float32 kStep = 4.0f;
    std::vector<Mathematics::Rect> boxes;
    ASSERT_TRUE(AppendSplineBandBoxes(band, kStep, boxes));

    constexpr float32 kSampleSpacing = 0.25f;
    uint32 weighed = 0;
    uint32 outside = 0;
    for (float32 z = band.BoundsMinZ; z <= band.BoundsMaxZ; z += kSampleSpacing)
        for (float32 x = band.BoundsMinX; x <= band.BoundsMaxX; x += kSampleSpacing)
        {
            if (ComputeWeight(band, x, z) <= 0.0f)
                continue;
            ++weighed;
            const bool inBox = std::any_of(boxes.begin(), boxes.end(), [x, z](const Mathematics::Rect& box) {
                return x >= box.X && x <= box.Right() && z >= box.Y && z <= box.Bottom();
            });
            outside += inBox ? 0u : 1u;
            EXPECT_TRUE(inBox || outside > 3u) << "sample (" << x << ", " << z << ") weighs more than zero outside every box";
        }
    EXPECT_GT(weighed, 0u);
    EXPECT_EQ(outside, 0u);
}
