#include "CBTTerrain/CBTLayout.h"
#include "Mathematics/WorldPosition.h"
#include "TerrainECS/TerrainCorner.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainService.h"
#include "Terrain/TerrainMaterialRecord.h"
#include "Terrain/TerrainTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/CommandList.h"
#include "SharedHeadlessDevice.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::TerrainECS;
using namespace GameEngine::Terrain;
using namespace GameEngine::Rendering;

class TerrainRenderFeatureTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
    }

    void TearDown() override
    {
        m_Feature = nullptr;
    }

    IDevice* m_Device = nullptr;
    std::unique_ptr<TerrainRenderFeature> m_Feature;
};

TEST_F(TerrainRenderFeatureTest, Initialize_Succeeds)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    EXPECT_TRUE(m_Feature->Initialize(m_Device));
    EXPECT_TRUE(m_Feature->IsInitialized());
}

TEST_F(TerrainRenderFeatureTest, UploadHeightmap_CreatesTexture)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    const uint32 width = 33, height = 33;
    std::vector<float32> samples(width * height, 0.5f);
    TerrainHandle handle{0, 1};

    m_Feature->UploadHeightmap(handle, samples.data(), width, height);

    auto tex = m_Feature->GetHeightmapTexture(handle);
    EXPECT_TRUE(tex.IsValid());
}

TEST_F(TerrainRenderFeatureTest, TerrainParams_UploadAndRetrieve)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    TerrainGPUParams params{};
    const TerrainInstanceInfo info{};
    params.WorldOriginX = 10.0f;
    params.WorldSizeX = 1024.0f;
    params.HeightScale = 128.0f;

    m_Feature->UploadTerrainParamsArray({&params, 1u}, {&info, 1u}, Terrain::kDefaultTerrainMaterials, 0);

    EXPECT_TRUE(m_Feature->GetTerrainParamsSSBO(0).IsValid());
    EXPECT_EQ(m_Feature->GetTerrainParamsCount(0), 1u);
    EXPECT_EQ(m_Feature->GetLastTerrainParamsSlot(), 0u);
}

TEST_F(TerrainRenderFeatureTest, ActiveTerrains_SetGet)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    std::vector<TerrainInstanceInfo> terrains(2);
    terrains[0].SizeX = 512.0f;
    terrains[1].SizeX = 1024.0f;

    m_Feature->SetActiveTerrains(std::move(terrains));

    auto retrieved = m_Feature->GetActiveTerrains();
    ASSERT_EQ(retrieved.size(), 2u);
    EXPECT_FLOAT_EQ(retrieved[0].SizeX, 512.0f);
    EXPECT_FLOAT_EQ(retrieved[1].SizeX, 1024.0f);
}

// The CBT node draws the first active terrain only for a view whose layers share one with the terrain's.
TEST_F(TerrainRenderFeatureTest, AViewDrawsTheTerrainOnlyWhenTheirLayersShareOne)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    EXPECT_FALSE(m_Feature->ViewDrawsActiveTerrain(RenderLayerMask::All())) << "no active terrain";

    std::vector<TerrainInstanceInfo> terrains(1);
    terrains[0].RenderLayers = RenderLayerMask::FromLayer(3);
    m_Feature->SetActiveTerrains(std::move(terrains));

    EXPECT_FALSE(m_Feature->ViewDrawsActiveTerrain(RenderLayerMask::Default()))
        << "a view without layer 3 declares nothing of a terrain on layer 3";
    EXPECT_FALSE(m_Feature->ViewDrawsActiveTerrain(RenderLayerMask::None())) << "a sleeping view draws nothing";
    EXPECT_TRUE(m_Feature->ViewDrawsActiveTerrain(RenderLayerMask::Default() | RenderLayerMask::FromLayer(3)));
}

// ---- C8: unified tiled-terrain heightmap render-source oracles ----
//
// A tiled terrain renders through one unified heightmap that per-tile band uploads
// patch on the graphics queue. These tests read the GPU texture back and compare it
// to CPU truth, proving the baked heights land in the right sub-rects.

