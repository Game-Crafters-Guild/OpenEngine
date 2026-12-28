// Self-validating Vulkan GPU tests for multi-layer vertex output (gl_Layer) into Texture2DArray targets.
// Each test creates a headless dynamic-rendering device with validation enabled and expects zero errors.

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "TestGlslCompile.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#if RENDERING_HAS_VULKAN && RENDERING_HAS_SHADERC

namespace GameEngine::Rendering
{
namespace
{
// Restores the process-global SPIR-V target after VulkanDevice::Initialize publishes the device's ceiling.
struct ScopedMaxSupportedSpirv
{
    ShaderCompileService::SpirvTarget Previous = ShaderCompileService::MaxSupportedSpirv();
    ~ScopedMaxSupportedSpirv() { ShaderCompileService::SetMaxSupportedSpirv(Previous); }
};

size_t CountMismatchedFloats(const uint8_t* bytes, size_t byteCount, float expected)
{
    size_t mismatches = 0;
    for (size_t offset = 0; offset + sizeof(float) <= byteCount; offset += sizeof(float))
    {
        float sample = 0.0f;
        std::memcpy(&sample, bytes + offset, sizeof(sample));
        if (sample != expected)
        {
            ++mismatches;
        }
    }
    return mismatches;
}

std::unique_ptr<IDevice> CreateValidatingVulkanLayeredDevice(std::string& skipReason)
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    desc.enableDynamicRendering = true;
    desc.enableDebugLayer = true;
    auto device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
    {
        skipReason = "No Vulkan device available";
        return nullptr;
    }
    if (!device->GetValidationStats().Enabled)
    {
        device->Shutdown();
        skipReason = "Vulkan validation layer unavailable";
        return nullptr;
    }
    if (!device->GetCapabilities().supportsShaderOutputLayer)
    {
        device->Shutdown();
        skipReason = "Vulkan device lacks shaderOutputLayer";
        return nullptr;
    }
    return device;
}

void ExpectReadbackLayerDepth(const uint8_t* mappedBytes, size_t sliceOffsetBytes, size_t sliceBytes,
                              uint32_t layer, float expectedDepth, const char* passLabel)
{
    const uint8_t* slice = mappedBytes + sliceOffsetBytes;
    float firstSample = -1.0f;
    std::memcpy(&firstSample, slice, sizeof(firstSample));
    EXPECT_EQ(CountMismatchedFloats(slice, sliceBytes, expectedDepth), 0u)
        << passLabel << " depth mismatch on layer " << layer << " (first=" << firstSample
        << ", expected=" << expectedDepth << ")";
}
} // namespace

