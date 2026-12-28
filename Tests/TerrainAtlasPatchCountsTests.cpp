// The per-frame counts of the atlas patch (TerrainAtlasPatchCounts), from the extraction system that streams a tiled
// terrain into the resident-window atlas on a device of each graphics interface: the slot packs by kind, their upload
// staging and the coarse field rebuilds. Also what follows a Height Scale edit: the packs, the normals, and the height
// changes that an applied normal does not publish, in the atlas and the unified texture set. The uploads of streamed
// tiles into the unified texture set, a few tiles a frame. The same extraction on the same device pins the surface page
// requests of a paged terrain in a frame that no view with a set camera renders.

#include "TerrainECS/CoarseTileStandIn.h"
#include "TerrainECS/HeightPageStoreLoader.h"
#include "TerrainECS/Systems/TerrainExtractionSystem.h"
#include "TerrainECS/TerrainAtlas.h"
#include "TerrainECS/TerrainAtlasPatchCounts.h"
#include "TerrainECS/TerrainEntityProvisioning.h"
#include "TerrainECS/TerrainGpuBake.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainSizingPlan.h"
#include "TerrainECS/TerrainSurface/TerrainSurfacePageDriver.h"
#include "TerrainECS/TerrainSurface/TerrainSurfacePageSource.h"
#include "TerrainECS/TerrainSurface/TerrainSurfacePages.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceStore.h"
#include "TerrainECS/TileStreamingManager.h"

