// Stage 1.2 / 2a isolation tests for the RenderGraph resource pools, over the REAL engine
// IDevice (headless Vulkan): reuse, frame-age eviction, bounded growth, deferred
// destruction, the invisible-view age-out, and cross-frame state carry.

#include "LogCapture.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Tests/RenderGraph/RGTestDevice.h"
#include "Tests/ScopedEnvVar.h"
#if defined(RENDERING_HAS_VULKAN)
#include "Vulkan/VulkanDevice/VulkanDevice.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;     // TextureDesc/BufferDesc/handles/enums/IDevice
using namespace GameEngine::Rendering::RenderGraph; // RenderGraph pools
using GameEngine::Rendering::RenderGraph::Test::FramePools;
using GameEngine::Rendering::RenderGraph::Test::MakeHeadlessDevice;
using GameEngine::Rendering::Tests::ScopedEnvVar;

namespace
{
TextureDesc Tex(uint32_t w, uint32_t h, TextureFormat fmt = TextureFormat::RGBA8_UNORM)
{
    TextureDesc d;
    d.width = w;
    d.height = h;
    d.format = static_cast<uint32_t>(fmt);
    d.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget);
    return d;
}
BufferDesc Buf(uint64_t size)
{
    BufferDesc d;
    d.size = size;
    d.usage = static_cast<uint32_t>(BufferUsage::Storage);
    d.memoryUsage = BufferMemoryUsage::DeviceLocal;
    return d;
}
} // namespace

#define RG_REQUIRE_DEVICE(dev)                                                                        \
    auto dev = MakeHeadlessDevice();                                                                   \
    if (!dev)                                                                                          \
    GTEST_SKIP() << "no headless device available"

// ── Transient pool ──────────────────────────────────────────────────────────

TEST(RGTransientPool, ReusesFreeEntryOfMatchingDescAcrossFrames)
{
    RG_REQUIRE_DEVICE(dev);
    RGTransientPool pool(dev.get());
    const TextureHandle h0 = pool.AcquireTexture(Tex(64, 64), 0);
    pool.ReleaseFrame(0);
    const TextureHandle h1 = pool.AcquireTexture(Tex(64, 64), 1);
    EXPECT_TRUE(h0.IsValid());
    EXPECT_EQ(h0, h1) << "matching desc must reuse the freed entry";
    EXPECT_EQ(pool.Allocs(), 1u);
    EXPECT_EQ(pool.Hits(), 1u);
    EXPECT_EQ(pool.TexturePoolSize(), 1u);
}

// Under the device's NaN fill a transient read before its first write must
// read the fill, so the pool hands out a fresh physical every frame.
TEST(RGTransientPool, DoesNotRecycleWhileTheDeviceFillsNewResourcesWithNaN)
{
    const ScopedEnvVar fill("GE_VK_FILL_NEW_TARGETS_NAN", "1");
    RG_REQUIRE_DEVICE(dev);
    ASSERT_TRUE(dev->DebugFillsNewResourcesWithNaN());
    RGTransientPool pool(dev.get());
    pool.AcquireTexture(Tex(64, 64), 0);
    pool.AcquireBuffer(Buf(256), 0);
    pool.ReleaseFrame(0);
    EXPECT_EQ(pool.TexturePoolSize(), 0u);
    EXPECT_EQ(pool.BufferPoolSize(), 0u);
    pool.AcquireTexture(Tex(64, 64), 1);
    pool.AcquireBuffer(Buf(256), 1);
    EXPECT_EQ(pool.Allocs(), 4u);
    EXPECT_EQ(pool.Hits(), 0u);
}

TEST(RGTransientPool, StableShapeReachesSteadyStateWithNoGrowthOver1000Frames)
{
    RG_REQUIRE_DEVICE(dev);
    RGTransientPool pool(dev.get());
    for (uint64_t f = 0; f < 1000; ++f)
    {
        pool.AcquireTexture(Tex(1920, 1080), f);
        pool.AcquireTexture(Tex(960, 540), f);
        pool.AcquireTexture(Tex(512, 512), f);
        pool.AcquireBuffer(Buf(4096), f);
        pool.AcquireBuffer(Buf(8192), f);
        pool.ReleaseFrame(f);
        pool.EvictIdle(f, /*maxIdleFrames=*/10);
    }
    EXPECT_EQ(pool.TexturePoolSize(), 3u);
    EXPECT_EQ(pool.BufferPoolSize(), 2u);
    EXPECT_EQ(pool.Allocs(), 5u) << "only the first frame allocates";
    const uint64_t bytes = pool.TextureBytesInPool() + pool.BufferBytesInPool();
    EXPECT_GT(bytes, 0u);
}

// A one-texel volume is a 3D image and a one-texel 2D texture is not: the pool never gives one for the other.
TEST(RGTransientPool, KeepsAOneTexelVolumeApartFromAOneTexel2DTexture)
{
    RG_REQUIRE_DEVICE(dev);
    RGTransientPool pool(dev.get());
    TextureDesc volume = Tex(1, 1);
    volume.flags = TextureCreateFlags::Volume;
    const TextureHandle h0 = pool.AcquireTexture(volume, 0);
    pool.ReleaseFrame(0);
    const TextureHandle h1 = pool.AcquireTexture(Tex(1, 1), 1);
    EXPECT_TRUE(h0.IsValid());
    EXPECT_NE(h0, h1) << "a 2D texture reused the volume's entry";
}

TEST(RGTransientPool, EvictsEntriesIdleBeyondMaxIdleFrames)
{
    RG_REQUIRE_DEVICE(dev);
    RGTransientPool pool(dev.get());
    for (uint64_t f = 0; f <= 2; ++f)
    {
        pool.AcquireTexture(Tex(128, 128), f);
        pool.ReleaseFrame(f);
        pool.EvictIdle(f, 5);
    }
    EXPECT_EQ(pool.TexturePoolSize(), 1u);
    for (uint64_t f = 3; f <= 9; ++f)
    {
        pool.ReleaseFrame(f);
        pool.EvictIdle(f, 5);
    }
    EXPECT_EQ(pool.TexturePoolSize(), 0u) << "idle entry reclaimed after maxIdleFrames";
}

TEST(RGTransientPool, BudgetEvictionCapsBytes)
{
    RG_REQUIRE_DEVICE(dev);
    RGTransientPool pool(dev.get());
    // Four distinct 4-bytes-per-texel formats at the same size -> equal byte cost.
    const TextureFormat fmts[4] = {TextureFormat::RGBA8_UNORM, TextureFormat::RGBA8_SRGB,
                                   TextureFormat::BGRA8_UNORM, TextureFormat::BGRA8_SRGB};
    pool.AcquireTexture(Tex(256, 256, fmts[0]), 0);
    const uint64_t perTex = pool.TextureBytesInPool();
    for (int i = 1; i < 4; ++i)
        pool.AcquireTexture(Tex(256, 256, fmts[i]), 0);
    pool.SetBudgetBytes(/*textureBudget=*/2 * perTex, /*bufferBudget=*/0);
    pool.ReleaseFrame(0);
    pool.EvictIdle(0, /*maxIdleFrames=*/100000);
    EXPECT_LE(pool.TextureBytesInPool(), 2 * perTex) << "budget enforced";
    EXPECT_EQ(pool.TexturePoolSize(), 2u);
}