// A single instanced draw writing gl_Layer = gl_InstanceIndex routes distinct reverse-Z depths
// across a 4-layer D32_FLOAT array and across a sub-range view (layers 1..2) through RenderGraph.
TEST(VulkanLayeredRendering, VertexShaderOutputLayerRoutesDepthAcrossArray)
{
    const ScopedMaxSupportedSpirv restoreSpirvTarget{};
    std::string skipReason;
    auto device = CreateValidatingVulkanLayeredDevice(skipReason);
    if (!device)
    {
        GTEST_SKIP() << skipReason;
    }

    constexpr uint32_t kDim = 8u;
    constexpr uint32_t kLayers = 4u;
    constexpr size_t kSliceBytes = static_cast<size_t>(kDim) * static_cast<size_t>(kDim) * sizeof(float);
    constexpr size_t kTotalBytes = static_cast<size_t>(kLayers) * kSliceBytes;

    static constexpr const char* kVertSource = R"(
#version 460
#extension GL_ARB_shader_viewport_layer_array : require
layout(push_constant) uniform LayerDepths
{
    vec4 depths;
} pc;
void main()
{
    vec2 pos = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0,
                    (gl_VertexIndex == 2) ? 3.0 : -1.0);
    float z = pc.depths.x;
    if (gl_InstanceIndex == 1) z = pc.depths.y;
    else if (gl_InstanceIndex == 2) z = pc.depths.z;
    else if (gl_InstanceIndex == 3) z = pc.depths.w;
    gl_Position = vec4(pos, z, 1.0);
    gl_Layer = gl_InstanceIndex;
}
)";
    const std::vector<uint8_t> vertexSpirv =
        Tests::CompileGlsl(kVertSource, shaderc_vertex_shader, "vk-layered-depth.vert");
    ASSERT_FALSE(vertexSpirv.empty());

    TextureDesc depthDesc{};
    depthDesc.width = kDim;
    depthDesc.height = kDim;
    depthDesc.arrayLayers = kLayers;
    depthDesc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    depthDesc.usage = static_cast<uint32_t>(
        TextureUsage::DepthStencil | TextureUsage::TransferSrc | TextureUsage::ShaderResource);
    depthDesc.debugName = "VkLayeredDepthArray";
    const TextureHandle depth = device->CreateTexture(depthDesc);
    ASSERT_TRUE(depth.IsValid());

    const BufferHandle fullReadback = device->CreateReadbackBuffer(kTotalBytes, "VkLayeredDepthFullReadback");
    const BufferHandle subReadback = device->CreateReadbackBuffer(kTotalBytes, "VkLayeredDepthSubReadback");
    ASSERT_TRUE(fullReadback.IsValid());
    ASSERT_TRUE(subReadback.IsValid());

    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Graphics;
    pipelineDesc.vertexShader = vertexSpirv;
    pipelineDesc.depthAttachmentFormat = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    pipelineDesc.pushConstantSize = static_cast<uint32_t>(sizeof(float) * kLayers);
    pipelineDesc.pushConstantStagesMask = kShaderStageVertex;
    pipelineDesc.rasterizationState.cullMode = CullModeFlagBits::None;
    pipelineDesc.depthStencilState.depthTestEnable = true;
    pipelineDesc.depthStencilState.depthWriteEnable = true;
    pipelineDesc.depthStencilState.depthCompareOp = ReverseZ::kNearerOrEqual;
    pipelineDesc.debugName = "VkLayeredDepthOnly";
    const PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());

    {
        RenderGraph::RGResourcePool persistent(device.get());
        RenderGraph::RGTransientPool transient(device.get());
        RenderGraph::RGUploadRing uploadRing(device.get(), 2, 4096);
        RenderGraph::RGFrame frame(device.get(), &persistent, &transient, &uploadRing);

        // Pass 1: whole-array attach (BaseLayer = 0, LayerCount = 4).
        // Four scalar per-layer depths match the vec4 GPU push-constant block layout.
        const std::array<float, kLayers> fullDepths = {0.25f, 0.5f, 0.75f, 0.875f};
        frame.BeginFrame(0);
        const RenderGraph::RGTexture rgDepthFull = frame.ImportExternalTexture(
            "VkLayeredDepth.Full", depth, ResourceState::Undefined, TextureFormat::D32_FLOAT, 1u, kLayers);
        frame.AddPass(
            "VkLayeredDepthFull", 0,
            [rgDepthFull](RenderGraph::RGPassBuilder& builder)
            {
                builder.AttachDepth(rgDepthFull,
                                    {.Load = RenderGraph::RGLoadOp::Clear, .Clear = {.Depth = ReverseZ::kClearFar}},
                                    RenderGraph::RGDepthAccess::ReadWrite,
                                    RenderGraph::RGRange{.BaseLayer = 0u, .LayerCount = kLayers});
                builder.PreventCulling();
            },
            [pipeline, &fullDepths](RenderGraph::RGContext& context)
            {
                context.Cmd->SetPipeline(pipeline);
                context.Cmd->SetViewport(0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim));
                context.Cmd->SetScissor(0, 0, kDim, kDim);
                context.Cmd->SetPushConstants(fullDepths);
                context.Cmd->Draw(3u, kLayers);
            });
        frame.AddPass(
            "VkLayeredDepthFullReadback", 1,
            [rgDepthFull](RenderGraph::RGPassBuilder& builder)
            {
                builder.Read(rgDepthFull, RenderGraph::RGTextureRead::CopySrc,
                             RenderGraph::RGRange{.BaseLayer = 0u, .LayerCount = kLayers});
                builder.PreventCulling();
            },
            [rgDepthFull, fullReadback](RenderGraph::RGContext& context)
            {
                const TextureHandle handle = context.GetTexture(rgDepthFull);
                for (uint32_t layer = 0u; layer < kLayers; ++layer)
                {
                    context.Cmd->CopyTextureSubresourceToBuffer(
                        handle, 0u, layer, fullReadback, kDim, kDim, 0u, 0u,
                        static_cast<size_t>(layer) * kSliceBytes);
                }
            });
        // Transition all slices to ShaderResource so Frame 2 transitions every layer into CopySrc.
        frame.AddPass(
            "VkLayeredDepthToSampled", 2,
            [rgDepthFull](RenderGraph::RGPassBuilder& builder)
            {
                builder.Read(rgDepthFull, RenderGraph::RGTextureRead::Sampled,
                             RenderGraph::RGRange{.BaseLayer = 0u, .LayerCount = kLayers});
                builder.PreventCulling();
            },
            [](RenderGraph::RGContext&) {});
        frame.Execute();
        device->WaitForIdle();

        const auto* fullMapped = static_cast<const uint8_t*>(device->MapBuffer(fullReadback));
        ASSERT_NE(fullMapped, nullptr);
        for (uint32_t layer = 0u; layer < kLayers; ++layer)
        {
            ExpectReadbackLayerDepth(fullMapped, static_cast<size_t>(layer) * kSliceBytes, kSliceBytes,
                                     layer, fullDepths[layer], "whole-array");
        }
        device->UnmapBuffer(fullReadback);

        // Pass 2: multi-layer sub-range attach (layers 1..2); outer layers 0 and 3 stay untouched.
        // Four scalar per-layer depths match the vec4 GPU push-constant block layout.
        const std::array<float, kLayers> subDepths = {0.125f, 0.625f, 0.0f, 0.0f};
        frame.BeginFrame(1);
        const RenderGraph::RGTexture rgDepthSub = frame.ImportExternalTexture(
            "VkLayeredDepth.Sub", depth, ResourceState::ShaderResource, TextureFormat::D32_FLOAT, 1u, kLayers);
        frame.AddPass(
            "VkLayeredDepthSubRange", 0,
            [rgDepthSub](RenderGraph::RGPassBuilder& builder)
            {
                builder.AttachDepth(rgDepthSub,
                                    {.Load = RenderGraph::RGLoadOp::Clear, .Clear = {.Depth = ReverseZ::kClearFar}},
                                    RenderGraph::RGDepthAccess::ReadWrite,
                                    RenderGraph::RGRange{.BaseLayer = 1u, .LayerCount = 2u});
                builder.PreventCulling();
            },
            [pipeline, &subDepths](RenderGraph::RGContext& context)
            {
                context.Cmd->SetPipeline(pipeline);
                context.Cmd->SetViewport(0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim));
                context.Cmd->SetScissor(0, 0, kDim, kDim);
                context.Cmd->SetPushConstants(subDepths);
                context.Cmd->Draw(3u, 2u);
            });
        frame.AddPass(
            "VkLayeredDepthSubRangeReadback", 1,
            [rgDepthSub](RenderGraph::RGPassBuilder& builder)
            {
                builder.Read(rgDepthSub, RenderGraph::RGTextureRead::CopySrc,
                             RenderGraph::RGRange{.BaseLayer = 0u, .LayerCount = kLayers});
                builder.PreventCulling();
            },
            [rgDepthSub, subReadback](RenderGraph::RGContext& context)
            {
                const TextureHandle handle = context.GetTexture(rgDepthSub);
                for (uint32_t layer = 0u; layer < kLayers; ++layer)
                {
                    context.Cmd->CopyTextureSubresourceToBuffer(
                        handle, 0u, layer, subReadback, kDim, kDim, 0u, 0u,
                        static_cast<size_t>(layer) * kSliceBytes);
                }
            });
        frame.Execute();
        device->WaitForIdle();

        const std::array<float, kLayers> expectedAfterSub = {0.25f, 0.125f, 0.625f, 0.875f};
        const auto* subMapped = static_cast<const uint8_t*>(device->MapBuffer(subReadback));
        ASSERT_NE(subMapped, nullptr);
        for (uint32_t layer = 0u; layer < kLayers; ++layer)
        {
            ExpectReadbackLayerDepth(subMapped, static_cast<size_t>(layer) * kSliceBytes, kSliceBytes,
                                     layer, expectedAfterSub[layer], "sub-range");
        }
        device->UnmapBuffer(subReadback);
    }

    device->DestroyPipeline(pipeline);
    device->DestroyBuffer(subReadback);
    device->DestroyBuffer(fullReadback);
    device->DestroyTexture(depth);
    EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    device->Shutdown();
}

