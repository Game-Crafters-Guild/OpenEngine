#include <gtest/gtest.h>

#include "Core/EngineLoggerBridge.h"
#include "Engine/Rendering/RenderServices.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/BindlessResourceManager.h"

#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"

#include "DescriptorUpdateRecordingDevice.h"
#include "EngineLogCapture.h"
#include "ScopedPipelineFrame.h"
#include "ScopedStdStreamCapture.h"
#include "TestDeviceHelper.h"

#include "Logger/LogLevel.h"
#include "Logger/Logger.h"

#include <atomic>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using GameEngine::Rendering::Tests::DescriptorUpdateRecordingDevice;

class RenderServicesBindlessTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_device = std::make_unique<DescriptorUpdateRecordingDevice>();
        if (!m_device->Initialize(FastVulkanDeviceDesc()))
        {
            m_device.reset();
            GTEST_SKIP() << "No Vulkan device available";
        }
        ASSERT_TRUE(m_rs.Initialize(m_device.get()));
    }

    void TearDown() override
    {
        m_rs.Shutdown();
        if (m_device)
            m_device->Shutdown();
    }

    // Create a minimal 1x1 RGBA8 texture for testing.
    TextureHandle CreateTestTexture(const char* name = "TestTex")
    {
        TextureDesc td{};
        td.width = 1;
        td.height = 1;
        td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
        td.debugName = name;
        return m_device->CreateTexture(td);
    }

    std::unique_ptr<DescriptorUpdateRecordingDevice> m_device;
    RenderServices m_rs;
};

// Runs frames in the hosts' order: the update phase (BeginWorldDrawFrame), the device's BeginFrame, then
// the render phase, which ends with the spine's frame graph, and the end of the device frame.
class HostOrderFrames
{
  public:
    HostOrderFrames(RenderServices& rs, IDevice& device)
        : m_Rs(rs), m_Device(device), m_Persistent(&device), m_Transient(&device),
          m_Ring(&device, 2, kRingBytes), m_Frame(&device, &m_Persistent, &m_Transient, &m_Ring),
          m_Registration(rs.Spine(), m_Frame)
    {
    }

    void Update() { m_Rs.BeginWorldDrawFrame(); }

    bool BeginFrame()
    {
        if (!m_Device.BeginFrame())
            return false;
        m_Frame.BeginFrame(m_FrameIndex++);
        return true;
    }

    void RenderAndEndFrame()
    {
        const RenderServices::FrameGraphBuildParamsRG params{};
        m_Rs.Spine().BuildFrameGraph(m_Frame, params);
        m_Frame.Execute();
        m_Device.FinalizeFrame();
    }

  private:
    static constexpr size_t kRingBytes = 262144;

    RenderServices& m_Rs;
    IDevice& m_Device;
    RenderGraph::RGResourcePool m_Persistent;
    RenderGraph::RGTransientPool m_Transient;
    RenderGraph::RGUploadRing m_Ring;
    RenderGraph::RGFrame m_Frame;
    Testing::ScopedPipelineFrame m_Registration;
    uint64_t m_FrameIndex = 0;
};

// --- GetSampler tests ---

TEST_F(RenderServicesBindlessTest, GetSampler_AllPresets_ReturnValid)
{
    EXPECT_TRUE(m_rs.Textures().GetSampler(SamplerPreset::LinearRepeat).IsValid());
    EXPECT_TRUE(m_rs.Textures().GetSampler(SamplerPreset::LinearClamp).IsValid());
    EXPECT_TRUE(m_rs.Textures().GetSampler(SamplerPreset::PointClamp).IsValid());
    EXPECT_TRUE(m_rs.Textures().GetSampler(SamplerPreset::PointRepeat).IsValid());
}

TEST_F(RenderServicesBindlessTest, GetSampler_DistinctPresetsReturnDifferentHandles)
{
    auto repeat = m_rs.Textures().GetSampler(SamplerPreset::LinearRepeat);
    auto clamp = m_rs.Textures().GetSampler(SamplerPreset::LinearClamp);
    auto point = m_rs.Textures().GetSampler(SamplerPreset::PointClamp);
    EXPECT_NE(repeat, clamp);
    EXPECT_NE(clamp, point);
}

