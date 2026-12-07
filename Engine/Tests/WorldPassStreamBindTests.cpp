// Pins that the world, forward command, and depth passes bind only the vertex
// streams each draw's pipeline layout declares, using CollectOptionalStreamBinds
// for optional streams and deduplicating consecutive binds across all 14 slots.

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "ScopedCompatShaderProfile.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "Tests/ScopedEnvVar.h"

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

namespace
{

constexpr uint32_t kTargetDimension = 32u;
constexpr uint64_t kWorldId = 19u;
constexpr int kMaxWarmFrames = 12;

BufferHandle MakeTestBufferHandle(uint32_t rawIndex)
{
    return BufferHandle(rawIndex, 1u);
}

template <class Binds>
concept CanViewOptionalStreams = requires(Binds&& binds) { std::forward<Binds>(binds).View(); };

// View() of a temporary does not compile; View() of a named object does.
static_assert(CanViewOptionalStreams<const OptionalStreamBinds&> && CanViewOptionalStreams<OptionalStreamBinds&>);
static_assert(!CanViewOptionalStreams<OptionalStreamBinds> && !CanViewOptionalStreams<OptionalStreamBinds&&> &&
              !CanViewOptionalStreams<const OptionalStreamBinds&&>);

// Verifies that CollectOptionalStreamBinds returns only the tangent, color and
// UV1..7 streams enabled in `drawVertexFlags`, never core or skinning streams.
TEST(WorldPassStreamBindTests, CollectOptionalStreamBindsMatchesDeclaredOptionalFlags)
{
    MeshGPUEntryBindings bindings{};
    bindings.coreVB = MakeTestBufferHandle(1u);
    bindings.tangentVB = MakeTestBufferHandle(2u);
    bindings.colorVB = MakeTestBufferHandle(3u);
    bindings.uv1VB = MakeTestBufferHandle(4u);
    bindings.jointsVB = MakeTestBufferHandle(5u);
    bindings.weightsVB = MakeTestBufferHandle(6u);
    bindings.joints1VB = MakeTestBufferHandle(7u);
    bindings.weights1VB = MakeTestBufferHandle(8u);
    for (uint32_t extraIndex = 0; extraIndex < bindings.extraUvVB.size(); ++extraIndex)
        bindings.extraUvVB[extraIndex] = MakeTestBufferHandle(9u + extraIndex);

    const VertexAttributeFlags allStreamsWithoutColor =
        VertexAttributeFlags::StandardMeshWithTangent | VertexAttributeFlags::HasUV1 |
        VertexAttributeFlags::Skinned8 | VertexAttributeFlags::HasUV2 | VertexAttributeFlags::HasUV3 |
        VertexAttributeFlags::HasUV4 | VertexAttributeFlags::HasUV5 | VertexAttributeFlags::HasUV6 |
        VertexAttributeFlags::HasUV7;
    const OptionalStreamBinds withoutColor = CollectOptionalStreamBinds(allStreamsWithoutColor, bindings);
    ASSERT_EQ(withoutColor.Count, 8u);
    EXPECT_EQ(withoutColor.Items[0].Slot, VertexBinding::Tangent);
    EXPECT_EQ(withoutColor.Items[0].Buffer, bindings.tangentVB);
    EXPECT_EQ(withoutColor.Items[1].Slot, VertexBinding::UV1);
    EXPECT_EQ(withoutColor.Items[1].Buffer, bindings.uv1VB);
    for (uint32_t extraIndex = 0; extraIndex < bindings.extraUvVB.size(); ++extraIndex)
    {
        EXPECT_EQ(withoutColor.Items[2u + extraIndex].Slot, VertexBinding::UV2 + extraIndex);
        EXPECT_EQ(withoutColor.Items[2u + extraIndex].Buffer, bindings.extraUvVB[extraIndex]);
    }

    const OptionalStreamBinds withColor =
        CollectOptionalStreamBinds(allStreamsWithoutColor | VertexAttributeFlags::HasColor, bindings);
    ASSERT_EQ(withColor.Count, 9u);
    EXPECT_EQ(withColor.Items[1].Slot, VertexBinding::Color);
    EXPECT_EQ(withColor.Items[1].Buffer, bindings.colorVB);

    const OptionalStreamBinds skinningOnly =
        CollectOptionalStreamBinds(VertexAttributeFlags::StandardMesh | VertexAttributeFlags::Skinned8, bindings);
    EXPECT_EQ(skinningOnly.Count, 0u);
}

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN

struct RecordedVertexBind
{
    BufferHandle Buffer{};
    uint32_t Slot = 0u;
};

struct FrameRecordLog
{
    std::vector<RecordedVertexBind> VertexBinds;
    std::vector<BufferHandle> IndexBinds;
    uint32_t DrawCalls = 0u;

    void Clear()
    {
        VertexBinds.clear();
        IndexBinds.clear();
        DrawCalls = 0u;
    }

    uint32_t CountSlot(uint32_t slot) const
    {
        return static_cast<uint32_t>(std::count_if(
            VertexBinds.begin(), VertexBinds.end(),
            [slot](const RecordedVertexBind& entry) { return entry.Slot == slot; }));
    }

    uint32_t CountBinding(uint32_t slot, BufferHandle buffer) const
    {
        return static_cast<uint32_t>(std::count_if(
            VertexBinds.begin(), VertexBinds.end(),
            [slot, buffer](const RecordedVertexBind& entry)
            { return entry.Slot == slot && entry.Buffer == buffer; }));
    }

    uint32_t CountIndexBind(BufferHandle buffer) const
    {
        return static_cast<uint32_t>(std::count(IndexBinds.begin(), IndexBinds.end(), buffer));
    }
};

// Transparent wrapper over a Vulkan CommandList that logs vertex-buffer binds
// and indexed draw calls while forwarding every command unchanged.
class RecordingCommandList final : public CommandList
{
  public:
    RecordingCommandList(std::unique_ptr<CommandList> inner, FrameRecordLog* log)
        : m_Inner(std::move(inner))
        , m_Log(log)
    {
    }

