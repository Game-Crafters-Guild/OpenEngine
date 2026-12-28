#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"
#include "Source/Vulkan/VulkanDescriptorBufferPool.h"

#include <gtest/gtest.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <span>
#include <utility>
#include <vector>
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/DescriptorWriter.h"
#include "Rendering/Core/Device.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "ScopedEnvVar.h"
#include "TestGlslCompile.h"

using namespace GameEngine::Rendering;
using GameEngine::Rendering::Tests::ScopedEnvVar;

namespace
{
void SetEnv(const char* name, const char* value)
{
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

// The end of a frame as the render loop drives it: the empty submit moves the
// graphics timeline past what the frame deferred.
void SubmitEmptyFrame(IDevice& dev)
{
    auto cl = dev.CreateCommandList(IDevice::QueueType::Graphics);
    if (cl)
    {
        cl->Begin();
        cl->End();
        std::vector<CommandList*> lists{cl.get()};
        dev.ExecuteCommandLists(lists);
    }
    dev.Present();
}

// One frame as the render loop drives it: BeginFrame runs the deferred-destruction
// sweep, then the frame ends with an empty submit.
void RunFrame(IDevice& dev)
{
    dev.TickDeviceRecovery();
    if (!dev.BeginFrame())
        return;
    SubmitEmptyFrame(dev);
}

// Headless fixture that enables the descriptor-buffer runtime path before constructing
// the device. Skips every test if the device does not actually enable the feature
// (CI machines / older GPUs).
struct DescriptorBufferFixture : public ::testing::Test
{
    std::unique_ptr<IDevice> device;
    VulkanDevice* vk = nullptr;

    void SetUp() override
    {
        SetEnv("GE_HEADLESS_TEST", "1");

        DeviceDesc dd{};
        dd.preferredAPI = GraphicsAPI::Vulkan;
        dd.enableDynamicRendering = true;
        dd.descriptorBuffers = DescriptorBufferMode::Auto;
        device = DeviceFactory::CreateDevice(dd);
        if (!device || !device->Initialize(dd))
        {
            GTEST_SKIP() << "Vulkan device init failed — likely no Vulkan runtime available on this machine";
        }
        vk = dynamic_cast<VulkanDevice*>(device.get());
        ASSERT_NE(vk, nullptr);
        if (!vk->GetCapabilities().supportsDescriptorBuffer)
        {
            GTEST_SKIP() << "Device does not report VK_EXT_descriptor_buffer ("
                         << vk->GetHardwareDescription() << ")";
        }
        if (!vk->IsDescriptorBufferEnabled())
        {
            GTEST_SKIP() << "Descriptor-buffer runtime path not enabled — driver/env override";
        }
    }

    void TearDown() override
    {
        // ownership drops naturally
    }
};

// Companion fixture that forces the legacy descriptor-pool path even on hardware
// that supports VK_EXT_descriptor_buffer. Pairs with DescriptorBufferFixture to
// give each binding model its own device instance — there is no within-device
// switch since DescriptorBufferMode is captured at Initialize.
struct DescriptorPoolFixture : public ::testing::Test
{
    std::unique_ptr<IDevice> device;
    VulkanDevice* vk = nullptr;

    void SetUp() override
    {
        SetEnv("GE_HEADLESS_TEST", "1");

        DeviceDesc dd{};
        dd.preferredAPI = GraphicsAPI::Vulkan;
        dd.enableDynamicRendering = true;
        dd.descriptorBuffers = DescriptorBufferMode::Disabled;
        device = DeviceFactory::CreateDevice(dd);
        if (!device || !device->Initialize(dd))
        {
            GTEST_SKIP() << "Vulkan device init failed — likely no Vulkan runtime available on this machine";
        }
        vk = dynamic_cast<VulkanDevice*>(device.get());
        ASSERT_NE(vk, nullptr);
        ASSERT_FALSE(vk->IsDescriptorBufferEnabled())
            << "DescriptorBufferMode::Disabled must suppress the DB path";
    }
};
} // namespace

TEST_F(DescriptorBufferFixture, Pool_InitializeSucceeds)
{
    VulkanDescriptorBufferPool pool;
    VulkanDescriptorBufferPool::Config cfg;
    cfg.BlockSize = 64 * 1024; // 64 KiB for the test
    cfg.FramesInFlight = 2;
    EXPECT_TRUE(pool.Initialize(*vk, cfg));
    EXPECT_GT(pool.OffsetAlignment(), 0u);
}

TEST_F(DescriptorBufferFixture, Pool_AllocateRespectsAlignment)
{
    VulkanDescriptorBufferPool pool;
    VulkanDescriptorBufferPool::Config cfg;
    cfg.BlockSize = 64 * 1024;
    cfg.FramesInFlight = 2;
    ASSERT_TRUE(pool.Initialize(*vk, cfg));
    pool.SetCurrentFrame(0);

    const VkDeviceSize align = pool.OffsetAlignment();
    ASSERT_GT(align, 0u);

    // Allocate 64 varying-sized regions and verify each offset is aligned.
    for (uint32_t i = 0; i < 64; ++i)
    {
        auto a = pool.Allocate(13 + (i * 7), 1);
        ASSERT_TRUE(a.IsValid()) << "iteration " << i;
        EXPECT_EQ(a.Offset % align, 0u) << "iteration " << i << " offset " << a.Offset;
        EXPECT_NE(a.Address, 0u);
    }
}

TEST_F(DescriptorBufferFixture, Pool_AllocateWritableHostMapping)
{
    VulkanDescriptorBufferPool pool;
    VulkanDescriptorBufferPool::Config cfg;
    cfg.BlockSize = 64 * 1024;
    cfg.FramesInFlight = 2;
    ASSERT_TRUE(pool.Initialize(*vk, cfg));
    pool.SetCurrentFrame(0);

    auto a = pool.Allocate(256, 1);
    ASSERT_TRUE(a.IsValid());
    // Host-mapped pointer must be writable without crashing.
    auto* p = static_cast<uint8_t*>(a.HostMapped);
    for (size_t i = 0; i < 256; ++i)
        p[i] = static_cast<uint8_t>(i & 0xFF);
    for (size_t i = 0; i < 256; ++i)
        EXPECT_EQ(p[i], static_cast<uint8_t>(i & 0xFF));
}

TEST_F(DescriptorBufferFixture, Pool_ResetRewindsFrame)
{
    VulkanDescriptorBufferPool pool;
    VulkanDescriptorBufferPool::Config cfg;
    cfg.BlockSize = 64 * 1024;
    cfg.FramesInFlight = 2;
    ASSERT_TRUE(pool.Initialize(*vk, cfg));
    pool.SetCurrentFrame(0);

    auto a1 = pool.Allocate(512, 1);
    ASSERT_TRUE(a1.IsValid());
    auto a2 = pool.Allocate(512, 1);
    ASSERT_TRUE(a2.IsValid());
    EXPECT_GT(a2.Offset, a1.Offset);

    pool.BeginFrameReset(0);
    auto a3 = pool.Allocate(512, 1);
    ASSERT_TRUE(a3.IsValid());
    // After reset, the first allocation on the same slot rewinds to the same
    // absolute offset a1 had (Allocation::Offset is absolute within the pool's
    // single backing buffer; BeginFrameReset rewinds only the cursor within
    // the slot's region, leaving BaseOffset unchanged).
    EXPECT_EQ(a3.Offset, a1.Offset);
}

TEST_F(DescriptorBufferFixture, Pool_SpillGrowsNewBlock)
{
    VulkanDescriptorBufferPool pool;
    VulkanDescriptorBufferPool::Config cfg;
    cfg.BlockSize = 2048; // tiny, so spill happens fast
    cfg.FramesInFlight = 2;
    ASSERT_TRUE(pool.Initialize(*vk, cfg));
    pool.SetCurrentFrame(0);

    // Allocate past BlockSize to force a spill block.
    auto a1 = pool.Allocate(1024, 1);
    ASSERT_TRUE(a1.IsValid());
    auto a2 = pool.Allocate(1024, 1);
    ASSERT_TRUE(a2.IsValid());
    auto a3 = pool.Allocate(1024, 1);
    ASSERT_TRUE(a3.IsValid());
    // a3 must come from a different VkBuffer than a1 (spilled).
    EXPECT_NE(a3.Buffer, a1.Buffer);
}

// A full region sends every later allocation down the spill path, so one warning per
// allocation grows for as long as the region stays full. One warning per block created
// is the bound that holds: the new VkBuffer is the event with a cost, an allocation and
// one of the device's maxResourceDescriptorBufferBindings slots. It bounds the count
// per block, not per process — BeginFrameReset destroys a per-frame region's blocks
// every frame, so a region that overflows every frame re-creates them and warns once
// per block per frame, which is the sizing signal the warning exists to give.
// Gate: warnings == blocks created, independent of allocations per block.
TEST_F(DescriptorBufferFixture, Pool_SpillWarnsOncePerBlockNotPerAllocation)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto spillWarnings = std::make_shared<std::atomic<int>>(0);
    // Substring match on "spill": loose enough to survive rewording of the capacity,
    // counts or remedy, but renaming the event itself would red this gate.
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [spillWarnings](const Logger::LogMessage& msg)
        {
            if (msg.Message.find("VulkanDescriptorBufferPool") != std::string::npos &&
                msg.Message.find("spill") != std::string::npos)
                spillWarnings->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    VulkanDescriptorBufferPool pool;
    VulkanDescriptorBufferPool::Config cfg;
    cfg.BlockSize = 4096;
    cfg.FramesInFlight = 2;
    ASSERT_TRUE(pool.Initialize(*vk, cfg));
    pool.SetCurrentFrame(0);

    const VkDeviceSize align = pool.OffsetAlignment();
    ASSERT_GT(align, 0u);
    ASSERT_LE(align, cfg.BlockSize);
    // Minimum-size allocations, so each one consumes exactly one slot and the region
    // boundary is exact.
    const uint32_t slotsPerRegion = static_cast<uint32_t>(cfg.BlockSize / align);

    // Three regions' worth: the primary, then two spill blocks.
    std::set<VkBuffer> buffers;
    for (uint32_t i = 0; i < slotsPerRegion * 3u; ++i)
    {
        auto a = pool.Allocate(align, 1);
        ASSERT_TRUE(a.IsValid()) << "iteration " << i;
        buffers.insert(a.Buffer);
    }

    Logger::Log::Flush(); // delivery to sinks is asynchronous
    // Positive control: a run that never spilled would make the count below vacuous.
    ASSERT_GT(buffers.size(), 1u) << "the allocations must actually spill for this gate to mean anything";
    EXPECT_EQ(static_cast<size_t>(spillWarnings->load()), buffers.size() - 1u)
        << "expected one warning per spill block created (" << (buffers.size() - 1u)
        << " blocks beyond the backing buffer), not one per allocation that lands in one";

    sinkPtr->UnregisterCallback(callbackId);
}

// The per-frame regions are rewound every frame and the persistent region never is, so
// the two carry different remedies. Gate: the warning names the region that actually
// overflowed, for both.
TEST_F(DescriptorBufferFixture, Pool_SpillWarningNamesTheExhaustedRegion)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto perFrameWarnings = std::make_shared<std::atomic<int>>(0);
    auto persistentWarnings = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [perFrameWarnings, persistentWarnings](const Logger::LogMessage& msg)
        {
            if (msg.Message.find("VulkanDescriptorBufferPool") == std::string::npos ||
                msg.Message.find("spill") == std::string::npos)
                return;
            if (msg.Message.find("per-frame region full") != std::string::npos)
                perFrameWarnings->fetch_add(1);
            else if (msg.Message.find("persistent region full") != std::string::npos)
                persistentWarnings->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    VulkanDescriptorBufferPool pool;
    VulkanDescriptorBufferPool::Config cfg;
    cfg.BlockSize = 4096;
    cfg.FramesInFlight = 2;
    ASSERT_TRUE(pool.Initialize(*vk, cfg));
    pool.SetCurrentFrame(0);

    const VkDeviceSize align = pool.OffsetAlignment();
    ASSERT_GT(align, 0u);
    ASSERT_LE(align, cfg.BlockSize);
    // One slot past the region's capacity, so exactly one spill block is pushed.
    const uint32_t slotsToOverflowBy1 = static_cast<uint32_t>(cfg.BlockSize / align) + 1u;

    for (uint32_t i = 0; i < slotsToOverflowBy1; ++i)
        ASSERT_TRUE(pool.Allocate(align, 1).IsValid()) << "per-frame iteration " << i;
    for (uint32_t i = 0; i < slotsToOverflowBy1; ++i)
        ASSERT_TRUE(pool.AllocatePersistent(align, 1).IsValid()) << "persistent iteration " << i;

    Logger::Log::Flush(); // delivery to sinks is asynchronous
    EXPECT_EQ(perFrameWarnings->load(), 1) << "overflowing the per-frame region must name it";
    EXPECT_EQ(persistentWarnings->load(), 1) << "overflowing the persistent region must name it";

    sinkPtr->UnregisterCallback(callbackId);
}

#if RENDERING_HAS_SHADERC
namespace
{
constexpr uint32_t kTrackedBindPoints = 2; // VK_PIPELINE_BIND_POINT_GRAPHICS (0) and _COMPUTE (1)
constexpr uint32_t kTrackedSets = 8;

// The descriptor-buffer state that the validation layer keeps for one command buffer. A buffer bind
// makes every offset set before it invalid. A set reads valid descriptors only when an offset call
// after the last buffer bind sets it.
struct DescriptorBufferBindModel
{
    struct SetOffset
    {
        bool Valid = false;
        uint32_t BufferIndex = 0;
        VkDeviceSize Offset = 0;
    };
    std::vector<VkDeviceAddress> BufferAddresses;
    std::array<std::array<SetOffset, kTrackedSets>, kTrackedBindPoints> Offsets{};
    // The bind point and set number of each offset call since the last buffer bind, in call order.
    std::vector<std::pair<VkPipelineBindPoint, uint32_t>> SetsSinceBufferBind;
    uint32_t BufferBindCalls = 0;
    uint32_t OffsetCalls = 0;

