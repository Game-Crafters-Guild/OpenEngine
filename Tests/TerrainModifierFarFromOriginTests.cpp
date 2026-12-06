// Terrain modifiers and the colour map far from the origin. A terrain bakes in the frame of its anchor: 0 on an axis
// within 16,384 m of the origin, else the sector of its center. A scene moved by whole sectors bakes the bytes that it
// bakes in place, and a terrain near the origin bakes the bytes of a bake in world 32 bits.

#include <gtest/gtest.h>

#include "TerrainTestHelpers.h"
#include "TerrainZoneTexelTestAccess.h"
#include "AssetCore/GUID.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/WorldPosition.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "SplineECS/SplineService.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/ModifierStack/TerrainModifierStack.h"
#include "TerrainECS/TerrainColorMap/TerrainColorMap.h"
#include "TerrainECS/TerrainGpuBake.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

constexpr float32 kHeightScale = 64.0f;
constexpr float32 kYawRadians = 0.5235987755982988f; // 30 degrees
// 292 sectors, 299,008 m: a 32-bit world position there rounds to 1/32 m.
constexpr float64 kFarMeters = 292.0 * Mathematics::kWorldSectorSize;

// The heights, splats and colour maps of every terrain of a scene, terrain by terrain, tile by tile.
struct SceneBytes
{
    std::vector<float32> Heights;
    std::vector<uint8> Splat;
    std::vector<uint8> Color;

    bool operator==(const SceneBytes&) const = default;
};

uint64 HashOf(const SceneBytes& bytes)
{
    uint64 hash = Hashing::Fnv1a64(bytes.Heights.data(), bytes.Heights.size() * sizeof(float32));
    hash = Hashing::Fnv1a64(bytes.Splat.data(), bytes.Splat.size(), hash);
    return Hashing::Fnv1a64(bytes.Color.data(), bytes.Color.size(), hash);
}

void AppendField(SceneBytes& bytes, const Terrain::HeightfieldData& heights, const std::vector<uint8>& splat,
                 const TerrainColorMap& color)
{
    bytes.Heights.insert(bytes.Heights.end(), heights.GetRawSamples(),
                         heights.GetRawSamples() + heights.GetSampleCount());
    bytes.Splat.insert(bytes.Splat.end(), splat.begin(), splat.end());
    bytes.Color.insert(bytes.Color.end(), color.Pixels.begin(), color.Pixels.end());
}

void AppendTiled(SceneBytes& bytes, const TiledTerrainData& tiled)
{
    for (uint32 z = 0; z < tiled.Config.TilesPerAxisZ; ++z)
        for (uint32 x = 0; x < tiled.Config.TilesPerAxisX; ++x)
        {
            const TerrainTileData& tile = *tiled.Tiles.at(TileCoord{static_cast<int32>(x), static_cast<int32>(z)});
            AppendField(bytes, tile.Heightfield(), tile.Splatmap, tile.ColorMap);
        }
}

// The transform of an entity at `center` + (offsetX, 0, offsetZ), added in double, turned by `yaw` about +Y.
Components::WorldTransform PlacedAt(const Mathematics::WorldPosition& center, float64 offsetX, float64 offsetZ,
                                    float32 yaw = 0.0f)
{
    Components::WorldTransform xf{};
    xf.Position = Mathematics::WorldPosition{center.X + offsetX, center.Y, center.Z + offsetZ};
    xf.Basis[0] = {std::cos(yaw), 0.0f, -std::sin(yaw)};
    xf.Basis[2] = {std::sin(yaw), 0.0f, std::cos(yaw)};
    return xf;
}

// One world with a terrain service, a spline service and a modifier system.
struct Scene
{
    struct Services
    {
        Services()
        {
            if (TerrainService::IsInitialized())
                TerrainService::Shutdown();
            TerrainService::Initialize();
            if (SplineECS::SplineService::IsInitialized())
                SplineECS::SplineService::Shutdown();
            SplineECS::SplineService::Initialize();
        }
        ~Services()
        {
            SplineECS::SplineService::Shutdown();
            TerrainService::Shutdown();
        }
    };

    Services Scoped; // first: the world and the system go before the services
    ECS::World World;
    TerrainModifierSystem System;
    std::vector<TiledTerrainData*> TiledTerrains;
    std::vector<ECS::EntityHandle> TiledTerrainEntities;
    std::vector<TerrainData*> SingleTerrains;

    Scene() { EnableTerrainModifierLifecycleEvents(World); }

    void Bake() { System.Update(World, 1.0f / 60.0f); }

    // A tiled terrain of sizeX x sizeZ meters centered on `center`, every tile resident at full detail.
    TiledTerrainData& AddTiledTerrain(const Mathematics::WorldPosition& center, float32 sizeX, float32 sizeZ,
                                      float32 samplesPerMeter, const TiledTerrainBase& base = {})
    {
        TerrainService& svc = TerrainService::Get();
        TiledTerrainConfig config{};
        config.Base = base;
        config.WorldSizeX = sizeX;
        config.WorldSizeZ = sizeZ;
        config.HeightScale = kHeightScale;
        config.SamplesPerMeter = samplesPerMeter;
        const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
        TiledTerrainData& tiled = *svc.GetTiledTerrainData(handle);
        for (uint32 z = 0; z < tiled.Config.TilesPerAxisZ; ++z)
            for (uint32 x = 0; x < tiled.Config.TilesPerAxisX; ++x)
                svc.LoadTile(handle, TileCoord{static_cast<int32>(x), static_cast<int32>(z)})->LodState =
                    TileLodState::Full;
        const ECS::EntityHandle e = World.CreateEntity();
        Components::Terrain terrain{};
        terrain.SizeX = sizeX;
        terrain.SizeZ = sizeZ;
        terrain.HeightScale = kHeightScale;
        terrain.SamplesPerMeter = samplesPerMeter;
        terrain.TiledTerrainHandle = handle.Index;
        terrain.TiledTerrainGeneration = handle.Generation;
        World.AddComponentImmediate<Components::Terrain>(e, terrain);
        World.AddComponentImmediate<Components::WorldTransform>(e, PlacedAt(center, 0.0, 0.0));
        TiledTerrains.push_back(&tiled);
        TiledTerrainEntities.push_back(e);
        return tiled;
    }

