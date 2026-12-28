// DescriptorSetCache alone, then its aging through a stub IDevice, then IDevice::GetOrCreateDescriptorSet on each
// backend in the build. Last, the test device of one interface while GE_GFX_API names another.

#include <gtest/gtest.h>

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"

#include "Memory/AllocationCountScope.h"
#include "ScopedEnvVar.h"
#include "TestGraphicsInterfaces.h"

#include "../Source/Core/DescriptorSetCache.h"

#include <array>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{

constexpr uint64_t kCachedSetBufferSize = 512;

DescriptorSetLayoutDesc StorageBufferLayout()
{
    DescriptorSetLayoutDesc layout;
    layout.bindings.push_back({.binding = 0, .type = DescriptorType::StorageBuffer, .shaderStages = kShaderStageCompute});
    return layout;
}

DescriptorWrite StorageBufferWrite(BufferHandle buffer, uint64_t range = kCachedSetBufferSize)
{
    return {.Binding = 0, .Type = DescriptorType::StorageBuffer, .Buffer = buffer, .Range = range};
}

} // namespace

TEST(DescriptorSetCache, ContentsThatShareAKeyKeepTheirOwnSets)
{
    DescriptorSetCache cache;
    const DescriptorSetLayoutDesc layout = StorageBufferLayout();
    const DescriptorWrite first[] = {StorageBufferWrite(BufferHandle(1))};
    const DescriptorWrite second[] = {StorageBufferWrite(BufferHandle(2))};
    const uint64_t sharedKey = DescriptorSetCache::HashContent(layout, first);
    const DescriptorSetHandle firstSet(11);
    const DescriptorSetHandle secondSet(12);

    ASSERT_EQ(cache.Insert(sharedKey, layout, first, firstSet), firstSet);
    EXPECT_FALSE(cache.Find(sharedKey, layout, second).IsValid()) << "a different content got the set of the key";
    EXPECT_EQ(cache.Insert(sharedKey, layout, second, secondSet), secondSet);
    EXPECT_EQ(cache.Find(sharedKey, layout, second), secondSet);
    EXPECT_FALSE(cache.Find(sharedKey, layout, first).IsValid()) << "the replaced content still has a set";
}

TEST(DescriptorSetCache, SetThatLosesItsKeyRetiresOnTheEvictionSchedule)
{
    DescriptorSetCache cache;
    const DescriptorSetLayoutDesc layout = StorageBufferLayout();
    const DescriptorWrite first[] = {StorageBufferWrite(BufferHandle(1))};
    const DescriptorWrite second[] = {StorageBufferWrite(BufferHandle(2))};
    const uint64_t sharedKey = DescriptorSetCache::HashContent(layout, first);
    const DescriptorSetHandle firstSet(11);
    const DescriptorSetHandle secondSet(12);
    cache.Insert(sharedKey, layout, first, firstSet);
    cache.Insert(sharedKey, layout, second, secondSet);

    // The second set is used in each frame, so only the replaced set expires.
    std::vector<DescriptorSetHandle> expired;
    for (uint64_t frame = 0; frame < DescriptorSetCache::kEvictedFramesAfterLastUse; ++frame)
    {
        cache.Age(expired);
        ASSERT_EQ(cache.Find(sharedKey, layout, second), secondSet);
    }
    EXPECT_TRUE(expired.empty()) << "the replaced set expired before the kept frames";
    cache.Age(expired);
    EXPECT_EQ(expired, std::vector<DescriptorSetHandle>{firstSet}) << "the replaced set did not expire";
}

namespace
{

// Minimal IDevice stub exercising IDevice's descriptor-set cache lifecycle without backend allocations.
class DescriptorSetCacheStubDevice final : public IDevice
{
  public:
    using OnDestroyFn = void (*)(DescriptorSetCacheStubDevice&, DescriptorSetHandle, void*);

    void AgeCache() { AgeCachedDescriptorSets(); }
    void EvictBuffer(BufferHandle buffer) { EvictCachedDescriptorSetsUsing(buffer); }
    uint32_t DestroyedCount() const { return m_DestroyedCount; }
    DescriptorSetHandle LastDestroyed() const { return m_LastDestroyed; }
    void SetOnDestroy(OnDestroyFn callback, void* userData)
    {
        m_OnDestroy = callback;
        m_OnDestroyUserData = userData;
    }

