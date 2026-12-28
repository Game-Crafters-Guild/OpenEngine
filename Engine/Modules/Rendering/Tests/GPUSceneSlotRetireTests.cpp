// GPUScene on a stub device that records the buffers it destroys. The passes of a frame read the instance
// buffer that the frame imported until the frame is recorded and complete on the GPU.

#include <gtest/gtest.h>

#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RetiredBufferQueue.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{

// Gives each buffer a new handle and records each destroy. The test sets the device frame index.
class SlotRetireStubDevice final : public IDevice
{
  public:
    static constexpr uint32_t kFramesInFlight = 3u;

    SlotRetireStubDevice()
    {
        m_Capabilities.maxComputeWorkGroupCountX = 65535u;
        m_Capabilities.maxDrawIndirectCount = 1u << 30;
        // A destroy inside a counted frame must not count the record's own growth.
        m_Destroyed.reserve(64u);
    }

    void SetFrameIndex(uint32_t frameIndex) { m_FrameIndex = frameIndex; }
    // While set, every buffer creation fails as it does when the device is out of memory.
    void SetFailsBufferCreation(bool fails) { m_FailsBufferCreation = fails; }
    bool WasDestroyed(BufferHandle buffer) const
    {
        return std::find(m_Destroyed.begin(), m_Destroyed.end(), buffer) != m_Destroyed.end();
    }

    bool Initialize(const DeviceDesc&) override { return true; }
    void Shutdown() override {}
    const RenderingDeviceCapabilities& GetCapabilities() const override { return m_Capabilities; }
    GraphicsAPI GetAPI() const override { return GraphicsAPI::Vulkan; }
    uint32_t GetFramesInFlight() const override { return kFramesInFlight; }
    uint32_t GetFrameIndex() const override { return m_FrameIndex; }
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
    BufferHandle CreateBuffer(const BufferDesc&) override
    {
        return m_FailsBufferCreation ? BufferHandle{} : BufferHandle(m_NextBufferId++);
    }
    TextureHandle CreateTexture(const TextureDesc&) override { return {}; }
    SamplerHandle CreateSampler(const SamplerDesc&) override { return {}; }
    PipelineHandle CreateConcreteGraphicsPipeline(const GraphicsPipelineDesc&, const PipelineFormatKey&) override
    {
        return {};
    }
    PipelineHandle CreateConcreteComputePipeline(const ComputePipelineDesc&) override { return {}; }
    void DestroyBuffer(BufferHandle buffer) override { m_Destroyed.push_back(buffer); }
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
    DescriptorSetHandle CreateDescriptorSet(const DescriptorSetDesc&) override { return {}; }
    void UpdateDescriptorSet(DescriptorSetHandle, const DescriptorSetUpdate&) override {}
    void DestroyDescriptorSet(DescriptorSetHandle) override {}
    bool IsTextureFormatSupported(TextureFormat, uint32_t) const override { return false; }

  private:
    RenderingDeviceCapabilities m_Capabilities{};
    uint64_t m_NextBufferId = 1;
    uint32_t m_FrameIndex = 0;
    bool m_FailsBufferCreation = false;
    std::vector<BufferHandle> m_Destroyed;
};

// Counts the error lines that contain a marker, from construction until destruction. The destructor puts the
// console back: a binary left with no sink is silent.
class CapturedErrorLines
{
  public:
    explicit CapturedErrorLines(std::string marker)
        : m_State(std::make_shared<State>())
    {
        m_State->Marker = std::move(marker);
        Logger::Log::Initialize({Logger::LogLevel::Info});
        auto sink = std::make_unique<Logger::CallbackSink>();
        sink->RegisterCallback(
            [state = m_State](const Logger::LogMessage& message)
            {
                if (message.Level != Logger::LogLevel::Error || message.Message.find(state->Marker) == std::string::npos)
                    return;
                std::lock_guard<std::mutex> lock(state->Mutex);
                ++state->Count;
            });
        Logger::Log::AddSink(std::move(sink));
    }

    ~CapturedErrorLines()
    {
        Logger::Log::ClearSinks();
        Logger::Log::Initialize({Logger::LogLevel::Info});
    }

    CapturedErrorLines(const CapturedErrorLines&) = delete;
    CapturedErrorLines& operator=(const CapturedErrorLines&) = delete;

    uint32_t Count()
    {
        Logger::Log::Flush();
        std::lock_guard<std::mutex> lock(m_State->Mutex);
        return m_State->Count;
    }

  private:
    struct State
    {
        std::string Marker;
        std::mutex Mutex;
        uint32_t Count = 0;
    };
    std::shared_ptr<State> m_State;
};

} // namespace