    // An untiled terrain of sizeX x sizeZ meters and samples x samples centered on `center`.
    TerrainData& AddSingleTerrain(const Mathematics::WorldPosition& center, float32 sizeX, float32 sizeZ,
                                  uint32 samples)
    {
        TerrainService& svc = TerrainService::Get();
        Terrain::TerrainConfig config{};
        config.HeightmapWidth = samples;
        config.HeightmapHeight = samples;
        config.WorldSizeX = sizeX;
        config.WorldSizeZ = sizeZ;
        config.HeightScale = kHeightScale;
        config.LODLevels = 4;
        const TerrainHandle handle = svc.CreateTerrain(config);
        const ECS::EntityHandle e = World.CreateEntity();
        Components::Terrain terrain{};
        terrain.SizeX = sizeX;
        terrain.SizeZ = sizeZ;
        terrain.HeightScale = kHeightScale;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
        terrain.BaseSource = Components::TerrainBaseSource::Flat;
        World.AddComponentImmediate<Components::Terrain>(e, terrain);
        World.AddComponentImmediate<Components::WorldTransform>(e, PlacedAt(center, 0.0, 0.0));
        TerrainData& data = *svc.GetTerrainData(handle);
        SingleTerrains.push_back(&data);
        return data;
    }

    // A modifier volume of `shape` at `xf`, with `radius` (a circle) or half extents (a rectangle).
    ECS::EntityHandle AddVolume(const Components::WorldTransform& xf, Components::TerrainVolumeShape shape,
                                float32 radius, float32 halfX = 0.0f, float32 halfZ = 0.0f)
    {
        const ECS::EntityHandle e = World.CreateEntity();
        Components::TerrainModifierVolume volume{};
        volume.Shape = shape;
        volume.Radius = radius;
        volume.RectHalfX = halfX;
        volume.RectHalfZ = halfZ;
        volume.Falloff = 8.0f;
        World.AddComponentImmediate<Components::TerrainModifierVolume>(e, volume);
        World.AddComponentImmediate<Components::WorldTransform>(e, xf);
        return e;
    }

    ECS::EntityHandle AddFlatten(const Components::WorldTransform& xf, float32 radius, float32 targetHeight)
    {
        const ECS::EntityHandle e = AddVolume(xf, Components::TerrainVolumeShape::Circle, radius);
        Components::TerrainFlattenEffect flatten{};
        flatten.TargetHeight = targetHeight;
        World.AddComponentImmediate(e, flatten);
        return e;
    }

    SceneBytes Bytes() const
    {
        SceneBytes bytes;
        for (const TiledTerrainData* tiled : TiledTerrains)
            AppendTiled(bytes, *tiled);
        for (const TerrainData* data : SingleTerrains)
            AppendField(bytes, data->Heightfield, data->Splatmap, data->ColorMap);
        return bytes;
    }
};

// A circle flatten, a masked stamp on a turned rectangle and a turned sculpt zone around `center`, on a terrain of
// 256 m there.
SceneBytes BakeHeightStack(const Mathematics::WorldPosition& center)
{
    Scene scene;
    scene.AddTiledTerrain(center, 256.0f, 256.0f, 1.0f);
    scene.AddFlatten(PlacedAt(center, 10.3, 7.7), 20.0f, 20.0f);

    const GUID maskGuid = GUID::Generate();
    std::vector<float32> mask(16u * 16u);
    for (uint32 i = 0; i < mask.size(); ++i)
        mask[i] = 0.15f + 0.7f * static_cast<float32>(i % 16u) / 15.0f;
    scene.System.SeedDecodedStampMaskForTests(maskGuid, mask, 16, 16);
    Components::TerrainStampEffect stamp{};
    stamp.HeightScale = 20.0f;
    stamp.StampAssetGuid.Set(maskGuid);
    scene.World.AddComponentImmediate(scene.AddVolume(PlacedAt(center, -40.7, 30.3, kYawRadians),
                                                      Components::TerrainVolumeShape::Rectangle, 0.0f, 18.0f, 12.0f),
                                      stamp);

    const GUID payloadGuid = GUID::Generate();
    TerrainZonePayload payload;
    payload.Allocate(ZonePayloadFormat::SculptOffsetR32F, 17, 17);
    for (uint32 i = 0; i < 17u * 17u; ++i)
        TestZoneTexels::Offset(payload, i) = 30.0f * static_cast<float32>(i % 17u) / 16.0f;
    TerrainService::Get().SeedZonePayloadForTests(payloadGuid, std::move(payload));
    const ECS::EntityHandle zoneEntity = scene.World.CreateEntity();
    Components::TerrainSculptZone zone{};
    zone.ExtentX = 24.0f;
    zone.ExtentZ = 16.0f;
    zone.Priority = 1000.0f;
    zone.PayloadRef.Set(payloadGuid);
    scene.World.AddComponentImmediate<Components::TerrainSculptZone>(zoneEntity, zone);
    scene.World.AddComponentImmediate<Components::WorldTransform>(zoneEntity,
                                                                  PlacedAt(center, 50.3, -40.7, kYawRadians));
    scene.Bake();
    return scene.Bytes();
}

