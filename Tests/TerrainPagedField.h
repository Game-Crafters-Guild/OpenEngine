#pragma once

// A paged height field for the resolve's oracles: a page cache driven a frame at a time, its page
// table and the cache texture's texels, filled from an analytic field. Shared by the CPU oracles
// (TerrainPageResidencyTests) and the device parity test (TerrainPageResolveGpuTests); the requests
// of a flat paged tile, its surface and a flat paged planet, shared by the height pages' tests, the
// classify's consume tests and the Scene View's far plane tests.

#include "TerrainECS/PagedHeightSampler.h"
#include "TerrainECS/PageLevelRule.h"
#include "TerrainECS/Planet/PlanetPageRequester.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainSurface/TerrainSurfacePageSource.h"
#include "TerrainECS/TerrainSurface/TerrainSurfacePages.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceStore.h"

#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/PageCache.h"
#include "PageStreaming/PageStore/PageStoreAccess.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace GameEngine::TerrainECS::Test
{

// The default field: 600 x 400 level-0 samples (four levels: 5 x 4, 3 x 2, 2 x 1 and 1 x 1 pages).
inline constexpr uint32 kFieldX = 600;
inline constexpr uint32 kFieldZ = 400;

// The height at level-0 sample position (x0, z0), rough enough that every level differs.
inline float32 FieldHeight(float32 x0, float32 z0)
{
    return 10.0f * std::sin(0.05f * x0) + 7.0f * std::cos(0.083f * z0) + 3.0f * std::sin(0.37f * (x0 + z0));
}

// The stored samples of a page: level L's lattice at its owned samples and apron, edge-clamped.
inline std::vector<float32> PageSamples(const PageStreaming::PageStoreLevel& shape, const PageStreaming::PageAddress& page)
{
    std::vector<float32> samples(PageStreaming::kPageSampleCount);
    for (uint32 r = 0; r < PageStreaming::kPageStrideSamples; ++r)
        for (uint32 c = 0; c < PageStreaming::kPageStrideSamples; ++c)
        {
            const int64 j = std::clamp<int64>(int64(page.X) * 128 + c - 1, 0, shape.SamplesX - 1);
            const int64 k = std::clamp<int64>(int64(page.Z) * 128 + r - 1, 0, shape.SamplesZ - 1);
            samples[r * PageStreaming::kPageStrideSamples + c] =
                FieldHeight(float32(j << page.Level), float32(k << page.Level));
        }
    return samples;
}

// One flat tile of `samples` samples, one meter apart, all its pages pinned in 64 slots: 257 samples
// make a pyramid of 3 x 3, 2 x 2 and 1 pages; 128 samples make one level-0 page.
inline PagedTerrainRequest FlatTileRequest(uint32 samples)
{
    PageStreaming::GeneratedHeightLattice lattice;
    lattice.Source = PageStreaming::GeneratedHeightSource::Flat;
    lattice.TileWorldSize = static_cast<float32>(samples - 1u);
    lattice.TileSamples = samples;
    lattice.TilesX = 1;
    lattice.TilesZ = 1;
    PagedTerrainRequest request;
    request.Terrain = 3;
    request.TerrainGeneration = 7;
    request.SourceIdentity = 11;
    request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    request.Shape.LatticeSizeX = static_cast<float32>(samples - 1u);
    request.Shape.LatticeSizeZ = static_cast<float32>(samples - 1u);
    request.Shape.SamplesX = samples;
    request.Shape.SamplesZ = samples;
    request.Shape.MaxHeight = 1.0f;
    return request;
}

// A surface source of `planes` (in PageFieldKind order) on a 257-sample lattice whose stores hold no page.
inline TerrainSurfacePageSource EmptySurfaceSource(std::span<const PageStreaming::PageFieldKind> planes)
{
    TerrainSurfacePageSource source;
    for (PageStreaming::PageFieldKind plane : planes)
    {
        PageStreaming::PageStoreHeader header;
        header.Format = SurfacePlaneFormat(plane);
        header.SamplesX = 257u;
        header.SamplesZ = 257u;
        source.Planes.push_back(std::make_shared<const PageStreaming::PageStoreAccess>(plane, header));
        const uint32 bit = static_cast<uint32>(plane) - static_cast<uint32>(PageStreaming::PageFieldKind::Splat);
        source.PlaneMask |= 1u << bit;
    }
    source.PinnedLevelsBaked = true;
    return source;
}

// The surface request of render terrain `terrain` over `source`, on a 257-sample lattice at one texel a sample.
inline SurfacePagedRequest SurfaceRequestOver(uint32 terrain, const TerrainSurfacePageSource& source)
{
    SurfacePagedRequest request;
    request.Terrain = terrain;
    request.Source = &source;
    request.Shape.LatticeSizeX = 256.0f;
    request.Shape.LatticeSizeZ = 256.0f;
    request.Shape.SamplesX = 257u;
    request.Shape.SamplesZ = 257u;
    request.Shape.MaxHeight = 1.0f;
    return request;
}

// Asks for the surface pages of render terrain `terrain` over `source`, seen from far above.
inline void RequestSurface(TerrainPages& pages, uint32 terrain, const TerrainSurfacePageSource& source)
{
    const PageRequestCamera camera{Mathematics::WorldPosition{0.0, 1.0e6, 0.0}, {}, 0.0f, false};
    pages.Surface().Request(SurfaceRequestOver(terrain, source), std::span(&camera, 1),
                            MakePageLevelView(kPageLevelReferenceRows, 1.0f, kSurfacePageTargetPixels));
}

// Asks for the GPU height pages of `height` and the surface pages of its render terrain over `surface`, from one
// camera over the tile, then runs Update `frame`: that Update publishes both GPU tables.
inline void RequestGpuPages(TerrainPages& pages, const PagedTerrainRequest& height, const TerrainSurfacePageSource& surface,
                            uint64 frame)
{
    const Mathematics::WorldPosition camera{128.0, 10.0, 128.0};
    pages.Request(height, std::span(&camera, 1), MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f));
    RequestSurface(pages, height.Terrain, surface);
    pages.Update(frame, 1.0f / 60.0f, false, 2);
}