// A world that extracts after the frame's first flush (a thumbnail lane, a second view) adds a row past the
// slot's capacity, and a per-view flush later in the same frame grows the slot. The passes that the frame
// declared before that flush still bind the buffer they imported.
TEST(GPUSceneSlotRetire, AFlushLaterInTheFrameKeepsTheInstanceBufferThatTheFrameImported)
{
    SlotRetireStubDevice device;
    GPUScene scene(&device);
    ASSERT_TRUE(scene.Initialize(1u << 20, 16u, /*cullsOnGpu=*/false));
    const uint32_t capacity = scene.GetInstanceCapacity();
    ASSERT_GT(capacity, 0u);
    const GPUInstance row{};
    for (uint32_t i = 0; i < capacity; ++i)
        ASSERT_NE(scene.AddInstance(row), GPUScene::kInvalidInstanceIndex);

    // The frame's first flush fills the slot, and the frame imports its buffer.
    scene.BeginFrame();
    ASSERT_EQ(scene.GetInstanceCapacity(), capacity);
    const BufferHandle imported = scene.GetInstanceBuffer();
    ASSERT_TRUE(imported.IsValid());

    // A row arrives after the import, and a per-view flush of the same frame uploads it.
    ASSERT_NE(scene.AddInstance(row), GPUScene::kInvalidInstanceIndex);
    scene.FlushGPUBuffers();
    EXPECT_GT(scene.GetInstanceCapacity(), capacity) << "the flush did not grow the slot";
    EXPECT_FALSE(device.WasDestroyed(imported))
        << "the flush destroyed the instance buffer that the frame imported before the flush";

    // The replaced buffer lives until frame kFrames and is freed in it. A second world advances the frame slot in
    // each device frame, and that does not count a frame. Frames 1 and 2 grow their own slots; from frame 3 on no
    // slot grows, and a frame that counts down or frees a retired buffer allocates nothing.
    constexpr uint32_t kFirstWarmFrame = SlotRetireStubDevice::kFramesInFlight;
    uint64_t warmFrameAllocations = 0;
    for (uint32_t frame = 1; frame <= RetiredBufferQueue::kFrames; ++frame)
    {
        device.SetFrameIndex(frame);
        if (frame < kFirstWarmFrame)
        {
            scene.BeginFrame();
        }
        else
        {
            const GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::ThisThread);
            scene.BeginFrame();
            warmFrameAllocations += allocations.Count();
        }
        scene.AdvanceFrameSlot();
        EXPECT_EQ(device.WasDestroyed(imported), frame == RetiredBufferQueue::kFrames)
            << "the replaced instance buffer must live until frame kFrames and go in it; frame " << frame;
    }
    EXPECT_EQ(warmFrameAllocations, 0u) << "a warm frame allocated while it counted down the retired buffers";
}

// A growth that the device cannot allocate leaves the slot dirty at its old capacity with one error line. The
// slot's next upload tries again, and the rows reach the GPU once the memory is back.
TEST(GPUSceneSlotRetire, AGrowthThatCannotAllocateTriesAgainAtTheSlotsNextUpload)
{
    SlotRetireStubDevice device;
    GPUScene scene(&device);
    ASSERT_TRUE(scene.Initialize(1u << 20, 16u, /*cullsOnGpu=*/false));
    const uint32_t capacity = scene.GetInstanceCapacity();
    const GPUInstance row{};
    for (uint32_t i = 0; i <= capacity; ++i)
        ASSERT_NE(scene.AddInstance(row), GPUScene::kInvalidInstanceIndex);

    CapturedErrorLines errors("could not allocate frame slot");
    device.SetFailsBufferCreation(true);
    scene.BeginFrame();
    EXPECT_EQ(scene.GetInstanceCapacity(), capacity) << "the slot took a capacity that it could not allocate";
    EXPECT_TRUE(scene.IsDirty()) << "the slot reads as uploaded with no buffers to hold its rows";

    // The same slot one ring later: the growth fails again, with no second error line.
    device.SetFrameIndex(SlotRetireStubDevice::kFramesInFlight);
    scene.BeginFrame();
    EXPECT_TRUE(scene.IsDirty());
    EXPECT_EQ(errors.Count(), 1u);

    device.SetFailsBufferCreation(false);
    device.SetFrameIndex(2u * SlotRetireStubDevice::kFramesInFlight);
    scene.BeginFrame();
    EXPECT_GT(scene.GetInstanceCapacity(), capacity) << "the slot did not try the growth again";
    EXPECT_TRUE(scene.GetInstanceBuffer().IsValid());
    EXPECT_FALSE(scene.IsDirty()) << "the grown slot did not upload its rows";
}