namespace
{
// Deterministic stitched height as a function of GLOBAL sample position, so
// adjacent tiles agree at shared boundary samples (as world-space noise does).
inline float32 StitchedHeight(uint32 gx, uint32 gz)
{
    return 0.5f * static_cast<float32>(gx) + 0.25f * static_cast<float32>(gz);
}

// Flush pending uploads and read the unified heightmap back into `out`, restoring
// the resting ShaderResource layout so a subsequent region patch is content-valid.
// Everything runs in one command list so the copy sees the tracked upload layout.
void FlushAndReadHeightmap(TerrainRenderFeature& feat, IDevice* dev, TerrainHandle handle,
                           uint32 w, uint32 h, std::vector<float32>& out)
{
    const TextureHandle tex = feat.GetHeightmapTexture(handle);
    ASSERT_TRUE(tex.IsValid());
    const BufferHandle rb = dev->CreateReadbackBuffer(static_cast<size_t>(w) * h * sizeof(float32));
    ASSERT_TRUE(rb.IsValid());

    auto cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(cl);
    cl->Begin();
    feat.FlushPendingUploads(cl.get());
    cl->CopyTextureSubresourceToBuffer(tex, 0, 0, rb, w, h, 0, 0, 0, 0);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(
        tex, ResourceState::CopySource, ResourceState::ShaderResource));
    cl->End();
    dev->ExecuteCommandLists({cl.get()});
    dev->FinalizeFrame();
    dev->WaitForIdle();

    const auto* data = static_cast<const float32*>(dev->MapBuffer(rb));
    ASSERT_NE(data, nullptr);
    out.assign(data, data + static_cast<size_t>(w) * h);
    dev->UnmapBuffer(rb);
    dev->DestroyBuffer(rb);
}
} // namespace

TEST_F(TerrainRenderFeatureTest, UnifiedTiledHeightmap_ReadbackMatchesStitchedTiles)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    constexpr uint32 kTileRes = 5;              // interior 4
    constexpr uint32 kTilesX = 2, kTilesZ = 2;
    constexpr uint32 kInterior = kTileRes - 1;
    const uint32 unifiedW = kTilesX * kInterior + 1; // 9
    const uint32 unifiedH = kTilesZ * kInterior + 1; // 9
    const TerrainHandle handle{0, 1};

    m_Feature->EnsureUnifiedTiledTextures(handle, unifiedW, unifiedH);

    // Patch every tile's sub-rect from CPU tiles carved out of the stitched field.
    for (uint32 tz = 0; tz < kTilesZ; ++tz)
    for (uint32 tx = 0; tx < kTilesX; ++tx)
    {
        std::vector<float32> tile(kTileRes * kTileRes);
        for (uint32 lz = 0; lz < kTileRes; ++lz)
        for (uint32 lx = 0; lx < kTileRes; ++lx)
            tile[lz * kTileRes + lx] = StitchedHeight(tx * kInterior + lx, tz * kInterior + lz);
        m_Feature->UploadHeightmapRegion(handle, tile.data(), kTileRes, kTileRes,
                                         tx * kInterior, tz * kInterior);
    }

    std::vector<float32> readback;
    FlushAndReadHeightmap(*m_Feature, m_Device, handle, unifiedW, unifiedH, readback);
    ASSERT_EQ(readback.size(), static_cast<size_t>(unifiedW) * unifiedH);

    // Every unified texel must equal the stitched height at its global position.
    for (uint32 z = 0; z < unifiedH; ++z)
    for (uint32 x = 0; x < unifiedW; ++x)
        EXPECT_FLOAT_EQ(readback[z * unifiedW + x], StitchedHeight(x, z))
            << "unified texel (" << x << "," << z << ")";
}

TEST_F(TerrainRenderFeatureTest, UnifiedTiledHeightmap_RegionRebakePatchesOneTile)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    constexpr uint32 kTileRes = 5;
    constexpr uint32 kTilesX = 2, kTilesZ = 2;
    constexpr uint32 kInterior = kTileRes - 1;
    const uint32 unifiedW = kTilesX * kInterior + 1;
    const uint32 unifiedH = kTilesZ * kInterior + 1;
    const TerrainHandle handle{0, 1};

    m_Feature->EnsureUnifiedTiledTextures(handle, unifiedW, unifiedH);
    for (uint32 tz = 0; tz < kTilesZ; ++tz)
    for (uint32 tx = 0; tx < kTilesX; ++tx)
    {
        std::vector<float32> tile(kTileRes * kTileRes);
        for (uint32 lz = 0; lz < kTileRes; ++lz)
        for (uint32 lx = 0; lx < kTileRes; ++lx)
            tile[lz * kTileRes + lx] = StitchedHeight(tx * kInterior + lx, tz * kInterior + lz);
        m_Feature->UploadHeightmapRegion(handle, tile.data(), kTileRes, kTileRes,
                                         tx * kInterior, tz * kInterior);
    }
    std::vector<float32> baseline;
    FlushAndReadHeightmap(*m_Feature, m_Device, handle, unifiedW, unifiedH, baseline);

    // Region re-bake: bump only tile (1,1) by a constant and re-upload just it.
    constexpr float32 kBump = 100.0f;
    const uint32 rbx = 1, rbz = 1;
    std::vector<float32> edited(kTileRes * kTileRes);
    for (uint32 lz = 0; lz < kTileRes; ++lz)
    for (uint32 lx = 0; lx < kTileRes; ++lx)
        edited[lz * kTileRes + lx] =
            StitchedHeight(rbx * kInterior + lx, rbz * kInterior + lz) + kBump;
    m_Feature->UploadHeightmapRegion(handle, edited.data(), kTileRes, kTileRes,
                                     rbx * kInterior, rbz * kInterior);

    std::vector<float32> after;
    FlushAndReadHeightmap(*m_Feature, m_Device, handle, unifiedW, unifiedH, after);
    ASSERT_EQ(after.size(), baseline.size());

    const uint32 dstX0 = rbx * kInterior, dstY0 = rbz * kInterior;
    for (uint32 z = 0; z < unifiedH; ++z)
    for (uint32 x = 0; x < unifiedW; ++x)
    {
        const bool inRebake = x >= dstX0 && x < dstX0 + kTileRes &&
                              z >= dstY0 && z < dstY0 + kTileRes;
        const float32 expected = inRebake ? baseline[z * unifiedW + x] + kBump
                                          : baseline[z * unifiedW + x];
        EXPECT_FLOAT_EQ(after[z * unifiedW + x], expected)
            << "texel (" << x << "," << z << ") inRebake=" << inRebake;
    }
}