// A flatten along a spline path at `xf`, its points at fractions of a millimeter grid in the entity's space.
ECS::EntityHandle AddSplineFlatten(Scene& scene, const Components::WorldTransform& xf)
{
    auto& splines = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle spline = splines.CreateSpline(Spline::SplineType::CatmullRom, false);
    Spline::SplineData* points = splines.GetSplineData(spline);
    points->AddPoint(Mathematics::Vector3(-80.1f, 0.0f, 20.3f), 6.0f);
    points->AddPoint(Mathematics::Vector3(-20.7f, 0.0f, -10.9f), 6.0f);
    points->AddPoint(Mathematics::Vector3(40.3f, 0.0f, 15.1f), 6.0f);
    points->AddPoint(Mathematics::Vector3(90.9f, 0.0f, -30.3f), 6.0f);
    splines.RebuildCache(spline);
    const ECS::EntityHandle e = scene.AddVolume(xf, Components::TerrainVolumeShape::SplinePath, 0.0f);
    Components::SplineComponent component{};
    component.SplineDataIndex = spline.Index();
    component.SplineDataGeneration = spline.Generation();
    scene.World.AddComponentImmediate<Components::SplineComponent>(e, component);
    Components::TerrainFlattenEffect flatten{};
    flatten.TargetHeight = 12.0f;
    scene.World.AddComponentImmediate(e, flatten);
    return e;
}

// `xf` turned by 90 degrees about +X, exactly: +Y goes to +Z and +Z to -Y.
Components::WorldTransform TurnedAboutX(Components::WorldTransform xf)
{
    xf.Basis[1] = {0.0f, 0.0f, 1.0f};
    xf.Basis[2] = {0.0f, -1.0f, 0.0f};
    return xf;
}

// A spline flatten at (`splineX`, 0, 0) on a terrain of 2,048 m x 512 m centered at (`terrainX`, 0, 0), turned by 90
// degrees about +X after its first bake and baked again; and a scene baked once with the spline turned.
struct TurnedSpline
{
    SceneBytes Turned;
    SceneBytes Fresh;
    SceneBytes Before;
};

TurnedSpline BakeTurnedSpline(float64 terrainX, float64 splineX)
{
    const Mathematics::WorldPosition terrainCenter{terrainX, 0.0, 0.0};
    const Components::WorldTransform splineXf = PlacedAt({splineX, 0.0, 0.0}, 0.0, 0.0);
    TurnedSpline result;
    {
        Scene scene;
        scene.AddTiledTerrain(terrainCenter, 2048.0f, 512.0f, 0.5f);
        const ECS::EntityHandle spline = AddSplineFlatten(scene, splineXf);
        scene.Bake();
        result.Before = scene.Bytes();
        *scene.World.GetComponentForWrite<Components::WorldTransform>(spline) = TurnedAboutX(splineXf);
        scene.Bake();
        result.Turned = scene.Bytes();
    }
    Scene fresh;
    fresh.AddTiledTerrain(terrainCenter, 2048.0f, 512.0f, 0.5f);
    AddSplineFlatten(fresh, TurnedAboutX(splineXf));
    fresh.Bake();
    result.Fresh = fresh.Bytes();
    return result;
}

// A flatten along a spline path whose points sit at fractions of a millimeter grid, around `center`.
SceneBytes BakeSplineCut(const Mathematics::WorldPosition& center)
{
    Scene scene;
    scene.AddTiledTerrain(center, 256.0f, 256.0f, 1.0f);
    AddSplineFlatten(scene, PlacedAt(center, 0.3, 0.7, kYawRadians));
    scene.Bake();
    return scene.Bytes();
}

// A colour zone with a 9 x 9 payload of distinct colours at (offsetX, offsetZ) from `center`, turned by 30 degrees.
void AddColorZone(Scene& scene, const Mathematics::WorldPosition& center, float64 offsetX, float64 offsetZ)
{
    TerrainZonePayload payload;
    payload.Allocate(ZonePayloadFormat::ColorRGBA32F, 9, 9);
    for (uint32 i = 0; i < payload.TexelCount(); ++i)
    {
        const std::size_t base = static_cast<std::size_t>(i) * kZonePayloadColorChannels;
        TestZoneTexels::Color(payload, base + 0) = static_cast<float32>(i % 9u) / 8.0f;
        TestZoneTexels::Color(payload, base + 1) = static_cast<float32>(i / 9u) / 8.0f;
        TestZoneTexels::Color(payload, base + 2) = 0.25f;
        TestZoneTexels::Color(payload, base + 3) = 1.0f;
    }
    const GUID guid = GUID::Generate();
    TerrainService::Get().SeedZonePayloadForTests(guid, std::move(payload));
    const ECS::EntityHandle e = scene.World.CreateEntity();
    Components::TerrainColorZone zone{};
    zone.ExtentX = 30.0f;
    zone.ExtentZ = 20.0f;
    zone.Falloff = 4.0f;
    zone.PayloadRef.Set(guid);
    scene.World.AddComponentImmediate<Components::TerrainColorZone>(e, zone);
    scene.World.AddComponentImmediate<Components::WorldTransform>(e, PlacedAt(center, offsetX, offsetZ, kYawRadians));
}

SceneBytes BakeColorZone(const Mathematics::WorldPosition& center)
{
    Scene scene;
    scene.AddTiledTerrain(center, 256.0f, 256.0f, 1.0f);
    AddColorZone(scene, center, -20.3, 15.7);
    scene.Bake();
    return scene.Bytes();
}

// A flatten at (10.3, 7.7) from `center`, baked, then nudged 5 mm along X and baked again. The splat store key
// before and after the nudge.
struct NudgedBake
{
    SceneBytes Bytes;
    uint64 KeyBefore = 0;
    uint64 KeyAfter = 0;
};

NudgedBake BakeNudgedFlatten(const Mathematics::WorldPosition& center)
{
    Scene scene;
    const TiledTerrainData& tiled = scene.AddTiledTerrain(center, 256.0f, 256.0f, 1.0f);
    const ECS::EntityHandle flatten = scene.AddFlatten(PlacedAt(center, 10.3, 7.7), 20.0f, 20.0f);
    scene.Bake();
    NudgedBake bake;
    bake.KeyBefore = scene.System.SurfaceStoreKey(tiled, PageStreaming::PageFieldKind::Splat, 0u,
                                                  tiled.Config.HeightScale, 0.0f,
                                                  TerrainColorGroundWrite{});
    scene.World.GetComponentForWrite<Components::WorldTransform>(flatten)->Position.X += 0.005;
    scene.Bake();
    bake.KeyAfter = scene.System.SurfaceStoreKey(tiled, PageStreaming::PageFieldKind::Splat, 0u,
                                                 tiled.Config.HeightScale, 0.0f,
                                                 TerrainColorGroundWrite{});
    bake.Bytes = scene.Bytes();
    return bake;
}