// ── Cross-frame resource pool ───────────────────────────────────────────────

TEST(RGResourcePool, ReusesHandleForSameNameAndDesc)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    const TextureHandle h0 = pool.GetOrCreateTexture("History", Tex(1920, 1080), 0);
    const TextureHandle h1 = pool.GetOrCreateTexture("History", Tex(1920, 1080), 1);
    EXPECT_TRUE(h0.IsValid());
    EXPECT_EQ(h0, h1);
    EXPECT_EQ(pool.Size(), 1u);
}

TEST(RGResourcePool, DescChangeReallocatesAndDefersOldUntilInFlightElapses)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    const TextureHandle h0 = pool.GetOrCreateTexture("HiZ", Tex(1024, 1024), 0);
    const TextureHandle h1 = pool.GetOrCreateTexture("HiZ", Tex(2048, 2048), 1); // resize
    EXPECT_NE(h0, h1);
    EXPECT_EQ(pool.DeferredCount(), 1u);

    pool.TickPoolElements(/*frame=*/1, /*maxIdle=*/100, /*framesInFlight=*/2);
    EXPECT_EQ(pool.DeferredCount(), 1u) << "not yet retired (1 < 1+2)";

    pool.TickPoolElements(/*frame=*/3, 100, 2);
    EXPECT_EQ(pool.DeferredCount(), 0u) << "old handle retired after in-flight window";
    EXPECT_EQ(pool.Size(), 1u);
}

// A usage requirement is applied on the NEXT GetOrCreate (the current physical
// predates it), as one realloc; after that the importer's unwidened desc keeps
// matching, so a widened entry never realloc-thrashes against its importer.
TEST(RGResourcePool, RequiredUsageWidensTheNextMaterializationThenMatches)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    const TextureHandle h0 = pool.GetOrCreateTexture("Output", Tex(256, 256), 0);
    pool.RequireTextureUsage("Output", TextureUsage::TransferSrc);
    EXPECT_EQ(pool.DeferredCount(), 0u) << "a requirement alone must not touch the live physical";

    bool fresh = false;
    const TextureHandle h1 = pool.GetOrCreateTexture("Output", Tex(256, 256), 1, &fresh);
    EXPECT_NE(h0, h1) << "the next materialization carries the required usage";
    EXPECT_TRUE(fresh) << "a widening realloc is a fresh physical like any other";
    EXPECT_EQ(pool.DeferredCount(), 1u);

    const TextureHandle h2 = pool.GetOrCreateTexture("Output", Tex(256, 256), 2, &fresh);
    EXPECT_EQ(h1, h2) << "the importer's unwidened desc must match the widened entry";
    EXPECT_EQ(pool.DeferredCount(), 1u) << "no second realloc";

    // Re-requiring what the entry already carries is a no-op.
    pool.RequireTextureUsage("Output", TextureUsage::TransferSrc);
    EXPECT_EQ(pool.GetOrCreateTexture("Output", Tex(256, 256), 3), h2);
    EXPECT_EQ(pool.DeferredCount(), 1u);
}

// The requirement is a fact about the NAME, not about one physical: a resize
// realloc must carry it, or the first capture after every resize would hit an
// unwidened target again.
TEST(RGResourcePool, RequiredUsageSurvivesAResizeRealloc)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    pool.GetOrCreateTexture("Output", Tex(256, 256), 0);
    pool.RequireTextureUsage("Output", TextureUsage::TransferSrc);
    const TextureHandle widened = pool.GetOrCreateTexture("Output", Tex(256, 256), 1);
    ASSERT_EQ(pool.DeferredCount(), 1u);

    const TextureHandle resized = pool.GetOrCreateTexture("Output", Tex(512, 512), 2);
    EXPECT_NE(widened, resized);
    ASSERT_EQ(pool.DeferredCount(), 2u);

    // Re-requiring after the resize must find nothing to widen: the resized
    // physical already carries it.
    pool.RequireTextureUsage("Output", TextureUsage::TransferSrc);
    EXPECT_EQ(pool.GetOrCreateTexture("Output", Tex(512, 512), 3), resized);
    EXPECT_EQ(pool.DeferredCount(), 2u) << "the resize realloc dropped the requirement";
}

TEST(RGResourcePool, AgesOutResourcesOfAHiddenView)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    for (uint64_t f = 0; f <= 3; ++f)
        pool.GetOrCreateTexture("GameView.Color", Tex(1920, 1080), f);
    EXPECT_EQ(pool.Size(), 1u);
    for (uint64_t f = 4; f <= 9; ++f)
        pool.TickPoolElements(f, /*maxIdle=*/5, /*framesInFlight=*/2);
    EXPECT_EQ(pool.Size(), 0u) << "hidden view's resource ages out";
}

// ── Freshness arm ───────────────────────────────────────────────────────────
// Pool memory is never zeroed and physicals are recycled from evicted entries,
// so a cross-frame history consumer (TAA / SSSR) needs to know when what it
// wrote is gone. Neither the name nor DescEqual can tell it: after an age-out,
// a resize realloc or a device rebuild the SAME name and desc come back over a
// DIFFERENT, undefined physical. These lock the four cases.

TEST(RGResourcePool, FreshnessArmClearsOnlyAfterInitializationAndStaysClearOnReuse)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    bool fresh = false;
    pool.GetOrCreateTexture("View0.History", Tex(256, 256), 0, &fresh);
    EXPECT_TRUE(fresh) << "first use is fresh: nothing was ever written";

    // Re-import BEFORE any executed frame wrote it: the arm must persist, or a
    // frame declared and then abandoned (swapchain acquire failure) would
    // silently discharge a zero-init that never recorded.
    fresh = false;
    pool.GetOrCreateTexture("View0.History", Tex(256, 256), 1, &fresh);
    EXPECT_TRUE(fresh) << "arm must survive until an executed frame initializes it";

    pool.MarkTextureInitialized("View0.History");
    fresh = true;
    pool.GetOrCreateTexture("View0.History", Tex(256, 256), 2, &fresh);
    EXPECT_FALSE(fresh) << "steady-state reuse must NOT report fresh";
    // Mutation: drop the `if (outNeedsFreshInit) *outNeedsFreshInit = e.NeedsFreshInit;`
    // re-report on the desc-match path and the abandoned-frame case goes red.
}