TEST_F(TerrainRenderFeatureTest, UnifiedTiledTextures_ResizeReseedsSource)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    const TerrainHandle handle{0, 1};

    // Seed at a small size, then resize larger (simulates a runtime tiling reconfig).
    m_Feature->EnsureUnifiedTiledTextures(handle, 5, 5);
    const TextureHandle small = m_Feature->GetHeightmapTexture(handle);
    m_Feature->EnsureUnifiedTiledTextures(handle, 9, 9);
    const TextureHandle large = m_Feature->GetHeightmapTexture(handle);
    EXPECT_NE(small, large); // texture recreated at the new size

    // Patch the resized source and verify a readback reflects the new content.
    constexpr uint32 kTileRes = 5, kInterior = 4;
    for (uint32 tz = 0; tz < 2; ++tz)
    for (uint32 tx = 0; tx < 2; ++tx)
    {
        std::vector<float32> tile(kTileRes * kTileRes);
        for (uint32 lz = 0; lz < kTileRes; ++lz)
        for (uint32 lx = 0; lx < kTileRes; ++lx)
            tile[lz * kTileRes + lx] = StitchedHeight(tx * kInterior + lx, tz * kInterior + lz);
        m_Feature->UploadHeightmapRegion(handle, tile.data(), kTileRes, kTileRes,
                                         tx * kInterior, tz * kInterior);
    }

    std::vector<float32> readback;
    FlushAndReadHeightmap(*m_Feature, m_Device, handle, 9, 9, readback);
    for (uint32 z = 0; z < 9; ++z)
    for (uint32 x = 0; x < 9; ++x)
        EXPECT_FLOAT_EQ(readback[z * 9 + x], StitchedHeight(x, z));
}

// In-place re-provision safety: ReleaseTerrainResources raises the retire-generation signal the CBT
// renderer polls to purge the retired heightmap from its own descriptor ring (a path bindless-slot
// invalidation does not cover). Every retire (a SamplesPerMeter/size edit destroys and recreates the
// unified textures) must advance the generation so no bump is missed; a call that retires nothing
// still counts as a retire event (the terrain may be mid-stream), so it advances too.
TEST_F(TerrainRenderFeatureTest, ReleaseTerrainResources_AdvancesRetireGeneration)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    const TerrainHandle handle{0, 1};
    m_Feature->EnsureUnifiedTiledTextures(handle, 9, 9);
    ASSERT_TRUE(m_Feature->GetHeightmapTexture(handle).IsValid());

    const uint64 gen0 = m_Feature->GetTerrainTextureRetireGeneration();
    m_Feature->ReleaseTerrainResources(handle);
    const uint64 gen1 = m_Feature->GetTerrainTextureRetireGeneration();
    EXPECT_GT(gen1, gen0) << "retiring the unified set must raise the CBT purge signal";

    // A second re-provision (retire again) advances it once more — the CBT poll re-fires per event.
    m_Feature->EnsureUnifiedTiledTextures(TerrainHandle{1, 1}, 9, 9);
    m_Feature->ReleaseTerrainResources(TerrainHandle{1, 1});
    EXPECT_GT(m_Feature->GetTerrainTextureRetireGeneration(), gen1);
}

