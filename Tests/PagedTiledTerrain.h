#pragma once

// A tiled noise terrain whose height pages stream as a test requests them: the generated provider
// over its tile lattice, the state of a tiled terrain the extraction pages. Shared by the test trees
// of the engine, its modules and the editor.

#include "TerrainECS/PageLevelRule.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <span>
#include <thread>

namespace GameEngine::TerrainECS::Test
{

// The terrain's tiled data, its component (not yet on an entity) and the request that pages it.
struct PagedTiledTerrain
{
    TiledTerrainHandle Tiled;
    Components::Terrain Component;
    PagedTerrainRequest Request;
};

// A worldSizeX x worldSizeZ meter terrain at 1 m, on tiles of the shorter side, its pages from the
// tile noise fill (level 0 equals what its tiles hold), heights of +/- 2 x heightScale at most.
inline PagedTiledTerrain CreatePagedTiledTerrain(TerrainService& service, float32 worldSizeX, float32 worldSizeZ,
                                                 float32 heightScale)
{
    PagedTiledTerrain paged;
    TiledTerrainConfig config{};
    config.WorldSizeX = worldSizeX;
    config.WorldSizeZ = worldSizeZ;
    config.HeightScale = heightScale;
    config.SamplesPerMeter = 1.0f;
    config.Base.Noise = Terrain::TerrainNoiseStack{};
    paged.Tiled = service.CreateTiledTerrain(config);
    TiledTerrainData* tiled = service.GetTiledTerrainData(paged.Tiled);

    Terrain::TerrainConfig renderConfig{};
    renderConfig.HeightmapWidth = 3;
    renderConfig.HeightmapHeight = 3;
    renderConfig.WorldSizeX = config.WorldSizeX;
    renderConfig.WorldSizeZ = config.WorldSizeZ;
    const TerrainHandle render = service.CreateTerrain(renderConfig);
    tiled->GlobalGpuHandleIndex = render.Index;
    tiled->GlobalGpuHandleGeneration = render.Generation;

    PageStreaming::GeneratedHeightLattice lattice;
    lattice.Source = PageStreaming::GeneratedHeightSource::Noise;
    lattice.TerrainOriginX = tiled->Corner().Float32X();
    lattice.TerrainOriginZ = tiled->Corner().Float32Z();
    lattice.TileWorldSize = tiled->Config.TileWorldSize;
    lattice.TileSamples = tiled->Config.TileConfig.HeightmapWidth;
    lattice.TilesX = tiled->Config.TilesPerAxisX;
    lattice.TilesZ = tiled->Config.TilesPerAxisZ;
    lattice.Noise = *tiled->Config.Base.Noise;
    PagedTerrainRequest& request = paged.Request;
    request.Terrain = render.Index;
    request.TerrainGeneration = render.Generation;
    request.SourceIdentity = 1;
    request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    request.Shape.Corner = tiled->Corner();
    request.Shape.LatticeSizeX = static_cast<float32>(std::lround(worldSizeX));
    request.Shape.LatticeSizeZ = static_cast<float32>(std::lround(worldSizeZ));
    request.Shape.SamplesX = static_cast<uint32>(std::lround(worldSizeX)) + 1u;
    request.Shape.SamplesZ = static_cast<uint32>(std::lround(worldSizeZ)) + 1u;
    request.Shape.MinHeight = -2.0f * heightScale;
    request.Shape.MaxHeight = 2.0f * heightScale;
    request.OriginY = 0.0f;
    request.HeightScale = heightScale;

    Components::Terrain& terrain = paged.Component;
    terrain.SizeX = config.WorldSizeX;
    terrain.SizeZ = config.WorldSizeZ;
    terrain.HeightScale = heightScale;
    terrain.Domain = Components::TerrainDomain::Planar;
    terrain.TiledTerrainHandle = paged.Tiled.Index;
    terrain.TiledTerrainGeneration = paged.Tiled.Generation;
    return paged;
}

// Frame `frame` of the terrain's height pages with one camera at `camera`: it starts the loads that the cameras and the
// readers asked for, and lands those that are done.
inline void StreamOneFrame(TerrainService& service, const PagedTiledTerrain& paged, const Mathematics::Vector3& camera,
                           uint64 frame)
{
    const Mathematics::WorldPosition eye = Mathematics::WorldPosition::FromVector3(camera);
    service.GetTerrainPages().Request(paged.Request, {&eye, 1},
                                      MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f));
    service.GetTerrainPages().Update(frame, 1.0f / 60.0f, false, 2);
}

