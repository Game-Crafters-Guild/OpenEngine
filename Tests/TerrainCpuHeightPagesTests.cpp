// The CPU height pages of a paged terrain (design page-streaming D3, as page-streaming-planets 3.11
// item 1 amends it) and the query the CPU readers sample them through (SurfaceHeightQuery): the
// windows keep the finest level, outside every window the answer is coarse and never unsampled, a
// RequireFinest caller treats a coarse answer as unsampled, the synchronous fetch holds its deadline,
// the CPU reads the bytes the GPU uploads, overlay included, and the pages the GPU fetched; a dynamic
// body far from every camera keeps its finest pages; a fetch of a restarted stream never lands in it,
// and a failed fetch leaves a coarser page answering until a retry lands; a skyline kept across
// frames (TerrainSkyline) samples again only where its eye, the sun or the pages moved, and the
// extraction marches it along the sun's azimuth. On a planet the query reads the drawn pages and
// layers by direction (its spherical arm), and a pick lands on them.

#include "TerrainECS/SurfaceHeightQuery.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "Scene/TerrainPicking.h"
#include "TerrainECS/PlanarHeightfieldEditCursor.h"
#include "TerrainECS/Planet/PlanetChart.h"
#include "TerrainECS/Planet/PlanetPageRequester.h"
#include "TerrainSkyline.h"
#include "Ground/GroundPoints.h"
#include "Components/Terrain/GroundStreamingSource.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/Systems/TerrainExtractionSystem.h"

#include "PageStreaming/GeneratedHeightPageProvider.h"
#include "PageStreaming/Height/HeightPageLayer.h"
#include "PageStreaming/Height/HeightStoreCache.h"
#include "PageStreaming/PageResidency.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "PageStreaming/PageStore/PageStoreReader.h"
#include "CBTTerrain/CBTPlanetShading.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/SunGlareRenderFeature.h"
#include "Mathematics/CubeFaces.h"
#include "Mathematics/Rect.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "Terrain/TerrainTypes.h"
#include "EngineLogCapture.h"
#include "PagedTiledTerrain.h"
#include "TestTempDir.h"
#include "Types/FlatMap.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <numbers>
#include <span>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::TerrainECS;
using PageStreaming::PageAddress;

namespace
{

// 4 x 4 noise tiles of 257 samples at 1 m: 1,025 x 1,025 samples, a pyramid of 9 x 9, 5 x 5, 3 x 3,
// 2 x 2 and 1 pages (the last level-0 page owns the last sample column and row alone).
PageStreaming::GeneratedHeightLattice NoiseLattice()
{
    PageStreaming::GeneratedHeightLattice lattice;
    lattice.Source = PageStreaming::GeneratedHeightSource::Noise;
    lattice.TileWorldSize = 256.0f;
    lattice.TileSamples = 257;
    lattice.TilesX = 4;
    lattice.TilesZ = 4;
    lattice.Noise = Terrain::TerrainNoiseStack{0.01f, 4u, 0.5f, 7u};
    return lattice;
}

constexpr uint32 kSamples = 1025;

PageRequestTerrain NoiseShape()
{
    PageRequestTerrain shape;
    shape.LatticeSizeX = static_cast<float32>(kSamples - 1u);
    shape.LatticeSizeZ = static_cast<float32>(kSamples - 1u);
    shape.SamplesX = kSamples;
    shape.SamplesZ = kSamples;
    shape.MinHeight = -2.0f;
    shape.MaxHeight = 2.0f;
    return shape;
}

PageStreaming::PageSource NoiseSource()
{
    PageStreaming::PageSource source;
    source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(NoiseLattice());
    return source;
}

// The 2 x 2 level-0 pages around world point (x, z), the page under it first.
std::vector<PageAddress> WindowAround(float32 x, float32 z)
{
    const uint32 px = static_cast<uint32>(x) / PageStreaming::kPageOwnedSamples;
    const uint32 pz = static_cast<uint32>(z) / PageStreaming::kPageOwnedSamples;
    return {PageAddress{0, 0, px, pz}, PageAddress{0, 0, px + 1u, pz}, PageAddress{0, 0, px, pz + 1u},
            PageAddress{0, 0, px + 1u, pz + 1u}};
}

constexpr uint32 kStream = 1;
// Level 2 and every coarser level are pinned.
constexpr uint32 kFirstPinned = 2;
// A CPU budget whose quarter (4 MiB: 62 pages) does not hold the 81 level-0 pages of the noise
// terrain, so its CPU windows stay point windows and a page can be outside every window.
constexpr uint64 kPointWindowCpuBytes = 16ull << 20;

constexpr uint32 kField = 0;

// A residency's budget: `bytes` of decoded pages, `syncPages` synchronous CPU window fetches a
// frame, `loadsInFlight` loads outstanding (the CPU's share is a quarter).
PageStreaming::PageResidencyBudget CpuBudget(uint64 bytes, uint32 syncPages, uint32 loadsInFlight = 64)
{
    PageStreaming::PageResidencyBudget budget;
    budget.CpuBytes = bytes;
    budget.CpuSyncFetchPages = syncPages;
    budget.LoadsInFlight = loadsInFlight;
    return budget;
}

// The CPU half of stream kStream of a residency with no GPU wants: its CPU windows, its pinned
// levels, and the query over them.
class CpuPages
{
public:
    explicit CpuPages(const PageStreaming::PageResidencyBudget& budget,
                      PageStreaming::PageFetchClock clock = &std::chrono::steady_clock::now)
        : Residency(nullptr, budget, std::move(clock))
    {
        Residency.ConfigureField(kField, 64, 2, 0.0f);
    }

    void Configure(PageStreaming::PageSource source, std::vector<PageStreaming::PageStoreLevel> levels,
                   uint32 firstPinned)
    {
        Residency.Configure(kStream, kField, std::move(source));
        Levels = std::move(levels);
        FirstPinned = firstPinned;
        Residency.RequestCpu(kStream, FirstPinned, {});
    }

    void Want(std::span<const PageAddress> window) { Residency.RequestCpu(kStream, FirstPinned, window); }
    void Update(uint64 frame) { Residency.Update(frame, 1.0f / 60.0f, false); }
    SurfaceHeightQuery Query(const PageRequestTerrain& shape) const
    {
        return SurfaceHeightQuery(Residency.CpuPages(kStream), Levels, shape, 0.0f, 1.0f, nullptr, SurfaceHeightEdits{});
    }

    PageStreaming::PageResidencyManager Residency;
    std::vector<PageStreaming::PageStoreLevel> Levels;
    uint32 FirstPinned = 0;
};

struct CacheAndQuery
{
    explicit CacheAndQuery(const PageStreaming::PageResidencyBudget& budget,
                           PageStreaming::PageFetchClock clock = &std::chrono::steady_clock::now)
        : Cache(budget, std::move(clock))
    {
        Cache.Configure(NoiseSource(), PageStreaming::BuildPageStoreLevels(kSamples, kSamples), kFirstPinned);
        Query = Cache.Query(NoiseShape());
    }

    CpuPages Cache;
    SurfaceHeightQuery Query;
};

const PageStreaming::PageResidencyBudget kRoomyBudget = CpuBudget(64ull << 20, 4u);

// How many of `windows` answer at their center at level 0 (a RequireFinest answer).
uint32 CountFinestPages(const SurfaceHeightQuery& query, const std::vector<PageAddress>& windows)
{
    uint32 finest = 0;
    for (const PageAddress& page : windows)
    {
        const float32 x = (static_cast<float32>(page.X) + 0.5f) * PageStreaming::kPageOwnedSamples;
        const float32 z = (static_cast<float32>(page.Z) + 0.5f) * PageStreaming::kPageOwnedSamples;
        SurfaceHeightSample sample;
        finest += query.SampleHeight({x, 0.0f, z}, SurfaceHeightPolicy::RequireFinest, sample) ? 1u : 0u;
    }
    return finest;
}

// The query of `cpu`'s stream over NoiseShape whose heights stand at page source `source` and overlay
// version `version`, which changed level-0 samples 10..30 x 20..40 from version `since`.
SurfaceHeightQuery EditedQuery(const CpuPages& cpu, uint64 source, uint64 version, uint64 since)
{
    const SurfaceHeightEdits edits{source, version, PageStreaming::PageSampleRect{10, 20, 30, 40}, since};
    return SurfaceHeightQuery(cpu.Residency.CpuPages(kStream), cpu.Levels, NoiseShape(), 0.0f, 1.0f, nullptr, edits);
}

// Every page of `levels`: the state stream kStream's CPU page directory gives it against the
// residency's own samples of it, and Missing for every other page: the noise source has no absent page.
void ExpectDirectoryMatchesResidency(const CpuPages& cpu, std::span<const PageStreaming::PageStoreLevel> levels,
                                     const char* when)
{
    const PageStreaming::CpuPageDirectory directory = cpu.Residency.CpuPages(kStream);
    ASSERT_FALSE(directory.Empty()) << when;
    for (uint32 level = 0; level < levels.size(); ++level)
        for (uint32 z = 0; z < levels[level].PagesZ; ++z)
            for (uint32 x = 0; x < levels[level].PagesX; ++x)
            {
                const PageAddress address{0, static_cast<uint8>(level), x, z};
                const PageStreaming::CpuPageEntry entry = directory.Page(address);
                const std::vector<uint8>* held = cpu.Residency.Bytes(kStream, address);
                ASSERT_EQ(PageStreaming::State(entry),
                          held ? PageStreaming::CpuPageState::Resident : PageStreaming::CpuPageState::Missing)
                    << when << ": level " << level << " page " << x << ", " << z;
                if (held)
                {
                    EXPECT_EQ(PageStreaming::Bytes(entry), held->data()) << when;
                }
            }
}

} // namespace

TEST(CpuHeightPages, AWindowKeepsTheFinestLevelWhileThePagesItLeftAreDroppedOverTheBudget)
{
    // A budget of one page: only the pinned pages and the window's are kept past it.
    CacheAndQuery cpu(CpuBudget(static_cast<uint64>(PageStreaming::kPageSampleCount) * sizeof(float32), 4u));
    const std::vector<PageAddress> first = WindowAround(200.0f, 200.0f);
    uint64 frame = 1;
    for (; frame < 4; ++frame)
    {
        cpu.Cache.Want(first);
        cpu.Cache.Update(frame);
    }
    SurfaceHeightSample sample;
    ASSERT_TRUE(cpu.Query.SampleHeight({200.0f, 0.0f, 200.0f}, SurfaceHeightPolicy::RequireFinest, sample));
    EXPECT_EQ(sample.Level, 0u);
    EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Finest);

    const std::vector<PageAddress> second = WindowAround(700.0f, 700.0f);
    for (; frame < 8; ++frame)
    {
        cpu.Cache.Want(second);
        cpu.Cache.Update(frame);
        ASSERT_TRUE(cpu.Query.SampleHeight({700.0f, 0.0f, 700.0f}, SurfaceHeightPolicy::AcceptCoarse, sample));
        EXPECT_EQ(sample.Level, 0u) << "the moved window's pages are fetched within the frame";
    }
    ASSERT_TRUE(cpu.Query.SampleHeight({200.0f, 0.0f, 200.0f}, SurfaceHeightPolicy::AcceptCoarse, sample));
    EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Coarse) << "the left window's pages are dropped over the budget";
    EXPECT_EQ(sample.Level, kFirstPinned);
}

TEST(CpuHeightPages, TheCpuPageDirectoryHoldsEveryPageTheResidencyHoldsAfterLandingsAndTrims)
{
    // A budget of one page, so the second window's landings trim the first window's pages.
    CacheAndQuery cpu(CpuBudget(static_cast<uint64>(PageStreaming::kPageSampleCount) * sizeof(float32), 4u));
    const std::vector<PageStreaming::PageStoreLevel> levels = PageStreaming::BuildPageStoreLevels(kSamples, kSamples);
    const PageAddress firstPage = WindowAround(200.0f, 200.0f).front();
    uint64 frame = 1;
    for (; frame < 4; ++frame)
    {
        cpu.Cache.Want(WindowAround(200.0f, 200.0f));
        cpu.Cache.Update(frame);
    }
    ExpectDirectoryMatchesResidency(cpu.Cache, levels, "after the first window landed");
    ASSERT_NE(cpu.Cache.Residency.Bytes(kStream, firstPage), nullptr);
    for (; frame < 8; ++frame)
    {
        cpu.Cache.Want(WindowAround(700.0f, 700.0f));
        cpu.Cache.Update(frame);
    }
    ExpectDirectoryMatchesResidency(cpu.Cache, levels, "after the trim");
    ASSERT_EQ(cpu.Cache.Residency.Bytes(kStream, firstPage), nullptr) << "the trim did not drop the first window";
}

TEST(CpuHeightPages, OutsideEveryWindowTheAnswerIsCoarseAndNeverUnsampledInsideTheFootprint)
{
    CacheAndQuery cpu(kRoomyBudget);
    cpu.Cache.Want(WindowAround(200.0f, 200.0f));
    cpu.Cache.Update(1);

    // The first Update holds the top page: every point of the footprint answers.
    uint32 coarse = 0;
    for (float32 z = 0.0f; z <= 1024.0f; z += 16.0f)
        for (float32 x = 0.0f; x <= 1024.0f; x += 16.0f)
        {
            SurfaceHeightSample sample;
            ASSERT_TRUE(cpu.Query.SampleHeight({x, 0.0f, z}, SurfaceHeightPolicy::AcceptCoarse, sample))
                << "unsampled at (" << x << ", " << z << ")";
            coarse += sample.Detail == SurfaceHeightDetail::Coarse ? 1u : 0u;
        }
    EXPECT_GT(coarse, 0u);
    SurfaceHeightSample far;
    ASSERT_TRUE(cpu.Query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::AcceptCoarse, far));
    EXPECT_EQ(far.Detail, SurfaceHeightDetail::Coarse);
    EXPECT_EQ(far.Level, 4u) << "the top page, before the rest of the pinned levels land";

    cpu.Cache.Update(2);
    ASSERT_TRUE(cpu.Query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::AcceptCoarse, far));
    EXPECT_EQ(far.Detail, SurfaceHeightDetail::Coarse);
    EXPECT_EQ(far.Level, kFirstPinned) << "the pinned level-2 pages land at the next Update";

    SurfaceHeightSample outside;
    EXPECT_FALSE(cpu.Query.SampleHeight({1100.0f, 0.0f, 500.0f}, SurfaceHeightPolicy::AcceptCoarse, outside))
        << "outside the footprint there is no ground";
}

TEST(CpuHeightPages, ARequireFinestCallerTreatsACoarseAnswerAsUnsampled)
{
    CacheAndQuery cpu(kRoomyBudget);
    cpu.Cache.Want(WindowAround(200.0f, 200.0f));
    cpu.Cache.Update(1);
    cpu.Cache.Update(2);

    SurfaceHeightSample sample{123.0f, 9u, SurfaceHeightDetail::Finest};
    EXPECT_FALSE(cpu.Query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::RequireFinest, sample));
    EXPECT_EQ(sample.Height, 123.0f) << "an unsampled answer writes nothing";
    EXPECT_TRUE(cpu.Query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::AcceptCoarse, sample));
    EXPECT_TRUE(cpu.Query.SampleHeight({200.0f, 0.0f, 200.0f}, SurfaceHeightPolicy::RequireFinest, sample));
    EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Finest);
}

TEST(CpuHeightPages, TheSynchronousFetchStopsAtTheDeadlineAndTheRestLandAtTheNextUpdate)
{
    // Every clock read is 200 us after the last: the read at 200 us starts a fetch; at 400 us the
    // second would end at 600 us (the first cost 200 us), past the 500 us deadline.
    auto now = std::make_shared<std::chrono::steady_clock::time_point>();
    const PageStreaming::PageFetchClock clock = [now]() {
        *now += std::chrono::microseconds(200);
        return *now;
    };
    CacheAndQuery cpu(CpuBudget(64ull << 20, 8u), clock);
    std::vector<PageAddress> windows = WindowAround(200.0f, 200.0f);
    const std::vector<PageAddress> other = WindowAround(700.0f, 700.0f);
    windows.insert(windows.end(), other.begin(), other.end());
    cpu.Cache.Want(windows);
    cpu.Cache.Update(1);

    EXPECT_EQ(CountFinestPages(cpu.Query, windows), 1u) << "one window page fits before the deadline";

    cpu.Cache.Want(windows);
    cpu.Cache.Update(2);
    EXPECT_EQ(CountFinestPages(cpu.Query, windows), 8u) << "the rest were fetched on jobs and land at the next Update";
}

TEST(CpuHeightPages, AFetchThatCostsMoreThanTheDeadlineLeftStartsNoOtherInTheFrame)
{
    // The Update starts at 0; the first fetch starts at 10 us and costs 360 us (a generated page).
    // At 370 us a second fetch of the same cost would end at 730 us, past the 500 us deadline.
    auto reads = std::make_shared<uint32>(0u);
    const auto origin = std::chrono::steady_clock::now();
    const PageStreaming::PageFetchClock clock = [reads, origin]() {
        const uint32 read = (*reads)++;
        return origin + std::chrono::microseconds(read == 0u ? 0 : 10 + 360 * (read - 1u));
    };
    CacheAndQuery cpu(CpuBudget(64ull << 20, 4u), clock);
    const std::vector<PageAddress> windows = WindowAround(200.0f, 200.0f);
    cpu.Cache.Want(windows);
    cpu.Cache.Update(1);
    EXPECT_EQ(CountFinestPages(cpu.Query, windows), 1u) << "the second fetch would end past the deadline";
}

TEST(CpuHeightPages, TheSynchronousFetchStopsAtThePageCapWhenTheClockAllows)
{
    const auto still = std::chrono::steady_clock::now();
    CacheAndQuery cpu(CpuBudget(64ull << 20, 3u), [still]() { return still; });
    const std::vector<PageAddress> windows = WindowAround(200.0f, 200.0f);
    cpu.Cache.Want(windows);
    cpu.Cache.Update(1);
    EXPECT_EQ(CountFinestPages(cpu.Query, windows), 3u);
}

namespace
{

constexpr uint32 kTerrain = 5;
constexpr uint32 kGeneration = 2;

// The noise terrain paged whole (120 pages, within a quarter of 512 slots: every level pinned), with
// the overlay `overlay` at version `version`.
PagedTerrainRequest PinnedNoiseRequest(const PageStreaming::PageSource& source,
                                       std::shared_ptr<const PageStreaming::HeightPageLayer> overlay, uint64 version)
{
    PagedTerrainRequest request;
    request.Terrain = kTerrain;
    request.TerrainGeneration = kGeneration;
    request.SourceIdentity = 41;
    request.Source = source;
    request.Shape = NoiseShape();
    request.OriginY = 0.0f;
    request.HeightScale = 1.0f;
    request.Overlay = std::move(overlay);
    request.OverlayVersion = version;
    return request;
}

std::shared_ptr<const PageStreaming::HeightPageLayer> RaisedOverlay(const PageStreaming::PageSampleRect& rect,
                                                                    float32 delta)
{
    auto layer = std::make_shared<PageStreaming::HeightPageLayer>(1u, PageStreaming::BuildPageStoreLevels(kSamples, kSamples));
    layer->WriteLevel0(0, rect, std::vector<float32>(static_cast<std::size_t>(rect.Width()) * rect.Height(), delta));
    return layer;
}

// Runs `frames` frames of `request`, keeping the latest upload of every level-0 page.
void RunAndCollectLevel0Uploads(TerrainPages& pages, const PagedTerrainRequest& request, uint64& frame,
                                uint64 frames, FlatMap<std::pair<uint32, uint32>, std::vector<float32>>& uploads)
{
    const Mathematics::WorldPosition camera{200.0f, 10.0f, 200.0f};
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    for (const uint64 end = frame + frames; frame < end; ++frame)
    {
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
        const PageStreaming::PageCache& cache = pages.Residency().FieldCache(kHeightPageField);
        for (const PageStreaming::PageUploadRequest& upload : cache.Uploads())
        {
            if (upload.Page.Address.Level != 0)
                continue;
            for (const HeightPageUpload& samples : pages.Uploads())
                if (samples.Slot == upload.Slot)
                {
                    const std::span<const float32> heights = PageStreaming::HeightSamples(samples.Bytes);
                    uploads.InsertOrAssign({upload.Page.Address.X, upload.Page.Address.Z},
                                           std::vector<float32>(heights.begin(), heights.end()));
                }
        }
    }
}

// Every level-0 sample the query answers is bit-equal to the GPU upload's sample (level-0 lattice
// points: the query's bilinear weights are zero there, so it returns the page's sample).
void ExpectQueryBitEqualToUploads(const TerrainPages& pages,
                                  const FlatMap<std::pair<uint32, uint32>, std::vector<float32>>& uploads)
{
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    ASSERT_TRUE(query.IsValid());
    ASSERT_EQ(uploads.Size(), 81u) << "every level-0 page was uploaded";
    uint32 compared = 0;
    for (const auto& [page, samples] : uploads)
        for (uint32 sampleZ = 0; sampleZ < PageStreaming::kPageOwnedSamples; ++sampleZ)
            for (uint32 sampleX = 0; sampleX < PageStreaming::kPageOwnedSamples; ++sampleX)
            {
                const uint32 level0X = page.first * PageStreaming::kPageOwnedSamples + sampleX;
                const uint32 level0Z = page.second * PageStreaming::kPageOwnedSamples + sampleZ;
                if (level0X >= kSamples || level0Z >= kSamples)
                    continue;
                SurfaceHeightSample sample;
                ASSERT_TRUE(query.SampleHeight({static_cast<float32>(level0X), 0.0f, static_cast<float32>(level0Z)},
                                               SurfaceHeightPolicy::RequireFinest, sample));
                ASSERT_EQ(sample.Level, 0u);
                const float32 uploaded = samples[(sampleZ + PageStreaming::kPageApronSamples) * PageStreaming::kPageStrideSamples +
                                                 sampleX + PageStreaming::kPageApronSamples];
                ASSERT_EQ(std::bit_cast<uint32>(sample.Height), std::bit_cast<uint32>(uploaded))
                    << "level-0 sample (" << level0X << ", " << level0Z << ")";
                ++compared;
            }
    EXPECT_EQ(compared, kSamples * kSamples);
}

// A terrain entity of `terrain` at world (x, y, z).
ECS::EntityHandle AddTerrainEntity(ECS::World& world, const Components::Terrain& terrain, float32 x, float32 y,
                                   float32 z)
{
    Components::WorldTransform transform;
    transform.Position.X = x;
    transform.Position.Y = y;
    transform.Position.Z = z;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, terrain);
    world.AddComponentImmediate(entity, transform);
    return entity;
}