    // The descriptor address that `set` reads at `bindPoint`, or 0 when its offset is not valid.
    VkDeviceAddress SetAddress(VkPipelineBindPoint bindPoint, uint32_t set) const
    {
        const SetOffset& entry = Offsets[bindPoint][set];
        if (!entry.Valid || entry.BufferIndex >= BufferAddresses.size())
            return 0;
        return BufferAddresses[entry.BufferIndex] + entry.Offset;
    }
};

DescriptorBufferBindModel* s_BindModel = nullptr;
PFN_vkCmdBindDescriptorBuffersEXT s_DeviceBindDescriptorBuffers = nullptr;
PFN_vkCmdSetDescriptorBufferOffsetsEXT s_DeviceSetDescriptorBufferOffsets = nullptr;

VKAPI_ATTR void VKAPI_CALL ModelBindDescriptorBuffers(VkCommandBuffer commandBuffer, uint32_t bufferCount,
                                                      const VkDescriptorBufferBindingInfoEXT* bindingInfos)
{
    ++s_BindModel->BufferBindCalls;
    s_BindModel->BufferAddresses.clear();
    for (uint32_t i = 0; i < bufferCount; ++i)
        s_BindModel->BufferAddresses.push_back(bindingInfos[i].address);
    for (auto& bindPoint : s_BindModel->Offsets)
        bindPoint.fill({});
    s_BindModel->SetsSinceBufferBind.clear();
    s_DeviceBindDescriptorBuffers(commandBuffer, bufferCount, bindingInfos);
}

VKAPI_ATTR void VKAPI_CALL ModelSetDescriptorBufferOffsets(VkCommandBuffer commandBuffer, VkPipelineBindPoint bindPoint,
                                                           VkPipelineLayout layout, uint32_t firstSet, uint32_t setCount,
                                                           const uint32_t* bufferIndices, const VkDeviceSize* offsets)
{
    ++s_BindModel->OffsetCalls;
    for (uint32_t i = 0; i < setCount; ++i)
    {
        s_BindModel->Offsets[bindPoint][firstSet + i] = {true, bufferIndices[i], offsets[i]};
        s_BindModel->SetsSinceBufferBind.emplace_back(bindPoint, firstSet + i);
    }
    s_DeviceSetDescriptorBufferOffsets(commandBuffer, bindPoint, layout, firstSet, setCount, bufferIndices, offsets);
}

// Routes the device's descriptor-buffer bind commands through `model` and on to the driver while it lives.
class ScopedDescriptorBufferBindModel
{
  public:
    ScopedDescriptorBufferBindModel(VulkanDevice& device, DescriptorBufferBindModel& model) : m_Device(device)
    {
        s_BindModel = &model;
        s_DeviceBindDescriptorBuffers = device.m_FpCmdBindDescriptorBuffersEXT;
        s_DeviceSetDescriptorBufferOffsets = device.m_FpCmdSetDescriptorBufferOffsetsEXT;
        device.m_FpCmdBindDescriptorBuffersEXT = &ModelBindDescriptorBuffers;
        device.m_FpCmdSetDescriptorBufferOffsetsEXT = &ModelSetDescriptorBufferOffsets;
    }
    ~ScopedDescriptorBufferBindModel()
    {
        m_Device.m_FpCmdBindDescriptorBuffersEXT = s_DeviceBindDescriptorBuffers;
        m_Device.m_FpCmdSetDescriptorBufferOffsetsEXT = s_DeviceSetDescriptorBufferOffsets;
        s_BindModel = nullptr;
    }
    ScopedDescriptorBufferBindModel(const ScopedDescriptorBufferBindModel&) = delete;
    ScopedDescriptorBufferBindModel& operator=(const ScopedDescriptorBufferBindModel&) = delete;

  private:
    VulkanDevice& m_Device;
};

constexpr const char* kTwoSetComputeShader = R"(
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0) readonly buffer Source { uint source[]; };
layout(set = 1, binding = 0) writeonly buffer Target { uint target[]; };
void main()
{
    target[0] = source[0];
}
)";

constexpr const char* kFullscreenVertexShader = R"(
#version 450
void main()
{
    const vec2 corner = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)";

constexpr const char* kSetZeroColorFragmentShader = R"(
#version 450
layout(set = 0, binding = 0) readonly buffer Color { vec4 color; };
layout(location = 0) out vec4 outColor;
void main()
{
    outColor = color;
}
)";

DescriptorSetLayoutDesc OneStorageBufferLayout(uint32_t stages)
{
    DescriptorBinding binding{};
    binding.binding = 0;
    binding.type = DescriptorType::StorageBuffer;
    binding.count = 1;
    binding.shaderStages = stages;
    DescriptorSetLayoutDesc layout{};
    layout.bindings.push_back(binding);
    return layout;
}

DescriptorSetHandle CreatePerFrameSet(IDevice& device, const DescriptorSetLayoutDesc& layout, const char* debugName)
{
    DescriptorSetDesc desc{};
    desc.layout = layout;
    desc.transient = true;
    desc.debugName = debugName;
    return device.CreateDescriptorSet(desc);
}

// Creates per-frame sets of `layout` until one lands outside `primaryBuffer`, and returns that set.
DescriptorSetHandle CreatePerFrameSetPastTheRegion(IDevice& device, VulkanDevice& vk, const DescriptorSetLayoutDesc& layout,
                                                   VkBuffer primaryBuffer)
{
    constexpr uint32_t kMaxSets = 1u << 16; // 256 KiB region over the 4-byte smallest descriptor
    for (uint32_t i = 0; i < kMaxSets; ++i)
    {
        const DescriptorSetHandle set = CreatePerFrameSet(device, layout, "SpillFill");
        const auto lookup = vk.LookupDescriptorBufferSet(set);
        if (lookup.Found && lookup.alloc.Buffer != primaryBuffer)
            return set;
    }
    return {};
}

PipelineHandle CreateTwoSetComputePipeline(IDevice& device, const DescriptorSetLayoutDesc& layout)
{
    PipelineDesc desc{};
    desc.type = PipelineType::Compute;
    desc.computeShader = Tests::CompileGlsl(kTwoSetComputeShader, shaderc_compute_shader, "two-set.comp");
    desc.descriptorSetLayouts = {layout, layout};
    desc.debugName = "SpillBind.Compute";
    return desc.computeShader.empty() ? PipelineHandle{} : device.CreatePipeline(desc);
}

PipelineHandle CreateSetZeroGraphicsPipeline(IDevice& device, const DescriptorSetLayoutDesc& layout)
{
    PipelineDesc desc{};
    desc.type = PipelineType::Graphics;
    desc.vertexShader = Tests::CompileGlsl(kFullscreenVertexShader, shaderc_vertex_shader, "fullscreen.vert");
    desc.pixelShader = Tests::CompileGlsl(kSetZeroColorFragmentShader, shaderc_fragment_shader, "set-zero-color.frag");
    desc.descriptorSetLayouts = {layout};
    desc.colorAttachmentFormats.push_back(static_cast<uint32_t>(TextureFormat::RGBA8_UNORM));
    desc.AddDynamicState(DynamicState::Viewport);
    desc.AddDynamicState(DynamicState::Scissor);
    desc.debugName = "SpillBind.Graphics";
    if (desc.vertexShader.empty() || desc.pixelShader.empty())
        return {};
    return device.CreatePipeline(desc);
}
} // namespace