// The heights in meters of terrain `tiled`'s sample column `column` (0 or the last), all rows, and beside each the
// sum of the absolute height differences to its neighbor samples on X and on Z over the spacing: the slope on X plus
// the slope on Z.
struct EdgeColumn
{
    std::vector<float32> Heights;
    std::vector<float32> Slopes;
};

EdgeColumn EdgeOf(const TiledTerrainData& tiled, bool last)
{
    EdgeColumn edge;
    const uint32 tileX = last ? tiled.Config.TilesPerAxisX - 1u : 0u;
    for (uint32 tz = 0; tz < tiled.Config.TilesPerAxisZ; ++tz)
    {
        const Terrain::HeightfieldData& field =
            tiled.Tiles.at(TileCoord{static_cast<int32>(tileX), static_cast<int32>(tz)})->Heightfield();
        const uint32 w = field.GetWidth();
        const uint32 h = field.GetHeight();
        const float32 spacing = tiled.Config.TileWorldSize / static_cast<float32>(w - 1);
        const uint32 x = last ? w - 1 : 0;
        const uint32 inner = last ? w - 2 : 1;
        // A tile's last row is the next tile's first row: each row of the terrain once.
        const uint32 rows = tz + 1 < tiled.Config.TilesPerAxisZ ? h - 1 : h;
        for (uint32 z = 0; z < rows; ++z)
        {
            const float32 here = field.GetSample(x, z) * kHeightScale;
            const float32 slopeX = std::abs(here - field.GetSample(inner, z) * kHeightScale) / spacing;
            float32 slopeZ = 0.0f;
            if (z > 0)
                slopeZ = std::max(slopeZ, std::abs(here - field.GetSample(x, z - 1) * kHeightScale) / spacing);
            if (z + 1 < h)
                slopeZ = std::max(slopeZ, std::abs(here - field.GetSample(x, z + 1) * kHeightScale) / spacing);
            edge.Heights.push_back(here);
            edge.Slopes.push_back(slopeX + slopeZ);
        }
    }
    return edge;
}

// True when a height of `bytes` is above the flat base: the scene's modifiers baked.
bool RaisesTheGround(const SceneBytes& bytes)
{
    return std::any_of(bytes.Heights.begin(), bytes.Heights.end(), [](float32 height) { return height > 0.0f; });
}

// The splat channel with the largest weight at each sample of column `last` (0 or the last) of terrain `tiled`,
// each row of the terrain once.
std::vector<uint32> EdgeLeadingChannels(const TiledTerrainData& tiled, bool last)
{
    std::vector<uint32> channels;
    const uint32 tileX = last ? tiled.Config.TilesPerAxisX - 1u : 0u;
    for (uint32 tz = 0; tz < tiled.Config.TilesPerAxisZ; ++tz)
    {
        const TerrainTileData& tile = *tiled.Tiles.at(TileCoord{static_cast<int32>(tileX), static_cast<int32>(tz)});
        const uint32 w = tile.Heightfield().GetWidth();
        const uint32 rows = tz + 1 < tiled.Config.TilesPerAxisZ ? tile.Heightfield().GetHeight() - 1 : tile.Heightfield().GetHeight();
        for (uint32 z = 0; z < rows; ++z)
        {
            const uint8* texel = &tile.Splatmap[(static_cast<std::size_t>(z) * w + (last ? w - 1 : 0)) * 4u];
            channels.push_back(static_cast<uint32>(std::max_element(texel, texel + 4) - texel));
        }
    }
    return channels;
}

// A flatten at (9.61, 7.7) from `center` on a terrain of 256 m there, baked, then moved 0.4 m along X and baked
// again; and a scene baked once with the flatten at its last place. The box of the moved flatten ends on X 10 mm past
// a sample line (38.01 m from the center), where a 32-bit world value at 300 km rounds onto the line.
struct MovedFlatten
{
    PageStreaming::PageSampleRect Changed;
    SceneBytes Moved;
    SceneBytes Fresh;
};

MovedFlatten BakeMovedFlatten(const Mathematics::WorldPosition& center)
{
    MovedFlatten result;
    {
        Scene scene;
        TiledTerrainData& tiled = scene.AddTiledTerrain(center, 256.0f, 256.0f, 1.0f);
        const ECS::EntityHandle flatten = scene.AddFlatten(PlacedAt(center, 9.61, 7.7), 20.0f, 20.0f);
        scene.Bake();
        tiled.SurfaceChangedSince = tiled.SurfaceVersion; // a reader took the record
        scene.World.GetComponentForWrite<Components::WorldTransform>(flatten)->Position.X += 0.4;
        scene.Bake();
        result.Changed = tiled.SurfaceChanged;
        result.Moved = scene.Bytes();
    }
    Scene fresh;
    fresh.AddTiledTerrain(center, 256.0f, 256.0f, 1.0f);
    fresh.AddFlatten(PlacedAt(center, 9.61 + 0.4, 7.7), 20.0f, 20.0f);
    fresh.Bake();
    result.Fresh = fresh.Bytes();
    return result;
}