// A flat planar terrain of `size` metres with its height data, centered on world (x, 0, z).
ECS::EntityHandle AddPlanarTerrain(ECS::World& world, float32 size, float32 x, float32 z)
{
    Terrain::TerrainConfig config;
    config.HeightmapWidth = config.HeightmapHeight = 33;
    config.WorldSizeX = config.WorldSizeZ = size;
    const TerrainHandle handle = TerrainService::Get().CreateTerrain(config);
    Components::Terrain terrain;
    terrain.SizeX = terrain.SizeZ = size;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    terrain.TerrainDataHandle = handle.Index;
    terrain.TerrainDataGeneration = handle.Generation;
    return AddTerrainEntity(world, terrain, x, 0.0f, z);
}

// A flat tiled planar terrain of `sizeX` x `sizeZ` meters at one sample per meter, centered on the
// world origin. Its tile lattice covers whole tiles, so it can reach past the authored size.
ECS::EntityHandle AddTiledPlanarTerrain(ECS::World& world, float32 sizeX, float32 sizeZ)
{
    TerrainService& service = TerrainService::Get();
    Components::Terrain terrain;
    terrain.SizeX = sizeX;
    terrain.SizeZ = sizeZ;
    terrain.SamplesPerMeter = 1.0f;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    const TiledTerrainHandle tiled = service.CreateTiledTerrain(service.BuildTiledTerrainConfig(terrain, "", std::nullopt));
    TiledTerrainData* data = service.GetTiledTerrainData(tiled);
    data->SetCorner(terrain, Components::WorldTransform{});
    terrain.TiledTerrainHandle = tiled.Index;
    terrain.TiledTerrainGeneration = tiled.Generation;
    return AddTerrainEntity(world, terrain, 0.0f, 0.0f, 0.0f);
}

// A planet of `radius` metres, centered on the world origin as the renderer draws it.
ECS::EntityHandle AddPlanet(ECS::World& world, float32 radius)
{
    Components::Terrain terrain;
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = radius;
    return AddTerrainEntity(world, terrain, 0.0f, 150.0f, -700.0f);
}

// A physics body of `motion` at world (x, 0, z).
void AddBody(ECS::World& world, float32 x, float32 z, Physics::MotionType motion)
{
    Components::PhysicsBody body;
    body.motionType = motion;
    Components::WorldTransform transform;
    transform.Position.X = x;
    transform.Position.Z = z;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, body);
    world.AddComponentImmediate(entity, transform);
}

// A ground streaming source at world (x, 0, z).
void AddGroundStreamingSource(ECS::World& world, float32 x, float32 z)
{
    Components::WorldTransform transform;
    transform.Position.X = x;
    transform.Position.Z = z;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, transform);
    world.AddComponentImmediate(entity, Components::GroundStreamingSource{});
}

// Hands `world`'s ground points to `pages`, as the extraction does before its page requests.
void SetGroundPointsOf(ECS::World& world, TerrainPages& pages)
{
    GroundPoints points;
    points.Gather(world);
    pages.SetGroundPoints(points.List());
}

// A character controller at world point `at`: a ground point.
void AddCharacter(ECS::World& world, const Mathematics::Vector3& at)
{
    Components::WorldTransform transform;
    transform.Position = Mathematics::WorldPosition::FromVector3(at);
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::CharacterController{});
    world.AddComponentImmediate(entity, transform);
}

// A dynamic physics body at world point `at`: a ground point.
void AddDynamicBody(ECS::World& world, const Mathematics::WorldPosition& at)
{
    Components::PhysicsBody body;
    body.motionType = Physics::MotionType::Dynamic;
    Components::WorldTransform transform;
    transform.Position = at;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, body);
    world.AddComponentImmediate(entity, transform);
}

// Three frames of `request` with one camera at `camera` and the ground points `points`.
void RequestFramesWithPoints(TerrainPages& pages, const PagedTerrainRequest& request,
                             const Mathematics::WorldPosition& camera, std::span<const Mathematics::WorldPosition> points,
                             uint64& frame)
{
    constexpr uint32 kFrames = 3;
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    for (uint32 step = 0; step < kFrames; ++step)
    {
        pages.SetGroundPoints(GroundPointList{points});
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame++, 1.0f / 60.0f, false, 2);
    }
}

// The noise terrain's CPU pages alone (PinnedNoiseRequest) with its exact corner at (corner, corner).
PagedTerrainRequest CpuNoiseRequestAt(float64 corner)
{
    PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    request.GpuPages = false;
    const float32 size = request.Shape.LatticeSizeX;
    const float64 center = corner + 0.5 * size;
    request.Shape.Corner = TerrainCorner(Mathematics::WorldPosition{center, 0.0, center}, size, size);
    return request;
}

// The CPU window of `request` after one frame with one camera at `camera` and a dynamic body at each of
// `bodies`.
std::vector<PageAddress> CpuWindowAfterOneFrame(const PagedTerrainRequest& request,
                                                const Mathematics::WorldPosition& camera,
                                                std::span<const Mathematics::WorldPosition> bodies)
{
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kPointWindowCpuBytes, 4u},
                       DesktopSurfacePageProfile());
    ECS::World world;
    for (const Mathematics::WorldPosition& body : bodies)
        AddDynamicBody(world, body);
    pages.Update(1, 1.0f / 60.0f, false, 2);
    SetGroundPointsOf(world, pages);
    pages.Request(request, {&camera, 1}, PageLevelView{});
    pages.Update(2, 1.0f / 60.0f, false, 2);
    const std::span<const PageAddress> window = pages.CpuWindowPages(TerrainHandle{kTerrain, kGeneration});
    return {window.begin(), window.end()};
}

// A corner 300 km out on both axes, a 32-bit value: a 32-bit point near it steps by 31.25 mm.
constexpr float64 kFarCorner = 299008.0;
// A point 5 mm short of the middle of level-0 page 3 on both axes (pages are 128 m): its window's
// neighbor is page 2. Rounded to 32 bits 300 km out it lands on the middle, whose neighbor is page 4.
constexpr float64 kShortOfPageMiddle = 3.5 * PageStreaming::kPageOwnedSamples - 0.005;
// A camera well inside page (0, 0), on a 32-bit value at both corners.
constexpr float64 kCameraInset = 100.0;

// The world point `offset` meters from corner (corner, corner) on both axes, `height` meters up.
Mathematics::WorldPosition AtCornerOffset(float64 corner, float64 offset, float64 height)
{
    return Mathematics::WorldPosition{corner + offset, height, corner + offset};
}

// The finest pages that land for a camera kCameraInset in and a reader of half a page on each side of the point
// kShortOfPageMiddle in, in rows, on the noise terrain with its corner at (corner, corner).
std::vector<PageAddress> PagesLoadedForAReaderAt(float64 corner)
{
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kPointWindowCpuBytes, 4u},
                       DesktopSurfacePageProfile());
    const PagedTerrainRequest request = CpuNoiseRequestAt(corner);
    const Mathematics::WorldPosition camera = AtCornerOffset(corner, kCameraInset, 10.0);
    constexpr float32 kPageMeters = static_cast<float32>(PageStreaming::kPageOwnedSamples);
    constexpr float32 kHalfPage = 0.5f * kPageMeters - 1.0f; // the request adds one sample on each side
    const Mathematics::Rect around = Mathematics::Rect::FromEdges(-kHalfPage, -kHalfPage, kHalfPage, kHalfPage);
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 8; ++frame)
    {
        pages.RequestFinestPages(TerrainHandle{kTerrain, kGeneration},
                                 AtCornerOffset(corner, kShortOfPageMiddle, 0.0), around);
        pages.Request(request, {&camera, 1}, PageLevelView{});
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    constexpr uint32 kPages = 8;
    std::vector<PageAddress> loaded;
    for (uint32 z = 0; z < kPages; ++z)
        for (uint32 x = 0; x < kPages; ++x)
        {
            const Mathematics::WorldPosition middle{corner + (x + 0.5) * PageStreaming::kPageOwnedSamples, 0.0,
                                                    corner + (z + 0.5) * PageStreaming::kPageOwnedSamples};
            SurfaceHeightSample sample;
            if (query.SampleHeight(middle, SurfaceHeightPolicy::RequireFinest, sample))
                loaded.push_back(PageAddress{0, 0, x, z});
        }
    return loaded;
}

// The CPU window of the noise terrain with its corner at (corner, corner), for a camera kCameraInset
// in and a dynamic body kShortOfPageMiddle in.
std::vector<PageAddress> BodyWindowAt(float64 corner)
{
    const Mathematics::WorldPosition body = AtCornerOffset(corner, kShortOfPageMiddle, 0.0);
    return CpuWindowAfterOneFrame(CpuNoiseRequestAt(corner), AtCornerOffset(corner, kCameraInset, 10.0), {&body, 1});
}

} // namespace

TEST(CpuHeightPages, TheCpuPagesHoldTheBytesTheGpuUploadsWithTheOverlayAndItsEdits)
{
    TerrainPages pages(nullptr, kDesktopHeightPages, DesktopSurfacePageProfile());
    const PageStreaming::PageSource source = NoiseSource();
    const PageStreaming::PageSampleRect rect{300, 300, 420, 380};
    FlatMap<std::pair<uint32, uint32>, std::vector<float32>> uploads;
    pages.Update(1, 1.0f / 60.0f, false, 2);
    uint64 frame = 2;
    RunAndCollectLevel0Uploads(pages, PinnedNoiseRequest(source, RaisedOverlay(rect, 5.0f), 3), frame, 30, uploads);
    ExpectQueryBitEqualToUploads(pages, uploads);

    // An edit: a new overlay version over the same rect, derived from the one the pages hold.
    PagedTerrainRequest edited = PinnedNoiseRequest(source, RaisedOverlay(rect, 9.0f), 4);
    edited.OverlayChanged = rect;
    edited.OverlayChangedSince = 3;
    RunAndCollectLevel0Uploads(pages, edited, frame, 30, uploads);
    ExpectQueryBitEqualToUploads(pages, uploads);
    SurfaceHeightSample raised;
    ASSERT_TRUE(pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration})
                    .SampleHeight({350.0f, 0.0f, 350.0f}, SurfaceHeightPolicy::RequireFinest, raised));
    EXPECT_GT(raised.Height, 7.0f) << "the edit reached the CPU page";
}

// The stats can read the pages before their first Update configures the page fields: they list no stream then.
TEST(CpuHeightPages, StreamCountsListNoStreamBeforeTheFirstUpdate)
{
    TerrainPages pages(nullptr, kDesktopHeightPages, DesktopSurfacePageProfile());
    std::vector<PageStreamCounts> streams;
    pages.StreamCounts(streams);
    EXPECT_TRUE(streams.empty());

    const Mathematics::WorldPosition camera{200.0f, 10.0f, 200.0f};
    pages.Update(1, 1.0f / 60.0f, false, 2);
    pages.Request(PinnedNoiseRequest(NoiseSource(), nullptr, 0), {&camera, 1},
                  MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f));
    pages.Update(2, 1.0f / 60.0f, false, 2);
    pages.StreamCounts(streams);
    EXPECT_FALSE(streams.empty()) << "the requested terrain, once its field is configured";
}

TEST(CpuHeightPages, ADynamicBodyFarFromEveryCameraKeepsItsFinestPages)
{
    // 64 slots: the pyramid streams (only the top page is pinned), so level 0 near the body comes
    // from its window alone.
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kPointWindowCpuBytes, 4u},
                       DesktopSurfacePageProfile());
    PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    const Mathematics::WorldPosition camera{100.0f, 10.0f, 100.0f};
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    // A dynamic body far from the camera, and a static one between them that opens no window.
    ECS::World world;
    AddBody(world, 900.0f, 900.0f, Physics::MotionType::Dynamic);
    AddBody(world, 500.0f, 900.0f, Physics::MotionType::Static);
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 6; ++frame)
    {
        SetGroundPointsOf(world, pages);
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    SurfaceHeightSample sample;
    ASSERT_TRUE(query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::RequireFinest, sample));
    EXPECT_EQ(sample.Level, 0u);
    ASSERT_TRUE(query.SampleHeight({100.0f, 0.0f, 100.0f}, SurfaceHeightPolicy::RequireFinest, sample));
    EXPECT_EQ(sample.Level, 0u) << "and the camera keeps its own";
    ASSERT_TRUE(query.SampleHeight({500.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::AcceptCoarse, sample));
    EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Coarse) << "under the static body, the pinned level answers";
    EXPECT_FALSE(pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration + 1}).IsValid())
        << "a stale handle reads nothing";
}

// The narrow CBT arm and pending modifiers keep the GPU on the terrain's texture (GpuPages
// false), and the CPU still reads the terrain's pages; no view at all (no camera) streams the
// CPU pages too.
TEST(CpuHeightPages, ATerrainTheGpuDrawsFromItsTextureStillHasCpuPagesAndPublishesNoTable)
{
    TerrainPages pages(nullptr, HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, 64ull << 20, 4u},
                       DesktopSurfacePageProfile());
    PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    request.GpuPages = false;
    const Mathematics::WorldPosition camera{300.0f, 10.0f, 300.0f};
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 6; ++frame)
    {
        pages.Request(request, {&camera, 1}, PageLevelView{});
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    SurfaceHeightSample sample;
    ASSERT_TRUE(query.SampleHeight({300.0f, 0.0f, 300.0f}, SurfaceHeightPolicy::RequireFinest, sample))
        << "the camera's window is on the CPU";
    EXPECT_EQ(sample.Level, 0u);
    ASSERT_TRUE(query.SampleHeight({900.0f, 0.0f, 100.0f}, SurfaceHeightPolicy::AcceptCoarse, sample))
        << "the pinned levels answer everywhere in the footprint";
    std::vector<uint32> drawn;
    pages.PagedTerrains(drawn);
    EXPECT_TRUE(drawn.empty()) << "the GPU draws its texture: no page table is published";
    EXPECT_EQ(pages.PackedTable(kTerrain), nullptr);
    EXPECT_TRUE(pages.HeightChanges().empty()) << "the drawn height never changed source";
    EXPECT_TRUE(pages.Uploads().empty());

    // The GPU starts drawing its pages: the whole terrain changes source, the CPU pages stay.
    request.GpuPages = true;
    pages.Request(request, {&camera, 1}, MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f));
    pages.Update(6, 1.0f / 60.0f, false, 2);
    pages.PagedTerrains(drawn);
    EXPECT_EQ(drawn.size(), 1u);
    EXPECT_FALSE(pages.HeightChanges().empty());
    ASSERT_TRUE(pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration})
                    .SampleHeight({300.0f, 0.0f, 300.0f}, SurfaceHeightPolicy::RequireFinest, sample));
}

// The CPU reads what the GPU fetched: a page the GPU wants beyond every CPU window answers finest.
TEST(CpuHeightPages, APageTheGpuFetchedAnswersFinestOutsideEveryCpuWindow)
{
    TerrainPages pages(nullptr,
                       HeightPageProfile{512, kDesktopHeightPages.DenseTableWords, 0, kPointWindowCpuBytes, 4u},
                       DesktopSurfacePageProfile());
    const PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    const Mathematics::WorldPosition camera{100.0f, 10.0f, 100.0f};
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 40; ++frame)
    {
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    // Level-0 page (3, 0) is two pages past the camera's window (pages 0 and 1): the GPU draws it at
    // level 0, so the CPU answers from the same fetch.
    const PageStreaming::PageCache& cache = pages.Residency().FieldCache(kHeightPageField);
    bool drawnFinest = false;
    for (const PageStreaming::CachedPage& page : cache.Resident())
        drawnFinest = drawnFinest || (page.Address == PageAddress{0, 0, 3, 0});
    ASSERT_TRUE(drawnFinest) << "the GPU wants level 0 at 3 pages from the camera";
    SurfaceHeightSample sample;
    ASSERT_TRUE(pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration})
                    .SampleHeight({450.0f, 0.0f, 60.0f}, SurfaceHeightPolicy::RequireFinest, sample));
    EXPECT_EQ(sample.Level, 0u);
}

TEST(CpuHeightPages, AFetchOfARestartedStreamsOldSourceNeverLands)
{
    PageStreaming::GeneratedHeightLattice flatLattice = NoiseLattice();
    flatLattice.Source = PageStreaming::GeneratedHeightSource::Flat;
    PageStreaming::PageSource flat;
    flat.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(flatLattice);
    const std::vector<PageStreaming::PageStoreLevel> levels = PageStreaming::BuildPageStoreLevels(kSamples, kSamples);
    const std::vector<PageAddress> window = WindowAround(200.0f, 200.0f);

    // No synchronous window fetch, and room for the window's four fetches only: the old source's
    // fetches hold every slot until they are counted out. With no pool a fetch finishes inline, so
    // the flat pages wait in the completion queue when the stream restarts.
    CpuPages cache(CpuBudget(64ull << 20, 0u, 16u));
    cache.Configure(flat, levels, kFirstPinned);
    cache.Want(window);
    cache.Update(1);
    cache.Configure(NoiseSource(), levels, kFirstPinned); // a re-cook restarts the stream

    const SurfaceHeightQuery query = cache.Query(NoiseShape());
    const Mathematics::Vector3 point{200.0f, 0.0f, 200.0f};
    SurfaceHeightSample sample;
    for (uint64 frame = 2; frame < 5 && !query.SampleHeight(Mathematics::WorldPosition::FromVector3(point), SurfaceHeightPolicy::RequireFinest, sample); ++frame)
    {
        cache.Want(window);
        cache.Update(frame);
    }
    ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(point), SurfaceHeightPolicy::RequireFinest, sample))
        << "the restarted stream's own window fetches never landed";

    CacheAndQuery reference(kRoomyBudget);
    for (uint64 frame = 1; frame < 3; ++frame)
    {
        reference.Cache.Want(window);
        reference.Cache.Update(frame);
    }
    SurfaceHeightSample expected;
    ASSERT_TRUE(reference.Query.SampleHeight(Mathematics::WorldPosition::FromVector3(point), SurfaceHeightPolicy::RequireFinest, expected));
    EXPECT_EQ(sample.Height, expected.Height) << "the old source's page landed in the restarted stream";
}

TEST(CpuHeightPages, AFailedFetchLeavesACoarserPageAnsweringUntilARetryLands)
{
    const TestUtils::ScopedTempDir dir(TestUtils::MakeUniqueTempDirectory("cpu_height_pages"));
    constexpr uint32 kWidth = 300;
    constexpr uint32 kHeight = 260;
    const std::filesystem::path heightmap = dir.Path() / "relief.r32";
    {
        std::vector<float32> heights(static_cast<std::size_t>(kWidth) * kHeight);
        for (std::size_t index = 0; index < heights.size(); ++index)
            heights[index] = static_cast<float32>(index % 97u);
        std::ofstream out(heightmap, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(heights.data()), static_cast<std::streamsize>(heights.size() * 4u));
    }
    const PageStreaming::HeightStoreCache stores(dir.Path() / "TerrainPages");
    const PageStreaming::HeightStoreCache::Result store =
        stores.Ensure(GUID::Generate(), heightmap, kWidth, kHeight, nullptr, nullptr);
    ASSERT_EQ(store.Error, "");
    auto reader = std::make_shared<PageStreaming::PageStoreReader>();
    ASSERT_EQ(reader->Open(store.Store, PageStreaming::PageFieldKind::Height), "");
    std::vector<char> bytes;
    {
        std::ifstream in(store.Store, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }

    const std::vector<PageStreaming::PageStoreLevel>& levels = reader->Layout().Levels;
    const uint32 top = static_cast<uint32>(levels.size()) - 1u;
    CpuPages cache(kRoomyBudget);
    cache.Configure(PageStreaming::PageSource{reader, nullptr}, levels, top);
    cache.Update(1); // the top page

    PageRequestTerrain shape;
    shape.LatticeSizeX = static_cast<float32>(kWidth - 1u);
    shape.LatticeSizeZ = static_cast<float32>(kHeight - 1u);
    shape.SamplesX = kWidth;
    shape.SamplesZ = kHeight;
    const SurfaceHeightQuery query = cache.Query(shape);
    const Mathematics::Vector3 point{100.0f, 0.0f, 100.0f};
    const std::vector<PageAddress> window = WindowAround(point.x, point.z);

    std::error_code error;
    std::filesystem::resize_file(store.Store, 64, error); // the reads fail (a store being rewritten)
    ASSERT_FALSE(error) << error.message();
    EXPECT_TRUE(cache.Residency.LoadProgress(kStream, window.front()).HoldsReader());
    cache.Want(window);
    cache.Update(2);
    EXPECT_FALSE(cache.Residency.LoadProgress(kStream, window.front()).HoldsReader())
        << "a reader waits for a page that could not load";
    SurfaceHeightSample sample;
    ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(point), SurfaceHeightPolicy::AcceptCoarse, sample));
    EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Coarse);
    EXPECT_EQ(sample.Level, top);
    EXPECT_FALSE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(point), SurfaceHeightPolicy::RequireFinest, sample));

    {
        std::ofstream out(store.Store, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    for (uint64 frame = 3; frame < 200; ++frame)
    {
        cache.Want(window);
        cache.Update(frame);
    }
    ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(point), SurfaceHeightPolicy::RequireFinest, sample))
        << "the store is whole again, but the failed window page was never fetched again";
    EXPECT_EQ(sample.Level, 0u);
}