TEST_F(RenderServicesBindlessTest, BindlessTextureLayoutMatchesDeviceCapacityAndPoolPath)
{
    const uint32_t capacity = std::max<uint32_t>(1u, m_device->GetCapabilities().maxBindlessTextures);
    const auto layout = TextureService::GetBindlessTextureSetLayout(capacity);

    // Split layout: a SAMPLED_IMAGE texture array (binding 0) + a shared sampler array (binding 1).
    ASSERT_EQ(layout.bindings.size(), 2u);
    ASSERT_NE(layout.debugName, nullptr);
    EXPECT_STREQ(layout.debugName, "BindlessTextureSetLayout");

    const auto& textureArray = layout.bindings[0];
    EXPECT_EQ(textureArray.binding, 0u);
    EXPECT_EQ(textureArray.type, DescriptorType::Texture);
    EXPECT_EQ(textureArray.count, capacity);
    // Compute included since 50f9fb9e7: terrain-grass compute passes sample the
    // bindless array (heightmap/splat lookups) directly from CS.
    EXPECT_EQ(textureArray.shaderStages, kShaderStageVertex | kShaderStageFragment | kShaderStageCompute);
    // Pool sets require update-after-bind. Vulkan strips it when using descriptor buffers.
    EXPECT_NE(textureArray.flags & kDescriptorBindingUpdateAfterBind, 0u);
    EXPECT_NE(textureArray.flags & kDescriptorBindingPartiallyBound, 0u);

    const auto& samplerArray = layout.bindings[1];
    EXPECT_EQ(samplerArray.binding, 1u);
    EXPECT_EQ(samplerArray.type, DescriptorType::Sampler);
    EXPECT_EQ(samplerArray.count, static_cast<uint32_t>(SamplerPreset::kCount));
    EXPECT_EQ(samplerArray.shaderStages, kShaderStageVertex | kShaderStageFragment | kShaderStageCompute);
}

TEST(BindlessResourceManagerCapacity, TextureIndicesStayInsideTheImageBinding)
{
    BindlessResourceManager manager(nullptr);
    constexpr uint32_t kImageCount = 4;
    ASSERT_TRUE(manager.Initialize(kImageCount, 8));

    BindlessTextureDesc texture{};
    for (uint32_t index = 1; index < kImageCount; ++index)
    {
        texture.textureHandle = TextureHandle{index, 1u};
        const auto handle = manager.CreateBindlessTexture(texture);
        ASSERT_NE(handle, kInvalidBindlessTexture);
        EXPECT_EQ(manager.GetTextureDescriptorIndex(handle), index);
    }

    texture.textureHandle = TextureHandle{kImageCount, 1u};
    EXPECT_EQ(manager.CreateBindlessTexture(texture), kInvalidBindlessTexture);
    EXPECT_EQ(manager.GetStats().totalBindlessTextures, kImageCount - 1);

    BindlessBufferDesc buffer{};
    buffer.bufferHandle = BufferHandle{1u, 1u};
    EXPECT_NE(manager.CreateBindlessBuffer(buffer), kInvalidBindlessBuffer);
}

// Drain earlier engine messages before installing a new sink or redirecting the console.
// The test executable can still have its own logger before the first engine capture.
static void FlushEngineLog()
{
    Logger::Log::RedirectToSharedState(GameEngine::GetEngineLoggerState());
    Logger::Log::Flush();
}