// Frames of the terrain's height pages with one camera at `camera`, until the level-0 page under the
// camera is on the CPU (it may land on a job a few frames later). False when it never does.
inline bool StreamPagesUntilTheCameraPageLands(TerrainService& service, const PagedTiledTerrain& paged,
                                               const Mathematics::Vector3& camera)
{
    constexpr uint64 kFramesToSettle = 2000;
    const Mathematics::WorldPosition eye = Mathematics::WorldPosition::FromVector3(camera);
    service.GetTerrainPages().Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < kFramesToSettle; ++frame)
    {
        StreamOneFrame(service, paged, camera, frame);
        SurfaceHeightSample sample;
        if (service.SurfaceQuery(paged.Component, Components::WorldTransform{})
                .SampleHeight(eye, SurfaceHeightPolicy::RequireFinest, sample))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

// True when the terrain's CPU window has pages and the level-0 heights of each are on the CPU, sampled
// at the page's center with the terrain at the origin.
inline bool CpuWindowIsFinest(TerrainService& service, const PagedTiledTerrain& paged)
{
    constexpr float32 kPageMeters = static_cast<float32>(PageStreaming::kPageOwnedSamples);
    const SurfaceHeightQuery query = service.SurfaceQuery(paged.Component, Components::WorldTransform{});
    const std::span<const PageStreaming::PageAddress> window = service.FinestWindowPages(paged.Component);
    if (window.empty())
        return false;
    for (const PageStreaming::PageAddress& page : window)
    {
        const Mathematics::Vector3 center(
            paged.Request.Shape.Corner.Float32X() + (static_cast<float32>(page.X) + 0.5f) * kPageMeters, 0.0f,
            paged.Request.Shape.Corner.Float32Z() + (static_cast<float32>(page.Z) + 0.5f) * kPageMeters);
        SurfaceHeightSample sample;
        if (!query.SampleHeight(Mathematics::WorldPosition::FromVector3(center), SurfaceHeightPolicy::RequireFinest,
                                sample))
            return false;
    }
    return true;
}

// Frames of the terrain's height pages with one camera at `camera`, until every page of the CPU window
// is on the CPU at level 0. The window pages land on jobs: a frame yields to them and does not sleep.
// Fails after kFramesToLand frames.
inline ::testing::AssertionResult StreamPagesUntilTheWindowLands(TerrainService& service,
                                                                 const PagedTiledTerrain& paged,
                                                                 const Mathematics::Vector3& camera)
{
    constexpr uint64 kFramesToLand = 200000;
    service.GetTerrainPages().Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < kFramesToLand; ++frame)
    {
        StreamOneFrame(service, paged, camera, frame);
        if (CpuWindowIsFinest(service, paged))
            return ::testing::AssertionSuccess();
        std::this_thread::yield();
    }
    return ::testing::AssertionFailure() << "the CPU window (" << service.FinestWindowPages(paged.Component).size()
                                         << " pages) is not all on the CPU at level 0 after " << kFramesToLand
                                         << " frames";
}

// Level-0 pages from this terrain-local X on have no heights: the store gives no finest page there.
inline constexpr float kNoFinestPageFromX = 1300.0f;

// A flat height function (GeneratedHeightLattice::FunctionRow) whose level 0 has no heights from
// kNoFinestPageFromX on; level 0 is the only level evaluated with a zero minimum wavelength.
inline bool FlatHeightsWithNoFinestPageInTheEast(float, std::span<const float> localX, float minResolvedWavelength,
                                                 std::span<float> outNormalized)
{
    if (minResolvedWavelength == 0.0f && localX.front() >= kNoFinestPageFromX)
        return false;
    std::fill(outNormalized.begin(), outNormalized.end(), 0.0f);
    return true;
}

} // namespace GameEngine::TerrainECS::Test