#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/HeightChangeSets.h"
#include "ChangedRowsSince.h"
#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Components/Rendering/WindVolume.h"
#include "Engine/Rendering/WindFieldPublisher.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "HangGuard.h"
#include "Jobs/HeldWorkers.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/MatrixOps.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "PageStreaming/PageCache.h"
#include "PageStreaming/PageLoader.h"
#include "PageStreaming/PageResidency.h"
#include "PageStreaming/PageStore/PageStoreAccess.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "PageStreaming/PageStore/PageStorePatcher.h"
#include "PageStreaming/PageStore/PageStoreWriter.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "RecordedTestDevice.h"
#include "Scripting/ScriptsConfig.h"
#include "TerrainTestHelpers.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <array>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace GameEngine::TerrainECS
{
namespace
{

// Nine 1024 m tiles in a row at one sample a meter: 9 * 1024 + 1 samples is past the one-texture
// cap, so the terrain renders through the atlas. The smallest such terrain.
constexpr float32 kTileWorld = 1024.0f;
constexpr uint32 kTilesInRow = 9;
// Four such tiles in a row fit one texture: the terrain renders through the unified texture set.
constexpr uint32 kUnifiedTilesInRow = 4;
// Frames with no slot pack in a row before the window counts as settled.
constexpr uint32 kSettledFrames = 30;
// The writes of a Height Scale drag, one a frame, and the remade normals that the streaming takes a frame.
constexpr uint32 kDragWrites = 8;
constexpr uint32 kRemakesTakenPerFrame = StreamingConfig{}.NormalRemakesTakenPerFrame;
// The coarse field: height (R32F), splat (RGBA8) and normal (R16G16F) at kAtlasCoarseFieldDim^2.
constexpr uint64 kCoarseFieldBytes = 3ull * kAtlasCoarseFieldDim * kAtlasCoarseFieldDim * 4ull;
constexpr uint32 kCoarseFieldBuffers = 3;

// Every whole-slot pack stages three maps of one slot; a splat-only pack stages one. A Full pack also
// stages the shared edge normal of each Full resident neighbor (at most four): one column or row of the
// tile, with its apron, so between tileRes and 2 * slotStride texels.
void ExpectStagingMatchesThePacks(const TerrainAtlasPatchCounts& counts, uint64 slotStride, uint32 frame)
{
    const uint64 slotBytes = slotStride * slotStride * 4ull;
    const uint32 wholePacks = counts.CoarsePacks + counts.FullPacks;
    const uint32 packBuffers = 3u * wholePacks + counts.SplatOnlyPacks + kCoarseFieldBuffers * counts.CoarseFieldRebuilds;
    const uint64 packBytes =
        (3ull * wholePacks + counts.SplatOnlyPacks) * slotBytes + kCoarseFieldBytes * counts.CoarseFieldRebuilds;
    ASSERT_GE(counts.UploadBuffersCreated, packBuffers) << "frame " << frame;
    const uint32 edgeStrips = counts.UploadBuffersCreated - packBuffers;
    EXPECT_LE(edgeStrips, 4u * counts.FullPacks) << "frame " << frame;
    ASSERT_GE(counts.BytesStaged, packBytes) << "frame " << frame;
    EXPECT_GE(counts.BytesStaged - packBytes, edgeStrips * (slotStride - 2ull * kAtlasApron) * 4ull) << "frame " << frame;
    EXPECT_LE(counts.BytesStaged - packBytes, edgeStrips * 2ull * slotStride * 4ull) << "frame " << frame;
    EXPECT_LE(counts.CoarseFieldRebuilds, 1u) << "frame " << frame;
    if (wholePacks + counts.SplatOnlyPacks > 0)
    {
        EXPECT_EQ(counts.CoarseFieldRebuilds, 1u) << "frame " << frame << ": a pack left the coarse field stale";
    }
}

// Updates `extraction` until the atlas of `tiled` packs no slot for kSettledFrames frames in a row after a Full pack.
// False when the window never settles.
bool SettleTheAtlas(TerrainExtractionSystem& extraction, ECS::World& world, const TiledTerrainData& tiled)
{
    uint32 quietFrames = 0;
    bool fullPacked = false;
    for (Tests::StandstillGuard guard; guard.GoesOn();)
    {
        extraction.Update(world, 1.0f / 60.0f);
        const TerrainAtlasPatchCounts& counts = tiled.AtlasPatchCounts;
        fullPacked = fullPacked || counts.FullPacks > 0;
        const bool packed = counts.CoarsePacks + counts.FullPacks + counts.SplatOnlyPacks > 0;
        quietFrames = packed || !fullPacked ? 0 : quietFrames + 1;
        if (quietFrames >= kSettledFrames)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

// Updates `extraction` until no tile of `tiled` waits for an upload or for its Full maps, and at
// least `minFull` Full tiles stay stable for kSettledFrames frames in a row. Returns the settled Full
// tile count, or 0 when the tiles never settle.
uint32 SettleTheTiles(TerrainExtractionSystem& extraction, ECS::World& world, const TiledTerrainData& tiled,
                      uint32 minFull = 1u)
{
    uint32 quietFrames = 0;
    uint32 lastFull = 0;
    for (Tests::StandstillGuard guard; guard.GoesOn(lastFull);)
    {
        extraction.Update(world, 1.0f / 60.0f);
        uint32 full = 0;
        bool waiting = false;
        for (const auto& [coord, tile] : tiled.Tiles)
        {
            if (!tile || tile->LodState == TileLodState::Empty)
                continue;
            full += tile->LodState == TileLodState::Full ? 1u : 0u;
            waiting = waiting || tile->LodState != TileLodState::Full || tile->HeightfieldDirty;
        }
        quietFrames = waiting || full < minFull || full != lastFull ? 0 : quietFrames + 1;
        lastFull = full;
        if (quietFrames >= kSettledFrames)
            return full;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return 0;
}

// The texels of an RGBA8 normal of `sideTexels` a side, without its border ring, which reads the neighbor tiles.
std::vector<uint8> NormalInterior(const std::vector<uint8>& normal, uint32 sideTexels)
{
    std::vector<uint8> interior;
    for (uint32 z = 1; z + 1 < sideTexels; ++z)
        interior.insert(interior.end(), normal.begin() + (static_cast<std::size_t>(z) * sideTexels + 1u) * 4u,
                        normal.begin() + (static_cast<std::size_t>(z) * sideTexels + sideTexels - 1u) * 4u);
    return interior;
}

// Counts resident tiles of `tiled` currently at `lod`.
uint32 CountTilesAtLod(const TiledTerrainData& tiled, TileLodState lod)
{
    uint32 count = 0;
    for (const auto& [coord, tile] : tiled.Tiles)
    {
        if (tile && tile->LodState == lod)
            ++count;
    }
    return count;
}

// A flat terrain of 4 km a side at a sample every 4 m: its 1025 samples a side load in a few frames, and a page's
// distance from a camera at a corner differs from its distance from the origin.
constexpr float32 kPagedTerrainSize = 4096.0f;
constexpr float32 kPagedSamplesPerMeter = 0.25f;
// The far clip of the view over the paged terrain, in meters.
constexpr float32 kPagedViewFar = 8000.0f;
// Frames in a row that hold every wanted surface page before the surface stream counts as settled.
constexpr uint32 kSettledSurfaceFrames = 5;

// A published splat store on the surface lattice of `config`, every texel of every page on layer 0.
std::shared_ptr<const PageStreaming::PageStoreAccess> UniformSplatStore(const std::filesystem::path& file,
                                                                        const TiledTerrainConfig& config)
{
    const PageStreaming::PageStoreHeader header = MakeSurfaceStoreHeader(config, PageStreaming::PageFieldKind::Splat, 1u);
    const PageStreaming::PageStoreLayout layout = PageStreaming::MakePageStoreLayout(header);
    const uint32 stride = PageStreaming::PageStrideTexels(header.Format);
    const uint32 texelBytes = PageStreaming::PageTexelBytes(header.Format);
    std::vector<uint8> page(static_cast<std::size_t>(stride) * stride * texelBytes, 0u);
    for (std::size_t texel = 0; texel < page.size(); texel += texelBytes)
        page[texel] = 255u;
    PageStreaming::PageStoreWriter writer;
    if (!writer.Create(file, layout).empty())
        return nullptr;
    {
        PageStreaming::PageStorePatcher patcher(writer, nullptr);
        for (uint32 level = 0; level < layout.Levels.size(); ++level)
            for (uint32 pz = 0; pz < layout.Levels[level].PagesZ; ++pz)
                for (uint32 px = 0; px < layout.Levels[level].PagesX; ++px)
                    if (!patcher.WritePage(PageStreaming::PageAddress{0, static_cast<uint8>(level), px, pz}, page))
                        return nullptr;
    }
    if (!writer.Finish().empty())
        return nullptr;
    auto access = std::make_shared<PageStreaming::PageStoreAccess>(PageStreaming::PageFieldKind::Splat, header);
    return access->Publish(file).empty() ? access : nullptr;
}

// The counts of the surface stream of the terrain pages; empty when no surface stream runs.
std::optional<PageStreamCounts> SurfaceStream()
{
    std::vector<PageStreamCounts> streams;
    TerrainService::Get().GetTerrainPages().StreamCounts(streams);
    const auto surface = std::ranges::find(streams, true, &PageStreamCounts::Surface);
    if (surface == streams.end())
        return std::nullopt;
    return *surface;
}

// The counts of the height stream of the terrain pages; empty when no height stream runs.
std::optional<PageStreamCounts> HeightStream()
{
    std::vector<PageStreamCounts> streams;
    TerrainService::Get().GetTerrainPages().StreamCounts(streams);
    const auto height = std::ranges::find(streams, false, &PageStreamCounts::Surface);
    if (height == streams.end())
        return std::nullopt;
    return *height;
}

// A camera at `eye` looking straight toward `target` (offset along +Z when `eye` is directly above `target`).
Rendering::CameraData CameraLookingAt(const Mathematics::Vector3& eye, const Mathematics::Vector3& target)
{
    Rendering::CameraData camera{};
    const Mathematics::Vector3 delta = target - eye;
    const Mathematics::Vector3 up =
        (delta.x * delta.x + delta.z * delta.z) < 1e-4f ? Mathematics::Vector3{0.0f, 0.0f, 1.0f}
                                                        : Mathematics::Vector3{0.0f, 1.0f, 0.0f};
    camera.view = Mathematics::MakeLookAtLH(eye, target, up);
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.5f, 0.5f, 20000.0f);
    camera.cameraPos = Mathematics::Vector4(eye.x, eye.y, eye.z, 0.0f);
    Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition::FromVector3(eye));
    return camera;
}

// Whether `stream` wants surface pages and holds every one of them.
bool HoldsEveryWantedPage(const PageStreamCounts& stream)
{
    bool wantsAny = false;
    for (const PageLevelCounts& level : stream.Levels)
    {
        if (level.Resident != level.Wanted)
            return false;
        wantsAny = wantsAny || level.Wanted > 0u;
    }
    return wantsAny;
}

// The pages of `stream` that its loads made and that its levels hold: it changes when a page arrives.
uint64 ArrivedPages(const std::optional<PageStreamCounts>& stream)
{
    if (!stream)
        return 0;
    uint64 arrived = stream->PagesProduced;
    for (const PageLevelCounts& level : stream->Levels)
        arrived += level.Resident;
    return arrived;
}

// `kept` wants and holds on every level what `last` wanted and held.
void ExpectTheSameRequest(const PageStreamCounts& last, const PageStreamCounts& kept)
{
    ASSERT_EQ(kept.Levels.size(), last.Levels.size());
    for (std::size_t level = 0; level < last.Levels.size(); ++level)
    {
        EXPECT_EQ(kept.Levels[level].Wanted, last.Levels[level].Wanted) << "level " << level;
        EXPECT_EQ(kept.Levels[level].Resident, last.Levels[level].Resident) << "level " << level;
    }
}

// A camera at `eye` that looks at the origin, with its eye set as ViewRegistry::SetCameraData requires.
Rendering::CameraData CameraLookingAtOrigin(const Mathematics::Vector3& eye)
{
    Rendering::CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eye, Mathematics::Vector3{}, Mathematics::Vector3{0.0f, 1.0f, 0.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.5f, 0.5f, kPagedViewFar);
    camera.cameraPos = Mathematics::Vector4(eye.x, eye.y, eye.z, 0.0f);
    Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition::FromVector3(eye));
    return camera;
}

class TerrainAtlasPatchCountsTest : public ::testing::TestWithParam<Rendering::GraphicsAPI>
{
protected:
    void SetUp() override
    {
        Rendering::DeviceDesc desc{};
        desc.preferredAPI = GetParam();
        desc.enableDynamicRendering = true;
        std::string skipReason;
        m_Device = TestUtils::AcquireRecordedTestDevice(desc, m_OwnDevice, skipReason);
        if (!m_Device)
            GTEST_SKIP() << skipReason;
        // The engine owns the job pool the tile streaming runs on.
        m_Workspace = std::make_unique<TestUtils::ScopedTempDir>(TestUtils::MakeUniqueTempDirectory("ge-atlas-patch-counts"));
        std::filesystem::create_directories(m_Workspace->Path() / "Assets");
        EngineCore& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = m_Workspace->Path().string();
        config.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(config));
        m_OwnsTerrainService = !TerrainService::IsInitialized();
        if (m_OwnsTerrainService)
            TerrainService::Initialize();

        m_Services = std::make_unique<Engine::Renderer::RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device));
        m_Feature = &m_Services->EnsureFeature<TerrainRenderFeature>();
        ASSERT_TRUE(m_Feature->Initialize(m_Device));
        m_Extraction = std::make_unique<TerrainExtractionSystem>(m_Services.get());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Extraction.reset();
        m_ReferenceExtraction.reset();
        if (TerrainService::IsInitialized())
        {
            ReleaseTiledTerrains(m_World);
            ReleaseTiledTerrains(m_ReferenceWorld);
            if (m_OwnsTerrainService)
                TerrainService::Shutdown();
        }
        m_Device->WaitForIdle();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        EngineCore::GetInstance().Shutdown();
        if (m_OwnDevice)
            m_OwnDevice->Shutdown();
        m_OwnDevice.reset();
    }

    void ReleaseTiledTerrains(ECS::World& world)
    {
        world.Query<ECS::Write<Components::Terrain>>().Each(
            [this](Components::Terrain& terrain)
            {
                const TiledTerrainHandle handle{terrain.TiledTerrainHandle, terrain.TiledTerrainGeneration};
                if (const TiledTerrainData* tiled = TerrainService::Get().GetTiledTerrainData(handle))
                    m_Feature->ReleaseTerrainResources(
                        TerrainHandle{tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration});
                TerrainService::Get().DestroyTiledTerrain(handle);
            });
    }

    // A Flat terrain of `tilesInRow` by `rows` tiles at `heightScale` in `world`, provisioned by one update of `extraction`.
    static ECS::EntityHandle AddFlatTerrain(ECS::World& world, TerrainExtractionSystem& extraction,
                                            float32 heightScale, uint32 tilesInRow, uint32 rows = 1u)
    {
        Components::Terrain terrain;
        terrain.SizeX = kTileWorld * static_cast<float32>(tilesInRow);
        terrain.SizeZ = kTileWorld * static_cast<float32>(rows);
        terrain.SamplesPerMeter = 1.0f;
        terrain.HeightScale = heightScale;
        terrain.BaseSource = Components::TerrainBaseSource::Flat;
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, terrain);
        world.AddComponentImmediate(entity, Components::WorldTransform{});
        extraction.Update(world, 1.0f / 60.0f);
        return entity;
    }

    static const TiledTerrainData* TiledTerrainOf(const ECS::World& world, ECS::EntityHandle entity)
    {
        const Components::Terrain* terrain = world.GetComponent<Components::Terrain>(entity);
        return TerrainService::Get().GetTiledTerrainData(
            TiledTerrainHandle{terrain->TiledTerrainHandle, terrain->TiledTerrainGeneration});
    }

    const TiledTerrainData& AddAtlasTerrain()
    {
        m_Entity = AddFlatTerrain(m_World, *m_Extraction, Components::Terrain{}.HeightScale, kTilesInRow);
        const TiledTerrainData* tiled = TiledTerrainOf(m_World, m_Entity);
        EXPECT_NE(tiled, nullptr);
        return *tiled;
    }

    // Whether the device runs the CBT arm that reads height and surface pages.
    bool DeviceReadsPages() const
    {
        return !CBTTerrain::CBTDeviceRunsNarrowArm(m_Device->PreferredShaderSource() == Rendering::ShaderSourceKind::Wgsl,
                                                   m_Device->GetCapabilities().supportsShaderInt64);
    }

    // A flat terrain of kPagedTerrainSize centered at the origin whose heights and surface are paged: no modifier
    // applies to it, and its surface reads a splat store on its lattice. Null when the terrain or its store failed.
    TiledTerrainData* AddPagedTerrain()
    {
        Components::Terrain terrain;
        terrain.SizeX = kPagedTerrainSize;
        terrain.SizeZ = kPagedTerrainSize;
        terrain.SamplesPerMeter = kPagedSamplesPerMeter;
        terrain.BaseSource = Components::TerrainBaseSource::Flat;
        m_Entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Entity, terrain);
        m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        const Components::Terrain* provisioned = m_World.GetComponent<Components::Terrain>(m_Entity);
        TiledTerrainData* tiled = TerrainService::Get().GetTiledTerrainData(
            TiledTerrainHandle{provisioned->TiledTerrainHandle, provisioned->TiledTerrainGeneration});
        if (!tiled)
            return nullptr;
        tiled->PageOverlayCurrent = true;
        std::shared_ptr<const PageStreaming::PageStoreAccess> splat =
            UniformSplatStore(m_Workspace->Path() / "Assets" / "splat.gepage", tiled->Config);
        if (!splat)
            return nullptr;
        tiled->SurfacePages.Planes = {std::move(splat)};
        tiled->SurfacePages.PlaneMask = 1u;
        tiled->SurfacePages.PinnedLevelsBaked = true;
        return tiled;
    }

    // An editor Scene view through a new camera `camera`, armed only in the frames it is asked to render.
    Rendering::ViewId AddSceneView(const char* name, const Rendering::CameraData& camera,
                                   float32 cullingRange = kPagedViewFar)
    {
        const Rendering::CameraId id = m_Services->Views().AllocateCamera(name);
        m_Services->Views().SetCameraData(id, camera, {0.5f, cullingRange});
        return m_Services->Views().AllocateView(name, id, Rendering::ViewPurpose::EditorScene,
                                                Rendering::ViewParticipation::OnDemand);
    }

    // One frame: arms the views of `armed`, begins the views' frame and runs the extraction.
    void RenderFrame(std::initializer_list<Rendering::ViewId> armed, float32 deltaTime = 1.0f / 60.0f)
    {
        for (const Rendering::ViewId view : armed)
            m_Services->Views().RequestViewFrame(view);
        m_Services->Views().BeginFrame();
        m_Extraction->Update(m_World, deltaTime);
    }

    // Creates a 2x1 flat tiled terrain entity with an explicit streaming radius, provisioned on the next RenderFrame.
    ECS::EntityHandle CreateStreamedTwoTileTerrainEntity(float32 streamingRadius)
    {
        Components::Terrain terrain;
        terrain.SizeX = 2.0f * kTileWorld;
        terrain.SizeZ = kTileWorld;
        terrain.SamplesPerMeter = 1.0f;
        terrain.StreamingRadius = streamingRadius;
        terrain.BaseSource = Components::TerrainBaseSource::Flat;
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, terrain);
        m_World.AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    }

    // Renders frames with `view` armed at `deltaTime` until `tiled` holds `expectedTiles` non-empty tiles and
    // the job pool reports no pending tasks for `kSettledFrames` consecutive frames.
    bool WaitForTileStreamingQuiet(Rendering::ViewId view, const TiledTerrainData& tiled, uint32 expectedTiles,
                                   float32 deltaTime)
    {
        auto& pool = EngineCore::GetInstance().GetJobSystem();
        uint32 quietFrames = 0;
        for (Tests::StandstillGuard guard; guard.GoesOn();)
        {
            RenderFrame({view}, deltaTime);
            uint32 resident = 0;
            for (const auto& [coord, tile] : tiled.Tiles)
            {
                if (tile && tile->LodState != TileLodState::Empty)
                    ++resident;
            }
            const bool settledThisFrame = resident == expectedTiles && pool.GetPendingTasksApprox() == 0u;
            quietFrames = settledThisFrame ? quietFrames + 1u : 0u;
            if (quietFrames >= kSettledFrames)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    // Renders frames with `view` armed until the surface stream holds every page it wants for kSettledSurfaceFrames
    // frames in a row. Updates `modifiers` before each frame when not null; empty when it never settles.
    std::optional<PageStreamCounts> SettleSurfaceStream(Rendering::ViewId view,
                                                        TerrainModifierSystem* modifiers = nullptr)
    {
        uint32 settled = 0;
        std::optional<PageStreamCounts> stream;
        Tests::StandstillGuard guard;
        while (settled < kSettledSurfaceFrames && guard.GoesOn(ArrivedPages(stream)))
        {
            if (modifiers)
                modifiers->Update(m_World, 1.0f / 60.0f);
            RenderFrame({view});
            stream = SurfaceStream();
            settled = stream && HoldsEveryWantedPage(*stream) ? settled + 1u : 0u;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return settled == kSettledSurfaceFrames ? SurfaceStream() : std::nullopt;
    }

    // Renders frames with `view` armed until the height stream holds every page it wants for kSettledSurfaceFrames
    // frames in a row.
    bool SettleHeightStream(Rendering::ViewId view)
    {
        uint32 settled = 0;
        std::optional<PageStreamCounts> stream;
        Tests::StandstillGuard guard;
        while (settled < kSettledSurfaceFrames && guard.GoesOn(ArrivedPages(stream)))
        {
            RenderFrame({view});
            stream = HeightStream();
            settled = stream && HoldsEveryWantedPage(*stream) ? settled + 1u : 0u;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return settled == kSettledSurfaceFrames;
    }

    // Moves `view` to `camera`, settles its height pages, waits past the release and teleport holds, and drains the
    // quarantined slots so released GPU slots are immediately assignable on the next move.
    bool ParkViewAndReleaseUnwantedHeightSlots(Rendering::ViewId view, const Rendering::CameraData& camera)
    {
        constexpr uint32 kHoldDrainFrames = 45u; // 750 ms at 60 fps: past kPageReleaseHold and the 500 ms teleport hold
        constexpr uint32 kQuarantineDrainFrames = 4u;
        const Rendering::CameraId cameraId = m_Services->Views().FindViewDesc(view)->cameraId;
        m_Services->Views().SetCameraData(cameraId, camera, {0.5f, 20000.0f});
        if (!SettleHeightStream(view))
            return false;
        const PageStreaming::PageCache& cache =
            TerrainService::Get().GetTerrainPages().Residency().FieldCache(kHeightPageField);
        Tests::StandstillGuard guard;
        for (uint32 frame = 0; frame < kHoldDrainFrames || cache.Counts().Releasing != 0u; ++frame)
        {
            if (!guard.GoesOn(cache.Counts().Releasing))
                return false;
            RenderFrame({view});
        }
        for (uint32 frame = 0; frame < kQuarantineDrainFrames; ++frame)
            RenderFrame({view});
        return true;
    }

    std::unique_ptr<Rendering::IDevice> m_OwnDevice;
    Rendering::IDevice* m_Device = nullptr;
    std::unique_ptr<TestUtils::ScopedTempDir> m_Workspace;
    bool m_OwnsTerrainService = false;
    std::unique_ptr<Engine::Renderer::RenderServices> m_Services;
    TerrainRenderFeature* m_Feature = nullptr;
    std::unique_ptr<TerrainExtractionSystem> m_Extraction;
    ECS::World m_World;
    ECS::EntityHandle m_Entity;
    // A second scene for a test that compares two terrains; its own extraction keeps its own streaming and atlas.
    std::unique_ptr<TerrainExtractionSystem> m_ReferenceExtraction;
    ECS::World m_ReferenceWorld;
};

INSTANTIATE_TEST_SUITE_P(Interfaces, TerrainAtlasPatchCountsTest, ::testing::ValuesIn(TestUtils::GraphicsInterfacesInThisBuild()),
                         TestUtils::GraphicsInterfaceInstanceName);

// A tile arrives coarse and then Full: each frame counts its packs by kind, and its staging is three
// slot maps a whole pack, one a splat-only pack, the edge strips of a Full pack, and the coarse field. A
// parked frame counts nothing.
TEST_P(TerrainAtlasPatchCountsTest, EachFrameCountsItsSlotPacksAndTheirStaging)
{
    const TiledTerrainData& tiled = AddAtlasTerrain();
    ASSERT_TRUE(TiledRenderExtentUsesAtlas(ComputeTiledRenderExtent(tiled.Config)));
    AtlasResidencySnapshot residency;
    ASSERT_TRUE(m_Extraction->TryGetAtlasResidency(
        m_World.GetComponent<Components::Terrain>(m_Entity)->TiledTerrainHandle, residency));
    const uint64 slotStride = static_cast<uint64>(residency.TileRes) + 2ull * kAtlasApron;

    uint32 coarsePacks = 0;
    uint32 coarseSplatsFromStandIn = 0;
    uint32 fullPacks = 0;
    uint32 quietFrames = 0;
    uint32 frame = 0;
    for (Tests::StandstillGuard guard; guard.GoesOn() && quietFrames < kSettledFrames; ++frame)
    {
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        const TerrainAtlasPatchCounts& counts = tiled.AtlasPatchCounts;
        ExpectStagingMatchesThePacks(counts, slotStride, frame);
        coarsePacks += counts.CoarsePacks;
        coarseSplatsFromStandIn += counts.CoarseSplatsFromStandIn;
        fullPacks += counts.FullPacks;
        const bool packed = counts.CoarsePacks + counts.FullPacks + counts.SplatOnlyPacks > 0;
        quietFrames = packed || fullPacks == 0 ? 0 : quietFrames + 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(quietFrames, kSettledFrames) << "the window never settled";
    EXPECT_GT(coarsePacks, 0u) << "no tile was packed from its coarse stand-in";
    EXPECT_EQ(coarseSplatsFromStandIn, coarsePacks) << "a coarse pack did not take the stand-in's splat exactly once";
    EXPECT_GT(fullPacks, 0u) << "no tile was packed from its Full maps";

    const TerrainAtlasPatchCounts& parked = tiled.AtlasPatchCounts;
    EXPECT_EQ(parked.CoarsePacks + parked.FullPacks + parked.SplatOnlyPacks, 0u);
    EXPECT_EQ(parked.UploadBuffersCreated, 0u);
    EXPECT_EQ(parked.BytesStaged, 0u);
    EXPECT_EQ(parked.CoarseFieldRebuilds, 0u);

    // A paint changes only the splat of a resident tile: one splat-only pack.
    TerrainTileData* painted = nullptr;
    for (const auto& [coord, tile] : tiled.Tiles)
        if (tile && tile->LodState == TileLodState::Full)
            painted = tile.get();
    ASSERT_NE(painted, nullptr);
    painted->MarkSplatChanged();
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    const TerrainAtlasPatchCounts& paint = tiled.AtlasPatchCounts;
    EXPECT_EQ(paint.SplatOnlyPacks, 1u);
    EXPECT_EQ(paint.CoarsePacks + paint.FullPacks, 0u);
    ExpectStagingMatchesThePacks(paint, slotStride, frame);
}

// The parts of an extraction have a CPU profiler row each: the parts of a terrain once for each terrain, through the
// atlas and through the unified texture set, and the others once a frame. Each terrain uploads its color map, and one
// with grass its grass control too.
TEST_P(TerrainAtlasPatchCountsTest, AnExtractionHasAProfilerRowForEachPart)
{
    AddFlatTerrain(m_World, *m_Extraction, Components::Terrain{}.HeightScale, kTilesInRow);
    const ECS::EntityHandle unified =
        AddFlatTerrain(m_World, *m_Extraction, Components::Terrain{}.HeightScale, kUnifiedTilesInRow);
    m_World.AddComponentImmediate(unified, Components::TerrainGrass{});

    TerrainTests::BeginProfiledFrame();
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    const TerrainTests::ProfiledFrame frame = TerrainTests::EndProfiledFrame();
    const auto calls = [&frame](std::string_view name)
    {
        const Profiling::CpuProfiler::Sample* scope = TerrainTests::FindScope(frame, name);
        return scope ? scope->count : 0u;
    };
    EXPECT_EQ(calls("Terrain.SurfaceRules"), 1u);
    EXPECT_EQ(calls("Terrain.GroundPoints"), 1u);
    EXPECT_EQ(calls("Terrain.Publish"), 1u);
    EXPECT_EQ(calls("Terrain.Materials"), 2u);
    EXPECT_EQ(calls("Terrain.GrassParams"), 2u);
    EXPECT_EQ(calls("Terrain.FieldUpload"), 3u);
}

// A Height Scale drag on a noise terrain with no modifier packs no tile while it writes. One more write after the first
// remade normals are taken drops the older remakes; then each resident Full tile is packed once, a few a frame, and each
// normal's interior equals the normal of a terrain made at that last scale.
TEST_P(TerrainAtlasPatchCountsTest, AHeightScaleDragPacksEachResidentTileOnceAfterItToTheNormalsOfTheFinalScale)
{
    constexpr float32 kMadeScale = 256.0f;
    constexpr float32 kDragEndScale = 384.0f;
    constexpr float32 kEditedScale = 512.0f;
    struct TileNormal
    {
        TileCoord Coord;
        std::vector<uint8> Normal;
        uint32 SideTexels = 0;
    };
    std::vector<TileNormal> madeAtTheEditedScale;
    {
        m_ReferenceExtraction = std::make_unique<TerrainExtractionSystem>(m_Services.get());
        SpawnGeneratedNoiseVolume(m_ReferenceWorld);
        const ECS::EntityHandle entity =
            AddFlatTerrain(m_ReferenceWorld, *m_ReferenceExtraction, kEditedScale, kTilesInRow);
        const TiledTerrainData* reference = TiledTerrainOf(m_ReferenceWorld, entity);
        ASSERT_NE(reference, nullptr);
        ASSERT_TRUE(SettleTheAtlas(*m_ReferenceExtraction, m_ReferenceWorld, *reference))
            << "the window of the terrain made at the edited scale never settled";
        for (const auto& [coord, tile] : reference->Tiles)
            if (tile && tile->LodState == TileLodState::Full)
                madeAtTheEditedScale.push_back(TileNormal{coord, tile->Normalmap, tile->NormalmapWidth});
        m_ReferenceExtraction.reset();
        ReleaseTiledTerrains(m_ReferenceWorld);
        m_ReferenceWorld.DestroyEntityImmediate(entity);
    }

    SpawnGeneratedNoiseVolume(m_World);
    m_Entity = AddFlatTerrain(m_World, *m_Extraction, kMadeScale, kTilesInRow);
    const TiledTerrainData* edited = TiledTerrainOf(m_World, m_Entity);
    ASSERT_NE(edited, nullptr);
    ASSERT_TRUE(SettleTheAtlas(*m_Extraction, m_World, *edited)) << "the window never settled";
    const Components::Terrain* terrain = m_World.GetComponent<Components::Terrain>(m_Entity);
    const TiledTerrainHandle provisioned{terrain->TiledTerrainHandle, terrain->TiledTerrainGeneration};
    AtlasResidencySnapshot residency;
    ASSERT_TRUE(m_Extraction->TryGetAtlasResidency(provisioned.Index, residency));
    const uint32 resident = residency.ResidentCount;
    ASSERT_GT(resident, kRemakesTakenPerFrame) << "the window holds too few tiles to show the per-frame bound";

    for (uint32 write = 1; write <= kDragWrites; ++write)
    {
        m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->HeightScale =
            kMadeScale + (kDragEndScale - kMadeScale) * static_cast<float32>(write) / kDragWrites;
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        EXPECT_EQ(edited->AtlasPatchCounts.FullPacks, 0u) << "write " << write << " packed tiles in its frame";
    }
    // The drag goes on once the first remade normals are taken: the jobs in flight and the results that wait are
    // of a value that is gone, and none of them may reach a tile.
    for (Tests::StandstillGuard guard; guard.GoesOn() && edited->AtlasPatchCounts.FullPacks == 0;)
    {
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_GT(edited->AtlasPatchCounts.FullPacks, 0u) << "no remade normal was taken after the drag";
    ASSERT_LT(edited->AtlasPatchCounts.FullPacks, resident) << "every tile was taken in one frame";
    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->HeightScale = kEditedScale;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_EQ(edited->AtlasPatchCounts.FullPacks, 0u) << "the last write packed tiles in its frame";

    uint32 packedAfterTheDrag = 0;
    uint32 quietFrames = 0;
    uint32 frame = 0;
    // The remake jobs run on workers, so frames with no pack can come between two packs: the quiet frames count only
    // after every resident tile is packed, and show that no tile is packed twice.
    for (Tests::StandstillGuard guard; guard.GoesOn(packedAfterTheDrag) && quietFrames < kSettledFrames; ++frame)
    {
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        const uint32 packs = edited->AtlasPatchCounts.FullPacks + edited->AtlasPatchCounts.CoarsePacks;
        EXPECT_LE(packs, kRemakesTakenPerFrame) << "frame " << frame << " after the drag";
        packedAfterTheDrag += packs;
        quietFrames = packs > 0 || packedAfterTheDrag < resident ? 0 : quietFrames + 1;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(quietFrames, kSettledFrames)
        << "the window never settled after the drag: " << packedAfterTheDrag << " of " << resident
        << " resident tiles packed";
    EXPECT_EQ(packedAfterTheDrag, resident) << "a resident tile was not packed exactly once after the drag";
    terrain = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_EQ(terrain->TiledTerrainHandle, provisioned.Index) << "the edit made the tile set again";
    ASSERT_EQ(terrain->TiledTerrainGeneration, provisioned.Generation) << "the edit made the tile set again";

    uint32 compared = 0;
    for (const TileNormal& made : madeAtTheEditedScale)
    {
        const auto it = edited->Tiles.find(made.Coord);
        if (it == edited->Tiles.end() || !it->second || it->second->LodState != TileLodState::Full)
            continue;
        const TerrainTileData& tile = *it->second;
        const std::size_t bytes = static_cast<std::size_t>(made.SideTexels) * made.SideTexels * 4u;
        ASSERT_GE(made.SideTexels, 3u);
        ASSERT_EQ(made.Normal.size(), bytes);
        ASSERT_EQ(tile.Normalmap.size(), bytes);
        std::vector<uint8> atTheMadeScale;
        uint32 width = 0;
        uint32 height = 0;
        GenerateNormalmapFromHeightfield(tile.Heightfield(), edited->Config.TileWorldSize, edited->Config.TileWorldSize,
                                         kMadeScale, atTheMadeScale, width, height);
        ASSERT_NE(NormalInterior(atTheMadeScale, made.SideTexels), NormalInterior(made.Normal, made.SideTexels))
            << "tile (" << made.Coord.X << ", " << made.Coord.Z << "): the two scales give one normal";
        EXPECT_EQ(NormalInterior(tile.Normalmap, made.SideTexels), NormalInterior(made.Normal, made.SideTexels))
            << "tile (" << made.Coord.X << ", " << made.Coord.Z << ") keeps the normal of the old height scale";
        ++compared;
    }
    EXPECT_GT(compared, 0u) << "no tile is Full in both terrains";
}

// A remade normal packs heights that its slot holds already, so its pack publishes no height change: the CBT moves the
// tile's corners to a new Height Scale in the same frame as its neighbors'. A height edit still publishes one.
TEST_P(TerrainAtlasPatchCountsTest, AnAppliedNormalPublishesNoHeightChange)
{
    const TiledTerrainData& tiled = AddAtlasTerrain();
    ASSERT_TRUE(SettleTheAtlas(*m_Extraction, m_World, tiled)) << "the window never settled";
    AtlasResidencySnapshot residency;
    ASSERT_TRUE(m_Extraction->TryGetAtlasResidency(
        m_World.GetComponent<Components::Terrain>(m_Entity)->TiledTerrainHandle, residency));
    const TerrainHandle source{tiled.GlobalGpuHandleIndex, tiled.GlobalGpuHandleGeneration};
    CBTTerrain::HeightChangeSets changes;
    uint64 version = 0;

    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->HeightScale = 2.0f * Components::Terrain{}.HeightScale;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    m_Feature->TakeHeightChanges(source, changes, version);
    uint32 packed = 0;
    Tests::StandstillGuard guard;
    for (uint32 frame = 0; guard.GoesOn(packed) && packed < residency.ResidentCount; ++frame)
    {
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        const uint32 packs = tiled.AtlasPatchCounts.FullPacks + tiled.AtlasPatchCounts.CoarsePacks;
        packed += packs;
        EXPECT_FALSE(m_Feature->TakeHeightChanges(source, changes, version))
            << "frame " << frame << ": the pack of " << packs << " applied normals published a height change";
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(packed, residency.ResidentCount) << "not every resident tile took its remade normal";

    TerrainTileData* edited = nullptr;
    for (const auto& [coord, tile] : tiled.Tiles)
        if (tile && tile->LodState == TileLodState::Full)
            edited = tile.get();
    ASSERT_NE(edited, nullptr);
    edited->MarkFullDirty();
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_TRUE(m_Feature->TakeHeightChanges(source, changes, version)) << "a height edit published no height change";
}

// The same on a terrain small enough for the unified texture set: an applied normal uploads no heights, so it
// publishes no height change. A height edit still publishes one.
TEST_P(TerrainAtlasPatchCountsTest, AnAppliedNormalOfTheUnifiedTexturePublishesNoHeightChange)
{
    m_Entity = AddFlatTerrain(m_World, *m_Extraction, Components::Terrain{}.HeightScale, kUnifiedTilesInRow);
    const TiledTerrainData* tiled = TiledTerrainOf(m_World, m_Entity);
    ASSERT_NE(tiled, nullptr);
    ASSERT_FALSE(TiledRenderExtentUsesAtlas(ComputeTiledRenderExtent(tiled->Config)));
    const uint32 full = SettleTheTiles(*m_Extraction, m_World, *tiled);
    ASSERT_GT(full, 0u) << "the tiles never settled";
    const TerrainHandle source{tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration};
    CBTTerrain::HeightChangeSets changes;
    uint64 version = 0;

    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->HeightScale = 2.0f * Components::Terrain{}.HeightScale;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    m_Feature->TakeHeightChanges(source, changes, version);
    uint32 applied = 0;
    Tests::StandstillGuard guard;
    for (uint32 frame = 0; guard.GoesOn(applied) && applied < full; ++frame)
    {
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        const uint32 applies = tiled->NormalRemakeCounts.NormalsApplied;
        applied += applies;
        EXPECT_FALSE(m_Feature->TakeHeightChanges(source, changes, version))
            << "frame " << frame << ": the upload of " << applies << " applied normals published a height change";
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(applied, full) << "not every Full tile took its remade normal";

    TerrainTileData* edited = nullptr;
    for (const auto& [coord, tile] : tiled->Tiles)
        if (tile && tile->LodState == TileLodState::Full)
            edited = tile.get();
    ASSERT_NE(edited, nullptr);
    edited->MarkFullDirty();
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_TRUE(m_Feature->TakeHeightChanges(source, changes, version)) << "a height edit published no height change";
}

namespace
{
// A valley along X whose floor sits `kValleyOffset` samples before the edge of tiles 0 and 1: a parabola near the
// floor, its tangent past it, so the slope at the shared edge is small against the curvature. There a one-sided
// difference is 1/8 off the central one and half the central one is 1/2 off.
constexpr float32 kValleyOffset = 4.0f;
constexpr float32 kValleyHalfWidth = 16.0f;
constexpr float32 kValleyCurvature = 1e-5f; // normalized height per sample squared

float32 ValleyHeight(float32 latticeX, float32 floorX)
{
    const float32 d = std::abs(latticeX - floorX);
    const float32 rise = d <= kValleyHalfWidth ? d * d : 2.0f * kValleyHalfWidth * d - kValleyHalfWidth * kValleyHalfWidth;
    return 0.5f + kValleyCurvature * rise;
}

// The float16 slope component `component` (0 is dh/dx) of texel (x, z) in an R16G16_FLOAT normal map `width` wide.
float32 StoredSlope(const std::vector<uint8>& normalmap, uint32 width, uint32 x, uint32 z, uint32 component)
{
    uint16 half = 0;
    std::memcpy(&half, &normalmap[(static_cast<std::size_t>(z) * width + x) * 4u + component * 2u], sizeof(half));
    return Mathematics::HalfToFloat(half);
}
} // namespace

// Two Full tiles of the unified texture set share their edge texel. Each tile's copy holds the central difference
// across both tiles' heights, as an interior texel does: not half of it (a side clamped to the edge sample) and not a
// one-sided difference. The half slope drew a line where a steep face crossed the edge.
TEST_P(TerrainAtlasPatchCountsTest, TheSharedEdgeTexelOfTwoUnifiedTilesHoldsTheSlopeAcrossBoth)
{
    m_Entity = AddFlatTerrain(m_World, *m_Extraction, Components::Terrain{}.HeightScale, kUnifiedTilesInRow);
    const TiledTerrainData* tiled = TiledTerrainOf(m_World, m_Entity);
    ASSERT_NE(tiled, nullptr);
    ASSERT_FALSE(TiledRenderExtentUsesAtlas(ComputeTiledRenderExtent(tiled->Config)));
    ASSERT_GT(SettleTheTiles(*m_Extraction, m_World, *tiled, 2u), 1u) << "the tiles never settled";
    const auto leftIt = tiled->Tiles.find(TileCoord{0, 0});
    const auto rightIt = tiled->Tiles.find(TileCoord{1, 0});
    ASSERT_TRUE(leftIt != tiled->Tiles.end() && rightIt != tiled->Tiles.end());
    TerrainTileData& left = *leftIt->second;
    TerrainTileData& right = *rightIt->second;
    ASSERT_EQ(left.LodState, TileLodState::Full);
    ASSERT_EQ(right.LodState, TileLodState::Full);

    const uint32 res = left.Heightfield().GetWidth();
    const uint32 last = res - 1u;
    const float32 floorX = static_cast<float32>(last) - kValleyOffset;
    for (TerrainTileData* tile : {&left, &right})
    {
        const uint32 firstX = tile == &left ? 0u : last;
        for (uint32 z = 0; z < res; ++z)
            for (uint32 x = 0; x < res; ++x)
                tile->WritableHeightfield().SetSample(x, z, ValleyHeight(static_cast<float32>(firstX + x), floorX));
        // No modifier system runs here: the tile ends its arrival bake as the modifier bake does, so the upload
        // sends the splat and the normal with the heights.
        tile->MarkModifiersApplied();
        tile->MarkFullDirty();
        tile->MarkSplatChanged();
    }
    // The upload takes the edit within a few frames: its normal is then current for the heights.
    const auto uploaded = [](const TerrainTileData& tile)
    { return !tile.HeightfieldDirty && !tile.SplatmapDirty && tile.NormalmapVersion == tile.HeightfieldVersion; };
    for (Tests::StandstillGuard guard; guard.GoesOn() && !(uploaded(left) && uploaded(right));)
    {
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(uploaded(left) && uploaded(right)) << "the edit was never uploaded";

    const float32 heightScale = m_World.GetComponent<Components::Terrain>(m_Entity)->HeightScale;
    const float32 spacing = kTileWorld / static_cast<float32>(last);
    const uint32 z = res / 2u;
    const float32 across =
        (right.Heightfield().GetSample(1u, z) - left.Heightfield().GetSample(last - 1u, z)) * heightScale / (2.0f * spacing);
    const float32 oneSided =
        (left.Heightfield().GetSample(last, z) - left.Heightfield().GetSample(last - 1u, z)) * heightScale / spacing;
    ASSERT_GT(std::abs(across - oneSided), 0.1f * std::abs(across)) << "the valley does not tell the differences apart";
    // A float16 holds 11 significant bits: 2e-3 of the slope bounds its rounding.
    EXPECT_NEAR(StoredSlope(left.Normalmap, res, last, z, 0u), across, 2e-3f * std::abs(across))
        << "the left tile's copy of the shared edge texel";
    EXPECT_NEAR(StoredSlope(right.Normalmap, res, 0u, z, 0u), across, 2e-3f * std::abs(across))
        << "the right tile's copy of the shared edge texel";
}

// A paged terrain keeps its surface stream through a frame that no view renders: the stream still wants and holds
// the pages of its last view, and the view's next frame loads none of them again.
TEST_P(TerrainAtlasPatchCountsTest, AFrameWithNoViewKeepsTheSurfaceStreamOfAPagedTerrain)
{
    if (!DeviceReadsPages())
        GTEST_SKIP() << "the narrow CBT arm reads no surface pages";
    ASSERT_NE(AddPagedTerrain(), nullptr);
    const Rendering::ViewId scene = AddSceneView("Scene View", CameraLookingAtOrigin({0.0f, 60.0f, -200.0f}));
    const std::optional<PageStreamCounts> viewed = SettleSurfaceStream(scene);
    ASSERT_TRUE(viewed) << "the view's surface pages never all loaded";

    RenderFrame({});
    ASSERT_FALSE(m_Services->Views().FindViewDesc(scene)->RenderedByPipeline());
    const std::optional<PageStreamCounts> unviewed = SurfaceStream();
    ASSERT_TRUE(unviewed) << "the frame with no view ended the surface stream";
    ExpectTheSameRequest(*viewed, *unviewed);

    RenderFrame({scene});
    const std::optional<PageStreamCounts> next = SurfaceStream();
    ASSERT_TRUE(next);
    EXPECT_EQ(next->PagesProduced, viewed->PagesProduced) << "the view's next frame loads its surface pages again";
}

// A frame whose only view has a camera that is not set yet is a frame with no view: the surface stream keeps the
// request of its last view.
TEST_P(TerrainAtlasPatchCountsTest, AViewWhoseCameraIsUnsetKeepsTheSurfaceRequestOfTheLastView)
{
    if (!DeviceReadsPages())
        GTEST_SKIP() << "the narrow CBT arm reads no surface pages";
    const TiledTerrainData* tiled = AddPagedTerrain();
    ASSERT_NE(tiled, nullptr);
    // At a corner, away from the origin where an unset camera's eye is, so each page's distance tells the two apart.
    const float32 corner = -0.5f * kPagedTerrainSize;
    const Rendering::ViewId scene = AddSceneView("Scene View", CameraLookingAtOrigin({corner, 5.0f, corner}));
    ASSERT_TRUE(SettleSurfaceStream(scene)) << "the view's surface pages never all loaded";
    const TerrainSurfacePages& surface = TerrainService::Get().GetTerrainPages().Surface();
    const std::vector<PageStreaming::PageWant> viewed(surface.WantedPages(tiled->GlobalGpuHandleIndex).begin(),
                                                      surface.WantedPages(tiled->GlobalGpuHandleIndex).end());
    ASSERT_FALSE(viewed.empty());

    // A view as its owner allocates it, before the owner sets the camera: the camera's matrices are zero.
    const Rendering::ViewId unset = m_Services->Views().AllocateView(
        "Unset camera", m_Services->Views().AllocateCamera("Unset camera"), Rendering::ViewPurpose::EditorScene,
        Rendering::ViewParticipation::OnDemand);
    RenderFrame({unset});
    ASSERT_FALSE(m_Services->Views().FindViewDesc(scene)->RenderedByPipeline());
    ASSERT_TRUE(m_Services->Views().FindViewDesc(unset)->RenderedByPipeline());
    ASSERT_TRUE(SurfaceStream()) << "the frame with an unset camera ended the surface stream";
    const std::span<const PageStreaming::PageWant> kept = surface.WantedPages(tiled->GlobalGpuHandleIndex);
    ASSERT_EQ(kept.size(), viewed.size()) << "the frame with an unset camera changed the request";
    for (std::size_t page = 0; page < viewed.size(); ++page)
    {
        EXPECT_TRUE(kept[page].Address == viewed[page].Address) << "page " << page;
        EXPECT_EQ(kept[page].Distance, viewed[page].Distance) << "page " << page << ": not the last view's request";
    }
}

// Add Relief on a flat strip terrain replaces its tile set with a noise base that fits the whole-resident atlas.
// The surface stores open for the new set and the surface stream starts again from the new relief heights.
TEST_P(TerrainAtlasPatchCountsTest, AddReliefOnAStripTerrainStartsItsSurfaceStreamAgainFromTheNewHeights)
{
    if (!DeviceReadsPages())
        GTEST_SKIP() << "the narrow CBT arm reads no surface pages";

    HeightPageStoreLocation cache;
    cache.CacheDirectory = m_Workspace->Path() / "SurfaceCache";
    TerrainService::Get().SetHeightPageStoreLocation(cache);

    EnableTerrainModifierLifecycleEvents(m_World);
    m_Entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});
    Components::Terrain config;
    config.SizeX = kTileWorld * static_cast<float32>(kTilesInRow);
    config.SizeZ = kTileWorld;
    config.SamplesPerMeter = 1.0f;
    config.BaseSource = Components::TerrainBaseSource::Flat;
    const TerrainProvisioningResult provisioned =
        ProvisionTerrainEntity(m_World, m_Entity, config, Components::TerrainPlanetRelief{});
    ASSERT_TRUE(provisioned.Error.empty()) << provisioned.Error;
    m_World.SwapLifecycleEvents();

    const Rendering::ViewId scene = AddSceneView("Scene View", CameraLookingAtOrigin({0.0f, 60.0f, -200.0f}));
    TerrainModifierSystem modifiers;
    ASSERT_TRUE(SettleSurfaceStream(scene, &modifiers)) << "the flat strip terrain never started its surface stream";
    const Components::Terrain* beforeComponent = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_NE(beforeComponent, nullptr);
    const TiledTerrainHandle beforeHandle{beforeComponent->TiledTerrainHandle, beforeComponent->TiledTerrainGeneration};
    const TiledTerrainData* beforeTiled = TerrainService::Get().GetTiledTerrainData(beforeHandle);
    ASSERT_NE(beforeTiled, nullptr);
    ASSERT_TRUE(TiledRenderExtentUsesAtlas(ComputeTiledRenderExtent(beforeTiled->Config)));
    ASSERT_TRUE(beforeTiled->AtlasGpuBakeEligible);
    const std::shared_ptr<const PageStreaming::PageStoreAccess> beforeNormalStore =
        modifiers.SurfacePages().SurfaceStore(beforeHandle, PageStreaming::PageFieldKind::Normal);
    ASSERT_NE(beforeNormalStore, nullptr);
    const PageStreaming::PageAddress topPage{
        0, static_cast<uint8>(beforeNormalStore->Levels().size() - 1u), 0u, 0u};
    const PageStreaming::PageFetchOutcome beforeNormal = beforeNormalStore->Fetch(topPage);
    ASSERT_NE(beforeNormal.Bytes, nullptr);

    ASSERT_TRUE(SpawnGeneratedNoiseVolume(m_World).IsValid());
    m_World.SwapLifecycleEvents();

    const std::optional<PageStreamCounts> afterStream = SettleSurfaceStream(scene, &modifiers);
    const Components::Terrain* afterComponent = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_NE(afterComponent, nullptr);
    const TiledTerrainHandle afterHandle{afterComponent->TiledTerrainHandle, afterComponent->TiledTerrainGeneration};
    ASSERT_NE(afterHandle, beforeHandle) << "Add Relief did not replace the flat tile set";
    const TiledTerrainData* afterTiled = TerrainService::Get().GetTiledTerrainData(afterHandle);
    ASSERT_NE(afterTiled, nullptr);
    ASSERT_TRUE(afterTiled->Config.Base.Noise.has_value());
    ASSERT_TRUE(afterTiled->AtlasGpuBakeEligible);
    EXPECT_EQ(afterTiled->HeightBakeReport.Path, TerrainHeightBakePath::Gpu);
    ASSERT_TRUE(afterStream) << "no surface stream started again after Add Relief on the strip terrain";

    const std::shared_ptr<const PageStreaming::PageStoreAccess> afterNormalStore =
        modifiers.SurfacePages().SurfaceStore(afterHandle, PageStreaming::PageFieldKind::Normal);
    ASSERT_NE(afterNormalStore, nullptr);
    const PageStreaming::PageFetchOutcome afterNormal = afterNormalStore->Fetch(topPage);
    ASSERT_NE(afterNormal.Bytes, nullptr);
    EXPECT_NE(*afterNormal.Bytes, *beforeNormal.Bytes) << "the surface kept the flat normals from before Add Relief";
}

// A planar terrain authored below 0.01 samples per meter is provisioned one time at the minimum density,
// keeps its handle across frames, streams its Full tile, and holds a live unified texture set.
TEST_P(TerrainAtlasPatchCountsTest, APlanarTerrainBelowTheMinimumSampleDensityProvisionsOnceAndDrawsUnifiedSet)
{
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Planar;
    terrain.SizeX = 4096.0f;
    terrain.SizeZ = 4096.0f;
    terrain.HeightScale = 64.0f;
    terrain.SamplesPerMeter = 0.005f;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    m_Entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(m_Entity, terrain);
    m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});

    m_Extraction->Update(m_World, 1.0f / 60.0f);
    const Components::Terrain* provisioned = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_NE(provisioned, nullptr);
    const uint32 initialHandle = provisioned->TiledTerrainHandle;
    const uint32 initialGeneration = provisioned->TiledTerrainGeneration;
    ASSERT_NE(initialGeneration, 0u);

    constexpr uint32 kMinimumSettleRun = 3u * (kReprovisionSettleFrames + 1u);
    bool fullTileResident = false;
    Tests::StandstillGuard guard;
    for (uint32 frame = 0; guard.GoesOn() && (frame < kMinimumSettleRun || !fullTileResident); ++frame)
    {
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        auto command = m_Device->CreateCommandList(Rendering::IDevice::QueueType::Graphics);
        ASSERT_NE(command, nullptr);
        command->Begin();
        m_Feature->FlushPendingUploads(command.get());
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();

        provisioned = m_World.GetComponent<Components::Terrain>(m_Entity);
        ASSERT_NE(provisioned, nullptr);
        ASSERT_EQ(provisioned->TiledTerrainHandle, initialHandle) << "re-provisioned handle at frame " << frame;
        ASSERT_EQ(provisioned->TiledTerrainGeneration, initialGeneration)
            << "re-provisioned generation at frame " << frame;

        const TiledTerrainData* tiled = TerrainService::Get().GetTiledTerrainData(
            TiledTerrainHandle{initialHandle, initialGeneration});
        ASSERT_NE(tiled, nullptr);
        for (const auto& [coord, tile] : tiled->Tiles)
        {
            if (tile && tile->LodState == TileLodState::Full)
                fullTileResident = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // One more extraction tick publishes the flushed CBT height texture handle into active terrains.
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_TRUE(fullTileResident) << "the tile never finished streaming at Full detail";
    const TiledTerrainData* tiled = TerrainService::Get().GetTiledTerrainData(
        TiledTerrainHandle{initialHandle, initialGeneration});
    ASSERT_NE(tiled, nullptr);
    EXPECT_FLOAT_EQ(tiled->Config.SamplesPerMeter, Terrain::kMinSamplesPerMeter);

    const std::vector<TerrainInstanceInfo> active = m_Feature->GetActiveTerrains();
    ASSERT_EQ(active.size(), 1u);
    EXPECT_FALSE(active[0].AtlasBacked);
    EXPECT_TRUE(active[0].HeightmapTexture.IsValid()) << "unified heightmap texture is missing";
    EXPECT_TRUE(active[0].SplatmapTexture.IsValid()) << "unified splatmap texture is missing";
    EXPECT_GT(m_Feature->GetUnifiedTextureLiveBytes(), 0u);
}

// Alternating two distinct raw densities below 0.01 still clamps to the same 0.01 target at the
// extraction debounce site, so a terrain provisioned at 0.02 settles and re-provisions once at 0.01.
TEST_P(TerrainAtlasPatchCountsTest, AlternatingSubMinimumSampleDensitiesSettleIntoOneReprovision)
{
    Components::Terrain terrain{};
    terrain.Domain = Components::TerrainDomain::Planar;
    terrain.SizeX = 4096.0f;
    terrain.SizeZ = 4096.0f;
    terrain.HeightScale = 64.0f;
    terrain.SamplesPerMeter = 0.02f;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    m_Entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(m_Entity, terrain);
    m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});

    m_Extraction->Update(m_World, 1.0f / 60.0f);
    const Components::Terrain* component = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_NE(component, nullptr);
    const uint32 initialHandle = component->TiledTerrainHandle;
    const uint32 initialGeneration = component->TiledTerrainGeneration;
    ASSERT_NE(initialGeneration, 0u);
    const TiledTerrainData* initialTiled = TerrainService::Get().GetTiledTerrainData(
        TiledTerrainHandle{initialHandle, initialGeneration});
    ASSERT_NE(initialTiled, nullptr);
    ASSERT_FLOAT_EQ(initialTiled->Config.SamplesPerMeter, 0.02f);

    constexpr float32 kFirstSubMinimum = 0.002f;
    constexpr float32 kSecondSubMinimum = 0.005f;
    for (uint32 tick = 0; tick < kReprovisionSettleFrames; ++tick)
    {
        Components::Terrain* editable = m_World.GetComponentForWrite<Components::Terrain>(m_Entity);
        ASSERT_NE(editable, nullptr);
        editable->SamplesPerMeter = (tick % 2u == 0u) ? kFirstSubMinimum : kSecondSubMinimum;
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        component = m_World.GetComponent<Components::Terrain>(m_Entity);
        ASSERT_NE(component, nullptr);
        EXPECT_EQ(component->TiledTerrainHandle, initialHandle) << "re-provisioned early at tick " << tick;
        EXPECT_EQ(component->TiledTerrainGeneration, initialGeneration) << "re-provisioned early at tick " << tick;
    }

    Components::Terrain* editable = m_World.GetComponentForWrite<Components::Terrain>(m_Entity);
    ASSERT_NE(editable, nullptr);
    editable->SamplesPerMeter = (kReprovisionSettleFrames % 2u == 0u) ? kFirstSubMinimum : kSecondSubMinimum;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    component = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_NE(component, nullptr);
    ASSERT_TRUE(component->TiledTerrainHandle != initialHandle ||
                component->TiledTerrainGeneration != initialGeneration)
        << "alternating sub-minimum densities never settled to re-provision at the 0.01 minimum";

    const uint32 settledHandle = component->TiledTerrainHandle;
    const uint32 settledGeneration = component->TiledTerrainGeneration;
    const TiledTerrainData* reprovisioned = TerrainService::Get().GetTiledTerrainData(
        TiledTerrainHandle{settledHandle, settledGeneration});
    ASSERT_NE(reprovisioned, nullptr);
    EXPECT_FLOAT_EQ(reprovisioned->Config.SamplesPerMeter, Terrain::kMinSamplesPerMeter);

    // Further alternating sub-minimum ticks match the clamped 0.01 config and keep the settled handle.
    for (uint32 tick = 0; tick < 2u * (kReprovisionSettleFrames + 1u); ++tick)
    {
        editable = m_World.GetComponentForWrite<Components::Terrain>(m_Entity);
        ASSERT_NE(editable, nullptr);
        editable->SamplesPerMeter = (tick % 2u == 0u) ? kSecondSubMinimum : kFirstSubMinimum;
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        component = m_World.GetComponent<Components::Terrain>(m_Entity);
        ASSERT_NE(component, nullptr);
        EXPECT_EQ(component->TiledTerrainHandle, settledHandle);
        EXPECT_EQ(component->TiledTerrainGeneration, settledGeneration);
    }
}

// A live edit of Streaming Radius updates the tile streaming radius in place without rebuilding the
// tile set: growing streams farther tiles, shrinking unloads tiles beyond the hysteresis distance,
// and resetting to 0 restores the auto-derived radius.
TEST_P(TerrainAtlasPatchCountsTest, ALiveStreamingRadiusEditUpdatesTheStreamedTilesInPlace)
{
    constexpr float32 kSmallRadius = 1500.0f;
    constexpr float32 kLargeRadius = 4500.0f;
    constexpr uint32 kSmallRadiusTiles = 3u;  // centers at 0 and +/-1024 m are within 1500 m
    constexpr uint32 kShrinkRetainedTiles = 5u; // centers within 1500 * 1.5 = 2250 m stay resident
    constexpr uint32 kAutoRadiusTiles = 7u;   // centers within 3072 m (tx = 1..7)

    Components::Terrain terrain;
    terrain.SizeX = kTileWorld * static_cast<float32>(kTilesInRow);
    terrain.SizeZ = kTileWorld;
    terrain.SamplesPerMeter = 1.0f;
    terrain.StreamingRadius = kSmallRadius;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;

    // Derive the expected auto radius from the service's own creation path with StreamingRadius = 0.
    TiledTerrainConfig autoProbeConfig{};
    autoProbeConfig.WorldSizeX = terrain.SizeX;
    autoProbeConfig.WorldSizeZ = terrain.SizeZ;
    autoProbeConfig.HeightScale = terrain.HeightScale;
    autoProbeConfig.SamplesPerMeter = terrain.SamplesPerMeter;
    autoProbeConfig.StreamingRadius = 0.0f;
    const TiledTerrainHandle autoProbeHandle = TerrainService::Get().CreateTiledTerrain(autoProbeConfig);
    const TiledTerrainData* autoProbeData = TerrainService::Get().GetTiledTerrainData(autoProbeHandle);
    ASSERT_NE(autoProbeData, nullptr);
    const float32 expectedAutoRadius = autoProbeData->Config.StreamingRadius;
    TerrainService::Get().DestroyTiledTerrain(autoProbeHandle);
    ASSERT_GT(expectedAutoRadius, kSmallRadius);
    ASSERT_LT(expectedAutoRadius, kLargeRadius);

    m_Entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(m_Entity, terrain);
    m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});
    m_Extraction->Update(m_World, 1.0f / 60.0f);

    const Components::Terrain* liveComponent = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_NE(liveComponent, nullptr);
    const TiledTerrainHandle provisioned{liveComponent->TiledTerrainHandle, liveComponent->TiledTerrainGeneration};
    const TiledTerrainData* tiled = TiledTerrainOf(m_World, m_Entity);
    ASSERT_NE(tiled, nullptr);
    ASSERT_FLOAT_EQ(tiled->Config.StreamingRadius, kSmallRadius);
    ASSERT_EQ(SettleTheTiles(*m_Extraction, m_World, *tiled, kSmallRadiusTiles), kSmallRadiusTiles);
    EXPECT_EQ(tiled->Tiles.size(), kSmallRadiusTiles);

    // Growing StreamingRadius applies on the next tick and streams all 9 tiles without re-provisioning.
    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius = kLargeRadius;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    liveComponent = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_EQ(liveComponent->TiledTerrainHandle, provisioned.Index);
    ASSERT_EQ(liveComponent->TiledTerrainGeneration, provisioned.Generation);
    EXPECT_FLOAT_EQ(tiled->Config.StreamingRadius, kLargeRadius);
    EXPECT_EQ(SettleTheTiles(*m_Extraction, m_World, *tiled, kTilesInRow), kTilesInRow);
    EXPECT_EQ(tiled->Tiles.size(), kTilesInRow);
    AtlasResidencySnapshot residency;
    ASSERT_TRUE(m_Extraction->TryGetAtlasResidency(provisioned.Index, residency));
    EXPECT_EQ(residency.ResidentCount, kTilesInRow);

    // Shrinking StreamingRadius unloads tiles outside the hysteresis radius on that tick.
    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius = kSmallRadius;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    liveComponent = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_EQ(liveComponent->TiledTerrainHandle, provisioned.Index);
    ASSERT_EQ(liveComponent->TiledTerrainGeneration, provisioned.Generation);
    EXPECT_FLOAT_EQ(tiled->Config.StreamingRadius, kSmallRadius);
    EXPECT_EQ(tiled->Tiles.size(), kShrinkRetainedTiles);
    EXPECT_FALSE(tiled->Tiles.contains(TileCoord{0, 0}));
    EXPECT_FALSE(tiled->Tiles.contains(TileCoord{1, 0}));
    EXPECT_FALSE(tiled->Tiles.contains(TileCoord{7, 0}));
    EXPECT_FALSE(tiled->Tiles.contains(TileCoord{8, 0}));
    ASSERT_TRUE(m_Extraction->TryGetAtlasResidency(provisioned.Index, residency));
    EXPECT_EQ(residency.ResidentCount, kShrinkRetainedTiles);

    // Non-positive and non-finite inputs fall back to the auto radius without tearing down the tile set.
    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius = -100.0f;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_FLOAT_EQ(tiled->Config.StreamingRadius, expectedAutoRadius);

    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius = kSmallRadius;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    ASSERT_FLOAT_EQ(tiled->Config.StreamingRadius, kSmallRadius);

    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius =
        std::numeric_limits<float32>::quiet_NaN();
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_FLOAT_EQ(tiled->Config.StreamingRadius, expectedAutoRadius);

    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius = kSmallRadius;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    ASSERT_FLOAT_EQ(tiled->Config.StreamingRadius, kSmallRadius);

    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius =
        std::numeric_limits<float32>::infinity();
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_FLOAT_EQ(tiled->Config.StreamingRadius, expectedAutoRadius);

    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius = kSmallRadius;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    ASSERT_FLOAT_EQ(tiled->Config.StreamingRadius, kSmallRadius);

    // Resetting StreamingRadius to 0 restores the auto radius and streams tiles inside it.
    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius = 0.0f;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    liveComponent = m_World.GetComponent<Components::Terrain>(m_Entity);
    ASSERT_EQ(liveComponent->TiledTerrainHandle, provisioned.Index);
    ASSERT_EQ(liveComponent->TiledTerrainGeneration, provisioned.Generation);
    EXPECT_FLOAT_EQ(tiled->Config.StreamingRadius, expectedAutoRadius);
    EXPECT_EQ(SettleTheTiles(*m_Extraction, m_World, *tiled, kAutoRadiusTiles), kAutoRadiusTiles);
    EXPECT_EQ(tiled->Tiles.size(), kAutoRadiusTiles);
    EXPECT_FALSE(tiled->Tiles.contains(TileCoord{0, 0}));
    EXPECT_FALSE(tiled->Tiles.contains(TileCoord{8, 0}));
}

// After a camera cut past the teleport threshold, the height page residency raises its per-frame upload cap to
// UploadsPerFrameTeleport across the frames of the teleport hold window, then returns to UploadsPerFrame once
// the window ends.
TEST_P(TerrainAtlasPatchCountsTest, APlanarCameraCutUsesTheTeleportUploadBudgetAndReturnsToTheWalkCap)
{
    if (!DeviceReadsPages())
        GTEST_SKIP() << "the narrow CBT arm reads no height pages";

    constexpr float32 kLargeSize = 16384.0f;
    constexpr float32 kTightPixelError = 3.2f;
    constexpr uint32 kWalkCap = PageStreaming::PageResidencyBudget{}.UploadsPerFrame;
    constexpr uint32 kTeleportCap = PageStreaming::PageResidencyBudget{}.UploadsPerFrameTeleport;

    Components::Terrain terrain;
    terrain.SizeX = kLargeSize;
    terrain.SizeZ = kLargeSize;
    terrain.SamplesPerMeter = 1.0f;
    terrain.TargetPixelError = kTightPixelError;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    m_Entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(m_Entity, terrain);
    m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    const Components::Terrain* provisioned = m_World.GetComponent<Components::Terrain>(m_Entity);
    TiledTerrainData* tiled = TerrainService::Get().GetTiledTerrainData(
        TiledTerrainHandle{provisioned->TiledTerrainHandle, provisioned->TiledTerrainGeneration});
    ASSERT_NE(tiled, nullptr);
    tiled->PageOverlayCurrent = true;

    const Mathematics::Vector3 lookOffset{0.0f, -10.0f, 50.0f};
    const Mathematics::Vector3 lowPose{-4000.0f, 10.0f, 0.0f};
    const Mathematics::Vector3 farHighPose{4000.0f, 1500.0f, 0.0f};   // > 8 km from lowPose: camera cut
    const Mathematics::Vector3 nearHighPose{-4000.0f, 1500.0f, 0.0f}; // 1490 m above lowPose: below teleport threshold
    const Rendering::ViewId scene = AddSceneView("Scene View", CameraLookingAt(lowPose, lowPose + lookOffset));
    const Rendering::CameraId camera = m_Services->Views().FindViewDesc(scene)->cameraId;

    // Warm lowPose's height pages into the CPU page cache.
    ASSERT_TRUE(SettleHeightStream(scene)) << "initial low pose height pages never settled";
    const PageStreaming::PageCache& cache =
        TerrainService::Get().GetTerrainPages().Residency().FieldCache(kHeightPageField);
    const uint32 lowPoseResident = cache.ResidentCount();
    ASSERT_GT(lowPoseResident, kTeleportCap + kWalkCap)
        << "lowPose wants too few height pages to prove both the cut frame and the following hold frame";

    // Release lowPose's GPU slots while keeping its decoded pages in the CPU cache, then cut > 8 km back to lowPose.
    ASSERT_TRUE(ParkViewAndReleaseUnwantedHeightSlots(scene, CameraLookingAt(farHighPose, farHighPose + lookOffset)))
        << "far high pose never settled and drained unwanted GPU slots";
    ASSERT_GT(lowPoseResident - cache.ResidentCount(), kTeleportCap + kWalkCap)
        << "not enough lowPose GPU slots released to exercise two frames past UploadsPerFrame";

    m_Services->Views().SetCameraData(camera, CameraLookingAt(lowPose, lowPose + lookOffset), {0.5f, 20000.0f});
    RenderFrame({scene});
    EXPECT_EQ(cache.AssignsThisFrame(), kTeleportCap)
        << "the camera-cut frame did not raise the height page upload cap to UploadsPerFrameTeleport";

    // The very next frame (16.7 ms later) is still inside the teleport hold window, so it still assigns past 64.
    RenderFrame({scene});
    const uint32 nextFrameAssigns = cache.AssignsThisFrame();
    EXPECT_GT(nextFrameAssigns, kWalkCap)
        << "the frame after a camera cut dropped back to UploadsPerFrame before the hold window ended";
    EXPECT_LE(nextFrameAssigns, kTeleportCap);

    ASSERT_TRUE(SettleHeightStream(scene)) << "lowPose never settled after the cut";

    // Move < 2 km up to nearHighPose, let the hold window and GPU slots drain, then move < 2 km back to lowPose.
    ASSERT_TRUE(ParkViewAndReleaseUnwantedHeightSlots(scene, CameraLookingAt(nearHighPose, nearHighPose + lookOffset)))
        << "near high pose never settled and drained unwanted GPU slots";
    m_Services->Views().SetCameraData(camera, CameraLookingAt(lowPose, lowPose + lookOffset), {0.5f, 20000.0f});
    RenderFrame({scene});
    EXPECT_EQ(cache.AssignsThisFrame(), kWalkCap)
        << "a move below the teleport threshold after the hold window ended did not return to UploadsPerFrame";
    EXPECT_GT(cache.Counts().WentWithoutThisFrame(PageStreaming::PageWentWithout::UploadBudget), 0u);
}

// A spherical planet streams height pages without TileStreamingManager; a vertical 3D camera cut past the teleport
// threshold still raises its upload cap to UploadsPerFrameTeleport and returns to UploadsPerFrame after the hold.
TEST_P(TerrainAtlasPatchCountsTest, APlanetVerticalCameraCutUsesTheTeleportUploadBudgetWithoutTileStreaming)
{
    if (!DeviceReadsPages())
        GTEST_SKIP() << "the narrow CBT arm reads no height pages";

    constexpr float64 kPlanetRadius = 4000.0;
    constexpr float32 kTightPixelError = 2.0f;
    constexpr uint32 kWalkCap = PageStreaming::PageResidencyBudget{}.UploadsPerFrame;
    constexpr uint32 kTeleportCap = PageStreaming::PageResidencyBudget{}.UploadsPerFrameTeleport;

    Components::Terrain terrain;
    terrain.Domain = Components::TerrainDomain::Spherical;
    terrain.PlanetRadius = kPlanetRadius;
    terrain.SizeX = 1024.0f;
    terrain.SizeZ = 1024.0f;
    terrain.SamplesPerMeter = 1.0f;
    terrain.TargetPixelError = kTightPixelError;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    Components::TerrainPlanetRelief relief;
    relief.Amplitude = 20.0f;
    m_Entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(m_Entity, terrain);
    m_World.AddComponentImmediate(m_Entity, relief);
    m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});

    const Mathematics::Vector3 origin{};
    const Mathematics::Vector3 lowPose{0.0f, static_cast<float32>(kPlanetRadius) + 10.0f, 0.0f};
    const Mathematics::Vector3 orbitPose{0.0f, static_cast<float32>(kPlanetRadius) + 6000.0f, 0.0f};
    const Mathematics::Vector3 midPose{0.0f, static_cast<float32>(kPlanetRadius) + 1500.0f, 0.0f};
    const Rendering::ViewId scene = AddSceneView("Planet View", CameraLookingAt(lowPose, origin));
    const Rendering::CameraId camera = m_Services->Views().FindViewDesc(scene)->cameraId;

    ASSERT_TRUE(SettleHeightStream(scene)) << "initial low planet pose never settled";
    const PageStreaming::PageCache& cache =
        TerrainService::Get().GetTerrainPages().Residency().FieldCache(kHeightPageField);
    const uint32 lowPoseResident = cache.ResidentCount();
    ASSERT_GT(lowPoseResident, kTeleportCap)
        << "low planet pose wants too few height pages to observe UploadsPerFrameTeleport";

    ASSERT_TRUE(ParkViewAndReleaseUnwantedHeightSlots(scene, CameraLookingAt(orbitPose, origin)))
        << "orbit planet pose never settled and drained unwanted GPU slots";
    ASSERT_GT(lowPoseResident - cache.ResidentCount(), kTeleportCap)
        << "not enough planet GPU slots released at orbit pose";

    // Vertical 3D cut (dx == 0, dz == 0, dy == -5990 meters).
    m_Services->Views().SetCameraData(camera, CameraLookingAt(lowPose, origin), {0.5f, 20000.0f});
    RenderFrame({scene});
    EXPECT_EQ(cache.AssignsThisFrame(), kTeleportCap)
        << "a vertical planet camera cut did not raise the upload cap to UploadsPerFrameTeleport";

    ASSERT_TRUE(SettleHeightStream(scene)) << "planet low pose never settled after the cut";

    ASSERT_TRUE(ParkViewAndReleaseUnwantedHeightSlots(scene, CameraLookingAt(midPose, origin)))
        << "mid planet pose never settled and drained unwanted GPU slots";
    m_Services->Views().SetCameraData(camera, CameraLookingAt(lowPose, origin), {0.5f, 20000.0f});
    RenderFrame({scene});
    EXPECT_EQ(cache.AssignsThisFrame(), kWalkCap)
        << "a non-teleport planet move after the hold window ended did not return to UploadsPerFrame";

    const Components::Terrain* created = m_World.GetComponent<Components::Terrain>(m_Entity);
    if (created && (created->TerrainDataHandle != 0 || created->TerrainDataGeneration != 0))
    {
        const TerrainHandle single{created->TerrainDataHandle, created->TerrainDataGeneration};
        m_Feature->ReleaseTerrainResources(single);
        TerrainService::Get().DestroyTerrain(single);
    }
}

// A camera cut past TeleportThreshold driven through TerrainExtractionSystem::Update forwards teleport mode to
// TileStreamingManager: arriving tiles stay Coarse for the full hold window and upgrade to Full once the hold ends.
TEST_P(TerrainAtlasPatchCountsTest, ATiledTerrainCameraCutHoldsTileStreamingAtCoarseUntilTheTeleportWindowEnds)
{
    constexpr float32 kCullingRange = 1024.0f;
    // Without GPU pages, TileStreamingRadius uses max(StreamingRadius, MaxFarClip + tileSize) = 2048 m.
    constexpr float32 kStreamingRadius = kCullingRange + kTileWorld;
    const Mathematics::Vector3 lookOffset{0.0f, -10.0f, 50.0f};
    const Mathematics::Vector3 farPose{10000.0f, 50.0f, 0.0f};
    const Mathematics::Vector3 cutPose{0.0f, 50.0f, 0.0f};

    const Rendering::ViewId scene =
        AddSceneView("Scene View", CameraLookingAt(farPose, farPose + lookOffset), kCullingRange);
    const Rendering::CameraId camera = m_Services->Views().FindViewDesc(scene)->cameraId;
    m_Entity = CreateStreamedTwoTileTerrainEntity(kStreamingRadius);

    // First frame records farPose outside the streaming radius so no tiles load before the cut.
    RenderFrame({scene});
    const TiledTerrainData* tiled = TiledTerrainOf(m_World, m_Entity);
    ASSERT_NE(tiled, nullptr);
    ASSERT_TRUE(tiled->Tiles.empty()) << "tiles streamed while camera started far outside the streaming radius";

    // Cut 10 km onto the terrain: tile streaming enters teleport mode and holds both tiles at Coarse.
    m_Services->Views().SetCameraData(camera, CameraLookingAt(cutPose, cutPose + lookOffset), {0.5f, kCullingRange});
    RenderFrame({scene});
    ASSERT_TRUE(WaitForTileStreamingQuiet(scene, *tiled, 2u, 0.0f)) << "coarse tiles never arrived after camera cut";
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Coarse), 2u)
        << "TerrainExtractionSystem did not forward teleport mode to TileStreamingManager on the camera-cut frame";
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Full), 0u)
        << "tiles upgraded to Full while teleport mode was active";

    // Four 100 ms steps (400 ms < default 500 ms TeleportFullDetailWait) keep tile streaming in teleport mode.
    for (uint32 step = 0; step < 4u; ++step)
        RenderFrame({scene}, 0.1f);
    ASSERT_TRUE(WaitForTileStreamingQuiet(scene, *tiled, 2u, 0.0f));
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Coarse), 2u)
        << "tile streaming left teleport mode before TeleportFullDetailWait elapsed";
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Full), 0u);

    // One more 100 ms step reaches 500 ms, ends teleport mode, and upgrades both tiles to Full.
    RenderFrame({scene}, 0.1f);
    ASSERT_TRUE(WaitForTileStreamingQuiet(scene, *tiled, 2u, 0.0f))
        << "tiles did not finish upgrading after teleport mode ended";
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Full), 2u)
        << "tiles did not upgrade to Full after the teleport hold ended";
}