TEST(BindlessResourceManagerCapacity, TextureCapacityReportsOneErrorUntilSpaceReturns)
{
    BindlessResourceManager manager(nullptr);
    BindlessTextureDesc texture{};
    texture.textureHandle = TextureHandle{1u, 1u};

    std::vector<std::string> errors;
    FlushEngineLog();
    GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
    for (size_t attempt = 1; attempt <= 2; ++attempt)
    {
        ASSERT_TRUE(manager.Initialize(2, 8));
        ASSERT_NE(manager.CreateBindlessTexture(texture), kInvalidBindlessTexture);
        EXPECT_EQ(manager.CreateBindlessTexture(texture), kInvalidBindlessTexture);
        EXPECT_EQ(manager.CreateBindlessTexture(texture), kInvalidBindlessTexture);
        Logger::Log::Flush();
        EXPECT_EQ(attempt, GameEngine::TestLog::CountLinesContaining(errors, "no descriptor slot free"));
        EXPECT_EQ(attempt, GameEngine::TestLog::CountLinesContaining(errors, "2 slots"));
        manager.Shutdown();
    }
}

TEST_F(RenderServicesBindlessTest, ANewTextureShortageReportsAfterSlotRetirement)
{
    BindlessResourceManager manager(m_device.get());
    ASSERT_TRUE(manager.Initialize(2, 8));
    BindlessTextureDesc texture{};
    texture.textureHandle = TextureHandle{1u, 1u};
    const auto first = manager.CreateBindlessTexture(texture);
    ASSERT_NE(first, kInvalidBindlessTexture);

    std::vector<std::string> errors;
    FlushEngineLog();
    GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
    EXPECT_EQ(manager.CreateBindlessTexture(texture), kInvalidBindlessTexture);
    Logger::Log::Flush();
    EXPECT_EQ(1u, GameEngine::TestLog::CountLinesContaining(errors, "no descriptor slot free"));

    manager.DestroyBindlessTexture(first);
    const uint32_t frames = m_device->GetFramesInFlight() + 1;
    // Allocation observes each frame boundary. The slot stays parked for framesInFlight + 1 of them.
    for (uint32_t frame = 0; frame < frames; ++frame)
    {
        ASSERT_TRUE(m_device->BeginFrame());
        m_device->FinalizeFrame();
        if (frame + 1 < frames)
            EXPECT_EQ(manager.CreateBindlessTexture(texture), kInvalidBindlessTexture);
    }
    Logger::Log::Flush();
    EXPECT_EQ(1u, GameEngine::TestLog::CountLinesContaining(errors, "no descriptor slot free"));

    const auto reused = manager.CreateBindlessTexture(texture);
    ASSERT_NE(reused, kInvalidBindlessTexture);
    EXPECT_EQ(manager.GetTextureDescriptorIndex(reused), 1u);
    EXPECT_EQ(manager.CreateBindlessTexture(texture), kInvalidBindlessTexture);
    Logger::Log::Flush();
    EXPECT_EQ(2u, GameEngine::TestLog::CountLinesContaining(errors, "no descriptor slot free"));
}