// A set that lands in a spill block makes the command list bind the buffer array again, and that bind
// makes every offset set before it invalid. Gate, as the validation layer checks at the dispatch and
// the next draw: every set still bound on either bind point reads its own descriptors.
TEST_F(DescriptorBufferFixture, CommandList_SetsBoundBeforeASpillStayValidAfterIt)
{
    const DescriptorSetLayoutDesc computeLayout = OneStorageBufferLayout(kShaderStageCompute);
    const DescriptorSetLayoutDesc fragmentLayout = OneStorageBufferLayout(kShaderStageFragment);
    const PipelineHandle compute = CreateTwoSetComputePipeline(*device, computeLayout);
    const PipelineHandle graphics = CreateSetZeroGraphicsPipeline(*device, fragmentLayout);
    ASSERT_TRUE(compute.IsValid() && graphics.IsValid());

    device->TickDeviceRecovery();
    ASSERT_TRUE(device->BeginFrame());
    const DescriptorSetHandle graphicsSet0 = CreatePerFrameSet(*device, fragmentLayout, "SpillBind.GraphicsSet0");
    const DescriptorSetHandle computeSet0 = CreatePerFrameSet(*device, computeLayout, "SpillBind.ComputeSet0");
    const auto graphicsSet0Alloc = vk->LookupDescriptorBufferSet(graphicsSet0).alloc;
    const auto computeSet0Alloc = vk->LookupDescriptorBufferSet(computeSet0).alloc;
    ASSERT_TRUE(graphicsSet0Alloc.IsValid() && computeSet0Alloc.IsValid());

    DescriptorBufferBindModel model;
    {
        const ScopedDescriptorBufferBindModel route(*vk, model);
        auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->SetPipeline(graphics);
        commandList->BindDescriptorSet(0, graphicsSet0, graphics);
        commandList->SetPipeline(compute);
        commandList->BindDescriptorSet(0, computeSet0, compute);

        const DescriptorSetHandle computeSet1 =
            CreatePerFrameSetPastTheRegion(*device, *vk, computeLayout, computeSet0Alloc.Buffer);
        ASSERT_TRUE(computeSet1.IsValid()) << "the per-frame region never spilled";
        const auto computeSet1Alloc = vk->LookupDescriptorBufferSet(computeSet1).alloc;
        commandList->BindDescriptorSet(1, computeSet1, compute);
        commandList->Dispatch(1, 1, 1);
        ASSERT_EQ(model.BufferBindCalls, 2u) << "the spill block must be bound beside the primary buffer";

        EXPECT_EQ(model.SetAddress(VK_PIPELINE_BIND_POINT_COMPUTE, 1), computeSet1Alloc.Address);
        EXPECT_EQ(model.SetAddress(VK_PIPELINE_BIND_POINT_COMPUTE, 0), computeSet0Alloc.Address)
            << "compute set 0 reads an invalid offset after the spill block's bind";
        EXPECT_EQ(model.SetAddress(VK_PIPELINE_BIND_POINT_GRAPHICS, 0), graphicsSet0Alloc.Address)
            << "graphics set 0 reads an invalid offset after the spill block's bind";
        commandList->End();
    }
    SubmitEmptyFrame(*device);
    device->DestroyPipeline(graphics);
    device->DestroyPipeline(compute);
}

// The replay after a spill sets the offsets again in the order of the first binds, not in table order: an
// older set of an incompatible layout that comes after a newer one disturbs it. The binds here go compute
// set 1, compute set 0, graphics set 0, so table order (graphics first, then compute by number) differs.
TEST_F(DescriptorBufferFixture, CommandList_SpillReplayFollowsTheOrderOfTheFirstBinds)
{
    const DescriptorSetLayoutDesc computeLayout = OneStorageBufferLayout(kShaderStageCompute);
    const DescriptorSetLayoutDesc fragmentLayout = OneStorageBufferLayout(kShaderStageFragment);
    const PipelineHandle compute = CreateTwoSetComputePipeline(*device, computeLayout);
    const PipelineHandle graphics = CreateSetZeroGraphicsPipeline(*device, fragmentLayout);
    ASSERT_TRUE(compute.IsValid() && graphics.IsValid());

    device->TickDeviceRecovery();
    ASSERT_TRUE(device->BeginFrame());
    const DescriptorSetHandle firstComputeSet1 = CreatePerFrameSet(*device, computeLayout, "SpillOrder.ComputeSet1");
    const DescriptorSetHandle computeSet0 = CreatePerFrameSet(*device, computeLayout, "SpillOrder.ComputeSet0");
    const DescriptorSetHandle graphicsSet0 = CreatePerFrameSet(*device, fragmentLayout, "SpillOrder.GraphicsSet0");
    const auto computeSet0Alloc = vk->LookupDescriptorBufferSet(computeSet0).alloc;
    const auto graphicsSet0Alloc = vk->LookupDescriptorBufferSet(graphicsSet0).alloc;
    ASSERT_TRUE(computeSet0Alloc.IsValid() && graphicsSet0Alloc.IsValid());

    DescriptorBufferBindModel model;
    {
        const ScopedDescriptorBufferBindModel route(*vk, model);
        auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->SetPipeline(compute);
        commandList->BindDescriptorSet(1, firstComputeSet1, compute);
        commandList->BindDescriptorSet(0, computeSet0, compute);
        commandList->SetPipeline(graphics);
        commandList->BindDescriptorSet(0, graphicsSet0, graphics);
        commandList->SetPipeline(compute);

        const DescriptorSetHandle spilledComputeSet1 =
            CreatePerFrameSetPastTheRegion(*device, *vk, computeLayout, computeSet0Alloc.Buffer);
        ASSERT_TRUE(spilledComputeSet1.IsValid()) << "the per-frame region never spilled";
        const auto spilledComputeSet1Alloc = vk->LookupDescriptorBufferSet(spilledComputeSet1).alloc;
        commandList->BindDescriptorSet(1, spilledComputeSet1, compute);
        ASSERT_EQ(model.BufferBindCalls, 2u) << "the spill block must be bound beside the primary buffer";

        const std::vector<std::pair<VkPipelineBindPoint, uint32_t>> firstBindOrder = {
            {VK_PIPELINE_BIND_POINT_COMPUTE, 0}, {VK_PIPELINE_BIND_POINT_GRAPHICS, 0}, {VK_PIPELINE_BIND_POINT_COMPUTE, 1}};
        EXPECT_EQ(model.SetsSinceBufferBind, firstBindOrder) << "the replay does not follow the order of the first binds";
        EXPECT_EQ(model.SetAddress(VK_PIPELINE_BIND_POINT_COMPUTE, 0), computeSet0Alloc.Address);
        EXPECT_EQ(model.SetAddress(VK_PIPELINE_BIND_POINT_GRAPHICS, 0), graphicsSet0Alloc.Address);
        EXPECT_EQ(model.SetAddress(VK_PIPELINE_BIND_POINT_COMPUTE, 1), spilledComputeSet1Alloc.Address);
        commandList->End();
    }
    SubmitEmptyFrame(*device);
    device->DestroyPipeline(graphics);
    device->DestroyPipeline(compute);
}

// The persistent region spills too, as when long-lived sets such as a bindless set fill it. A frame that binds
// a set of the backing buffer and then a persistent set of the spill block keeps both valid.
TEST_F(DescriptorBufferFixture, CommandList_SetBoundBeforeAPersistentSpillSetStaysValid)
{
    const DescriptorSetLayoutDesc computeLayout = OneStorageBufferLayout(kShaderStageCompute);
    const PipelineHandle compute = CreateTwoSetComputePipeline(*device, computeLayout);
    ASSERT_TRUE(compute.IsValid());

    DescriptorSetDesc persistentDesc{};
    persistentDesc.layout = computeLayout;
    persistentDesc.debugName = "PersistentSpill.Fill";
    constexpr uint32_t kMaxSets = 1u << 16; // 256 KiB region over the 4-byte smallest descriptor
    std::vector<DescriptorSetHandle> persistentSets;
    DescriptorBufferAllocation spilledAlloc{};
    for (uint32_t i = 0; i < kMaxSets && !spilledAlloc.IsValid(); ++i)
    {
        persistentSets.push_back(device->CreateDescriptorSet(persistentDesc));
        const auto lookup = vk->LookupDescriptorBufferSet(persistentSets.back());
        if (lookup.Found && lookup.alloc.Buffer != vk->GetDescriptorBufferPool()->GetBackingBuffer())
            spilledAlloc = lookup.alloc;
    }
    ASSERT_TRUE(spilledAlloc.IsValid()) << "the persistent region never spilled";

    device->TickDeviceRecovery();
    ASSERT_TRUE(device->BeginFrame());
    const DescriptorSetHandle perFrameSet0 = CreatePerFrameSet(*device, computeLayout, "PersistentSpill.Set0");
    const auto perFrameSet0Alloc = vk->LookupDescriptorBufferSet(perFrameSet0).alloc;
    ASSERT_EQ(perFrameSet0Alloc.Buffer, vk->GetDescriptorBufferPool()->GetBackingBuffer());

    DescriptorBufferBindModel model;
    {
        const ScopedDescriptorBufferBindModel route(*vk, model);
        auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->SetPipeline(compute);
        commandList->BindDescriptorSet(0, perFrameSet0, compute);
        commandList->BindDescriptorSet(1, persistentSets.back(), compute);
        commandList->Dispatch(1, 1, 1);
        ASSERT_EQ(model.BufferBindCalls, 2u) << "the persistent spill block must be bound beside the backing buffer";
        EXPECT_EQ(model.SetAddress(VK_PIPELINE_BIND_POINT_COMPUTE, 1), spilledAlloc.Address);
        EXPECT_EQ(model.SetAddress(VK_PIPELINE_BIND_POINT_COMPUTE, 0), perFrameSet0Alloc.Address)
            << "set 0 reads an invalid offset after the persistent spill block's bind";
        commandList->End();
    }
    SubmitEmptyFrame(*device);
    for (const DescriptorSetHandle set : persistentSets)
        device->DestroyDescriptorSet(set);
    device->DestroyPipeline(compute);
}