    bool Initialize(const DeviceDesc&) override { return true; }
    void Shutdown() override {}
    const RenderingDeviceCapabilities& GetCapabilities() const override { return m_Capabilities; }
    GraphicsAPI GetAPI() const override { return GraphicsAPI::Vulkan; }
    uint32_t GetPipelinePushConstantRangeCount(PipelineHandle) const override { return 0; }
    bool GetPipelinePushConstantRangeInfo(PipelineHandle, uint32_t, PushConstantRangeInfo&) const override
    {
        return false;
    }
    bool FindPipelinePushConstantRangeId(PipelineHandle, const char*, uint32_t&) const override { return false; }
    uint32_t GetGraphicsQueueFamilyIndex() const override { return 0; }
    uint32_t GetComputeQueueFamilyIndex() const override { return 0; }
    uint32_t GetTransferQueueFamilyIndex() const override { return 0; }
    bool GetPipelinePushConstantInfo(PipelineHandle, PipelinePushConstantInfo&) const override { return false; }
    BufferHandle CreateBuffer(const BufferDesc&) override { return {}; }
    TextureHandle CreateTexture(const TextureDesc&) override { return {}; }
    SamplerHandle CreateSampler(const SamplerDesc&) override { return {}; }
    PipelineHandle CreateConcreteGraphicsPipeline(const GraphicsPipelineDesc&, const PipelineFormatKey&) override
    {
        return {};
    }
    PipelineHandle CreateConcreteComputePipeline(const ComputePipelineDesc&) override { return {}; }
    void DestroyBuffer(BufferHandle) override {}
    void DestroyTexture(TextureHandle) override {}
    void DestroySampler(SamplerHandle) override {}
    void DestroyPipeline(PipelineHandle) override {}
    void* MapBuffer(BufferHandle) override { return nullptr; }
    void UnmapBuffer(BufferHandle) override {}
    void UpdateBuffer(BufferHandle, size_t, size_t, const void*) override {}
    std::unique_ptr<CommandList> CreateCommandList(QueueType) override { return nullptr; }
    void ExecuteCommandLists(const std::vector<CommandList*>&) override {}
    void WaitForIdle() override {}
    bool BeginFrame() override { return true; }
    void Present() override {}
    WindowTargetHandle CreateWindowTarget(void*, uint32_t, uint32_t) override { return {}; }
    bool DestroyWindowTarget(WindowTargetHandle) override { return false; }
    bool SetActiveWindowTarget(WindowTargetHandle) override { return false; }
    WindowTargetHandle GetActiveWindowTarget() const override { return {}; }
    bool RecreateWindowTargetSwapchain(WindowTargetHandle, uint32_t, uint32_t) override { return false; }
    bool GetWindowTargetSize(WindowTargetHandle, uint32_t&, uint32_t&) const override { return false; }
    bool AcquireNextImage(uint32_t&) override { return false; }
    bool PresentImage(uint32_t) override { return false; }
    uint32_t GetSwapchainImageCount() const override { return 0; }
    TextureHandle GetSwapchainImage(uint32_t) const override { return {}; }
    IQueryPool* GetQueryPool() override { return nullptr; }
    TextureHandle GetCurrentSwapchainImageHandle() override { return {}; }
    DescriptorSetHandle CreateDescriptorSet(const DescriptorSetDesc&) override
    {
        return DescriptorSetHandle(m_NextDescriptorSetId++);
    }
    void UpdateDescriptorSet(DescriptorSetHandle, const DescriptorSetUpdate&) override {}
    void DestroyDescriptorSet(DescriptorSetHandle descriptorSet) override
    {
        ++m_DestroyedCount;
        m_LastDestroyed = descriptorSet;
        if (m_OnDestroy)
            m_OnDestroy(*this, descriptorSet, m_OnDestroyUserData);
    }
    bool IsTextureFormatSupported(TextureFormat, uint32_t) const override { return false; }