// One StreamingConfig passed to TerrainExtractionSystem configures both CameraTeleportWindow and TileStreamingManager:
// a custom TeleportThreshold, TeleportFullDetailWait, and CoarseResolution all take effect through Update.
TEST_P(TerrainAtlasPatchCountsTest, ASharedStreamingConfigGovernsBothCameraTeleportDetectionAndTileStreaming)
{
    constexpr float32 kCullingRange = 1024.0f;
    // Without GPU pages, TileStreamingRadius uses max(StreamingRadius, MaxFarClip + tileSize) = 2048 m.
    constexpr float32 kStreamingRadius = kCullingRange + kTileWorld;
    StreamingConfig config{};
    config.TeleportThreshold = 400.0f;
    config.TeleportFullDetailWait = std::chrono::milliseconds(200);
    config.CoarseResolution = 65u;
    m_Extraction = std::make_unique<TerrainExtractionSystem>(m_Services.get(), config);

    const Mathematics::Vector3 lookOffset{0.0f, -10.0f, 50.0f};
    // Distance from outsidePose to both tile centers (+/-512, 0) is ~2356 m (> 2048 m effective stream radius).
    const Mathematics::Vector3 outsidePose{0.0f, 50.0f, 2300.0f};
    // 600 m move: past custom 400 m TeleportThreshold, below default 2000 m; distance to both centers is ~1775 m.
    const Mathematics::Vector3 insideCutPose{0.0f, 50.0f, 1700.0f};
    // Past the 3072 m unload radius so both tiles unload cleanly before the sub-threshold control.
    const Mathematics::Vector3 unloadPose{0.0f, 50.0f, 4000.0f};
    // Distance to both tile centers is ~2064 m (> 2048 m effective radius), and a 200 m move to z = 1800 stays below 400 m.
    const Mathematics::Vector3 nearOutsidePose{0.0f, 50.0f, 2000.0f};
    const Mathematics::Vector3 nearInsidePose{0.0f, 50.0f, 1800.0f};

    const Rendering::ViewId scene =
        AddSceneView("Scene View", CameraLookingAt(outsidePose, outsidePose + lookOffset), kCullingRange);
    const Rendering::CameraId camera = m_Services->Views().FindViewDesc(scene)->cameraId;
    m_Entity = CreateStreamedTwoTileTerrainEntity(kStreamingRadius);

    RenderFrame({scene});
    const TiledTerrainData* tiled = TiledTerrainOf(m_World, m_Entity);
    ASSERT_NE(tiled, nullptr);
    ASSERT_TRUE(tiled->Tiles.empty());

    // A 600 m jump exceeds the shared config's 400 m threshold and loads coarse tiles at the shared CoarseResolution.
    m_Services->Views().SetCameraData(camera, CameraLookingAt(insideCutPose, insideCutPose + lookOffset),
                                      {0.5f, kCullingRange});
    RenderFrame({scene});
    ASSERT_TRUE(WaitForTileStreamingQuiet(scene, *tiled, 2u, 0.0f));
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Coarse), 2u)
        << "custom StreamingConfig::TeleportThreshold did not trigger teleport mode";
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Full), 0u);
    for (const auto& [coord, tile] : tiled->Tiles)
    {
        ASSERT_NE(tile, nullptr);
        EXPECT_EQ(tile->Heightfield().GetWidth(), config.CoarseResolution)
            << "TileStreamingManager did not use the shared StreamingConfig::CoarseResolution";
    }

    // 100 ms stays inside the custom 200 ms hold; 200 ms ends it (well before the 500 ms default).
    RenderFrame({scene}, 0.1f);
    ASSERT_TRUE(WaitForTileStreamingQuiet(scene, *tiled, 2u, 0.0f));
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Coarse), 2u);
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Full), 0u);

    RenderFrame({scene}, 0.1f);
    ASSERT_TRUE(WaitForTileStreamingQuiet(scene, *tiled, 2u, 0.0f));
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Full), 2u)
        << "custom StreamingConfig::TeleportFullDetailWait did not end teleport mode at 200 ms";

    // Unload both tiles, settle outside the streaming radius past the 200 ms hold, then move 200 m (< 400 m).
    m_Services->Views().SetCameraData(camera, CameraLookingAt(unloadPose, unloadPose + lookOffset),
                                      {0.5f, kCullingRange});
    RenderFrame({scene});
    ASSERT_TRUE(tiled->Tiles.empty()) << "tiles did not unload past the unload radius";

    m_Services->Views().SetCameraData(camera, CameraLookingAt(nearOutsidePose, nearOutsidePose + lookOffset),
                                      {0.5f, kCullingRange});
    RenderFrame({scene});
    RenderFrame({scene}, 0.1f);
    RenderFrame({scene}, 0.1f);
    ASSERT_TRUE(tiled->Tiles.empty());

    m_Services->Views().SetCameraData(camera, CameraLookingAt(nearInsidePose, nearInsidePose + lookOffset),
                                      {0.5f, kCullingRange});
    RenderFrame({scene});
    ASSERT_TRUE(WaitForTileStreamingQuiet(scene, *tiled, 2u, 0.0f));
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Full), 2u)
        << "a 200 m move below the custom 400 m TeleportThreshold entered teleport mode";
}