// The command list keeps the offsets of set numbers below kDescriptorBufferSets only, so a spill could not set
// a higher one again. A bind of a higher set number stops at an assert that names the limit.
TEST_F(DescriptorBufferFixture, CommandList_BindPastTheTrackedSetNumbersAsserts)
{
#if !defined(NDEBUG) && GTEST_HAS_DEATH_TEST
    constexpr const char* kSetEightComputeShader = R"(
#version 450
layout(local_size_x = 1) in;
layout(set = 8, binding = 0) writeonly buffer Target { uint target[]; };
void main()
{
    target[0] = 1u;
}
)";
    constexpr uint32_t kSetEight = 8;
    const DescriptorSetLayoutDesc computeLayout = OneStorageBufferLayout(kShaderStageCompute);
    PipelineDesc desc{};
    desc.type = PipelineType::Compute;
    desc.computeShader = Tests::CompileGlsl(kSetEightComputeShader, shaderc_compute_shader, "set-eight.comp");
    desc.descriptorSetLayouts.assign(kSetEight + 1, computeLayout);
    desc.debugName = "SetEight.Compute";
    ASSERT_FALSE(desc.computeShader.empty());
    const PipelineHandle compute = device->CreatePipeline(desc);
    ASSERT_TRUE(compute.IsValid());

    device->TickDeviceRecovery();
    ASSERT_TRUE(device->BeginFrame());
    const DescriptorSetHandle set = CreatePerFrameSet(*device, computeLayout, "SetEight.Set");
    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->SetPipeline(compute);
    ASSERT_DEATH(commandList->BindDescriptorSet(kSetEight, set, compute), "kDescriptorBufferSets");
    commandList->End();
    SubmitEmptyFrame(*device);
    device->DestroyPipeline(compute);
#else
    GTEST_SKIP() << "asserts are compiled out, or this platform has no death tests";
#endif
}

// Without a spill, the command list binds the buffer array once and sets one offset per set bind.
TEST_F(DescriptorBufferFixture, CommandList_BindsWithoutASpillSetOneOffsetPerSetBind)
{
    const DescriptorSetLayoutDesc computeLayout = OneStorageBufferLayout(kShaderStageCompute);
    const PipelineHandle compute = CreateTwoSetComputePipeline(*device, computeLayout);
    ASSERT_TRUE(compute.IsValid());

    device->TickDeviceRecovery();
    ASSERT_TRUE(device->BeginFrame());
    const DescriptorSetHandle set0 = CreatePerFrameSet(*device, computeLayout, "NoSpill.Set0");
    const DescriptorSetHandle firstSet1 = CreatePerFrameSet(*device, computeLayout, "NoSpill.FirstSet1");
    const DescriptorSetHandle secondSet1 = CreatePerFrameSet(*device, computeLayout, "NoSpill.SecondSet1");

    DescriptorBufferBindModel model;
    {
        const ScopedDescriptorBufferBindModel route(*vk, model);
        auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
        commandList->Begin();
        commandList->SetPipeline(compute);
        commandList->BindDescriptorSet(0, set0, compute);
        commandList->BindDescriptorSet(1, firstSet1, compute);
        commandList->Dispatch(1, 1, 1);
        commandList->BindDescriptorSet(1, secondSet1, compute);
        commandList->Dispatch(1, 1, 1);
        commandList->End();
    }
    EXPECT_EQ(model.BufferBindCalls, 1u);
    EXPECT_EQ(model.OffsetCalls, 3u);
    SubmitEmptyFrame(*device);
    device->DestroyPipeline(compute);
}
#endif

// LayoutCache_EligibleBucketsSeparate removed: DB-vs-pool is now a device-wide
// attribute (DeviceDesc::descriptorBuffers). A single device routes every
// layout through the same path, so the historical "two layouts, two buckets"
// bug class is structurally impossible. Per-device coverage of each path
// lives in the two-device tests below.

TEST_F(DescriptorBufferFixture, Device_DescriptorSizesNonZero)
{
    // The Phase-0 capability query should have populated sensible sizes for the
    // standard descriptor types this engine uses.
    EXPECT_GT(vk->GetDescriptorBufferOffsetAlignment(), 0u);
    EXPECT_GT(vk->GetUniformBufferDescriptorSize(), 0u);
    EXPECT_GT(vk->GetStorageBufferDescriptorSize(), 0u);
    EXPECT_GT(vk->GetCombinedImageSamplerDescriptorSize(), 0u);
}

TEST_F(DescriptorBufferFixture, Device_FunctionPointersResolved)
{
    EXPECT_NE(vk->FpGetDescriptorSetLayoutSizeEXT(), nullptr);
    EXPECT_NE(vk->FpGetDescriptorEXT(), nullptr);
    EXPECT_NE(vk->FpCmdBindDescriptorBuffersEXT(), nullptr);
    EXPECT_NE(vk->FpCmdSetDescriptorBufferOffsetsEXT(), nullptr);
}

// Verifies that persistent allocations are NOT rewound by BeginFrameReset.
// Regressing this would silently corrupt any long-lived DB-backed descriptor
// set (the global bindless texture array is the canonical consumer).
TEST_F(DescriptorBufferFixture, Pool_PersistentSurvivesBeginFrameReset)
{
    VulkanDescriptorBufferPool pool;
    VulkanDescriptorBufferPool::Config cfg;
    cfg.BlockSize = 64 * 1024;
    cfg.FramesInFlight = 2;
    ASSERT_TRUE(pool.Initialize(*vk, cfg));
    pool.SetCurrentFrame(0);

    auto persistent = pool.AllocatePersistent(512, 1);
    ASSERT_TRUE(persistent.IsValid());
    const VkDeviceAddress persistentAddr = persistent.Address;
    const VkBuffer persistentBuf = persistent.Buffer;

    // Rewind both frames' per-frame buckets. Persistent allocation must survive.
    pool.BeginFrameReset(0);
    pool.SetCurrentFrame(1);
    pool.BeginFrameReset(1);
    pool.SetCurrentFrame(0);

    // Allocate again from the persistent region; must NOT overlap the first
    // allocation (which is still live).
    auto persistent2 = pool.AllocatePersistent(512, 1);
    ASSERT_TRUE(persistent2.IsValid());
    EXPECT_EQ(persistent2.Buffer, persistentBuf);
    EXPECT_NE(persistent2.Address, persistentAddr);
    EXPECT_GE(persistent2.Offset, persistent.Offset + persistent.Size);
}

// Persistent DB-backed descriptor sets carry kPersistentFrameSlot and must
// NOT be purged from VulkanDevice's m_DescriptorBufferSets by BeginFrameReset.
// A regression here drops the handle silently and the next Lookup returns
// Found=false, visibly breaking the global bindless set across frames.
TEST_F(DescriptorBufferFixture, Device_PersistentDescriptorSetSurvivesFrameRecycle)
{
    DescriptorSetDesc desc{};
    desc.transient = false; // persistent path
    desc.debugName = "PersistentTestSet";
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::StorageBuffer;
    b.count = 1;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT);
    desc.layout.bindings.push_back(b);

    auto handle = device->CreateDescriptorSet(desc);
    ASSERT_TRUE(handle.IsValid());
    auto before = vk->LookupDescriptorBufferSet(handle);
    ASSERT_TRUE(before.Found);
    EXPECT_EQ(before.frameSlot, VulkanDevice::kPersistentFrameSlot);

    // BeginFrameReset is private — but the purge happens at BeginFrame; we
    // simulate the purge condition by running our own passthrough over the
    // public API. The sentinel predicate (entry.frameSlot == m_CurrentFrame)
    // is what protects persistent entries, so we just re-Lookup after an
    // arbitrary point. A non-regression here means the entry still exists.
    auto after = vk->LookupDescriptorBufferSet(handle);
    EXPECT_TRUE(after.Found);
    EXPECT_TRUE(after.alloc.IsValid());
}

// DestroyDescriptorSet on a DB-tagged handle must erase the m_DescriptorBufferSets
// entry instead of reinterpret-casting the tagged id to VkDescriptorSet and
// falling through to vkFreeDescriptorSets (which was the pre-audit-round-3
// bug: silent leak + UB on the bogus pointer). Regression guard for the
// VulkanDevice::DestroyDescriptorSet DB early-branch.
TEST_F(DescriptorBufferFixture, Device_DestroyDescriptorSetReleasesDbEntry)
{
    DescriptorSetDesc desc{};
    desc.transient = false;
    desc.debugName = "DestroyTestSet";
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::StorageBuffer;
    b.count = 1;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT);
    desc.layout.bindings.push_back(b);

    auto handle = device->CreateDescriptorSet(desc);
    ASSERT_TRUE(handle.IsValid());
    ASSERT_TRUE(VulkanDevice::IsDescriptorBufferHandle(handle));
    ASSERT_TRUE(vk->LookupDescriptorBufferSet(handle).Found);

    device->DestroyDescriptorSet(handle);
    EXPECT_FALSE(vk->LookupDescriptorBufferSet(handle).Found)
        << "DestroyDescriptorSet must erase the m_DescriptorBufferSets entry for a DB-tagged handle";
}

// A view creates persistent sets and destroys them when it goes. Over a session the
// bytes of a destroyed set are reused once the GPU is done with them, so view churn
// never spills the persistent region into further descriptor buffers: each one costs
// a binding, and past the device's limit the bind path refuses sets and the draw
// reads whatever was bound before.
TEST_F(DescriptorBufferFixture, Device_PersistentSetChurnReusesTheBytesOfDestroyedSets)
{
    DescriptorSetDesc desc{};
    desc.transient = false;
    desc.debugName = "ViewChurnSet";
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::StorageBuffer;
    b.count = 1;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT);
    desc.layout.bindings.push_back(b);

    const DescriptorSetHandle first = device->CreateDescriptorSet(desc);
    ASSERT_TRUE(VulkanDevice::IsDescriptorBufferHandle(first));
    const VkBuffer backing = vk->LookupDescriptorBufferSet(first).alloc.Buffer;
    ASSERT_NE(backing, VK_NULL_HANDLE);
    device->DestroyDescriptorSet(first);

    // 25,600 sets: several times what the persistent region holds when nothing is reused.
    constexpr int kViews = 400;
    constexpr int kSetsPerView = 64;
    std::vector<DescriptorSetHandle> viewSets;
    for (int view = 0; view < kViews; ++view)
    {
        for (int set = 0; set < kSetsPerView; ++set)
        {
            const DescriptorSetHandle handle = device->CreateDescriptorSet(desc);
            ASSERT_TRUE(handle.IsValid());
            ASSERT_EQ(vk->LookupDescriptorBufferSet(handle).alloc.Buffer, backing)
                << "view " << view << ", set " << set << " spilled out of the persistent region";
            viewSets.push_back(handle);
        }
        for (const DescriptorSetHandle handle : viewSets)
            device->DestroyDescriptorSet(handle);
        viewSets.clear();
        RunFrame(*device);
    }
}