    CommandList* Inner() const { return m_Inner.get(); }

    void Begin() override { m_Inner->Begin(); }
    void End() override { m_Inner->End(); }
    void SetPipeline(PipelineHandle pipeline) override { m_Inner->SetPipeline(pipeline); }

    void SetVertexBuffer(BufferHandle buffer, uint32_t slot = 0) override
    {
        if (m_Log != nullptr)
            m_Log->VertexBinds.push_back({buffer, slot});
        m_Inner->SetVertexBuffer(buffer, slot);
    }

    void SetIndexBuffer(BufferHandle buffer, IndexType indexType = IndexType::Uint16) override
    {
        if (m_Log != nullptr)
            m_Log->IndexBinds.push_back(buffer);
        m_Inner->SetIndexBuffer(buffer, indexType);
    }

    void SetConstants(uint32_t slot, size_t size, const void* data) override
    {
        m_Inner->SetConstants(slot, size, data);
    }

    void SetConstants(uint32_t slot, uint32_t offset, size_t size, const void* data) override
    {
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

    void BindDescriptorSet(uint32_t set, DescriptorSetHandle descriptorSet, PipelineHandle pipeline) override
    {
        m_Inner->BindDescriptorSet(set, descriptorSet, pipeline);
    }

    void BindDescriptorBuffers(const DescriptorBufferBinding* bindings, uint32_t count) override
    {
        m_Inner->BindDescriptorBuffers(bindings, count);
    }

    void SetDescriptorBufferOffsets(PipelineHandle pipeline, uint32_t firstSet,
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

    void DrawIndirect(BufferHandle commandBuffer, uint32_t drawCount, uint32_t stride) override
    {
        m_Inner->DrawIndirect(commandBuffer, drawCount, stride);
    }

    void DrawIndexedIndirect(BufferHandle commandBuffer, uint32_t drawCount, uint32_t stride) override
    {
        m_Inner->DrawIndexedIndirect(commandBuffer, drawCount, stride);
    }

    void DrawIndexedIndirectCount(BufferHandle commandBuffer, BufferHandle countBuffer,
                                  uint32_t maxDrawCount, uint32_t stride,
                                  size_t commandBufferOffset = 0,
                                  size_t countBufferOffset = 0) override
    {
        if (m_Log != nullptr)
            ++m_Log->DrawCalls;
        m_Inner->DrawIndexedIndirectCount(commandBuffer, countBuffer, maxDrawCount, stride,
                                          commandBufferOffset, countBufferOffset);
    }

    void Dispatch(uint32_t x, uint32_t y = 1, uint32_t z = 1) override { m_Inner->Dispatch(x, y, z); }

    void DispatchIndirect(BufferHandle argsBuffer, size_t argsOffsetBytes = 0) override
    {
        m_Inner->DispatchIndirect(argsBuffer, argsOffsetBytes);
    }

    void CopyBuffer(BufferHandle src, BufferHandle dst, size_t size,
                    size_t srcOffset = 0, size_t dstOffset = 0) override
    {
        m_Inner->CopyBuffer(src, dst, size, srcOffset, dstOffset);
    }

    void CopyTexture(TextureHandle src, TextureHandle dst) override { m_Inner->CopyTexture(src, dst); }

    void CopyTextureLayer(TextureHandle src, uint32_t srcLayer, TextureHandle dst, uint32_t dstLayer) override
    {
        m_Inner->CopyTextureLayer(src, srcLayer, dst, dstLayer);
    }

    void FillBuffer(BufferHandle dst, size_t offset, size_t size, uint32_t value) override
    {
        m_Inner->FillBuffer(dst, offset, size, value);
    }

    void CopyTextureToBuffer(TextureHandle srcTexture, BufferHandle dstBuffer,
                             uint32_t width, uint32_t height, uint32_t srcX = 0, uint32_t srcY = 0,
                             size_t dstOffsetBytes = 0, size_t dstRowPitchBytes = 0) override
    {
        m_Inner->CopyTextureToBuffer(srcTexture, dstBuffer, width, height, srcX, srcY,
                                     dstOffsetBytes, dstRowPitchBytes);
    }

    void CopyTextureSubresourceToBuffer(TextureHandle srcTexture, uint32_t mip, uint32_t layer,
                                        BufferHandle dstBuffer, uint32_t width, uint32_t height,
                                        uint32_t srcX = 0, uint32_t srcY = 0,
                                        size_t dstOffsetBytes = 0, size_t dstRowPitchBytes = 0,
                                        uint32_t depth = 1, size_t dstSlicePitchBytes = 0) override
    {
        m_Inner->CopyTextureSubresourceToBuffer(srcTexture, mip, layer, dstBuffer, width, height,
                                                srcX, srcY, dstOffsetBytes, dstRowPitchBytes,
                                                depth, dstSlicePitchBytes);
    }

    void ClearColorImageSubresource(TextureHandle texture, uint32_t mip, uint32_t layer,
                                    const ColorLinear& color) override
    {
        m_Inner->ClearColorImageSubresource(texture, mip, layer, color);
    }

    void CopyBufferToTextureSubresource(BufferHandle srcBuffer, TextureHandle dstTexture,
                                        uint32_t mip, uint32_t layer, uint32_t width, uint32_t height,
                                        size_t srcOffsetBytes = 0, size_t srcRowPitchBytes = 0,
                                        uint32_t depth = 1, size_t srcSlicePitchBytes = 0,
                                        uint32_t dstX = 0, uint32_t dstY = 0,
                                        ResourceState currentState = ResourceState::Undefined) override
    {
        m_Inner->CopyBufferToTextureSubresource(srcBuffer, dstTexture, mip, layer, width, height,
                                                srcOffsetBytes, srcRowPitchBytes, depth,
                                                srcSlicePitchBytes, dstX, dstY, currentState);
    }

    void BlitImageMip(TextureHandle texture, uint32_t srcMip, uint32_t dstMip, uint32_t layer = 0) override
    {
        m_Inner->BlitImageMip(texture, srcMip, dstMip, layer);
    }

    void BeginRenderPass(const RenderPassDesc& desc) override { m_Inner->BeginRenderPass(desc); }
    void EndRenderPass() override { m_Inner->EndRenderPass(); }

    void BeginSecondary(const SecondaryBeginInfo& info) override { m_Inner->BeginSecondary(info); }

    void ExecuteSecondary(CommandList* const* secondaries, uint32_t count) override
    {
        std::vector<CommandList*> unwrapped(count);
        for (uint32_t index = 0; index < count; ++index)
            unwrapped[index] = Unwrap(secondaries[index]);
        m_Inner->ExecuteSecondary(unwrapped.data(), count);
    }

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

    void Barrier(const ResourceBarrier& barrier) override { m_Inner->Barrier(barrier); }

    void BarrierBatch(const std::vector<ResourceBarrier>& barriers) override
    {
        m_Inner->BarrierBatch(barriers);
    }

    void RecordStateAfterBarriers(const std::vector<ResourceBarrier>& barriers) override
    {
        m_Inner->RecordStateAfterBarriers(barriers);
    }

    void BeginEvent(const char* name) override { m_Inner->BeginEvent(name); }
    void EndEvent() override { m_Inner->EndEvent(); }
    void SetMarker(const char* name) override { m_Inner->SetMarker(name); }

    void GetTextureSize(TextureHandle texture, uint32_t& outWidth, uint32_t& outHeight) override
    {
        m_Inner->GetTextureSize(texture, outWidth, outHeight);
    }

    static CommandList* Unwrap(CommandList* commandList)
    {
        auto* recording = dynamic_cast<RecordingCommandList*>(commandList);
        return recording != nullptr ? recording->Inner() : commandList;
    }

  private:
    std::unique_ptr<CommandList> m_Inner;
    FrameRecordLog* m_Log = nullptr;
};

class RecordingVulkanDevice final : public VulkanDevice
{
  public:
    FrameRecordLog Log;

    std::unique_ptr<CommandList> CreateCommandList(QueueType queue) override
    {
        std::unique_ptr<CommandList> inner = VulkanDevice::CreateCommandList(queue);
        if (!inner)
            return nullptr;
        return std::make_unique<RecordingCommandList>(std::move(inner), &Log);
    }

    std::unique_ptr<CommandList> CreateSecondaryCommandList(QueueType queue) override
    {
        std::unique_ptr<CommandList> inner = VulkanDevice::CreateSecondaryCommandList(queue);
        if (!inner)
            return nullptr;
        return std::make_unique<RecordingCommandList>(std::move(inner), &Log);
    }

    void RetireSecondaryCommandLists(CommandList* const* lists, uint32_t count) override
    {
        std::vector<CommandList*> unwrapped(count);
        for (uint32_t index = 0; index < count; ++index)
            unwrapped[index] = RecordingCommandList::Unwrap(lists[index]);
        VulkanDevice::RetireSecondaryCommandLists(unwrapped.data(), count);
    }

    bool QueueSubmit(QueueType queue, const std::vector<CommandList*>& cmdLists,
                     const std::vector<std::pair<SemaphoreHandle, uint64_t>>& waitSemaphores,
                     const std::vector<std::pair<SemaphoreHandle, uint64_t>>& signalSemaphores) override
    {
        std::vector<CommandList*> unwrapped;
        unwrapped.reserve(cmdLists.size());
        for (CommandList* commandList : cmdLists)
            unwrapped.push_back(RecordingCommandList::Unwrap(commandList));
        return VulkanDevice::QueueSubmit(queue, unwrapped, waitSemaphores, signalSemaphores);
    }

    void ExecuteCommandLists(const std::vector<CommandList*>& commandLists) override
    {
        std::vector<CommandList*> unwrapped;
        unwrapped.reserve(commandLists.size());
        for (CommandList* commandList : commandLists)
            unwrapped.push_back(RecordingCommandList::Unwrap(commandList));
        VulkanDevice::ExecuteCommandLists(unwrapped);
    }
};

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;

    explicit FramePools(IDevice* device)
        : Persistent(device)
        , Transient(device)
        , Ring(device, 2, 65536)
    {
    }
};

TextureDesc MakeTargetDesc(TextureFormat format, uint32_t usage)
{
    TextureDesc desc{};
    desc.width = kTargetDimension;
    desc.height = kTargetDimension;
    desc.depth = 1u;
    desc.mipLevels = 1u;
    desc.arrayLayers = 1u;
    desc.sampleCount = 1u;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = usage;
    return desc;
}

// One triangle carrying all optional streams (core, tangent, color, UV1,
// UV2..UV7) and optionally 8-bone skinning (joints/weights + joints1/weights1).
Mesh MakeAllStreamTriangleMesh(bool skinned = true)
{
    Mesh mesh{};
    mesh.Name = skinned ? "AllStreamTriangle" : "AllStreamUnskinnedTriangle";
    const std::array<Vector3, 3> positions = {
        Vector3(-0.8f, -0.8f, 0.5f),
        Vector3(0.8f, -0.8f, 0.5f),
        Vector3(0.0f, 0.8f, 0.5f),
    };
    for (uint32_t vertexIndex = 0; vertexIndex < 3u; ++vertexIndex)
    {
        Vertex vertex{};
        vertex.Position[0] = positions[vertexIndex].x;
        vertex.Position[1] = positions[vertexIndex].y;
        vertex.Position[2] = positions[vertexIndex].z;
        vertex.Normal[2] = -1.0f;
        vertex.TexCoords[0] = 0.5f * static_cast<float>(vertexIndex);
        vertex.TexCoords[1] = vertexIndex == 2u ? 1.0f : 0.0f;
        vertex.Tangent[0] = 1.0f;
        vertex.Tangent[3] = 1.0f;
        mesh.Vertices.push_back(vertex);

        mesh.Color0.insert(mesh.Color0.end(), {1.0f, 0.5f, 0.25f, 1.0f});
        mesh.TexCoords1.insert(mesh.TexCoords1.end(), {0.25f, 0.75f});
        if (skinned)
        {
            mesh.Joints0.insert(mesh.Joints0.end(), {0u, 0u, 0u, 0u});
            mesh.Weights0.insert(mesh.Weights0.end(), {1.0f, 0.0f, 0.0f, 0.0f});
            mesh.Joints1.insert(mesh.Joints1.end(), {0u, 0u, 0u, 0u});
            mesh.Weights1.insert(mesh.Weights1.end(), {0.0f, 0.0f, 0.0f, 0.0f});
        }
    }
    mesh.Skinned = skinned;
    mesh.ExtraTexCoords.resize(6u);
    for (size_t uvSet = 0; uvSet < mesh.ExtraTexCoords.size(); ++uvSet)
        mesh.ExtraTexCoords[uvSet] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f};
    mesh.Indices = {0u, 1u, 2u};
    mesh.MinBounds[0] = -0.8f;
    mesh.MinBounds[1] = -0.8f;
    mesh.MinBounds[2] = 0.5f;
    mesh.MaxBounds[0] = 0.8f;
    mesh.MaxBounds[1] = 0.8f;
    mesh.MaxBounds[2] = 0.5f;
    return mesh;
}

MaterialDocument MakeStandardDocument(const char* name, bool ignoreVertexColor, float roughness,
                                      bool doubleSided = true,
                                      MaterialAlphaMode alphaMode = MaterialAlphaMode::Opaque)
{
    MaterialDocument document{};
    document.materialName = name;
    document.lightingModel = "StandardPBR";
    document.surfaceShader = "Surfaces/standard_pbr.glsl";
    document.alphaMode = alphaMode;
    document.doubleSided = doubleSided;
    document.ignoreVertexColor = ignoreVertexColor;
    document.properties["roughness"] = roughness;
    return document;
}

uint32_t AddMeshInstance(RenderServices& services, const MeshGPUEntry& entry, const Material& material)
{
    GPUInstance instance{};
    instance.transform = Matrix4x4::Identity();
    instance.prevTransform = Matrix4x4::Identity();
    instance.normalMatrixCol0 = Vector3(1.0f, 0.0f, 0.0f);
    instance.normalMatrixCol1 = Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    instance.normalMatrixCol2 = Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    instance.renderLayerMask = 1u;
    instance.meshIndex = entry.gpuMeshIndex;
    instance.materialIndex = material.GetGpuSceneMaterialIndex();
    instance.flags = DepthClassInstanceFlagBits(
                         services.Materials().GetMaterialDepthClass(material.GetGpuSceneMaterialIndex())) |
                     (PackWorldKey16(kWorldId) << 16);
    instance.boundingCenter = Vector3(0.0f, 0.0f, 0.5f);
    instance.boundingRadius = 1.5f;
    return services.GetGPUScene()->AddInstance(instance);
}

void ExpectAllStreamBinds(const FrameRecordLog& log, const MeshGPUEntryBindings& bindings,
                          bool expectColorBound, uint32_t expectedBindCount)
{
    EXPECT_EQ(log.CountBinding(VertexBinding::Core, bindings.coreVB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Tangent, bindings.tangentVB), expectedBindCount);
    EXPECT_EQ(log.CountSlot(VertexBinding::Color), expectColorBound ? expectedBindCount : 0u);
    if (expectColorBound)
    {
        EXPECT_EQ(log.CountBinding(VertexBinding::Color, bindings.colorVB), expectedBindCount);
    }
    EXPECT_EQ(log.CountBinding(VertexBinding::UV1, bindings.uv1VB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Joints, bindings.jointsVB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Weights, bindings.weightsVB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Joints1, bindings.joints1VB), expectedBindCount);
    EXPECT_EQ(log.CountBinding(VertexBinding::Weights1, bindings.weights1VB), expectedBindCount);
    for (uint32_t extraIndex = 0; extraIndex < bindings.extraUvVB.size(); ++extraIndex)
    {
        EXPECT_EQ(log.CountBinding(VertexBinding::UV2 + extraIndex, bindings.extraUvVB[extraIndex]),
                  expectedBindCount)
            << "extra UV slot " << (VertexBinding::UV2 + extraIndex);
    }
    EXPECT_EQ(log.CountIndexBind(bindings.indexBuffer), expectedBindCount);
}

void ExpectDepthStreamBinds(const FrameRecordLog& log, const MeshGPUEntryBindings& bindings,
                            bool expectColorBound, bool expectSkinned8Bound, uint32_t expectedBindCount)
{
    EXPECT_EQ(log.CountBinding(VertexBinding::Core, bindings.coreVB), expectedBindCount);
    EXPECT_EQ(log.CountSlot(VertexBinding::Tangent), 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Color), expectColorBound ? expectedBindCount : 0u);
    if (expectColorBound)
    {
        EXPECT_EQ(log.CountBinding(VertexBinding::Color, bindings.colorVB), expectedBindCount);
    }
    EXPECT_EQ(log.CountSlot(VertexBinding::UV1), 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Joints), expectSkinned8Bound ? expectedBindCount : 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Weights), expectSkinned8Bound ? expectedBindCount : 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Joints1), expectSkinned8Bound ? expectedBindCount : 0u);
    EXPECT_EQ(log.CountSlot(VertexBinding::Weights1), expectSkinned8Bound ? expectedBindCount : 0u);
    if (expectSkinned8Bound)
    {
        EXPECT_EQ(log.CountBinding(VertexBinding::Joints, bindings.jointsVB), expectedBindCount);
        EXPECT_EQ(log.CountBinding(VertexBinding::Weights, bindings.weightsVB), expectedBindCount);
        EXPECT_EQ(log.CountBinding(VertexBinding::Joints1, bindings.joints1VB), expectedBindCount);
        EXPECT_EQ(log.CountBinding(VertexBinding::Weights1, bindings.weights1VB), expectedBindCount);
    }
    for (uint32_t extraIndex = 0; extraIndex < bindings.extraUvVB.size(); ++extraIndex)
    {
        EXPECT_EQ(log.CountSlot(VertexBinding::UV2 + extraIndex), 0u)
            << "extra UV slot " << (VertexBinding::UV2 + extraIndex);
    }
    EXPECT_EQ(log.CountIndexBind(bindings.indexBuffer), expectedBindCount);
}

