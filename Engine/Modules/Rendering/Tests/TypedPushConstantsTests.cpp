#include <gtest/gtest.h>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "TestUtils.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/CommandList.h"

using namespace GameEngine::Rendering;

// A GPU push-constant block: the raw floats pin its 32-byte layout.
struct SmallPC { float m0[4]; float m1[4]; };

TEST(TypedPushConstants, SetWithinDeclaredLimit) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan; dd.enableDynamicRendering = true;
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));

    // Minimal triangle shaders, fallback to default pipeline layout with 128B push
    // constants. The blobs are produced by the CompileShaders dependency into the
    // build output shader dir; a miss here is a build regression, not an
    // environment condition.
    std::vector<uint8_t> vs, fs;
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.vert.spv", vs)) << "triangle.vert.spv not found in CompileShaders output";
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.frag.spv", fs)) << "triangle.frag.spv not found in CompileShaders output";

    PipelineDesc p{}; p.type = PipelineType::Graphics; p.debugName = "TypedPC";
    p.vertexShader = vs; p.pixelShader = fs;
    p.colorAttachmentFormats = { (uint32_t)TextureFormat::RGBA8_UNORM };

    PipelineHandle ph = dev->CreatePipeline(p);
    ASSERT_TRUE(ph.IsValid());

    auto cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(cl != nullptr);
    cl->Begin();
    cl->SetPipeline(ph);

    SmallPC pc{};
    cl->SetPushConstants(pc);

    cl->End();
    // No validation of side-effects here; this is a smoke to ensure SetPushConstants compiles and uses declared/effective limit
    SUCCEED();
}

TEST(TypedPushConstants, NamedRanges_ByNameAndById_Succeeds) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan; dd.enableDynamicRendering = true;
    auto dev = DeviceFactory::CreateDevice(dd);
    if (!dev || !dev->Initialize(dd)) { GTEST_SKIP() << "Device init failed"; }

    std::vector<uint8_t> vs, fs;
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.vert.spv", vs));
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.frag.spv", fs));

    PipelineDesc p{}; p.type = PipelineType::Graphics; p.debugName = "PC_NamedRanges_Gfx";
    p.vertexShader = vs; p.pixelShader = fs;
    p.colorAttachmentFormats = { (uint32_t)TextureFormat::RGBA8_UNORM };

    PipelineDesc::PushConstantRangeDesc r1; r1.name = "Transform"; r1.size = 64; r1.stagesMask = 0; r1.offset = 0;
    PipelineDesc::PushConstantRangeDesc r2; r2.name = "Params";    r2.size = 32; r2.stagesMask = 0; r2.offset = 0;
    p.pushConstantRanges = { r1, r2 };

    PipelineHandle ph = dev->CreatePipeline(p);
    ASSERT_TRUE(ph.IsValid());

    auto cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(cl != nullptr);
    cl->Begin();
    cl->SetPipeline(ph);

    std::vector<uint8_t> transform(64, 0xAB);
    EXPECT_TRUE(cl->SetPushConstantsByName("Transform", transform.data(), transform.size(), 0));

    uint32_t paramsId = 0xFFFFFFFFu;
    ASSERT_TRUE(dev->FindPipelinePushConstantRangeId(ph, "Params", paramsId));
    struct ParamsSmall { uint32_t a, b, c, d; } params{};
    EXPECT_TRUE(cl->SetPushConstantsById(paramsId, params));

    cl->End();
}

// Where asserts are compiled in, the range assert stops the process. Elsewhere the write is refused:
// nothing is recorded and the call returns false.
TEST(TypedPushConstants, NamedRanges_OutOfBounds_ReturnsFalse) {
    // The child makes its own device: a forked copy of a process with driver threads is not safe to use.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableDynamicRendering = true;
    auto device = DeviceFactory::CreateDevice(deviceDesc);
    if (!device || !device->Initialize(deviceDesc)) { GTEST_SKIP() << "Device init failed"; }

    std::vector<uint8_t> vertexShader, fragmentShader;
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.vert.spv", vertexShader));
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.frag.spv", fragmentShader));

    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Graphics;
    pipelineDesc.debugName = "PC_NamedRanges_OOB";
    pipelineDesc.vertexShader = vertexShader;
    pipelineDesc.pixelShader = fragmentShader;
    pipelineDesc.colorAttachmentFormats = { (uint32_t)TextureFormat::RGBA8_UNORM };

    PipelineDesc::PushConstantRangeDesc transformRange;
    transformRange.name = "Transform";
    transformRange.size = 64;
    PipelineDesc::PushConstantRangeDesc paramsRange;
    paramsRange.name = "Params";
    paramsRange.size = 32;
    pipelineDesc.pushConstantRanges = { transformRange, paramsRange };

    PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(commandList != nullptr);
    commandList->Begin();
    commandList->SetPipeline(pipeline);

    std::vector<uint8_t> payload(40, 0xCD);
    [[maybe_unused]] bool written = true;
    EXPECT_DEBUG_DEATH(
        written = commandList->SetPushConstantsByName("Params", payload.data(), payload.size(), /*offset*/24),
        "Push constants write exceeds declared range size");
#if defined(NDEBUG)
    EXPECT_FALSE(written);
#endif

    commandList->End();
}