TEST(CpuHeightPages, AWindowIsTwoPagesWideWithTheNeighborOnTheNearerSide)
{
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kPointWindowCpuBytes, 4u},
                       DesktopSurfacePageProfile());
    // The CPU pages alone: the GPU's level-0 pages around the camera would be on the CPU too.
    PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    request.GpuPages = false;
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    // The camera stands 12 m into level-0 page (6, 6), which starts at 768 m: its window holds that
    // page and page 5 on each axis, the nearer neighbors, so 4 m back across the edge is finest.
    const Mathematics::WorldPosition camera{780.0f, 10.0f, 780.0f};
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 6; ++frame)
    {
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    SurfaceHeightSample sample;
    for (const Mathematics::Vector3 point : {Mathematics::Vector3{780.0f, 0.0f, 780.0f}, Mathematics::Vector3{764.0f, 0.0f, 780.0f},
                                             Mathematics::Vector3{780.0f, 0.0f, 764.0f}, Mathematics::Vector3{764.0f, 0.0f, 764.0f}})
    {
        ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(point), SurfaceHeightPolicy::RequireFinest, sample))
            << "(" << point.x << ", " << point.z << ") is in the window";
        EXPECT_EQ(sample.Level, 0u);
    }
    ASSERT_TRUE(query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::AcceptCoarse, sample));
    EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Coarse) << "page 7, on the farther side, is not in the window";
}

TEST(CpuHeightPages, AChangeOfFramesInFlightKeepsTheCpuPages)
{
    TerrainPages pages(nullptr, HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, 64ull << 20, 4u},
                       DesktopSurfacePageProfile());
    const PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    const Mathematics::WorldPosition camera{200.0f, 10.0f, 200.0f};
    pages.Update(1, 1.0f / 60.0f, false, 2);
    uint64 frame = 2;
    for (; frame < 6; ++frame)
    {
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    // The renderer moves to three frames in flight: the GPU cache restarts with the next Request.
    pages.Request(request, {&camera, 1}, view);
    pages.Update(frame++, 1.0f / 60.0f, false, 3);
    pages.Request(request, {&camera, 1}, view);
    SurfaceHeightSample sample;
    ASSERT_TRUE(pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration})
                    .SampleHeight(camera, SurfaceHeightPolicy::RequireFinest, sample))
        << "the window page under the camera survives the GPU cache's restart";
    EXPECT_EQ(sample.Level, 0u);
}

TEST(CpuHeightPages, BodyWindowsAreBoundedToTheBodiesNearestACamera)
{
    // A CPU budget of 16 pages: body windows may hold a quarter of it, one body's window.
    constexpr uint64 kSixteenPages = 16ull * PageStreaming::kPageSampleCount * sizeof(float32);
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kSixteenPages, 4u},
                       DesktopSurfacePageProfile());
    const PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    const Mathematics::WorldPosition camera{100.0f, 10.0f, 100.0f};
    ECS::World world;
    AddBody(world, 900.0f, 900.0f, Physics::MotionType::Dynamic);
    AddBody(world, 450.0f, 450.0f, Physics::MotionType::Dynamic);
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 8; ++frame)
    {
        SetGroundPointsOf(world, pages);
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    SurfaceHeightSample sample;
    EXPECT_TRUE(query.SampleHeight({450.0f, 0.0f, 450.0f}, SurfaceHeightPolicy::RequireFinest, sample))
        << "the body nearer the camera keeps its window";
    ASSERT_TRUE(query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::AcceptCoarse, sample));
    EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Coarse) << "the farther body is past the bound";
}

// A ground streaming source is served before the dynamic bodies: with a share of four windows, a source far
// from the camera keeps its finest pages, and of four bodies nearer the camera the farthest is past the bound.
TEST(CpuHeightPages, AGroundStreamingSourceIsServedBeforeADynamicBodyNearerTheCamera)
{
    // A CPU budget of 64 pages: the point windows may add a quarter of it, four windows, and the sources a
    // quarter of that, one window.
    constexpr uint64 kSixtyFourPages = 64ull * PageStreaming::kPageSampleCount * sizeof(float32);
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kSixtyFourPages, 4u},
                       DesktopSurfacePageProfile());
    const PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    const Mathematics::WorldPosition camera{100.0, 10.0, 100.0};
    ECS::World world;
    // Separate places, nearest the camera first: pages 3..4 x 3..4, 4..5 x 1..2, 6..7 x 1..2, 3..4 x 6..7.
    AddBody(world, 450.0f, 450.0f, Physics::MotionType::Dynamic);
    AddBody(world, 700.0f, 200.0f, Physics::MotionType::Dynamic);
    AddBody(world, 900.0f, 300.0f, Physics::MotionType::Dynamic);
    AddBody(world, 450.0f, 900.0f, Physics::MotionType::Dynamic);
    AddGroundStreamingSource(world, 900.0f, 900.0f); // pages 6..7 x 6..7
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 8; ++frame)
    {
        SetGroundPointsOf(world, pages);
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    SurfaceHeightSample sample;
    EXPECT_TRUE(query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::RequireFinest, sample))
        << "the source has no finest page";
    ASSERT_TRUE(query.SampleHeight({450.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::AcceptCoarse, sample));
    EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Coarse) << "the bodies took the window before the source";
}

// The sources take at most a quarter of the point windows' share: four sources in separate places leave a
// body its window, and the log names the sources past their bound apart from the bodies, with their own fix.
TEST(CpuHeightPages, SourcesPastTheirQuarterOfTheShareLeaveABodyItsWindow)
{
    // A CPU budget of 64 pages: the point windows may add a quarter of it, four windows, and the sources a
    // quarter of that, one window.
    constexpr uint64 kSixtyFourPages = 64ull * PageStreaming::kPageSampleCount * sizeof(float32);
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kSixtyFourPages, 4u},
                       DesktopSurfacePageProfile());
    PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    request.Name = "Valley";
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    const Mathematics::WorldPosition camera{100.0, 10.0, 100.0};
    ECS::World world;
    AddGroundStreamingSource(world, 700.0f, 200.0f);
    AddGroundStreamingSource(world, 900.0f, 300.0f);
    AddGroundStreamingSource(world, 450.0f, 900.0f);
    AddGroundStreamingSource(world, 900.0f, 900.0f);
    AddBody(world, 450.0f, 450.0f, Physics::MotionType::Dynamic);
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        pages.Update(1, 1.0f / 60.0f, false, 2);
        for (uint64 frame = 2; frame < 8; ++frame)
        {
            SetGroundPointsOf(world, pages);
            pages.Request(request, {&camera, 1}, view);
            pages.Update(frame, 1.0f / 60.0f, false, 2);
        }
        Logger::Log::Flush();
    }
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    SurfaceHeightSample sample;
    EXPECT_TRUE(query.SampleHeight({450.0f, 0.0f, 450.0f}, SurfaceHeightPolicy::RequireFinest, sample))
        << "the sources took the body's window";
    EXPECT_TRUE(query.SampleHeight({700.0f, 0.0f, 200.0f}, SurfaceHeightPolicy::RequireFinest, sample))
        << "the source nearest the camera has no finest page";
    const std::string line = TestLog::FirstLineContaining(lines, "ground streaming sources on it");
    EXPECT_NE(line.find("Terrain pages: Valley: 3 of the 4 ground streaming sources on it have no ground collider"),
              std::string::npos)
        << line;
    EXPECT_NE(line.find("more than the 4 finest height pages that the terrain keeps for sources"), std::string::npos)
        << line;
    EXPECT_NE(line.find("Use fewer sources"), std::string::npos) << line;
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "fall through"), 0u) << "a body was past the share";
}

namespace
{
// Whether the finest height answers at `probe` after frames with one ground streaming source of `radius`
// meters at world (576, 0, 576), the middle of page (4, 4), and the camera at (100, 10, 100), under a CPU
// budget of `cpuBytes`. `lines`, when given, gets the log of those frames.
bool SourceWithRadiusHasFinestHeightAt(float32 radius, const Mathematics::Vector3& probe,
                                       uint64 cpuBytes = kPointWindowCpuBytes, std::vector<std::string>* lines = nullptr)
{
    // At kPointWindowCpuBytes the point windows may add 62 pages and the sources 15; the whole level 0 (81
    // pages) is not kept.
    TerrainPages pages(nullptr, HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, cpuBytes, 4u},
                       DesktopSurfacePageProfile());
    std::vector<std::string> unused;
    TestLog::ScopedEngineLogCapture capture(lines ? lines : &unused, Logger::LogLevel::Info);
    const PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    const Mathematics::WorldPosition camera{100.0, 10.0, 100.0};
    ECS::World world;
    Components::WorldTransform transform;
    transform.Position.X = 576.0f;
    transform.Position.Z = 576.0f;
    const ECS::EntityHandle source = world.CreateEntity();
    world.AddComponentImmediate(source, transform);
    world.AddComponentImmediate(source, Components::GroundStreamingSource{radius});
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 8; ++frame)
    {
        SetGroundPointsOf(world, pages);
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    Logger::Log::Flush();
    SurfaceHeightSample sample;
    return pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration})
        .SampleHeight(Mathematics::WorldPosition::FromVector3(probe), SurfaceHeightPolicy::RequireFinest, sample);
}

constexpr const char* kRadiusCutLine = "of its ground streaming sources have a Radius that needs more of";
} // namespace

// A source whose disc needs more pages than the sources' share keeps its own window, as with no radius, and
// the log says once that its radius was cut. At 1 sample per meter a radius of 256 m needs more than Steam
// Deck's 31 pages and no more than desktop's 62.
TEST(CpuHeightPages, ASourceWhoseRadiusDoesNotFitTheShareKeepsTheGroundAroundItsPlace)
{
    const Mathematics::Vector3 place{576.0f, 0.0f, 576.0f};
    std::vector<std::string> lines;
    EXPECT_TRUE(SourceWithRadiusHasFinestHeightAt(256.0f, place, kPointWindowCpuBytes, &lines))
        << "the source with a radius past the share has no ground at its place";
    EXPECT_FALSE(SourceWithRadiusHasFinestHeightAt(256.0f, Mathematics::Vector3{501.0f, 0.0f, 576.0f}))
        << "the source with a cut radius keeps pages past its own window, 75 m to the -X side";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "1 of its ground streaming sources have a Radius that needs more of "
                                                   "the 15 finest height pages kept for sources than are left"),
              1u)
        << "the cut radius is not said once";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Use a smaller Radius, or fewer sources."), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "have no ground collider"), 0u);

    std::vector<std::string> steamDeck;
    SourceWithRadiusHasFinestHeightAt(256.0f, place, kSteamDeckHeightPages.CpuBytes, &steamDeck);
    EXPECT_EQ(TestLog::CountLinesContaining(steamDeck, kRadiusCutLine), 1u) << "256 m fits Steam Deck's 31 pages";
    std::vector<std::string> desktop;
    SourceWithRadiusHasFinestHeightAt(256.0f, place, kDesktopHeightPages.CpuBytes, &desktop);
    EXPECT_EQ(TestLog::CountLinesContaining(desktop, kRadiusCutLine), 0u) << "256 m does not fit desktop's 62 pages";
}

// A source keeps the finest pages for its Radius around it: 75 m to the -X side, on page 3, a source with
// no radius (its window is pages 4..5 of X) has no finest height, and one with a radius of 80 m has it.
TEST(CpuHeightPages, AGroundStreamingSourceKeepsTheFinestPagesForItsRadius)
{
    const Mathematics::Vector3 probe{501.0f, 0.0f, 576.0f};
    EXPECT_FALSE(SourceWithRadiusHasFinestHeightAt(0.0f, probe)) << "the premise: one window reaches the probe";
    EXPECT_TRUE(SourceWithRadiusHasFinestHeightAt(80.0f, probe)) << "the radius did not reach 75 m";
}

// A Radius past 256 m is used as 256 m, and one that is not a number as 0; the log says so once while
// they last, with the fix.
TEST(CpuHeightPages, AGroundStreamingSourceRadiusOutOfRangeIsUsedAtTheNearestValueAndLoggedOnce)
{
    ECS::World world;
    for (const float32 radius : {1000.0f, std::numeric_limits<float32>::quiet_NaN(), 30.0f})
    {
        const ECS::EntityHandle source = world.CreateEntity();
        world.AddComponentImmediate(source, Components::WorldTransform{});
        world.AddComponentImmediate(source, Components::GroundStreamingSource{radius});
    }
    GroundPoints points;
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        for (int frame = 0; frame < 3; ++frame)
            points.Gather(world);
        Logger::Log::Flush();
    }
    std::vector<float32> radii(points.List().SourceRadii.begin(), points.List().SourceRadii.end());
    std::sort(radii.begin(), radii.end());
    EXPECT_EQ(radii, (std::vector<float32>{0.0f, 30.0f, 256.0f}));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Ground streaming sources: 2 have a Radius outside 0 to 256 m"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Set Radius from 0 to 256 m."), 1u);
}

// Two bodies in one place read the same four pages, so they cost the point windows' share one
// window: with a share of two windows, a third body far from them keeps its finest pages.
TEST(CpuHeightPages, BodiesInOnePlaceCostThePointWindowsOneWindow)
{
    // A CPU budget of 32 pages: the point windows may hold a quarter of it, two windows.
    constexpr uint64 kThirtyTwoPages = 32ull * PageStreaming::kPageSampleCount * sizeof(float32);
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kThirtyTwoPages, 4u},
                       DesktopSurfacePageProfile());
    const PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    const Mathematics::WorldPosition camera{100.0f, 10.0f, 100.0f};
    ECS::World world;
    // Both on page (3, 3), past its middle on both axes: one window, pages 3..4 x 3..4.
    AddBody(world, 450.0f, 450.0f, Physics::MotionType::Dynamic);
    AddBody(world, 452.0f, 452.0f, Physics::MotionType::Dynamic);
    AddBody(world, 900.0f, 900.0f, Physics::MotionType::Dynamic);
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 8; ++frame)
    {
        SetGroundPointsOf(world, pages);
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    SurfaceHeightSample sample;
    EXPECT_TRUE(query.SampleHeight({450.0f, 0.0f, 450.0f}, SurfaceHeightPolicy::RequireFinest, sample))
        << "the two bodies' place keeps its window";
    EXPECT_TRUE(query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::RequireFinest, sample))
        << "the far body has no finest page: the two bodies in one place took both windows of the share";
}

// A page that a camera's window holds already costs the point windows' share nothing: with a share
// of one window, a body on the camera's pages and a far body both keep their finest pages.
TEST(CpuHeightPages, ABodyOnTheCamerasPagesCostsThePointWindowsNothing)
{
    // A CPU budget of 16 pages: the point windows may add a quarter of it, one window.
    constexpr uint64 kSixteenPages = 16ull * PageStreaming::kPageSampleCount * sizeof(float32);
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kSixteenPages, 4u},
                       DesktopSurfacePageProfile());
    const PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    const Mathematics::WorldPosition camera{100.0f, 10.0f, 100.0f};
    ECS::World world;
    // On the camera's window, pages 0..1 x 0..1, and nearest the camera: it is served first.
    AddBody(world, 110.0f, 110.0f, Physics::MotionType::Dynamic);
    AddBody(world, 900.0f, 900.0f, Physics::MotionType::Dynamic);
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 8; ++frame)
    {
        SetGroundPointsOf(world, pages);
        pages.Request(request, {&camera, 1}, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    const SurfaceHeightQuery query = pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration});
    SurfaceHeightSample sample;
    EXPECT_TRUE(query.SampleHeight({110.0f, 0.0f, 110.0f}, SurfaceHeightPolicy::RequireFinest, sample));
    EXPECT_TRUE(query.SampleHeight({900.0f, 0.0f, 900.0f}, SurfaceHeightPolicy::RequireFinest, sample))
        << "the far body has no finest page: the body on the camera's pages took the share";
}

// The log says when ground points first have no window, again only when their count at least
// doubles, and once when every point has its window again.
TEST(CpuHeightPages, TheLogSaysWhenGroundPointsLoseTheirWindowsAndWhenTheyGetThemBack)
{
    // A CPU budget of 16 pages: the point windows may add a quarter of it, one window.
    constexpr uint64 kSixteenPages = 16ull * PageStreaming::kPageSampleCount * sizeof(float32);
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kSixteenPages, 4u},
                       DesktopSurfacePageProfile());
    PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    request.Name = "Valley";
    const Mathematics::WorldPosition camera{100.0f, 10.0f, 100.0f};
    // Separate places, nearest the camera first: pages 3..4 x 3..4, 4..5 x 1..2, 6..7 x 1..2, 6..7 x 6..7.
    const Mathematics::WorldPosition nearest{450.0f, 0.0f, 450.0f};
    const Mathematics::WorldPosition second{700.0f, 0.0f, 200.0f};
    const Mathematics::WorldPosition third{900.0f, 0.0f, 300.0f};
    const Mathematics::WorldPosition farthest{900.0f, 0.0f, 900.0f};
    const std::vector<Mathematics::WorldPosition> served{farthest};
    const std::vector<Mathematics::WorldPosition> onePast{nearest, farthest};
    const std::vector<Mathematics::WorldPosition> twoPast{nearest, second, farthest};
    const std::vector<Mathematics::WorldPosition> threePast{nearest, second, third, farthest};

    std::vector<std::string> lines;
    std::vector<std::size_t> warningsAfter;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
        uint64 frame = 1;
        pages.Update(frame++, 1.0f / 60.0f, false, 2);
        for (const std::vector<Mathematics::WorldPosition>* points : {&served, &onePast, &onePast, &twoPast, &threePast, &served})
        {
            RequestFramesWithPoints(pages, request, camera, *points, frame);
            Logger::Log::Flush();
            warningsAfter.push_back(TestLog::CountLinesContaining(lines, "fall through"));
        }
    }
    const std::vector<std::size_t> expected{0u, 1u, 1u, 2u, 2u, 2u};
    EXPECT_EQ(warningsAfter, expected) << "one line when points lose their windows, one more when their count doubles";
    const std::string first = TestLog::FirstLineContaining(lines, "fall through");
    EXPECT_NE(first.find("Terrain pages: Valley: 1 of the 2 dynamic bodies and characters it serves"),
              std::string::npos)
        << first;
    EXPECT_NE(first.find("more than the 4 finest height pages"), std::string::npos) << first;
    EXPECT_NE(first.find("Keep them in fewer separate places, or near a camera."), std::string::npos) << first;
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "2 of the 3 dynamic bodies and characters it serves"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Terrain pages: Valley: every dynamic body and character on it has its "
                                                   "ground collider again."),
              1u);
}

// The pages that one reader asks for load on workers: no Update reads one on the main thread, whatever its deadline has
// left. The reader waits until the last one landed.
TEST(CpuHeightPages, TheFinestPagesUnderAnAreaLoadOnWorkersAndTheReaderWaitsForTheLastOne)
{
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kPointWindowCpuBytes, 4u},
                       DesktopSurfacePageProfile());
    PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    request.GpuPages = false; // only the CPU windows want level 0
    const TerrainHandle terrain{kTerrain, kGeneration};
    const Mathematics::WorldPosition camera{100.0f, 10.0f, 100.0f};
    pages.Update(1, 1.0f / 60.0f, false, 2);
    uint64 frame = 2;
    const auto updatePages = [&]
    {
        pages.Request(request, {&camera, 1}, PageLevelView{});
        pages.Update(frame++, 1.0f / 60.0f, false, 2);
    };
    while (frame < 6)
        updatePages();

    // Two pages on X and two on Z, in a frame whose anchor is not the terrain's corner.
    const Mathematics::WorldPosition anchor{512.0, 40.0, 512.0};
    const Mathematics::Rect area = Mathematics::Rect::FromEdges(180.0f, 100.0f, 300.0f, 180.0f);
    const std::vector<PageAddress> under{PageAddress{0, 0, 5, 4}, PageAddress{0, 0, 6, 4}, PageAddress{0, 0, 5, 5},
                                         PageAddress{0, 0, 6, 5}};
    const auto finestUnderArea = [&] { return CountFinestPages(pages.SurfaceQuery(terrain), under); };
    ASSERT_EQ(finestUnderArea(), 0u) << "a page is loaded: the case is void";

    EXPECT_FALSE(pages.RequestFinestPages(terrain, anchor, area));
    updatePages();
    EXPECT_EQ(finestUnderArea(), 0u) << "the frame read a page of a reader that waits";
    uint32 asked = 0;
    for (; asked < 10u && !pages.RequestFinestPages(terrain, anchor, area); ++asked)
    {
        EXPECT_LT(finestUnderArea(), under.size());
        updatePages();
    }
    EXPECT_LT(asked, 10u) << "the reader waits forever";
    EXPECT_EQ(finestUnderArea(), under.size());
    for (const PageAddress& page : pages.CpuWindowPages(terrain))
        EXPECT_EQ(std::count(under.begin(), under.end(), page), 0)
            << "a collider stands on a page that a reader asked for";

    EXPECT_TRUE(pages.RequestFinestPages(terrain, anchor, Mathematics::Rect::FromEdges(-900.0f, 0.0f, -700.0f, 10.0f)))
        << "no page is under an area beside the footprint";
    const Mathematics::Rect notLoaded = Mathematics::Rect::FromEdges(400.0f, 400.0f, 420.0f, 420.0f);
    EXPECT_TRUE(pages.RequestFinestPages(TerrainHandle{kTerrain, kGeneration + 1u}, anchor, notLoaded))
        << "a terrain that is gone has no page to wait for";
    EXPECT_FALSE(pages.RequestFinestPages(terrain, anchor, notLoaded)) << "the case above is void";
    const Mathematics::Rect besideNextPage = Mathematics::Rect::FromEdges(300.0f, 100.0f, 383.5f, 110.0f); // 0.5 m
    EXPECT_FALSE(pages.RequestFinestPages(terrain, anchor, besideNextPage))
        << "the normal of a hit at the area's edge reads a page that nobody asked for";
}