struct WorldPassHarness
{
    RecordingVulkanDevice Device;
    RenderServices Services;
    ViewId View{};
    MeshGPUHandle MeshHandle{};
    const MeshGPUEntry* MeshEntry = nullptr;
    MeshGPUEntryBindings MeshBindings{};
    std::filesystem::path CacheRoot;
    bool DeviceInitialized = false;
    bool ServicesInitialized = false;

    WorldPassHarness() = default;
    WorldPassHarness(const WorldPassHarness&) = delete;
    WorldPassHarness& operator=(const WorldPassHarness&) = delete;
    ~WorldPassHarness() { Shutdown(); }

    bool Initialize()
    {
        const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
        if (!std::filesystem::exists(shaderDir / "Adapters"))
            return false;

        DeviceDesc desc{};
        desc.preferredAPI = GraphicsAPI::Vulkan;
        desc.enableSwapchain = false;
        desc.enableDebugLayer = false;
        desc.enableDynamicRendering = true;
        if (!Device.Initialize(desc))
            return false;
        DeviceInitialized = true;
        if (!Services.Initialize(&Device))
            return false;
        ServicesInitialized = true;

        CacheRoot = std::filesystem::temp_directory_path() /
                    ("ge_world_pass_stream_binds_" + GUID::Generate().ToString());
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = CacheRoot / "Shaders";
        context.IncludeDirs = {shaderDir};
        Services.Materials().SetMaterialBuildContext(context);

        const Mesh fullMesh = MakeAllStreamTriangleMesh();
        MeshHandle = Services.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, fullMesh);
        MeshEntry = Services.GetMeshGPURegistry().Find(MeshHandle);
        if (MeshEntry == nullptr || !Services.GetMeshGPURegistry().TryGetDrawableBindings(*MeshEntry, MeshBindings))
            return false;
        if (!MeshBindings.coreVB.IsValid() || !MeshBindings.tangentVB.IsValid() || !MeshBindings.colorVB.IsValid() ||
            !MeshBindings.uv1VB.IsValid() || !MeshBindings.jointsVB.IsValid() || !MeshBindings.weightsVB.IsValid() ||
            !MeshBindings.joints1VB.IsValid() || !MeshBindings.weights1VB.IsValid())
            return false;
        for (const BufferHandle& extraUv : MeshBindings.extraUvVB)
            if (!extraUv.IsValid())
                return false;