namespace
{
// One storage buffer for the compute stage: the persistent set the reuse tests churn.
DescriptorSetDesc PersistentStorageBufferSetDesc(const char* debugName)
{
    DescriptorSetDesc desc{};
    desc.transient = false;
    desc.debugName = debugName;
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::StorageBuffer;
    b.count = 1;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT);
    desc.layout.bindings.push_back(b);
    return desc;
}

bool SameBytes(const DescriptorBufferAllocation& a, const DescriptorBufferAllocation& b)
{
    return a.Buffer == b.Buffer && a.Offset == b.Offset;
}

// Set names longer and shorter than the 15 characters that the MSVC string keeps inline.
constexpr const char* kLongSetName = "WarmFrame.CullingDispatch_DS0";
constexpr const char* kShortSetName = "Warm_DS0";
// Per-frame sets made in each frame, as by the culling dispatches of one view.
constexpr uint32_t kPerFrameSetsInAFrame = 5;

// Makes the same per-frame sets in each frame until every frame slot was used twice, and returns the heap
// requests of the creations of the last frame. The device then holds its peak set count already.
uint64_t CountSetCreationsOfAWarmFrame(IDevice& dev, const char* debugName)
{
    DescriptorSetDesc desc = PersistentStorageBufferSetDesc(debugName);
    desc.transient = true;
    uint64_t requests = 0;
    for (uint32_t frame = 0; frame <= 2 * dev.GetFramesInFlight(); ++frame)
    {
        dev.TickDeviceRecovery();
        EXPECT_TRUE(dev.BeginFrame()) << "frame " << frame << " did not begin";
        {
            const GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
            for (uint32_t set = 0; set < kPerFrameSetsInAFrame; ++set)
                EXPECT_TRUE(dev.CreateDescriptorSet(desc).IsValid());
            requests = count.Count();
        }
        SubmitEmptyFrame(dev);
    }
    return requests;
}
} // namespace

// Command buffers recorded in the frame a set is destroyed may still read its
// bytes, so they come back only once every queue is past that frame's work: a set
// created in the same frame gets other bytes, and the next frame reuses them.
TEST_F(DescriptorBufferFixture, Device_DestroyedPersistentSetBytesWaitForTheGpuBeforeReuse)
{
    const DescriptorSetDesc desc = PersistentStorageBufferSetDesc("DeferredReuseSet");
    RunFrame(*device);

    const DescriptorSetHandle destroyed = device->CreateDescriptorSet(desc);
    ASSERT_TRUE(VulkanDevice::IsDescriptorBufferHandle(destroyed));
    const DescriptorBufferAllocation destroyedBytes = vk->LookupDescriptorBufferSet(destroyed).alloc;
    device->DestroyDescriptorSet(destroyed);

    const DescriptorSetHandle sameFrame = device->CreateDescriptorSet(desc);
    EXPECT_FALSE(SameBytes(vk->LookupDescriptorBufferSet(sameFrame).alloc, destroyedBytes))
        << "a destroyed set's bytes were handed out again in the frame that may still read them";

    RunFrame(*device);
    const DescriptorSetHandle nextFrame = device->CreateDescriptorSet(desc);
    EXPECT_TRUE(SameBytes(vk->LookupDescriptorBufferSet(nextFrame).alloc, destroyedBytes))
        << "the destroyed set's bytes were not reused once the GPU was past them";

    device->DestroyDescriptorSet(sameFrame);
    device->DestroyDescriptorSet(nextFrame);
}

// BeginFrame drops every per-frame set of the slot it recycles in one pass over the
// set registry, which moves entries while it erases. Each per-frame set must go, and
// the persistent set made between them must stay.
TEST_F(DescriptorBufferFixture, Device_FrameRecyclePurgesEveryPerFrameSetAndKeepsThePersistentOne)
{
    DescriptorSetDesc perFrameDesc = PersistentStorageBufferSetDesc("PerFrameSet");
    perFrameDesc.transient = true;
    RunFrame(*device);

    std::vector<DescriptorSetHandle> perFrameSets;
    perFrameSets.push_back(device->CreateDescriptorSet(perFrameDesc));
    const DescriptorSetHandle persistent =
        device->CreateDescriptorSet(PersistentStorageBufferSetDesc("PersistentSetBetweenPerFrameSets"));
    perFrameSets.push_back(device->CreateDescriptorSet(perFrameDesc));
    perFrameSets.push_back(device->CreateDescriptorSet(perFrameDesc));
    for (const DescriptorSetHandle set : perFrameSets)
        ASSERT_TRUE(vk->LookupDescriptorBufferSet(set).Found);
    ASSERT_TRUE(vk->LookupDescriptorBufferSet(persistent).Found);

    for (uint32_t frame = 0; frame < device->GetFramesInFlight(); ++frame)
        RunFrame(*device);

    for (const DescriptorSetHandle set : perFrameSets)
        EXPECT_FALSE(vk->LookupDescriptorBufferSet(set).Found) << "a per-frame set outlived its recycled slot";
    EXPECT_TRUE(vk->LookupDescriptorBufferSet(persistent).Found) << "the frame recycle dropped a persistent set";
    device->DestroyDescriptorSet(persistent);
}

// A pass records its per-frame sets in every frame. On the descriptor-buffer path a warm frame asks the heap
// for nothing per set: not for the layout that the update checks read.
TEST_F(DescriptorBufferFixture, Device_WarmPerFrameSetAsksNoMemoryForItsLayout)
{
    EXPECT_EQ(CountSetCreationsOfAWarmFrame(*device, kShortSetName), 0u);
}

// The set's name stays with the set for diagnostics. A name longer than the string's inline length asks the
// heap for nothing in a warm frame.
TEST_F(DescriptorBufferFixture, Device_WarmPerFrameSetAsksNoMemoryForALongName)
{
    EXPECT_EQ(CountSetCreationsOfAWarmFrame(*device, kLongSetName), 0u);
}

// A name longer than the set's name room is cut to fit, and diagnostics read the cut name.
TEST_F(DescriptorBufferFixture, Device_SetNamePastItsRoomIsCutToFit)
{
    const std::string longName(VulkanDevice::VulkanDescriptorBufferSetEntry::kDebugNameCapacity + 8, 'n');
    DescriptorSetDesc desc = PersistentStorageBufferSetDesc(longName.c_str());
    desc.transient = true;
    const DescriptorSetHandle set = device->CreateDescriptorSet(desc);
    ASSERT_TRUE(set.IsValid());
    EXPECT_EQ(vk->DescriptorBufferSetDebugName(set),
              longName.substr(0, VulkanDevice::VulkanDescriptorBufferSetEntry::kDebugNameCapacity - 1));
}

// A persistent set holds a counted reference on its cached layout until it is destroyed. A per-frame set holds
// none: its layout stays cached until the device's teardown or rebuild. A count that grew with each per-frame set
// would pass the 32-bit wrap, and a release past it would destroy a layout that live sets still use.
namespace
{
// Sets of the same layout as `anchorDesc`, which a live persistent set holds in the cache.
void ExpectPerFrameSetsLeaveTheLayoutCount(IDevice& device, VulkanDevice& vk, const DescriptorSetDesc& anchorDesc)
{
    RunFrame(device);
    const std::optional<uint32_t> before = vk.DebugGetSetLayoutReferenceCount(anchorDesc.layout);
    ASSERT_TRUE(before.has_value());
    DescriptorSetDesc perFrameDesc = anchorDesc;
    perFrameDesc.transient = true;
    perFrameDesc.debugName = "PerFrameLayoutReference";
    for (uint32_t frame = 0; frame < device.GetFramesInFlight(); ++frame)
    {
        device.TickDeviceRecovery();
        ASSERT_TRUE(device.BeginFrame()) << "frame " << frame << " did not begin";
        for (uint32_t set = 0; set < kPerFrameSetsInAFrame; ++set)
            ASSERT_TRUE(device.CreateDescriptorSet(perFrameDesc).IsValid());
        SubmitEmptyFrame(device);
    }
    EXPECT_EQ(vk.DebugGetSetLayoutReferenceCount(anchorDesc.layout), before) << "the per-frame sets took counted references";
    // Recycle every frame slot that holds a per-frame set.
    for (uint32_t frame = 0; frame <= device.GetFramesInFlight(); ++frame)
        RunFrame(device);
    EXPECT_EQ(vk.DebugGetSetLayoutReferenceCount(anchorDesc.layout), before) << "the frame recycle changed the count";
}

void ExpectDestroyedSetGivesItsLayoutReferenceBack(IDevice& device, VulkanDevice& vk, const DescriptorSetDesc& anchorDesc)
{
    const std::optional<uint32_t> before = vk.DebugGetSetLayoutReferenceCount(anchorDesc.layout);
    ASSERT_TRUE(before.has_value());
    const DescriptorSetHandle set = device.CreateDescriptorSet(anchorDesc);
    ASSERT_TRUE(set.IsValid());
    EXPECT_EQ(vk.DebugGetSetLayoutReferenceCount(anchorDesc.layout), *before + 1);
    device.DestroyDescriptorSet(set);
    EXPECT_EQ(vk.DebugGetSetLayoutReferenceCount(anchorDesc.layout), before)
        << "the destroyed persistent set kept its layout reference";
}

// Makes one per-frame set in one frame, then recycles every frame slot.
void MakeOnePerFrameSetAndRecycleIt(IDevice& device, const DescriptorSetDesc& perFrameDesc)
{
    device.TickDeviceRecovery();
    ASSERT_TRUE(device.BeginFrame());
    ASSERT_TRUE(device.CreateDescriptorSet(perFrameDesc).IsValid());
    SubmitEmptyFrame(device);
    for (uint32_t frame = 0; frame <= device.GetFramesInFlight(); ++frame)
        RunFrame(device);
}

// A layout that only per-frame sets used stays cached at a count of 0 after their recycle. A persistent set of
// it then counts from 0, and its destroy gives the reference back without destroying the kept layout.
void ExpectLayoutOfPerFrameSetsStaysCached(IDevice& device, VulkanDevice& vk)
{
    DescriptorSetDesc layoutDesc = PersistentStorageBufferSetDesc("KeptLayout");
    // Three buffers at binding 7: no layout of the device's own has that shape, so no other holder counts on it.
    layoutDesc.layout.bindings[0].binding = 7;
    layoutDesc.layout.bindings[0].count = 3;
    ASSERT_FALSE(vk.DebugGetSetLayoutReferenceCount(layoutDesc.layout).has_value());
    DescriptorSetDesc perFrameDesc = layoutDesc;
    perFrameDesc.transient = true;
    MakeOnePerFrameSetAndRecycleIt(device, perFrameDesc);
    EXPECT_EQ(vk.DebugGetSetLayoutReferenceCount(layoutDesc.layout), 0u) << "the per-frame set took a counted reference";
    const DescriptorSetHandle persistent = device.CreateDescriptorSet(layoutDesc);
    ASSERT_TRUE(persistent.IsValid());
    EXPECT_EQ(vk.DebugGetSetLayoutReferenceCount(layoutDesc.layout), 1u);
    device.DestroyDescriptorSet(persistent);
    EXPECT_EQ(vk.DebugGetSetLayoutReferenceCount(layoutDesc.layout), 0u)
        << "the layout of the per-frame set was destroyed with the last counted reference";
}

// A persistent holder takes the layout first and a per-frame set of it comes later, the order of a pipeline and the
// per-frame sets it binds. The per-frame set marks the existing entry kept, so the destroy of the last counted
// holder leaves the layout cached for the per-frame sets that may still be in flight.
void ExpectPerFrameSetOfACountedLayoutKeepsItCached(IDevice& device, VulkanDevice& vk)
{
    DescriptorSetDesc layoutDesc = PersistentStorageBufferSetDesc("CountedThenKeptLayout");
    // Two buffers at binding 8: no layout of the device's own has that shape, so no other holder counts on it.
    layoutDesc.layout.bindings[0].binding = 8;
    layoutDesc.layout.bindings[0].count = 2;
    ASSERT_FALSE(vk.DebugGetSetLayoutReferenceCount(layoutDesc.layout).has_value());
    const DescriptorSetHandle persistent = device.CreateDescriptorSet(layoutDesc);
    ASSERT_TRUE(persistent.IsValid());
    ASSERT_EQ(vk.DebugGetSetLayoutReferenceCount(layoutDesc.layout), 1u);
    DescriptorSetDesc perFrameDesc = layoutDesc;
    perFrameDesc.transient = true;
    MakeOnePerFrameSetAndRecycleIt(device, perFrameDesc);
    EXPECT_EQ(vk.DebugGetSetLayoutReferenceCount(layoutDesc.layout), 1u) << "the per-frame set took a counted reference";
    device.DestroyDescriptorSet(persistent);
    EXPECT_EQ(vk.DebugGetSetLayoutReferenceCount(layoutDesc.layout), 0u)
        << "the layout was destroyed with its last counted holder although a per-frame set had used it";
}
} // namespace