// Element 0 of the texture binding gets the vacant texture at once. A destroyed texture's element gets it
// when its park ends, before the heap issues the element again; no other element gets a write.
TEST_F(RenderServicesBindlessTest, TheVacantTextureFillsElementZeroAndEachElementWhoseParkEnds)
{
    constexpr uint32_t kImageCount = 4;
    DescriptorSetDesc setDesc{};
    setDesc.layout = TextureService::GetBindlessTextureSetLayout(kImageCount);
    setDesc.transient = false;
    setDesc.poolFlags = DescriptorPoolFlags::UpdateAfterBind;
    setDesc.debugName = "VacantTextureTest.Set";
    const DescriptorSetHandle set = m_device->CreateDescriptorSet(setDesc);
    ASSERT_TRUE(set.IsValid());
    const TextureHandle vacant = CreateTestTexture("VacantTextureTest.Vacant");
    const TextureHandle held = CreateTestTexture("VacantTextureTest.Held");

    BindlessResourceManager manager(m_device.get());
    ASSERT_TRUE(manager.Initialize(kImageCount, 8));
    manager.SetVacantTexture(set, 0, vacant);
    EXPECT_EQ(m_device->TextureWriteCount(set, 0, 0, vacant), 1u) << "element 0 of binding 0";

    BindlessTextureDesc texture{};
    texture.textureHandle = held;
    const auto handle = manager.CreateBindlessTexture(texture);
    ASSERT_NE(handle, kInvalidBindlessTexture);
    const uint32_t element = manager.GetTextureDescriptorIndex(handle);
    m_device->UpdateImageBinding(set, 0, held, element);

    // As the spine does: each retire runs after the device's BeginFrame. The destroy runs in that
    // phase too, and the loop runs past the end of the park.
    ASSERT_TRUE(m_device->BeginFrame());
    manager.DestroyBindlessTexture(handle);
    m_device->FinalizeFrame();
    const uint32_t lastFrame = m_device->GetFramesInFlight() + 1;
    for (uint32_t frame = 1; frame <= lastFrame; ++frame)
    {
        ASSERT_TRUE(m_device->BeginFrame());
        manager.RetireExpiredFrees();
        m_device->FinalizeFrame();
    }
    EXPECT_EQ(m_device->TextureWriteCount(set, 0, element, vacant), 1u) << "the element whose park ended";
    EXPECT_EQ(m_device->TextureWriteCount(set, 0, 0, vacant), 1u) << "element 0 is written once";
    for (uint32_t other = 1; other < kImageCount; ++other)
        if (other != element)
            EXPECT_EQ(m_device->TextureWriteCount(set, 0, other, vacant), 0u) << "element " << other;
    const auto reused = manager.CreateBindlessTexture(texture);
    ASSERT_NE(reused, kInvalidBindlessTexture);
    EXPECT_EQ(manager.GetTextureDescriptorIndex(reused), element) << "the heap issues the element after the write";

    manager.Shutdown();
    m_device->DestroyDescriptorSet(set);
    m_device->DestroyTexture(held);
    m_device->DestroyTexture(vacant);
}

// Frame N reads what its render phase binds, and BeginFrame of frame N + framesInFlight is the first
// wait for frame N. So an element that a texture leaves in the render phase of frame N keeps that
// texture through the update phase of frame N + framesInFlight, and gets white after that wait.
TEST_F(RenderServicesBindlessTest, AnElementLeftInTheRenderPhaseKeepsItsTextureUntilBeginFrameWaitsForItsFrame)
{
    if (!m_rs.Textures().IsBindlessEnabled())
        GTEST_SKIP() << "the device has no bindless texture array";
    const TextureHandle held = CreateTestTexture("HostOrder.Held");
    const uint32_t element = m_rs.Textures().GetBindlessIndex(held);
    ASSERT_NE(element, 0u);
    const DescriptorSetHandle set = m_rs.Textures().BindlessTextureSet();
    const TextureHandle white = m_rs.Textures().GetDefaultWhiteTexture();
    const uint32_t framesInFlight = m_device->GetFramesInFlight();
    {
        HostOrderFrames frames(m_rs, *m_device);
        for (uint32_t frame = 0; frame <= framesInFlight + 1; ++frame)
        {
            frames.Update();
            if (frame <= framesInFlight)
                EXPECT_EQ(m_device->TextureWriteCount(set, 0, element, white), 0u)
                    << "the update phase of frame " << frame << ": frame 0 can still read the element";
            ASSERT_TRUE(frames.BeginFrame());
            if (frame == 0)
                m_rs.Textures().InvalidateBindless(held);
            frames.RenderAndEndFrame();
        }
    }
    EXPECT_EQ(m_device->TextureWriteCount(set, 0, element, white), 1u) << "the element shows white when its park ends";
    m_device->DestroyTexture(held);
}

