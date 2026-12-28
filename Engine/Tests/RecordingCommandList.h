#pragma once

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace GameEngine::Tests
{

struct RecordedVertexBind
{
    Rendering::BufferHandle Buffer{};
    uint32_t Slot = 0u;
};

// The policy limit of RenderingDeviceCapabilities::maxPushConstantBytes.
inline constexpr size_t kRecordedPushConstantBytes = 128u;

struct RecordedDispatch
{
    uint32_t X = 0u;
    uint32_t Y = 0u;
    uint32_t Z = 0u;
    // What SetConstants last wrote to slot 0 of the list. The setters by range name or id are not in it.
    std::array<std::byte, kRecordedPushConstantBytes> PushConstants{};

    template <typename T>
    T ReadPushConstants() const
    {
        static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= kRecordedPushConstantBytes);
        T constants{};
        std::memcpy(&constants, PushConstants.data(), sizeof(T));
        return constants;
    }
};

/// One storage-buffer binding that a descriptor set update sent: its range is 0 when the update gave none.
struct RecordedStorageBinding
{
    uint32_t Binding = 0u;
    Rendering::BufferHandle Buffer{};
    size_t Offset = 0u;
    size_t Range = 0u;
};

/// The barriers of one Barrier or BarrierBatch call and the list that recorded them.
struct RecordedBarrierBatch
{
    const Rendering::CommandList* List = nullptr;
    std::vector<Rendering::ResourceBarrier> Barriers;
    uint32_t DispatchesBefore = 0u; // the dispatches that the list recorded before the call
};

/// What a RecordingCommandList and a RecordingVulkanDevice saw since the last Clear.
/// Several threads can record barriers and submit at the same time; the other entries
/// come from one thread.
struct FrameRecordLog
{
    std::vector<RecordedVertexBind> VertexBinds;
    std::vector<Rendering::BufferHandle> IndexBinds;
    std::vector<RecordedDispatch> Dispatches;
    std::vector<RecordedStorageBinding> StorageBindings;
    uint32_t DrawCalls = 0u;
    // Under Mutex: barrier calls in record order, and the lists of each QueueSubmit in array order.
    std::vector<RecordedBarrierBatch> BarrierBatches;
    std::vector<std::vector<const Rendering::CommandList*>> Submissions;
    std::mutex Mutex;

    void Clear()
    {
        VertexBinds.clear();
        IndexBinds.clear();
        Dispatches.clear();
        StorageBindings.clear();
        DrawCalls = 0u;
        std::lock_guard<std::mutex> lock(Mutex);
        BarrierBatches.clear();
        Submissions.clear();
    }

    void AddBarriers(const Rendering::CommandList* list, std::span<const Rendering::ResourceBarrier> barriers,
                     uint32_t dispatchesBefore)
    {
        std::lock_guard<std::mutex> lock(Mutex);
        BarrierBatches.push_back({list, {barriers.begin(), barriers.end()}, dispatchesBefore});
    }

    void AddSubmission(const std::vector<Rendering::CommandList*>& lists)
    {
        std::lock_guard<std::mutex> lock(Mutex);
        Submissions.emplace_back(lists.begin(), lists.end());
    }

    uint32_t CountSlot(uint32_t slot) const
    {
        return static_cast<uint32_t>(std::count_if(
            VertexBinds.begin(), VertexBinds.end(),
            [slot](const RecordedVertexBind& entry) { return entry.Slot == slot; }));
    }

    uint32_t CountBinding(uint32_t slot, Rendering::BufferHandle buffer) const
    {
        return static_cast<uint32_t>(std::count_if(
            VertexBinds.begin(), VertexBinds.end(),
            [slot, buffer](const RecordedVertexBind& entry)
            { return entry.Slot == slot && entry.Buffer == buffer; }));
    }

    uint32_t CountIndexBind(Rendering::BufferHandle buffer) const
    {
        return static_cast<uint32_t>(std::count(IndexBinds.begin(), IndexBinds.end(), buffer));
    }
};