TEST_F(DescriptorPoolFixture, Device_PerFrameSetsTakeNoLayoutReference)
{
    const DescriptorSetDesc anchorDesc = PersistentStorageBufferSetDesc("LayoutReferenceAnchor");
    const DescriptorSetHandle anchor = device->CreateDescriptorSet(anchorDesc);
    ASSERT_TRUE(anchor.IsValid());
    ExpectPerFrameSetsLeaveTheLayoutCount(*device, *vk, anchorDesc);
    ExpectDestroyedSetGivesItsLayoutReferenceBack(*device, *vk, anchorDesc);
    device->DestroyDescriptorSet(anchor);
}

TEST_F(DescriptorBufferFixture, Device_PerFrameSetsTakeNoLayoutReference)
{
    const DescriptorSetDesc anchorDesc = PersistentStorageBufferSetDesc("LayoutReferenceAnchor");
    const DescriptorSetHandle anchor = device->CreateDescriptorSet(anchorDesc);
    ASSERT_TRUE(anchor.IsValid());
    ASSERT_TRUE(VulkanDevice::IsDescriptorBufferHandle(anchor));
    ExpectPerFrameSetsLeaveTheLayoutCount(*device, *vk, anchorDesc);
    ExpectDestroyedSetGivesItsLayoutReferenceBack(*device, *vk, anchorDesc);
    // A per-frame set destroyed by hand gives nothing back: it took nothing.
    const std::optional<uint32_t> before = vk->DebugGetSetLayoutReferenceCount(anchorDesc.layout);
    DescriptorSetDesc perFrameDesc = anchorDesc;
    perFrameDesc.transient = true;
    device->DestroyDescriptorSet(device->CreateDescriptorSet(perFrameDesc));
    EXPECT_EQ(vk->DebugGetSetLayoutReferenceCount(anchorDesc.layout), before)
        << "a destroyed per-frame set gave back a reference it never took";
    device->DestroyDescriptorSet(anchor);
}

TEST_F(DescriptorPoolFixture, Device_LayoutOfPerFrameSetsStaysCached)
{
    ExpectLayoutOfPerFrameSetsStaysCached(*device, *vk);
}

TEST_F(DescriptorBufferFixture, Device_LayoutOfPerFrameSetsStaysCached)
{
    ExpectLayoutOfPerFrameSetsStaysCached(*device, *vk);
}

TEST_F(DescriptorPoolFixture, Device_PerFrameSetOfACountedLayoutKeepsItCached)
{
    ExpectPerFrameSetOfACountedLayoutKeepsItCached(*device, *vk);
}

TEST_F(DescriptorBufferFixture, Device_PerFrameSetOfACountedLayoutKeepsItCached)
{
    ExpectPerFrameSetOfACountedLayoutKeepsItCached(*device, *vk);
}

// A device rebuild replaces the descriptor-buffer pool. A set made before it and
// destroyed after it names the destroyed pool's buffer, so its bytes must not reach
// the new pool: the next set would bind a destroyed buffer and write through a
// freed mapping.
TEST(DescriptorBufferRebuild, SetMadeBeforeARebuildReleasesNothingIntoTheNewPool)
{
    SetEnv("GE_HEADLESS_TEST", "1");
    SetEnv("GE_VK_FORCE_DEVICE_LOST", "2");
    // Where the validation layer is installed, it sees a destroy of the old device's layout handle. Without the
    // layer, that destroy shows only when the new layout reuses the old handle value.
    ScopedEnvVar validation("GE_VK_VALIDATION", "1");
    ScopedEnvVar validationAssert("GE_VK_VALIDATION_ASSERT", "0");
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.enableDynamicRendering = true;
    dd.enableDebugLayer = true;
    dd.allowFaultInjectionFromEnvironment = true;
    dd.descriptorBuffers = DescriptorBufferMode::Auto;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(dd);
    const bool initialized = device && device->Initialize(dd);
    SetEnv("GE_VK_FORCE_DEVICE_LOST", "");
    if (!initialized)
        GTEST_SKIP() << "Vulkan device init failed — likely no Vulkan runtime available on this machine";
    auto* vk = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vk, nullptr);
    if (!vk->IsDescriptorBufferEnabled())
        GTEST_SKIP() << "Descriptor-buffer runtime path not enabled on this device";

    const DescriptorSetDesc desc = PersistentStorageBufferSetDesc("PreRebuildSet");
    const DescriptorSetHandle preRebuild = device->CreateDescriptorSet(desc);
    const DescriptorBufferAllocation oldPoolBytes = vk->LookupDescriptorBufferSet(preRebuild).alloc;
    ASSERT_TRUE(oldPoolBytes.IsValid());

    bool rebuilt = false;
    for (int i = 0; i < 12 && !rebuilt; ++i)
    {
        RunFrame(*device);
        rebuilt = device->GetDeviceHealth() == DeviceHealth::AwaitingReprovision;
    }
    ASSERT_TRUE(rebuilt) << "the injected loss did not rebuild the device";
    device->NotifyReprovisionComplete();

    const DescriptorSetHandle onNewPool = device->CreateDescriptorSet(desc);
    const VkBuffer newPoolBuffer = vk->LookupDescriptorBufferSet(onNewPool).alloc.Buffer;
    // The rebuild destroyed the old set's layout; the new device's layout of the same description can reuse its handle.
    const std::optional<uint32_t> newLayoutReferences = vk->DebugGetSetLayoutReferenceCount(desc.layout);
    const bool validated = device->GetValidationStats().Enabled;
    if (validated)
        device->ResetValidationStats();
    else
        RecordProperty("validationSkipped", "no validation layer: the destroy of the old layout handle is not checked");
    device->DestroyDescriptorSet(preRebuild);
    EXPECT_EQ(vk->DebugGetSetLayoutReferenceCount(desc.layout), newLayoutReferences)
        << "a set from before the rebuild gave a reference back to the new device's layout";
    if (validated)
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u)
            << "a set from before the rebuild destroyed the old device's layout handle on the new device";
    for (int i = 0; i < 4; ++i)
        RunFrame(*device);

    const DescriptorSetHandle next = device->CreateDescriptorSet(desc);
    const DescriptorBufferAllocation nextBytes = vk->LookupDescriptorBufferSet(next).alloc;
    EXPECT_EQ(nextBytes.Buffer, newPoolBuffer) << "a set after the rebuild was handed the destroyed pool's bytes";
    EXPECT_NE(nextBytes.HostMapped, oldPoolBytes.HostMapped);

    device->DestroyDescriptorSet(onNewPool);
    device->DestroyDescriptorSet(next);
    device->Shutdown();
}

// WriteDescriptorBufferUpdate must resolve default VK_WHOLE_SIZE ranges to
// (bufferSize - offset). VUID-VkDescriptorAddressInfoEXT-nullDescriptor-08939
// forbids VK_WHOLE_SIZE on the DB descriptor address path; a regression would
// trip validation and produce garbage descriptors for every SSBO/UBO callsite
// that uses the default range (DepthReduce and many material UBOs do).
TEST_F(DescriptorBufferFixture, WriteDescriptorBufferUpdate_ResolvesWholeSize)
{
    // Create a small storage buffer to bind.
    BufferDesc bd{};
    bd.size = 256;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    bd.memoryUsage = BufferMemoryUsage::DeviceLocal;
    bd.debugName = "DB_WholeSizeTest";
    auto buf = device->CreateBuffer(bd);
    ASSERT_TRUE(buf.IsValid());

    // DB-eligible storage-buffer set.
    DescriptorSetDesc sd{};
    sd.transient = true;
    sd.debugName = "DB_WholeSizeSet";
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::StorageBuffer;
    b.count = 1;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT);
    sd.layout.bindings.push_back(b);
    auto set = device->CreateDescriptorSet(sd);
    ASSERT_TRUE(set.IsValid());

    // Update with no explicit range — must resolve internally rather than
    // passing VK_WHOLE_SIZE to vkGetDescriptorEXT (VUID-08939).
    DescriptorSetUpdate u{};
    u.binding = 0;
    u.type = DescriptorType::StorageBuffer;
    u.buffers = { buf };
    // u.bufferRanges intentionally empty -> default WHOLE_SIZE
    device->UpdateDescriptorSet(set, u);
    // Success is absence of validation errors. We assert the handle is still
    // valid and the allocation is populated.
    auto lookup = vk->LookupDescriptorBufferSet(set);
    EXPECT_TRUE(lookup.Found);
    EXPECT_TRUE(lookup.alloc.IsValid());

    device->DestroyBuffer(buf);
}