TEST_F(TerrainRenderFeatureTest, EnsureUnifiedTiledTextures_IdempotentNoReupload)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    const TerrainHandle handle{0, 1};
    m_Feature->EnsureUnifiedTiledTextures(handle, 9, 9);
    EXPECT_TRUE(m_Feature->HasPendingUploads()); // first creation queues the zero-fill

    // Drain the pending zero-fill.
    auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    m_Feature->FlushPendingUploads(cl.get());
    cl->End();
    m_Device->ExecuteCommandLists({cl.get()});
    m_Device->FinalizeFrame();
    m_Device->WaitForIdle();
    EXPECT_FALSE(m_Feature->HasPendingUploads());

    // Re-ensuring the same size must not recreate or re-upload (idle quiescence).
    m_Feature->EnsureUnifiedTiledTextures(handle, 9, 9);
    EXPECT_FALSE(m_Feature->HasPendingUploads());
}

// ---- E6: re-provision / recreate unification oracles ----
//
// A tiled terrain rebuilds two ways: a from-scratch CREATE (fresh handle, the unified set
// allocated immediately, so tiles upload as they integrate) and an in-place RE-PROVISION (a
// SamplesPerMeter/size edit that retires the old set and, under the VRAM staging barrier,
// withholds the new one for several frames). The extraction system reacts to
// EnsureUnifiedTiledTextures reporting "(re)created this frame" by re-marking every resident
// tile for a full re-upload, so a tile whose upload was dropped while the set was withheld is
// refilled the frame the set allocates. Before the fix the re-provision path cleared those
// tiles without uploading them, freezing their patch at the fresh texture's zero-clear (the
// "stuck tile" artifact; disable/enable healed it only because a from-scratch create allocates
// the set immediately). These oracles pin the recreate report and prove the two paths converge
// on byte-identical unified content.

// The recreate report is the signal the extraction re-seed hangs on: true on the frame a
// texture is allocated (fresh or resized), false when the existing texture is reused.
TEST_F(TerrainRenderFeatureTest, EnsureUnifiedTiledTextures_ReportsRecreatedOnAllocateNotReuse)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    const TerrainHandle handle{0, 1};
    EXPECT_TRUE(m_Feature->EnsureUnifiedTiledTextures(handle, 9, 9))
        << "first allocation must report recreated";
    EXPECT_FALSE(m_Feature->EnsureUnifiedTiledTextures(handle, 9, 9))
        << "reusing the same-size set must not report recreated";
    EXPECT_TRUE(m_Feature->EnsureUnifiedTiledTextures(handle, 17, 17))
        << "a resize (SamplesPerMeter edit) recreates the set and must report it";
    EXPECT_FALSE(m_Feature->EnsureUnifiedTiledTextures(handle, 17, 17))
        << "reusing the resized set must not report recreated";
}

// The re-provision VRAM staging barrier withholds the new set after ReleaseTerrainResources
// retires the old one: EnsureUnifiedTiledTextures reports NOT recreated and leaves the texture
// unallocated until the drain passes. Because the report is false, the extraction skips the
// re-mark this frame and keeps every resident tile dirty across the withhold — the tiles cannot
// be lost. (Advancing past the drain needs the per-frame FlushDeferredDestroys tick, which the
// device-only harness cannot drive; the withhold->recreate->refill transition is covered by the
// editor runtime verification.)
TEST_F(TerrainRenderFeatureTest, EnsureUnifiedTiledTextures_WithheldWhileStagingBarrierPending)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    const TerrainHandle handle{0, 1};
    ASSERT_TRUE(m_Feature->EnsureUnifiedTiledTextures(handle, 9, 9));
    ASSERT_TRUE(m_Feature->GetHeightmapTexture(handle).IsValid());

    // Retire the set — arms the staging barrier (withhold the new allocation for kMaxFrames).
    m_Feature->ReleaseTerrainResources(handle);
    EXPECT_FALSE(m_Feature->GetHeightmapTexture(handle).IsValid())
        << "retire clears the unified heightmap";

    // While withheld, the (re)allocation is deferred: no recreate report, no texture allocated.
    EXPECT_FALSE(m_Feature->EnsureUnifiedTiledTextures(handle, 9, 9))
        << "the staging barrier must withhold the new set (no recreate report)";
    EXPECT_FALSE(m_Feature->GetHeightmapTexture(handle).IsValid())
        << "no texture may be allocated while the barrier is pending";
}