        const CameraId cameraId = Services.Views().AllocateCamera("WorldPassStreamBind.Camera");
        CameraData camera{};
        camera.view = Matrix4x4::Identity();
        camera.proj = Matrix4x4::Identity();
        camera.viewProj = Matrix4x4::Identity();
        Services.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(camera), {0.1f, 1000.0f});
        View = Services.Views().AllocateView("WorldPassStreamBind.View", cameraId);
        Services.Views().SetViewRenderLayerMask(View, RenderLayerMask::Default());
        Services.Views().SetViewWorldId(View, kWorldId);
        ViewClearConfig clear{};
        clear.clearColor = true;
        clear.clearColorValue.a = 1.0f;
        clear.clearDepth = true;
        clear.clearDepthValue = ReverseZ::kClearFar;
        Services.Views().SetViewTargets(View, 0, 0, 0, clear);
        return true;
    }

    void Shutdown()
    {
        if (ServicesInitialized)
        {
            Services.Shutdown();
            ServicesInitialized = false;
        }
        if (DeviceInitialized)
        {
            Device.WaitForIdle();
            Device.Shutdown();
            DeviceInitialized = false;
        }
        if (!CacheRoot.empty())
        {
            std::error_code removeError;
            std::filesystem::remove_all(CacheRoot, removeError);
            CacheRoot.clear();
        }
    }
};

