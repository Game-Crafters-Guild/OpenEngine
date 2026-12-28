// What a fragment function that can store to a buffer costs on this device. Full-target layers drawn nearest first
// under a depth test (FragmentStoreCost.glsl) are timed in four forms at one sample and at MSAA 4x. The test records
// each form's GPU time and its ratio to the base form with the device and the interface, and asserts no time limit.

#include "GpuSpanTiming.h"
#include "RecordedTestDevice.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/QueryPool.h"
#include "Rendering/Core/ReverseZ.h"
#include "Source/Materials/Shader/SpirvInstructions.h"
#include "Types/FormatNumber.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::TestUtils;

namespace
{

// Base reads the pixel's mark behind a run-time value that is false. StoreNeverRuns declares the marks writable and
// stores behind that value; StoreNeverRunsEarlyTests also declares early fragment tests; StoreRuns sets the value.
enum class FragmentStoreForm : uint32
{
    Base,
    StoreNeverRuns,
    StoreNeverRunsEarlyTests,
    StoreRuns,
};

constexpr std::array<FragmentStoreForm, 4> kForms = {FragmentStoreForm::Base, FragmentStoreForm::StoreNeverRuns,
                                                     FragmentStoreForm::StoreNeverRunsEarlyTests,
                                                     FragmentStoreForm::StoreRuns};
// The forms whose ratio to Base is recorded.
constexpr std::array<FragmentStoreForm, 3> kStoreForms = {
    FragmentStoreForm::StoreNeverRuns, FragmentStoreForm::StoreNeverRunsEarlyTests, FragmentStoreForm::StoreRuns};
// Mirror FRAGMENT_STORE_SHADER in FragmentStoreCost.glsl; StoreRuns runs the StoreNeverRuns shader.
constexpr std::array<const char*, 3> kShaderVariants = {"base", "store", "store_early_tests"};
constexpr std::array<uint32, 2> kSampleCounts = {1u, 4u};

// Mirror FragmentStoreParams in FragmentStoreCost.glsl.
struct FragmentStoreParams
{
    uint32 UsesMarks = 0;
    uint32 MarkMask = 0;
    uint32 TargetSide = 0;
};

constexpr uint32 kTargetSide = 2048u;
constexpr double kTargetMegapixels = double(kTargetSide) * double(kTargetSide) / 1.0e6;
// Full-target layers a pass draws, nearest first: with early depth tests one layer a pixel is shaded, without them
// every layer is. FragmentStoreCost.glsl spaces the layers' depths for at most 63.
constexpr uint32 kLayers = 8u;
static_assert(kLayers < 64u);
// Mirror kInputMask + 1 in FragmentStoreCost.glsl.
constexpr uint32 kShadingInputs = 4096u;
// A power of two not above the target's pixels, so a StoreRuns pass writes every mark.
constexpr uint32 kMarkWords = 1u << 20u;
static_assert(kMarkWords <= kTargetSide * kTargetSide);
constexpr uint32 kTimedRounds = 12u;

const char* FormName(FragmentStoreForm form)
{
    switch (form)
    {
    case FragmentStoreForm::Base:
        return "Base";
    case FragmentStoreForm::StoreNeverRuns:
        return "StoreNeverRuns";
    case FragmentStoreForm::StoreNeverRunsEarlyTests:
        return "StoreNeverRunsEarlyTests";
    case FragmentStoreForm::StoreRuns:
        return "StoreRuns";
    }
    return "Unknown";
}

const char* SamplesName(uint32 samplesIndex)
{
    return kSampleCounts[samplesIndex] == 1u ? "OneSample" : "Msaa4x";
}

uint32 ShaderOf(FragmentStoreForm form)
{
    return form == FragmentStoreForm::StoreRuns ? uint32(FragmentStoreForm::StoreNeverRuns) : uint32(form);
}

std::vector<uint8_t> ReadSpirv(const char* variant)
{
    std::ifstream file(std::string(FRAGMENT_STORE_COST_SPV_DIR) + "/fragment_store_cost_" + variant + ".spv",
                       std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

// Whether the SPIR-V module declares the EarlyFragmentTests execution mode for an entry point.
bool DeclaresEarlyFragmentTests(const std::vector<uint8_t>& spirv)
{
    constexpr uint32 kExecutionModeEarlyFragmentTests = 9;
    const std::optional<std::vector<uint32>> words = ReadSpirvWords(spirv);
    return words && SpirvExecutionModeOperands(*words, kExecutionModeEarlyFragmentTests).has_value();
}

// A span as it ran: its passes and its measured time, in ms.
struct SpanRun
{
    uint32 Passes = 0;
    double Ms = 0.0;
};
// The span of each form at each sample count in one round.
using RoundTimes = std::array<std::array<SpanRun, kSampleCounts.size()>, kForms.size()>;
// The passes a span of each form at each sample count.
using SpanPasses = std::array<std::array<uint32, kSampleCounts.size()>, kForms.size()>;

double MsPerPass(const RoundTimes& times, FragmentStoreForm form, uint32 samplesIndex)
{
    const SpanRun& span = times[uint32(form)][samplesIndex];
    return span.Ms / double(span.Passes);
}

// (form - Base) / the target's megapixels: what the form adds to Base for each megapixel of the target.
double ExtraMsPerTargetMegapixel(const RoundTimes& times, FragmentStoreForm form, uint32 samplesIndex)
{
    return (MsPerPass(times, form, samplesIndex) - MsPerPass(times, FragmentStoreForm::Base, samplesIndex)) /
           kTargetMegapixels;
}

double RatioToBase(const RoundTimes& times, FragmentStoreForm form, uint32 samplesIndex)
{
    return MsPerPass(times, form, samplesIndex) / MsPerPass(times, FragmentStoreForm::Base, samplesIndex);
}

// The decimals an answer prints a form's extra over Base and its spread with.
constexpr int kExtraDecimals = 4;

// Whether a store form differs from Base: "void" and why when Base's or the form's median span is short against the
// noise, else "yes" and the ratio when the form's extra over Base is more than kMinDifferenceOverSpread times its
// spread, else "no", the measured answer that it does not differ beyond the spread.
std::string DifferenceFromBase(double baseSpanMs, double formSpanMs, const MedianAndSpread& extra, double ratio)
{
    if (baseSpanMs < kMinSpanMs || formSpanMs < kMinSpanMs)
    {
        const bool baseIsShort = baseSpanMs < kMinSpanMs;
        return std::format("void: the {} spans are short against the noise, a median of {:.2f} ms against {:.0f} ms",
                           baseIsShort ? "Base" : "form's", baseIsShort ? baseSpanMs : formSpanMs, kMinSpanMs);
    }
    if (!(std::abs(extra.Value) > kMinDifferenceOverSpread * extra.Spread))
        return std::format("no: the extra over Base is within {} times its spread, {} against a spread of {} ms per "
                           "target megapixel",
                           kMinDifferenceOverSpread, FormatFixed(extra.Value, kExtraDecimals),
                           FormatFixed(extra.Spread, kExtraDecimals));
    return std::format("yes: {:.3f} times Base", ratio);
}

// Records the sample count's figures: each form's median passes a span and median span as they ran, its ms per target
// megapixel, and each store form's ratio to Base, as a median with its spread, and whether the form differs from Base.
void RecordSampleCountFigures(const std::vector<RoundTimes>& rounds, uint32 samplesIndex)
{
    const std::string samplesName = SamplesName(samplesIndex);
    std::array<double, kForms.size()> spanMs{};
    for (FragmentStoreForm form : kForms)
    {
        const std::string key = std::string(FormName(form)) + "." + samplesName;
        const double passes = Median(FigureOfEachRound(rounds, [&](const RoundTimes& times)
                                                       { return double(times[uint32(form)][samplesIndex].Passes); }));
        spanMs[uint32(form)] = Median(
            FigureOfEachRound(rounds, [&](const RoundTimes& times) { return times[uint32(form)][samplesIndex].Ms; }));
        ::testing::Test::RecordProperty(key + ".passesPerSpan", int(std::lround(passes)));
        ::testing::Test::RecordProperty(key + ".spanMs", std::format("{:.2f}", spanMs[uint32(form)]));
        RecordMedianAndSpread(key + ".msPerTargetMegapixel",
                              FigureOfEachRound(rounds, [&](const RoundTimes& times)
                                                { return MsPerPass(times, form, samplesIndex) / kTargetMegapixels; }),
                              4);
    }
    for (FragmentStoreForm form : kStoreForms)
    {
        const std::string key = std::string(FormName(form)) + "." + samplesName;
        const std::vector<double> ratios =
            FigureOfEachRound(rounds, [&](const RoundTimes& times) { return RatioToBase(times, form, samplesIndex); });
        RecordMedianAndSpread(key + ".ratioToBase", ratios, 3);
        const MedianAndSpread extra = MedianAndSpreadOf(FigureOfEachRound(
            rounds, [&](const RoundTimes& times) { return ExtraMsPerTargetMegapixel(times, form, samplesIndex); }));
        ::testing::Test::RecordProperty(key + ".differsFromBase",
                                        DifferenceFromBase(spanMs[uint32(FragmentStoreForm::Base)],
                                                           spanMs[uint32(form)], extra, Median(ratios)));
    }
}

class FragmentStoreCost : public ::testing::TestWithParam<GraphicsAPI>
{
  protected:
    void SetUp() override
    {
        DeviceDesc desc{};
        desc.preferredAPI = GetParam();
        desc.enableSwapchain = false;
        desc.enableDynamicRendering = true;
        std::string skipReason;
        m_Device = TestUtils::AcquireRecordedTestDevice(desc, m_OwnDevice, skipReason);
        if (!m_Device)
            GTEST_SKIP() << skipReason;
        const std::vector<uint8_t> vertex = ReadSpirv("vertex");
        ASSERT_FALSE(vertex.empty()) << "the fragment store cost shaders are missing from "
                                     << FRAGMENT_STORE_COST_SPV_DIR;
        m_VertexShader = std::make_shared<const std::vector<uint8_t>>(vertex);
        ASSERT_NO_FATAL_FAILURE(CreateBuffers());
        ASSERT_NO_FATAL_FAILURE(CreateSet());
        for (uint32 samplesIndex = 0; samplesIndex < kSampleCounts.size(); ++samplesIndex)
        {
            ASSERT_NO_FATAL_FAILURE(CreateTargets(samplesIndex));
            for (uint32 shader = 0; shader < kShaderVariants.size(); ++shader)
                ASSERT_NO_FATAL_FAILURE(CreatePipeline(shader, samplesIndex));
        }
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (BufferHandle buffer : {m_Inputs, m_Marks})
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        for (const SampleTargets& targets : m_Targets)
            for (TextureHandle texture : {targets.Color, targets.Depth})
                if (texture.IsValid())
                    m_Device->DestroyTexture(texture);
        if (m_Set.IsValid())
            m_Device->DestroyDescriptorSet(m_Set);
        if (m_OwnDevice)
            m_OwnDevice->Shutdown();
    }

    BufferHandle CreateStorageBuffer(size_t bytes, const char* name)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = static_cast<uint32>(BufferUsage::Storage) | static_cast<uint32>(BufferUsage::TransferDst) |
                     static_cast<uint32>(BufferUsage::TransferSrc);
        desc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        desc.debugName = name;
        return m_Device->CreateBuffer(desc);
    }

    // The inputs rise from 0 to under 1 through the buffer; the marks start at zero.
    void CreateBuffers()
    {
        std::vector<float32> inputs(size_t(kShadingInputs) * 4u);
        for (size_t i = 0; i < inputs.size(); ++i)
            inputs[i] = float32(i) / float32(inputs.size());
        m_Inputs = CreateStorageBuffer(inputs.size() * sizeof(float32), "FragmentStoreCost.Inputs");
        ASSERT_TRUE(m_Inputs.IsValid());
        m_Device->UpdateBuffer(m_Inputs, 0, inputs.size() * sizeof(float32), inputs.data());
        m_Marks = CreateStorageBuffer(size_t(kMarkWords) * sizeof(uint32), "FragmentStoreCost.Marks");
        ASSERT_TRUE(m_Marks.IsValid());
        ClearMarks();
    }

    void ClearMarks()
    {
        const std::vector<uint32> zeros(kMarkWords, 0u);
        m_Device->UpdateBuffer(m_Marks, 0, zeros.size() * sizeof(uint32), zeros.data());
    }

    // One set for every form: the inputs at binding 0 and the marks at binding 1, both storage buffers.
    void CreateSet()
    {
        DescriptorSetLayoutDesc layout{};
        layout.debugName = "FragmentStoreCost.SetLayout";
        for (uint32 binding = 0; binding < 2u; ++binding)
        {
            DescriptorBinding entry{};
            entry.binding = binding;
            entry.type = DescriptorType::StorageBuffer;
            entry.count = 1u;
            entry.shaderStages = kShaderStageFragment;
            layout.bindings.push_back(entry);
        }
        m_SetLayout = m_Device->InternDescriptorSetLayout(layout);
        DescriptorSetDesc setDesc{};
        setDesc.layout = layout;
        setDesc.debugName = "FragmentStoreCost.Set";
        m_Set = m_Device->CreateDescriptorSet(setDesc);
        ASSERT_TRUE(m_Set.IsValid());
        m_Device->UpdateStorageBufferBinding(m_Set, 0, m_Inputs, 0, size_t(kShadingInputs) * 4u * sizeof(float32));
        m_Device->UpdateStorageBufferBinding(m_Set, 1, m_Marks, 0, size_t(kMarkWords) * sizeof(uint32));
    }

    TextureHandle CreateTarget(TextureFormat format, uint32 usage, uint32 samplesIndex, const char* name)
    {
        TextureDesc desc{};
        desc.width = kTargetSide;
        desc.height = kTargetSide;
        desc.format = static_cast<uint32>(format);
        desc.usage = usage;
        desc.sampleCount = kSampleCounts[samplesIndex];
        desc.persistent = true;
        desc.debugName = name;
        return m_Device->CreateTexture(desc);
    }

    void CreateTargets(uint32 samplesIndex)
    {
        SampleTargets& targets = m_Targets[samplesIndex];
        targets.Color = CreateTarget(TextureFormat::RGBA8_UNORM,
                                     static_cast<uint32>(TextureUsage::RenderTarget) |
                                         static_cast<uint32>(TextureUsage::TransferSrc),
                                     samplesIndex, "FragmentStoreCost.Color");
        targets.Depth = CreateTarget(TextureFormat::D32_FLOAT, static_cast<uint32>(TextureUsage::DepthStencil),
                                     samplesIndex, "FragmentStoreCost.Depth");
        ASSERT_TRUE(targets.Color.IsValid()) << SamplesName(samplesIndex);
        ASSERT_TRUE(targets.Depth.IsValid()) << SamplesName(samplesIndex);
    }

    void CreatePipeline(uint32 shader, uint32 samplesIndex)
    {
        const std::vector<uint8_t> fragment = ReadSpirv(kShaderVariants[shader]);
        ASSERT_FALSE(fragment.empty()) << kShaderVariants[shader];
        const std::string name =
            std::format("FragmentStoreCost.{}.{}", kShaderVariants[shader], SamplesName(samplesIndex));
        GraphicsPipelineDesc pipeline{};
        pipeline.Kind = GraphicsPipelineKind::VertexFragment;
        pipeline.VertexShader = m_VertexShader;
        pipeline.PixelShader = std::make_shared<const std::vector<uint8_t>>(fragment);
        pipeline.Topology = PrimitiveTopology::TriangleList;
        pipeline.Rasterization.cullMode = CullModeFlagBits::None;
        pipeline.DepthStencil.depthTestEnable = true;
        pipeline.DepthStencil.depthWriteEnable = true;
        pipeline.DepthStencil.depthCompareOp = ReverseZ::kNearerOrEqual;
        pipeline.ColorBlend.attachments.push_back(ColorBlendAttachmentState{});
        DynamicStateInfo dynamicState{};
        dynamicState.states = {DynamicState::Viewport, DynamicState::Scissor};
        pipeline.DynamicState = std::move(dynamicState);
        pipeline.PushConstants = {0u, uint32(sizeof(FragmentStoreParams)), kShaderStageFragment};
        pipeline.DescriptorSetLayouts.push_back(m_SetLayout);
        pipeline.DebugName = name;
        PipelineFormatKey formats{};
        formats.ColorFormats[0] = TextureFormat::RGBA8_UNORM;
        formats.ColorCount = 1;
        formats.DepthFormat = TextureFormat::D32_FLOAT;
        formats.RasterizationSamples = uint8_t(kSampleCounts[samplesIndex]);
        PipelineHandle& handle = m_Pipelines[shader][samplesIndex];
        handle = m_Device->GetOrCreateGraphicsPipeline(m_Device->InternGraphicsPipeline(pipeline), formats);
        ASSERT_TRUE(handle.IsValid()) << name;
    }

    static FragmentStoreParams ParamsOf(FragmentStoreForm form)
    {
        return {form == FragmentStoreForm::StoreRuns ? 1u : 0u, kMarkWords - 1u, kTargetSide};
    }

    // A pass of the form: its shader with its params.
    void RecordPass(CommandList& list, FragmentStoreForm form, uint32 samplesIndex)
    {
        RecordShaderPass(list, ShaderOf(form), ParamsOf(form), samplesIndex);
    }

    // One render pass that clears color and depth and draws kLayers full-target layers, nearest first. The pass first
    // waits for its targets' last writes, as the render graph orders two passes that write one target.
    void RecordShaderPass(CommandList& list, uint32 shader, const FragmentStoreParams& params, uint32 samplesIndex)
    {
        SampleTargets& targets = m_Targets[samplesIndex];
        list.BarrierBatch(
            {ResourceBarrier::CreateTextureBarrier(targets.Color, targets.ColorState, ResourceState::RenderTarget),
             ResourceBarrier::CreateTextureBarrier(targets.Depth, targets.DepthState, ResourceState::DepthWrite)});
        targets.ColorState = ResourceState::RenderTarget;
        targets.DepthState = ResourceState::DepthWrite;
        const PipelineHandle pipeline = m_Pipelines[shader][samplesIndex];
        RenderPassDesc renderPass{};
        renderPass.colorTargets[0] = targets.Color;
        renderPass.colorTargetCount = 1;
        renderPass.clearColor[0] = true;
        // Alpha 1 reads back as 255, no layer, so a pixel that no layer drew fails the plumbing test.
        renderPass.clearColorValue[0].a = 1.0f;
        renderPass.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        renderPass.depthTarget = targets.Depth;
        renderPass.clearDepth = true;
        renderPass.clearDepthValue = ReverseZ::kClearFar;
        renderPass.depthStoreOp = RenderPassDesc::StoreOp::DontCare;
        list.BeginRenderPass(renderPass);
        list.SetViewport(0, 0, float(kTargetSide), float(kTargetSide));
        list.SetScissor(0, 0, kTargetSide, kTargetSide);
        list.SetPipeline(pipeline);
        list.BindDescriptorSet(0, m_Set, pipeline);
        list.SetPushConstants(params);
        list.Draw(3, kLayers);
        list.EndRenderPass();
    }

    // One timed span of the form with an untimed Base pass at its sample count on each side.
    void TimeSpan(IQueryPool& pool, FragmentStoreForm form, uint32 samplesIndex, uint32 passes, const std::string& name,
                  double& outMs)
    {
        TimeSpanOfPasses(
            *m_Device, pool, passes,
            [&](CommandList& list) { RecordPass(list, FragmentStoreForm::Base, samplesIndex); },
            [&](CommandList& list) { RecordPass(list, form, samplesIndex); }, name, outMs);
    }

    // The rounds at each form's `passesPerSpan` at each sample count. Round 0 is not recorded: its spans, run among the
    // other forms with the clock up, set each form's passes a span of the recorded rounds.
    void MeasureRounds(IQueryPool& pool, bool encoderSpans, SpanPasses& passesPerSpan, std::vector<RoundTimes>& outRounds)
    {
        constexpr uint32 kSpansPerRound = uint32(kForms.size() * kSampleCounts.size());
        for (uint32 round = 0; round < kTimedRounds; ++round)
        {
            // Each round starts at another span, so no form always runs first or last.
            RoundTimes times{};
            for (uint32 order = 0; order < kSpansPerRound; ++order)
            {
                const uint32 index = (order + round) % kSpansPerRound;
                const FragmentStoreForm form = kForms[index % kForms.size()];
                const uint32 samplesIndex = index / uint32(kForms.size());
                const uint32 passes = passesPerSpan[uint32(form)][samplesIndex];
                const std::string name =
                    std::format("{}.{} round {}", FormName(form), SamplesName(samplesIndex), round);
                double spanMs = 0.0;
                ASSERT_NO_FATAL_FAILURE(TimeSpan(pool, form, samplesIndex, passes, name, spanMs));
                EXPECT_GT(spanMs, 0.0) << name;
                times[uint32(form)][samplesIndex] = {passes, spanMs};
            }
            if (round > 0u)
            {
                outRounds.push_back(times);
                continue;
            }
            for (FragmentStoreForm form : kForms)
                for (uint32 samplesIndex = 0; samplesIndex < kSampleCounts.size(); ++samplesIndex)
                {
                    uint32& passes = passesPerSpan[uint32(form)][samplesIndex];
                    const double spanMs = MsPerPass(times, form, samplesIndex) * double(passes);
                    const std::string name = std::format("round 0 {}.{}", FormName(form), SamplesName(samplesIndex));
                    ASSERT_NO_FATAL_FAILURE(PassesPerSpanFor(spanMs, passes, encoderSpans, name, passes));
                }
        }
    }

    // One pass of the shader with `params` at one sample from zeroed marks: the layer each pixel kept (the color's
    // alpha byte) and the marks after the pass.
    void DrawOnce(uint32 shader, const FragmentStoreParams& params, const std::string& name,
                  std::vector<uint8_t>& outLayers, std::vector<uint32>& outMarks)
    {
        ClearMarks();
        constexpr size_t kPixels = size_t(kTargetSide) * kTargetSide;
        constexpr size_t kColorBytes = kPixels * 4u;
        constexpr size_t kMarkBytes = size_t(kMarkWords) * sizeof(uint32);
        const BufferHandle colorReadback = m_Device->CreateReadbackBuffer(kColorBytes, "FragmentStoreCost.ColorReadback");
        const BufferHandle markReadback = m_Device->CreateReadbackBuffer(kMarkBytes, "FragmentStoreCost.MarkReadback");
        SampleTargets& targets = m_Targets[0];
        auto list = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        list->Begin();
        RecordShaderPass(*list, shader, params, 0u);
        list->BarrierBatch(
            {ResourceBarrier::CreateTextureBarrier(targets.Color, ResourceState::RenderTarget, ResourceState::CopySource),
             ResourceBarrier::CreateBufferBarrier(m_Marks, ResourceState::UnorderedAccess, ResourceState::CopySource)});
        targets.ColorState = ResourceState::CopySource;
        list->CopyTextureToBuffer(targets.Color, colorReadback, kTargetSide, kTargetSide);
        list->CopyBuffer(m_Marks, markReadback, kMarkBytes);
        list->End();
        m_Device->ExecuteCommandLists({list.get()});
        m_Device->WaitForIdle();
        outLayers.assign(kPixels, 0u);
        outMarks.assign(kMarkWords, 0u);
        const auto* color = static_cast<const uint8_t*>(m_Device->MapBuffer(colorReadback));
        if (color != nullptr)
            for (size_t pixel = 0; pixel < kPixels; ++pixel)
                outLayers[pixel] = color[pixel * 4u + 3u];
        m_Device->UnmapBuffer(colorReadback);
        const void* marks = m_Device->MapBuffer(markReadback);
        if (marks != nullptr)
            std::memcpy(outMarks.data(), marks, kMarkBytes);
        m_Device->UnmapBuffer(markReadback);
        m_Device->DestroyBuffer(colorReadback);
        m_Device->DestroyBuffer(markReadback);
        ASSERT_NE(color, nullptr) << name << ": the color readback did not map";
        ASSERT_NE(marks, nullptr) << name << ": the marks readback did not map";
    }

    struct SampleTargets
    {
        TextureHandle Color{};
        TextureHandle Depth{};
        ResourceState ColorState = ResourceState::Undefined;
        ResourceState DepthState = ResourceState::Undefined;
    };

    std::unique_ptr<IDevice> m_OwnDevice;
    IDevice* m_Device = nullptr;
    std::shared_ptr<const std::vector<uint8_t>> m_VertexShader;
    BufferHandle m_Inputs{};
    BufferHandle m_Marks{};
    DescriptorSetLayoutId m_SetLayout{};
    DescriptorSetHandle m_Set{};
    std::array<SampleTargets, kSampleCounts.size()> m_Targets{};
    std::array<std::array<PipelineHandle, kSampleCounts.size()>, kShaderVariants.size()> m_Pipelines{};
};

// The answer the host test expects for a form that does not differ from Base: the factor from
// kMinDifferenceOverSpread, and the extra and the spread as printed.
std::string ExpectedNoAnswer(std::string_view extra, std::string_view spread)
{
    return std::format("no: the extra over Base is within {} times its spread, {} against a spread of {} ms per target "
                       "megapixel",
                       kMinDifferenceOverSpread, extra, spread);
}

} // namespace

TEST(FragmentStoreCostFigures, AFormDiffersBeyondTheFactorTimesItsSpreadDoesNotWithinItAndIsVoidWhenEitherSpanIsShort)
{
    const MedianAndSpread farOverSpread{0.4, 0.05};
    EXPECT_EQ(DifferenceFromBase(16.0, 16.0, farOverSpread, 7.52), "yes: 7.520 times Base");
    EXPECT_EQ(DifferenceFromBase(16.0, 16.0, {-0.004, 0.003}, 0.99), ExpectedNoAnswer("-0.004", "0.003"));
    // An extra that rounds to zero prints without a sign.
    EXPECT_EQ(DifferenceFromBase(16.0, 16.0, {-0.00004, 0.0022}, 1.0), ExpectedNoAnswer("0", "0.0022"));
    EXPECT_EQ(DifferenceFromBase(7.9, 16.0, farOverSpread, 7.52),
              "void: the Base spans are short against the noise, a median of 7.90 ms against 8 ms");
    EXPECT_EQ(DifferenceFromBase(16.0, 7.5, farOverSpread, 7.52),
              "void: the form's spans are short against the noise, a median of 7.50 ms against 8 ms");
    // At exactly kMinDifferenceOverSpread times its spread, and at a spread of 0 with no extra, a form does not
    // differ; a span of exactly kMinSpanMs is not short.
    const double extraAtTheFactor = kMinDifferenceOverSpread * 0.25;
    EXPECT_EQ(DifferenceFromBase(kMinSpanMs, kMinSpanMs, {extraAtTheFactor, 0.25}, 1.5),
              ExpectedNoAnswer(FormatFixed(extraAtTheFactor, kExtraDecimals), "0.25"));
    EXPECT_EQ(DifferenceFromBase(16.0, 16.0, {0.0, 0.0}, 1.0), ExpectedNoAnswer("0", "0"));
}

// Only StoreNeverRunsEarlyTests runs a shader that declares early fragment tests. The two store shaders can leave the
// same marks and times on a GPU, so the SPIR-V that each form's pipeline is built from tells them apart.
TEST(FragmentStoreCostShaders, OnlyTheEarlyTestsFormsShaderDeclaresEarlyFragmentTests)
{
    for (FragmentStoreForm form : kForms)
    {
        const std::vector<uint8_t> fragment = ReadSpirv(kShaderVariants[ShaderOf(form)]);
        ASSERT_FALSE(fragment.empty()) << FormName(form);
        EXPECT_EQ(DeclaresEarlyFragmentTests(fragment), form == FragmentStoreForm::StoreNeverRunsEarlyTests)
            << FormName(form);
    }
}

// Each form keeps the nearest layer at every pixel, so its depth test holds, and only StoreRuns writes the marks. With
// the marks in use, each shader leaves the marks of its kind, so Base and the store forms cannot swap shaders.
TEST_P(FragmentStoreCost, EachFormKeepsTheNearestLayerAndOnlyStoreRunsWritesTheMarks)
{
    std::vector<uint8_t> layers;
    std::vector<uint32> marks;
    for (FragmentStoreForm form : kForms)
    {
        ASSERT_NO_FATAL_FAILURE(DrawOnce(ShaderOf(form), ParamsOf(form), FormName(form), layers, marks));
        const auto pixelsNotNearest = std::count_if(layers.begin(), layers.end(), [](uint8_t layer) { return layer != 0u; });
        EXPECT_EQ(pixelsNotNearest, 0) << FormName(form);
        const auto marksWritten = std::count_if(marks.begin(), marks.end(), [](uint32 mark) { return mark != 0u; });
        EXPECT_EQ(marksWritten, form == FragmentStoreForm::StoreRuns ? std::ptrdiff_t(kMarkWords) : 0) << FormName(form);
    }
    // Each form's shader through ShaderOf with the marks in use: Base's only reads the marks, and every store form's
    // writes every mark.
    for (FragmentStoreForm form : kForms)
    {
        const std::string name = std::string(FormName(form)) + "'s shader with the marks in use";
        ASSERT_NO_FATAL_FAILURE(DrawOnce(ShaderOf(form), ParamsOf(FragmentStoreForm::StoreRuns), name, layers, marks));
        const auto marksWritten = std::count_if(marks.begin(), marks.end(), [](uint32 mark) { return mark != 0u; });
        EXPECT_EQ(marksWritten, form == FragmentStoreForm::Base ? 0 : std::ptrdiff_t(kMarkWords)) << name;
        // With early tests a fragment runs only after it passes the depth test. Layer 0 is nearest and drawn first at
        // every pixel, so it is the only layer shaded and every mark holds its layer + 1, exactly 1.
        if (form == FragmentStoreForm::StoreNeverRunsEarlyTests)
            EXPECT_EQ(std::count_if(marks.begin(), marks.end(), [](uint32 mark) { return mark != 1u; }), 0) << name;
    }
}

// Use --gtest_also_run_disabled_tests for a quiet Release measurement. The readback checks run by default.
TEST_P(FragmentStoreCost, DISABLED_RecordsEachFormsGpuTimePerMegapixel)
{
    IQueryPool* pool = m_Device->GetQueryPool();
    if (pool == nullptr || !pool->IsValid())
        GTEST_SKIP() << "the device has no timestamp pool";
    const bool encoderSpans = pool->GetTimestampSemantics() == TimestampSemantics::EncoderSpan;
    RecordProperty("timestamps", encoderSpans ? "EncoderSpan" : "PipelinePoint");
    RecordProperty("megapixels", std::format("{:.3f}", kTargetMegapixels));
    RecordProperty("layers", int(kLayers));
    RecordProperty("rounds", int(kTimedRounds - 1u));

    // Warm the clock and the caches, then time a short span of each form at each sample count: round 0's passes a span.
    SpanPasses passesPerSpan{};
    {
        auto list = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        list->Begin();
        for (uint32 samplesIndex = 0; samplesIndex < kSampleCounts.size(); ++samplesIndex)
            for (uint32 pass = 0; pass < kWarmPasses; ++pass)
                RecordPass(*list, FragmentStoreForm::Base, samplesIndex);
        list->End();
        m_Device->ExecuteCommandLists({list.get()});
        m_Device->WaitForIdle();
    }
    for (FragmentStoreForm form : kForms)
        for (uint32 samplesIndex = 0; samplesIndex < kSampleCounts.size(); ++samplesIndex)
        {
            const std::string name = std::format("calibration {}.{}", FormName(form), SamplesName(samplesIndex));
            double spanMs = 0.0;
            ASSERT_NO_FATAL_FAILURE(TimeSpan(*pool, form, samplesIndex, kCalibrationPasses, name, spanMs));
            ASSERT_GT(spanMs, 0.0) << name;
            ASSERT_NO_FATAL_FAILURE(PassesPerSpanFor(spanMs, kCalibrationPasses, encoderSpans, name,
                                                     passesPerSpan[uint32(form)][samplesIndex]));
        }

    // A ratio is a measurement, not a pass mark: each is recorded with whether the form differs from Base, and none
    // fails the test.
    std::vector<RoundTimes> recorded;
    ASSERT_NO_FATAL_FAILURE(MeasureRounds(*pool, encoderSpans, passesPerSpan, recorded));
    for (uint32 samplesIndex = 0; samplesIndex < kSampleCounts.size(); ++samplesIndex)
        RecordSampleCountFigures(recorded, samplesIndex);
}

INSTANTIATE_TEST_SUITE_P(Interfaces, FragmentStoreCost, ::testing::ValuesIn(TestUtils::GraphicsInterfacesInThisBuild()),
                         TestUtils::GraphicsInterfaceInstanceName);