// A 260-layer D32_FLOAT pass via a View2D attachment with layerCount == 0 exercises View2D-to-View2DArray
// promotion, remaining-layers resolution, 24-bit subresource layout keys, and gl_Layer past 255.
TEST(VulkanLayeredRendering, VertexShaderOutputLayerExceeds256Layers)
{
    const ScopedMaxSupportedSpirv restoreSpirvTarget{};
    std::string skipReason;
    auto device = CreateValidatingVulkanLayeredDevice(skipReason);
    if (!device)
    {
        GTEST_SKIP() << skipReason;
    }

    constexpr uint32_t kDim = 4u;
    constexpr uint32_t kLayers = 260u;
    if (device->GetCapabilities().maxRenderTargetArrayLayers < kLayers)
    {
        device->Shutdown();
        GTEST_SKIP() << "Vulkan maxRenderTargetArrayLayers is below 260";
    }

    static constexpr const char* kVertSource = R"(
#version 460
#extension GL_ARB_shader_viewport_layer_array : require
void main()
{
    vec2 pos = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0,
                    (gl_VertexIndex == 2) ? 3.0 : -1.0);
    int targetLayer = 0;
    float z = 0.25;
    if (gl_InstanceIndex == 1)
    {
        targetLayer = 256;
        z = 0.5;
    }
    else if (gl_InstanceIndex == 2)
    {
        targetLayer = 259;
        z = 0.75;
    }
    gl_Position = vec4(pos, z, 1.0);
    gl_Layer = targetLayer;
}
)";
    const std::vector<uint8_t> vertexSpirv =
        Tests::CompileGlsl(kVertSource, shaderc_vertex_shader, "vk-layered-260.vert");
    ASSERT_FALSE(vertexSpirv.empty());

    TextureDesc depthDesc{};
    depthDesc.width = kDim;
    depthDesc.height = kDim;
    depthDesc.arrayLayers = kLayers;
    depthDesc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    depthDesc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::TransferSrc);
    depthDesc.debugName = "VkLayered260DepthArray";
    const TextureHandle depth = device->CreateTexture(depthDesc);
    ASSERT_TRUE(depth.IsValid());

    struct LayerExpectation
    {
        uint32_t Layer;
        float Depth;
    };
    const std::array<LayerExpectation, 5> checks = {{
        {0u, 0.25f},
        {1u, ReverseZ::kClearFar},
        {255u, ReverseZ::kClearFar},
        {256u, 0.5f},
        {259u, 0.75f},
    }};
    constexpr size_t kSliceBytes = static_cast<size_t>(kDim) * static_cast<size_t>(kDim) * sizeof(float);
    const BufferHandle readback =
        device->CreateReadbackBuffer(checks.size() * kSliceBytes, "VkLayered260Readback");
    ASSERT_TRUE(readback.IsValid());

    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Graphics;
    pipelineDesc.vertexShader = vertexSpirv;
    pipelineDesc.depthAttachmentFormat = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    pipelineDesc.rasterizationState.cullMode = CullModeFlagBits::None;
    pipelineDesc.depthStencilState.depthTestEnable = true;
    pipelineDesc.depthStencilState.depthWriteEnable = true;
    pipelineDesc.depthStencilState.depthCompareOp = ReverseZ::kNearerOrEqual;
    pipelineDesc.debugName = "VkLayered260DepthOnly";
    const PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->Barrier(ResourceBarrier::CreateTextureBarrier(
        depth, ResourceState::Undefined, ResourceState::DepthWrite, 0u, 1u, 0u, kLayers));

    RenderPassDesc pass{};
    pass.depthTarget = depth;
    pass.clearDepth = true;
    pass.clearDepthValue = ReverseZ::kClearFar;
    pass.depthLoadOp = RenderPassDesc::LoadOp::Clear;
    pass.depthStoreOp = RenderPassDesc::StoreOp::Store;
    pass.useDepthView = true;
    // Request View2D with layerCount == 0 so VulkanCommandList promotes to View2DArray spanning all 260 slices.
    pass.depthViewDesc.viewType = TextureViewType::View2D;
    pass.depthViewDesc.aspect = TextureAspect::Depth;
    pass.depthViewDesc.baseLayer = 0u;
    pass.depthViewDesc.layerCount = 0u;

    commandList->BeginRenderPass(pass);
    commandList->SetPipeline(pipeline);
    commandList->SetViewport(0.0f, 0.0f, static_cast<float>(kDim), static_cast<float>(kDim));
    commandList->SetScissor(0, 0, kDim, kDim);
    commandList->Draw(3u, 3u);
    commandList->EndRenderPass();

    for (size_t slot = 0; slot < checks.size(); ++slot)
    {
        commandList->CopyTextureSubresourceToBuffer(
            depth, 0u, checks[slot].Layer, readback, kDim, kDim, 0u, 0u, slot * kSliceBytes);
    }
    commandList->End();
    device->ExecuteCommandLists({commandList.get()});
    device->WaitForIdle();

    const auto* mapped = static_cast<const uint8_t*>(device->MapBuffer(readback));
    ASSERT_NE(mapped, nullptr);
    for (size_t slot = 0; slot < checks.size(); ++slot)
    {
        ExpectReadbackLayerDepth(mapped, slot * kSliceBytes, kSliceBytes,
                                 checks[slot].Layer, checks[slot].Depth, "260-layer");
    }
    device->UnmapBuffer(readback);

    device->DestroyPipeline(pipeline);
    device->DestroyBuffer(readback);
    device->DestroyTexture(depth);
    EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    device->Shutdown();
}

} // namespace GameEngine::Rendering

#endif // RENDERING_HAS_VULKAN && RENDERING_HAS_SHADERC