// Draws entity submissions through AddWorldPassForView until every expected
// draw executes in one settled frame, leaving Device.Log with that frame's binds.
bool RunEntityWorldPassUntilSettled(WorldPassHarness& harness,
                                    std::span<const WorldSubmissionRecord> submissions,
                                    uint32_t expectedDraws)
{
    FramePools pools(&harness.Device);
    RenderGraph::RGFrame frame(&harness.Device, &pools.Persistent, &pools.Transient, &pools.Ring);
    for (int frameIndex = 0; frameIndex < kMaxWarmFrames; ++frameIndex)
    {
        harness.Device.Log.Clear();
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        harness.Services.BeginWorldDrawFrame();
        harness.Services.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        harness.Services.GetSkinPaletteAtlas().BeginFrame(harness.Services.GetPerFrameWritePool(), 2u);
        harness.Services.SubmitWorldSubmissions(submissions);
        harness.Services.BuildWorldBatchKeys();
        harness.Services.Materials().FinalizeFrameBuffers();
        if (harness.Services.GetGPUScene()->IsDirty())
            harness.Services.GetGPUScene()->FlushGPUBuffers();

        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "WorldStreamBind.Color",
            MakeTargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget)));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "WorldStreamBind.Depth",
            MakeTargetDesc(TextureFormat::D32_FLOAT,
                           static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource)));

        harness.Services.ScheduleGpuSkinningAndRetarget(frame);
        harness.Services.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        harness.Services.ScheduleWorldBucketerDispatches(frame);
        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto worldPass = harness.Services.AddWorldPassForView(frame, harness.View, targets);
        if (!worldPass.Pass.IsValid())
            return false;
        frame.MarkOutput(worldPass.EffectiveColor);
        frame.Execute();
        harness.Device.WaitForIdle();

        if (harness.Device.Log.DrawCalls >= expectedDraws)
            return true;
    }
    return false;
}