  private:
    RenderingDeviceCapabilities m_Capabilities{};
    uint64_t m_NextDescriptorSetId = 1;
    uint32_t m_DestroyedCount = 0;
    DescriptorSetHandle m_LastDestroyed{};
    OnDestroyFn m_OnDestroy = nullptr;
    void* m_OnDestroyUserData = nullptr;
};

} // namespace

TEST(DescriptorSetCache, WarmDeviceAgeExpiresUnusedAndEvictedSetsWithoutAllocating)
{
    DescriptorSetCacheStubDevice device;
    const DescriptorSetLayoutDesc layout = StorageBufferLayout();

    // Warm the device cache's expiration scratch storage with one unused-set retirement.
    const DescriptorWrite warmWrites[] = {StorageBufferWrite(BufferHandle(1))};
    const DescriptorSetHandle warmSet = device.GetOrCreateDescriptorSet(layout, warmWrites);
    ASSERT_TRUE(warmSet.IsValid());
    for (uint64_t frame = 0; frame < DescriptorSetCache::kFramesKeptAfterLastUse; ++frame)
        device.AgeCache();
    ASSERT_EQ(device.DestroyedCount(), 0u);
    uint64_t warmAllocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope warmScope(GameEngine::Memory::CountWindow::ThisThread);
        device.AgeCache();
        warmAllocations = warmScope.Count();
    }
    ASSERT_EQ(device.DestroyedCount(), 1u);
    ASSERT_EQ(device.LastDestroyed(), warmSet);
    EXPECT_GT(warmAllocations, 0u) << "first expiry should grow the scratch vector from 0 to 1";

    // Next unused-set expiry must allocate nothing and release m_Mutex before DestroyDescriptorSet.
    const DescriptorWrite keepWrites[] = {StorageBufferWrite(BufferHandle(2))};
    const DescriptorSetHandle keepSet = device.GetOrCreateDescriptorSet(layout, keepWrites);
    const DescriptorWrite unusedWrites[] = {StorageBufferWrite(BufferHandle(3))};
    const DescriptorSetHandle unusedSet = device.GetOrCreateDescriptorSet(layout, unusedWrites);
    ASSERT_TRUE(keepSet.IsValid() && unusedSet.IsValid());

    struct ReentryState
    {
        const DescriptorSetLayoutDesc* Layout = nullptr;
        std::span<const DescriptorWrite> KeepWrites;
        DescriptorSetHandle ReturnedSet{};
        uint32_t HitCount = 0;
    };
    ReentryState reentry{&layout, keepWrites};
    device.SetOnDestroy(
        [](DescriptorSetCacheStubDevice& dev, DescriptorSetHandle, void* userData)
        {
            auto* state = static_cast<ReentryState*>(userData);
            state->ReturnedSet = dev.GetOrCreateDescriptorSet(*state->Layout, state->KeepWrites);
            ++state->HitCount;
        },
        &reentry);

    for (uint64_t frame = 0; frame < DescriptorSetCache::kFramesKeptAfterLastUse; ++frame)
    {
        device.AgeCache();
        ASSERT_EQ(device.GetOrCreateDescriptorSet(layout, keepWrites), keepSet);
    }
    ASSERT_EQ(device.DestroyedCount(), 1u);

    uint64_t unusedExpiryAllocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        device.AgeCache();
        unusedExpiryAllocations = scope.Count();
    }
    device.SetOnDestroy(nullptr, nullptr);

    EXPECT_EQ(device.DestroyedCount(), 2u);
    EXPECT_EQ(device.LastDestroyed(), unusedSet);
    EXPECT_EQ(reentry.HitCount, 1u);
    EXPECT_EQ(reentry.ReturnedSet, keepSet);
    EXPECT_EQ(unusedExpiryAllocations, 0u) << "warm unused-set expiry allocated in IDevice::AgeCachedDescriptorSets";

    // Evicted-set expiry must also reuse the warmed scratch storage without allocating.
    const BufferHandle evictedBuffer(4);
    const DescriptorWrite evictedWrites[] = {StorageBufferWrite(evictedBuffer)};
    const DescriptorSetHandle evictedSet = device.GetOrCreateDescriptorSet(layout, evictedWrites);
    ASSERT_TRUE(evictedSet.IsValid());
    device.EvictBuffer(evictedBuffer);

    for (uint64_t frame = 0; frame < DescriptorSetCache::kEvictedFramesAfterLastUse; ++frame)
    {
        device.AgeCache();
        ASSERT_EQ(device.GetOrCreateDescriptorSet(layout, keepWrites), keepSet);
    }
    ASSERT_EQ(device.DestroyedCount(), 2u);

    uint64_t evictedExpiryAllocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        device.AgeCache();
        evictedExpiryAllocations = scope.Count();
    }

    EXPECT_EQ(device.DestroyedCount(), 3u);
    EXPECT_EQ(device.LastDestroyed(), evictedSet);
    EXPECT_EQ(evictedExpiryAllocations, 0u) << "warm evicted-set expiry allocated in IDevice::AgeCachedDescriptorSets";
}