// The unified grass field of a terrain of 256 m at `center` with a grass region on a rectangle turned by 30 degrees
// at (10.3, 7.7) from `center`.
std::vector<uint8> ComposeGrassRegion(const Mathematics::WorldPosition& center)
{
    Scene scene;
    const TiledTerrainData& tiled = scene.AddTiledTerrain(center, 256.0f, 256.0f, 1.0f);
    const ECS::EntityHandle region = scene.AddVolume(PlacedAt(center, 10.3, 7.7, kYawRadians),
                                                     Components::TerrainVolumeShape::Rectangle, 0.0f, 18.0f, 12.0f);
    Components::TerrainGrassEffect grass{};
    grass.HeightScale = 0.4f;
    grass.DensityScale = 0.6f;
    scene.World.AddComponentImmediate(region, grass);
    scene.Bake();
    return tiled.GrassUnifiedField.Pixels;
}

// The GPU height bake's batch of a flatten at (10.3, 7.7) from `center` on a terrain of 256 m there with the noise
// base, and the terrain's bake frame anchor.
struct GpuBakeRows
{
    std::vector<ModifierGpu> Rows;
    std::vector<GpuHeightBakeTileRequest> Tiles;
    Mathematics::WorldPosition Anchor;
    // The refusals of the terrain and of its modifiers (GpuHeightBakeRefusalReason); 0 on the GPU path.
    uint32 TerrainRefusal = 0;
    uint32 ModifierRefusal = 0;
};

GpuBakeRows RecordGpuBakeRows(const Mathematics::WorldPosition& center)
{
    Scene scene;
    SetGpuHeightBakeEnabledForTests(1);
    TiledTerrainData& tiled =
        scene.AddTiledTerrain(center, 256.0f, 256.0f, 1.0f, TerrainTests::GeneratedNoiseBase());
    tiled.AtlasGpuBakeEligible = true;
    const ECS::EntityHandle flatten = scene.AddFlatten(PlacedAt(center, 10.3, 7.7), 20.0f, 20.0f);
    // The kernel's flatten takes its own target height (the volume's height refuses the GPU path).
    scene.World.GetComponentForWrite<Components::TerrainFlattenEffect>(flatten)->UseVolumeHeight = false;
    scene.Bake();
    SetGpuHeightBakeEnabledForTests(-1);
    return {tiled.GpuBakeBatch.Modifiers, tiled.GpuBakeBatch.Tiles, tiled.BakeFrame().Anchor(),
            static_cast<uint32>(tiled.HeightBakeReport.TerrainRefusal),
            static_cast<uint32>(tiled.HeightBakeReport.ModifierRefusal.Reason)};
}

template <typename T>
bool SameBytes(const std::vector<T>& a, const std::vector<T>& b)
{
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0;
}

// `rows` with the world sectors that they hold moved by `sectors` on X and Z: the rows' own frames and the tiles'
// exact first samples and their next tiles' first samples. The frame values stay.
GpuBakeRows MovedBySectors(GpuBakeRows rows, int32 sectors)
{
    for (ModifierGpu& row : rows.Rows)
    {
        row.OwnSectorX += sectors;
        row.OwnSectorZ += sectors;
    }
    for (GpuHeightBakeTileRequest& tile : rows.Tiles)
    {
        tile.ExactOrigin.SectorX += sectors;
        tile.ExactOrigin.SectorZ += sectors;
        tile.ExactEnd.SectorX += sectors;
        tile.ExactEnd.SectorZ += sectors;
    }
    return rows;
}

// Whether the Terrain panel lists, on a terrain of 256.02 m centered at `center`, a circle flatten whose box overlaps
// the terrain's +X edge by 5 mm.
bool PanelListsAnEdgeFlatten(const Mathematics::WorldPosition& center)
{
    Scene scene;
    const ECS::EntityHandle terrainEntity = scene.World.CreateEntity();
    Components::Terrain terrain{};
    terrain.SizeX = 256.02f;
    terrain.SizeZ = 256.02f;
    scene.World.AddComponentImmediate<Components::Terrain>(terrainEntity, terrain);
    scene.World.AddComponentImmediate<Components::WorldTransform>(terrainEntity, PlacedAt(center, 0.0, 0.0));
    // The box reaches the radius plus the falloff (AddVolume) past the center.
    const float64 reach = 20.0 + 8.0;
    const float64 edge = 0.5 * static_cast<float64>(terrain.SizeX);
    const ECS::EntityHandle flatten = scene.AddFlatten(PlacedAt(center, edge - 0.005 + reach, 0.0), 20.0f, 20.0f);
    std::vector<TerrainModifierStackEntry> entries;
    CollectTerrainModifierStack(scene.World, terrainEntity, entries);
    return std::any_of(entries.begin(), entries.end(),
                       [flatten](const TerrainModifierStackEntry& entry) { return entry.Entity == flatten; });
}

const Mathematics::WorldPosition kInPlace{};
const Mathematics::WorldPosition kFar{kFarMeters, 0.0, kFarMeters};

} // namespace

TEST(TerrainModifierFarFromOrigin, AHeightStackMovedBy292SectorsBakesTheBytesThatItBakesInPlace)
{
    const SceneBytes inPlace = BakeHeightStack(kInPlace);
    const SceneBytes far = BakeHeightStack(kFar);
    ASSERT_TRUE(RaisesTheGround(inPlace)) << "the modifiers baked nothing";
    EXPECT_TRUE(inPlace.Heights == far.Heights) << "the flatten, the stamp or the sculpt zone moved at 300 km";
    EXPECT_TRUE(inPlace.Splat == far.Splat);
}

TEST(TerrainModifierFarFromOrigin, ASplineCutMovedBy292SectorsBakesTheBytesThatItBakesInPlace)
{
    const SceneBytes inPlace = BakeSplineCut(kInPlace);
    const SceneBytes far = BakeSplineCut(kFar);
    ASSERT_TRUE(RaisesTheGround(inPlace)) << "the modifiers baked nothing";
    EXPECT_TRUE(inPlace.Heights == far.Heights) << "the cut left its spline at 300 km";
    EXPECT_TRUE(inPlace.Splat == far.Splat);
}