// A camera 5 mm short of a page's middle keeps the neighbor on its nearer side 300 km out, as at the
// origin: its window takes the exact eye from the exact corner.
TEST(CpuHeightPages, ACameraWindow300KilometersOutHoldsThePagesItHoldsAtTheOrigin)
{
    const std::vector<PageAddress> nearerSide{PageAddress{0, 0, 3, 3}, PageAddress{0, 0, 2, 3},
                                              PageAddress{0, 0, 3, 2}, PageAddress{0, 0, 2, 2}};
    const std::vector<PageAddress> origin =
        CpuWindowAfterOneFrame(CpuNoiseRequestAt(0.0), AtCornerOffset(0.0, kShortOfPageMiddle, 10.0), {});
    ASSERT_EQ(origin, nearerSide);
    EXPECT_EQ(CpuWindowAfterOneFrame(CpuNoiseRequestAt(kFarCorner), AtCornerOffset(kFarCorner, kShortOfPageMiddle, 10.0),
                                     {}),
              origin);
}

// A corner 12 mm past a 32-bit value: its 32-bit corner is 12 mm short of it. The window counts from
// the exact corner, as the CPU readers do, so a camera 5 mm short of a page's middle keeps its nearer side.
TEST(CpuHeightPages, ACameraWindowCountsFromTheExactCornerWhereItIsNotA32BitValue)
{
    constexpr float64 kOffGridCorner = kFarCorner + 0.012;
    EXPECT_EQ(CpuWindowAfterOneFrame(CpuNoiseRequestAt(kOffGridCorner),
                                     AtCornerOffset(kOffGridCorner, kShortOfPageMiddle, 10.0), {}),
              (std::vector<PageAddress>{PageAddress{0, 0, 3, 3}, PageAddress{0, 0, 2, 3}, PageAddress{0, 0, 3, 2},
                                        PageAddress{0, 0, 2, 2}}));
}

// A reader whose area ends 5 mm short of a page gets the pages 300 km out that it gets at the origin.
TEST(CpuHeightPages, AReadersArea300KilometersOutHoldsThePagesItHoldsAtTheOrigin)
{
    const std::vector<PageAddress> origin = PagesLoadedForAReaderAt(0.0);
    ASSERT_EQ(origin.size(), 8u) << "the camera's window and the reader's area";
    ASSERT_EQ(std::count(origin.begin(), origin.end(), PageAddress{0, 0, 2, 2}), 1);
    EXPECT_EQ(PagesLoadedForAReaderAt(kFarCorner), origin);
}

// A dynamic body 5 mm short of a page's middle gets the window 300 km out that it gets at the origin:
// the ground points keep the body's exact position.
TEST(CpuHeightPages, ABodyWindow300KilometersOutHoldsThePagesItHoldsAtTheOrigin)
{
    const std::vector<PageAddress> origin = BodyWindowAt(0.0);
    ASSERT_EQ(origin.size(), 8u) << "the camera's window and the body's";
    ASSERT_EQ(origin.back(), (PageAddress{0, 0, 2, 2})) << "the body's neighbor on the nearer side";
    EXPECT_EQ(BodyWindowAt(kFarCorner), origin);
}

TEST(CpuHeightPages, AFetchOfTheFinestPageAnswersFinestBeforeTheNextUpdate)
{
    TerrainPages pages(nullptr,
                       HeightPageProfile{64, kDesktopHeightPages.DenseTableWords, 0, kPointWindowCpuBytes, 4u},
                       DesktopSurfacePageProfile());
    PagedTerrainRequest request = PinnedNoiseRequest(NoiseSource(), nullptr, 0);
    request.GpuPages = false;
    const Mathematics::WorldPosition camera{100.0f, 10.0f, 100.0f};
    const Mathematics::Vector3 pick{900.0f, 0.0f, 600.0f};
    pages.Update(1, 1.0f / 60.0f, false, 2);
    for (uint64 frame = 2; frame < 6; ++frame)
    {
        pages.Request(request, {&camera, 1}, PageLevelView{});
        pages.Update(frame, 1.0f / 60.0f, false, 2);
    }
    SurfaceHeightSample sample;
    ASSERT_FALSE(pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration})
                     .SampleHeight(Mathematics::WorldPosition::FromVector3(pick), SurfaceHeightPolicy::RequireFinest, sample));

    ASSERT_TRUE(pages.FetchFinestPage(TerrainHandle{kTerrain, kGeneration}, Mathematics::WorldPosition::FromVector3(pick)));
    ASSERT_TRUE(pages.SurfaceQuery(TerrainHandle{kTerrain, kGeneration})
                    .SampleHeight(Mathematics::WorldPosition::FromVector3(pick), SurfaceHeightPolicy::RequireFinest, sample))
        << "the fetched page answers at once";
    EXPECT_EQ(sample.Level, 0u);
    EXPECT_FALSE(pages.FetchFinestPage(TerrainHandle{kTerrain, kGeneration + 1}, Mathematics::WorldPosition::FromVector3(pick))) << "another terrain";
}

TEST(CpuHeightPages, AnEditCursorReportsTheOverlayRectAndTheWholeFootprintForAMissedStepOrANewSource)
{
    CpuPages cpu(CpuBudget(64ull << 20, 4u));
    const Mathematics::Rect whole = Mathematics::Rect::FromEdges(0.0f, 0.0f, 1024.0f, 1024.0f);
    PlanarHeightfieldEditCursor cursor;
    std::vector<Mathematics::Rect> edits;

    cursor.Reset(EditedQuery(cpu, 0, 0, 0));
    cursor.CollectEdits(EditedQuery(cpu, 7, 3, 0), edits);
    EXPECT_TRUE(edits.empty()) << "a first source is the pages arriving, not an edit";
    cursor.CollectEdits(EditedQuery(cpu, 7, 3, 0), edits);
    EXPECT_TRUE(edits.empty());

    cursor.CollectEdits(EditedQuery(cpu, 7, 4, 3), edits);
    ASSERT_EQ(edits.size(), 1u);
    EXPECT_EQ(edits[0], Mathematics::Rect::FromEdges(9.0f, 19.0f, 31.0f, 41.0f))
        << "every lattice quad touching samples 10..30 x 20..40";

    edits.clear();
    cursor.CollectEdits(EditedQuery(cpu, 7, 6, 5), edits);
    ASSERT_EQ(edits.size(), 1u);
    EXPECT_EQ(edits[0], whole) << "the cursor missed version 5";

    edits.clear();
    cursor.CollectEdits(EditedQuery(cpu, 9, 6, 5), edits);
    ASSERT_EQ(edits.size(), 1u);
    EXPECT_EQ(edits[0], whole) << "a new source changes every height";
}

namespace
{

// A skyline over NoiseShape: 1,000 stations 1 m apart, kept within 5 mrad of the march's line.
constexpr float32 kSkylineDistance = 1000.0f;
constexpr float32 kSkylineStep = 1.0f;
constexpr float32 kSkylineTolerance = 0.005f;
constexpr uint32 kSkylineStations = 1000;

// Updates `cpu`'s stream, `window` wanted, from `frame` on until an Update changes no CPU page;
// returns the next frame.
uint64 SettlePages(CpuPages& cpu, std::span<const PageAddress> window, uint64 frame)
{
    for (uint32 attempt = 0; attempt < 16; ++attempt, ++frame)
    {
        const uint64 before = cpu.Residency.CpuPages(kStream).ChangesEnd();
        cpu.Want(window);
        cpu.Update(frame);
        if (cpu.Residency.CpuPages(kStream).ChangesEnd() == before)
            return frame + 1;
    }
    ADD_FAILURE() << "the CPU pages never settled";
    return frame;
}

float32 SkylineFrom(TerrainSkyline& skyline, const SurfaceHeightQuery& query, const Mathematics::Vector3& eye,
                    float32 dirX = 1.0f, float32 dirZ = 1.0f)
{
    return skyline.Tangent(query, Mathematics::WorldPosition::FromVector3(eye), dirX, dirZ, kSkylineDistance,
                           kSkylineStep, kSkylineTolerance);
}

// A skyline that keeps nothing: the march from scratch.
float32 FreshSkylineFrom(const SurfaceHeightQuery& query, const Mathematics::Vector3& eye)
{
    TerrainSkyline fresh;
    return SkylineFrom(fresh, query, eye);
}

} // namespace

TEST(CpuHeightPages, AnEditCursorOverANewWholeMapAtTheSameAddressStartsThere)
{
    TerrainData map;
    map.Heightfield = Terrain::HeightfieldData(kSamples, kSamples, 0.25f);
    PlanarHeightfieldEditCursor cursor;
    cursor.Reset(SurfaceHeightQuery(map, TerrainHandle{3, 1}, NoiseShape(), 0.0f, 1.0f));

    // The terrain is freed and a new one takes its slot and its address, and is edited.
    map.Heightfield = Terrain::HeightfieldData(kSamples, kSamples, 0.75f);
    map.MarkRegionDirty(4, 4, 8, 8);
    std::vector<Mathematics::Rect> edits;
    cursor.CollectEdits(SurfaceHeightQuery(map, TerrainHandle{3, 2}, NoiseShape(), 0.0f, 1.0f), edits);
    EXPECT_TRUE(edits.empty()) << "a new terrain at the same address read as an edit of the cursor's terrain";
}

TEST(CpuHeightPages, AQueryFarFromTheOriginReadsTheHeightAtThePointNotAtARoundedOne)
{
    // A ramp of slope 1 along X and along Z: the height in meters is the distance from the footprint's
    // west edge plus the distance from its south edge, so a rounding on either axis shows.
    TerrainData map;
    map.Heightfield = Terrain::HeightfieldData(kSamples, kSamples);
    const float32 rampTop = static_cast<float32>(2u * (kSamples - 1u));
    for (uint32 z = 0; z < kSamples; ++z)
        for (uint32 x = 0; x < kSamples; ++x)
            map.Heightfield.SetSample(x, z, static_cast<float32>(x + z) / rampTop);
    constexpr float32 kOrigin = 299488.0f; // a 32-bit float exactly
    PageRequestTerrain shape = NoiseShape();
    const float64 halfX = 0.5 * static_cast<float64>(shape.LatticeSizeX);
    const float64 halfZ = 0.5 * static_cast<float64>(shape.LatticeSizeZ);
    shape.Corner = TerrainCorner(Mathematics::WorldPosition{kOrigin + halfX, 0.0, kOrigin + halfZ}, shape.LatticeSizeX,
                                 shape.LatticeSizeZ);
    const SurfaceHeightQuery query(map, TerrainHandle{1, 1}, shape, 0.0f, rampTop);

    // 300,000.26 m is not a 32-bit float: the nearest one, 300,000.25 m, is 10 mm away.
    const Mathematics::WorldPosition point{300000.26, 0.0, 300000.26};
    SurfaceHeightSample sample;
    ASSERT_TRUE(query.SampleHeight(point, SurfaceHeightPolicy::RequireFinest, sample));
    EXPECT_NEAR(sample.Height, (point.X - kOrigin) + (point.Z - kOrigin), 0.001)
        << "the query read the height at a rounded point";
}

namespace
{

// The tolerance of a query far from the terrain's corner: 1 mm at any distance.
constexpr float64 kFarQueryTolerance = 0.001;

// A zigzag of slope 1 per texel along one axis: level-0 sample i has height i mod 2, so the exact
// height at lattice coordinate c is the distance from c to the nearest even sample.
float64 ZigzagHeight(float64 coordinate)
{
    const float64 texel = std::floor(coordinate);
    const float64 fraction = coordinate - texel;
    return std::fmod(texel, 2.0) == 0.0 ? fraction : 1.0 - fraction;
}

// A thin lattice: `samples` samples over `size` meters along the tested axis (X when alongX, else Z),
// with its minimum corner at `corner` there, and 2 samples over 1 m from 0 along the other axis.
struct ThinLattice
{
    bool AlongX = true;
    uint32 Samples = 0;
    float32 Size = 0.0f;
    float32 Corner = 0.0f;

    uint32 SamplesX() const { return AlongX ? Samples : 2u; }
    uint32 SamplesZ() const { return AlongX ? 2u : Samples; }

    PageRequestTerrain Shape() const
    {
        PageRequestTerrain shape;
        shape.LatticeSizeX = AlongX ? Size : 1.0f;
        shape.LatticeSizeZ = AlongX ? 1.0f : Size;
        const float64 cornerX = AlongX ? Corner : 0.0f;
        const float64 cornerZ = AlongX ? 0.0f : Corner;
        shape.Corner = TerrainCorner(Mathematics::WorldPosition{cornerX + 0.5 * shape.LatticeSizeX, 0.0,
                                                                cornerZ + 0.5 * shape.LatticeSizeZ},
                                     shape.LatticeSizeX, shape.LatticeSizeZ);
        shape.SamplesX = SamplesX();
        shape.SamplesZ = SamplesZ();
        shape.MaxHeight = 1.0f;
        return shape;
    }

    // The world point `offset` meters from the corner along the tested axis, half a meter in on the other.
    Mathematics::WorldPosition PointAt(float64 offset) const
    {
        const float64 along = static_cast<float64>(Corner) + offset;
        return AlongX ? Mathematics::WorldPosition{along, 0.0, 0.5} : Mathematics::WorldPosition{0.5, 0.0, along};
    }

    // The exact height of the zigzag at `point`.
    float64 ExactHeight(const Mathematics::WorldPosition& point) const
    {
        const float64 offset = (AlongX ? point.X : point.Z) - static_cast<float64>(Corner);
        return ZigzagHeight(offset * static_cast<float64>(Samples - 1u) / static_cast<float64>(Size));
    }

    // The zigzag as one heightfield.
    Terrain::HeightfieldData Heightfield() const
    {
        Terrain::HeightfieldData field(SamplesX(), SamplesZ());
        for (uint32 z = 0; z < SamplesZ(); ++z)
            for (uint32 x = 0; x < SamplesX(); ++x)
                field.SetSample(x, z, static_cast<float32>((AlongX ? x : z) % 2u));
        return field;
    }
};

// Asserts that the query reads the zigzag's exact height within 1 mm at `point`, on level 0.
void ExpectExactZigzag(const SurfaceHeightQuery& query, const ThinLattice& lattice,
                       const Mathematics::WorldPosition& point, const char* what)
{
    SurfaceHeightSample sample;
    ASSERT_TRUE(query.SampleHeight(point, SurfaceHeightPolicy::RequireFinest, sample))
        << what << ": no ground at " << point.X << ", " << point.Z;
    EXPECT_EQ(sample.Level, 0u) << what;
    EXPECT_NEAR(sample.Height, lattice.ExactHeight(point), kFarQueryTolerance)
        << what << ": the query read a rounded point at " << point.X << ", " << point.Z;
}

// The level-0 pages of a thin zigzag lattice under the points, each with its neighbor on either side,
// as a stream's CPU page directory: every other page is Missing.
class ThinZigzagPages
{
public:
    ThinZigzagPages(const ThinLattice& lattice, std::span<const float64> offsets)
        : m_Lattice(lattice)
        , m_Levels(PageStreaming::BuildPageStoreLevels(lattice.SamplesX(), lattice.SamplesZ()))
    {
        const uint32 pages = lattice.AlongX ? m_Levels.front().PagesX : m_Levels.front().PagesZ;
        const float64 texelsPerMeter = static_cast<float64>(lattice.Samples - 1u) / static_cast<float64>(lattice.Size);
        for (const float64 offset : offsets)
        {
            const uint32 under = static_cast<uint32>(std::floor(offset * texelsPerMeter)) / PageStreaming::kPageOwnedSamples;
            for (uint32 page = under > 0u ? under - 1u : 0u; page <= std::min(under + 1u, pages - 1u); ++page)
                AddPage(page);
        }
    }

    SurfaceHeightQuery Query() const
    {
        const PageStreaming::CpuPageDirectory directory{&m_Entries, 1u, {}, &m_ChangeCount,
                                                        PageStreaming::PagePayloadBytes(PageStreaming::PageFieldFormat::HeightSteps)};
        return SurfaceHeightQuery(directory, m_Levels, m_Lattice.Shape(), 0.0f, 1.0f, nullptr, SurfaceHeightEdits{});
    }

private:
    void AddPage(uint32 page)
    {
        const PageAddress address{0, 0, m_Lattice.AlongX ? page : 0u, m_Lattice.AlongX ? 0u : page};
        const uint64 key = PageStreaming::CpuPageDirectory::Key(address);
        if (m_Entries.Entry(key) != PageStreaming::CpuPageEntry::Missing)
            return;
        std::vector<uint8>& bytes =
            *m_Bytes.emplace_back(std::make_unique<std::vector<uint8>>(
                PageStreaming::PagePayloadBytes(PageStreaming::PageFieldFormat::HeightSteps)));
        const std::span<float32> samples = PageStreaming::HeightSamples(bytes);
        // Stride sample s of a page is level-0 sample page x kPageOwnedSamples + s - kPageApronSamples, edge-clamped.
        constexpr uint32 kStride = PageStreaming::kPageStrideSamples;
        constexpr int64 kOwned = PageStreaming::kPageOwnedSamples;
        constexpr int64 kApron = PageStreaming::kPageApronSamples;
        for (uint32 row = 0; row < kStride; ++row)
            for (uint32 column = 0; column < kStride; ++column)
            {
                const int64 sampleX = std::clamp<int64>(address.X * kOwned + column - kApron, 0, m_Lattice.SamplesX() - 1);
                const int64 sampleZ = std::clamp<int64>(address.Z * kOwned + row - kApron, 0, m_Lattice.SamplesZ() - 1);
                samples[row * kStride + column] = static_cast<float32>((m_Lattice.AlongX ? sampleX : sampleZ) % 2);
            }
        m_Entries.InsertOrAssign(key, PageStreaming::ResidentEntry(bytes.data()));
    }

    ThinLattice m_Lattice;
    std::vector<PageStreaming::PageStoreLevel> m_Levels;
    PageStreaming::CpuPageEntries m_Entries;
    std::vector<std::unique_ptr<std::vector<uint8>>> m_Bytes;
    uint64 m_ChangeCount = 0;
};

// A 600 km lattice at 1 m, its corner at -300 km: the world origin is at its center.
ThinLattice SixHundredKilometers(bool alongX)
{
    return ThinLattice{alongX, 600001u, 600000.0f, -300000.0f};
}

// Offsets from the corner at 400 km, 600 km and 300 km: world 99,999.26 m, 299,999.26 m and -0.74 m.
constexpr std::array<float64, 3> kFarOffsets = {399999.26, 599999.26, 299999.26};

} // namespace

TEST(CpuHeightPages, AWholeMapQuery300To600KmFromTheCornerReadsTheExactHeightOnEachAxis)
{
    for (const bool alongX : {true, false})
    {
        const ThinLattice lattice = SixHundredKilometers(alongX);
        TerrainData map;
        map.Heightfield = lattice.Heightfield();
        const SurfaceHeightQuery query(map, TerrainHandle{1, 1}, lattice.Shape(), 0.0f, 1.0f);
        for (const float64 offset : kFarOffsets)
            ExpectExactZigzag(query, lattice, lattice.PointAt(offset), alongX ? "along X" : "along Z");
    }
}

TEST(CpuHeightPages, APagedQuery300To600KmFromTheCornerReadsTheExactHeightAtPageEdgesAndTheFarEdge)
{
    // Texel 128,000 starts level-0 page 1,000; page 4,687 is the last; texel 600,000 is the far edge.
    const std::array<float64, 8> offsets = {kFarOffsets[0], kFarOffsets[1], kFarOffsets[2], 128000.26,
                                            127999.74,      599950.26,      599999.74,      600000.0};
    for (const bool alongX : {true, false})
    {
        const ThinLattice lattice = SixHundredKilometers(alongX);
        const ThinZigzagPages pages(lattice, offsets);
        const SurfaceHeightQuery query = pages.Query();
        for (const float64 offset : offsets)
            ExpectExactZigzag(query, lattice, lattice.PointAt(offset), alongX ? "along X" : "along Z");
    }
}