namespace
{

// Sets from GetOrCreateDescriptorSet over one storage buffer. A call that allocates nothing on
// this thread returned a cached set: a build allocates for the backend set and the cache entry.
class DescriptorSetContentCacheTest : public ::testing::TestWithParam<GraphicsAPI>
{
  protected:
    void SetUp() override
    {
        DeviceDesc deviceDesc{};
        deviceDesc.preferredAPI = GetParam();
        deviceDesc.enableDynamicRendering = true;
        deviceDesc.enableSwapchain = false;
        std::string skipReason;
        m_Device = GameEngine::TestUtils::CreateTestDeviceOfInterface(deviceDesc, skipReason);
        if (!m_Device)
            GTEST_SKIP() << skipReason;
        m_Layout = StorageBufferLayout();
        for (BufferHandle& buffer : m_Buffers)
        {
            BufferDesc desc{};
            desc.size = kCachedSetBufferSize;
            desc.usage = static_cast<uint32_t>(BufferUsage::Storage);
            buffer = m_Device->CreateBuffer(desc);
            ASSERT_TRUE(buffer.IsValid());
        }
        ASSERT_TRUE(m_Device->BeginFrame());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->FinalizeFrame();
        m_Device->WaitForIdle();
        for (BufferHandle buffer : m_Buffers)
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        m_Device->Shutdown();
    }

    void RunFrames(uint64_t count)
    {
        for (uint64_t frame = 0; frame < count; ++frame)
        {
            m_Device->FinalizeFrame();
            ASSERT_TRUE(m_Device->BeginFrame());
        }
    }

