#pragma once

// A device with no driver behind it, for count tests of the render graph's record path. Every
// heap request in a process that has only this device is the engine's: a real driver can share
// the hooked operator new (MoltenVK does) and then falls in every count window.

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace GameEngine::Rendering::RenderGraph::Test
{

/// Accepts every call and records nothing. It reports supportsPassRecordingOnWorkers, gives each
/// texture and buffer a new handle, and makes a submit succeed. After the render graph has made
/// its lists and resources, a frame asks this device for no memory.
class RecordStubDevice final : public IDevice
{
  public:
    RecordStubDevice() { m_Capabilities.supportsPassRecordingOnWorkers = true; }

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
    BufferHandle CreateBuffer(const BufferDesc&) override { return BufferHandle(++m_LastHandle); }
    TextureHandle CreateTexture(const TextureDesc&) override { return TextureHandle(++m_LastHandle); }
    SamplerHandle CreateSampler(const SamplerDesc&) override { return SamplerHandle(++m_LastHandle); }
    PipelineHandle CreateConcreteGraphicsPipeline(const GraphicsPipelineDesc&, const PipelineFormatKey&) override
    {
        return {};
    }
    PipelineHandle CreateConcreteComputePipeline(const ComputePipelineDesc&) override { return {}; }
    void DestroyBuffer(BufferHandle) override {}
    void DestroyTexture(TextureHandle) override {}
    void DestroySampler(SamplerHandle) override {}
    void DestroyPipeline(PipelineHandle) override {}
    void* MapBuffer(BufferHandle) override { return MapPending ? nullptr : m_MappedBytes.data(); }
    void UnmapBuffer(BufferHandle) override {}
    void UpdateBuffer(BufferHandle, size_t, size_t, const void*) override {}
    std::unique_ptr<CommandList> CreateCommandList(QueueType) override { return std::make_unique<Commands>(*this); }
    void ExecuteCommandLists(const std::vector<CommandList*>&) override {}
    bool QueueSubmit(QueueType, const std::vector<CommandList*>&,
                     const std::vector<std::pair<SemaphoreHandle, uint64_t>>&,
                     const std::vector<std::pair<SemaphoreHandle, uint64_t>>&) override
    {
        return true;
    }
    uint64_t LastTimelineWait = 0;
    bool WaitTimelineSemaphoreValue(SemaphoreHandle, uint64_t value, uint64_t) override
    {
        LastTimelineWait = value;
        return true;
    }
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
        return DescriptorSetHandle(++m_LastHandle);
    }
    void UpdateDescriptorSet(DescriptorSetHandle, const DescriptorSetUpdate&) override {}
    void DestroyDescriptorSet(DescriptorSetHandle) override {}
    bool IsTextureFormatSupported(TextureFormat, uint32_t) const override { return true; }
    uint64_t GetDeviceRebuildGeneration() const override { return RebuildGeneration; }
    bool GetTimelineSemaphoreValue(SemaphoreHandle, uint64_t& outValue) const override
    {
        if (!TimelineReadable)
            return false;
        outValue = TimelineValue;
        return true;
    }

    // A test raises it to act as an in-place device rebuild.
    uint64_t RebuildGeneration = 0;
    // A test sets these to act as a GPU timeline that the device can read, at TimelineValue.
    bool TimelineReadable = false;
    uint64_t TimelineValue = 0;
    // A test sets it to act as a map that is not done yet: MapBuffer answers null, as WebGPU does.
    bool MapPending = false;
    // The attachment clears of the render passes that this device's lists began.
    std::atomic<uint32_t> ClearsRecorded{0};

  private:
    // A command list that records nothing but counts the clears of its render passes.
    class Commands final : public CommandList
    {
      public:
        explicit Commands(RecordStubDevice& device) : m_Device(&device) {}
        void Begin() override {}
        void End() override {}
        void SetPipeline(PipelineHandle) override {}
        void SetVertexBuffer(BufferHandle, uint32_t) override {}
        void SetIndexBuffer(BufferHandle, IndexType) override {}
        void SetConstants(uint32_t, size_t, const void*) override {}
        void SetConstants(uint32_t, uint32_t, size_t, const void*) override {}
        bool SetPushConstantsByName(const char*, const void*, size_t, uint32_t) override { return false; }
        bool SetPushConstantsById(uint32_t, const void*, size_t, uint32_t) override { return false; }
        void BindDescriptorSet(uint32_t, DescriptorSetHandle, PipelineHandle) override {}
        void Draw(uint32_t, uint32_t) override {}
        void DrawIndexed(uint32_t, uint32_t) override {}
        void DrawMeshTasks(uint32_t) override {}
        void DrawIndirect(BufferHandle, uint32_t, uint32_t) override {}
        void DrawIndexedIndirect(BufferHandle, uint32_t, uint32_t) override {}
        void DrawIndexedIndirectCount(BufferHandle, BufferHandle, uint32_t, uint32_t, size_t, size_t) override {}
        void Dispatch(uint32_t, uint32_t, uint32_t) override {}
        void DispatchIndirect(BufferHandle, size_t) override {}
        void CopyBuffer(BufferHandle, BufferHandle, size_t, size_t, size_t) override {}
        void CopyTexture(TextureHandle, TextureHandle) override {}
        void CopyTextureLayer(TextureHandle, uint32_t, TextureHandle, uint32_t) override {}
        void FillBuffer(BufferHandle, size_t, size_t, uint32_t) override {}
        void CopyTextureToBuffer(TextureHandle, BufferHandle, uint32_t, uint32_t, uint32_t, uint32_t, size_t,
                                 size_t) override
        {
        }
        void CopyTextureSubresourceToBuffer(TextureHandle, uint32_t, uint32_t, BufferHandle, uint32_t, uint32_t,
                                            uint32_t, uint32_t, size_t, size_t, uint32_t, size_t) override
        {
        }
        void ClearColorImageSubresource(TextureHandle, uint32_t, uint32_t, const ColorLinear&) override {}
        void CopyBufferToTextureSubresource(BufferHandle, TextureHandle, uint32_t, uint32_t, uint32_t, uint32_t,
                                            size_t, size_t, uint32_t, size_t, uint32_t, uint32_t,
                                            ResourceState) override
        {
        }
        void BlitImageMip(TextureHandle, uint32_t, uint32_t, uint32_t) override {}
        void BeginRenderPass(const RenderPassDesc& desc) override
        {
            uint32_t clears = 0;
            for (uint32_t slot = 0; slot < desc.colorTargetCount; ++slot)
                clears += desc.colorLoadOp[slot] == RenderPassDesc::LoadOp::Clear ? 1u : 0u;
            if (desc.depthTarget.IsValid() && desc.depthLoadOp == RenderPassDesc::LoadOp::Clear)
                ++clears;
            m_Device->ClearsRecorded += clears;
        }
        void EndRenderPass() override {}
        void SetViewport(float, float, float, float) override {}
        void SetScissor(uint32_t, uint32_t, uint32_t, uint32_t) override {}
        void SetDepthBounds(float, float) override {}
        void Barrier(const ResourceBarrier&) override {}
        void BarrierBatch(const std::vector<ResourceBarrier>&) override {}
        void BeginEvent(const char*) override {}
        void EndEvent() override {}
        void SetMarker(const char*) override {}
        void GetTextureSize(TextureHandle, uint32_t& outWidth, uint32_t& outHeight) override
        {
            outWidth = 0;
            outHeight = 0;
        }

      private:
        RecordStubDevice* m_Device = nullptr;
    };

    // The bytes that every mapped buffer points at: the upload ring maps its buffers once.
    static constexpr size_t kMappedByteCount = 64 * 1024;

    RenderingDeviceCapabilities m_Capabilities{};
    std::vector<std::byte> m_MappedBytes = std::vector<std::byte>(kMappedByteCount);
    uint64_t m_LastHandle = 0;
};

} // namespace GameEngine::Rendering::RenderGraph::Test