TEST(CpuHeightPages, TheQuerysLatticeIsTheDrawnSizeWhenTheTexelTimesTheSamplesIsShorter)
{
    // The 32-bit texel times the samples falls one 32-bit step short of the size the GPU draws.
    const ThinLattice lattice{true, 533921u, 536482.0f, 0.0f};
    const float32 product = static_cast<float32>(lattice.Samples - 1u) * (lattice.Size / static_cast<float32>(lattice.Samples - 1u));
    ASSERT_LT(product, lattice.Size) << "the premise: the 32-bit product is short of the drawn size";
    TerrainData map;
    map.Heightfield = lattice.Heightfield();
    const SurfaceHeightQuery query(map, TerrainHandle{1, 1}, lattice.Shape(), 0.0f, 1.0f);
    const Mathematics::WorldPosition strip = lattice.PointAt(static_cast<float64>(lattice.Size) - 0.01);
    EXPECT_TRUE(query.ContainsXZ(strip)) << "the drawn ground's far strip has no CPU ground";
    ExpectExactZigzag(query, lattice, strip, "the far strip");
}

TEST(CpuHeightPages, TheQuerysLatticeIsTheDrawnSizeWhenTheTexelTimesTheSamplesIsLonger)
{
    // The 32-bit texel times the samples reaches one 32-bit step past the size the GPU draws.
    const ThinLattice lattice{true, 637995u, 790638.9375f, 0.0f};
    const float32 product = static_cast<float32>(lattice.Samples - 1u) * (lattice.Size / static_cast<float32>(lattice.Samples - 1u));
    ASSERT_GT(product, lattice.Size) << "the premise: the 32-bit product is past the drawn size";
    TerrainData map;
    map.Heightfield = lattice.Heightfield();
    const SurfaceHeightQuery query(map, TerrainHandle{1, 1}, lattice.Shape(), 0.0f, 1.0f);
    ExpectExactZigzag(query, lattice, lattice.PointAt(static_cast<float64>(lattice.Size)), "the far edge");
    ExpectExactZigzag(query, lattice, lattice.PointAt(0.5 * static_cast<float64>(lattice.Size)), "the center");
}

TEST(CpuHeightPages, AFetchFarFromTheOriginLoadsThePageTheSampleReads)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    {
        TerrainService& service = TerrainService::Get();
        constexpr float32 kHeightScale = 128.0f;
        TerrainECS::Test::PagedTiledTerrain paged = TerrainECS::Test::CreatePagedTiledTerrain(service, 2048.0f, 1024.0f, kHeightScale);
        paged.Request.GpuPages = false; // only the CPU windows want level 0: the GPU fetches none there
        // The corner at 299,488 m, a 32-bit float exactly, where a 32-bit world value has a step of 1/32 m.
        constexpr float32 kCornerX = 299488.0f;
        TiledTerrainData& tiled = *service.GetTiledTerrainData(paged.Tiled);
        Components::WorldTransform transform{};
        transform.Position.X = kCornerX + 0.5 * static_cast<float64>(paged.Component.SizeX);
        transform.Position.Z = 0.5 * static_cast<float64>(paged.Component.SizeZ);
        tiled.SetCorner(paged.Component, transform);
        paged.Request.Shape.Corner = tiled.Corner();
        const float32 cornerZ = paged.Request.Shape.Corner.Float32Z();
        ASSERT_TRUE(TerrainECS::Test::StreamPagesUntilTheCameraPageLands(
            service, paged, Mathematics::Vector3(kCornerX + 1500.0f, 50.0f, cornerZ + 301.5f)));
        ECS::World world;
        AddTerrainEntity(world, paged.Component, 0.0f, 0.0f, 0.0f);

        // 127.99 m from the corner, below the edge between level-0 pages 0 and 1: as a 32-bit world value
        // it is 299,616.0 m, the edge itself, whose page is page 1.
        const Mathematics::WorldPosition point{299615.99, 0.0, static_cast<float64>(cornerZ) + 301.5};
        const SurfaceHeightQuery query = ResolveSurfaceHeightQuery(world, point);
        SurfaceHeightSample sample;
        ASSERT_TRUE(query.SampleHeight(point, SurfaceHeightPolicy::AcceptCoarse, sample));
        ASSERT_EQ(sample.Detail, SurfaceHeightDetail::Coarse) << "the premise: page 0 is outside every CPU window";

        const FinestSurfaceHeightRead read = SampleFinestSurfaceHeight(world, point, query, sample);
        EXPECT_TRUE(read.Sampled);
        EXPECT_TRUE(read.Fetched);
        EXPECT_EQ(sample.Detail, SurfaceHeightDetail::Finest) << "the fetch loaded another page than the sample reads";
        EXPECT_EQ(sample.Level, 0u);
    }
    TerrainService::Shutdown();
}

TEST(CpuHeightPages, ASkylineSamplesNothingWhileItsEyeTheSunAndThePagesStayPut)
{
    CpuPages cpu(kRoomyBudget);
    cpu.Configure(NoiseSource(), PageStreaming::BuildPageStoreLevels(kSamples, kSamples), kFirstPinned);
    const std::vector<PageAddress> window = WindowAround(100.0f, 100.0f);
    uint64 frame = SettlePages(cpu, window, 1);

    TerrainSkyline skyline;
    const Mathematics::Vector3 eye{100.0f, 0.5f, 100.0f};
    const float32 first = SkylineFrom(skyline, cpu.Query(NoiseShape()), eye);
    EXPECT_EQ(skyline.LastSampleCount(), kSkylineStations) << "the first answer marches every station";
    ASSERT_NE(first, TerrainSkyline::kNoSkyline);

    cpu.Want(window);
    cpu.Update(frame++);
    EXPECT_EQ(SkylineFrom(skyline, cpu.Query(NoiseShape()), eye), first);
    EXPECT_EQ(skyline.LastSampleCount(), 0u) << "nothing moved and no page changed";

    const Mathematics::Vector3 raised{100.0f, 1.5f, 100.0f};
    const float32 fromRaised = SkylineFrom(skyline, cpu.Query(NoiseShape()), raised);
    EXPECT_EQ(skyline.LastSampleCount(), 0u) << "a height change of the eye costs no sample";
    EXPECT_LT(fromRaised, first);
    EXPECT_EQ(fromRaised, FreshSkylineFrom(cpu.Query(NoiseShape()), raised));
}

TEST(CpuHeightPages, APageThatLandsUnderASkylineResamplesOnlyTheStationsOverIt)
{
    CpuPages cpu(kRoomyBudget);
    cpu.Configure(NoiseSource(), PageStreaming::BuildPageStoreLevels(kSamples, kSamples), kFirstPinned);
    uint64 frame = SettlePages(cpu, WindowAround(100.0f, 100.0f), 1);

    TerrainSkyline skyline;
    const Mathematics::Vector3 eye{100.0f, 0.5f, 100.0f};
    SkylineFrom(skyline, cpu.Query(NoiseShape()), eye);

    // The finest pages around (500, 500), on the march's line, land.
    SettlePages(cpu, WindowAround(500.0f, 500.0f), frame);
    const float32 tangent = SkylineFrom(skyline, cpu.Query(NoiseShape()), eye);
    EXPECT_GT(skyline.LastSampleCount(), 0u) << "the landed pages' stations kept their coarse heights";
    EXPECT_LT(skyline.LastSampleCount(), kSkylineStations / 2u) << "stations away from the landed pages resampled";
    EXPECT_EQ(tangent, FreshSkylineFrom(cpu.Query(NoiseShape()), eye));
}

TEST(CpuHeightPages, ASkylineResamplesTheRingsItsEyeLeftAndEveryStationWhenTheSunTurns)
{
    CpuPages cpu(kRoomyBudget);
    cpu.Configure(NoiseSource(), PageStreaming::BuildPageStoreLevels(kSamples, kSamples), kFirstPinned);
    SettlePages(cpu, WindowAround(100.0f, 100.0f), 1);
    const SurfaceHeightQuery query = cpu.Query(NoiseShape());

    TerrainSkyline skyline;
    SkylineFrom(skyline, query, {100.0f, 0.5f, 100.0f});

    // 0.5 m is past the tolerance of rings 0 to 6 (nearest stations 1 to 64 m: 5 to 320 mm) and
    // inside it for rings 7 to 9 (nearest 128 m and farther: 640 mm and more).
    SkylineFrom(skyline, query, {100.5f, 0.5f, 100.0f});
    EXPECT_EQ(skyline.LastSampleCount(), 127u) << "the stations nearer than 128 m";
    SkylineFrom(skyline, query, {100.5f, 0.5f, 100.0f});
    EXPECT_EQ(skyline.LastSampleCount(), 0u);

    // The sun's azimuth turns from the diagonal by twice the tolerance.
    const float32 azimuth = std::atan2(1.0f, 1.0f) + 2.0f * kSkylineTolerance;
    SkylineFrom(skyline, query, {100.5f, 0.5f, 100.0f}, std::cos(azimuth), std::sin(azimuth));
    EXPECT_EQ(skyline.LastSampleCount(), kSkylineStations);

    SkylineFrom(skyline, query, {120.0f, 0.5f, 100.0f}, std::cos(azimuth), std::sin(azimuth));
    EXPECT_EQ(skyline.LastSampleCount(), kSkylineStations) << "20 m is past every ring's tolerance";
}

TEST(CpuHeightPages, ASkylineOverARestartedStreamResamplesEveryStation)
{
    CpuPages cpu(kRoomyBudget);
    cpu.Configure(NoiseSource(), PageStreaming::BuildPageStoreLevels(kSamples, kSamples), kFirstPinned);
    uint64 frame = SettlePages(cpu, WindowAround(100.0f, 100.0f), 1);
    TerrainSkyline skyline;
    const Mathematics::Vector3 eye{100.0f, 0.5f, 100.0f};
    SkylineFrom(skyline, cpu.Query(NoiseShape()), eye);

    std::vector<Mathematics::Rect> changed;
    const SurfaceHeightPageStamp before = cpu.Query(NoiseShape()).PageStamp();
    cpu.Configure(NoiseSource(), PageStreaming::BuildPageStoreLevels(kSamples, kSamples), kFirstPinned);
    SettlePages(cpu, WindowAround(100.0f, 100.0f), frame);
    EXPECT_FALSE(cpu.Query(NoiseShape()).CollectPageChanges(before, changed)) << "the record restarted with the stream";
    SkylineFrom(skyline, cpu.Query(NoiseShape()), eye);
    EXPECT_EQ(skyline.LastSampleCount(), kSkylineStations);
}

TEST(CpuHeightPages, ASkylineOverANewWholeMapAtTheSameAddressResamplesEveryStation)
{
    TerrainData map;
    map.Heightfield = Terrain::HeightfieldData(kSamples, kSamples, 0.25f);
    TerrainSkyline skyline;
    const Mathematics::Vector3 eye{100.0f, 0.5f, 100.0f};
    SkylineFrom(skyline, SurfaceHeightQuery(map, TerrainHandle{3, 1}, NoiseShape(), 0.0f, 1.0f), eye);

    // The terrain is freed and a new one takes its slot and its address, with other heights.
    map.Heightfield = Terrain::HeightfieldData(kSamples, kSamples, 0.75f);
    const SurfaceHeightQuery rebuilt(map, TerrainHandle{3, 2}, NoiseShape(), 0.0f, 1.0f);
    EXPECT_EQ(SkylineFrom(skyline, rebuilt, eye), FreshSkylineFrom(rebuilt, eye));
    EXPECT_EQ(skyline.LastSampleCount(), kSkylineStations) << "another terrain at the same address";
}

TEST(CpuHeightPages, AQueryHeldAcrossAFetchReportsTheFetchedPageAmongItsChanges)
{
    CpuPages cpu(kRoomyBudget);
    cpu.Configure(NoiseSource(), PageStreaming::BuildPageStoreLevels(kSamples, kSamples), kFirstPinned);
    SettlePages(cpu, WindowAround(100.0f, 100.0f), 1);
    const SurfaceHeightQuery query = cpu.Query(NoiseShape());
    const SurfaceHeightPageStamp before = query.PageStamp();

    // A pick far from every window fetches its finest page between two Updates.
    ASSERT_TRUE(cpu.Residency.FetchCpuPage(kStream, WindowAround(900.0f, 600.0f).front()));
    std::vector<Mathematics::Rect> changed;
    ASSERT_TRUE(query.CollectPageChanges(before, changed));
    EXPECT_GT(query.PageStamp().Change, before.Change) << "the held query's place did not move with the fetch";
    const bool covered = std::any_of(changed.begin(), changed.end(), [](const Mathematics::Rect& rect) {
        return rect.X <= 900.0f && rect.Right() >= 900.0f && rect.Y <= 600.0f && rect.Bottom() >= 600.0f;
    });
    EXPECT_TRUE(covered) << "the held query does not report the page the fetch landed";
}

TEST(CpuHeightPages, ASkylineWhosePageRecordNoLongerReachesBackResamplesEveryStation)
{
    // A budget of one page: each frame the window moves, its pages land and the pages it left are dropped.
    CpuPages cpu(CpuBudget(static_cast<uint64>(PageStreaming::kPageSampleCount) * sizeof(float32), 4u));
    cpu.Configure(NoiseSource(), PageStreaming::BuildPageStoreLevels(kSamples, kSamples), kFirstPinned);
    const std::vector<PageAddress> nearWindow = WindowAround(200.0f, 200.0f);
    const std::vector<PageAddress> farWindow = WindowAround(700.0f, 700.0f);
    uint64 frame = SettlePages(cpu, nearWindow, 1);
    TerrainSkyline skyline;
    const Mathematics::Vector3 eye{100.0f, 0.5f, 100.0f};
    SkylineFrom(skyline, cpu.Query(NoiseShape()), eye);
    const SurfaceHeightPageStamp stamp = cpu.Query(NoiseShape()).PageStamp();

    // The record keeps the latest changes only: move the window until it has dropped the skyline's place.
    const std::size_t record = cpu.Residency.CpuPages(kStream).Changes.size();
    ASSERT_GT(record, 0u);
    bool far = true;
    for (; cpu.Query(NoiseShape()).PageStamp().Change - stamp.Change <= record && frame < 4u * record; far = !far)
    {
        cpu.Want(far ? farWindow : nearWindow);
        cpu.Update(frame++);
    }
    std::vector<Mathematics::Rect> changed;
    EXPECT_FALSE(cpu.Query(NoiseShape()).CollectPageChanges(stamp, changed));
    EXPECT_EQ(SkylineFrom(skyline, cpu.Query(NoiseShape()), eye), FreshSkylineFrom(cpu.Query(NoiseShape()), eye));
    EXPECT_EQ(skyline.LastSampleCount(), kSkylineStations) << "a change it can no longer read may be under any station";

    // Past the wrap the record still names the latest changes: a move to a third window reports its
    // pages, and resamples only their stations and those of the window it left.
    const SurfaceHeightPageStamp beforeMove = cpu.Query(NoiseShape()).PageStamp();
    cpu.Want(WindowAround(500.0f, 500.0f));
    cpu.Update(frame++);
    changed.clear();
    ASSERT_TRUE(cpu.Query(NoiseShape()).CollectPageChanges(beforeMove, changed));
    EXPECT_TRUE(std::any_of(changed.begin(), changed.end(), [](const Mathematics::Rect& rect) {
        return rect.X <= 500.0f && rect.Right() >= 500.0f && rect.Y <= 500.0f && rect.Bottom() >= 500.0f;
    })) << "the record read past its wrap does not name the pages that landed";
    EXPECT_EQ(SkylineFrom(skyline, cpu.Query(NoiseShape()), eye), FreshSkylineFrom(cpu.Query(NoiseShape()), eye));
    EXPECT_GT(skyline.LastSampleCount(), 0u) << "the moved window's stations kept their old heights";
    EXPECT_LT(skyline.LastSampleCount(), kSkylineStations);
}

namespace
{

// A plane 327,680 m along X and 320 m along Z with 40 m texels, and a zigzag of slope 1 along X:
// sample i has height (i mod 2) x 40 m, so a station that rounds reads another height.
constexpr uint32 kSlopeSamplesX = 8193;
constexpr uint32 kSlopeSamplesZ = 9;
constexpr float32 kSlopeTexel = 40.0f;

Terrain::HeightfieldData SlopeHeightfield()
{
    Terrain::HeightfieldData field(kSlopeSamplesX, kSlopeSamplesZ);
    for (uint32 z = 0; z < kSlopeSamplesZ; ++z)
        for (uint32 x = 0; x < kSlopeSamplesX; ++x)
            field.SetSample(x, z, static_cast<float32>(x % 2u));
    return field;
}

// The slope's query with its minimum corner at (cornerX, cornerZ).
SurfaceHeightQuery SlopeQuery(const TerrainData& map, float32 cornerX, float32 cornerZ)
{
    PageRequestTerrain shape;
    shape.LatticeSizeX = kSlopeTexel * static_cast<float32>(kSlopeSamplesX - 1u);
    shape.LatticeSizeZ = kSlopeTexel * static_cast<float32>(kSlopeSamplesZ - 1u);
    const Mathematics::WorldPosition center{cornerX + 0.5 * shape.LatticeSizeX, 0.0, cornerZ + 0.5 * shape.LatticeSizeZ};
    shape.Corner = TerrainCorner(center, shape.LatticeSizeX, shape.LatticeSizeZ);
    shape.SamplesX = kSlopeSamplesX;
    shape.SamplesZ = kSlopeSamplesZ;
    shape.MaxHeight = kSlopeTexel;
    return SurfaceHeightQuery(map, TerrainHandle{1, 1}, shape, 0.0f, kSlopeTexel);
}

// The skyline over the slope along the azimuth (dirX, dirZ), with `stations` stations one texel apart, each
// at its exact place from `anchor` and seen from `eye`. Both points are relative to the corner.
float64 ExactSlopeSkyline(const Mathematics::Vector3F64& anchor, const Mathematics::Vector3F64& eye, float32 dirX,
                          float32 dirZ, uint32 stations)
{
    const float32 length = std::sqrt(dirX * dirX + dirZ * dirZ);
    const float64 unitX = static_cast<float64>(dirX / length);
    const float64 unitZ = static_cast<float64>(dirZ / length);
    float64 best = TerrainSkyline::kNoSkyline;
    for (uint32 station = 0; station < stations; ++station)
    {
        const float64 distance = static_cast<float64>(station + 1u) * kSlopeTexel;
        const float64 x = anchor.X + unitX * distance;
        const float64 z = anchor.Z + unitZ * distance;
        const float64 height = kSlopeTexel * ZigzagHeight(x / kSlopeTexel);
        best = std::max(best, (height - eye.Y) / std::hypot(x - eye.X, z - eye.Z));
    }
    return best;
}

} // namespace

// The same skyline on a slope, the eye 300 km from the terrain's corner, with the terrain placed once
// so that the eye is 300 km from the world origin and once so that it is at the world origin. Both
// read the tangent of the exact stations, so they read the same tangent, also after the eye moves.
TEST(CpuHeightPages, ASkylineOnASlope300KilometersFromTheCornerReadsTheTangentItReadsAtTheOrigin)
{
    // The eye, relative to the corner. Ten stations 40 m apart (the 1 m step floors to the lattice)
    // along an azimuth that puts each station between two 32-bit values 300 km out.
    const Mathematics::Vector3F64 eyeFromCorner(300005.25, 0.0, 20.25);
    constexpr float32 kDirX = 1.0f;
    constexpr float32 kDirZ = 0.4f;
    constexpr uint32 kStations = 10;
    constexpr float32 kMaxDistance = kSlopeTexel * static_cast<float32>(kStations);
    // 1 mm of height at the nearest station.
    constexpr float64 kTangentTolerance = kFarQueryTolerance / kSlopeTexel;
    const float64 exact = ExactSlopeSkyline(eyeFromCorner, eyeFromCorner, kDirX, kDirZ, kStations);
    // Less than the nearest ring's tolerance (5 mrad x 40 m = 0.2 m), so every station is kept; 300 km out
    // a 32-bit float does not hold the moved eye.
    const Mathematics::Vector3 eyeMove(0.1f, 0.0f, 0.0f);
    const float64 exactMoved = ExactSlopeSkyline(eyeFromCorner, eyeFromCorner + Mathematics::Vector3F64(eyeMove), kDirX,
                                                 kDirZ, kStations);

    struct Placement
    {
        const char* Name;
        float32 CornerX;
        float32 CornerZ;
    };
    const Placement placements[] = {{"300 km from the world origin", 0.0f, 300000.0f},
                                    {"at the world origin", -300000.0f, -20.0f}};
    TerrainData map;
    map.Heightfield = SlopeHeightfield();
    float32 tangents[2] = {};
    for (int arm = 0; arm < 2; ++arm)
    {
        const Placement& placement = placements[arm];
        const Mathematics::WorldPosition eye{placement.CornerX + eyeFromCorner.X, eyeFromCorner.Y,
                                             placement.CornerZ + eyeFromCorner.Z};
        const SurfaceHeightQuery query = SlopeQuery(map, placement.CornerX, placement.CornerZ);
        TerrainSkyline skyline;
        tangents[arm] = skyline.Tangent(query, eye, kDirX, kDirZ, kMaxDistance, 1.0f, kSkylineTolerance);
        EXPECT_EQ(skyline.LastSampleCount(), kStations) << placement.Name;
        EXPECT_NEAR(tangents[arm], exact, kTangentTolerance) << placement.Name;

        const float32 moved = skyline.Tangent(query, eye + eyeMove, kDirX, kDirZ, kMaxDistance, 1.0f, kSkylineTolerance);
        EXPECT_EQ(skyline.LastSampleCount(), 0u) << placement.Name;
        EXPECT_NEAR(moved, exactMoved, kTangentTolerance) << placement.Name << ", the eye moved";
    }
    EXPECT_NEAR(tangents[0], tangents[1], kTangentTolerance);
}