// Draws mesh-backed contributor commands through either AddWorldPassForView or
// AddForwardCommandPassForView until all commands execute in one settled frame.
bool RunForwardCommandsUntilSettled(WorldPassHarness& harness, std::span<const DrawCommand> commands,
                                    bool useStandaloneForwardPass)
{
    FramePools pools(&harness.Device);
    RenderGraph::RGFrame frame(&harness.Device, &pools.Persistent, &pools.Transient, &pools.Ring);
    const uint32_t expectedDraws = static_cast<uint32_t>(commands.size());
    for (int frameIndex = 0; frameIndex < kMaxWarmFrames; ++frameIndex)
    {
        harness.Device.Log.Clear();
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        harness.Services.BeginWorldDrawFrame();
        harness.Services.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        harness.Services.GetSkinPaletteAtlas().BeginFrame(harness.Services.GetPerFrameWritePool(), 2u);
        harness.Services.BuildWorldBatchKeys();
        harness.Services.Materials().FinalizeFrameBuffers();

        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "ForwardStreamBind.Color",
            MakeTargetDesc(TextureFormat::RGBA8_UNORM, static_cast<uint32_t>(TextureUsage::RenderTarget)));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "ForwardStreamBind.Depth",
            MakeTargetDesc(TextureFormat::D32_FLOAT,
                           static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource)));

        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        if (useStandaloneForwardPass)
        {
            const RenderGraph::RGPass pass = harness.Services.AddForwardCommandPassForView(
                frame, harness.View, targets, MaterialKeyword::None, commands, {}, "ForwardStreamBind");
            if (!pass.IsValid())
                return false;
            frame.MarkOutput(color);
        }
        else
        {
            for (const DrawCommand& command : commands)
                harness.Services.EmitForwardCommand(harness.View, command, ForwardDrawDepth::ColourPass);
            const auto worldPass = harness.Services.AddWorldPassForView(frame, harness.View, targets);
            if (!worldPass.Pass.IsValid())
                return false;
            frame.MarkOutput(worldPass.EffectiveColor);
        }
        frame.Execute();
        harness.Device.WaitForIdle();

        if (harness.Device.Log.DrawCalls >= expectedDraws)
            return true;
    }
    return false;
}

// Draws entity submissions through AddWorldDepthPrepassForView (DepthDrawRecorder)
// until every expected draw executes in one settled frame.
bool RunEntityDepthPrepassUntilSettled(WorldPassHarness& harness,
                                       std::span<const WorldSubmissionRecord> submissions,
                                       uint32_t expectedDraws)
{
    FramePools pools(&harness.Device);
    RenderGraph::RGFrame frame(&harness.Device, &pools.Persistent, &pools.Transient, &pools.Ring);
    for (int frameIndex = 0; frameIndex < kMaxWarmFrames; ++frameIndex)
    {
        harness.Device.Log.Clear();
        frame.BeginFrame(static_cast<uint64_t>(frameIndex));
        harness.Services.BeginWorldDrawFrame();
        harness.Services.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(frameIndex));
        harness.Services.GetSkinPaletteAtlas().BeginFrame(harness.Services.GetPerFrameWritePool(), 2u);
        harness.Services.SubmitWorldSubmissions(submissions);
        harness.Services.BuildWorldBatchKeys();
        harness.Services.Materials().FinalizeFrameBuffers();
        if (harness.Services.GetGPUScene()->IsDirty())
            harness.Services.GetGPUScene()->FlushGPUBuffers();

        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "DepthStreamBind.Depth",
            MakeTargetDesc(TextureFormat::D32_FLOAT,
                           static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource)));

        harness.Services.ScheduleGpuSkinningAndRetarget(frame);
        harness.Services.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
        harness.Services.ScheduleWorldBucketerDispatches(frame);
        const RenderGraph::RGPass prepass =
            harness.Services.AddWorldDepthPrepassForView(frame, harness.View, depth, ReverseZ::kClearFar);
        if (!prepass.IsValid())
            return false;
        frame.MarkOutput(depth);
        frame.Execute();
        harness.Device.WaitForIdle();

        if (harness.Device.Log.DrawCalls >= expectedDraws)
            return true;
    }
    return false;
}

