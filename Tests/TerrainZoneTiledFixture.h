#pragma once

#include "AssetCore/GUID.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "ZoneChunkTableBuilder.h"

#include <vector>

// A tiled terrain of one resident 1025 x 1025 tile at one sample a metre, for the zone tests that bake through the
// tiled path: the page bake from a held snapshot and the sampler gate.
namespace TestZoneTiled
{
using namespace GameEngine;
using namespace GameEngine::TerrainECS;

inline constexpr float32 kTileWorld = 1024.0f;
inline constexpr float32 kHeightScale = 64.0f;

// The zone texel path this build reads: the chunk view. The sampler gate prints it as its arm.
inline constexpr const char* kZoneTexelPath = "view";

// A payload of `format` whose texels are `rows`, row-major (the .tzone layout).
inline TerrainZonePayload PayloadOfRows(ZonePayloadFormat format, uint32 width, uint32 height,
                                        const std::vector<uint8>& rows)
{
    ZoneChunkTableBuilder builder(format, width, height);
    builder.CopyRows(rows.data());
    TerrainZonePayload payload;
    payload.Install(builder.Finish());
    return payload;
}

struct ScopedService
{
    ScopedService()
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
    }
    ~ScopedService() { TerrainService::Shutdown(); }
};

struct OneTileTerrain
{
    ScopedService Scoped; // first: the world goes before the service
    TiledTerrainData* Tiled = nullptr;
    ECS::World World;
    ECS::EntityHandle Entity;

    OneTileTerrain()
    {
        TerrainService& svc = TerrainService::Get();
        TiledTerrainConfig config{};
        config.WorldSizeX = kTileWorld;
        config.WorldSizeZ = kTileWorld;
        config.HeightScale = kHeightScale;
        config.SamplesPerMeter = 1.0f;
        const TiledTerrainHandle handle = svc.CreateTiledTerrain(config);
        Tiled = svc.GetTiledTerrainData(handle);
        svc.LoadTile(handle, TileCoord{0, 0})->LodState = TileLodState::Full;
        EnableTerrainModifierLifecycleEvents(World);
        Entity = World.CreateEntity();
        Components::Terrain terrain{};
        terrain.SizeX = kTileWorld;
        terrain.SizeZ = kTileWorld;
        terrain.HeightScale = kHeightScale;
        terrain.TiledTerrainHandle = handle.Index;
        terrain.TiledTerrainGeneration = handle.Generation;
        World.AddComponentImmediate<Components::Terrain>(Entity, terrain);
        // The terrain's center: the modifier system writes the set's corner from it, so tile (0, 0) starts at the
        // world origin.
        Components::WorldTransform transform{};
        transform.Position.X = 0.5f * kTileWorld;
        transform.Position.Z = 0.5f * kTileWorld;
        World.AddComponentImmediate<Components::WorldTransform>(Entity, transform);
    }

    // Places `zone` (a sculpt, paint or color zone) with its center at (x, z).
    template <class Zone>
    ECS::EntityHandle AddZone(const Zone& zone, float32 x, float32 z)
    {
        const ECS::EntityHandle e = World.CreateEntity();
        World.AddComponentImmediate<Zone>(e, zone);
        Components::WorldTransform transform{};
        transform.Position.X = x;
        transform.Position.Z = z;
        World.AddComponentImmediate<Components::WorldTransform>(e, transform);
        return e;
    }

    TerrainTileData& Tile() const { return *Tiled->Tiles.at(TileCoord{0, 0}); }
};

} // namespace TestZoneTiled