// The load-bearing one: this is the case no frame counter and no desc compare
// can see — a cross-frame history consumer would blend against uninitialized
// memory believing its own texels survived.
TEST(RGResourcePool, AgeOutThenReimportReportsFreshUnderSameNameAndDesc)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    bool fresh = false;
    pool.GetOrCreateTexture("HiddenView.History", Tex(512, 512), 0, &fresh);
    pool.MarkTextureInitialized("HiddenView.History");

    fresh = true;
    pool.GetOrCreateTexture("HiddenView.History", Tex(512, 512), 1, &fresh);
    ASSERT_FALSE(fresh) << "precondition: history is resident and initialized";

    // The view stops declaring (collapsed pane, background window) and ages out.
    for (uint64_t f = 2; f <= 12; ++f)
        pool.TickPoolElements(f, /*maxIdle=*/5, /*framesInFlight=*/2);
    ASSERT_EQ(pool.Size(), 0u) << "precondition: the entry was evicted";

    // The view comes back with byte-identical name and desc.
    fresh = false;
    pool.GetOrCreateTexture("HiddenView.History", Tex(512, 512), 13, &fresh);
    EXPECT_TRUE(fresh) << "a recycled physical must report fresh: blending against "
                          "it would read uninitialized memory";
    // Mutation: stop writing outNeedsFreshInit on the not-found path and this
    // goes red — which is exactly the pre-mechanism behaviour. (Dropping only
    // `e.NeedsFreshInit = true;` there is caught by the abandoned-frame assert
    // in FreshnessArmClears... instead: the out-param literal still reports the
    // creating frame itself.)
}

TEST(RGResourcePool, ResizeReallocReportsFresh)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    bool fresh = false;
    pool.GetOrCreateTexture("View0.History", Tex(1920, 1080), 0, &fresh);
    pool.MarkTextureInitialized("View0.History");

    fresh = false;
    pool.GetOrCreateTexture("View0.History", Tex(1600, 1080), 1, &fresh);
    EXPECT_TRUE(fresh) << "a desc change reallocates: the old contents are gone";

    // The realloc frame may be abandoned before Execute: the entry's arm must
    // persist so the next importer still sees fresh.
    fresh = false;
    pool.GetOrCreateTexture("View0.History", Tex(1600, 1080), 2, &fresh);
    EXPECT_TRUE(fresh) << "an abandoned realloc frame must not discharge the arm";
    // Mutations: stop writing outNeedsFreshInit on the realloc path -> first
    // assert red; drop `e.NeedsFreshInit = true;` there -> second assert red.
}

TEST(RGResourcePool, DeviceRebuildDropReportsFresh)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    bool fresh = false;
    pool.GetOrCreateTexture("View0.History", Tex(256, 256), 0, &fresh);
    pool.MarkTextureInitialized("View0.History");

    pool.DropAllAfterDeviceRebuild();

    fresh = false;
    pool.GetOrCreateTexture("View0.History", Tex(256, 256), 1, &fresh);
    EXPECT_TRUE(fresh) << "an in-place device rebuild freed the physical; the "
                          "recreated one holds nothing this view wrote";
    // Mutation: have DropAllAfterDeviceRebuild retain entries (or the not-found
    // path skip the arm) and this goes red.
}

// A buffer's content key is 0 when the pool makes the buffer (first use, realloc, age-out, device rebuild)
// and holds the set value while frames import the buffer.
TEST(RGResourcePool, ABufferContentKeyLivesAndDiesWithItsRecord)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    constexpr uint64_t kKey = 0x5EEDu;
    constexpr uint64_t kMaxIdleFrames = 5;
    pool.GetOrCreateBuffer("View0.Mean", Buf(16), 0);
    EXPECT_EQ(pool.GetBufferContentKey("View0.Mean"), 0u) << "a new buffer holds nothing a writer named";
    EXPECT_EQ(pool.GetBufferContentKey("Unknown"), 0u);

    pool.SetBufferContentKey("View0.Mean", kKey);
    for (uint64_t frame = 1; frame <= kMaxIdleFrames + 2; ++frame)
    {
        pool.GetOrCreateBuffer("View0.Mean", Buf(16), frame);
        pool.TickPoolElements(frame, kMaxIdleFrames, /*framesInFlight=*/2);
    }
    EXPECT_EQ(pool.GetBufferContentKey("View0.Mean"), kKey) << "an imported buffer keeps its key";

    pool.GetOrCreateBuffer("View0.Mean", Buf(32), kMaxIdleFrames + 3);
    EXPECT_EQ(pool.GetBufferContentKey("View0.Mean"), 0u) << "a realloc drops the contents and the key";

    pool.SetBufferContentKey("View0.Mean", kKey);
    for (uint64_t frame = kMaxIdleFrames + 4; frame <= 3 * kMaxIdleFrames + 4; ++frame)
        pool.TickPoolElements(frame, kMaxIdleFrames, /*framesInFlight=*/2);
    ASSERT_EQ(pool.Size(), 0u) << "precondition: the entry aged out";
    pool.GetOrCreateBuffer("View0.Mean", Buf(32), 3 * kMaxIdleFrames + 5);
    EXPECT_EQ(pool.GetBufferContentKey("View0.Mean"), 0u) << "an aged-out buffer comes back without its key";

    pool.SetBufferContentKey("View0.Mean", kKey);
    pool.DropAllAfterDeviceRebuild();
    pool.GetOrCreateBuffer("View0.Mean", Buf(32), 3 * kMaxIdleFrames + 6);
    EXPECT_EQ(pool.GetBufferContentKey("View0.Mean"), 0u) << "a device rebuild drops the key";
}

TEST(RGResourcePool, StateCarriesAcrossFramesOnReuseAndResetsOnRealloc)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    pool.GetOrCreateTexture("Shadow", Tex(2048, 2048), 0);
    pool.SetState("Shadow", ResourceState::ShaderResource);
    pool.GetOrCreateTexture("Shadow", Tex(2048, 2048), 1); // reuse
    EXPECT_EQ(pool.GetState("Shadow"), ResourceState::ShaderResource) << "state carried across frames";

    pool.GetOrCreateTexture("Shadow", Tex(4096, 4096), 2); // desc change -> realloc
    EXPECT_EQ(pool.GetState("Shadow"), ResourceState::Undefined) << "fresh allocation resets state";
}

// ── Slice 0b: introspection enumeration (VRAM panel / MCP listing) ──────────

TEST(RGResourcePool, ForEachEntryEnumeratesNamesBytesAndState)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    pool.GetOrCreateTexture("View.History", Tex(64, 64), 0);
    pool.GetOrCreateTexture("View.HiZ", Tex(32, 32), 0);
    pool.GetOrCreateBuffer("View.Readback", Buf(256), 0);
    pool.SetState("View.History", ResourceState::ShaderResource);

    size_t count = 0;
    uint64_t bytes = 0;
    bool sawHistoryState = false;
    pool.ForEachEntry(
        [&](const RGResourcePool::EntryInfo& e)
        {
            ++count;
            bytes += e.Bytes;
            if (e.IsTexture && std::string(e.Name) == "View.History")
                sawHistoryState = e.State == ResourceState::ShaderResource;
        });
    EXPECT_EQ(count, pool.Size());
    EXPECT_EQ(bytes, pool.BytesInPool());
    EXPECT_TRUE(sawHistoryState);
}