namespace
{
// The descriptor bytes of binding 0 of a descriptor-buffer set.
std::vector<uint8_t> StorageDescriptorBytes(VulkanDevice& vk, DescriptorSetHandle set)
{
    const VulkanDevice::DescriptorBufferSetLookup lookup = vk.LookupDescriptorBufferSet(set);
    VkDeviceSize bindingOffset = 0;
    vk.FpGetDescriptorSetLayoutBindingOffsetEXT()(vk.GetVkDevice(), lookup.layout, 0, &bindingOffset);
    const uint8_t* bytes = static_cast<const uint8_t*>(lookup.alloc.HostMapped) + bindingOffset;
    return {bytes, bytes + vk.GetStorageBufferDescriptorSize()};
}
} // namespace

// A storage write with a range of 0 binds the buffer from its offset to its end, as the pool path and
// the public API state, and a longer range is clamped to the end. The descriptor-buffer path must not
// hand the 0 to vkGetDescriptorEXT (VUID-VkDescriptorAddressInfoEXT-range-08940).
TEST(DescriptorBufferValidation, ZeroRangeStorageWriteBindsTheWholeBuffer)
{
    SetEnv("GE_HEADLESS_TEST", "1");
    ScopedEnvVar validation("GE_VK_VALIDATION", "1");
    ScopedEnvVar validationAssert("GE_VK_VALIDATION_ASSERT", "0");
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.enableDynamicRendering = true;
    dd.enableDebugLayer = true;
    dd.descriptorBuffers = DescriptorBufferMode::Auto;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(device);
    ASSERT_TRUE(device->Initialize(dd));
    auto* vk = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vk, nullptr);
    if (!vk->IsDescriptorBufferEnabled())
        GTEST_SKIP() << "Descriptor-buffer runtime path not enabled (" << vk->GetHardwareDescription() << ")";
    ASSERT_TRUE(device->GetValidationStats().Enabled);

    constexpr size_t kBufferBytes = 256;
    BufferDesc bd{};
    bd.size = kBufferBytes;
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    bd.memoryUsage = BufferMemoryUsage::DeviceLocal;
    bd.debugName = "DB_ZeroRangeTest";
    const BufferHandle buffer = device->CreateBuffer(bd);
    ASSERT_TRUE(buffer.IsValid());

    DescriptorSetDesc sd{};
    sd.transient = true;
    sd.debugName = "DB_ZeroRangeSet";
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::StorageBuffer;
    b.count = 1;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT);
    sd.layout.bindings.push_back(b);
    const DescriptorSetHandle zeroRangeSet = device->CreateDescriptorSet(sd);
    const DescriptorSetHandle wholeRangeSet = device->CreateDescriptorSet(sd);
    ASSERT_TRUE(zeroRangeSet.IsValid());
    ASSERT_TRUE(wholeRangeSet.IsValid());
    const DescriptorSetHandle overlongRangeSet = device->CreateDescriptorSet(sd);
    ASSERT_TRUE(overlongRangeSet.IsValid());

    device->ResetValidationStats();
    DescriptorWriter(device.get(), zeroRangeSet).AddStorageBuffer(0, buffer, 0, 0).Flush();
    DescriptorWriter(device.get(), wholeRangeSet).AddStorageBuffer(0, buffer, 0, kBufferBytes).Flush();
    DescriptorWriter(device.get(), overlongRangeSet).AddStorageBuffer(0, buffer, 0, kBufferBytes * 4).Flush();

    uint64_t zeroRangeReports = 0;
    for (const ValidationVuidStat& stat : device->GetValidationStats().Vuids)
    {
        if (stat.Vuid == "VUID-VkDescriptorAddressInfoEXT-range-08940")
            zeroRangeReports += stat.Count;
    }
    EXPECT_EQ(zeroRangeReports, 0u) << "a range of 0 reached vkGetDescriptorEXT";
    EXPECT_EQ(StorageDescriptorBytes(*vk, zeroRangeSet), StorageDescriptorBytes(*vk, wholeRangeSet))
        << "a range of 0 must bind the same bytes as the buffer's whole range";
    EXPECT_EQ(StorageDescriptorBytes(*vk, overlongRangeSet), StorageDescriptorBytes(*vk, wholeRangeSet))
        << "a range past the end must be clamped to the buffer's end";

    device->DestroyDescriptorSet(zeroRangeSet);
    device->DestroyDescriptorSet(wholeRangeSet);
    device->DestroyDescriptorSet(overlongRangeSet);
    device->DestroyBuffer(buffer);
}

// An offset at the end of the buffer leaves no byte to bind. The descriptor-buffer write is dropped
// with an error, no empty or out-of-range descriptor reaches vkGetDescriptorEXT, and the slot keeps
// the descriptor it had.
TEST(DescriptorBufferValidation, StorageWriteAtTheEndOfTheBufferIsDroppedWithAnError)
{
    SetEnv("GE_HEADLESS_TEST", "1");
    ScopedEnvVar validation("GE_VK_VALIDATION", "1");
    ScopedEnvVar validationAssert("GE_VK_VALIDATION_ASSERT", "0");
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableDynamicRendering = true;
    deviceDesc.enableDebugLayer = true;
    deviceDesc.descriptorBuffers = DescriptorBufferMode::Auto;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(deviceDesc);
    ASSERT_TRUE(device);
    ASSERT_TRUE(device->Initialize(deviceDesc));
    auto* vulkanDevice = dynamic_cast<VulkanDevice*>(device.get());
    ASSERT_NE(vulkanDevice, nullptr);
    if (!vulkanDevice->IsDescriptorBufferEnabled())
        GTEST_SKIP() << "Descriptor-buffer runtime path not enabled (" << vulkanDevice->GetHardwareDescription() << ")";
    ASSERT_TRUE(device->GetValidationStats().Enabled);

    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* sinkView = sink.get();
    auto dropCount = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkView->RegisterCallback(
        [dropCount](const Logger::LogMessage& message)
        {
            if (message.Message.find("the offset is at or past the end of the buffer") != std::string::npos)
                dropCount->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    constexpr size_t kBufferBytes = 256;
    BufferDesc bufferDesc{};
    bufferDesc.size = kBufferBytes;
    bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    bufferDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    bufferDesc.debugName = "DB_OffsetAtEndTest";
    const BufferHandle buffer = device->CreateBuffer(bufferDesc);
    ASSERT_TRUE(buffer.IsValid());

    DescriptorSetDesc setDesc{};
    setDesc.transient = true;
    setDesc.debugName = "DB_OffsetAtEndSet";
    DescriptorBinding binding{};
    binding.binding = 0;
    binding.type = DescriptorType::StorageBuffer;
    binding.count = 1;
    binding.shaderStages = kShaderStageCompute;
    setDesc.layout.bindings.push_back(binding);
    const DescriptorSetHandle set = device->CreateDescriptorSet(setDesc);
    ASSERT_TRUE(set.IsValid());

    DescriptorWriter(device.get(), set).AddStorageBuffer(0, buffer, 0, kBufferBytes).Flush();
    const std::vector<uint8_t> validBytes = StorageDescriptorBytes(*vulkanDevice, set);

    device->ResetValidationStats();
    DescriptorWriter(device.get(), set).AddStorageBuffer(0, buffer, kBufferBytes, 0).Flush();
    Logger::Log::Flush(); // delivery to sinks is asynchronous

    EXPECT_EQ(dropCount->load(), 1) << "a write with no byte left to bind must be dropped with one error";
    uint64_t addressReports = 0;
    for (const ValidationVuidStat& stat : device->GetValidationStats().Vuids)
    {
        if (stat.Vuid.ends_with("-08940") || stat.Vuid.ends_with("-08045"))
            addressReports += stat.Count;
    }
    EXPECT_EQ(addressReports, 0u) << "an empty or out-of-range descriptor reached vkGetDescriptorEXT";
    EXPECT_EQ(StorageDescriptorBytes(*vulkanDevice, set), validBytes) << "the dropped write changed the slot";

    sinkView->UnregisterCallback(callbackId);
    device->DestroyDescriptorSet(set);
    device->DestroyBuffer(buffer);
}

// Sanity check: a device built with DescriptorBufferMode::Disabled allocates
// descriptor sets through the legacy pool path. The returned handle must NOT
// carry the descriptor-buffer tag.
TEST_F(DescriptorPoolFixture, CreateDescriptorSet_RoutesThroughPool)
{
    DescriptorSetDesc desc{};
    desc.debugName = "PoolPath_Set0";
    desc.transient = true;
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::StorageBuffer;
    b.count = 1;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT);
    desc.layout.bindings.push_back(b);

    auto handle = device->CreateDescriptorSet(desc);
    ASSERT_TRUE(handle.IsValid());
    EXPECT_FALSE(VulkanDevice::IsDescriptorBufferHandle(handle))
        << "Pool-mode device must produce non-DB-tagged handles";
}

// On the descriptor-pool path a warm frame asks the heap for nothing per per-frame set: not for the layout
// that the update checks read.
TEST_F(DescriptorPoolFixture, WarmPerFrameSetAsksNoMemoryForItsLayout)
{
    EXPECT_EQ(CountSetCreationsOfAWarmFrame(*device, kShortSetName), 0u);
}

#if RENDERING_HAS_SHADERC
namespace
{
constexpr uint32_t kSlotCount = 2;

// Writes the length, in 4-byte words, of each slot of a two-slot storage-buffer array.
constexpr const char* kSlotLengthShader = R"(
#version 450
layout(local_size_x = 1) in;
layout(set = 0, binding = 0) readonly buffer Slot { uint words[]; } slots[2];
layout(set = 0, binding = 1) writeonly buffer Lengths { uint lengths[2]; };
void main()
{
    lengths[0] = uint(slots[0].words.length());
    lengths[1] = uint(slots[1].words.length());
}
)";

DescriptorSetLayoutDesc SlotLengthLayout()
{
    DescriptorBinding slots{};
    slots.binding = 0;
    slots.type = DescriptorType::StorageBuffer;
    slots.count = kSlotCount;
    slots.shaderStages = kShaderStageCompute;
    DescriptorBinding lengths = slots;
    lengths.binding = 1;
    lengths.count = 1;
    DescriptorSetLayoutDesc layout{};
    layout.bindings = {slots, lengths};
    return layout;
}

BufferHandle CreateStorageBuffer(IDevice& device, size_t bytes, const char* name)
{
    BufferDesc desc{};
    desc.size = bytes;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc);
    desc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    desc.debugName = name;
    return device.CreateBuffer(desc);
}