// Recreate-vs-re-provision equivalence: the unified heightmap the RE-PROVISION path produces
// (allocate the old grid, then recreate at the new size and re-upload every tile — what the
// extraction does on the recreate report) is byte-identical to the one a from-scratch CREATE
// produces (allocate at the final size, upload every tile). Whatever partial/stale content the
// old grid held is discarded by the recreate; the full re-upload rebuilds the canonical source.
TEST_F(TerrainRenderFeatureTest, ReprovisionRecreate_UnifiedContentEquivalent)
{
    constexpr uint32 kTileRes = 5, kInterior = 4;
    constexpr uint32 kTilesX = 2, kTilesZ = 2;
    const uint32 unifiedW = kTilesX * kInterior + 1; // 9
    const uint32 unifiedH = kTilesZ * kInterior + 1; // 9
    const TerrainHandle handle{0, 1};

    auto uploadAllTiles = [&](TerrainRenderFeature& feat)
    {
        for (uint32 tz = 0; tz < kTilesZ; ++tz)
        for (uint32 tx = 0; tx < kTilesX; ++tx)
        {
            std::vector<float32> tile(kTileRes * kTileRes);
            for (uint32 lz = 0; lz < kTileRes; ++lz)
            for (uint32 lx = 0; lx < kTileRes; ++lx)
                tile[lz * kTileRes + lx] = StitchedHeight(tx * kInterior + lx, tz * kInterior + lz);
            feat.UploadHeightmapRegion(handle, tile.data(), kTileRes, kTileRes,
                                       tx * kInterior, tz * kInterior);
        }
    };

    // CREATE: allocate at the final size, upload every tile.
    std::vector<float32> createReadback;
    {
        TerrainRenderFeature feat;
        ASSERT_TRUE(feat.Initialize(m_Device));
        ASSERT_TRUE(feat.EnsureUnifiedTiledTextures(handle, unifiedW, unifiedH));
        uploadAllTiles(feat);
        FlushAndReadHeightmap(feat, m_Device, handle, unifiedW, unifiedH, createReadback);
    }

    // RE-PROVISION: allocate the old (smaller) grid holding pre-edit content, then recreate at
    // the new size (the SamplesPerMeter edit) and re-upload every tile on the recreate report.
    std::vector<float32> reprovReadback;
    {
        TerrainRenderFeature feat;
        ASSERT_TRUE(feat.Initialize(m_Device));
        ASSERT_TRUE(feat.EnsureUnifiedTiledTextures(handle, 5, 5)); // old grid, recreated
        std::vector<float32> stale(5 * 5, -999.0f);                 // pre-edit content
        feat.UploadHeightmapRegion(handle, stale.data(), 5, 5, 0, 0);
        ASSERT_TRUE(feat.EnsureUnifiedTiledTextures(handle, unifiedW, unifiedH))
            << "the re-provision resize must report recreated so the extraction re-uploads";
        uploadAllTiles(feat); // the extraction's re-mark -> full re-upload
        FlushAndReadHeightmap(feat, m_Device, handle, unifiedW, unifiedH, reprovReadback);
    }

    ASSERT_EQ(createReadback.size(), reprovReadback.size());
    for (size_t i = 0; i < createReadback.size(); ++i)
        EXPECT_FLOAT_EQ(reprovReadback[i], createReadback[i])
            << "unified texel " << i << " diverged between recreate and re-provision";
}

// The per-terrain params SSBO is a ring deeper than the device's pacing, so the write
// to an element lands at least one RETIRED frame after the frame that last read it.
// That reuse distance is only real if the rotation reaches every element.
// IDevice::GetFrameIndex() reports a slot in [0, framesInFlight), so reducing its VALUE
// caps the rotation at the device's pacing and leaves the last element allocated but
// never written. Drive the upload with the domain the device really produces — exactly
// what TerrainExtractionSystem passes — and observe the depth as the number of frames
// the published element takes to come back round.
TEST_F(TerrainRenderFeatureTest, TerrainParamsRingRotatesThroughEveryElement)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    const uint32 pacing = m_Device->GetFramesInFlight();
    ASSERT_GT(pacing, 1u) << "a paced device is the premise of this test";

    TerrainGPUParams params{};
    const TerrainInstanceInfo info{};
    params.WorldOriginX = 10.0f;
    params.WorldSizeX = 1024.0f;
    params.HeightScale = 128.0f;

    // Far past any ring the feature could size: a rotation that has not come back by
    // then never will.
    constexpr uint32 kRotationFrameLimit = 64;
    std::vector<uint32> seen;
    bool cameBackRound = false;
    for (uint32 f = 0; f < kRotationFrameLimit && !cameBackRound; ++f)
    {
        m_Feature->UploadTerrainParamsArray({&params, 1u}, {&info, 1u}, Terrain::kDefaultTerrainMaterials, f % pacing);
        const uint32 slot = m_Feature->GetLastTerrainParamsSlot();
        cameBackRound = !seen.empty() && slot == seen.front();
        if (!cameBackRound)
            seen.push_back(slot);
    }
    ASSERT_TRUE(cameBackRound) << "the counter must cycle, not run off past the ring";

    const uint32 ringDepth = static_cast<uint32>(seen.size());
    ASSERT_LT(pacing, ringDepth)
        << "the rotation came back after " << ringDepth << " frames: the ring must stay "
           "deeper than the device's pacing (" << pacing << ")";

    for (uint32 a = 0; a < ringDepth; ++a)
    {
        EXPECT_TRUE(m_Feature->GetTerrainParamsSSBO(seen[a]).IsValid())
            << "element " << seen[a] << " was published but never allocated";
        for (uint32 b = a + 1; b < ringDepth; ++b)
            EXPECT_NE(seen[a], seen[b])
                << "frames " << a << " and " << b << " wrote the same params element: the "
                   "rotation collapsed onto the device's pacing (" << pacing << "), so the "
                   "element beyond it is never written and the reuse distance is the pacing, "
                   "not the ring depth";
    }
}

