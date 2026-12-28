#include "TerrainGroundEditScene.h"

#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "TerrainTestHelpers.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>

#include <gtest/gtest.h>

namespace GameEngine::TerrainTests
{

using namespace TerrainECS;

namespace
{

constexpr float32 kUpdateSeconds = 1.0f / 60.0f;
constexpr float32 kHeightScale = 64.0f;
constexpr uint32 kFullTilesPerAxis = 2;
constexpr float32 kZoneExtent = 200.0f;

bool IsSpline(const GroundVolume& volume)
{
    return volume.Shape == Components::TerrainVolumeShape::SplinePath ||
           volume.Shape == Components::TerrainVolumeShape::SplineArea;
}

float32 RadiusAt(const GroundVolume& volume, std::size_t point)
{
    return volume.Radii.empty() ? volume.Radius : volume.Radii[point];
}

// Makes the points of `spline` those of `volume`. True when one of them changed.
bool TakePoints(Spline::SplineData& spline, const GroundVolume& volume)
{
    bool changed = spline.Points.size() != volume.Points.size();
    if (changed)
    {
        spline.Points.clear();
        for (std::size_t point = 0; point < volume.Points.size(); ++point)
            spline.AddPoint(volume.Points[point], RadiusAt(volume, point));
    }
    for (uint32 point = 0; point < volume.Points.size(); ++point)
    {
        if (!Mathematics::SameVector(spline.Points[point].Position, volume.Points[point]))
        {
            spline.SetPointPosition(point, volume.Points[point]);
            changed = true;
        }
        if (spline.Points[point].Radius != RadiusAt(volume, point))
        {
            spline.SetPointRadius(point, RadiusAt(volume, point));
            changed = true;
        }
        if (!volume.Tangents.empty() && !Mathematics::SameVector(spline.Points[point].TangentOut, volume.Tangents[point]))
        {
            spline.SetPointTangents(point, volume.Tangents[point] * -1.0f, volume.Tangents[point]);
            changed = true;
        }
    }
    return changed;
}

SplineECS::SplineHandle SplineOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* component = world.GetComponent<Components::SplineComponent>(entity);
    return component ? SplineECS::SplineHandle(component->SplineDataIndex, component->SplineDataGeneration)
                     : SplineECS::SplineHandle{};
}

void NamePool(char (&group)[Components::kTerrainPoolGroupCapacity], bool own)
{
    std::memset(group, 0, sizeof(group));
    if (own)
        std::memcpy(group, "own", 3);
}

// Writes `component` over the one that `entity` holds, or adds it.
template <typename Component>
void Put(ECS::World& world, ECS::EntityHandle entity, const Component& component)
{
    if (auto* held = world.GetComponentForWrite<Component>(entity))
        *held = component;
    else
        world.AddComponentImmediate(entity, component);
}

} // namespace