/// Transparent wrapper over a CommandList that logs vertex-buffer binds, indexed draw calls and
/// dispatches while forwarding every command unchanged.
class RecordingCommandList final : public Rendering::CommandList
{
  public:
    RecordingCommandList(std::unique_ptr<Rendering::CommandList> inner, FrameRecordLog* log)
        : m_Inner(std::move(inner))
        , m_Log(log)
    {
    }

    Rendering::CommandList* Inner() const { return m_Inner.get(); }

    void Begin() override { m_Inner->Begin(); }
    void End() override { m_Inner->End(); }
    void SetPipeline(Rendering::PipelineHandle pipeline) override { m_Inner->SetPipeline(pipeline); }

    void SetVertexBuffer(Rendering::BufferHandle buffer, uint32_t slot = 0) override
    {
        if (m_Log != nullptr)
            m_Log->VertexBinds.push_back({buffer, slot});
        m_Inner->SetVertexBuffer(buffer, slot);
    }

    void SetIndexBuffer(Rendering::BufferHandle buffer,
                        Rendering::IndexType indexType = Rendering::IndexType::Uint16) override
    {
        if (m_Log != nullptr)
            m_Log->IndexBinds.push_back(buffer);
        m_Inner->SetIndexBuffer(buffer, indexType);
    }

    void SetConstants(uint32_t slot, size_t size, const void* data) override
    {
        StorePushConstants(slot, 0u, size, data);
        m_Inner->SetConstants(slot, size, data);
    }

    void SetConstants(uint32_t slot, uint32_t offset, size_t size, const void* data) override
    {
        StorePushConstants(slot, offset, size, data);
        m_Inner->SetConstants(slot, offset, size, data);
    }

    bool SetPushConstantsByName(const char* rangeName, const void* data, size_t size,
                                uint32_t offset = 0) override
    {
        return m_Inner->SetPushConstantsByName(rangeName, data, size, offset);
    }

    bool SetPushConstantsById(uint32_t rangeId, const void* data, size_t size,
                              uint32_t offset = 0) override
    {
        return m_Inner->SetPushConstantsById(rangeId, data, size, offset);
    }

    void BindDescriptorSet(uint32_t set, Rendering::DescriptorSetHandle descriptorSet,
                           Rendering::PipelineHandle pipeline) override
    {
        m_Inner->BindDescriptorSet(set, descriptorSet, pipeline);
    }

    void BindDescriptorBuffers(const DescriptorBufferBinding* bindings, uint32_t count) override
    {
        m_Inner->BindDescriptorBuffers(bindings, count);
    }

    void SetDescriptorBufferOffsets(Rendering::PipelineHandle pipeline, uint32_t firstSet,
                                    const uint32_t* bufferIndices, const uint64_t* offsets,
                                    uint32_t setCount) override
    {
        m_Inner->SetDescriptorBufferOffsets(pipeline, firstSet, bufferIndices, offsets, setCount);
    }

    void Draw(uint32_t vertexCount, uint32_t instanceCount = 1) override
    {
        m_Inner->Draw(vertexCount, instanceCount);
    }

    void DrawIndexed(uint32_t indexCount, uint32_t instanceCount = 1) override
    {
        if (m_Log != nullptr)
            ++m_Log->DrawCalls;
        m_Inner->DrawIndexed(indexCount, instanceCount);
    }

    void DrawMeshTasks(uint32_t taskCount) override { m_Inner->DrawMeshTasks(taskCount); }

    void Draw(uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex,
              uint32_t firstInstance = 0) override
    {
        m_Inner->Draw(vertexCount, instanceCount, firstVertex, firstInstance);
    }