    DescriptorSetHandle GetSet(BufferHandle buffer, uint64_t& allocations, uint64_t range = kCachedSetBufferSize,
                               uint64_t offset = 0)
    {
        DescriptorWrite writes[] = {StorageBufferWrite(buffer, range)};
        writes[0].Offset = offset;
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        const DescriptorSetHandle set = m_Device->GetOrCreateDescriptorSet(m_Layout, writes, "CachedSetTest");
        allocations = scope.Count();
        return set;
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetLayoutDesc m_Layout;
    std::array<BufferHandle, 2> m_Buffers{};
};

} // namespace

TEST_P(DescriptorSetContentCacheTest, UnchangedWritesReturnTheCachedSetAndAllocateNothing)
{
    uint64_t buildAllocations = 0;
    const DescriptorSetHandle built = GetSet(m_Buffers[0], buildAllocations);
    ASSERT_TRUE(built.IsValid());
    EXPECT_GT(buildAllocations, 0u);

    RunFrames(1);
    uint64_t hitAllocations = 0;
    EXPECT_EQ(GetSet(m_Buffers[0], hitAllocations), built);
    EXPECT_EQ(hitAllocations, 0u) << "the second call with the same writes built a new set";
}

// The same upload slot returns every five frames. A pass recorded every third frame shifts
// later uploads, so this slot only returns to its first offset on frame fifteen.
TEST_P(DescriptorSetContentCacheTest, APeriodicUploadReusesItsSetWhenTheBufferAndOffsetLineUpAgain)
{
    constexpr uint32_t kRingDepth = IDevice::FrameRingDepth(3);
    constexpr uint64_t kRange = kCachedSetBufferSize / 2;
    uint64_t allocations = 0;
    const DescriptorSetHandle first = GetSet(m_Buffers[0], allocations, kRange);
    ASSERT_TRUE(first.IsValid());
    RunFrames(kRingDepth);
    const DescriptorSetHandle shifted = GetSet(m_Buffers[0], allocations, kRange, kRange);
    ASSERT_TRUE(shifted.IsValid());
    EXPECT_NE(shifted, first);
    RunFrames(kRingDepth);
    EXPECT_EQ(GetSet(m_Buffers[0], allocations, kRange, kRange), shifted);
    RunFrames(kRingDepth);
    EXPECT_EQ(GetSet(m_Buffers[0], allocations, kRange), first);
    EXPECT_EQ(allocations, 0u);
}

TEST_P(DescriptorSetContentCacheTest, ChangedWriteBuildsANewSet)
{
    uint64_t allocations = 0;
    const DescriptorSetHandle first = GetSet(m_Buffers[0], allocations);
    const DescriptorSetHandle second = GetSet(m_Buffers[1], allocations);
    ASSERT_TRUE(first.IsValid() && second.IsValid());
    EXPECT_NE(second, first);
    EXPECT_GT(allocations, 0u);

    EXPECT_EQ(GetSet(m_Buffers[0], allocations), first);
    EXPECT_EQ(allocations, 0u);
}

TEST_P(DescriptorSetContentCacheTest, ChangedRangeBuildsANewSet)
{
    uint64_t allocations = 0;
    const DescriptorSetHandle whole = GetSet(m_Buffers[0], allocations);
    const DescriptorSetHandle half = GetSet(m_Buffers[0], allocations, kCachedSetBufferSize / 2);
    ASSERT_TRUE(whole.IsValid() && half.IsValid());
    EXPECT_NE(half, whole);
    EXPECT_GT(allocations, 0u);
}

// Two passes that read through different sampler presets get a set each, so neither samples with the other's filter.
TEST_P(DescriptorSetContentCacheTest, ChangedSamplerBuildsANewSet)
{
    DescriptorSetLayoutDesc layout;
    layout.bindings.push_back({.binding = 0, .type = DescriptorType::Sampler, .shaderStages = kShaderStageCompute});
    const SamplerHandle point = m_Device->CreateSampler(SamplerDesc::PointClamp());
    const SamplerHandle linear = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp());
    ASSERT_TRUE(point.IsValid() && linear.IsValid());
    ASSERT_NE(point, linear) << "control: the two presets are two samplers";
    const DescriptorWrite pointWrites[] = {{.Binding = 0, .Type = DescriptorType::Sampler, .Sampler = point}};
    const DescriptorWrite linearWrites[] = {{.Binding = 0, .Type = DescriptorType::Sampler, .Sampler = linear}};
    const DescriptorSetHandle pointSet = m_Device->GetOrCreateDescriptorSet(layout, pointWrites, "CachedSetTest");
    const DescriptorSetHandle linearSet = m_Device->GetOrCreateDescriptorSet(layout, linearWrites, "CachedSetTest");
    DescriptorSetHandle pointSetAgain{};
    uint64_t allocations = 0;
    {
        const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        pointSetAgain = m_Device->GetOrCreateDescriptorSet(layout, pointWrites, "CachedSetTest");
        allocations = scope.Count();
    }
    m_Device->DestroySampler(point);
    m_Device->DestroySampler(linear);

    ASSERT_TRUE(pointSet.IsValid() && linearSet.IsValid());
    EXPECT_NE(linearSet, pointSet) << "the second sampler got the set of the first";
    EXPECT_EQ(pointSetAgain, pointSet);
    EXPECT_EQ(allocations, 0u) << "the call with the first sampler again built a new set";
}