TEST(TerrainModifierFarFromOrigin, AColorZoneMovedBy292SectorsComposesTheTexelsThatItComposesInPlace)
{
    const SceneBytes inPlace = BakeColorZone(kInPlace);
    const SceneBytes far = BakeColorZone(kFar);
    ASSERT_FALSE(inPlace.Color.empty()) << "the zone wrote no colour map";
    EXPECT_TRUE(inPlace.Color == far.Color) << "the colour zone moved at 300 km";
}

// 5 mm at 300 km is under the 31.25 mm step of a 32-bit position there.
TEST(TerrainModifierFarFromOrigin, AFiveMillimeterNudgeAt300KilometersBakesAndChangesTheStoreKey)
{
    const NudgedBake inPlace = BakeNudgedFlatten(kInPlace);
    const NudgedBake far = BakeNudgedFlatten(kFar);
    ASSERT_TRUE(RaisesTheGround(inPlace.Bytes)) << "the flatten baked nothing";
    EXPECT_NE(far.KeyAfter, far.KeyBefore) << "the store key of the nudged flatten did not change";
    EXPECT_TRUE(inPlace.Bytes.Heights == far.Bytes.Heights) << "the nudge at 300 km did not bake";
}

// A tiled and an untiled terrain of 2,000 m x 1,400 m centered at (1000.1, -700.7), with a flatten and a colour
// zone at fractional offsets: inside the band the frame keeps the 32-bit world corner and positions. The value is
// the output of the bake in world 32 bits.
TEST(TerrainModifierFarFromOrigin, AnOffCenterTerrainNearTheOriginKeepsItsBytes)
{
    constexpr uint64 kPinnedOutput = 0x69bfdc2ff0c89f54ull;
    const Mathematics::WorldPosition center{1000.1, 0.0, -700.7};
    Scene scene;
    scene.AddTiledTerrain(center, 2000.0f, 1400.0f, 0.5f);
    scene.AddSingleTerrain(center, 2000.0f, 1400.0f, 257u);
    scene.AddFlatten(PlacedAt(center, 10.3, 7.7), 40.0f, 20.0f);
    AddColorZone(scene, center, -20.3, 15.7);
    scene.Bake();
    const SceneBytes bytes = scene.Bytes();
    ASSERT_FALSE(bytes.Color.empty());
    const uint64 output = HashOf(bytes);
    EXPECT_EQ(output, kPinnedOutput) << std::hex << "the bake near the origin changed (now 0x" << output << ")";
}

// Two terrains 2,048 m wide centered at 292 and 294 sectors on X, both at 292 sectors on Z, meet at x = 300,032 m
// with the anchors 299,008 m and 301,056 m. A base noise and a flatten across the edge: the edge heights agree within
// the slope times 0.49 mm (four half steps of local values under 2,560 m), plus two steps of the stored height.
TEST(TerrainModifierFarFromOrigin, TwoFarTerrainsWithDifferentAnchorsAgreeAtTheirEdge)
{
    Scene scene;
    const float64 sector = Mathematics::kWorldSectorSize;
    const TiledTerrainData& west = scene.AddTiledTerrain({292.0 * sector, 0.0, kFarMeters}, 2048.0f, 512.0f, 0.5f,
                                                         TerrainTests::GeneratedNoiseBase());
    const TiledTerrainData& east = scene.AddTiledTerrain({294.0 * sector, 0.0, kFarMeters}, 2048.0f, 512.0f, 0.5f,
                                                         TerrainTests::GeneratedNoiseBase());
    scene.AddFlatten(PlacedAt({293.0 * sector, 0.0, kFarMeters}, 0.3, 10.7), 30.0f, 20.0f);
    scene.Bake();
    const EdgeColumn westEdge = EdgeOf(west, /*last*/ true);
    const EdgeColumn eastEdge = EdgeOf(east, /*last*/ false);
    ASSERT_EQ(westEdge.Heights.size(), eastEdge.Heights.size());
    ASSERT_FALSE(westEdge.Heights.empty());
    constexpr float32 kPositionBound = 0.49e-3f;
    for (std::size_t i = 0; i < westEdge.Heights.size(); ++i)
    {
        const float32 slope = std::max(westEdge.Slopes[i], eastEdge.Slopes[i]);
        // Two steps of the stored height: each terrain rounds its normalized height once.
        const float32 height = std::abs(westEdge.Heights[i]);
        const float32 heightSteps = 2.0f * (std::nextafter(height, INFINITY) - height);
        EXPECT_LE(std::abs(westEdge.Heights[i] - eastEdge.Heights[i]), slope * kPositionBound + heightSteps)
            << "row " << i;
    }
}

// A flatten moved 0.4 m on a terrain at 300 km publishes the surface rect that it publishes in place, and its region
// bake gives the bytes of a full bake at its last place. The box's edge is 10 mm past a sample line.
TEST(TerrainModifierFarFromOrigin, AMovedFlattenAt300KilometersDirtiesTheSamplesThatItDirtiesInPlace)
{
    const MovedFlatten inPlace = BakeMovedFlatten(kInPlace);
    const MovedFlatten far = BakeMovedFlatten(kFar);
    ASSERT_TRUE(RaisesTheGround(inPlace.Moved)) << "the flatten baked nothing";
    EXPECT_EQ(far.Changed.MinX, inPlace.Changed.MinX);
    EXPECT_EQ(far.Changed.MaxX, inPlace.Changed.MaxX) << "the dirty area ends one sample short at 300 km";
    EXPECT_EQ(far.Changed.MinZ, inPlace.Changed.MinZ);
    EXPECT_EQ(far.Changed.MaxZ, inPlace.Changed.MaxZ);
    EXPECT_TRUE(inPlace.Moved == inPlace.Fresh) << "the region bake in place is not the full bake";
    EXPECT_TRUE(far.Moved == far.Fresh) << "the region bake at 300 km is not the full bake";
}