    void DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex,
                     int32_t vertexOffset, uint32_t firstInstance = 0) override
    {
        if (m_Log != nullptr)
            ++m_Log->DrawCalls;
        m_Inner->DrawIndexed(indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
    }

    void DrawIndirect(Rendering::BufferHandle commandBuffer, uint32_t drawCount, uint32_t stride) override
    {
        m_Inner->DrawIndirect(commandBuffer, drawCount, stride);
    }

    void DrawIndexedIndirect(Rendering::BufferHandle commandBuffer, uint32_t drawCount, uint32_t stride) override
    {
        m_Inner->DrawIndexedIndirect(commandBuffer, drawCount, stride);
    }

    void DrawIndexedIndirectCount(Rendering::BufferHandle commandBuffer, Rendering::BufferHandle countBuffer,
                                  uint32_t maxDrawCount, uint32_t stride,
                                  size_t commandBufferOffset = 0,
                                  size_t countBufferOffset = 0) override
    {
        if (m_Log != nullptr)
            ++m_Log->DrawCalls;
        m_Inner->DrawIndexedIndirectCount(commandBuffer, countBuffer, maxDrawCount, stride,
                                          commandBufferOffset, countBufferOffset);
    }

    void Dispatch(uint32_t x, uint32_t y = 1, uint32_t z = 1) override
    {
        if (m_Log != nullptr)
            m_Log->Dispatches.push_back({x, y, z, m_PushConstants});
        ++m_Dispatches;
        m_Inner->Dispatch(x, y, z);
    }

    void DispatchIndirect(Rendering::BufferHandle argsBuffer, size_t argsOffsetBytes = 0) override
    {
        ++m_Dispatches;
        m_Inner->DispatchIndirect(argsBuffer, argsOffsetBytes);
    }

    void CopyBuffer(Rendering::BufferHandle src, Rendering::BufferHandle dst, size_t size,
                    size_t srcOffset = 0, size_t dstOffset = 0) override
    {
        m_Inner->CopyBuffer(src, dst, size, srcOffset, dstOffset);
    }

    void CopyTexture(Rendering::TextureHandle src, Rendering::TextureHandle dst) override
    {
        m_Inner->CopyTexture(src, dst);
    }

    void CopyTextureLayer(Rendering::TextureHandle src, uint32_t srcLayer, Rendering::TextureHandle dst,
                          uint32_t dstLayer) override
    {
        m_Inner->CopyTextureLayer(src, srcLayer, dst, dstLayer);
    }

    void FillBuffer(Rendering::BufferHandle dst, size_t offset, size_t size, uint32_t value) override
    {
        m_Inner->FillBuffer(dst, offset, size, value);
    }

    void CopyTextureToBuffer(Rendering::TextureHandle srcTexture, Rendering::BufferHandle dstBuffer,
                             uint32_t width, uint32_t height, uint32_t srcX = 0, uint32_t srcY = 0,
                             size_t dstOffsetBytes = 0, size_t dstRowPitchBytes = 0) override
    {
        m_Inner->CopyTextureToBuffer(srcTexture, dstBuffer, width, height, srcX, srcY,
                                     dstOffsetBytes, dstRowPitchBytes);
    }

    void CopyTextureSubresourceToBuffer(Rendering::TextureHandle srcTexture, uint32_t mip, uint32_t layer,
                                        Rendering::BufferHandle dstBuffer, uint32_t width, uint32_t height,
                                        uint32_t srcX = 0, uint32_t srcY = 0,
                                        size_t dstOffsetBytes = 0, size_t dstRowPitchBytes = 0,
                                        uint32_t depth = 1, size_t dstSlicePitchBytes = 0) override
    {
        m_Inner->CopyTextureSubresourceToBuffer(srcTexture, mip, layer, dstBuffer, width, height,
                                                srcX, srcY, dstOffsetBytes, dstRowPitchBytes,
                                                depth, dstSlicePitchBytes);
    }

    void ClearColorImageSubresource(Rendering::TextureHandle texture, uint32_t mip, uint32_t layer,
                                    const ColorLinear& color) override
    {
        m_Inner->ClearColorImageSubresource(texture, mip, layer, color);
    }

    void CopyBufferToTextureSubresource(Rendering::BufferHandle srcBuffer, Rendering::TextureHandle dstTexture,
                                        uint32_t mip, uint32_t layer, uint32_t width, uint32_t height,
                                        size_t srcOffsetBytes = 0, size_t srcRowPitchBytes = 0,
                                        uint32_t depth = 1, size_t srcSlicePitchBytes = 0,
                                        uint32_t dstX = 0, uint32_t dstY = 0,
                                        Rendering::ResourceState currentState =
                                            Rendering::ResourceState::Undefined) override
    {
        m_Inner->CopyBufferToTextureSubresource(srcBuffer, dstTexture, mip, layer, width, height,
                                                srcOffsetBytes, srcRowPitchBytes, depth,
                                                srcSlicePitchBytes, dstX, dstY, currentState);
    }

    void BlitImageMip(Rendering::TextureHandle texture, uint32_t srcMip, uint32_t dstMip,
                      uint32_t layer = 0) override
    {
        m_Inner->BlitImageMip(texture, srcMip, dstMip, layer);
    }

    void BeginRenderPass(const Rendering::RenderPassDesc& desc) override { m_Inner->BeginRenderPass(desc); }
    void EndRenderPass() override { m_Inner->EndRenderPass(); }

    void SetViewport(float x, float y, float width, float height) override
    {
        m_Inner->SetViewport(x, y, width, height);
    }

    void SetScissor(uint32_t x, uint32_t y, uint32_t width, uint32_t height) override
    {
        m_Inner->SetScissor(x, y, width, height);
    }

    void SetDepthBounds(float minDepth, float maxDepth) override
    {
        m_Inner->SetDepthBounds(minDepth, maxDepth);
    }

    void Barrier(const Rendering::ResourceBarrier& barrier) override
    {
        if (m_Log != nullptr)
            m_Log->AddBarriers(this, std::span<const Rendering::ResourceBarrier>(&barrier, 1), m_Dispatches);
        m_Inner->Barrier(barrier);
    }

    void BarrierBatch(const std::vector<Rendering::ResourceBarrier>& barriers) override
    {
        if (m_Log != nullptr)
            m_Log->AddBarriers(this, barriers, m_Dispatches);
        m_Inner->BarrierBatch(barriers);
    }

    void RecordStateAfterBarriers(const std::vector<Rendering::ResourceBarrier>& barriers) override
    {
        m_Inner->RecordStateAfterBarriers(barriers);
    }

    void InheritLayoutRecord(const Rendering::CommandList& previous) override
    {
        m_Inner->InheritLayoutRecord(*Unwrap(&previous));
    }

    void BeginEvent(const char* name) override { m_Inner->BeginEvent(name); }
    void EndEvent() override { m_Inner->EndEvent(); }
    void SetMarker(const char* name) override { m_Inner->SetMarker(name); }

    void GetTextureSize(Rendering::TextureHandle texture, uint32_t& outWidth, uint32_t& outHeight) override
    {
        m_Inner->GetTextureSize(texture, outWidth, outHeight);
    }

    static Rendering::CommandList* Unwrap(Rendering::CommandList* commandList)
    {
        auto* recording = dynamic_cast<RecordingCommandList*>(commandList);
        return recording != nullptr ? recording->Inner() : commandList;
    }

    static const Rendering::CommandList* Unwrap(const Rendering::CommandList* commandList)
    {
        const auto* recording = dynamic_cast<const RecordingCommandList*>(commandList);
        return recording != nullptr ? recording->Inner() : commandList;
    }

  private:
    void StorePushConstants(uint32_t slot, size_t offset, size_t size, const void* data)
    {
        if (slot == 0u && data != nullptr && offset + size <= m_PushConstants.size())
            std::memcpy(m_PushConstants.data() + offset, data, size);
    }

    std::unique_ptr<Rendering::CommandList> m_Inner;
    FrameRecordLog* m_Log = nullptr;
    uint32_t m_Dispatches = 0u;
    std::array<std::byte, kRecordedPushConstantBytes> m_PushConstants{};
};

} // namespace GameEngine::Tests