TEST_P(DescriptorSetContentCacheTest, DestroyedResourceEvictsItsSets)
{
    uint64_t allocations = 0;
    const DescriptorSetHandle cached = GetSet(m_Buffers[0], allocations);
    ASSERT_TRUE(cached.IsValid());
    const BufferHandle destroyed = m_Buffers[0];
    m_Device->DestroyBuffer(destroyed);
    m_Buffers[0] = {};

    // The evicted set lives until the age rule destroys it, so a new set has a new handle.
    EXPECT_NE(GetSet(destroyed, allocations), cached);
    EXPECT_GT(allocations, 0u);
}

TEST_P(DescriptorSetContentCacheTest, DestroyedSamplerEvictsItsSets)
{
    DescriptorSetLayoutDesc layout;
    layout.bindings.push_back({.binding = 0, .type = DescriptorType::Sampler, .shaderStages = kShaderStageCompute});
    const SamplerHandle sampler = m_Device->CreateSampler(SamplerDesc::PointClamp());
    ASSERT_TRUE(sampler.IsValid());
    const DescriptorWrite writes[] = {{.Binding = 0, .Type = DescriptorType::Sampler, .Sampler = sampler}};
    const DescriptorSetHandle cached = m_Device->GetOrCreateDescriptorSet(layout, writes, "CachedSetTest");
    ASSERT_TRUE(cached.IsValid());
    m_Device->DestroySampler(sampler);
    EXPECT_NE(m_Device->GetOrCreateDescriptorSet(layout, writes, "CachedSetTest"), cached);
}

TEST_P(DescriptorSetContentCacheTest, UnusedSetLivesForTheKeptFramesThenIsRebuilt)
{
    uint64_t allocations = 0;
    const DescriptorSetHandle built = GetSet(m_Buffers[0], allocations);
    ASSERT_TRUE(built.IsValid());

    RunFrames(DescriptorSetCache::kFramesKeptAfterLastUse);
    EXPECT_EQ(GetSet(m_Buffers[0], allocations), built);
    EXPECT_EQ(allocations, 0u) << "evicted after " << DescriptorSetCache::kFramesKeptAfterLastUse << " frames";

    RunFrames(DescriptorSetCache::kFramesKeptAfterLastUse + 1);
    GetSet(m_Buffers[0], allocations);
    EXPECT_GT(allocations, 0u) << "still cached after " << DescriptorSetCache::kFramesKeptAfterLastUse + 1
                               << " frames without use";
}

INSTANTIATE_TEST_SUITE_P(Backends, DescriptorSetContentCacheTest,
                         ::testing::ValuesIn(GameEngine::TestUtils::GraphicsInterfacesInThisBuild()),
                         GameEngine::TestUtils::GraphicsInterfaceInstanceName);

// GE_GFX_API names another interface of the build: a test device of this interface is none, with the reason, and
// never the override's device under the name of this interface. Each of the first two interfaces is asked for under
// the override of the other.
TEST(TestDeviceOfInterface, IsNoDeviceWhenGraphicsApiOverrideNamesAnotherInterface)
{
    const std::vector<GraphicsAPI> interfaces = GameEngine::TestUtils::GraphicsInterfacesInThisBuild();
    if (interfaces.size() < 2)
        GTEST_SKIP() << "the build has one graphics interface";
    for (std::size_t asked = 0; asked < 2; ++asked)
    {
        const GameEngine::Rendering::Tests::ScopedEnvVar overrideApi(
            "GE_GFX_API", GameEngine::TestUtils::GraphicsInterfaceName(interfaces[1 - asked]));
        DeviceDesc desc{};
        desc.preferredAPI = interfaces[asked];
        desc.enableSwapchain = false;
        std::string skipReason;
        const std::unique_ptr<IDevice> device = GameEngine::TestUtils::CreateTestDeviceOfInterface(desc, skipReason);
        if (device)
        {
            ADD_FAILURE() << "a " << GameEngine::TestUtils::GraphicsInterfaceName(device->GetAPI())
                          << " device for the " << GameEngine::TestUtils::GraphicsInterfaceName(interfaces[asked])
                          << " instance";
            device->Shutdown();
        }
        RecordProperty(std::string("skipReason") + GameEngine::TestUtils::GraphicsInterfaceName(interfaces[asked]),
                       skipReason);
        EXPECT_FALSE(skipReason.empty());
    }
}