TEST(RGTransientPool, ForEachEntryReflectsInUseLifecycle)
{
    RG_REQUIRE_DEVICE(dev);
    RGTransientPool pool(dev.get());
    pool.AcquireTexture(Tex(64, 64), 0);
    pool.AcquireBuffer(Buf(128), 0);

    size_t inUse = 0;
    pool.ForEachEntry([&](const RGTransientPool::EntryInfo& e) { inUse += e.InUse ? 1 : 0; });
    EXPECT_EQ(inUse, 2u);

    pool.ReleaseFrame(0);
    inUse = 0;
    size_t total = 0;
    pool.ForEachEntry(
        [&](const RGTransientPool::EntryInfo& e)
        {
            ++total;
            inUse += e.InUse ? 1 : 0;
        });
    EXPECT_EQ(total, 2u);
    EXPECT_EQ(inUse, 0u) << "released entries enumerate as free";
}

// ── Pool-owned single-mip views ─────────────────────────────────────────────
// Mip-chain compute (HZB / SPD) binds one level of a pooled texture at a time,
// which needs a single-mip VkImageView per level. The pool owns those views
// because it owns the image: every transition that releases a texture must
// release its views, and nothing outside the pool may hold them across a frame.

namespace
{
TextureDesc MipChainTex(uint32_t w, uint32_t h, uint32_t mips)
{
    TextureDesc d = Tex(w, h, TextureFormat::R32_FLOAT);
    d.mipLevels = mips;
    d.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource);
    return d;
}
} // namespace

// The rule GetOrCreateMipView applies when it decides between a 2D and a 2D
// ARRAY mip view. It must match the one the backend applies to an image's
// default view, or one texture presents two shapes: a sampler2DArray default
// SRV alongside an image2D storage view of the same image, or vice versa.
// ForceArrayView is the case a bare `arrayLayers > 1` misses — it is how a
// single-layer image declares itself array-shaped.
TEST(RGResourcePool, ArrayViewRuleMatchesTheBackendsDefaultViewRule)
{
    TextureDesc plain = MipChainTex(64, 64, 7);
    EXPECT_FALSE(NeedsArrayView(plain)) << "a plain single-layer image takes a 2D view";

    TextureDesc layered = MipChainTex(64, 64, 7);
    layered.arrayLayers = 4;
    EXPECT_TRUE(NeedsArrayView(layered)) << "more than one layer needs an array view";

    TextureDesc forced = MipChainTex(64, 64, 7);
    forced.flags = TextureCreateFlags::ForceArrayView;
    EXPECT_TRUE(NeedsArrayView(forced))
        << "a single-layer image declared array-shaped still needs an array view";
}

// Exercises the array branch of GetOrCreateMipView end to end. The view TYPE is
// not observable through any public device query, so this locks what is: an
// array image gets a valid, per-mip-distinct view for every level of its chain,
// through the same caching the single-layer tests cover.
TEST(RGResourcePool, MipViewsOfAnArrayImageAreCreatedPerMip)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    TextureDesc desc = MipChainTex(64, 64, 7);
    desc.arrayLayers = 4;
    const TextureHandle h = pool.GetOrCreateTexture("ShadowMinMaxPyramid", desc, 0);

    std::vector<TextureViewHandle> views;
    for (uint32_t mip = 0; mip < 7; ++mip)
    {
        views.push_back(pool.GetOrCreateMipView(h, mip));
        ASSERT_TRUE(views.back().IsValid()) << "array mip " << mip << " has no view";
    }
    for (uint32_t mip = 1; mip < 7; ++mip)
        EXPECT_NE(views[mip], views[mip - 1]) << "each mip gets its own view";
    EXPECT_EQ(pool.GetOrCreateMipView(h, 3), views[3]) << "array mip views cache like 2D ones";
}

// A pass that declares one layer binds a view of that layer only. Each layer gets its own cached
// view beside the whole-level view, and a realloc releases them with the image.
TEST(RGResourcePool, LayerViewsOfAnArrayImageAreCachedPerLayerAndDieWithTheImage)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    TextureDesc desc = MipChainTex(64, 64, 2);
    desc.arrayLayers = 4;
    const TextureHandle h = pool.GetOrCreateTexture("MsmMoments", desc, 0);
    const TextureViewHandle whole = pool.GetOrCreateMipView(h, 0);
    ASSERT_TRUE(whole.IsValid());

    std::vector<TextureViewHandle> layerViews;
    for (uint32_t layer = 0; layer < 4; ++layer)
    {
        layerViews.push_back(pool.GetOrCreateMipView(h, 0, layer));
        ASSERT_TRUE(layerViews.back().IsValid()) << "layer " << layer << " has no view";
        EXPECT_NE(layerViews.back(), whole) << "a layer view is not the whole-level view";
    }
    for (uint32_t layer = 1; layer < 4; ++layer)
        EXPECT_NE(layerViews[layer], layerViews[layer - 1]) << "each layer gets its own view";
    EXPECT_EQ(pool.GetOrCreateMipView(h, 0, 2), layerViews[2]) << "a layer view is cached";
    EXPECT_EQ(pool.GetOrCreateMipView(h, 0), whole) << "the whole-level view keeps its slot";
    EXPECT_NE(pool.GetOrCreateMipView(h, 1), layerViews[3]) << "the next mip's whole-level view is not a layer view";
    EXPECT_FALSE(pool.GetOrCreateMipView(h, 0, 4).IsValid()) << "a layer past the array";

    desc.width = 32;
    const TextureHandle h1 = pool.GetOrCreateTexture("MsmMoments", desc, 1);
    ASSERT_NE(h1, h);
    EXPECT_FALSE(pool.GetOrCreateMipView(h, 0, 2).IsValid()) << "the old image's layer views go with it";
    const TextureViewHandle fresh = pool.GetOrCreateMipView(h1, 0, 2);
    ASSERT_TRUE(fresh.IsValid());
    EXPECT_NE(fresh, layerViews[2]) << "the new image gets new layer views";

    // The retire window closes: the old image's six views (two whole levels, four layers) go with it.
    const size_t destroysBeforeRetire = dev->GetResourcePoolStats().deferredTextureViews;
    pool.TickPoolElements(/*frame=*/3, /*maxIdle=*/100, /*framesInFlight=*/2);
    EXPECT_EQ(dev->GetResourcePoolStats().deferredTextureViews, destroysBeforeRetire + 6u)
        << "the retire did not release the old image's views";
}

TEST(RGResourcePool, MipViewsAreStableAcrossFramesForAnUnchangedPhysical)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    const TextureHandle h = pool.GetOrCreateTexture("HiZ", MipChainTex(64, 64, 7), 0);
    const TextureViewHandle v0 = pool.GetOrCreateMipView(h, 3);
    ASSERT_TRUE(v0.IsValid());
    EXPECT_EQ(pool.GetOrCreateMipView(h, 3), v0) << "same mip must not be recreated";

    const TextureHandle h1 = pool.GetOrCreateTexture("HiZ", MipChainTex(64, 64, 7), 1);
    ASSERT_EQ(h1, h);
    EXPECT_EQ(pool.GetOrCreateMipView(h1, 3), v0) << "an unchanged physical keeps its views";
    EXPECT_NE(pool.GetOrCreateMipView(h1, 4), v0) << "each mip gets its own view";
}