TEST(WorldPassStreamBindTests, EntityPassSkipsUnreadColorAndDeduplicatesAllSlots)
{
    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_FALSE(harness.Services.GetProfile().IsCompat()) << "native GPU-driven world pass expected";

    Material* ignoreColorA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("IgnoreColorA", /*ignoreVertexColor=*/true, 0.4f, /*doubleSided=*/true));
    Material* ignoreColorB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("IgnoreColorB", /*ignoreVertexColor=*/true, 0.8f, /*doubleSided=*/false));
    Material* readColor = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("ReadColor", /*ignoreVertexColor=*/false, 0.5f, /*doubleSided=*/true));
    ASSERT_NE(ignoreColorA, nullptr);
    ASSERT_NE(ignoreColorB, nullptr);
    ASSERT_NE(readColor, nullptr);

    const uint32_t instanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *ignoreColorA);
    const uint32_t instanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *ignoreColorB);
    const std::array<WorldSubmissionRecord, 2> ignoreSubmissions = {{
        {harness.View, harness.MeshHandle, ignoreColorA, instanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, ignoreColorB, instanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityWorldPassUntilSettled(harness, ignoreSubmissions, /*expectedDraws=*/2u));
    ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                         /*expectedBindCount=*/1u);

    const uint32_t instanceRead = AddMeshInstance(harness.Services, *harness.MeshEntry, *readColor);
    const std::array<WorldSubmissionRecord, 1> readSubmissions = {{
        {harness.View, harness.MeshHandle, readColor, instanceRead, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityWorldPassUntilSettled(harness, readSubmissions, /*expectedDraws=*/1u));
    ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/true,
                         /*expectedBindCount=*/1u);
}

TEST(WorldPassStreamBindTests, CompatEntityPassSkipsUnreadColorAndDeduplicatesAllSlots)
{
    const GameEngine::Rendering::Tests::ScopedEnvVar forceCompat("GE_FORCE_COMPAT", "1");
    TestSupport::ScopedCompatShaderProfile compatShaders;

    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_TRUE(harness.Services.GetProfile().IsCompat());

    Material* ignoreColorA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("CompatIgnoreColorA", /*ignoreVertexColor=*/true, 0.3f));
    Material* ignoreColorB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("CompatIgnoreColorB", /*ignoreVertexColor=*/true, 0.7f));
    ASSERT_NE(ignoreColorA, nullptr);
    ASSERT_NE(ignoreColorB, nullptr);

    const uint32_t instanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *ignoreColorA);
    const uint32_t instanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *ignoreColorB);
    const std::array<WorldSubmissionRecord, 2> ignoreSubmissions = {{
        {harness.View, harness.MeshHandle, ignoreColorA, instanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, ignoreColorB, instanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityWorldPassUntilSettled(harness, ignoreSubmissions, /*expectedDraws=*/2u));
    ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                         /*expectedBindCount=*/1u);
}

TEST(WorldPassStreamBindTests, ContributorAndForwardCommandPassesSkipUnreadColorAndDeduplicateAllSlots)
{
    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";

    Material* ignoreColorA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("ContribIgnoreColorA", /*ignoreVertexColor=*/true, 0.25f));
    Material* ignoreColorB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("ContribIgnoreColorB", /*ignoreVertexColor=*/true, 0.75f));
    Material* readColor = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("ContribReadColor", /*ignoreVertexColor=*/false, 0.5f));
    ASSERT_NE(ignoreColorA, nullptr);
    ASSERT_NE(ignoreColorB, nullptr);
    ASSERT_NE(readColor, nullptr);

    DrawCommand drawIgnoreA{};
    drawIgnoreA.Material = ignoreColorA;
    drawIgnoreA.Geometry.Mesh = harness.MeshHandle;
    drawIgnoreA.InstanceCount = 1u;

    DrawCommand drawIgnoreB{};
    drawIgnoreB.Material = ignoreColorB;
    drawIgnoreB.Geometry.Mesh = harness.MeshHandle;
    drawIgnoreB.InstanceCount = 1u;

    DrawCommand drawReadColor{};
    drawReadColor.Material = readColor;
    drawReadColor.Geometry.Mesh = harness.MeshHandle;
    drawReadColor.InstanceCount = 1u;

    const std::array<DrawCommand, 2> ignoreCommands = {{drawIgnoreA, drawIgnoreB}};
    const std::array<DrawCommand, 1> readCommands = {{drawReadColor}};

    for (const bool standaloneForwardPass : {false, true})
    {
        SCOPED_TRACE(standaloneForwardPass ? "AddForwardCommandPassForView" : "AddWorldPassForView.Contributor");
        ASSERT_TRUE(RunForwardCommandsUntilSettled(harness, ignoreCommands, standaloneForwardPass));
        ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                             /*expectedBindCount=*/1u);

        ASSERT_TRUE(RunForwardCommandsUntilSettled(harness, readCommands, standaloneForwardPass));
        ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/true,
                             /*expectedBindCount=*/1u);
    }
}

TEST(WorldPassStreamBindTests, InternedContributorPipelineBindsCommandVertexFlags)
{
    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";

    Material* ignoreColor = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("InternedIgnoreColor", /*ignoreVertexColor=*/true, 0.4f));
    Material* readColor = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("InternedReadColor", /*ignoreVertexColor=*/false, 0.5f));
    ASSERT_NE(ignoreColor, nullptr);
    ASSERT_NE(readColor, nullptr);

    const VertexAttributeFlags colorFlags =
        BoundStreamVertexFlags(*harness.MeshEntry, harness.MeshBindings, /*ignoreVertexColor=*/false);
    ASSERT_TRUE(HasFlag(colorFlags, VertexAttributeFlags::HasColor));
    const GraphicsPipelineId internedColorPipe =
        readColor->GetGraphicsPipelineIdForFlags(colorFlags, &harness.Device);
    ASSERT_TRUE(internedColorPipe.IsValid());

    DrawCommand internedDraw{};
    internedDraw.Material = ignoreColor;
    internedDraw.Geometry.Mesh = harness.MeshHandle;
    internedDraw.InternedPipeline = internedColorPipe;
    internedDraw.PipelineMeta = readColor->GetShaderMeta().get();
    internedDraw.VertexFlags = colorFlags;
    internedDraw.InstanceCount = 1u;
    const std::array<DrawCommand, 1> commands = {{internedDraw}};

    for (const bool standaloneForwardPass : {false, true})
    {
        SCOPED_TRACE(standaloneForwardPass ? "AddForwardCommandPassForView" : "AddWorldPassForView.Contributor");
        ASSERT_TRUE(RunForwardCommandsUntilSettled(harness, commands, standaloneForwardPass));
        ExpectAllStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/true,
                             /*expectedBindCount=*/1u);
    }
}