// False where a debug standard library asks for memory for each container, so a count of requests is not exact.
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
constexpr bool kStandardLibraryRequestsExact = false;
#else
constexpr bool kStandardLibraryRequestsExact = true;
#endif

// One frame as RenderFrame runs it with `view` armed: the requests of the extraction update alone, on this thread.
uint64 ExtractionRequestsOfAFrame(Engine::Renderer::RenderServices& services, TerrainExtractionSystem& extraction,
                                  ECS::World& world, Rendering::ViewId view)
{
    services.Views().RequestViewFrame(view);
    services.Views().BeginFrame();
    const Memory::AllocationCountScope requests(Memory::CountWindow::ThisThread);
    extraction.Update(world, 1.0f / 60.0f);
    return requests.Count();
}

// What the extraction last gave the render feature: the handle of each published terrain in draw order, and the
// params and the material table that the terrain draw reads.
struct PublishedTerrains
{
    std::vector<TerrainHandle> Handles;
    std::vector<uint8> Params;
    std::vector<uint8> Materials;
};

PublishedTerrains ReadPublishedTerrains(const TerrainRenderFeature& feature)
{
    PublishedTerrains published;
    for (const TerrainInstanceInfo& info : feature.GetActiveTerrains())
        published.Handles.push_back(info.Handle);
    feature.CopyLastTerrainParamsAndMaterialBytes(published.Params, published.Materials);
    return published;
}

