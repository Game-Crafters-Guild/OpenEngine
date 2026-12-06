// The operator new requests of a warm Metal command list, and the return of its indirect-count arenas to the pool. A
// counted window holds only the list's own work: inside the encoder calls, the Metal driver makes requests of its own.

#include <gtest/gtest.h>

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"

#include "Memory/AllocationCountScope.h"

#include "../Source/Metal/MetalCommandList.h"
#include "../Source/Metal/MetalDevice.h"
#include "../Source/Metal/MetalIndirectCount/MetalIndirectCountResources.h"
#include "MetalTestDevice.h"
#include "TestGlslCompile.h"

#include <cstdint>
#include <vector>

using namespace GameEngine::Rendering;

#if RENDERING_HAS_SHADERC

namespace
{

using Tests::CompileGlsl;
using Tests::CreateHeadlessMetalDevice;

constexpr uint32_t kTargetSize = 16;
constexpr uint32_t kMaxDrawCount = 4;
// The word that the fill writes as the draw count. Its bytes differ, so the fill is a compute dispatch.
constexpr uint32_t kDrawCount = 1;

constexpr const char* kTriangleVertexShader = R"(
#version 450
void main()
{
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.5, 1.0);
}
)";
constexpr const char* kTriangleFragmentShader = R"(
#version 450
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(0.0, 1.0, 0.0, 1.0); }
)";

// A frame that writes the draw count with a fill and draws one triangle record through DrawIndexedIndirectCount, so
// its command buffer carries an indirect-count arena.
struct IndirectCountScene
{
    BufferHandle RecordBuffer;
    BufferHandle CountBuffer;
    BufferHandle IndexBuffer;
    TextureHandle Target;
    PipelineHandle Pipeline;
    RenderPassDesc Pass;

    bool IsValid() const
    {
        return RecordBuffer.IsValid() && CountBuffer.IsValid() && IndexBuffer.IsValid() && Target.IsValid() &&
               Pipeline.IsValid();
    }
};

PipelineHandle CreateTrianglePipeline(IDevice& device)
{
    PipelineDesc desc{};
    desc.type = PipelineType::Graphics;
    desc.vertexShader = CompileGlsl(kTriangleVertexShader, shaderc_vertex_shader, "triangle.vert");
    desc.pixelShader = CompileGlsl(kTriangleFragmentShader, shaderc_fragment_shader, "triangle.frag");
    desc.colorAttachmentFormats = {static_cast<uint32_t>(TextureFormat::BGRA8_UNORM)};
    desc.rasterizationState.cullMode = CullModeFlagBits::None;
    desc.depthStencilState.depthTestEnable = false;
    desc.depthStencilState.depthWriteEnable = false;
    desc.debugName = "MetalCommandListAllocations.Triangle";
    return device.CreatePipeline(desc);
}

IndirectCountScene CreateIndirectCountScene(IDevice& device)
{
    IndirectCountScene scene;
    const std::vector<MTL::DrawIndexedPrimitivesIndirectArguments> records(
        kMaxDrawCount, MTL::DrawIndexedPrimitivesIndirectArguments{3, 1, 0, 0, 0});
    const uint16_t indices[3] = {0, 1, 2};
    BufferDesc recordDesc{};
    recordDesc.size = records.size() * sizeof(MTL::DrawIndexedPrimitivesIndirectArguments);
    recordDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::Indirect);
    scene.RecordBuffer = device.CreateBuffer(recordDesc);
    // The fill of each frame writes the count before the translation reads it.
    BufferDesc countDesc{};
    countDesc.size = sizeof(kDrawCount);
    countDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::Indirect | BufferUsage::TransferDst);
    scene.CountBuffer = device.CreateBuffer(countDesc);
    BufferDesc indexDesc{};
    indexDesc.size = sizeof(indices);
    indexDesc.usage = static_cast<uint32_t>(BufferUsage::Index);
    scene.IndexBuffer = device.CreateBuffer(indexDesc);
    TextureDesc targetDesc{};
    targetDesc.width = kTargetSize;
    targetDesc.height = kTargetSize;
    targetDesc.format = static_cast<uint32_t>(TextureFormat::BGRA8_UNORM);
    targetDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget);
    scene.Target = device.CreateTexture(targetDesc);
    scene.Pipeline = CreateTrianglePipeline(device);
    if (scene.IsValid())
    {
        device.UpdateBuffer(scene.RecordBuffer, 0, recordDesc.size, records.data());
        device.UpdateBuffer(scene.IndexBuffer, 0, indexDesc.size, indices);
    }
    scene.Pass.colorTargets[0] = scene.Target;
    scene.Pass.colorTargetCount = 1;
    scene.Pass.clearColor[0] = true;
    scene.Pass.mayDrawIndirectCount = true;
    return scene;
}