// The two-HZB-view shape, at the layer that owns the lifetime: two pooled
// textures alternating (the Scene View's and the Game View's pyramids are
// separate pool entries, and one node builds both in one frame). Interleaved
// requests must be independent — a per-node cache keyed on "the current
// texture id" destroyed the other view's views on every alternation, while
// that frame's descriptor sets still referenced them.
TEST(RGResourcePool, MipViewsOfTwoPooledTexturesAreIndependentUnderAlternation)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    const TextureHandle a = pool.GetOrCreateTexture("HiZ.ViewA", MipChainTex(64, 64, 7), 0);
    const TextureHandle b = pool.GetOrCreateTexture("HiZ.ViewB", MipChainTex(64, 64, 7), 0);
    ASSERT_NE(a, b);

    std::vector<TextureViewHandle> viewsA;
    std::vector<TextureViewHandle> viewsB;
    for (uint32_t mip = 0; mip < 7; ++mip)
    {
        viewsA.push_back(pool.GetOrCreateMipView(a, mip));
        viewsB.push_back(pool.GetOrCreateMipView(b, mip));
        ASSERT_TRUE(viewsA.back().IsValid());
        ASSERT_TRUE(viewsB.back().IsValid());
        EXPECT_NE(viewsA.back(), viewsB.back());
    }
    // Second frame, same alternation order: every handle is the one from frame 0.
    for (uint32_t mip = 0; mip < 7; ++mip)
    {
        EXPECT_EQ(pool.GetOrCreateMipView(a, mip), viewsA[mip]);
        EXPECT_EQ(pool.GetOrCreateMipView(b, mip), viewsB[mip]);
    }
}

TEST(RGResourcePool, MipViewsAreRebuiltAfterAResizeRealloc)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    const TextureHandle h0 = pool.GetOrCreateTexture("HiZ", MipChainTex(64, 64, 7), 0);
    const TextureViewHandle v0 = pool.GetOrCreateMipView(h0, 2);
    ASSERT_TRUE(v0.IsValid());

    const TextureHandle h1 = pool.GetOrCreateTexture("HiZ", MipChainTex(128, 128, 8), 1);
    ASSERT_NE(h1, h0);
    // The realloc'd image's views ride the deferred record: still alive while
    // in-flight frames may reference them, gone with the image afterwards.
    EXPECT_EQ(pool.DeferredCount(), 1u);
    const TextureViewHandle v1 = pool.GetOrCreateMipView(h1, 2);
    EXPECT_TRUE(v1.IsValid());
    EXPECT_NE(v1, v0) << "a fresh physical must not reuse the old image's views";
    EXPECT_FALSE(pool.GetOrCreateMipView(h0, 2).IsValid())
        << "the pool no longer owns the old handle and must not vend views for it";

    pool.TickPoolElements(/*frame=*/3, /*maxIdle=*/100, /*framesInFlight=*/2);
    EXPECT_EQ(pool.DeferredCount(), 0u);
    EXPECT_EQ(pool.GetOrCreateMipView(h1, 2), v1) << "the live entry is untouched by the retire";
}

TEST(RGResourcePool, MipViewsGoAwayWithAnAgedOutTexture)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    const TextureHandle h = pool.GetOrCreateTexture("GameView.HiZ", MipChainTex(64, 64, 7), 0);
    ASSERT_TRUE(pool.GetOrCreateMipView(h, 1).IsValid());
    for (uint64_t f = 1; f <= 9; ++f)
        pool.TickPoolElements(f, /*maxIdle=*/5, /*framesInFlight=*/2);
    ASSERT_EQ(pool.Size(), 0u);
    EXPECT_FALSE(pool.GetOrCreateMipView(h, 1).IsValid())
        << "views of an aged-out texture must not survive the image";
}

TEST(RGResourcePool, MipViewIsRefusedForAnUntrackedTextureOrAnOutOfRangeMip)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    const TextureHandle pooled = pool.GetOrCreateTexture("HiZ", MipChainTex(64, 64, 7), 0);
    EXPECT_FALSE(pool.GetOrCreateMipView(pooled, 7).IsValid()) << "mip past the chain";
    EXPECT_FALSE(pool.GetOrCreateMipView(TextureHandle{}, 0).IsValid());

    const TextureHandle foreign = dev->CreateTexture(MipChainTex(64, 64, 7));
    EXPECT_FALSE(pool.GetOrCreateMipView(foreign, 0).IsValid())
        << "the pool cannot own views of a texture whose lifetime it does not track";
    dev->DestroyTexture(foreign);
}

// The dock-splitter shape: one view resizes while the other keeps rendering.
// Both pyramids are live in the same frame, so the resized entry's views must
// ride its own deferred record and the untouched entry's views must not move.
TEST(RGResourcePool, ResizingOnePooledTextureLeavesTheOtherEntrysMipViewsUntouched)
{
    RG_REQUIRE_DEVICE(dev);
    RGResourcePool pool(dev.get());
    const TextureHandle a0 = pool.GetOrCreateTexture("HiZ.ViewA", MipChainTex(64, 64, 7), 0);
    const TextureHandle b = pool.GetOrCreateTexture("HiZ.ViewB", MipChainTex(64, 64, 7), 0);
    ASSERT_NE(a0, b);

    std::vector<TextureViewHandle> viewsA0;
    std::vector<TextureViewHandle> viewsB;
    for (uint32_t mip = 0; mip < 7; ++mip)
    {
        viewsA0.push_back(pool.GetOrCreateMipView(a0, mip));
        viewsB.push_back(pool.GetOrCreateMipView(b, mip));
        ASSERT_TRUE(viewsA0.back().IsValid());
        ASSERT_TRUE(viewsB.back().IsValid());
    }

    // Only A resizes; B re-imports at its unchanged desc, as a live view does.
    // Handle inequality alone would not notice the outgoing views being freed
    // here, so count destroys at the device: the realloc must free nothing.
    const size_t destroysBeforeResize = dev->GetResourcePoolStats().deferredTextureViews;
    const TextureHandle a1 = pool.GetOrCreateTexture("HiZ.ViewA", MipChainTex(128, 128, 8), 1);
    ASSERT_NE(a1, a0);
    ASSERT_EQ(pool.GetOrCreateTexture("HiZ.ViewB", MipChainTex(64, 64, 7), 1), b);
    EXPECT_EQ(pool.DeferredCount(), 1u) << "only the resized entry defers";
    EXPECT_EQ(dev->GetResourcePoolStats().deferredTextureViews, destroysBeforeResize)
        << "the realloc destroyed the outgoing image's views instead of carrying them into its "
           "deferred record — frames still in flight name those views";

    for (uint32_t mip = 0; mip < 7; ++mip)
        EXPECT_EQ(pool.GetOrCreateMipView(b, mip), viewsB[mip])
            << "mip " << mip << " of the untouched entry was rebuilt by its neighbour's resize";

    EXPECT_FALSE(pool.GetOrCreateMipView(a0, 2).IsValid())
        << "the retired physical must not be vended a view";
    // The old chain is deferred, not destroyed, so no handle can have been
    // recycled yet: a match here means a stale view was handed out.
    for (uint32_t mip = 0; mip < 8; ++mip)
    {
        const TextureViewHandle v = pool.GetOrCreateMipView(a1, mip);
        ASSERT_TRUE(v.IsValid());
        EXPECT_EQ(std::find(viewsA0.begin(), viewsA0.end(), v), viewsA0.end())
            << "the fresh chain handed back a view belonging to the retired image";
    }

    // The retire window closes: the outgoing chain goes, and all of it — held
    // forever would be a leak, not safety.
    pool.TickPoolElements(/*frame=*/3, /*maxIdle=*/100, /*framesInFlight=*/2);
    EXPECT_EQ(pool.DeferredCount(), 0u);
    EXPECT_EQ(dev->GetResourcePoolStats().deferredTextureViews, destroysBeforeResize + 7u)
        << "the retire did not release the outgoing image's 7 mip views";
    for (uint32_t mip = 0; mip < 7; ++mip)
        EXPECT_EQ(pool.GetOrCreateMipView(b, mip), viewsB[mip])
            << "the neighbour's views were freed by the resized entry's retire";
}