// One update of `extraction` publishes for `world` what the first update of a new extraction system publishes.
// Returns the publish of `extraction`.
PublishedTerrains ExpectThePublishOfAFreshExtraction(Engine::Renderer::RenderServices& services,
                                                     TerrainRenderFeature& feature,
                                                     TerrainExtractionSystem& extraction, ECS::World& world)
{
    extraction.Update(world, 1.0f / 60.0f);
    const PublishedTerrains kept = ReadPublishedTerrains(feature);
    TerrainExtractionSystem fresh(&services);
    fresh.Update(world, 1.0f / 60.0f);
    const PublishedTerrains expected = ReadPublishedTerrains(feature);
    EXPECT_EQ(kept.Handles, expected.Handles) << "the draw order";
    EXPECT_EQ(kept.Params, expected.Params) << "the params";
    EXPECT_EQ(kept.Materials, expected.Materials) << "the material table";
    return kept;
}

// The height scale of each params row of `published`, in the order of the rows.
std::vector<float32> HeightScaleOfEachParamsRow(const PublishedTerrains& published)
{
    std::vector<Terrain::TerrainGPUParams> rows(published.Params.size() / sizeof(Terrain::TerrainGPUParams));
    std::memcpy(rows.data(), published.Params.data(), rows.size() * sizeof(Terrain::TerrainGPUParams));
    std::vector<float32> heightScales;
    for (const Terrain::TerrainGPUParams& row : rows)
        heightScales.push_back(row.HeightScale);
    return heightScales;
}