// A skyline 300 km from the world origin over a lattice whose spacing (0.3 m) is not a whole number of
// 32-bit steps there. An edit's right edge rounds 12.5 mm inside its true place, and the nearest station
// lies 5 mm inside the true edge: the edit changes the station's height, so the station is sampled again.
TEST(CpuHeightPages, ASkylineResamplesAStationJustInsideAnEditsEdge300KilometersFromTheOrigin)
{
    constexpr uint32 kSamplesX = 33;
    constexpr uint32 kSamplesZ = 3;
    constexpr float32 kSpacing = 0.3f;
    PageRequestTerrain shape;
    shape.LatticeSizeX = kSpacing * static_cast<float32>(kSamplesX - 1u);
    shape.LatticeSizeZ = kSpacing * static_cast<float32>(kSamplesZ - 1u);
    // The corner at (300,000, 0): a center half the lattice from it, whose 32-bit corner is the corner too.
    const Mathematics::WorldPosition center{300000.0 + 0.5 * shape.LatticeSizeX, 0.0, 0.5 * shape.LatticeSizeZ};
    shape.Corner = TerrainCorner(center, shape.LatticeSizeX, shape.LatticeSizeZ);
    shape.SamplesX = kSamplesX;
    shape.SamplesZ = kSamplesZ;
    shape.MaxHeight = 1.0f;
    TerrainData map;
    map.Heightfield = Terrain::HeightfieldData(kSamplesX, kSamplesZ, 0.0f);
    const SurfaceHeightQuery query(map, TerrainHandle{1, 1}, shape, 0.0f, 1.0f);

    // Stations 1 m apart along +X; the nearest at x = 300,002.695 m, the edit's true edge at 300,002.7 m.
    const Mathematics::WorldPosition eye{300001.695, 0.0, 0.3};
    constexpr float32 kMaxDistance = 4.0f;
    TerrainSkyline skyline;
    skyline.Tangent(query, eye, 1.0f, 0.0f, kMaxDistance, 1.0f, kSkylineTolerance);
    ASSERT_EQ(skyline.LastSampleCount(), 4u);

    // Samples 1..8 rise by 1 m: every quad from x = 300,000 m to x = 300,002.7 m changes.
    for (uint32 z = 0; z < kSamplesZ; ++z)
        for (uint32 x = 1; x < 9; ++x)
            map.Heightfield.SetSample(x, z, 1.0f);
    map.MarkRegionDirty(1, 0, 9, static_cast<int32>(kSamplesZ));
    const float32 tangent = skyline.Tangent(query, eye, 1.0f, 0.0f, kMaxDistance, 1.0f, kSkylineTolerance);
    EXPECT_EQ(skyline.LastSampleCount(), 1u) << "the station inside the edit kept its old height";

    TerrainSkyline fresh;
    const float32 freshTangent = fresh.Tangent(query, eye, 1.0f, 0.0f, kMaxDistance, 1.0f, kSkylineTolerance);
    ASSERT_GT(freshTangent, 0.0f) << "the edit does not reach the nearest station";
    EXPECT_EQ(tangent, freshTangent);
}

TEST(CpuHeightPages, ARecordExactlyFullReportsEveryChangeItHoldsAndNoReaderOneChangeOlder)
{
    CpuPages cpu(kRoomyBudget);
    cpu.Configure(NoiseSource(), PageStreaming::BuildPageStoreLevels(kSamples, kSamples), kFirstPinned);
    SettlePages(cpu, WindowAround(100.0f, 100.0f), 1);
    // A ring of four changes that has wrapped: changes 6 to 9 are in it, change 5 is overwritten.
    PageStreaming::CpuPageDirectory directory = cpu.Residency.CpuPages(kStream);
    const PageAddress page = WindowAround(700.0f, 700.0f).front();
    const std::array<PageAddress, 4> ring{page, page, page, page};
    const uint64 changeCount = 10u;
    directory.Changes = ring;
    directory.ChangeCount = &changeCount;
    const SurfaceHeightQuery query(directory, cpu.Levels, NoiseShape(), 0.0f, 1.0f, nullptr, SurfaceHeightEdits{});

    std::vector<Mathematics::Rect> changed;
    ASSERT_TRUE(query.CollectPageChanges({directory.Epoch, changeCount - ring.size()}, changed))
        << "a reader as far behind as the ring holds reads every change";
    EXPECT_EQ(changed.size(), ring.size());
    changed.clear();
    EXPECT_FALSE(query.CollectPageChanges({directory.Epoch, changeCount - ring.size() - 1u}, changed))
        << "a reader one change further behind would miss the overwritten change";
}

// The island scene's three terrains: a planet around the origin, a planar terrain away from the
// origin and the island at the origin. The query at a point on the island reads the island, in
// whatever order the world stores the terrains.
TEST(SurfaceHeightTerrain, ThePointPicksTheTerrainUnderItInEveryStorageOrder)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    const Mathematics::Vector3 onIsland(10.0f, 0.0f, -20.0f);
    for (const bool islandFirst : {false, true})
    {
        ECS::World world;
        ECS::EntityHandle island;
        if (islandFirst)
            island = AddPlanarTerrain(world, 512.0f, 0.0f, 0.0f);
        AddPlanet(world, 2000.0f);
        AddPlanarTerrain(world, 256.0f, 700.0f, 0.0f);
        if (!islandFirst)
            island = AddPlanarTerrain(world, 512.0f, 0.0f, 0.0f);

        EXPECT_EQ(FindSurfaceHeightTerrain(world, Mathematics::WorldPosition::FromVector3(onIsland)).Terrain, world.GetComponent<Components::Terrain>(island))
            << "island first: " << islandFirst;
        const SurfaceHeightQuery query = ResolveSurfaceHeightQuery(world, Mathematics::WorldPosition::FromVector3(onIsland));
        ASSERT_TRUE(query.IsValid()) << "island first: " << islandFirst;
        EXPECT_DOUBLE_EQ(query.FootprintOriginX(), -256.0);
        EXPECT_FLOAT_EQ(query.FootprintSizeX(), 512.0f);
    }
    TerrainService::Shutdown();
}

// Two 2 km planets, one at the origin and one whose entity stands at (8192, 0, -4096): a point on the far planet's
// sphere, and a point 1 mm above it, find the far planet in either storage order. Each planet's distance to a point
// is measured from its entity.
TEST(SurfaceHeightTerrain, APointOnAPlanetAwayFromTheOriginFindsThatPlanet)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    constexpr float32 kRadius = 2000.0f;
    const Mathematics::WorldPosition farCenter{8192.0, 0.0, -4096.0};
    Components::Terrain planet;
    planet.Domain = Components::TerrainDomain::Spherical;
    planet.PlanetRadius = kRadius;
    for (const bool farFirst : {false, true})
    {
        ECS::World world;
        ECS::EntityHandle farPlanet;
        if (farFirst)
            farPlanet = AddTerrainEntity(world, planet, 8192.0f, 0.0f, -4096.0f);
        AddTerrainEntity(world, planet, 0.0f, 0.0f, 0.0f);
        if (!farFirst)
            farPlanet = AddTerrainEntity(world, planet, 8192.0f, 0.0f, -4096.0f);
        for (const float64 above : {0.0, 1.0e-3})
        {
            const Mathematics::WorldPosition point = farCenter + Mathematics::Vector3F64(0.0, kRadius + above, 0.0);
            EXPECT_EQ(FindSurfaceHeightTerrain(world, point).Entity, farPlanet)
                << "far planet first: " << farFirst << ", " << above << " m above its ground";
        }
    }
    TerrainService::Shutdown();
}

// A point 144 m beside a 512 m planar terrain, with a 2 km planet 10 km away: the planar terrain's surface is the
// nearest at any distance, while the covering answer stays the planet, the only terrain that covers the point.
// Without the planet nothing covers the point and the planar terrain is still the nearest.
TEST(SurfaceHeightTerrain, ATerrainBesideThePointIsTheNearestWhileTheCoveringAnswerKeepsItsTerrain)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    const Mathematics::WorldPosition beside{400.0, 300.0, 0.0};
    Components::Terrain planet;
    planet.Domain = Components::TerrainDomain::Spherical;
    planet.PlanetRadius = 2000.0f;
    for (const bool withPlanet : {true, false})
    {
        ECS::World world;
        const ECS::EntityHandle island = AddPlanarTerrain(world, 512.0f, 0.0f, 0.0f);
        const ECS::EntityHandle farPlanet =
            withPlanet ? AddTerrainEntity(world, planet, 0.0f, 150.0f, -10000.0f) : ECS::EntityHandle{};
        const SurfaceTerrainsAt found = FindSurfaceTerrainsAt(world, beside);
        EXPECT_EQ(found.Nearest.Entity, island) << "with the planet: " << withPlanet;
        EXPECT_EQ(found.Covering.Entity, farPlanet) << "with the planet: " << withPlanet;
        EXPECT_EQ(FindSurfaceHeightTerrain(world, beside).Entity, found.Covering.Entity) << "with the planet: " << withPlanet;
    }
    TerrainService::Shutdown();
}

// With no terrain service a planet still counts for the nearest surface; a planar terrain and the covering answer
// need the service.
TEST(SurfaceHeightTerrain, WithNoTerrainServiceOnlyAPlanetIsTheNearest)
{
    if (TerrainService::TryGet())
        TerrainService::Shutdown();
    ECS::World world;
    Components::Terrain planet;
    planet.Domain = Components::TerrainDomain::Spherical;
    planet.PlanetRadius = 2000.0f;
    const ECS::EntityHandle onlyPlanet = AddTerrainEntity(world, planet, 0.0f, 0.0f, 0.0f);
    const SurfaceTerrainsAt found = FindSurfaceTerrainsAt(world, Mathematics::WorldPosition{0.0, 2010.0, 0.0});
    EXPECT_EQ(found.Nearest.Entity, onlyPlanet);
    EXPECT_EQ(found.Covering.Terrain, nullptr);
}

// A whole-map terrain of 256 m on 33 samples whose height is the distance from its west edge (a ramp
// of slope 1 along X): at 300 km from the origin the query reads the same heights at the same
// offsets from the exact corner as at the origin, and its footprint corner is the exact corner.
TEST(SurfaceHeightTerrain, AWholeMapTerrain300KilometersOutReadsTheHeightsItReadsAtTheOrigin)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    {
        constexpr float32 kSize = 256.0f;
        Terrain::TerrainConfig config;
        config.HeightmapWidth = config.HeightmapHeight = 33;
        config.WorldSizeX = config.WorldSizeZ = kSize;
        const TerrainHandle handle = TerrainService::Get().CreateTerrain(config);
        TerrainData* data = TerrainService::Get().GetTerrainData(handle);
        ASSERT_NE(data, nullptr);
        for (uint32 z = 0; z < 33u; ++z)
            for (uint32 x = 0; x < 33u; ++x)
                data->Heightfield.SetSample(x, z, static_cast<float32>(x) / 32.0f);
        Components::Terrain terrain;
        terrain.SizeX = terrain.SizeZ = kSize;
        terrain.HeightScale = kSize;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;

        // 300,000.01 m is not a 32-bit float: the nearest one, 300,000.0 m, is 10 mm away.
        for (const float64 cornerX : {0.01, 300000.01})
        {
            Components::WorldTransform transform;
            transform.Position.X = cornerX + 0.5 * kSize;
            transform.Position.Z = 0.5 * kSize;
            const SurfaceHeightQuery query = TerrainService::Get().SurfaceQuery(terrain, transform);
            ASSERT_TRUE(query.IsValid());
            EXPECT_NEAR(query.FootprintOriginX(), cornerX, 1.0e-6) << "corner " << cornerX;
            for (const float64 offset : {0.26, 100.26, 255.74})
            {
                SurfaceHeightSample sample;
                ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition{cornerX + offset, 0.0, 100.0},
                                               SurfaceHeightPolicy::RequireFinest, sample));
                EXPECT_NEAR(sample.Height, offset, 0.001) << "corner " << cornerX << ", offset " << offset;
            }
        }
    }
    TerrainService::Shutdown();
}

// The extraction publishes each view's terrain skyline to the sun glare, marched from the eye along
// the sun's azimuth. A ridge on +X hides a low sun on +X and does not hide the same sun on -X, while
// the camera looks along +Z in both cases.
TEST(SunGlareSkylinePublish, TheSkylineIsMarchedAlongTheSunsAzimuthNotTheCameras)
{
    using Engine::Renderer::RenderServices;
    using Engine::Renderer::SkyRenderFeature;
    using Engine::Renderer::SunGlareRenderFeature;
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    {
        ECS::World world;
        // 256 m on 33 samples, 8 m apart. Columns 21 to 25 (x = 40 m to 72 m) rise to 64 m.
        const ECS::EntityHandle entity = AddPlanarTerrain(world, 256.0f, 0.0f, 0.0f);
        const Components::Terrain* terrain = world.GetComponent<Components::Terrain>(entity);
        TerrainData* data =
            TerrainService::Get().GetTerrainData(TerrainHandle{terrain->TerrainDataHandle, terrain->TerrainDataGeneration});
        ASSERT_NE(data, nullptr);
        for (uint32 z = 0; z < data->Heightfield.GetHeight(); ++z)
            for (uint32 x = 21; x <= 25; ++x)
                data->Heightfield.SetSample(x, z, 0.25f);

        RenderServices services;
        SunGlareRenderFeature& glare = services.EnsureFeature<SunGlareRenderFeature>();
        SkyRenderFeature& sky = services.EnsureFeature<SkyRenderFeature>();
        const Rendering::CameraId camera = services.Views().AllocateCamera("Skyline.Camera");
        const Rendering::ViewId view = services.Views().AllocateView("Skyline.View", camera);
        const Mathematics::Vector3 eye{0.0f, 2.0f, 0.0f};
        Rendering::CameraData cameraData{};
        cameraData.view = Mathematics::Matrix4x4::LookAt(eye, eye + Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                                                         Mathematics::Vector3{0.0f, 1.0f, 0.0f});
        constexpr float32 kFieldOfViewRad = 1.0471976f; // 60 degrees
        cameraData.proj = Mathematics::Matrix4x4::PerspectiveReverseZ(kFieldOfViewRad, 16.0f / 9.0f, 0.1f, 1000.0f);
        cameraData.viewProj = cameraData.proj * cameraData.view;
        Engine::Renderer::SetCameraEye(cameraData, Mathematics::WorldPosition{eye.x, eye.y, eye.z});
        services.Views().SetCameraData(camera, cameraData, Rendering::CameraRanges{0.1f, 1000.0f});
        TerrainExtractionSystem extraction(&services);

        // A sun about 6 degrees up: below the ridge on +X, above the flat ground on -X.
        const float32 horizontal = 1.0f / std::sqrt(1.0f + 0.1f * 0.1f);
        for (const float32 side : {1.0f, -1.0f})
        {
            Rendering::SkySettings settings;
            settings.scatteringSunDir = Mathematics::Vector3{side * horizontal, 0.1f * horizontal, 0.0f};
            sky.SetSettings(settings, Rendering::SkySunState{});
            extraction.Update(world, 1.0f / 60.0f);
            const float visible = glare.GetSkylineVisibility(view, settings.scatteringSunDir);
            if (side > 0.0f)
                EXPECT_LT(visible, 1.0f) << "the ridge on the sun's side does not hide the sun";
            else
                EXPECT_EQ(visible, 1.0f) << "a ridge away from the sun hides it";
        }
    }
    TerrainService::Shutdown();
}

namespace
{

constexpr float64 kArmPlanetRadius = 2000.0;
constexpr float32 kArmLayerLift = 3.0f;

// The relief a test planet's pages are generated from, in meters above the reference radius.
float32 ArmRelief(const Mathematics::Vector3& direction)
{
    const Mathematics::Vector3 unit = direction.Normalize();
    return 25.0f * unit.x + 15.0f * unit.y * unit.z;
}

// The direction halfway between level-0 lattice samples (x, z) and (x + 1, z + 1) of face `face`.
Mathematics::Vector3 BetweenSamples(uint8 face, uint32 x, uint32 z, uint32 faceSamples)
{
    return (PageStreaming::EqualAngleSampleDirection(face, x, z, faceSamples) +
            PageStreaming::EqualAngleSampleDirection(face, x + 1u, z + 1u, faceSamples))
        .Normalize();
}

// The request of planet `planet`: pages generated from ArmRelief, `layer` as its modifier layer.
PlanetPagedRequest ArmPlanetRequest(ECS::EntityHandle planet, uint32 faceSamples,
                                    std::shared_ptr<const PageStreaming::HeightPageLayer> layer)
{
    PlanetPagedRequest request;
    request.Planet = planet;
    request.GpuPages = false;
    request.Name = "planet";
    request.SourceIdentity = 1;
    request.Shape.ReferenceRadius = kArmPlanetRadius;
    request.Shape.FaceSamples = faceSamples;
    PageStreaming::GeneratedPlanetLattice lattice;
    lattice.ReferenceRadius = kArmPlanetRadius;
    lattice.FaceSamples = faceSamples;
    lattice.HeightRow = [](std::span<const Mathematics::Vector3> directions, float32, std::span<float32> outHeights) {
        for (std::size_t i = 0; i < directions.size(); ++i)
            outHeights[i] = ArmRelief(directions[i]);
    };
    lattice.HeightRange = [](const Mathematics::Vector3&, float32, float32) {
        return PageStreaming::PageHeightRange{-40.0f, 40.0f};
    };
    request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    request.Modifiers = std::move(layer);
    request.OverlayVersion = 1;
    return request;
}

// Streams `request` with a camera above each of `directions` until each answers at level 0.
bool StreamUntilFinest(ECS::World& world, const PlanetPagedRequest& request,
                       const std::vector<Mathematics::Vector3>& directions)
{
    std::vector<Mathematics::Vector3> cameras;
    for (const Mathematics::Vector3& direction : directions)
        cameras.push_back(direction * static_cast<float32>(kArmPlanetRadius + 5.0));
    TerrainPages& pages = TerrainService::Get().GetTerrainPages();
    const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    for (uint64 frame = 1; frame < 2000; ++frame)
    {
        SetGroundPointsOf(world, pages);
        pages.RequestPlanet(request, cameras, view);
        pages.Update(frame, 1.0f / 60.0f, false, 2);
        const SurfaceHeightQuery query = pages.PlanetSurfaceQuery(request.Planet);
        SurfaceHeightSample sample;
        if (std::ranges::all_of(directions, [&query, &sample](const Mathematics::Vector3& direction) {
                return query.SampleHeight(Mathematics::WorldPosition::FromVector3(direction * 100.0f), SurfaceHeightPolicy::RequireFinest, sample);
            }))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

// The level-0 page under world point `point` of a planet centered at the origin.
PageAddress PlanetPageUnder(const PlanetChartLayout& layout, const Mathematics::Vector3& point)
{
    std::vector<PageAddress> window;
    AppendPlanetWindowPages(layout, point, window);
    return window.empty() ? PageAddress{} : window.front();
}

bool HoldsPage(std::span<const PageAddress> pages, const PageAddress& page)
{
    return std::find(pages.begin(), pages.end(), page) != pages.end();
}

// The unit direction, in the last page column and the first four page rows of `face`, whose window
// holds the most pages: past the cube edge the sheared page grid adds pages.
Mathematics::Vector3 LargestWindowAtACubeEdge(const PlanetChartLayout& layout, uint8 face, uint32 faceSamples)
{
    constexpr uint32 kOwned = PageStreaming::kPageOwnedSamples;
    constexpr uint32 kSearchStep = kOwned / 8u;
    constexpr uint32 kSearchRows = 4u;
    std::vector<PageAddress> window;
    Mathematics::Vector3 largest;
    std::size_t largestPages = 0;
    for (uint32 sampleZ = 0; sampleZ < kSearchRows * kOwned; sampleZ += kSearchStep)
        for (uint32 sampleX = faceSamples - kOwned; sampleX < faceSamples; sampleX += kSearchStep)
        {
            const Mathematics::Vector3 direction = PageStreaming::EqualAngleSampleDirection(face, sampleX, sampleZ, faceSamples);
            window.clear();
            AppendPlanetWindowPages(layout, direction, window);
            if (window.size() > largestPages)
            {
                largestPages = window.size();
                largest = direction;
            }
        }
    return largest;
}

// Under `profile`, of `places` ground points in separate places, a planet gives a window to the
// `served` nearest the camera and to no other. The nearest is at a cube edge, whose window holds more
// than four pages. The point farthest from the camera is a character.
void ExpectAPlanetServesTheNearestSeparatePlaces(const HeightPageProfile& profile, uint32 places, uint32 served)
{
    TerrainPages pages(nullptr, profile, DesktopSurfacePageProfile());
    const uint32 faceSamples = PlanetFaceSamples(kArmPlanetRadius, 0.5f);
    const PlanetChartLayout layout = ComputePlanetChartLayout(kArmPlanetRadius, faceSamples);
    constexpr ECS::EntityHandle kPlanet(7, 1);
    const PlanetPagedRequest request = ArmPlanetRequest(kPlanet, faceSamples, nullptr);
    const float32 surface = static_cast<float32>(kArmPlanetRadius) + 1.0f;
    const Mathematics::Vector3 camera{0.0f, surface + 4.0f, 0.0f};

    // On the face opposite the camera, places three pages apart, each 3/4 into its page on both axes:
    // its window is that page and the next one on each axis, away from the face's edges.
    const uint8 farFace =
        PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(0.0, -1.0, 0.0), faceSamples).Face;
    constexpr uint32 kStride = 3;
    constexpr uint32 kOwned = PageStreaming::kPageOwnedSamples;
    constexpr uint32 kIntoPage = 3u * kOwned / 4u;
    std::vector<Mathematics::Vector3> points;
    for (uint32 pageZ = 1; pageZ + 2u < layout.PagesPerSide && points.size() + 1u < places; pageZ += kStride)
        for (uint32 pageX = 1; pageX + 2u < layout.PagesPerSide && points.size() + 1u < places; pageX += kStride)
            points.push_back(PageStreaming::EqualAngleSampleDirection(farFace, pageX * kOwned + kIntoPage,
                                                                       pageZ * kOwned + kIntoPage, faceSamples) *
                             surface);
    ASSERT_EQ(points.size() + 1u, places) << "the face holds too few places";
    // And one at a cube edge of the camera's face, four pages and more from the camera's window.
    const uint8 cameraFace =
        PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(0.0, 1.0, 0.0), faceSamples).Face;
    const Mathematics::Vector3 edge = LargestWindowAtACubeEdge(layout, cameraFace, faceSamples) * surface;

    // The windows share no page, each place of the grid holds four and the edge's more than four.
    std::vector<PageAddress> window;
    AppendPlanetWindowPages(layout, edge, window);
    ASSERT_GT(window.size(), 4u) << "no window at the cube edge holds more than four pages";
    std::size_t summed = window.size();
    std::vector<PageAddress> all = window;
    window.clear();
    AppendPlanetWindowPages(layout, camera, window);
    summed += window.size();
    AppendPlanetWindowPages(layout, camera, all);
    for (const Mathematics::Vector3& point : points)
    {
        window.clear();
        AppendPlanetWindowPages(layout, point, window);
        ASSERT_EQ(window.size(), 4u);
        summed += window.size();
        AppendPlanetWindowPages(layout, point, all);
    }
    ASSERT_EQ(all.size(), summed) << "two windows share a page";
    std::ranges::sort(points, {}, [&camera](const Mathematics::Vector3& point) { return (point - camera).LengthSquared(); });
    ASSERT_LT((edge - camera).LengthSquared(), (points.front() - camera).LengthSquared())
        << "the place at the cube edge is not the nearest the camera";

    const auto farthest = std::prev(points.end());
    ECS::World world;
    for (auto point = points.begin(); point != points.end(); ++point)
    {
        if (point == farthest)
            AddCharacter(world, *point);
        else
            AddDynamicBody(world, Mathematics::WorldPosition::FromVector3(*point));
    }
    AddDynamicBody(world, Mathematics::WorldPosition::FromVector3(edge));

    pages.Update(1, 1.0f / 60.0f, false, 2);
    SetGroundPointsOf(world, pages);
    pages.RequestPlanet(request, {&camera, 1}, MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f));
    PlanetCpuView view;
    ASSERT_TRUE(pages.FindPlanetCpuView(kPlanet, view));
    EXPECT_TRUE(HoldsPage(view.BodyPages, PlanetPageUnder(layout, edge))) << "the body at the cube edge has no window";
    // The edge is the nearest place, so the grid's first `served` - 1 places nearest the camera are served.
    for (auto point = points.begin(); point != points.end(); ++point)
    {
        const bool expectServed = static_cast<uint32>(point - points.begin()) + 1u < served;
        EXPECT_EQ(HoldsPage(view.BodyPages, PlanetPageUnder(layout, *point)), expectServed)
            << (point == farthest ? "the character farthest from the camera" : "a body") << " at (" << point->x << ", "
            << point->y << ", " << point->z << ") " << (expectServed ? "has no window" : "has a window") << ", of "
            << places << " places with " << served << " served";
    }
}

} // namespace