#if defined(RENDERING_HAS_VULKAN)
namespace
{
class FailingCreateDevice final : public VulkanDevice
{
  public:
    bool FailCreateTexture = false;
    bool FailCreateBuffer = false;
    uint32_t CreateTextureCalls = 0;
    uint32_t CreateBufferCalls = 0;
    uint32_t InvalidTextureDestroys = 0;
    uint32_t InvalidBufferDestroys = 0;

    TextureHandle CreateTexture(const TextureDesc& desc) override
    {
        ++CreateTextureCalls;
        if (FailCreateTexture)
            return INVALID_TEXTURE_HANDLE;
        return VulkanDevice::CreateTexture(desc);
    }

    BufferHandle CreateBuffer(const BufferDesc& desc) override
    {
        ++CreateBufferCalls;
        if (FailCreateBuffer)
            return INVALID_BUFFER_HANDLE;
        return VulkanDevice::CreateBuffer(desc);
    }

    void DestroyTexture(TextureHandle handle) override
    {
        if (!handle.IsValid())
            ++InvalidTextureDestroys;
        VulkanDevice::DestroyTexture(handle);
    }

    void DestroyBuffer(BufferHandle handle) override
    {
        if (!handle.IsValid())
            ++InvalidBufferDestroys;
        VulkanDevice::DestroyBuffer(handle);
    }
};

std::unique_ptr<FailingCreateDevice> MakeFailingCreateDevice()
{
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.enableDynamicRendering = true;
    dd.enableSwapchain = false;
    auto dev = std::make_unique<FailingCreateDevice>();
    if (!dev->Initialize(dd))
        return nullptr;
    return dev;
}
} // namespace
#endif

TEST(RGResourcePool, FailedNewTextureIsNotCachedAndRetriesOnRecovery)
{
#if defined(RENDERING_HAS_VULKAN)
    auto dev = MakeFailingCreateDevice();
    if (!dev)
        GTEST_SKIP() << "no headless Vulkan device available";

    {
        RGResourcePool pool(dev.get());
        dev->FailCreateTexture = true;

        bool fresh = true;
        const TextureHandle failed = pool.GetOrCreateTexture("History", Tex(256, 256), 0, &fresh);
        EXPECT_FALSE(failed.IsValid());
        EXPECT_FALSE(fresh) << "a failed allocation created no fresh physical";
        EXPECT_EQ(pool.Size(), 0u) << "a failed texture must not enter the pool";
        EXPECT_EQ(pool.BytesInPool(), 0u) << "a failed texture must not account phantom bytes";
        EXPECT_EQ(pool.DeferredCount(), 0u);
        size_t entryCount = 0;
        pool.ForEachEntry([&](const RGResourcePool::EntryInfo&) { ++entryCount; });
        EXPECT_EQ(entryCount, 0u);

        dev->FailCreateTexture = false;
        const uint32_t createsBeforeRetry = dev->CreateTextureCalls;
        fresh = false;
        const TextureHandle recovered = pool.GetOrCreateTexture("History", Tex(256, 256), 1, &fresh);
        EXPECT_TRUE(recovered.IsValid()) << "same desc must retry after failure instead of serving a cached invalid handle";
        EXPECT_EQ(dev->CreateTextureCalls, createsBeforeRetry + 1u);
        EXPECT_TRUE(fresh);
        EXPECT_EQ(pool.Size(), 1u);
        EXPECT_GT(pool.BytesInPool(), 0u);

        dev->FailCreateTexture = true;
        fresh = true;
        EXPECT_FALSE(pool.GetOrCreateTexture("Unrecovered", Tex(64, 64), 2, &fresh).IsValid());
        EXPECT_FALSE(fresh);
        EXPECT_EQ(pool.Size(), 1u);
    }
    EXPECT_EQ(dev->InvalidTextureDestroys, 0u) << "pool teardown must not destroy invalid texture handles";
#else
    GTEST_SKIP() << "Vulkan backend not compiled";
#endif
}