// A registration also ends the parks whose frames are over, and extraction registers textures in the
// update phase. There, in frame N + framesInFlight, BeginFrame has waited for frame N - 1 only, so an
// element that a texture left in the render phase of frame N goes to no other texture yet.
TEST_F(RenderServicesBindlessTest, ARegistrationInTheUpdatePhaseTakesNoElementThatARunningFrameCanRead)
{
    if (!m_rs.Textures().IsBindlessEnabled())
        GTEST_SKIP() << "the device has no bindless texture array";
    const TextureHandle held = CreateTestTexture("UpdatePhase.Held");
    const TextureHandle next = CreateTestTexture("UpdatePhase.Next");
    const uint32_t element = m_rs.Textures().GetBindlessIndex(held);
    ASSERT_NE(element, 0u);
    const DescriptorSetHandle set = m_rs.Textures().BindlessTextureSet();
    const TextureHandle white = m_rs.Textures().GetDefaultWhiteTexture();
    const uint32_t framesInFlight = m_device->GetFramesInFlight();
    {
        HostOrderFrames frames(m_rs, *m_device);
        for (uint32_t frame = 0; frame <= framesInFlight; ++frame)
        {
            frames.Update();
            if (frame == framesInFlight)
            {
                const uint32_t nextElement = m_rs.Textures().GetBindlessIndex(next);
                EXPECT_NE(nextElement, 0u);
                EXPECT_NE(nextElement, element) << "frame 0 can still read the element";
                EXPECT_EQ(m_device->TextureWriteCount(set, 0, element, white), 0u)
                    << "frame 0 can still read the element";
            }
            ASSERT_TRUE(frames.BeginFrame());
            if (frame == 0)
                m_rs.Textures().InvalidateBindless(held);
            frames.RenderAndEndFrame();
        }
    }
    m_device->DestroyTexture(held);
    m_device->DestroyTexture(next);
}

TEST(BindlessResourceManagerCapacity, NoTextureFitsWhenOnlyTheReservedSlotRemains)
{
    for (const uint32_t imageCount : {0u, 1u})
    {
        BindlessResourceManager manager(nullptr);
        ASSERT_TRUE(manager.Initialize(imageCount, 8));
        BindlessTextureDesc texture{};
        texture.textureHandle = TextureHandle{1u, 1u};
        EXPECT_EQ(manager.CreateBindlessTexture(texture), kInvalidBindlessTexture);
    }
}

TEST(BindlessResourceManagerCapacity, CombinedCapacityMustIncludeZeroAndFitTheHeapIndex)
{
    BindlessResourceManager manager(nullptr);
    EXPECT_FALSE(manager.Initialize(UINT32_MAX, 3u));
    EXPECT_FALSE(manager.Initialize(0, 0));
}

// --- GetBindlessIndex tests ---

TEST_F(RenderServicesBindlessTest, GetBindlessIndex_InvalidTexture_ReturnsZero)
{
    EXPECT_EQ(m_rs.Textures().GetBindlessIndex(TextureHandle{}), 0u);
}

// --- Advanced overload (BindlessTextureDesc) ---