// Two entry points can observe the same device frame (a second world/registry extraction
// in one frame). A repeated token must hold the element: rotating inside one frame would
// spend the reuse distance the ring depth buys.
TEST_F(TerrainRenderFeatureTest, TerrainParamsRepeatedDeviceIndexHoldsTheElement)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    TerrainGPUParams params{};
    const TerrainInstanceInfo info{};
    params.WorldSizeX = 512.0f;

    m_Feature->UploadTerrainParamsArray({&params, 1u}, {&info, 1u}, Terrain::kDefaultTerrainMaterials, 0u);
    m_Feature->UploadTerrainParamsArray({&params, 1u}, {&info, 1u}, Terrain::kDefaultTerrainMaterials, 1u);
    const uint32 first = m_Feature->GetLastTerrainParamsSlot();
    m_Feature->UploadTerrainParamsArray({&params, 1u}, {&info, 1u}, Terrain::kDefaultTerrainMaterials, 1u);

    EXPECT_EQ(m_Feature->GetLastTerrainParamsSlot(), first)
        << "a repeated device index is the same frame, not the next one";
}

namespace
{
// Whether the feature's last-upload copy holds exactly these params and material records.
void ExpectLastUploadBytes(const TerrainRenderFeature& feature, const TerrainGPUParams& params,
                           const std::vector<TerrainMaterialRecord>& materials, const char* when)
{
    std::vector<uint8> paramsBytes;
    std::vector<uint8> materialBytes;
    feature.CopyLastTerrainParamsAndMaterialBytes(paramsBytes, materialBytes);
    ASSERT_EQ(paramsBytes.size(), sizeof(params)) << when;
    EXPECT_EQ(std::memcmp(paramsBytes.data(), &params, sizeof(params)), 0) << when;
    ASSERT_EQ(materialBytes.size(), materials.size() * sizeof(TerrainMaterialRecord)) << when;
    EXPECT_EQ(std::memcmp(materialBytes.data(), materials.data(), materialBytes.size()), 0) << when;
}
} // namespace

// The grass placement's skip check compares the published params and material table byte for byte,
// so the copy it reads must be the bytes the last upload was given, both from that one upload. A
// tint change on its own must show in the material bytes: it changes every blade's ground colour.
TEST_F(TerrainRenderFeatureTest, LastUploadBytesAreTheParamsAndMaterialsItWasGiven)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    TerrainGPUParams params{};
    const TerrainInstanceInfo info{};
    params.WorldSizeX = 512.0f;
    std::vector<TerrainMaterialRecord> materials(Terrain::kDefaultTerrainMaterials,
                                                 Terrain::kDefaultTerrainMaterials + kTerrainLayerRoleCount);
    m_Feature->UploadTerrainParamsArray({&params, 1u}, {&info, 1u}, materials, 0u);
    ExpectLastUploadBytes(*m_Feature, params, materials, "first upload");

    materials[0].AlbedoR *= 0.5f;
    m_Feature->UploadTerrainParamsArray({&params, 1u}, {&info, 1u}, materials, 1u);
    ExpectLastUploadBytes(*m_Feature, params, materials, "after a tint change");
}

// Grass cells are culled against a box from the lowest to the highest ground the grass terrains
// hold. A terrain lowered below its transform must widen that box, or the grass in the valley is
// culled whenever the camera looks down into it.
TEST_F(TerrainRenderFeatureTest, TheGrassBoxSpansTheHeightsTheTerrainHolds)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    TerrainGPUParams params{};
    params.WorldSizeX = 512.0f;
    params.WorldOriginY = 0.0f;
    params.HeightScale = 128.0f;
    params.GrassEnabled = kTerrainGrassBitEnabled;
    params.GrassDensity = 40.0f;
    params.GrassBladeHeight = 0.5f;
    params.GrassBladeWidth = 0.02f;
    ASSERT_TRUE(TerrainGrassRowPlaces(params)) << "the row must place grass for the summary to read it";

    TerrainInstanceInfo info{};
    info.WorldOriginY = params.WorldOriginY;
    info.HeightScale = params.HeightScale;
    info.WorldMinY = -8.6f;
    info.WorldMaxY = 0.0f;
    m_Feature->UploadTerrainParamsArray({&params, 1u}, {&info, 1u}, Terrain::kDefaultTerrainMaterials, 0u);

    const auto summary = m_Feature->GetTerrainGrassPlacementSummary(m_Feature->GetLastTerrainParamsSlot());
    EXPECT_FLOAT_EQ(summary.WorldMinY, -8.6f);
    EXPECT_FLOAT_EQ(summary.WorldMaxY, 0.0f);
}