TEST(RGResourcePool, FailedTextureResizeKeepsOldLiveEntryAndRetriesOnRecovery)
{
#if defined(RENDERING_HAS_VULKAN)
    auto dev = MakeFailingCreateDevice();
    if (!dev)
        GTEST_SKIP() << "no headless Vulkan device available";

    {
        RGResourcePool pool(dev.get());
        const TextureHandle h0 = pool.GetOrCreateTexture("HiZ", MipChainTex(64, 64, 4), 0);
        ASSERT_TRUE(h0.IsValid());
        pool.RequireTextureUsage("HiZ", TextureUsage::TransferSrc);
        const TextureHandle h1 = pool.GetOrCreateTexture("HiZ", MipChainTex(64, 64, 4), 1);
        ASSERT_TRUE(h1.IsValid());
        ASSERT_NE(h1, h0);
        pool.TickPoolElements(/*frame=*/3, /*maxIdle=*/100, /*framesInFlight=*/2);
        ASSERT_EQ(pool.DeferredCount(), 0u);

        pool.MarkTextureInitialized("HiZ");
        pool.SetState("HiZ", ResourceState::ShaderResource);
        const TextureViewHandle v1 = pool.GetOrCreateMipView(h1, 1);
        ASSERT_TRUE(v1.IsValid());
        const uint64_t bytesBefore = pool.BytesInPool();

        dev->FailCreateTexture = true;
        bool fresh = true;
        const TextureHandle failed = pool.GetOrCreateTexture("HiZ", MipChainTex(128, 128, 5), 4, &fresh);
        EXPECT_FALSE(failed.IsValid());
        EXPECT_FALSE(fresh);
        EXPECT_EQ(pool.Size(), 1u);
        EXPECT_EQ(pool.BytesInPool(), bytesBefore) << "failed resize must keep the old live entry's byte count";
        EXPECT_EQ(pool.DeferredCount(), 0u) << "failed resize must not retire the live physical";
        EXPECT_EQ(pool.GetState("HiZ"), ResourceState::ShaderResource) << "failed resize must keep the live entry's state";
        EXPECT_EQ(pool.GetOrCreateMipView(h1, 1), v1) << "failed resize must keep the live entry's mip views";

        uint64_t recordedLastUsed = 0;
        pool.ForEachEntry([&](const RGResourcePool::EntryInfo& e) { recordedLastUsed = e.LastUsedFrame; });
        EXPECT_EQ(recordedLastUsed, 1u) << "failed resize must not bump LastUsedFrame";

        fresh = true;
        EXPECT_EQ(pool.GetOrCreateTexture("HiZ", MipChainTex(64, 64, 4), 5, &fresh), h1)
            << "reverting to the old desc reuses the live physical";
        EXPECT_FALSE(fresh);

        dev->FailCreateTexture = false;
        fresh = false;
        const TextureHandle h2 = pool.GetOrCreateTexture("HiZ", MipChainTex(128, 128, 5), 6, &fresh);
        EXPECT_TRUE(h2.IsValid());
        EXPECT_NE(h2, h1);
        EXPECT_TRUE(fresh);
        EXPECT_EQ(pool.DeferredCount(), 1u) << "old physical retires once the replacement succeeds";
        EXPECT_GT(pool.BytesInPool(), bytesBefore);
        EXPECT_EQ(pool.GetState("HiZ"), ResourceState::Undefined);
        EXPECT_FALSE(pool.GetOrCreateMipView(h1, 1).IsValid());

        pool.RequireTextureUsage("HiZ", TextureUsage::TransferSrc);
        EXPECT_EQ(pool.GetOrCreateTexture("HiZ", MipChainTex(128, 128, 5), 7), h2)
            << "RequiredUsage must survive a failed resize";
        EXPECT_EQ(pool.DeferredCount(), 1u);
    }
    EXPECT_EQ(dev->InvalidTextureDestroys, 0u) << "pool teardown must not destroy invalid texture handles";
#else
    GTEST_SKIP() << "Vulkan backend not compiled";
#endif
}

TEST(RGResourcePool, FailedNewBufferIsNotCachedAndRetriesOnRecovery)
{
#if defined(RENDERING_HAS_VULKAN)
    auto dev = MakeFailingCreateDevice();
    if (!dev)
        GTEST_SKIP() << "no headless Vulkan device available";

    {
        RGResourcePool pool(dev.get());
        dev->FailCreateBuffer = true;

        bool zeroInit = true;
        const BufferHandle failed = pool.GetOrCreateBuffer("View0.Mean", Buf(64), 0, &zeroInit);
        EXPECT_FALSE(failed.IsValid());
        EXPECT_FALSE(zeroInit) << "a failed allocation created no fresh physical";
        EXPECT_EQ(pool.Size(), 0u) << "a failed buffer must not enter the pool";
        EXPECT_EQ(pool.BytesInPool(), 0u) << "a failed buffer must not account phantom bytes";
        EXPECT_EQ(pool.DeferredCount(), 0u);

        dev->FailCreateBuffer = false;
        const uint32_t createsBeforeRetry = dev->CreateBufferCalls;
        zeroInit = false;
        const BufferHandle recovered = pool.GetOrCreateBuffer("View0.Mean", Buf(64), 1, &zeroInit);
        EXPECT_TRUE(recovered.IsValid()) << "same desc must retry after failure instead of serving a cached invalid handle";
        EXPECT_EQ(dev->CreateBufferCalls, createsBeforeRetry + 1u);
        EXPECT_TRUE(zeroInit);
        EXPECT_EQ(pool.Size(), 1u);
        EXPECT_EQ(pool.BytesInPool(), 64u);

        dev->FailCreateBuffer = true;
        zeroInit = true;
        EXPECT_FALSE(pool.GetOrCreateBuffer("Unrecovered", Buf(32), 2, &zeroInit).IsValid());
        EXPECT_FALSE(zeroInit);
        EXPECT_EQ(pool.Size(), 1u);
    }
    EXPECT_EQ(dev->InvalidBufferDestroys, 0u) << "pool teardown must not destroy invalid buffer handles";
#else
    GTEST_SKIP() << "Vulkan backend not compiled";
#endif
}

TEST(RGResourcePool, FailedBufferResizeKeepsOldLiveEntryAndRetriesOnRecovery)
{
#if defined(RENDERING_HAS_VULKAN)
    auto dev = MakeFailingCreateDevice();
    if (!dev)
        GTEST_SKIP() << "no headless Vulkan device available";

    {
        RGResourcePool pool(dev.get());
        constexpr uint64_t kKey = 0x5EEDu;
        const BufferHandle b0 = pool.GetOrCreateBuffer("View0.Mean", Buf(16), 0);
        ASSERT_TRUE(b0.IsValid());
        pool.MarkBufferZeroFilled("View0.Mean");
        pool.SetState("View0.Mean", ResourceState::UnorderedAccess);
        pool.SetBufferContentKey("View0.Mean", kKey);

        dev->FailCreateBuffer = true;
        bool zeroInit = true;
        const BufferHandle failed = pool.GetOrCreateBuffer("View0.Mean", Buf(32), 1, &zeroInit);
        EXPECT_FALSE(failed.IsValid());
        EXPECT_FALSE(zeroInit);
        EXPECT_EQ(pool.Size(), 1u);
        EXPECT_EQ(pool.BytesInPool(), 16u) << "failed resize must keep the old live entry's byte count";
        EXPECT_EQ(pool.DeferredCount(), 0u) << "failed resize must not retire the live physical";
        EXPECT_EQ(pool.GetState("View0.Mean"), ResourceState::UnorderedAccess);
        EXPECT_EQ(pool.GetBufferContentKey("View0.Mean"), kKey) << "failed resize must keep the live entry's content key";

        uint64_t recordedLastUsed = 0;
        pool.ForEachEntry([&](const RGResourcePool::EntryInfo& e) { recordedLastUsed = e.LastUsedFrame; });
        EXPECT_EQ(recordedLastUsed, 0u) << "failed resize must not bump LastUsedFrame";

        zeroInit = true;
        EXPECT_EQ(pool.GetOrCreateBuffer("View0.Mean", Buf(16), 2, &zeroInit), b0)
            << "reverting to the old desc reuses the live physical";
        EXPECT_FALSE(zeroInit);
        EXPECT_EQ(pool.GetBufferContentKey("View0.Mean"), kKey);

        dev->FailCreateBuffer = false;
        zeroInit = false;
        const BufferHandle b1 = pool.GetOrCreateBuffer("View0.Mean", Buf(32), 3, &zeroInit);
        EXPECT_TRUE(b1.IsValid());
        EXPECT_NE(b1, b0);
        EXPECT_TRUE(zeroInit);
        EXPECT_EQ(pool.DeferredCount(), 1u) << "old physical retires once the replacement succeeds";
        EXPECT_EQ(pool.BytesInPool(), 32u);
        EXPECT_EQ(pool.GetState("View0.Mean"), ResourceState::Undefined);
        EXPECT_EQ(pool.GetBufferContentKey("View0.Mean"), 0u);
    }
    EXPECT_EQ(dev->InvalidBufferDestroys, 0u) << "pool teardown must not destroy invalid buffer handles";
#else
    GTEST_SKIP() << "Vulkan backend not compiled";
#endif
}