// A planet serves as many separate places as a flat terrain, 62 on desktop and 31 on Steam Deck, when
// one of them is at a cube edge: a window there holds up to six pages and is charged four.
TEST(CpuHeightPages, APlanetServesTheOldBoundOfSeparatePlacesWithOneAtACubeEdge)
{
    ExpectAPlanetServesTheNearestSeparatePlaces(kDesktopHeightPages, 62u, 62u);
    ExpectAPlanetServesTheNearestSeparatePlaces(kSteamDeckHeightPages, 31u, 31u);
}

// Every window costs the share four pages, no fewer and no more: with a share of 12 pages, the window
// at a cube edge and two flat windows fill it, and a fourth place has no window.
TEST(CpuHeightPages, EveryPointWindowCostsTheShareFourPages)
{
    constexpr uint64 kFortyEightPages = 48ull * PageStreaming::kPageSampleCount * sizeof(float32);
    HeightPageProfile profile = kDesktopHeightPages;
    profile.CpuBytes = kFortyEightPages;
    ExpectAPlanetServesTheNearestSeparatePlaces(profile, 4u, 3u);
}

namespace
{

// Level-0 samples 1/16 m apart: a planet page is 8 m wide, and its window reaches at most 12 m from its point.
constexpr float32 kFinePlanetTexel = 1.0f / 16.0f;
constexpr float32 kPlanetGround = static_cast<float32>(kArmPlanetRadius) + 1.0f;

// The CPU window pages of planet `request` with one camera over its -Y pole and a dynamic body at each of
// `points`, after one frame.
std::vector<PageAddress> PlanetBodyPagesWithPoints(const PlanetPagedRequest& request,
                                                   std::span<const Mathematics::WorldPosition> points)
{
    TerrainPages pages(nullptr, kDesktopHeightPages, DesktopSurfacePageProfile());
    ECS::World world;
    for (const Mathematics::WorldPosition& point : points)
        AddDynamicBody(world, point);
    const Mathematics::Vector3 camera{0.0f, -kPlanetGround - 4.0f, 0.0f};
    pages.Update(1, 1.0f / 60.0f, false, 2);
    SetGroundPointsOf(world, pages);
    pages.RequestPlanet(request, {&camera, 1}, MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f));
    PlanetCpuView view;
    if (!pages.FindPlanetCpuView(request.Planet, view))
        return {};
    return {view.BodyPages.begin(), view.BodyPages.end()};
}

// A planet-local point near the +Y pole of a planet of `layout`, whose coordinate along the face's X axis
// is not a 32-bit value, where the window's reach along X from the point and from its 32-bit value end on
// two sides of a page edge.
struct ReachAcrossAPageEdge
{
    Mathematics::WorldPosition Exact;
    Mathematics::Vector3 Rounded;
    PageAddress PastEdge;
};

constexpr float64 kReachPointAlongZ = 2.0;

// World axis `axis` (0 = X, 1 = Y, 2 = Z) as a unit vector.
Mathematics::Vector3F64 UnitAxis(uint8 axis)
{
    Mathematics::Vector3 unit;
    unit[axis] = 1.0f;
    return Mathematics::Vector3F64(unit);
}

// The planet-local point on the ground near the +Y pole, `along` meters on the X axis of `face` (the +Y
// face) and 2 m on its Z axis.
Mathematics::Vector3F64 PointNearThePole(uint8 face, float64 along)
{
    const Mathematics::CubeFaceAxes& axes = Mathematics::kCubeFaceAxes[face];
    return UnitAxis(1u) * static_cast<float64>(kPlanetGround) + UnitAxis(axes.XAxis) * along +
           UnitAxis(axes.ZAxis) * kReachPointAlongZ;
}

// The face X, in level-0 samples, where the window of PointNearThePole(face, along) reaches along X.
float64 WindowReachX(const PlanetChartLayout& layout, uint8 face, float64 along)
{
    return PageStreaming::EqualAngleFacePointOf(PointNearThePole(face, along), layout.FaceSamples).X +
           0.5 * PageStreaming::kPageOwnedSamples;
}

bool FindAReachThatRoundingMovesAcrossAPageEdge(const PlanetChartLayout& layout, ReachAcrossAPageEdge& out)
{
    constexpr float64 kOwned = PageStreaming::kPageOwnedSamples;
    // Away from the edge by more than the window's round trip through a sample direction.
    constexpr float64 kClearOfEdge = 1e-6;
    const uint8 face =
        PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(0.0, 1.0, 0.0), layout.FaceSamples).Face;
    const PageStreaming::PageFacePoint pole =
        PageStreaming::EqualAngleFacePointOf(PointNearThePole(face, 0.0), layout.FaceSamples);
    for (float64 pagesOut = 2.0; pagesOut < 12.0; pagesOut += 1.0)
    {
        const float64 edge = (std::floor(pole.X / kOwned) + pagesOut) * kOwned;
        // Where the reach meets the edge: the face X is monotonic along the face's X axis near the pole.
        float64 low = -100.0;
        float64 high = 100.0;
        const bool rising = WindowReachX(layout, face, high) > WindowReachX(layout, face, low);
        for (int32 step = 0; step < 100; ++step)
        {
            const float64 middle = 0.5 * (low + high);
            if ((WindowReachX(layout, face, middle) < edge) == rising)
                low = middle;
            else
                high = middle;
        }
        const float64 crossing = 0.5 * (low + high);
        const float32 rounded = static_cast<float32>(crossing);
        const float64 halfStep = 0.5 * (std::nextafter(rounded, std::numeric_limits<float32>::max()) - rounded);
        // Past the crossing, halfway to where the value stops rounding to `rounded`.
        const float64 exact = rounded < crossing ? 0.5 * (crossing + (rounded + halfStep))
                                                 : 0.5 * (crossing + (rounded - halfStep));
        const float64 exactReach = WindowReachX(layout, face, exact);
        const float64 roundedReach = WindowReachX(layout, face, rounded);
        if (static_cast<float32>(exact) != rounded || std::abs(exactReach - edge) < kClearOfEdge ||
            std::abs(roundedReach - edge) < kClearOfEdge || (exactReach > edge) == (roundedReach > edge))
            continue;
        out.Exact = Mathematics::WorldPosition{} + PointNearThePole(face, exact);
        out.Rounded = static_cast<Mathematics::Vector3>(PointNearThePole(face, rounded));
        out.PastEdge = PageAddress{face, 0, static_cast<uint32>(edge / kOwned), static_cast<uint32>(pole.Z / kOwned)};
        return true;
    }
    return false;
}

} // namespace

// The ground points of a planet 1e9 m out, whose center is 25 m from its 32-bit value, get the windows of their
// offsets from the exact center. The first point is a 32-bit value and the second is 25 m from its 32-bit
// value: a 32-bit center misreads the first by 25 m, a 32-bit point the second.
TEST(CpuHeightPages, APlanetFarFromTheOriginGivesEachGroundPointTheWindowOfItsOffsetFromTheExactCenter)
{
    const uint32 faceSamples = PlanetFaceSamples(kArmPlanetRadius, kFinePlanetTexel);
    const PlanetChartLayout layout = ComputePlanetChartLayout(kArmPlanetRadius, faceSamples);
    PlanetPagedRequest request = ArmPlanetRequest(ECS::EntityHandle::FromBits(7u), faceSamples, nullptr);
    constexpr float64 kFar = 1.0e9;
    request.Center = Mathematics::WorldPosition{kFar + 25.0, 0.0, 0.0};
    const std::array<Mathematics::WorldPosition, 2> points = {Mathematics::WorldPosition{kFar + 64.0, kPlanetGround, 0.0},
                                                              Mathematics::WorldPosition{kFar + 89.0, kPlanetGround, 0.0}};
    const std::vector<PageAddress> bodyPages = PlanetBodyPagesWithPoints(request, points);
    ASSERT_FALSE(bodyPages.empty());
    for (const Mathematics::WorldPosition& point : points)
    {
        const Mathematics::Vector3F64 offset = point.ExactOffsetFrom(request.Center);
        EXPECT_TRUE(HoldsPage(bodyPages, PlanetPageUnder(layout, point - request.Center)))
            << "the ground point " << offset.X << " m from the center along X has no window";
    }
}

// A planet 1e9 m out builds its windows again when its exact center moves and keeps its 32-bit value: a ground
// point 39 m from the first center and 84 m from the second gets the window of its new offset, which the
// window of the old one does not reach.
TEST(CpuHeightPages, APlanetBuildsItsWindowsAgainWhenItsExactCenterMovesWithinOne32BitValue)
{
    const uint32 faceSamples = PlanetFaceSamples(kArmPlanetRadius, kFinePlanetTexel);
    const PlanetChartLayout layout = ComputePlanetChartLayout(kArmPlanetRadius, faceSamples);
    PlanetPagedRequest request = ArmPlanetRequest(ECS::EntityHandle::FromBits(7u), faceSamples, nullptr);
    constexpr float64 kFar = 1.0e9;
    constexpr float64 kFirstCenterX = kFar + 25.0;
    constexpr float64 kSecondCenterX = kFar - 20.0;
    ASSERT_EQ(static_cast<float32>(kFirstCenterX), static_cast<float32>(kSecondCenterX));
    const Mathematics::WorldPosition point{kFar + 64.0, kPlanetGround, 0.0};
    TerrainPages pages(nullptr, kDesktopHeightPages, DesktopSurfacePageProfile());
    ECS::World world;
    AddDynamicBody(world, point);
    const Mathematics::Vector3 camera{0.0f, -kPlanetGround - 4.0f, 0.0f};
    const PageLevelView levels = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
    pages.Update(1, 1.0f / 60.0f, false, 2);
    SetGroundPointsOf(world, pages);
    request.Center = Mathematics::WorldPosition{kFirstCenterX, 0.0, 0.0};
    pages.RequestPlanet(request, {&camera, 1}, levels);
    pages.Update(2, 1.0f / 60.0f, false, 2);
    SetGroundPointsOf(world, pages);
    request.Center = Mathematics::WorldPosition{kSecondCenterX, 0.0, 0.0};
    pages.RequestPlanet(request, {}, levels);
    PlanetCpuView view;
    ASSERT_TRUE(pages.FindPlanetCpuView(request.Planet, view));
    EXPECT_TRUE(HoldsPage(view.BodyPages, PlanetPageUnder(layout, point - request.Center)))
        << "the ground point has the window of its offset from the old center, not from the moved one";
}

// A ground point of a planet at the world origin gets the window of its 32-bit value. The point's exact reach
// crosses a page edge that the reach of its 32-bit value does not: the window holds the page past that edge
// only when the window of the 32-bit value does.
TEST(CpuHeightPages, APlanetAtTheOriginGivesAGroundPointTheWindowOfIts32BitValue)
{
    const uint32 faceSamples = PlanetFaceSamples(kArmPlanetRadius, kFinePlanetTexel);
    const PlanetChartLayout layout = ComputePlanetChartLayout(kArmPlanetRadius, faceSamples);
    ReachAcrossAPageEdge found;
    ASSERT_TRUE(FindAReachThatRoundingMovesAcrossAPageEdge(layout, found))
        << "no point near the pole has a reach that its rounding moves across a page edge";
    std::vector<PageAddress> roundedWindow;
    AppendPlanetWindowPages(layout, found.Rounded, roundedWindow);
    const std::vector<PageAddress> bodyPages =
        PlanetBodyPagesWithPoints(ArmPlanetRequest(ECS::EntityHandle::FromBits(7u), faceSamples, nullptr), {&found.Exact, 1});
    ASSERT_FALSE(bodyPages.empty());
    EXPECT_EQ(HoldsPage(bodyPages, found.PastEdge), HoldsPage(roundedWindow, found.PastEdge))
        << "the window of the point (" << found.Exact.X << ", " << found.Exact.Y << ", " << found.Exact.Z
        << ") is not the window of its 32-bit value at page (" << found.PastEdge.X << ", " << found.PastEdge.Z << ")";
}

// A planet's query reads the pages it is drawn from by direction: on each face, across a chart edge and
// at a cube corner it equals the drawn page (its bytes with the layer applied, ApplyToPage) within the
// height step, and the relief plus the layer within the bilinear error. Away from every window it is coarse.
TEST(SurfaceHeightSphere, APlanetQueryEqualsTheDrawnPagesOnEveryFaceAtAChartEdgeAndAtACubeCorner)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    {
        ECS::World world;
        Components::Terrain component;
        component.Domain = Components::TerrainDomain::Spherical;
        component.PlanetRadius = static_cast<float32>(kArmPlanetRadius);
        const ECS::EntityHandle entity = AddTerrainEntity(world, component, 0.0f, 0.0f, 0.0f);

        const uint32 faceSamples = PlanetFaceSamples(kArmPlanetRadius, 2.0f);
        const PlanetChartLayout layout = ComputePlanetChartLayout(kArmPlanetRadius, faceSamples);
        const uint8 poleFace =
            PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(0.0, 1.0, 0.0), faceSamples).Face;
        // The first chart edge on the +Y face: a page seam between two charts.
        const uint32 chartEdge = (1u << layout.Shift) * PageStreaming::kPageOwnedSamples;
        ASSERT_LT(chartEdge + 1u, faceSamples);
        constexpr std::size_t kChartEdgePoint = 6;
        constexpr std::size_t kCornerPoint = 7;
        const std::vector<Mathematics::Vector3> points = {
            {1.0f, 0.0f, 0.0f},
            {-1.0f, 0.0f, 0.0f},
            {0.0f, 1.0f, 0.0f},
            {0.0f, -1.0f, 0.0f},
            {0.0f, 0.0f, 1.0f},
            {0.0f, 0.0f, -1.0f},
            BetweenSamples(poleFace, chartEdge - 1u, faceSamples / 2u, faceSamples),
            Mathematics::Vector3(1.0f, 1.0f, 1.0f).Normalize(),
            Mathematics::Vector3(1.0f, 0.999f, 0.998f).Normalize()};

        // The layer lifts a block of samples around the chart-edge point and the corner, on their faces.
        auto layer = std::make_shared<PageStreaming::HeightPageLayer>(
            PageStreaming::kPageStoreMaxFaces, PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples));
        std::vector<PageStreaming::PageSampleRect> lifted(PageStreaming::kPageStoreMaxFaces);
        for (const std::size_t index : {kChartEdgePoint, kCornerPoint})
        {
            const PageStreaming::PageFacePoint point =
                PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(points[index]), faceSamples);
            const uint32 x = static_cast<uint32>(point.X);
            const uint32 z = static_cast<uint32>(point.Z);
            const PageStreaming::PageSampleRect rect{x > 4u ? x - 4u : 0u, z > 4u ? z - 4u : 0u,
                                                     std::min(x + 4u, faceSamples - 1u),
                                                     std::min(z + 4u, faceSamples - 1u)};
            layer->WriteLevel0(point.Face, rect,
                               std::vector<float32>(std::size_t{rect.Width()} * rect.Height(), kArmLayerLift));
            lifted[point.Face] = rect;
        }
        const PlanetPagedRequest request = ArmPlanetRequest(entity, faceSamples, layer);
        ASSERT_TRUE(StreamUntilFinest(world, request, points)) << "the windows' level-0 pages never reached the CPU";
        TerrainPages& pages = TerrainService::Get().GetTerrainPages();

        // The planet is the terrain under a point on it, and its query is the spherical arm.
        const SurfaceHeightQuery query =
            ResolveSurfaceHeightQuery(world, Mathematics::WorldPosition::FromVector3(points[2] * static_cast<float32>(kArmPlanetRadius)));
        ASSERT_TRUE(query.IsSpherical());
        EXPECT_FALSE(query.IsValid()) << "a planar caller sees no footprint";
        std::vector<float32> drawn;
        for (std::size_t index = 0; index < points.size(); ++index)
        {
            const Mathematics::Vector3& direction = points[index];
            SurfaceHeightSample sample;
            ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(direction * 1234.0f), SurfaceHeightPolicy::RequireFinest, sample)) << index;
            EXPECT_EQ(sample.Level, 0u);
            const PageStreaming::PageFacePoint point =
                PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(direction), faceSamples);
            const PlanetPageTexel texel = LocatePlanetPageTexel(faceSamples, point, 0u);
            ASSERT_TRUE(pages.PlanetPageHeights(request.Planet, texel.Address, drawn)) << index;
            EXPECT_NEAR(sample.Height, SamplePlanetPageTexel(drawn, texel), 1.0e-3) << "point " << index;
            const PageStreaming::PageSampleRect& rect = lifted[point.Face];
            const bool inLift = rect.Width() > 1u &&
                                rect.Contains(static_cast<uint32>(point.X), static_cast<uint32>(point.Z));
            EXPECT_NEAR(sample.Height, ArmRelief(direction) + (inLift ? kArmLayerLift : 0.0f), 0.01)
                << "point " << index;
        }

        // Far from every window the answer is coarse, and a RequireFinest caller gets none.
        const Mathematics::Vector3 far = Mathematics::Vector3(0.3f, -1.0f, 0.55f).Normalize() * 2000.0f;
        SurfaceHeightSample coarse;
        ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(far), SurfaceHeightPolicy::AcceptCoarse, coarse));
        EXPECT_EQ(coarse.Detail, SurfaceHeightDetail::Coarse);
        EXPECT_GT(coarse.Level, 0u);
        EXPECT_FALSE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(far), SurfaceHeightPolicy::RequireFinest, coarse));
    }
    TerrainService::Shutdown();
}