TEST(TerrainModifierFarFromOrigin, AGrassRegionMovedBy292SectorsComposesTheFieldThatItComposesInPlace)
{
    const std::vector<uint8> inPlace = ComposeGrassRegion(kInPlace);
    const std::vector<uint8> far = ComposeGrassRegion(kFar);
    ASSERT_FALSE(inPlace.empty()) << "the region composed no grass field";
    EXPECT_TRUE(inPlace == far) << "the grass region moved at 300 km";
}

// A terrain of 300.02 m at 300 km moved by 4 mm: its corner moves, its 32-bit center does not. It bakes whole: the
// bytes equal those of a terrain made at the new place.
TEST(TerrainModifierFarFromOrigin, AFarTerrainMovedUnderOneWorldStepBakesWhole)
{
    constexpr float32 kSize = 300.02f;
    constexpr float64 kMove = 0.004;
    const Mathematics::WorldPosition moved{kFarMeters + kMove, 0.0, kFarMeters};
    ASSERT_EQ(static_cast<float32>(moved.X), static_cast<float32>(kFar.X)) << "the move must stay under a 32-bit step";
    SceneBytes before;
    SceneBytes after;
    {
        // One scene at a time: each scene starts the terrain service again.
        Scene scene;
        scene.AddTiledTerrain(kFar, kSize, kSize, 1.0f);
        scene.AddFlatten(PlacedAt(kFar, 10.3, 7.7), 20.0f, 20.0f);
        scene.Bake();
        before = scene.Bytes();
        scene.World.GetComponentForWrite<Components::WorldTransform>(scene.TiledTerrainEntities.front())->Position.X +=
            kMove;
        scene.Bake();
        after = scene.Bytes();
    }
    Scene fresh;
    fresh.AddTiledTerrain(moved, kSize, kSize, 1.0f);
    fresh.AddFlatten(PlacedAt(kFar, 10.3, 7.7), 20.0f, 20.0f);
    fresh.Bake();
    ASSERT_FALSE(before == fresh.Bytes()) << "the move changes no byte: the test cannot see a missed bake";
    EXPECT_TRUE(after == fresh.Bytes()) << "the terrain moved under one 32-bit step and did not bake";
}

// The GPU bake's rows and its tiles hold the same frame values in place and 300 km out; only their world sectors
// move, by the 292 sectors of the move. The push takes the far terrain's anchor.
TEST(TerrainModifierFarFromOrigin, TheGpuBakeRowsAt300KilometersHoldTheFrameValuesThatTheyHoldInPlace)
{
    constexpr int32 kFarSectors = static_cast<int32>(kFarMeters / Mathematics::kWorldSectorSize);
    const GpuBakeRows inPlace = RecordGpuBakeRows(kInPlace);
    const GpuBakeRows far = RecordGpuBakeRows(kFar);
    ASSERT_FALSE(inPlace.Rows.empty()) << "the bake took the CPU path: no GPU row (refusals: terrain "
                                       << inPlace.TerrainRefusal << ", modifiers " << inPlace.ModifierRefusal << ")";
    ASSERT_FALSE(inPlace.Tiles.empty());
    ASSERT_EQ(far.Rows.size(), inPlace.Rows.size());
    EXPECT_EQ(far.Rows.front().OwnSectorX, kFarSectors) << "the far row's own frame is not the sector of its entity";
    const GpuBakeRows farMovedBack = MovedBySectors(far, -kFarSectors);
    EXPECT_TRUE(SameBytes(inPlace.Rows, farMovedBack.Rows)) << "a GPU row holds a world value at 300 km";
    EXPECT_TRUE(SameBytes(inPlace.Tiles, farMovedBack.Tiles)) << "a GPU tile holds a world value at 300 km";
    EXPECT_EQ(inPlace.Anchor.X, 0.0);
    EXPECT_EQ(far.Anchor.X, kFarMeters);
    EXPECT_EQ(far.Anchor.Z, kFarMeters);
}

// A terrain centered 12 mm past 292 sectors and a flatten whose box overlaps its +X edge by 5 mm. In 32-bit world
// values the terrain's edge rounds past the box there; in place and in the terrain's frame the flatten is listed.
TEST(TerrainModifierFarFromOrigin, TheTerrainPanelListsAFlattenOverlappingTheEdgeBy5MillimetersAt300Kilometers)
{
    EXPECT_TRUE(PanelListsAnEdgeFlatten({0.012, 0.0, 0.0}));
    EXPECT_TRUE(PanelListsAnEdgeFlatten({kFarMeters + 0.012, 0.0, kFarMeters}))
        << "the panel's reach rounds the terrain's edge at 300 km";
}

// A gather that finds the stack unchanged copies nothing into the frame of a far terrain: the terrain keeps the stack
// of the gather before.
TEST(TerrainModifierFarFromOrigin, AGatherOfAnUnchangedStackCopiesNothingIntoAFarFrame)
{
    Scene scene;
    const TiledTerrainData& tiled = scene.AddTiledTerrain(kFar, 256.0f, 256.0f, 1.0f);
    const ECS::EntityHandle flatten = scene.AddFlatten(PlacedAt(kFar, 10.3, 7.7), 20.0f, 20.0f);
    scene.Bake();
    const ModifierStack* first = tiled.GatheredModifierStack.get();
    const uint64 firstGather = tiled.GatheredModifierKeys.StackGeneration;
    ASSERT_NE(first, nullptr);
    // A write of the same transform wakes the gather; the stack does not change.
    const Components::WorldTransform same = *scene.World.GetComponent<Components::WorldTransform>(flatten);
    *scene.World.GetComponentForWrite<Components::WorldTransform>(flatten) = same;
    scene.Bake();
    ASSERT_NE(tiled.GatheredModifierKeys.StackGeneration, firstGather) << "the second update did not gather";
    EXPECT_EQ(tiled.GatheredModifierStack.get(), first) << "the gather copied the unchanged stack into the far frame";
}