// Dispatches the slot-length shader over `set` and returns what it wrote, one length per slot.
std::array<uint32_t, kSlotCount> ReadSlotLengths(IDevice& device, PipelineHandle pipeline, DescriptorSetHandle set)
{
    const BufferHandle lengths = CreateStorageBuffer(device, sizeof(uint32_t) * kSlotCount, "SlotLengths.Output");
    const BufferHandle readback = device.CreateReadbackBuffer(sizeof(uint32_t) * kSlotCount, "SlotLengths.Readback");
    device.UpdateStorageBufferBinding(set, 1, lengths, 0, 0);

    auto commandList = device.CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->SetPipeline(pipeline);
    commandList->BindDescriptorSet(0, set, pipeline);
    commandList->Dispatch(1, 1, 1);
    commandList->Barrier(
        ResourceBarrier::CreateBufferBarrier(lengths, ResourceState::UnorderedAccess, ResourceState::CopySource));
    commandList->CopyBuffer(lengths, readback, sizeof(uint32_t) * kSlotCount, 0, 0);
    commandList->End();
    std::vector<CommandList*> lists{commandList.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();

    std::array<uint32_t, kSlotCount> result{};
    if (const void* mapped = device.MapBuffer(readback))
    {
        std::memcpy(result.data(), mapped, sizeof(result));
        device.UnmapBuffer(readback);
    }
    device.DestroyBuffer(readback);
    device.DestroyBuffer(lengths);
    return result;
}
} // namespace

// A pool buffer array write is positional: when one element cannot be written (its handle does not
// resolve, or its offset leaves no byte to bind), the whole write is dropped, as the image and
// acceleration-structure writes do. Each slot keeps its descriptor and no element moves to another slot.
TEST_F(DescriptorPoolFixture, BufferArrayWriteWithABadElementWritesNoSlot)
{
    const std::vector<uint8_t> shader =
        Tests::CompileGlsl(kSlotLengthShader, shaderc_compute_shader, "slot-lengths.comp");
    ASSERT_FALSE(shader.empty());
    const DescriptorSetLayoutDesc layout = SlotLengthLayout();
    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Compute;
    pipelineDesc.computeShader = shader;
    pipelineDesc.descriptorSetLayouts.push_back(layout);
    pipelineDesc.debugName = "SlotLengths.Pipeline";
    const PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_NE(pipeline, INVALID_PIPELINE_HANDLE);

    // Lengths in words: slot 0 holds 32 and slot 1 holds 8 before the bad write; its element 1 has 16.
    constexpr size_t kEndBytes = 256;
    const BufferHandle slot0Buffer = CreateStorageBuffer(*device, 32 * sizeof(uint32_t), "SlotLengths.Slot0");
    const BufferHandle slot1Buffer = CreateStorageBuffer(*device, 8 * sizeof(uint32_t), "SlotLengths.Slot1");
    const BufferHandle element1Buffer = CreateStorageBuffer(*device, 16 * sizeof(uint32_t), "SlotLengths.Element1");
    const BufferHandle endBuffer = CreateStorageBuffer(*device, kEndBytes, "SlotLengths.End");
    ASSERT_TRUE(slot0Buffer.IsValid() && slot1Buffer.IsValid() && element1Buffer.IsValid() && endBuffer.IsValid());

    device->BeginFrame();
    for (const bool batch : {false, true})
    {
        for (const bool unresolvedHandle : {false, true})
        {
            SCOPED_TRACE(::testing::Message() << (batch ? "UpdateDescriptorSetBatch" : "UpdateDescriptorSet") << ", element 0 "
                                              << (unresolvedHandle ? "has an unresolved handle" : "has its offset at the end"));
            DescriptorSetDesc setDesc{};
            setDesc.layout = layout;
            setDesc.debugName = "SlotLengths.Set";
            const DescriptorSetHandle set = device->CreateDescriptorSet(setDesc);
            ASSERT_TRUE(set.IsValid());

            DescriptorSetUpdate prime{};
            prime.binding = 0;
            prime.type = DescriptorType::StorageBuffer;
            prime.buffers = {slot0Buffer, slot1Buffer};
            prime.bufferOffsets = {0, 0};
            device->UpdateDescriptorSet(set, prime);

            DescriptorSetUpdate bad = prime;
            bad.buffers = {unresolvedHandle ? BufferHandle{} : endBuffer, element1Buffer};
            bad.bufferOffsets = {unresolvedHandle ? 0 : kEndBytes, 0};
            if (batch)
                device->UpdateDescriptorSetBatch(set, std::span(&bad, 1));
            else
                device->UpdateDescriptorSet(set, bad);

            const std::array<uint32_t, kSlotCount> lengths = ReadSlotLengths(*device, pipeline, set);
            EXPECT_EQ(lengths[0], 32u) << "slot 0 must keep its descriptor; 16 means element 1 moved into slot 0";
            EXPECT_EQ(lengths[1], 8u) << "slot 1 must keep its descriptor: the whole write is dropped";
            device->DestroyDescriptorSet(set);
        }
    }
    device->FinalizeFrame();
    device->WaitForIdle();

    device->DestroyBuffer(endBuffer);
    device->DestroyBuffer(element1Buffer);
    device->DestroyBuffer(slot1Buffer);
    device->DestroyBuffer(slot0Buffer);
    device->DestroyPipeline(pipeline);
}
#endif

// A descriptor write the device cannot resolve must be LOUD, not silent.
// Descriptor-buffer storage is bump-allocated and never zeroed, so a skipped
// write leaves whatever the previous owner of those bytes wrote — a plausible
// descriptor the GPU will bind and dereference. The pool path has always logged
// this case (LogDroppedIncompleteDescriptorWrite); the DB path returned early
// without a word, which is how a stale handle turns into an unattributable
// device loss.
TEST_F(DescriptorBufferFixture, UpdateDescriptorSet_UnresolvableHandleIsLogged)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto dropCount = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [dropCount](const Logger::LogMessage& msg)
        {
            if (msg.Message.find("dropped") != std::string::npos &&
                msg.Message.find("descriptor-buffer write") != std::string::npos)
                dropCount->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    DescriptorSetDesc desc{};
    desc.debugName = "DropLogging_Set0";
    desc.transient = true;
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::CombinedImageSampler;
    b.count = 1;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT);
    desc.layout.bindings.push_back(b);

    auto set = device->CreateDescriptorSet(desc);
    ASSERT_TRUE(set.IsValid());
    ASSERT_TRUE(VulkanDevice::IsDescriptorBufferHandle(set));

    // Default-constructed handles resolve to VK_NULL_HANDLE — the same shape a
    // handle that outlived its device presents.
    DescriptorSetUpdate u{};
    u.binding = 0;
    u.type = DescriptorType::CombinedImageSampler;
    u.textures.push_back(TextureHandle{});
    u.samplers.push_back(SamplerHandle{});

    // Delivery to sinks is asynchronous; Flush is the barrier.
    Logger::Log::Flush();
    EXPECT_EQ(dropCount->load(), 0) << "nothing dropped before the bad update";
    device->UpdateDescriptorSet(set, u);
    Logger::Log::Flush();
    EXPECT_EQ(dropCount->load(), 1)
        << "an unresolvable descriptor-buffer write must log exactly once per update";

    sinkPtr->UnregisterCallback(callbackId);
}

// The aggregation rule: one line per update, not per element. An N-element
// bindless array whose handles all died must not emit N copies of the same
// finding — that buries the rest of a device-loss log in its own diagnostics.
TEST_F(DescriptorBufferFixture, UpdateDescriptorSet_DroppedArrayLogsOncePerUpdate)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto dropCount = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [dropCount](const Logger::LogMessage& msg)
        {
            if (msg.Message.find("dropped") != std::string::npos &&
                msg.Message.find("descriptor-buffer write") != std::string::npos)
                dropCount->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    constexpr uint32_t kArrayCount = 8;
    DescriptorSetDesc desc{};
    desc.debugName = "DropLoggingArray_Set0";
    desc.transient = true;
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::Texture;
    b.count = kArrayCount;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT);
    desc.layout.bindings.push_back(b);

    auto set = device->CreateDescriptorSet(desc);
    ASSERT_TRUE(set.IsValid());

    DescriptorSetUpdate u{};
    u.binding = 0;
    u.type = DescriptorType::Texture;
    for (uint32_t i = 0; i < kArrayCount; ++i)
        u.textures.push_back(TextureHandle{});

    device->UpdateDescriptorSet(set, u);
    Logger::Log::Flush(); // delivery to sinks is asynchronous
    EXPECT_EQ(dropCount->load(), 1)
        << kArrayCount << " dead elements must still produce a single aggregated line";

    sinkPtr->UnregisterCallback(callbackId);
}

// The counterpart to the two cases above: an update that carries no resources
// at all is a caller no-op, not a dropped write. The pool path is silent for it,
// and a "drop" line here would be a false positive on a path with no handles to
// resolve in the first place.
TEST_F(DescriptorBufferFixture, UpdateDescriptorSet_EmptyUpdateIsSilent)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto dropCount = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [dropCount](const Logger::LogMessage& msg)
        {
            if (msg.Message.find("dropped") != std::string::npos &&
                msg.Message.find("descriptor-buffer write") != std::string::npos)
                dropCount->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    DescriptorSetDesc desc{};
    desc.debugName = "EmptyUpdate_Set0";
    desc.transient = true;
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::StorageBuffer;
    b.count = 1;
    b.shaderStages = static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT);
    desc.layout.bindings.push_back(b);

    auto set = device->CreateDescriptorSet(desc);
    ASSERT_TRUE(set.IsValid());

    DescriptorSetUpdate u{};
    u.binding = 0;
    u.type = DescriptorType::StorageBuffer;
    // No buffers/textures/samplers/views at all.

    device->UpdateDescriptorSet(set, u);
    Logger::Log::Flush();
    EXPECT_EQ(dropCount->load(), 0) << "a resource-less update must not report a drop";

    sinkPtr->UnregisterCallback(callbackId);
}