#if defined(NDEBUG)
// Keeps the error line of a refused push-constant write.
static void KeepRefusalLine(std::vector<std::string>& refusalLines, const Logger::LogMessage& message)
{
    if (message.Level == Logger::LogLevel::Error && message.Message.find("push constant write refused") != std::string::npos)
        refusalLines.push_back(message.Message);
}
#endif

// A refused write can repeat every frame, so the error line is written once for each range of a pipeline, not once
// for each call. Where asserts are compiled in, the first refused write stops the process: the test runs without them.
TEST(TypedPushConstants, NamedRanges_OutOfBounds_LogsOncePerRange) {
#ifndef NDEBUG
    GTEST_SKIP() << "the range assert stops the process at the first refused write where asserts are compiled in";
#else
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableDynamicRendering = true;
    auto device = DeviceFactory::CreateDevice(deviceDesc);
    if (!device || !device->Initialize(deviceDesc)) { GTEST_SKIP() << "Device init failed"; }

    std::vector<uint8_t> vertexShader, fragmentShader;
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.vert.spv", vertexShader));
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.frag.spv", fragmentShader));

    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Graphics;
    pipelineDesc.debugName = "PC_NamedRanges_OOB_Log";
    pipelineDesc.vertexShader = vertexShader;
    pipelineDesc.pixelShader = fragmentShader;
    pipelineDesc.colorAttachmentFormats = { (uint32_t)TextureFormat::RGBA8_UNORM };

    PipelineDesc::PushConstantRangeDesc transformRange;
    transformRange.name = "Transform";
    transformRange.size = 64;
    PipelineDesc::PushConstantRangeDesc paramsRange;
    paramsRange.name = "Params";
    paramsRange.size = 32;
    pipelineDesc.pushConstantRanges = { transformRange, paramsRange };

    PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());
    uint32_t transformId = 0;
    uint32_t paramsId = 0;
    ASSERT_TRUE(device->FindPipelinePushConstantRangeId(pipeline, "Transform", transformId));
    ASSERT_TRUE(device->FindPipelinePushConstantRangeId(pipeline, "Params", paramsId));
    // Identical descriptions share one pipeline, so the second pipeline declares a smaller Transform range.
    transformRange.size = 48;
    pipelineDesc.debugName = "PC_NamedRanges_OOB_Log_Second";
    pipelineDesc.pushConstantRanges = { transformRange, paramsRange };
    PipelineHandle secondPipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(secondPipeline.IsValid());
    ASSERT_NE(secondPipeline.id, pipeline.id);

    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* sinkView = sink.get();
    auto refusalLines = std::make_shared<std::vector<std::string>>();
    const std::uint64_t callbackId = sinkView->RegisterCallback(
        [refusalLines](const Logger::LogMessage& message) { KeepRefusalLine(*refusalLines, message); });
    Logger::Log::AddSink(std::move(sink));

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(commandList != nullptr);
    commandList->Begin();
    commandList->SetPipeline(pipeline);

    // Two refused writes to Params, by name and by id, then one to Transform.
    std::vector<uint8_t> payload(40, 0xCD);
    EXPECT_FALSE(commandList->SetPushConstantsByName("Params", payload.data(), payload.size(), /*offset*/24));
    EXPECT_FALSE(commandList->SetPushConstantsById(paramsId, payload.data(), payload.size(), /*offset*/24));
    EXPECT_FALSE(commandList->SetPushConstantsById(transformId, payload.data(), payload.size(), /*offset*/32));
    // A refused typed write reports the whole block, apart from range 0 of the same pipeline.
    commandList->SetPushConstants(std::array<std::uint8_t, 144>{});
    // The second pipeline reports its own Params range, which is range 1 there too.
    commandList->SetPipeline(secondPipeline);
    EXPECT_FALSE(commandList->SetPushConstantsByName("Params", payload.data(), payload.size(), /*offset*/24));
    commandList->End();

    Logger::Log::Flush(); // delivery to sinks is asynchronous
    sinkView->UnregisterCallback(callbackId);
    ASSERT_EQ(refusalLines->size(), 4u) << "one line for each range and block of each pipeline";
    EXPECT_NE((*refusalLines)[0].find("range 'Params'"), std::string::npos) << (*refusalLines)[0];
    EXPECT_NE((*refusalLines)[0].find("40 bytes at offset 24"), std::string::npos) << (*refusalLines)[0];
    EXPECT_NE((*refusalLines)[0].find("32 bytes"), std::string::npos) << (*refusalLines)[0];
    EXPECT_NE((*refusalLines)[1].find("range 'Transform'"), std::string::npos) << (*refusalLines)[1];
    EXPECT_NE((*refusalLines)[2].find("144 bytes at offset 0"), std::string::npos) << (*refusalLines)[2];
    EXPECT_NE((*refusalLines)[3].find("pipeline 'PC_NamedRanges_OOB_Log_Second'"), std::string::npos)
        << (*refusalLines)[3];