// The budget fit bounds the floor-band thinning with the summary's blade sizes. A card terrain has
// no blade width, so the thinnest blade reads 0 and the fit does not thin; the widest is the blade row's.
TEST_F(TerrainRenderFeatureTest, TheGrassSummaryCarriesTheCardRuleAndTheBladeExtremes)
{
    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    TerrainGPUParams blades{};
    blades.WorldSizeX = 512.0f;
    blades.GrassEnabled = kTerrainGrassBitEnabled;
    blades.GrassDensity = 40.0f;
    blades.GrassBladeHeight = 0.5f;
    blades.GrassBladeWidth = 0.032f;
    TerrainGPUParams cards = blades;
    cards.GrassEnabled = kTerrainGrassBitEnabled | kTerrainGrassBitTextureCard;
    cards.GrassTextureCardsPerSquareMeter = 4.0f;
    cards.GrassBladeHeight = 0.3f;
    cards.GrassBladeWidth = 0.02f;
    ASSERT_TRUE(TerrainGrassRowPlaces(blades));
    ASSERT_TRUE(TerrainGrassRowPlaces(cards));

    const TerrainGPUParams rows[] = {blades, cards};
    TerrainInstanceInfo infos[] = {TerrainInstanceInfo{}, TerrainInstanceInfo{}};
    infos[0].GrassFarThinning = 0.25f;
    infos[1].GrassFarThinning = 0.75f;
    m_Feature->UploadTerrainParamsArray(rows, infos, Terrain::kDefaultTerrainMaterials, 0u);

    const auto summary = m_Feature->GetTerrainGrassPlacementSummary(m_Feature->GetLastTerrainParamsSlot());
    EXPECT_FLOAT_EQ(summary.MinBladeWidth, 0.0f) << "a card terrain must turn the fit's thinning off";
    EXPECT_FLOAT_EQ(summary.MinBladeHeight, 0.3f);
    EXPECT_FLOAT_EQ(summary.MaxBladeWidth, 0.032f);
    EXPECT_FLOAT_EQ(summary.MinFarThinning, 0.25f) << "the ring bound needs the lowest dial";
    EXPECT_FLOAT_EQ(summary.MaxBladeReach, std::max(TerrainGrassBladeReach(blades), TerrainGrassBladeReach(cards)))
        << "every cell box must hold the farthest vertex of every row";
}

namespace
{
struct LiveDeviceResources
{
    size_t Buffers = 0;
    size_t Textures = 0;
    size_t TextureViews = 0;
    size_t Samplers = 0;
};

// Retires every release on the shared device first, so the counts hold only live resources.
LiveDeviceResources CountLiveDeviceResources(const IDevice& device)
{
    RetireSharedDeviceReleases();
    const IDevice::ResourcePoolStats stats = device.GetResourcePoolStats();
    return {stats.liveBuffers, stats.liveTextures, stats.liveTextureViews, stats.liveSamplers};
}
} // namespace

