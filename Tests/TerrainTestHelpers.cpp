#include "TerrainTestHelpers.h"

#include "AssetCore/GUID.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Mathematics/Vector3.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "Terrain/Heightfield.h"
#include "TerrainECS/StreamingConfig.h"
#include "TerrainECS/TerrainRuleNoise.h"
#include "TerrainECS/TerrainService.h"

#include <initializer_list>

namespace GameEngine::TerrainTests
{

namespace
{
const GUID& NoiseBaseHeightmapGuid()
{
    static const GUID guid = GUID::Generate();
    return guid;
}
} // namespace

float32 WorldRuleNoise(float32 worldX, float32 worldZ, float32 frequency, uint32 seed)
{
    return TerrainECS::SurfaceRuleNoiseSample(Noise::NoiseAnchorCells2D{}, {worldX, worldZ}, frequency, seed);
}

void SeedNoiseBaseHeightmap(TerrainECS::TerrainService& service, Terrain::HeightfieldData& heightfield)
{
    heightfield.FillRegionWithNoise(4.0f, 1.0f, 0, 0, static_cast<int32>(heightfield.GetWidth()) - 1,
                                    static_cast<int32>(heightfield.GetHeight()) - 1, 5, 42);
    service.SeedDecodedHeightmapForTests(NoiseBaseHeightmapGuid(), heightfield);
}

void UseNoiseBaseHeightmap(Components::Terrain& terrain)
{
    terrain.BaseSource = Components::TerrainBaseSource::HeightmapAsset;
    terrain.TerrainAssetGuid.Set(NoiseBaseHeightmapGuid());
}

TerrainECS::StreamingConfig StreamingConfigBoundByTilesOnly()
{
    TerrainECS::StreamingConfig config;
    config.IntegrationBudgetMs = 1.0e6f;
    config.IntegrationBudgetMsTeleport = 1.0e6f;
    return config;
}

void PlaceTiledTerrainCorner(TerrainECS::TiledTerrainData& tiled, float64 cornerX, float64 cornerZ)
{
    Components::Terrain terrain;
    terrain.SizeX = tiled.Config.WorldSizeX;
    terrain.SizeZ = tiled.Config.WorldSizeZ;
    Components::WorldTransform transform{};
    transform.Position.X = cornerX + 0.5 * static_cast<float64>(terrain.SizeX);
    transform.Position.Z = cornerZ + 0.5 * static_cast<float64>(terrain.SizeZ);
    tiled.SetCorner(terrain, transform);
}

TerrainECS::TiledTerrainBase GeneratedNoiseBase()
{
    TerrainECS::TiledTerrainBase base;
    base.Noise = Terrain::TerrainNoiseStack{};
    return base;
}

Components::WorldTransform TransformOfATerrainWithItsCornerAt(TerrainECS::TiledTerrainHandle handle,
                                                              const Components::Terrain& terrain)
{
    const TerrainECS::TiledTerrainData& tiled = *TerrainECS::TerrainService::Get().GetTiledTerrainData(handle);
    Components::WorldTransform transform{};
    transform.Position.X = tiled.Corner().Float32X() + 0.5f * terrain.SizeX;
    transform.Position.Z = tiled.Corner().Float32Z() + 0.5f * terrain.SizeZ;
    return transform;
}

float32 PlanetLayerHeight(const TerrainECS::TerrainService& service, ECS::EntityHandle planet,
                          const Mathematics::Vector3& direction)
{
    const TerrainECS::TerrainService::PlanetPageOverlay* overlay = service.FindPlanetPageOverlay(planet);
    float32 height = 0.0f;
    for (const PageStreaming::HeightPageLayer* layer :
         {overlay ? overlay->Modifiers.get() : nullptr, overlay ? overlay->Layer.get() : nullptr})
    {
        if (!layer)
            continue;
        const PageStreaming::PageFacePoint point =
            PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(direction), layer->Levels()[0].SamplesX);
        height += layer->SampleLevel0(point.Face, point.X, point.Z);
    }
    return height;
}

void BeginProfiledFrame()
{
    Profiling::CpuProfiler& profiler = Profiling::CpuProfiler::Get();
    profiler.SetEnabled(true);
    profiler.BeginFrame();
}

ProfiledFrame EndProfiledFrame()
{
    Profiling::CpuProfiler& profiler = Profiling::CpuProfiler::Get();
    profiler.BeginFrame();
    ProfiledFrame frame;
    profiler.CopyFrameSamples(frame);
    profiler.SetEnabled(false);
    return frame;
}

const Profiling::CpuProfiler::Sample* FindScope(const ProfiledFrame& frame, std::string_view name)
{
    for (const auto& [scope, sample] : frame)
        if (scope == name)
            return &sample;
    return nullptr;
}

} // namespace GameEngine::TerrainTests