// A planet covers every point but its center: a point at three times its radius resolves to the
// planet, and its query reads the drawn page in that direction.
TEST(SurfaceHeightSphere, APointFarAboveAPlanetReadsTheDrawnHeightInItsDirection)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    {
        ECS::World world;
        Components::Terrain component;
        component.Domain = Components::TerrainDomain::Spherical;
        component.PlanetRadius = static_cast<float32>(kArmPlanetRadius);
        const ECS::EntityHandle entity = AddTerrainEntity(world, component, 0.0f, 0.0f, 0.0f);
        const uint32 faceSamples = PlanetFaceSamples(kArmPlanetRadius, 2.0f);
        const Mathematics::Vector3 direction = Mathematics::Vector3(0.05f, 1.0f, 0.03f).Normalize();
        const PlanetPagedRequest request = ArmPlanetRequest(entity, faceSamples, nullptr);
        ASSERT_TRUE(StreamUntilFinest(world, request, {direction}));

        const Mathematics::Vector3 far = direction * static_cast<float32>(3.0 * kArmPlanetRadius);
        const SurfaceHeightQuery query = ResolveSurfaceHeightQuery(world, Mathematics::WorldPosition::FromVector3(far));
        ASSERT_TRUE(query.IsSpherical()) << "the planet does not cover a point at three times its radius";
        SurfaceHeightSample sample;
        ASSERT_TRUE(query.SampleHeight(Mathematics::WorldPosition::FromVector3(far), SurfaceHeightPolicy::RequireFinest, sample));
        const PlanetPageTexel texel =
            LocatePlanetPageTexel(faceSamples,
                                  PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(direction), faceSamples), 0u);
        std::vector<float32> drawn;
        ASSERT_TRUE(TerrainService::Get().GetTerrainPages().PlanetPageHeights(request.Planet, texel.Address, drawn));
        EXPECT_NEAR(sample.Height, SamplePlanetPageTexel(drawn, texel), 1.0e-3);
    }
    TerrainService::Shutdown();
}

namespace
{

constexpr float64 kEarthRadius = 6371000.0;

// The request of an Earth-radius planet `planet` whose generated pages are flat at the reference
// radius, with `layer` as its modifier layer.
PlanetPagedRequest FlatEarthRequest(ECS::EntityHandle planet, uint32 faceSamples,
                                    std::shared_ptr<const PageStreaming::HeightPageLayer> layer)
{
    PlanetPagedRequest request;
    request.Planet = planet;
    request.GpuPages = false;
    request.Name = "earth";
    request.SourceIdentity = 1;
    request.Shape.ReferenceRadius = kEarthRadius;
    request.Shape.FaceSamples = faceSamples;
    PageStreaming::GeneratedPlanetLattice lattice;
    lattice.ReferenceRadius = kEarthRadius;
    lattice.FaceSamples = faceSamples;
    lattice.HeightRow = [](std::span<const Mathematics::Vector3>, float32, std::span<float32> outHeights) {
        std::fill(outHeights.begin(), outHeights.end(), 0.0f);
    };
    lattice.HeightRange = [](const Mathematics::Vector3&, float32, float32) {
        return PageStreaming::PageHeightRange{0.0f, 0.0f};
    };
    request.Source.Generated = std::make_shared<const PageStreaming::GeneratedHeightPageProvider>(lattice);
    request.Modifiers = std::move(layer);
    request.OverlayVersion = 1;
    return request;
}

// The finest height `query` reads at `point`; a failed read is a test failure and reads 0.
float64 FinestHeightAt(const SurfaceHeightQuery& query, const Mathematics::WorldPosition& point)
{
    SurfaceHeightSample sample;
    EXPECT_TRUE(query.SampleHeight(point, SurfaceHeightPolicy::RequireFinest, sample));
    return static_cast<float64>(sample.Height);
}

} // namespace

// On an Earth-radius planet whose ground slopes along a face axis, two points 0.1 m apart along the
// ground read heights that differ by the slope times 0.1 m. Every component of the points is above
// 2e6 m, where a 32-bit value steps by at least 0.25 m, and both points lie in one such cell.
TEST(SurfaceHeightSphere, TwoPointsATenthOfAMeterApartOnAnEarthRadiusPlanetReadTheSlopeBetweenThem)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    {
        ECS::World world;
        Components::Terrain component;
        component.Domain = Components::TerrainDomain::Spherical;
        component.PlanetRadius = static_cast<float32>(kEarthRadius);
        const ECS::EntityHandle entity = AddTerrainEntity(world, component, 0.0f, 0.0f, 0.0f);
        const uint32 faceSamples = PlanetFaceSamples(kEarthRadius, 2.0f);
        ASSERT_GT(faceSamples, 0u);

        // Face 0 (+X): its sample X runs along +Y and its sample Z along +Z. The point at 0.8 and 0.75 of
        // the face has every component of its direction above 0.3.
        constexpr uint8 kFace = 0;
        const uint32 last = faceSamples - 1u;
        const uint32 pointX = static_cast<uint32>(0.8 * last);
        const uint32 pointZ = static_cast<uint32>(0.75 * last);
        const Mathematics::Vector3 direction = PageStreaming::EqualAngleSampleDirection(kFace, pointX, pointZ, faceSamples);
        ASSERT_GT(std::min({direction.x, direction.y, direction.z}), 0.3f);

        // The layer raises the ground by 0.5 m for each sample along the face's X axis around the point.
        constexpr uint32 kReach = 64u;
        constexpr float32 kRisePerSample = 0.5f;
        const PageStreaming::PageSampleRect rect{pointX - kReach, pointZ - kReach, pointX + kReach, pointZ + kReach};
        std::vector<float32> ramp;
        for (uint32 z = rect.MinZ; z <= rect.MaxZ; ++z)
            for (uint32 x = rect.MinX; x <= rect.MaxX; ++x)
                ramp.push_back(kRisePerSample * (static_cast<float32>(x) - static_cast<float32>(pointX)));
        auto layer = std::make_shared<PageStreaming::HeightPageLayer>(
            PageStreaming::kPageStoreMaxFaces, PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples));
        layer->WriteLevel0(kFace, rect, ramp);

        const PlanetPagedRequest request = FlatEarthRequest(entity, faceSamples, layer);
        TerrainPages& pages = TerrainService::Get().GetTerrainPages();
        const PageLevelView view = MakePageLevelView(kPageLevelReferenceRows, 1.0f, 11.0f);
        const std::vector<Mathematics::Vector3> cameras = {direction * static_cast<float32>(kEarthRadius + 5.0)};
        const Mathematics::WorldPosition ground =
            Mathematics::WorldPosition::FromVector3(direction * static_cast<float32>(kEarthRadius));
        SurfaceHeightSample sample;
        bool streamed = false;
        for (uint64 frame = 1; frame < 2000 && !streamed; ++frame)
        {
            SetGroundPointsOf(world, pages);
            pages.RequestPlanet(request, cameras, view);
            pages.Update(frame, 1.0f / 60.0f, false, 2);
            streamed = pages.PlanetSurfaceQuery(request.Planet)
                           .SampleHeight(ground, SurfaceHeightPolicy::RequireFinest, sample);
            if (!streamed)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_TRUE(streamed) << "the level-0 page under the point never reached the CPU";
        const SurfaceHeightQuery query = pages.PlanetSurfaceQuery(request.Planet);

        // The unit tangent of the ground along +Y, the face's X axis: the ground rises along it.
        const Mathematics::Vector3F64 up(direction.Normalize());
        const Mathematics::Vector3F64 tangent =
            (Mathematics::Vector3F64(0.0, 1.0, 0.0) - up * up.Y).Normalize();
        // The slope over 100 m, where the 32-bit rounding of a point moves the height by under 1 %.
        const float64 slope =
            (FinestHeightAt(query, ground + tangent * 50.0) - FinestHeightAt(query, ground + tangent * -50.0)) / 100.0;
        ASSERT_GT(slope, 0.1) << "the layer does not slope the ground along the tangent";
        const float64 step = FinestHeightAt(query, ground + tangent * 0.1) - FinestHeightAt(query, ground);
        EXPECT_NEAR(step, slope * 0.1, 0.1 * slope * 0.1)
            << "two points 0.1 m apart along the ground read the height of one 32-bit point";
    }
    TerrainService::Shutdown();
}

// With the planet drawn and no page on the CPU, the pick's solver and the sculpt brush's solver both
// read DrawnPlanetHeight, and both report a miss: no ground loaded means no hit.
TEST(SurfaceHeightSphere, APlanetWithNoPageOnTheCpuGivesThePickAndTheBrushNoHit)
{
    // A fresh service: a test that stops at an ASSERT leaves its pages in the service it shares.
    if (TerrainService::TryGet())
        TerrainService::Shutdown();
    TerrainService::Initialize();
    {
        ECS::World world;
        Components::Terrain component;
        component.Domain = Components::TerrainDomain::Spherical;
        component.PlanetRadius = static_cast<float32>(kArmPlanetRadius);
        const ECS::EntityHandle entity = AddTerrainEntity(world, component, 0.0f, 0.0f, 0.0f);
        CBTTerrainECS::CBTRenderFeature feature;
        CBTTerrainECS::CBTRenderFeature::DomainConfig domain{};
        domain.DomainMode = CBTTerrain::kDomainSpherical;
        domain.PlanetRadius = static_cast<float32>(kArmPlanetRadius);
        domain.PlanetEntity = entity;
        feature.SetActive(true, CBTTerrain::CBTClassifyDesc{}, 8.0f, Components::kNoTerrainSeaLevel, domain, 0u);

        const Mathematics::Vector3 direction = Mathematics::Vector3(0.05f, 1.0f, 0.03f).Normalize();
        const Mathematics::Ray3D ray{direction * 2500.0f, direction * -1.0f};
        float32 t = 0.0f;
        Mathematics::Vector3F64 position;
        Mathematics::Vector3 normal;
        Scene::DrawnPlanetHeight pick{feature};
        Scene::SolvePlanetSurfaceHit(Mathematics::Vector3F64(ray.origin), ray.direction, domain.PlanetRadius, 1.0e5f,
                                     pick, t, position, normal);
        EXPECT_TRUE(pick.Missed) << "the pick hits a planet with no page on the CPU";

        Scene::DrawnPlanetHeight brush{feature};
        float64 brushT = 2500.0 - domain.PlanetRadius;
        CBTTerrain::RefinePlanetHit(Mathematics::Vector3F64(ray.origin), Mathematics::Vector3F64(ray.direction),
                                    domain.PlanetRadius, brush, brushT);
        EXPECT_TRUE(brush.Missed) << "the brush cursor lands on a planet with no page on the CPU";
    }
    TerrainService::Shutdown();
}

// A pick on a planet lands on the drawn pages with their layer applied: the hit's height above the
// planet radius equals the drawn page's bilinear value.
TEST(SurfaceHeightSphere, APickOnAPlanetLandsOnTheDrawnPageWithItsLayer)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    {
        ECS::World world;
        Components::Terrain component;
        component.Domain = Components::TerrainDomain::Spherical;
        component.PlanetRadius = static_cast<float32>(kArmPlanetRadius);
        const ECS::EntityHandle entity = AddTerrainEntity(world, component, 0.0f, 0.0f, 0.0f);

        CBTTerrainECS::CBTRenderFeature feature;
        CBTTerrainECS::CBTRenderFeature::DomainConfig domain{};
        domain.DomainMode = CBTTerrain::kDomainSpherical;
        domain.PlanetRadius = static_cast<float32>(kArmPlanetRadius);
        domain.PlanetEntity = entity;
        feature.SetActive(true, CBTTerrain::CBTClassifyDesc{}, 8.0f, Components::kNoTerrainSeaLevel, domain, 0u);

        const Mathematics::Vector3 direction = Mathematics::Vector3(0.05f, 1.0f, 0.03f).Normalize();
        const Mathematics::Ray3D ray{direction * 2500.0f, direction * -1.0f};
        float32 t = 0.0f;
        Mathematics::Vector3F64 position;
        Mathematics::Vector3 normal;
        const uint32 faceSamples = PlanetFaceSamples(kArmPlanetRadius, 2.0f);
        const PageStreaming::PageFacePoint point =
            PageStreaming::EqualAngleFacePointOf(Mathematics::Vector3F64(direction), faceSamples);
        const uint32 x = static_cast<uint32>(point.X);
        const uint32 z = static_cast<uint32>(point.Z);
        const PageStreaming::PageSampleRect rect{x - 4u, z - 4u, x + 4u, z + 4u};
        auto layer = std::make_shared<PageStreaming::HeightPageLayer>(
            PageStreaming::kPageStoreMaxFaces, PageStreaming::BuildPageStoreLevels(faceSamples, faceSamples));
        layer->WriteLevel0(point.Face, rect,
                           std::vector<float32>(std::size_t{rect.Width()} * rect.Height(), kArmLayerLift));
        const PlanetPagedRequest request = ArmPlanetRequest(entity, faceSamples, layer);
        ASSERT_TRUE(StreamUntilFinest(world, request, {direction}));

        Scene::DrawnPlanetHeight drawnHeight{feature};
        ASSERT_TRUE(Scene::SolvePlanetSurfaceHit(Mathematics::Vector3F64(ray.origin), ray.direction, domain.PlanetRadius,
                                                 1.0e5f, drawnHeight, t, position, normal));
        EXPECT_FALSE(drawnHeight.Missed);
        const PlanetPageTexel texel =
            LocatePlanetPageTexel(faceSamples, PageStreaming::EqualAngleFacePointOf(position.Normalize(), faceSamples), 0u);
        std::vector<float32> drawn;
        ASSERT_TRUE(TerrainService::Get().GetTerrainPages().PlanetPageHeights(request.Planet, texel.Address, drawn));
        const float64 expected = SamplePlanetPageTexel(drawn, texel);
        EXPECT_NEAR(position.Length() - domain.PlanetRadius, expected, 2.0e-3);
        EXPECT_NEAR(expected, ArmRelief(direction) + kArmLayerLift, 0.01);
    }
    TerrainService::Shutdown();
}

// A game can ask in the first frames of a scene, before the terrain there has a height.
TEST(CpuHeightPages, AReaderLearnsWhetherTheHeightsUnderItAreMissingOnTheirWayOrReady)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    {
        TerrainService& service = TerrainService::Get();
        ECS::World world;
        constexpr float32 kSizeX = 2048.0f;
        constexpr float32 kSizeZ = 1024.0f;
        TerrainECS::Test::PagedTiledTerrain paged =
            TerrainECS::Test::CreatePagedTiledTerrain(service, kSizeX, kSizeZ, 4.0f);
        paged.Request.GpuPages = false; // only the CPU windows want level 0
        AddTerrainEntity(world, paged.Component, 0.5f * kSizeX, 0.0f, 0.5f * kSizeZ);
        const Mathematics::WorldPosition place{1500.0, 0.0, 300.0};
        const Mathematics::Rect around = Mathematics::Rect::FromEdges(-20.0f, -20.0f, 20.0f, 20.0f);
        const auto ask = [&](const Mathematics::WorldPosition& point)
        { return RequestFinestSurfaceHeights(world, point, {&around, 1}); };

        EXPECT_EQ(ask(place), FinestHeightsState::NoHeights) << "its pages have no source yet";
        EXPECT_EQ(ask({5000.0 + kSizeX, 0.0, 300.0}), FinestHeightsState::Ready)
            << "a terrain with no heights 5 km away holds the reader";

        const Mathematics::Vector3 camera(500.0f, 50.0f, 300.0f);
        ASSERT_TRUE(TerrainECS::Test::StreamPagesUntilTheCameraPageLands(service, paged, camera));
        EXPECT_EQ(ask(place), FinestHeightsState::Loading);
        // A second terrain at the same place, whose data is not loaded.
        const ECS::EntityHandle unloaded = AddTerrainEntity(world, Components::Terrain{}, 1500.0f, 0.0f, 300.0f);
        FinestHeightsState state = ask(place);
        EXPECT_EQ(state, FinestHeightsState::Loading) << "a terrain with no heights hides the page on its way";
        constexpr uint64 kFirstFrame = 10000; // past the frames of StreamPagesUntilTheCameraPageLands
        constexpr uint64 kMostFrames = 2000;
        for (uint64 frame = 0; frame < kMostFrames && state == FinestHeightsState::Loading; ++frame)
        {
            TerrainECS::Test::StreamOneFrame(service, paged, camera, kFirstFrame + frame);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            state = ask(place);
        }
        EXPECT_EQ(state, FinestHeightsState::NoHeights);
        world.DestroyEntityImmediate(unloaded);
        EXPECT_EQ(ask(place), FinestHeightsState::Ready);
        SurfaceHeightSample sample;
        EXPECT_TRUE(ResolveSurfaceHeightQuery(world, place)
                        .SampleHeight(place, SurfaceHeightPolicy::RequireFinest, sample));
    }
    TerrainService::Shutdown();
}

// A 576 x 300 m tiled terrain whose tile lattice reaches past x = 288 m: the terrain ends at its
// authored edge, so a point 12 m past it finds no terrain and the edge itself still does.
TEST(SurfaceHeightTerrain, ATiledTerrainEndsAtItsAuthoredSizeNotAtItsTileLattice)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    ECS::World world;
    AddTiledPlanarTerrain(world, 576.0f, 300.0f);

    const SurfaceHeightQuery query = ResolveSurfaceHeightQuery(world, {0.0f, 0.0f, 0.0f});
    ASSERT_TRUE(query.IsValid());
    ASSERT_GE(static_cast<float32>(query.LatticeSamplesX() - 1u) * query.LatticeSpacingX(), 588.0f)
        << "the premise: the tile lattice reaches past x = 300 m";
    EXPECT_DOUBLE_EQ(query.FootprintOriginX(), -288.0);
    EXPECT_FLOAT_EQ(query.FootprintSizeX(), 576.0f);
    EXPECT_FLOAT_EQ(query.FootprintSizeZ(), 300.0f);
    EXPECT_TRUE(query.ContainsXZ({288.0, 0.0, 0.0}));
    EXPECT_TRUE(query.ContainsXZ({0.0, 0.0, 150.0}));
    EXPECT_FALSE(query.ContainsXZ({300.0, 0.0, 0.0}));
    EXPECT_FALSE(query.ContainsXZ({0.0, 0.0, 160.0}));
    EXPECT_NE(FindSurfaceHeightTerrain(world, {288.0f, 0.0f, 0.0f}).Terrain, nullptr);
    EXPECT_EQ(FindSurfaceHeightTerrain(world, {300.0f, 0.0f, 0.0f}).Terrain, nullptr);
    EXPECT_FALSE(ResolveSurfaceHeightQuery(world, {300.0f, 0.0f, 0.0f}).IsValid());

    // The same rule on Z: the lattice of a 300 x 576 m terrain reaches past z = 288 m.
    ECS::World swapped;
    AddTiledPlanarTerrain(swapped, 300.0f, 576.0f);
    const SurfaceHeightQuery swappedQuery = ResolveSurfaceHeightQuery(swapped, {0.0f, 0.0f, 0.0f});
    ASSERT_TRUE(swappedQuery.IsValid());
    ASSERT_GE(static_cast<float32>(swappedQuery.LatticeSamplesZ() - 1u) * swappedQuery.LatticeSpacingZ(), 588.0f)
        << "the premise: the tile lattice reaches past z = 300 m";
    EXPECT_FLOAT_EQ(swappedQuery.FootprintSizeZ(), 576.0f);
    EXPECT_TRUE(swappedQuery.ContainsXZ({0.0, 0.0, 288.0}));
    EXPECT_FALSE(swappedQuery.ContainsXZ({0.0, 0.0, 300.0}));
    TerrainService::Shutdown();
}

// The planet found under a point carries its relief, and the relief shell of P-2 (radius 2000 m,
// amplitude 50 m) holds the base relief in every direction and ends within the layer margin of it.
TEST(SurfaceHeightTerrain, APlanetsReliefShellHoldsItsBaseReliefInEveryDirection)
{
    if (!TerrainService::TryGet())
        TerrainService::Initialize();
    {
        ECS::World world;
        Components::Terrain component;
        component.Domain = Components::TerrainDomain::Spherical;
        component.PlanetRadius = 2000.0f;
        component.HeightScale = 20.0f;
        const ECS::EntityHandle entity = AddTerrainEntity(world, component, 0.0f, 0.0f, 0.0f);
        const Components::TerrainPlanetRelief relief{50.0f, 6.0f, 4u};
        world.AddComponentImmediate(entity, relief);

        const SurfaceHeightTerrain found = FindSurfaceHeightTerrain(world, Mathematics::WorldPosition{0.0, 2100.0, 0.0});
        ASSERT_NE(found.Relief, nullptr);
        EXPECT_FLOAT_EQ(found.Relief->Amplitude, 50.0f);

        const PlanetReliefShell shell = PlanetReliefShellOf(component.PlanetRadius, *found.Relief);
        const float32 envelope = CBTTerrain::kReliefEnvelope * relief.Amplitude;
        EXPECT_GE(shell.Outer, component.PlanetRadius + envelope);
        EXPECT_LE(shell.Outer, component.PlanetRadius + 1.25f * envelope);
        EXPECT_LE(shell.Inner, component.PlanetRadius - envelope);
        constexpr uint32 kSteps = 64;
        for (uint32 i = 0; i < kSteps; ++i)
            for (uint32 j = 0; j < kSteps; ++j)
            {
                const float32 theta = std::numbers::pi_v<float32> * (static_cast<float32>(i) + 0.5f) / kSteps;
                const float32 phi = 2.0f * std::numbers::pi_v<float32> * static_cast<float32>(j) / kSteps;
                const Mathematics::Vector3 d(std::sin(theta) * std::cos(phi), std::cos(theta),
                                             std::sin(theta) * std::sin(phi));
                const float32 radial = component.PlanetRadius + CBTTerrain::PlanetRelief(d.x, d.y, d.z, relief.Amplitude,
                                                                                         relief.Frequency, relief.Octaves);
                ASSERT_GE(radial, shell.Inner) << "theta " << theta << " phi " << phi;
                ASSERT_LE(radial, shell.Outer) << "theta " << theta << " phi " << phi;
            }
    }
    TerrainService::Shutdown();
}