// A single-level view and a full-mip-chain view of the SAME slice are different
// resources: texelFetch(tex, coord, lod) with lod > 0 reads nothing through the
// former. mipCount therefore has to reach both the created view and the cache
// key — a key that omitted it would alias the two onto whichever registered
// first, and the loser would silently sample the wrong shape.
TEST_F(RenderServicesBindlessTest, GetBindlessIndex_MipCountSelectsADistinctView)
{
    TextureDesc td{};
    td.width = 8;
    td.height = 8;
    td.mipLevels = 4;
    td.arrayLayers = 2;
    td.format = static_cast<uint32_t>(TextureFormat::R32G32_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    td.debugName = "MippedArrayTex";
    auto tex = m_device->CreateTexture(td);
    ASSERT_TRUE(tex.IsValid());

    BindlessTextureDesc single{};
    single.textureHandle = tex;
    single.type = BindlessResourceType::Texture2D;
    single.arraySlice = 1;
    single.mipCount = 1;

    BindlessTextureDesc chain = single;
    chain.mipCount = 0; // every remaining level

    const uint32_t singleIdx = m_rs.Textures().GetBindlessIndex(single);
    const uint32_t chainIdx = m_rs.Textures().GetBindlessIndex(chain);
    EXPECT_NE(singleIdx, 0u);
    EXPECT_NE(chainIdx, 0u);
    EXPECT_NE(singleIdx, chainIdx) << "mipCount must be part of the bindless cache key";

    // Each request is still cached: re-asking returns the same slot rather than
    // burning a descriptor per frame.
    EXPECT_EQ(m_rs.Textures().GetBindlessIndex(single), singleIdx);
    EXPECT_EQ(m_rs.Textures().GetBindlessIndex(chain), chainIdx);

    m_device->DestroyTexture(tex);
}

// --- InvalidateBindlessTexture tests ---

TEST_F(RenderServicesBindlessTest, InvalidateBindlessTexture_DoesNotAffectOtherTextures)
{
    auto texA = CreateTestTexture("TexA");
    auto texB = CreateTestTexture("TexB");

    uint32_t idxA = m_rs.Textures().GetBindlessIndex(texA);
    uint32_t idxB = m_rs.Textures().GetBindlessIndex(texB);
    EXPECT_NE(idxA, 0u);
    EXPECT_NE(idxB, 0u);

    // Invalidating A should not affect B's cached index.
    m_rs.Textures().InvalidateBindless(texA);
    EXPECT_EQ(m_rs.Textures().GetBindlessIndex(texB), idxB);

    m_device->DestroyTexture(texA);
    m_device->DestroyTexture(texB);
}

// --- DiscardTextureDeferred (worker-safe retirement of caller-owned textures) ---

TEST_F(RenderServicesBindlessTest, DiscardTextureDeferred_EvictsCacheEntry)
{
    auto tex = CreateTestTexture("DiscardDeferred");
    const uint32_t idx = m_rs.Textures().GetBindlessIndex(tex);
    ASSERT_NE(idx, 0u);

    // The cache is keyed on the handle .id, which the device reissues: a stale
    // entry would serve a recycled id the WRONG descriptor. Discarding must
    // evict the entry, not merely park the texture for destruction.
    m_rs.Textures().DiscardTextureDeferred(tex);

    // Re-registering proves the entry was evicted: the discarded slot is only
    // released by the drain below, so a fresh registration cannot reuse it.
    const uint32_t reregistered = m_rs.Textures().GetBindlessIndex(tex);
    EXPECT_NE(reregistered, 0u);
    EXPECT_NE(reregistered, idx);

    // Drop the re-registration, then drain the parked slot + texture on the
    // render thread (this one). No DestroyTexture here: the drain owns it.
    m_rs.Textures().InvalidateBindless(tex);
    m_rs.Textures().FlushPendingUploads();
}

TEST_F(RenderServicesBindlessTest, DiscardTextureDeferred_DoesNotAffectOtherTextures)
{
    auto texA = CreateTestTexture("DiscardA");
    auto texB = CreateTestTexture("DiscardB");

    const uint32_t idxB = m_rs.Textures().GetBindlessIndex(texB);
    ASSERT_NE(m_rs.Textures().GetBindlessIndex(texA), 0u);
    ASSERT_NE(idxB, 0u);

    m_rs.Textures().DiscardTextureDeferred(texA);
    EXPECT_EQ(m_rs.Textures().GetBindlessIndex(texB), idxB);

    m_rs.Textures().FlushPendingUploads();
    m_device->DestroyTexture(texB);
}

// --- Concurrent registration ---
//
// GetBindlessIndex is reached from ECS extraction systems, and SystemManager can
// fork a run of two or more systems of one wave that are not exclusive onto
// JobSystem workers. Two workers can therefore register concurrently, and the
// losing registration must be retired on the render thread rather than from the
// worker that lost.

// Every racer on one key must observe the single winning index — the loser's
// slot is never handed out.
TEST_F(RenderServicesBindlessTest, GetBindlessIndex_ConcurrentSameKey_AllRacersAgree)
{
    auto tex = CreateTestTexture("RaceSameKey");
    ASSERT_TRUE(tex.IsValid());

    constexpr int kThreads = 8;
    std::vector<uint32_t> results(kThreads, 0u);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i)
    {
        threads.emplace_back([&, i] {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            results[i] = m_rs.Textures().GetBindlessIndex(tex);
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto& t : threads)
        t.join();

    EXPECT_NE(results[0], 0u);
    for (int i = 1; i < kThreads; ++i)
        EXPECT_EQ(results[i], results[0]) << "racer " << i << " saw a different slot";

    // Retiring the losers is render-thread work; it must not disturb the winner.
    m_rs.Textures().FlushPendingUploads();
    EXPECT_EQ(m_rs.Textures().GetBindlessIndex(tex), results[0]);

    m_device->DestroyTexture(tex);
}

// Distinct keys registered concurrently must each get their own slot: the race
// handling must not collapse unrelated registrations onto one index.
TEST_F(RenderServicesBindlessTest, GetBindlessIndex_ConcurrentDistinctKeys_AllUnique)
{
    constexpr int kThreads = 8;
    std::vector<TextureHandle> textures(kThreads);
    for (int i = 0; i < kThreads; ++i)
    {
        textures[i] = CreateTestTexture("RaceDistinct");
        ASSERT_TRUE(textures[i].IsValid());
    }

    std::vector<uint32_t> results(kThreads, 0u);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i)
    {
        threads.emplace_back([&, i] {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            results[i] = m_rs.Textures().GetBindlessIndex(textures[i]);
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto& t : threads)
        t.join();

    std::set<uint32_t> unique;
    for (int i = 0; i < kThreads; ++i)
    {
        EXPECT_NE(results[i], 0u) << "racer " << i << " failed to register";
        unique.insert(results[i]);
    }
    EXPECT_EQ(unique.size(), static_cast<size_t>(kThreads));

    m_rs.Textures().FlushPendingUploads();
    for (int i = 0; i < kThreads; ++i)
        m_device->DestroyTexture(textures[i]);
}

// A registration that needs a subresource view (non-zero array slice / mip, or a
// non-Color aspect) calls IDevice::CreateTextureView from whichever thread got
// there — so the device's view-tracking containers, not just the cache, are
// contended. The oracle is the device's own consistency invariant: the per-view
// metadata maps must stay exactly three entries per live view.
TEST_F(RenderServicesBindlessTest, GetBindlessIndex_ConcurrentSubresourceViews_TrackedConsistently)
{
    constexpr int kThreads = 8;
    constexpr int kPerThread = 12;

    // 2-layer textures so arraySlice 1 forces the subresource-view path.
    std::vector<TextureHandle> textures(kThreads);
    for (int i = 0; i < kThreads; ++i)
    {
        TextureDesc td{};
        td.width = 4;
        td.height = 4;
        td.arrayLayers = kPerThread;
        td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
        td.debugName = "ConcurrentSubresourceTex";
        textures[i] = m_device->CreateTexture(td);
        ASSERT_TRUE(textures[i].IsValid());
    }

    const size_t viewsBefore = m_device->GetResourcePoolStats().liveTextureViews;

    std::vector<uint32_t> results(static_cast<size_t>(kThreads) * kPerThread, 0u);
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&, t] {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            for (int i = 0; i < kPerThread; ++i)
            {
                BindlessTextureDesc desc{};
                desc.textureHandle = textures[t];
                desc.type = BindlessResourceType::Texture2D;
                desc.arraySlice = static_cast<uint32_t>(i);
                results[static_cast<size_t>(t) * kPerThread + i] =
                    m_rs.Textures().GetBindlessIndex(desc);
            }
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads)
        std::this_thread::yield();
    go.store(true, std::memory_order_release);
    for (auto& t : threads)
        t.join();

    std::set<uint32_t> unique;
    for (size_t i = 0; i < results.size(); ++i)
    {
        EXPECT_NE(results[i], 0u) << "registration " << i << " failed";
        unique.insert(results[i]);
    }
    EXPECT_EQ(unique.size(), results.size()) << "distinct subresources collapsed onto shared slots";

    // Every slice but slice 0 needed its own view; slice 0 takes the whole-texture
    // path unless the format forces a swizzle, so assert the invariant rather than
    // an exact count.
    const auto stats = m_device->GetResourcePoolStats();
    EXPECT_GT(stats.liveTextureViews, viewsBefore) << "no subresource view was created";
    EXPECT_EQ(stats.textureViewMetadataEntries, stats.liveTextureViews * 3)
        << "per-view metadata is out of step with the live-view list";

    // The cache must still resolve every key to the same slot after the race.
    for (int t = 0; t < kThreads; ++t)
    {
        for (int i = 0; i < kPerThread; ++i)
        {
            BindlessTextureDesc desc{};
            desc.textureHandle = textures[t];
            desc.type = BindlessResourceType::Texture2D;
            desc.arraySlice = static_cast<uint32_t>(i);
            EXPECT_EQ(m_rs.Textures().GetBindlessIndex(desc),
                      results[static_cast<size_t>(t) * kPerThread + i]);
        }
    }

    m_rs.Textures().FlushPendingUploads();
    for (auto t : textures)
        m_device->DestroyTexture(t);
}

// A manager is built per device and this suite builds a device per test, so the manager's
// lifecycle chatter is emitted once per test. It has to go through the logger: output
// written straight to stdout is a block of lines no log level can turn off. The
// provisioned capacity is clamped to the same device capability for every device in a
// process, so one manager reporting it at Info says everything the reader needs and the
// rest belong at Debug.
//
// The manager needs no device to construct, initialize or shut down, so both phases hold
// wherever this test runs in the binary and whatever else has already built one. Whether
// the one Info report is still unspent by then is not: that property has its own binary,
// in BindlessResourceManagerDiagnosticsTests.
TEST(BindlessResourceManagerLogging, ReportsCapacityThroughTheLoggerAndRepeatsAtDebug)
{
    constexpr int kManagers = 3;
    constexpr uint32_t kTextures = 64;
    constexpr uint32_t kBuffers = 64;
    constexpr const char* kCapacityLine = "BindlessResourceManager: ready with";

    auto buildManagers = [](int count) {
        for (int i = 0; i < count; ++i)
        {
            BindlessResourceManager manager(nullptr);
            EXPECT_TRUE(manager.Initialize(kTextures, kBuffers));
            manager.Shutdown();
        }
        Logger::Log::Flush();
    };

    // Every manager reports its capacity through the logger, and nothing reaches stdout.
    std::string consoleOutput;
    std::vector<std::string> debugLines;
    {
        FlushEngineLog();
        GameEngine::TestLog::ScopedStdStreamCapture streams;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&debugLines, Logger::LogLevel::Debug);
            // A capture that sees nothing is indistinguishable from a line that was never
            // emitted: prove the sink live before reading a zero out of it.
            Logger::Log::Debug("RenderServicesBindlessTests: capture sink live");
            buildManagers(kManagers);
        }
        consoleOutput = streams.Text();
    }

    EXPECT_EQ(std::string::npos, consoleOutput.find("Bindless"))
        << "the manager wrote to stdout or stderr, where no log level reaches it:\n"
        << consoleOutput;
    EXPECT_EQ(static_cast<size_t>(kManagers),
              GameEngine::TestLog::CountLinesContaining(debugLines, kCapacityLine));

    // The once-per-process capacity report is spent by now, either by the phase above or
    // by an earlier device in this binary, so these reach Debug only and an Info reader
    // sees none of them.
    std::vector<std::string> infoLines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&infoLines, Logger::LogLevel::Info);
        Logger::Log::Info("RenderServicesBindlessTests: capture sink live");
        buildManagers(kManagers);
    }

    EXPECT_EQ(0u, GameEngine::TestLog::CountLinesContaining(infoLines, kCapacityLine));
    EXPECT_EQ(1u, GameEngine::TestLog::CountLinesContaining(infoLines, "capture sink live"))
        << "the Info capture was not live, so the zero above proves nothing";
}