#if defined(RENDERING_HAS_VULKAN)
namespace
{
TextureDesc StorageTex(uint32_t size)
{
    TextureDesc desc = Tex(size, size);
    desc.usage |= static_cast<uint32_t>(TextureUsage::UnorderedAccess);
    return desc;
}

void DeclareStorageWrite(RGFrame& frame, RGTexture target)
{
    frame.AddComputePass(
        "WriteTexture", 0,
        [target](RGPassBuilder& p)
        {
            p.Write(target);
            p.PreventCulling();
        },
        [](RGContext&) {});
}

void DeclareKeyedWrite(RGFrame& frame, RGBuffer target, uint64_t key)
{
    frame.AddComputePass(
        "WriteBuffer", 0,
        [target](RGPassBuilder& p)
        {
            p.Write(target);
            p.CommitsContentKey(target);
            p.PreventCulling();
        },
        [target, key](RGContext& ctx) { ctx.CommitContentKey(target, key); });
}
} // namespace
#endif

// A frame whose resize failed never touches the old physical, so what the pool holds of it stays: the layout, the
// arm of a texture that no frame filled yet, the arm of a buffer that no frame zero-filled, and the key of a buffer's
// content.
TEST(RGResourcePool, AFrameThatRunsAfterAFailedResizeLeavesTheOldEntryAsItWas)
{
#if defined(RENDERING_HAS_VULKAN)
    auto dev = MakeFailingCreateDevice();
    if (!dev)
        GTEST_SKIP() << "no headless Vulkan device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
    constexpr uint64_t kOldKey = 0x01Du;
    constexpr uint64_t kNewKey = 0x2E2u;

    frame.BeginFrame(0);
    const RGTexture history = frame.ImportPersistentTexture("History", StorageTex(64));
    const RGBuffer mean = frame.ImportPersistentBuffer("Mean", Buf(16));
    const TextureHandle oldTexture = frame.PhysicalTexture(history);
    ASSERT_TRUE(oldTexture.IsValid());
    DeclareStorageWrite(frame, history);
    frame.AddComputePass(
        "ReadTexture", 0,
        [history](RGPassBuilder& p)
        {
            p.Read(history);
            p.PreventCulling();
        },
        [](RGContext&) {});
    DeclareKeyedWrite(frame, mean, kOldKey);
    frame.Execute();
    ASSERT_EQ(pools.Persistent.GetState("History"), ResourceState::ShaderResource);
    ASSERT_EQ(pools.Persistent.GetBufferContentKey("Mean"), kOldKey);

    frame.BeginFrame(1);
    dev->FailCreateTexture = true;
    dev->FailCreateBuffer = true;
    const RGTexture failedHistory = frame.ImportPersistentTexture("History", StorageTex(128));
    const RGBuffer failedMean = frame.ImportPersistentBuffer("Mean", Buf(32));
    dev->FailCreateTexture = false;
    dev->FailCreateBuffer = false;
    ASSERT_FALSE(frame.PhysicalTexture(failedHistory).IsValid());
    EXPECT_EQ(frame.PersistentBufferContentKey(failedMean), 0u) << "the frame has no buffer that holds the old content";
    DeclareStorageWrite(frame, failedHistory);
    frame.MarkPersistentTextureInitialized(failedHistory);
    frame.AddBufferZeroInit(failedMean, "ZeroInit");
    DeclareKeyedWrite(frame, failedMean, kNewKey);
    frame.Execute();

    EXPECT_EQ(pools.Persistent.GetState("History"), ResourceState::ShaderResource)
        << "the next barrier of the old texture would start from a layout that it does not have";
    EXPECT_EQ(pools.Persistent.GetBufferContentKey("Mean"), kOldKey)
        << "the old buffer does not hold what the failed frame computed";

    frame.BeginFrame(2);
    bool fresh = false;
    const RGTexture again = frame.ImportPersistentTexture("History", StorageTex(64), &fresh);
    EXPECT_EQ(frame.PhysicalTexture(again), oldTexture);
    EXPECT_TRUE(fresh) << "no frame that ran filled the old texture";
    bool needsZeroInit = false;
    (void)frame.ImportPersistentBuffer("Mean", Buf(16), &needsZeroInit);
    EXPECT_TRUE(needsZeroInit) << "no frame that ran zero-filled the old buffer";
#else
    GTEST_SKIP() << "Vulkan backend not compiled";
#endif
}

// The pool holds no entry for a new texture whose creation failed, so a frame that uses it has nothing to write back,
// and the log gets no line in each frame about a name that the pool does not know.
TEST(RGResourcePool, AFrameThatRunsAfterAFailedNewImportWritesNothingBack)
{
#if defined(RENDERING_HAS_VULKAN)
    auto dev = MakeFailingCreateDevice();
    if (!dev)
        GTEST_SKIP() << "no headless Vulkan device available";
    FramePools pools(dev.get());
    RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

    GameEngine::TestLog::ScopedUninitializedLoggerRestore loggerRestore;
    std::vector<std::string> log;
    bool ran = false;
    {
        GameEngine::TestLog::ScopedLogCapture capture(&log, Logger::LogLevel::Warning);
        frame.BeginFrame(0);
        dev->FailCreateTexture = true;
        const RGTexture history = frame.ImportPersistentTexture("History", StorageTex(64));
        dev->FailCreateTexture = false;
        frame.RequireTransferUsage(history, TextureUsage::TransferSrc);
        frame.AddComputePass(
            "ReadTexture", 0,
            [history](RGPassBuilder& p)
            {
                p.Read(history);
                p.PreventCulling();
            },
            [&ran](RGContext&) { ran = true; });
        frame.Execute();
        Logger::Log::Flush();
    }
    EXPECT_TRUE(ran);
    EXPECT_EQ(pools.Persistent.Size(), 0u);
    for (const std::string& line : log)
        EXPECT_EQ(line.find("unknown resource"), std::string::npos) << line;
#else
    GTEST_SKIP() << "Vulkan backend not compiled";
#endif
}