// Planet 7: a flat planet of 2 km at 2 m (a dense six-face table), drawn by render terrain 3.
inline PlanetPagedRequest FlatPlanetRequest(bool gpuPages, float64 referenceRadius = 2000.0)
{
    PageStreaming::GeneratedPlanetLattice lattice;
    lattice.ReferenceRadius = referenceRadius;
    lattice.FaceSamples = PlanetFaceSamples(lattice.ReferenceRadius, 2.0f);
    lattice.HeightRow = [](std::span<const Mathematics::Vector3>, float32, std::span<float32> outHeights) {
        std::fill(outHeights.begin(), outHeights.end(), 0.0f);
    };
    lattice.HeightRange = [](const Mathematics::Vector3&, float32, float32) { return PageStreaming::PageHeightRange{}; };
    PlanetPagedRequest request;
    request.Planet = ECS::EntityHandle(7, 1);
    request.RenderTerrain = 3;
    request.GpuPages = gpuPages;
    request.SourceIdentity = 1;
    request.Name = "planet";
    request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    request.Shape.ReferenceRadius = lattice.ReferenceRadius;
    request.Shape.FaceSamples = lattice.FaceSamples;
    return request;
}

// A budget every test field's dense table fits: one tier.
inline constexpr PageTableBudget kDenseFieldTable{1ull << 40, 1u, 1u};

// The cache, its page table and its texels, driven a frame at a time: one stream's field.
struct PagedField
{
    static constexpr uint32 kStream = 0;

    using PageSamplesFunction =
        std::function<std::vector<float32>(const PageStreaming::PageStoreLevel&, const PageStreaming::PageAddress&)>;

    PageStreaming::PageCache Cache;
    PageTable Table;
    PageCacheGeometry Geometry;
    std::vector<float32> Texels;
    /// The stored samples of each page the cache uploads: the analytic field by default.
    PageSamplesFunction Samples = PageSamples;
    uint64 Frame = 0;
    uint32 LastTableWrites = 0;

    explicit PagedField(uint32 slots, float32 fadeSeconds = 0.4f, uint32 samplesX = kFieldX, uint32 samplesZ = kFieldZ,
                        const PageTableBudget& budget = kDenseFieldTable)
    {
        Cache.Configure(slots, 2, fadeSeconds);
        Table.Reset(samplesX, samplesZ, 1u, slots, budget);
        Geometry = MakePageCacheGeometry(slots);
        Texels.assign(std::size_t(Geometry.CacheDim) * Geometry.CacheDim, 0.0f);
    }

    uint32 TopLevel() const { return uint32(Table.Levels().size()) - 1u; }

    void Step(const std::vector<PageStreaming::PageAddress>& wanted, float32 deltaSeconds = 1.0f / 60.0f, uint32 cap = 64)
    {
        std::vector<PageStreaming::PageWant> wants;
        for (const PageStreaming::PageAddress& page : wanted)
            wants.push_back({page, 0.0f, false, kStream, page.Level >= TopLevel()});
        Cache.Update(++Frame, deltaSeconds, wants, cap);
        for (const PageStreaming::PageUploadRequest& upload : Cache.Uploads())
        {
            const PageStreaming::PageAddress& address = upload.Page.Address;
            const std::vector<float32> samples = Samples(Table.Levels()[address.Level], address);
            for (uint32 r = 0; r < PageStreaming::kPageStrideSamples; ++r)
                for (uint32 c = 0; c < PageStreaming::kPageStrideSamples; ++c)
                    Texels[std::size_t(Geometry.TexelZ(upload.Slot, r)) * Geometry.CacheDim +
                           Geometry.TexelX(upload.Slot, c)] = samples[r * PageStreaming::kPageStrideSamples + c];
        }
        LastTableWrites = UpdatePageTable(Cache, kStream, Table);
    }

    std::vector<PageStreaming::PageAddress> AllPages() const
    {
        std::vector<PageStreaming::PageAddress> pages;
        for (uint32 level = 0; level < Table.Levels().size(); ++level)
            for (uint32 z = 0; z < Table.Levels()[level].PagesZ; ++z)
                for (uint32 x = 0; x < Table.Levels()[level].PagesX; ++x)
                    pages.push_back(PageStreaming::PageAddress{0, uint8(level), x, z});
        return pages;
    }

    /// Page `address` of the field's stream, as its cache holds it.
    static PageStreaming::CachedPage Page(const PageStreaming::PageAddress& address) { return {kStream, address}; }

    PagedHeightSampler Sampler() const { return PagedHeightSampler{&Table, Geometry, Texels.data()}; }
};

} // namespace GameEngine::TerrainECS::Test