#endif
}

// A typed write larger than the pipeline's push-constant block is refused. The error line is written once for each
// pipeline, not once for each call. Where asserts are compiled in, the first refused write stops the process.
TEST(TypedPushConstants, BlockLargerThanPipeline_LogsOncePerPipeline) {
#ifndef NDEBUG
    GTEST_SKIP() << "the push-constant size assert stops the process at the first refused write where asserts are "
                    "compiled in";
#else
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableDynamicRendering = true;
    auto device = DeviceFactory::CreateDevice(deviceDesc);
    if (!device || !device->Initialize(deviceDesc)) { GTEST_SKIP() << "Device init failed"; }

    std::vector<uint8_t> vertexShader, fragmentShader;
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.vert.spv", vertexShader));
    ASSERT_TRUE(Tests::ReadSpirvBytes("triangle.frag.spv", fragmentShader));

    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Graphics;
    pipelineDesc.debugName = "PC_Block_OOB_Log";
    pipelineDesc.vertexShader = vertexShader;
    pipelineDesc.pixelShader = fragmentShader;
    pipelineDesc.colorAttachmentFormats = { (uint32_t)TextureFormat::RGBA8_UNORM };
    pipelineDesc.pushConstantSize = sizeof(SmallPC);
    PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());
    // Identical descriptions share one pipeline, so the second pipeline declares a smaller block.
    pipelineDesc.debugName = "PC_Block_OOB_Log_Second";
    pipelineDesc.pushConstantSize = sizeof(SmallPC) / 2;
    PipelineHandle secondPipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(secondPipeline.IsValid());
    ASSERT_NE(secondPipeline.id, pipeline.id);

    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* sinkView = sink.get();
    auto refusalLines = std::make_shared<std::vector<std::string>>();
    const std::uint64_t callbackId = sinkView->RegisterCallback(
        [refusalLines](const Logger::LogMessage& message) { KeepRefusalLine(*refusalLines, message); });
    Logger::Log::AddSink(std::move(sink));

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_TRUE(commandList != nullptr);
    commandList->Begin();
    commandList->SetPipeline(pipeline);

    // Two refused typed writes (the form with an offset), then a refused write without an offset to the second pipeline.
    const std::array<std::uint8_t, 48> wideBlock{};
    commandList->SetPushConstants(wideBlock);
    commandList->SetPushConstants(wideBlock);
    commandList->SetPipeline(secondPipeline);
    commandList->SetConstants(0, wideBlock.size(), wideBlock.data());
    commandList->End();

    Logger::Log::Flush(); // delivery to sinks is asynchronous
    sinkView->UnregisterCallback(callbackId);
    ASSERT_EQ(refusalLines->size(), 2u) << "one line for each pipeline";
    EXPECT_NE((*refusalLines)[0].find("48 bytes at offset 0"), std::string::npos) << (*refusalLines)[0];
    EXPECT_NE((*refusalLines)[0].find("32 bytes"), std::string::npos) << (*refusalLines)[0];
    EXPECT_NE((*refusalLines)[0].find("pipeline 'PC_Block_OOB_Log'"), std::string::npos) << (*refusalLines)[0];
    EXPECT_NE((*refusalLines)[1].find("pipeline 'PC_Block_OOB_Log_Second'"), std::string::npos)
        << (*refusalLines)[1];
#endif
}