TerrainHandle GlobalHandleOf(const TiledTerrainData& tiled)
{
    return TerrainHandle{tiled.GlobalGpuHandleIndex, tiled.GlobalGpuHandleGeneration};
}

TEST_P(TerrainAtlasPatchCountsTest, TheGrassRowPublishesTheReciprocalOfTheDefaultAndEditedLightBlendHeight)
{
    const auto entity = AddFlatTerrain(m_World, *m_Extraction, 100.0f, 2u);
    m_World.AddComponentImmediate(entity, Components::TerrainGrass{});
    m_Extraction->Update(m_World, 1.0f / 60.0f);

    Terrain::TerrainGPUParams row;
    const PublishedTerrains initial = ReadPublishedTerrains(*m_Feature);
    ASSERT_EQ(initial.Params.size(), sizeof(row));
    std::memcpy(&row, initial.Params.data(), sizeof(row));
    EXPECT_FLOAT_EQ(row.GrassInvLightBlendHeight, 1.0f / 0.75f);

    m_World.GetComponentForWrite<Components::TerrainGrass>(entity)->LightBlendHeight = 0.4f;
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    const PublishedTerrains edited = ReadPublishedTerrains(*m_Feature);
    ASSERT_EQ(edited.Params.size(), sizeof(row));
    std::memcpy(&row, edited.Params.data(), sizeof(row));
    EXPECT_FLOAT_EQ(row.GrassInvLightBlendHeight, 2.5f);
}