TEST(WorldPassStreamBindTests, DepthPrepassSkipsUnreadStreamsAndDeduplicatesAllSlots)
{
    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_FALSE(harness.Services.GetProfile().IsCompat()) << "native GPU-driven depth prepass expected";

    Material* opaqueA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakeStandardDocument("DepthOpaqueA", /*ignoreVertexColor=*/true, 0.3f, /*doubleSided=*/true));
    Material* opaqueB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("DepthOpaqueB", /*ignoreVertexColor=*/false, 0.7f, /*doubleSided=*/false));
    Material* maskReadColorA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("DepthMaskReadA", /*ignoreVertexColor=*/false, 0.4f, /*doubleSided=*/true,
                             MaterialAlphaMode::Mask));
    Material* maskReadColorB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("DepthMaskReadB", /*ignoreVertexColor=*/false, 0.8f, /*doubleSided=*/false,
                             MaterialAlphaMode::Mask));
    ASSERT_NE(opaqueA, nullptr);
    ASSERT_NE(opaqueB, nullptr);
    ASSERT_NE(maskReadColorA, nullptr);
    ASSERT_NE(maskReadColorB, nullptr);

    const uint32_t opaqueInstanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaqueA);
    const uint32_t opaqueInstanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaqueB);
    const std::array<WorldSubmissionRecord, 2> opaqueSubmissions = {{
        {harness.View, harness.MeshHandle, opaqueA, opaqueInstanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, opaqueB, opaqueInstanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityDepthPrepassUntilSettled(harness, opaqueSubmissions, /*expectedDraws=*/2u));
    ExpectDepthStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                           /*expectSkinned8Bound=*/true, /*expectedBindCount=*/1u);

    const uint32_t maskInstanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *maskReadColorA);
    const uint32_t maskInstanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *maskReadColorB);
    const std::array<WorldSubmissionRecord, 2> maskSubmissions = {{
        {harness.View, harness.MeshHandle, maskReadColorA, maskInstanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, maskReadColorB, maskInstanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityDepthPrepassUntilSettled(harness, maskSubmissions, /*expectedDraws=*/2u));
    ExpectDepthStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/true,
                           /*expectSkinned8Bound=*/true, /*expectedBindCount=*/1u);

    const Mesh unskinnedMesh = MakeAllStreamTriangleMesh(/*skinned=*/false);
    const MeshGPUHandle unskinnedHandle =
        harness.Services.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, unskinnedMesh);
    const MeshGPUEntry* unskinnedEntry = harness.Services.GetMeshGPURegistry().Find(unskinnedHandle);
    ASSERT_NE(unskinnedEntry, nullptr);
    MeshGPUEntryBindings unskinnedBindings{};
    ASSERT_TRUE(harness.Services.GetMeshGPURegistry().TryGetDrawableBindings(*unskinnedEntry, unskinnedBindings));
    const uint32_t unskinnedInstanceA = AddMeshInstance(harness.Services, *unskinnedEntry, *opaqueA);
    const uint32_t unskinnedInstanceB = AddMeshInstance(harness.Services, *unskinnedEntry, *opaqueB);
    const std::array<WorldSubmissionRecord, 2> unskinnedSubmissions = {{
        {harness.View, unskinnedHandle, opaqueA, unskinnedInstanceA, RenderLayerMask::Default(), 0u},
        {harness.View, unskinnedHandle, opaqueB, unskinnedInstanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityDepthPrepassUntilSettled(harness, unskinnedSubmissions, /*expectedDraws=*/2u));
    ExpectDepthStreamBinds(harness.Device.Log, unskinnedBindings, /*expectColorBound=*/false,
                           /*expectSkinned8Bound=*/false, /*expectedBindCount=*/1u);
}

TEST(WorldPassStreamBindTests, CompatDepthPrepassSkipsUnreadStreamsAndDeduplicatesAllSlots)
{
    const GameEngine::Rendering::Tests::ScopedEnvVar forceCompat("GE_FORCE_COMPAT", "1");
    TestSupport::ScopedCompatShaderProfile compatShaders;

    WorldPassHarness harness;
    if (!harness.Initialize())
        GTEST_SKIP() << "Vulkan device or staged shaders unavailable";
    ASSERT_TRUE(harness.Services.GetProfile().IsCompat());

    Material* opaqueA = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("CompatDepthOpaqueA", /*ignoreVertexColor=*/true, 0.3f, /*doubleSided=*/true));
    Material* opaqueB = harness.Services.Materials().RegisterMaterialFromDocument(
        GUID::Generate(),
        MakeStandardDocument("CompatDepthOpaqueB", /*ignoreVertexColor=*/false, 0.7f, /*doubleSided=*/false));
    ASSERT_NE(opaqueA, nullptr);
    ASSERT_NE(opaqueB, nullptr);

    const uint32_t instanceA = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaqueA);
    const uint32_t instanceB = AddMeshInstance(harness.Services, *harness.MeshEntry, *opaqueB);
    const std::array<WorldSubmissionRecord, 2> opaqueSubmissions = {{
        {harness.View, harness.MeshHandle, opaqueA, instanceA, RenderLayerMask::Default(), 0u},
        {harness.View, harness.MeshHandle, opaqueB, instanceB, RenderLayerMask::Default(), 0u},
    }};
    ASSERT_TRUE(RunEntityDepthPrepassUntilSettled(harness, opaqueSubmissions, /*expectedDraws=*/2u));
    ExpectDepthStreamBinds(harness.Device.Log, harness.MeshBindings, /*expectColorBound=*/false,
                           /*expectSkinned8Bound=*/true, /*expectedBindCount=*/1u);
}

#endif

} // namespace