// The feature owns its samplers, its params and material rings, every terrain texture set with
// its storage views, and its own deferred-destroy queues. Destroying it releases all of them.
TEST_F(TerrainRenderFeatureTest, DestroyingTheFeatureReleasesEveryGpuResourceItCreated)
{
    const LiveDeviceResources before = CountLiveDeviceResources(*m_Device);

    m_Feature = std::make_unique<TerrainRenderFeature>();
    ASSERT_TRUE(m_Feature->Initialize(m_Device));

    TerrainGPUParams params{};
    const TerrainInstanceInfo info{};
    m_Feature->UploadTerrainParamsArray({&params, 1u}, {&info, 1u}, Terrain::kDefaultTerrainMaterials, 0);

    const TerrainHandle kept{0, 1};
    const TerrainHandle retired{1, 1};
    for (const TerrainHandle handle : {kept, retired})
    {
        ASSERT_TRUE(m_Feature->EnsureUnifiedTiledTextures(handle, 9, 9));
        m_Feature->EnsureAtlasHeightTexture(handle, 16);
        m_Feature->EnsureAtlasCoarseTexture(handle, 4);
        m_Feature->EnsureAtlasSplatTexture(handle, 16);
        m_Feature->EnsureAtlasNormalTexture(handle, 16);
        m_Feature->EnsureAtlasSplatCoarseTexture(handle, 4);
        m_Feature->EnsureAtlasNormalCoarseTexture(handle, 4);
    }
    const std::vector<float32> tile(5 * 5, 1.0f);
    m_Feature->UploadHeightmapRegion(kept, tile.data(), 5, 5, 0, 0);
    // The retired set waits in the feature's own deferred queues when the feature dies.
    m_Feature->ReleaseTerrainResources(retired);

    const LiveDeviceResources alive = CountLiveDeviceResources(*m_Device);
    ASSERT_GT(alive.Buffers, before.Buffers) << "the premise: the feature created buffers";
    ASSERT_GT(alive.Textures, before.Textures) << "the premise: the feature created textures";
    ASSERT_GT(alive.Samplers, before.Samplers) << "the premise: the feature created samplers";

    m_Feature.reset();

    const LiveDeviceResources after = CountLiveDeviceResources(*m_Device);
    EXPECT_EQ(after.Buffers, before.Buffers);
    EXPECT_EQ(after.Textures, before.Textures);
    EXPECT_EQ(after.TextureViews, before.TextureViews);
    EXPECT_EQ(after.Samplers, before.Samplers);
}

namespace
{
// The bound the frame upload asserts (CBTResources::UploadFrameParams) against the residual of one axis of a corner.
void ExpectResidualInsideItsBound(const Mathematics::WorldPosition& center, float32 size)
{
    const TerrainCorner corner(center, size, size);
    CBTTerrain::CBTFrameParams params{};
    CBTTerrain::SetPlanarTerrainCorner(params, corner.ExactX(), corner.ExactZ(), corner.Float32X(), corner.Float32Z());
    EXPECT_LE(std::abs(params.TerrainCornerResidual.x), CBTTerrain::PlanarCornerResidualBound(corner.Float32X(), size))
        << "center " << center.X << " size " << size << " residual " << params.TerrainCornerResidual.x;
    EXPECT_LE(std::abs(params.TerrainCornerResidual.y), CBTTerrain::PlanarCornerResidualBound(corner.Float32Z(), size))
        << "center " << center.Z << " size " << size << " residual " << params.TerrainCornerResidual.y;
}

// The next value in [0, 1) of a fixed-seed generator.
float64 NextUnit(uint64_t& state)
{
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<float64>(state >> 11) * 0x1.0p-53;
}
} // namespace

// The residual of a terrain's corner (TerrainInstanceInfo::Corner, the exact corner less the 32-bit corner) stays
// inside the bound the frame upload asserts, over the documented range |x| < 2^24 m. The center and the subtraction
// round once each, so the residual reaches one full 32-bit step: the first case is -1 m, the second is a corner of
// 0 m with a residual of 0.03 m.
TEST(TerrainInstanceCorner, TheResidualStaysInsideTheBoundTheFrameUploadAsserts)
{
    {
        const TerrainCorner corner(Mathematics::WorldPosition{9000001.5, 0.0, 0.0}, 1001.0f, 1001.0f);
        EXPECT_EQ(corner.ExactX() - static_cast<float64>(corner.Float32X()), -1.0);
    }
    ExpectResidualInsideItsBound(Mathematics::WorldPosition{9000001.5, 0.0, 9000001.5}, 1001.0f);
    ExpectResidualInsideItsBound(Mathematics::WorldPosition{600000.03, 0.0, -600000.03}, 1200000.0f);

    constexpr float64 kRange = 16777216.0; // 2^24 m
    uint64_t state = 0xC0F2E2ull;
    uint32_t checked = 0;
    while (checked < 100000u)
    {
        const float32 size = static_cast<float32>(std::exp2(24.0 * NextUnit(state)));
        float64 center = (2.0 * NextUnit(state) - 1.0) * kRange;
        if (checked % 2u == 1u)
        {
            // A center within two 32-bit steps of a power of two, where the corner and the center fall in different
            // octaves.
            const float64 sign = NextUnit(state) < 0.5 ? -1.0 : 1.0;
            const float64 edge = std::exp2(std::floor(23.0 * NextUnit(state)) + 1.0) * sign;
            const float32 edge32 = static_cast<float32>(edge);
            const float64 step = static_cast<float64>(std::nextafter(edge32, 2.0f * edge32) - edge32);
            center = edge + (4.0 * NextUnit(state) - 2.0) * std::abs(step);
        }
        if (std::abs(center) + 0.5 * size >= kRange)
            continue;
        ExpectResidualInsideItsBound(Mathematics::WorldPosition{center, 0.0, -center}, size);
        ++checked;
    }
}