// A settled paged terrain drawn from its unified texture needs no heap storage for the next extraction.
TEST_P(TerrainAtlasPatchCountsTest, ASteadyUpdateOfAPagedTerrainAsksForNoMemory)
{
    if (!kStandardLibraryRequestsExact)
        GTEST_SKIP() << "a debug standard library asks for memory for each container in this build";
    if (!DeviceReadsPages())
        GTEST_SKIP() << "the narrow CBT arm reads no surface pages";
    const TiledTerrainData* tiled = AddPagedTerrain();
    ASSERT_NE(tiled, nullptr);
    ASSERT_FALSE(TiledRenderExtentUsesAtlas(ComputeTiledRenderExtent(tiled->Config)));
    // A terrain that publishes GPU pages streams its CPU tiles only within its streaming radius: this one takes all.
    m_World.GetComponentForWrite<Components::Terrain>(m_Entity)->StreamingRadius = kPagedTerrainSize;
    const Rendering::ViewId scene = AddSceneView("Scene View", CameraLookingAtOrigin({0.0f, 60.0f, -200.0f}));
    ASSERT_TRUE(SettleSurfaceStream(scene)) << "the view's surface pages never all loaded";
    ASSERT_TRUE(SettleHeightStream(scene)) << "the view's height pages never all loaded";
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    uint64 steady = 0;
    uint32 repeats = 0;
    Tests::StandstillGuard guard;
    for (uint32 frame = 0; guard.GoesOn() && repeats < kSettledFrames; ++frame)
    {
        const uint64 requests = ExtractionRequestsOfAFrame(*m_Services, *m_Extraction, m_World, scene);
        repeats = frame > 0 && requests == steady ? repeats + 1u : 0u;
        steady = requests;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(repeats, kSettledFrames) << "the requests of an update never became steady";
    ASSERT_FALSE(tiled->Tiles.empty()) << "no tile streamed in";
    EXPECT_EQ(steady, 0u);
    EXPECT_EQ(ExtractionRequestsOfAFrame(*m_Services, *m_Extraction, m_World, scene), 0u);
}

// The extraction writes a Terrain only to place it in the draw order and to give it its handles. A frame leaves a
// settled terrain unmarked; a new terrain, in an archetype and so a chunk of its own, is marked in the frame that
// provisions it, and a Changed<Terrain> reader sees only its row after that frame.
TEST_P(TerrainAtlasPatchCountsTest, AFrameMarksOnlyTheTerrainItProvisions)
{
    AddFlatTerrain(m_World, *m_Extraction, 100.0f, 2u);
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    uint64 gate = m_World.GetGlobalSystemVersion();
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_TRUE(TestUtils::RowsChangedSince<Components::Terrain>(m_World, gate).empty())
        << "a frame with one settled terrain";

    Components::Terrain terrain;
    terrain.SizeX = kTileWorld * 2.0f;
    terrain.SizeZ = kTileWorld;
    terrain.SamplesPerMeter = 1.0f;
    terrain.HeightScale = 200.0f;
    terrain.BaseSource = Components::TerrainBaseSource::Flat;
    const ECS::EntityHandle added = m_World.CreateEntity();
    m_World.AddComponentImmediate(added, terrain);
    m_World.AddComponentImmediate(added, Components::WorldTransform{});
    m_World.AddComponentImmediate(added, Components::MakeName("added"));
    gate = m_World.GetGlobalSystemVersion();
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_EQ(TestUtils::RowsChangedSince<Components::Terrain>(m_World, gate), std::vector<ECS::EntityHandle>{added});
    EXPECT_NE(TiledTerrainOf(m_World, added), nullptr) << "the frame provisions the new terrain";
}

// Terrain order changes the response row. The volume owns the one shared gust pattern.
TEST_P(TerrainAtlasPatchCountsTest, ReorderingTerrainsKeepsOneGustAndEachTerrainsResponse)
{
    const auto a = AddFlatTerrain(m_World, *m_Extraction, 100.0f, 2u);
    const auto b = AddFlatTerrain(m_World, *m_Extraction, 200.0f, 2u);
    Components::TerrainGrass grass{};
    grass.WindStrength = 0.25f;
    m_World.AddComponentImmediate(a, grass);
    grass.WindStrength = 0.75f;
    m_World.AddComponentImmediate(b, grass);
    Components::WindVolume wind{};
    wind.IsGlobal = true;
    wind.DirectionX = 1.0f;
    wind.DirectionZ = 0.0f;
    wind.Speed = 8.0f;
    wind.GustScale = 20.0f;
    const auto source = m_World.CreateEntity();
    m_World.AddComponentImmediate(source, wind);
    Engine::Renderer::WindFieldPublisher publisher;
    publisher.Update(m_World, {}, 0.0);
    m_Extraction->Update(m_World, 1.0f / 60.0f);

    m_World.GetComponentForWrite<Components::Terrain>(a)->DrawOrderFrame =
        m_World.GetComponent<Components::Terrain>(b)->DrawOrderFrame + 1u;
    publisher.Update(m_World, {}, 0.125);
    m_Extraction->Update(m_World, 1.0f / 60.0f);

    const PublishedTerrains result = ReadPublishedTerrains(*m_Feature);
    std::array<Terrain::TerrainGPUParams, 2> rows;
    ASSERT_EQ(result.Params.size(), sizeof(rows));
    std::memcpy(rows.data(), result.Params.data(), sizeof(rows));
    ASSERT_EQ(rows[0].HeightScale, 200.0f);
    EXPECT_FLOAT_EQ(rows[0].GrassWindStrength, 0.75f);
    EXPECT_FLOAT_EQ(rows[1].GrassWindStrength, 0.25f);
    const auto scene = m_Feature->GrassWindVolumes().SceneWind(m_Feature->GetLastTerrainParamsSlot());
    EXPECT_FLOAT_EQ(scene.TravelX, 0.05f);
    EXPECT_FLOAT_EQ(scene.TravelZ, 0.0f);
}

// A terrain removed between two updates leaves no entry: with two terrains, and then with one, an update publishes
// the draw order, the params and the material table that a new extraction system publishes for the same world.
// Each params row is the row of the terrain whose handle is in the same row of the draw order.
TEST_P(TerrainAtlasPatchCountsTest, ATerrainRemovedBetweenUpdatesLeavesNoEntryInTheDrawOrderOrTheMaterialTable)
{
    constexpr float32 kStaysHeightScale = 100.0f;
    constexpr float32 kRemovedHeightScale = 200.0f;
    const ECS::EntityHandle stays = AddFlatTerrain(m_World, *m_Extraction, kStaysHeightScale, kUnifiedTilesInRow);
    const ECS::EntityHandle removed = AddFlatTerrain(m_World, *m_Extraction, kRemovedHeightScale, 2u);
    const TiledTerrainData* staysTiled = TiledTerrainOf(m_World, stays);
    const TiledTerrainData* removedTiled = TiledTerrainOf(m_World, removed);
    ASSERT_NE(staysTiled, nullptr);
    ASSERT_NE(removedTiled, nullptr);
    // The terrain that is removed draws first, so the draw order is not the order of the query.
    m_World.GetComponentForWrite<Components::Terrain>(stays)->DrawOrderFrame =
        m_World.GetComponent<Components::Terrain>(removed)->DrawOrderFrame + 1u;
    ASSERT_GT(SettleTheTiles(*m_Extraction, m_World, *staysTiled), 0u) << "the tiles never settled";
    ASSERT_GT(SettleTheTiles(*m_Extraction, m_World, *removedTiled), 0u) << "the tiles never settled";
    if (kStandardLibraryRequestsExact && Memory::Testing::kEngineAllocationsCounted)
    {
        const Memory::AllocationCountScope requests(Memory::CountWindow::ThisThread);
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        EXPECT_EQ(requests.Count(), 0u) << "two settled terrains in reverse draw order";
    }
    {
        SCOPED_TRACE("two terrains");
        const PublishedTerrains two = ExpectThePublishOfAFreshExtraction(*m_Services, *m_Feature, *m_Extraction, m_World);
        ASSERT_EQ(two.Handles.size(), 2u);
        EXPECT_EQ(two.Handles.front(), GlobalHandleOf(*removedTiled)) << "the drawn terrain";
        EXPECT_EQ(HeightScaleOfEachParamsRow(two), (std::vector<float32>{kRemovedHeightScale, kStaysHeightScale}))
            << "each params row is the row of the terrain of the handle in the same row";
    }

    const TerrainHandle stayingHandle = GlobalHandleOf(*staysTiled);
    const Components::Terrain* removedTerrain = m_World.GetComponent<Components::Terrain>(removed);
    m_Feature->ReleaseTerrainResources(GlobalHandleOf(*removedTiled));
    TerrainService::Get().DestroyTiledTerrain(
        TiledTerrainHandle{removedTerrain->TiledTerrainHandle, removedTerrain->TiledTerrainGeneration});
    m_World.DestroyEntityImmediate(removed);
    {
        SCOPED_TRACE("one terrain");
        const PublishedTerrains one = ExpectThePublishOfAFreshExtraction(*m_Services, *m_Feature, *m_Extraction, m_World);
        EXPECT_EQ(one.Handles, std::vector<TerrainHandle>{stayingHandle});
    }
}

// Runs every upload the feature queued, in order, and reads back `texture`, one of its unified textures (4 bytes a texel).
std::vector<uint8> ReadUnifiedTexture(Rendering::IDevice& device, TerrainRenderFeature& feature,
                                      Rendering::TextureHandle texture, uint32 width, uint32 height)
{
    const std::size_t bytes = static_cast<std::size_t>(width) * height * 4u;
    const Rendering::BufferHandle readback = device.CreateReadbackBuffer(bytes);
    if (!texture.IsValid() || !readback.IsValid())
        return {};
    auto commands = device.CreateCommandList(Rendering::IDevice::QueueType::Graphics);
    commands->Begin();
    feature.FlushPendingUploads(commands.get());
    commands->CopyTextureSubresourceToBuffer(texture, 0, 0, readback, width, height, 0, 0, 0, 0);
    commands->Barrier(Rendering::ResourceBarrier::CreateTextureBarrier(texture, Rendering::ResourceState::CopySource,
                                                                       Rendering::ResourceState::ShaderResource));
    commands->End();
    device.ExecuteCommandLists({commands.get()});
    device.FinalizeFrame();
    device.WaitForIdle();
    const auto* mapped = static_cast<const uint8*>(device.MapBuffer(readback));
    std::vector<uint8> texels;
    if (mapped)
        texels.assign(mapped, mapped + bytes);
    device.UnmapBuffer(readback);
    device.DestroyBuffer(readback);
    return texels;
}

// The texels of tile `coord`'s region of a unified splat `unifiedWidth` texels wide that differ from the tile's splat.
uint32 TexelsUnlikeTheTileSplat(const std::vector<uint8>& unified, uint32 unifiedWidth, const TerrainTileData& tile,
                                uint32 tileInterior)
{
    const uint32 dstX = static_cast<uint32>(tile.Coord.X) * tileInterior;
    const uint32 dstZ = static_cast<uint32>(tile.Coord.Z) * tileInterior;
    uint32 unlike = 0;
    for (uint32 z = 0; z < tile.SplatmapHeight; ++z)
        for (uint32 x = 0; x < tile.SplatmapWidth; ++x)
        {
            const uint8* own = tile.Splatmap.data() + (static_cast<std::size_t>(z) * tile.SplatmapWidth + x) * 4u;
            const uint8* uploaded =
                unified.data() + (static_cast<std::size_t>(dstZ + z) * unifiedWidth + dstX + x) * 4u;
            unlike += std::memcmp(own, uploaded, 4u) == 0 ? 0u : 1u;
        }
    return unlike;
}

// Sets the splat of the inclusive tile-local rect [x0, x1] x [z0, z1] of `tile` to layer `layer` alone.
void PaintSplatRect(TerrainTileData& tile, uint32 layer, uint32 x0, uint32 z0, uint32 x1, uint32 z1)
{
    for (uint32 z = z0; z <= z1; ++z)
        for (uint32 x = x0; x <= x1; ++x)
        {
            uint8* texel = tile.Splatmap.data() + (static_cast<std::size_t>(z) * tile.SplatmapWidth + x) * 4u;
            std::memset(texel, 0, 4u);
            texel[layer] = 255u;
        }
}

// Raises the heights of the inclusive tile-local rect [x0, x1] x [z0, z1] of `tile` by 1 cm and records the edit.
void RaiseTileHeights(TerrainTileData& tile, uint32 x0, uint32 z0, uint32 x1, uint32 z1)
{
    Terrain::HeightfieldData& heights = tile.WritableHeightfield();
    for (uint32 z = z0; z <= z1; ++z)
        for (uint32 x = x0; x <= x1; ++x)
            heights.SetSample(x, z, heights.GetSample(x, z) + 0.01f);
    tile.MarkRegionDirty(static_cast<int32>(x0), static_cast<int32>(z0), static_cast<int32>(x1) + 1,
                         static_cast<int32>(z1) + 1);
}

// A Full tile of `tiled` after the end of its arrival bake, which the modifier system marks when it runs: the tile
// then shows its own splat, and its uploads take the edit paths. One update of `extraction` uploads that splat.
// Null when `tiled` has no Full tile.
TerrainTileData* AFullTileWithItsModifiersApplied(TerrainExtractionSystem& extraction, ECS::World& world,
                                                  const TiledTerrainData& tiled)
{
    TerrainTileData* full = nullptr;
    for (const auto& [coord, tile] : tiled.Tiles)
        if (tile && tile->LodState == TileLodState::Full)
        {
            tile->MarkModifiersApplied();
            full = tile.get();
        }
    extraction.Update(world, 1.0f / 60.0f);
    return full;
}

// The material rules finish after the coarse heights reach the GPU. The Full tile at (1,1)
// owns both shared edges and the corner it shares only diagonally with (0,0).
TEST_P(TerrainAtlasPatchCountsTest, ACoarseMaterialUpdateUploadsOnlyItsOwnSplatTexels)
{
    m_Entity = AddFlatTerrain(m_World, *m_Extraction, Components::Terrain{}.HeightScale, 2u, 2u);
    const TiledTerrainData* tiled = TiledTerrainOf(m_World, m_Entity);
    ASSERT_NE(tiled, nullptr);
    ASSERT_EQ(SettleTheTiles(*m_Extraction, m_World, *tiled, 4u), 4u);
    ASSERT_NE(AFullTileWithItsModifiersApplied(*m_Extraction, m_World, *tiled), nullptr);
    const auto* terrain = m_World.GetComponent<Components::Terrain>(m_Entity);
    const TiledTerrainHandle handle{terrain->TiledTerrainHandle, terrain->TiledTerrainGeneration};
    const TiledRenderExtent extent = ComputeTiledRenderExtent(tiled->Config);
    const uint32 edge = extent.TileInteriorX;
    ASSERT_EQ(edge, extent.TileInteriorZ);
    TerrainTileData& full = *tiled->Tiles.at(TileCoord{1, 1});
    PaintSplatRect(full, 3u, 0, 0, 1, 1);
    full.MarkSplatChanged();

    constexpr uint32 kSide = 17;
    constexpr TileCoord kCoarse[] = {{0, 0}, {1, 0}, {0, 1}};
    for (TileCoord coord : kCoarse)
    {
        Terrain::HeightfieldData heights;
        heights.Resize(kSide, kSide, 0.0f);
        TerrainService::Get().SetTileHeightfield(handle, coord, std::move(heights), 0.0f, 0.0f);
        TerrainService::Get().SetTileMaps(handle, coord, std::vector<uint8>(kSide * kSide * 4u), kSide, kSide, {}, 0, 0);
    }
    {
        Tests::HeldWorkers held(EngineCore::GetInstance().GetJobSystem());
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        for (TileCoord coord : kCoarse)
        {
            TerrainTileData& tile = *tiled->Tiles.at(coord);
            ASSERT_EQ(tile.LodState, TileLodState::Coarse);
            ASSERT_FALSE(tile.HeightfieldDirty);
            ASSERT_FALSE(tile.SplatmapDirty);
            PaintSplatRect(tile, 2u, 0, 0, kSide - 1, kSide - 1);
            tile.MarkSplatChanged();
        }
        const auto before = m_Feature->GetStagingTotals();
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        const uint64 side = edge + 1u;
        const uint64 texels = (side * side - 1u) + 2u * side * edge;
        EXPECT_EQ(m_Feature->GetStagingTotals().BytesStaged - before.BytesStaged, texels * 4u);
        for (TileCoord coord : kCoarse)
            EXPECT_FALSE(tiled->Tiles.at(coord)->SplatmapDirty);
    }

    const auto pixels = ReadUnifiedTexture(*m_Device, *m_Feature, m_Feature->GetSplatmapTexture(GlobalHandleOf(*tiled)),
                                           extent.UnifiedWidth, extent.UnifiedHeight);
    ASSERT_FALSE(pixels.empty());
    const auto weight = [&](uint32 x, uint32 z, uint32 layer)
    { return pixels[(static_cast<size_t>(z) * extent.UnifiedWidth + x) * 4u + layer]; };
    EXPECT_EQ(weight(edge, edge, 3), 255u);
    EXPECT_EQ(weight(edge + 1, edge, 3), 255u);
    EXPECT_EQ(weight(edge, edge + 1, 3), 255u);
    EXPECT_EQ(weight(edge - 1, edge, 2), 255u);
    EXPECT_EQ(weight(edge, edge - 1, 2), 255u);
}

// The heights the unified texture of `tiled` shows for the tiles it holds: each Coarse tile's stand-in, then each Full
// tile, which owns the samples it shares with a Coarse one. A texel of no resident tile is NaN.
std::vector<float32> HeightsOfTheResidentTiles(const TiledTerrainData& tiled, const TiledRenderExtent& extent)
{
    std::vector<float32> heights(static_cast<std::size_t>(extent.UnifiedWidth) * extent.UnifiedHeight,
                                 std::numeric_limits<float32>::quiet_NaN());
    const uint32 side = extent.TileInteriorX + 1u;
    for (const TileLodState lod : {TileLodState::Coarse, TileLodState::Full})
        for (const auto& [coord, tile] : tiled.Tiles)
        {
            if (!tile || tile->LodState != lod)
                continue;
            CoarseTileStandIn standIn;
            if (lod == TileLodState::Coarse)
                BuildCoarseTileStandIn(tile->Heightfield(), side, tiled.Config.TileWorldSize, tiled.Config.HeightScale,
                                       standIn);
            const float32* rows = (lod == TileLodState::Coarse ? standIn.Heights : tile->Heightfield()).GetRawSamples();
            for (uint32 z = 0; z < side; ++z)
                std::copy_n(rows + static_cast<std::size_t>(z) * side, side,
                            heights.begin() + (static_cast<std::size_t>(coord.Z) * extent.TileInteriorZ + z) *
                                                  extent.UnifiedWidth +
                                static_cast<std::size_t>(coord.X) * extent.TileInteriorX);
        }
    return heights;
}

// Four tiles of a terrain with relief finish together, first Coarse and then Full. No frame uploads more than the
// maps of StreamingConfig::TilesIntegratedPerFrame tiles, and no tile that arrived waits for its upload. In the frame
// that shows two Full tiles next to two whose Full result waits, the texture holds the ground of all four, with the
// Full tile's samples where the two levels meet: no hole and no crack. In the end it holds the four Full tiles.
TEST_P(TerrainAtlasPatchCountsTest, AFrameUploadsAFewStreamedTilesAndShowsTheGroundOfTheOnesThatWait)
{
    constexpr uint32 kSide = 2;
    constexpr uint32 kTiles = kSide * kSide;
    const StreamingConfig config = TerrainTests::StreamingConfigBoundByTilesOnly();
    ASSERT_LT(config.TilesIntegratedPerFrame, kTiles);
    m_Extraction = std::make_unique<TerrainExtractionSystem>(m_Services.get(), config);
    // Relief of 2 m texels, which a Coarse tile's 8 m samples do not hold.
    constexpr uint32 kReliefSamples = 1025;
    Terrain::HeightfieldData relief(kReliefSamples, kReliefSamples);
    relief.FillRegionWithNoise(4.0f, 1.0f, 0, 0, kReliefSamples - 1, kReliefSamples - 1, 5, 42);
    const GUID reliefGuid = GUID::Generate();
    TerrainService::Get().SeedDecodedHeightmapForTests(reliefGuid, relief);
    Components::Terrain terrain;
    terrain.SizeX = static_cast<float32>(kSide) * kTileWorld;
    terrain.SizeZ = static_cast<float32>(kSide) * kTileWorld;
    terrain.SamplesPerMeter = 1.0f;
    terrain.BaseSource = Components::TerrainBaseSource::HeightmapAsset;
    terrain.TerrainAssetGuid.Set(reliefGuid);
    m_Entity = m_World.CreateEntity();
    m_World.AddComponentImmediate(m_Entity, terrain);
    m_World.AddComponentImmediate(m_Entity, Components::WorldTransform{});

    JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
    const TiledTerrainData* tiled = nullptr;
    uint32 framesOfTwoLevels = 0;
    // Each tile arrives twice; a frame more for the provision and each dispatch.
    for (uint32 frame = 0; frame < 4u * kTiles && (!tiled || CountTilesAtLod(*tiled, TileLodState::Full) < kTiles); ++frame)
    {
        SCOPED_TRACE(frame);
        ASSERT_TRUE(Tests::HoldsBeforeHangGuard([&pool] { return pool.GetPendingTasksApprox() == 0u; }));
        const uint64 before = m_Feature->GetStagingTotals().BytesStaged;
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        tiled = TiledTerrainOf(m_World, m_Entity);
        ASSERT_NE(tiled, nullptr);
        const TiledRenderExtent extent = ComputeTiledRenderExtent(tiled->Config);
        ASSERT_FALSE(TiledRenderExtentUsesAtlas(extent));

        // Height (R32F), splat (RGBA8) and normal (R16G16F) of a whole tile.
        const uint64 tileBytes = 3ull * (extent.TileInteriorX + 1ull) * (extent.TileInteriorZ + 1ull) * 4ull;
        EXPECT_LE(m_Feature->GetStagingTotals().BytesStaged - before, config.TilesIntegratedPerFrame * tileBytes);
        for (const auto& [coord, tile] : tiled->Tiles)
            EXPECT_FALSE(tile->HeightfieldDirty) << "tile (" << coord.X << "," << coord.Z << ") waits for its upload";

        const uint32 full = CountTilesAtLod(*tiled, TileLodState::Full);
        const bool twoLevels =
            full > 0u && full < kTiles && CountTilesAtLod(*tiled, TileLodState::Coarse) == kTiles - full;
        framesOfTwoLevels += twoLevels ? 1u : 0u;
        if (!twoLevels && full < kTiles)
            continue;
        const std::vector<uint8> texels =
            ReadUnifiedTexture(*m_Device, *m_Feature, m_Feature->GetHeightmapTexture(GlobalHandleOf(*tiled)),
                               extent.UnifiedWidth, extent.UnifiedHeight);
        const std::vector<float32> expected = HeightsOfTheResidentTiles(*tiled, extent);
        ASSERT_EQ(texels.size(), expected.size() * sizeof(float32)) << "the unified heights were not read back";
        EXPECT_EQ(std::memcmp(texels.data(), expected.data(), texels.size()), 0)
            << full << " Full tiles: the texture does not hold the ground of the resident tiles";
    }
    EXPECT_GT(framesOfTwoLevels, 0u) << "no frame showed a Full tile next to one that waits";
    ASSERT_NE(tiled, nullptr);
    EXPECT_EQ(CountTilesAtLod(*tiled, TileLodState::Full), kTiles) << "a tile never arrived";
}

// A paint of 17 x 17 splat texels on a 4 km terrain of the unified texture set uploads those texels, not the whole
// splat and normal of the tile, and the texture then holds the tile's splat.
TEST_P(TerrainAtlasPatchCountsTest, APaintOfTheUnifiedTextureUploadsItsSplatRectOnly)
{
    m_Entity = AddFlatTerrain(m_World, *m_Extraction, Components::Terrain{}.HeightScale, kUnifiedTilesInRow);
    const TiledTerrainData* tiled = TiledTerrainOf(m_World, m_Entity);
    ASSERT_NE(tiled, nullptr);
    const TiledRenderExtent extent = ComputeTiledRenderExtent(tiled->Config);
    ASSERT_FALSE(TiledRenderExtentUsesAtlas(extent));
    ASSERT_GT(SettleTheTiles(*m_Extraction, m_World, *tiled), 0u) << "the tiles never settled";
    TerrainTileData* painted = AFullTileWithItsModifiersApplied(*m_Extraction, m_World, *tiled);
    ASSERT_NE(painted, nullptr);
    ASSERT_EQ(painted->SplatmapWidth, 1025u);

    constexpr uint32 kPaintSide = 17;
    PaintSplatRect(*painted, 1, 300, 400, 300 + kPaintSide - 1, 400 + kPaintSide - 1);
    const BakeBandRegion stroke{300, 400, 300 + kPaintSide - 1, 400 + kPaintSide - 1};
    painted->MarkSplatChanged({&stroke, 1});
    const TerrainRenderFeature::StagingTotals before = m_Feature->GetStagingTotals();
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    const uint64 staged = m_Feature->GetStagingTotals().BytesStaged - before.BytesStaged;
    EXPECT_EQ(staged, static_cast<uint64>(kPaintSide) * kPaintSide * 4u)
        << "the paint staged " << staged << " bytes; the whole splat and normal of the tile are "
        << 2ull * 1025u * 1025u * 4u;

    const TerrainHandle source{tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration};
    const std::vector<uint8> unified =
        ReadUnifiedTexture(*m_Device, *m_Feature, m_Feature->GetSplatmapTexture(source), extent.UnifiedWidth,
                           extent.UnifiedHeight);
    ASSERT_FALSE(unified.empty()) << "the unified splat was not read back";
    EXPECT_EQ(TexelsUnlikeTheTileSplat(unified, extent.UnifiedWidth, *painted, extent.TileInteriorX), 0u);
}

// A height edit uploads the whole splat rect that the tile records as changed, also where that rect reaches past the
// height rect's upload pad (the splat bake's pad is wider at a spacing finer than 1 m): the texture then holds the
// tile's splat.
TEST_P(TerrainAtlasPatchCountsTest, AHeightEditUploadsTheSplatRectsTheTileRecords)
{
    m_Entity = AddFlatTerrain(m_World, *m_Extraction, Components::Terrain{}.HeightScale, kUnifiedTilesInRow);
    const TiledTerrainData* tiled = TiledTerrainOf(m_World, m_Entity);
    ASSERT_NE(tiled, nullptr);
    const TiledRenderExtent extent = ComputeTiledRenderExtent(tiled->Config);
    ASSERT_FALSE(TiledRenderExtentUsesAtlas(extent));
    ASSERT_GT(SettleTheTiles(*m_Extraction, m_World, *tiled), 0u) << "the tiles never settled";
    TerrainTileData* edited = AFullTileWithItsModifiersApplied(*m_Extraction, m_World, *tiled);
    ASSERT_NE(edited, nullptr);

    // The heights change over [300, 309]; the recorded splat rect reaches 4 samples past them on each side, 2 past
    // the height upload's pad.
    constexpr uint32 kHeightMin = 300, kHeightMax = 309, kSplatPad = 4;
    RaiseTileHeights(*edited, kHeightMin, kHeightMin, kHeightMax, kHeightMax);
    PaintSplatRect(*edited, 2, kHeightMin - kSplatPad, kHeightMin - kSplatPad, kHeightMax + kSplatPad,
                   kHeightMax + kSplatPad);
    constexpr int32 kSplatMin = kHeightMin - kSplatPad, kSplatMax = kHeightMax + kSplatPad;
    // A second rect far from the heights, recorded first: the upload takes the bounds of all rects.
    constexpr uint32 kFarMin = 40, kFarMax = 60;
    PaintSplatRect(*edited, 2, kFarMin, kFarMin, kFarMax, kFarMax);
    const BakeBandRegion recorded[] = {{kFarMin, kFarMin, kFarMax, kFarMax}, {kSplatMin, kSplatMin, kSplatMax, kSplatMax}};
    edited->MarkSplatChanged(recorded);
    m_Extraction->Update(m_World, 1.0f / 60.0f);

    const TerrainHandle source{tiled->GlobalGpuHandleIndex, tiled->GlobalGpuHandleGeneration};
    const std::vector<uint8> unified =
        ReadUnifiedTexture(*m_Device, *m_Feature, m_Feature->GetSplatmapTexture(source), extent.UnifiedWidth,
                           extent.UnifiedHeight);
    ASSERT_FALSE(unified.empty()) << "the unified splat was not read back";
    EXPECT_EQ(TexelsUnlikeTheTileSplat(unified, extent.UnifiedWidth, *edited, extent.TileInteriorX), 0u)
        << "splat texels of the recorded rects past the height upload's pad are not on the GPU";
}

// The coarse fields of an atlas terrain (128 x 128 texels) read a sample of a tile every few samples. Ten frames that
// each patch a slot only between the samples the coarse fields read rebuild them in none of the frames; an edit over a
// sample they read rebuilds them once.
TEST_P(TerrainAtlasPatchCountsTest, ASlotPatchRebuildsTheCoarseFieldsOnlyWhenTheyReadWhatChanged)
{
    const TiledTerrainData& tiled = AddAtlasTerrain();
    ASSERT_TRUE(SettleTheAtlas(*m_Extraction, m_World, tiled)) << "the window never settled";
    AtlasResidencySnapshot residency;
    ASSERT_TRUE(m_Extraction->TryGetAtlasResidency(
        m_World.GetComponent<Components::Terrain>(m_Entity)->TiledTerrainHandle, residency));
    ASSERT_EQ(residency.ResidentCount, CountTilesAtLod(tiled, TileLodState::Full))
        << "a Full tile has no slot, so its edit does not patch a slot";
    TerrainTileData* edited = AFullTileWithItsModifiersApplied(*m_Extraction, m_World, tiled);
    ASSERT_NE(edited, nullptr);
    const uint32 tileRes = edited->Heightfield().GetWidth();

    // The tile columns the coarse fields read: the two samples around each coarse texel's point.
    std::vector<int32> readColumns;
    for (uint32 texel = 0; texel < kAtlasCoarseFieldDim; ++texel)
    {
        const float32 position = static_cast<float32>(texel) / static_cast<float32>(kAtlasCoarseFieldDim - 1)
            * static_cast<float32>(kTilesInRow);
        if (static_cast<int32>(position) != edited->Coord.X)
            continue;
        const int32 column = static_cast<int32>((position - static_cast<float32>(edited->Coord.X))
                                                * static_cast<float32>(tileRes - 1));
        readColumns.push_back(column);
        readColumns.push_back(column + 1);
    }
    std::sort(readColumns.begin(), readColumns.end());
    ASSERT_GE(readColumns.size(), 4u);
    // The widest gap between two read columns, and the middle of it.
    int32 gapStart = 0, gapEnd = 0;
    for (std::size_t next = 1; next < readColumns.size(); ++next)
        if (readColumns[next] - readColumns[next - 1] > gapEnd - gapStart)
        {
            gapStart = readColumns[next - 1];
            gapEnd = readColumns[next];
        }
    const int32 middle = (gapStart + gapEnd) / 2;
    ASSERT_GT(gapEnd - gapStart, 24) << "the coarse fields read the tile too densely for the test";

    constexpr uint32 kEditFrames = 10;
    uint32 rebuilds = 0;
    for (uint32 frame = 0; frame < kEditFrames; ++frame)
    {
        RaiseTileHeights(*edited, static_cast<uint32>(middle - 2), 500, static_cast<uint32>(middle + 2), 504);
        m_Extraction->Update(m_World, 1.0f / 60.0f);
        EXPECT_EQ(tiled.AtlasPatchCounts.FullPacks + tiled.AtlasPatchCounts.CoarsePacks, 0u)
            << "frame " << frame << " packed a whole slot";
        EXPECT_GT(tiled.AtlasPatchCounts.BytesStaged, 0u) << "frame " << frame << " patched no slot";
        rebuilds += tiled.AtlasPatchCounts.CoarseFieldRebuilds;
    }
    EXPECT_EQ(rebuilds, 0u) << "edits between the samples the coarse fields read rebuilt them";

    const uint32 readColumn = static_cast<uint32>(readColumns.front());
    RaiseTileHeights(*edited, readColumn, 500, readColumn, 504);
    m_Extraction->Update(m_World, 1.0f / 60.0f);
    EXPECT_EQ(tiled.AtlasPatchCounts.CoarseFieldRebuilds, 1u) << "an edit of a sample the coarse fields read";
}

} // namespace
} // namespace GameEngine::TerrainECS