ScopedGroundServices::ScopedGroundServices()
{
    if (TerrainService::IsInitialized())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    if (SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Shutdown();
    SplineECS::SplineService::Initialize();
}

ScopedGroundServices::~ScopedGroundServices()
{
    SplineECS::SplineService::Shutdown();
    TerrainService::Shutdown();
}

GUID MakeFlatZone()
{
    TerrainZonePayload payload;
    payload.Allocate(ZonePayloadFormat::SculptOffsetR32F, kZoneTexelsPerSide, kZoneTexelsPerSide);
    const GUID zone = GUID::Generate();
    TerrainService::Get().SeedZonePayloadForTests(zone, payload);
    return zone;
}

void DabZone(const GUID& zone, const ZoneDab& dab)
{
    TerrainService& service = TerrainService::Get();
    std::optional<ZoneTexelWriter> writer = service.EditZoneTexels(zone);
    ASSERT_TRUE(writer.has_value());
    for (int32 z = dab.FirstZ; z < dab.FirstZ + dab.Size; ++z)
        for (int32 x = dab.FirstX; x < dab.FirstX + dab.Size; ++x)
            writer->Offset(static_cast<uint32>(x), static_cast<uint32>(z)) += dab.Height;
    service.NotifyZonePayloadEdited(zone, dab.FirstX, dab.FirstZ, dab.FirstX + dab.Size, dab.FirstZ + dab.Size);
}

GroundEditScene::GroundEditScene(float32 sizeX, float32 sizeZ, float32 samplesPerMeter)
    : m_Pool(4u)
{
    TiledTerrainConfig config{};
    config.Base = GeneratedNoiseBase();
    config.WorldSizeX = sizeX;
    config.WorldSizeZ = sizeZ;
    config.HeightScale = kHeightScale;
    config.SamplesPerMeter = samplesPerMeter;
    TerrainService& service = TerrainService::Get();
    m_Handle = service.CreateTiledTerrain(config);
    m_Tiled = service.GetTiledTerrainData(m_Handle);
    for (uint32 z = 0; z < std::min(m_Tiled->Config.TilesPerAxisZ, kFullTilesPerAxis); ++z)
        for (uint32 x = 0; x < std::min(m_Tiled->Config.TilesPerAxisX, kFullTilesPerAxis); ++x)
            service.LoadTile(m_Handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                TileLodState::Full;

    m_World.SetJobSystem(&m_Pool);
    EnableTerrainModifierLifecycleEvents(m_World);
    Components::Terrain terrain{};
    terrain.SizeX = sizeX;
    terrain.SizeZ = sizeZ;
    terrain.HeightScale = kHeightScale;
    terrain.SamplesPerMeter = samplesPerMeter;
    terrain.TiledTerrainHandle = m_Handle.Index;
    terrain.TiledTerrainGeneration = m_Handle.Generation;
    const ECS::EntityHandle entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(entity, terrain);
    m_World.AddComponentImmediate(entity, TransformOfATerrainWithItsCornerAt(m_Handle, terrain));
    Components::TerrainGrass grass{};
    grass.GroundDarkening = 0.6f;
    m_World.AddComponentImmediate(entity, grass);
}

GroundEditScene::~GroundEditScene()
{
    m_System.WaitForGrassComposeForTests();
    SetVolumes({});
    TerrainService::Get().DestroyTiledTerrain(m_Handle);
}

void GroundEditScene::SetVolumes(const std::vector<GroundVolume>& volumes)
{
    const auto isGone = [&volumes](const Placed& placed) {
        return std::none_of(volumes.begin(), volumes.end(), [&placed](const GroundVolume& volume) {
            return volume.Id == placed.Volume.Id && volume.Shape == placed.Volume.Shape &&
                   volume.Offsets == placed.Volume.Offsets && volume.Claims == placed.Volume.Claims &&
                   (volume.HasSceneId || !placed.Volume.HasSceneId);
        });
    };
    for (const Placed& placed : m_Placed)
        if (isGone(placed))
            Remove(placed.Entity);
    std::erase_if(m_Placed, isGone);

    for (const GroundVolume& volume : volumes)
    {
        const auto placed = std::find_if(m_Placed.begin(), m_Placed.end(),
                                         [&volume](const Placed& entry) { return entry.Volume.Id == volume.Id; });
        if (placed == m_Placed.end())
        {
            m_Placed.push_back({volume, AddEntity(volume)});
            continue;
        }
        Write(placed->Entity, volume);
        placed->Volume = volume;
    }
}

void GroundEditScene::AddZone(const GUID& zone, float32 x, float32 z)
{
    Components::TerrainSculptZone sculpt{};
    sculpt.ExtentX = kZoneExtent;
    sculpt.ExtentZ = kZoneExtent;
    sculpt.Priority = 1000.0f;
    sculpt.Blend = Components::TerrainModifierBlend::Add;
    sculpt.PayloadRef.Set(zone);
    Components::WorldTransform transform{};
    transform.Position.X = m_Tiled->Corner().Float32X() + x;
    transform.Position.Z = m_Tiled->Corner().Float32Z() + z;
    const ECS::EntityHandle entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(entity, sculpt);
    m_World.AddComponentImmediate(entity, transform);
}

void GroundEditScene::AddWholeTerrainRules()
{
    Components::TerrainSurfaceRulesEffect rules{};
    rules.RuleCount = 2;
    const auto fill = [&rules](uint32 row, uint32 slot, Components::TerrainRuleConditionKind kind, float32 min,
                               float32 max, float32 feather) {
        Components::TerrainSurfaceRule& rule = rules.Rules[row];
        rule.MaterialSlot = slot;
        rule.Strength = 1.0f;
        rule.ConditionCount = 1;
        rule.Conditions[0].Kind = kind;
        rule.Conditions[0].Min = min;
        rule.Conditions[0].Max = max;
        rule.Conditions[0].Feather = feather;
    };
    fill(0, 2, Components::TerrainRuleConditionKind::SlopeDegrees, 5.0f, 90.0f, 10.0f);
    fill(1, 3, Components::TerrainRuleConditionKind::HeightMeters, 4.0f, 40.0f, 6.0f);
    const ECS::EntityHandle entity = m_World.CreateEntity();
    Components::TerrainModifierVolume volume{};
    volume.Shape = Components::TerrainVolumeShape::Global;
    volume.Priority = -100.0f;
    m_World.AddComponentImmediate(entity, volume);
    m_World.AddComponentImmediate(entity, rules);
    m_World.AddComponentImmediate(entity, Components::WorldTransform{});
}

void GroundEditScene::Update()
{
    m_World.SwapLifecycleEvents();
    m_System.Update(m_World, kUpdateSeconds);
}

void GroundEditScene::Settle()
{
    for (int32 update = 0; update < 4; ++update)
    {
        Update();
        m_System.WaitForGrassComposeForTests();
    }
}

void GroundEditScene::SettleAndEndRangeJob()
{
    Settle();
    m_System.WaitForComposedRangesForTests();
    Update();
}

ECS::EntityHandle GroundEditScene::AddEntity(const GroundVolume& volume)
{
    const ECS::EntityHandle entity = m_World.CreateEntity();
    if (IsSpline(volume))
    {
        const SplineECS::SplineHandle handle = SplineECS::SplineService::Get().CreateSpline(
            volume.Tangents.empty() ? Spline::SplineType::CatmullRom : Spline::SplineType::CubicBezier,
            volume.Closed || volume.Shape == Components::TerrainVolumeShape::SplineArea);
        Components::SplineComponent component{};
        component.SplineDataIndex = handle.Index();
        component.SplineDataGeneration = handle.Generation();
        m_World.AddComponentImmediate(entity, component);
    }
    Write(entity, volume);
    return entity;
}

void GroundEditScene::Write(ECS::EntityHandle entity, const GroundVolume& volume)
{
    if (IsSpline(volume))
    {
        SplineECS::SplineService& splines = SplineECS::SplineService::Get();
        const SplineECS::SplineHandle handle = SplineOf(m_World, entity);
        if (TakePoints(*splines.GetSplineData(handle), volume))
            splines.RebuildCache(handle);
    }

    if (volume.HasSceneId)
        Put(m_World, entity, Components::MakeSceneEntityTag("volume-" + std::to_string(volume.Id)));
    Components::TerrainModifierVolume shape{};
    shape.Shape = volume.Shape;
    shape.Radius = volume.Radius;
    shape.Falloff = volume.Falloff;
    shape.Priority = volume.Priority;
    Put(m_World, entity, shape);
    Components::WorldTransform transform{};
    transform.Position.X = m_Tiled->Corner().Float32X() + (IsSpline(volume) ? 0.0f : volume.X);
    transform.Position.Z = m_Tiled->Corner().Float32Z() + (IsSpline(volume) ? 0.0f : volume.Z);
    Put(m_World, entity, transform);

    if (volume.Offsets)
    {
        Components::TerrainHeightOffsetEffect offset{};
        offset.Offset = volume.Height;
        offset.Blend = volume.Blend;
        NamePool(offset.PoolGroup, volume.OwnPool);
        Put(m_World, entity, offset);
    }
    else
    {
        Components::TerrainFlattenEffect flatten{};
        flatten.UseVolumeHeight = IsSpline(volume);
        flatten.TargetHeight = volume.Height;
        flatten.Blend = volume.Blend;
        flatten.RespectClaims = !volume.Claims;
        NamePool(flatten.PoolGroup, volume.OwnPool);
        Put(m_World, entity, flatten);
    }
    if (volume.Claims)
        Put(m_World, entity, Components::TerrainGroundClaimEffect{});
    Components::TerrainGrassEffect grass{};
    grass.DensityScale = volume.GrassDensity;
    grass.GroundDarkeningScale = volume.GroundDarkening;
    Put(m_World, entity, grass);
    if (volume.ColorStrength > 0.0f)
    {
        Components::TerrainColorEffect color{};
        color.Strength = volume.ColorStrength;
        Put(m_World, entity, color);
    }
    else if (m_World.HasComponent<Components::TerrainColorEffect>(entity))
        m_World.RemoveComponentImmediate<Components::TerrainColorEffect>(entity);
    Components::TerrainPaintLayerEffect paint{};
    paint.LayerIndex = volume.PaintLayer;
    Put(m_World, entity, paint);
}

void GroundEditScene::Remove(ECS::EntityHandle entity)
{
    const bool ownsSpline = m_World.HasComponent<Components::SplineComponent>(entity);
    const SplineECS::SplineHandle spline = SplineOf(m_World, entity);
    m_World.DestroyEntityImmediate(entity);
    if (ownsSpline)
        SplineECS::SplineService::Get().DestroySpline(spline);
}

} // namespace GameEngine::TerrainTests