// Two far terrains 2,048 m wide with the anchors 292 and 294 sectors meet at x = 300,045.37 m, off every sector line.
// A noise effect and a rule that bands a noise cross the edge: the edge heights agree within the slope times the
// bound of the frames (0.49 mm) and the noise argument's bound in each frame (0.25 mm), and the rule leads with the
// same material on almost every edge sample.
TEST(TerrainModifierFarFromOrigin, TwoFarTerrainsMeetingOffASectorLineAgreeUnderTheNoiseEffectAndTheRuleNoise)
{
    Scene scene;
    const float64 edgeX = 293.0 * Mathematics::kWorldSectorSize + 13.37;
    const TiledTerrainData& west = scene.AddTiledTerrain({edgeX - 1024.0, 0.0, kFarMeters}, 2048.0f, 512.0f, 0.5f);
    const TiledTerrainData& east = scene.AddTiledTerrain({edgeX + 1024.0, 0.0, kFarMeters}, 2048.0f, 512.0f, 0.5f);

    const ECS::EntityHandle volume = scene.AddVolume(PlacedAt({edgeX, 0.0, kFarMeters}, 0.0, 0.0),
                                                     Components::TerrainVolumeShape::Rectangle, 0.0f, 300.0f, 300.0f);
    Components::TerrainNoiseEffect noise{};
    noise.Mode = Components::TerrainNoiseMode::Displace;
    noise.FeatureSize = 120.0f;
    noise.Amplitude = 12.0f;
    noise.Octaves = 3;
    scene.World.AddComponentImmediate(volume, noise);
    Components::TerrainSurfaceRulesEffect rules{};
    rules.RuleCount = 1;
    rules.Rules[0].MaterialSlot = 2;
    rules.Rules[0].Replace = true;
    rules.Rules[0].ConditionCount = 1;
    rules.Rules[0].Conditions[0].Kind = Components::TerrainRuleConditionKind::Noise;
    rules.Rules[0].Conditions[0].Min = 0.5f;
    rules.Rules[0].Conditions[0].Max = 1.0f;
    rules.Rules[0].Conditions[0].NoiseFrequency = 1.0f / 150.0f;
    rules.Rules[0].Conditions[0].NoiseSeed = 7u;
    scene.World.AddComponentImmediate(volume, rules);
    scene.Bake();
    ASSERT_NE(west.BakeFrame().Anchor().X, east.BakeFrame().Anchor().X) << "the two terrains share one frame";

    const EdgeColumn westEdge = EdgeOf(west, /*last*/ true);
    const EdgeColumn eastEdge = EdgeOf(east, /*last*/ false);
    ASSERT_EQ(westEdge.Heights.size(), eastEdge.Heights.size());
    ASSERT_FALSE(westEdge.Heights.empty());
    constexpr float32 kPositionBound = 0.49e-3f + 2.0f * 0.25e-3f;
    float32 relief = 0.0f;
    for (std::size_t i = 0; i < westEdge.Heights.size(); ++i)
    {
        const float32 slope = std::max(westEdge.Slopes[i], eastEdge.Slopes[i]);
        const float32 height = std::abs(westEdge.Heights[i]);
        const float32 heightSteps = 2.0f * (std::nextafter(height, INFINITY) - height);
        relief = std::max(relief, height);
        EXPECT_LE(std::abs(westEdge.Heights[i] - eastEdge.Heights[i]), slope * kPositionBound + heightSteps)
            << "row " << i;
    }
    EXPECT_GT(relief, 1.0f) << "the noise effect raised no relief at the edge";

    const std::vector<uint32> westLead = EdgeLeadingChannels(west, /*last*/ true);
    const std::vector<uint32> eastLead = EdgeLeadingChannels(east, /*last*/ false);
    ASSERT_EQ(westLead.size(), eastLead.size());
    std::size_t ruled = 0;
    std::size_t disagree = 0;
    for (std::size_t i = 0; i < westLead.size(); ++i)
    {
        ruled += westLead[i] == 2u ? 1u : 0u;
        disagree += westLead[i] != eastLead[i] ? 1u : 0u;
    }
    EXPECT_GT(ruled, westLead.size() / 10u) << "the rule's noise band leads on too few edge samples";
    EXPECT_LT(ruled, westLead.size() - westLead.size() / 10u) << "the rule's noise band leads on almost every sample";
    // Near the band's border a sample may lead with another material on each side: each terrain stops its border
    // box at its own edge.
    EXPECT_LE(disagree, westLead.size() / 20u) << "the two terrains read the rule noise at two places";
}

// A spline turned by 90 degrees about +X keeps its yaw. Near the origin the turned spline bakes: its bytes equal a
// scene made turned.
TEST(TerrainModifierFarFromOrigin, ASplineTurnedAboutXNearTheOriginBakesAgain)
{
    const TurnedSpline bake = BakeTurnedSpline(0.0, 0.3);
    ASSERT_FALSE(bake.Before == bake.Fresh) << "the turn changes no byte: the test cannot see a missed bake";
    EXPECT_TRUE(bake.Turned == bake.Fresh) << "the turned spline did not bake";
}

// A spline inside the near-origin band reaches a terrain whose anchor is 17 sectors on X. Turned by 90 degrees about
// +X, it keeps its yaw and the bits of its arc length; it bakes in the terrain's frame from a new copy: the bytes equal
// a scene made turned.
TEST(TerrainModifierFarFromOrigin, ASplineTurnedAboutXBakesAgainOnATerrainWithAnAnchor)
{
    const float64 terrainX = 17.0 * Mathematics::kWorldSectorSize;
    const float64 splineX = Mathematics::kNearOriginFrameMeters - 44.0;
    const TurnedSpline bake = BakeTurnedSpline(terrainX, splineX);
    ASSERT_FALSE(bake.Before == bake.Fresh) << "the turn changes no byte: the test cannot see a missed bake";
    EXPECT_TRUE(bake.Turned == bake.Fresh) << "the turned spline did not bake, or the far frame kept its old copy";
}