// Records the whole frame, from Begin to End.
void RecordIndirectCountFrame(CommandList& commandList, const IndirectCountScene& scene)
{
    commandList.Begin();
    commandList.FillBuffer(scene.CountBuffer, 0, sizeof(kDrawCount), kDrawCount);
    commandList.BeginRenderPass(scene.Pass);
    commandList.SetPipeline(scene.Pipeline);
    commandList.SetIndexBuffer(scene.IndexBuffer, IndexType::Uint16);
    commandList.DrawIndexedIndirectCount(scene.RecordBuffer, scene.CountBuffer, kMaxDrawCount,
                                         sizeof(MTL::DrawIndexedPrimitivesIndirectArguments));
    commandList.EndRenderPass();
    commandList.End();
}

void DestroyIndirectCountScene(IDevice& device, const IndirectCountScene& scene)
{
    device.DestroyPipeline(scene.Pipeline);
    device.DestroyTexture(scene.Target);
    device.DestroyBuffer(scene.IndexBuffer);
    device.DestroyBuffer(scene.CountBuffer);
    device.DestroyBuffer(scene.RecordBuffer);
}

} // namespace

// The list gives the indirect-count arena to its command buffer's completion when it hands the buffer over (Detach,
// the step of ExecuteCommandLists and QueueSubmit that ends the list). Once warm, Detach makes no operator new request.
TEST(MetalCommandListAllocations, HandingOverAWarmIndirectCountListAllocatesNothing)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
    {
        GTEST_SKIP() << "Metal backend unavailable";
    }
    const IndirectCountScene scene = CreateIndirectCountScene(*device);
    ASSERT_TRUE(scene.IsValid());

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    auto* metalList = static_cast<MetalCommandList*>(commandList.get());
    constexpr uint32_t kMeasuredFrames = 2;
    const uint32_t warmUpFrames = device->GetFramesInFlight();
    for (uint32_t frame = 0; frame < warmUpFrames + kMeasuredFrames; ++frame)
    {
        ASSERT_TRUE(device->BeginFrame());
        RecordIndirectCountFrame(*commandList, scene);
        MTL::CommandBuffer* commandBuffer = nullptr;
        uint64_t allocations = 0;
        {
            const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
            commandBuffer = metalList->Detach();
            allocations = scope.Count();
        }
        ASSERT_NE(commandBuffer, nullptr);
        commandBuffer->commit();
        commandBuffer->release();
        device->FinalizeFrame();
        if (frame >= warmUpFrames)
        {
            EXPECT_EQ(allocations, 0u) << "frame " << frame << ": handing over the command buffer allocated "
                                       << allocations << " times";
        }
    }
#if GE_DEBUG_INSTRUMENTATION
    // Each frame encoded a translation, so each hand-over gave an arena to the completion of its command buffer.
    EXPECT_EQ(metalList->DebugGetIndirectCountTranslationCount(), warmUpFrames + kMeasuredFrames);
#endif
    device->WaitForIdle();
    DestroyIndirectCountScene(*device, scene);
    device->Shutdown();
}

// The completion of each command buffer gives its arena back to the pool. With two pages of each kind, an arena that
// does not come back makes the pool create another one, which gets no pages, and the draws of its frame are skipped.
TEST(MetalCommandListAllocations, TheIndirectCountArenaReturnsToItsPoolWhenItsCommandBufferCompletes)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
    {
        GTEST_SKIP() << "Metal backend unavailable";
    }
    const IndirectCountScene scene = CreateIndirectCountScene(*device);
    ASSERT_TRUE(scene.IsValid());
    MetalIndirectCountResources& resources = *static_cast<MetalDevice&>(*device).GetIndirectCountResources();
    constexpr uint32_t kPagesOfEachKind = 2;
    resources.SetPageLimitsForTests({kPagesOfEachKind, kPagesOfEachKind});
    const uint64_t skippedBefore = device->GetSkippedIndirectDrawCount();

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    // More frames than the pages hold arenas, each frame complete before the next begins.
    constexpr uint32_t kFrames = 8;
    for (uint32_t frame = 0; frame < kFrames; ++frame)
    {
        ASSERT_TRUE(device->BeginFrame());
        RecordIndirectCountFrame(*commandList, scene);
        device->ExecuteCommandLists({commandList.get()});
        device->WaitForIdle();
        device->FinalizeFrame();
    }
    EXPECT_EQ(device->GetSkippedIndirectDrawCount() - skippedBefore, 0u)
        << "frames whose arena got no pages skipped their draws: an earlier arena did not return to the pool";
    resources.SetPageLimitsForTests({});
    device->WaitForIdle();
    DestroyIndirectCountScene(*device, scene);
    device->Shutdown();
}

#endif // RENDERING_HAS_SHADERC
