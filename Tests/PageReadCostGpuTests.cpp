// What one page read costs a fragment on this device. Full-screen passes (PageReadCost.glsl) read one height a
// pixel through the table in a storage buffer, through the table in an R32_UINT texture, or directly. The test
// records the GPU time of each form and pattern with the device and the interface, and asserts no time limit.

#include "CBTTerrain/CBTLayout.h"
#include "GpuSpanTiming.h"
#include "PageStreaming/PageStore/PageStoreFormat.h"
#include "RecordedTestDevice.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/QueryPool.h"
#include "Types/StringUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::TestUtils;

namespace
{

// Mirror the PAGE_READ_* forms of PageReadCost.glsl. Floor does a form's arithmetic and reads nothing; the last
// form keeps the texture's entries and fades but reads the header from the buffer, as TableInBuffer does.
enum class PageReadForm : uint32
{
    Floor,
    Direct,
    TableInBuffer,
    TableInTexture,
    TableInTextureHeaderInBuffer,
};

// Page-aligned: a pixel reads its own level-0 texel, so a 128-pixel square is one page. Scattered: a pixel reads
// the texel of a permutation of the pixels, so neighbors read different pages.
enum class PageReadPattern : uint32
{
    PageAligned,
    Scattered,
};

// Mirror PageReadParams in PageReadCost.glsl.
struct PageReadParams
{
    uint32 Pattern = 0;
    uint32 TargetSide = 0;
    uint32 BufferBase = 0;
    uint32 TableBase = 0;
    uint32 FadeBase = 0;
    uint32 SlotMultiplier = 0;
    uint32 PagesPerSide = 0;
    uint32 SlotsPerRow = 0;
    uint32 Level0Samples = 0;
};

// Large enough that a page-aligned pass is long against a timestamp's place on the GPU (the 2048 target's
// page-aligned spans did not resolve).
constexpr uint32 kTargetSide = 4096u;
constexpr double kTargetPixels = double(kTargetSide) * double(kTargetSide);
constexpr double kTargetMegapixels = kTargetPixels / 1.0e6;
constexpr uint32 kPagesPerSide = kTargetSide / PageStreaming::kPageOwnedSamples;
constexpr uint32 kSlotCount = kPagesPerSide * kPagesPerSide;
constexpr uint32 kSlotsPerRow = kPagesPerSide;
constexpr uint32 kCacheSide = kSlotsPerRow * PageStreaming::kPageStrideSamples;
// Odd, so page x kSlotMultiplier mod kSlotCount is a permutation: neighboring pages are far apart in the cache.
constexpr uint32 kSlotMultiplier = 167u;
// Mirror PAGE_READ_TABLE_WIDTH_SHIFT: the table texture's row is 1024 words.
constexpr uint32 kTableTextureWidth = 1024u;
constexpr uint32 kTableTextureRows = 16u;
constexpr uint32 kTableTextureBase = 4u * kTableTextureWidth;
constexpr uint32 kTableTextureFadeBase = 12u * kTableTextureWidth;
static_assert(kTableTextureBase + CBTTerrain::kCBTPageFadeOffsetWords + kSlotCount <= kTableTextureFadeBase);
static_assert(kTableTextureFadeBase + kSlotCount <= kTableTextureWidth * kTableTextureRows);
// The first round warms the pipelines and the caches and is not recorded; 21 recorded rounds have a middle one.
// With spans of kTargetSpanMs, both interfaces together take under about ten seconds at the first measurement.
constexpr uint32 kTimedRounds = 22u;
// A pattern whose direct read is not over kMinDifferenceOverSpread times its spread is measured again alone with
// Direct spans of twice the length, up to this many measurements in all (spans of 8 x kTargetSpanMs): a read cost
// that varies within a span averages over a longer one. Each measurement of a pattern takes about twice as long as
// the one before it.
constexpr uint32 kMostMeasurementsOfAPattern = 4u;
// A longer measurement whose median Direct time per pass differs from the last unrefused measurement by more than this
// factor does not stand. Normal warm-up stays around 1.2 times; a slowed GPU shifts passes far past this mark.
constexpr double kMaxPassTimeFactor = 1.5;
constexpr std::array<PageReadForm, 5> kForms = {PageReadForm::Floor, PageReadForm::Direct, PageReadForm::TableInBuffer,
                                                PageReadForm::TableInTexture, PageReadForm::TableInTextureHeaderInBuffer};
constexpr std::array<PageReadForm, 3> kLookups = {PageReadForm::TableInBuffer, PageReadForm::TableInTexture,
                                                  PageReadForm::TableInTextureHeaderInBuffer};
constexpr std::array<PageReadPattern, 2> kPatterns = {PageReadPattern::PageAligned, PageReadPattern::Scattered};

const char* FormName(PageReadForm form)
{
    switch (form)
    {
    case PageReadForm::Floor:
        return "Floor";
    case PageReadForm::Direct:
        return "Direct";
    case PageReadForm::TableInBuffer:
        return "TableInBuffer";
    case PageReadForm::TableInTexture:
        return "TableInTexture";
    case PageReadForm::TableInTextureHeaderInBuffer:
        return "TableInTextureHeaderInBuffer";
    }
    return "Unknown";
}

const char* PatternName(PageReadPattern pattern)
{
    return pattern == PageReadPattern::PageAligned ? "PageAligned" : "Scattered";
}

std::vector<uint8_t> ReadSpirv(const char* variant)
{
    std::ifstream file(std::string(PAGE_READ_COST_SPV_DIR) + "/page_read_cost_" + variant + ".spv", std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

// The slot that holds level-0 page (pageX, pageZ).
uint32 SlotOfPage(uint32 pageX, uint32 pageZ)
{
    return ((pageZ * kPagesPerSide + pageX) * kSlotMultiplier) & (kSlotCount - 1u);
}

// The region a lookup reads: the field's header, its one level's shape, then its entries (mirror the ring slot of
// cbt_layout.glsl binding 22, whose word 4 is the cache's slot count).
std::vector<uint32> TableRegionHeader()
{
    std::vector<uint32> words(CBTTerrain::kCBTPageFadeOffsetWords, 0u);
    const uint32 level0Samples = kPagesPerSide * PageStreaming::kPageOwnedSamples + 1u;
    words[0] = level0Samples;
    words[1] = level0Samples;
    words[2] = 1u;
    words[3] = kSlotsPerRow;
    words[4] = kSlotCount;
    words[CBTTerrain::kCBTPageHeaderWords + 1u] = kPagesPerSide;
    words[CBTTerrain::kCBTPageHeaderWords + 2u] = kPagesPerSide;
    return words;
}

std::vector<uint32> TableEntries()
{
    std::vector<uint32> entries(kSlotCount);
    for (uint32 pageZ = 0; pageZ < kPagesPerSide; ++pageZ)
        for (uint32 pageX = 0; pageX < kPagesPerSide; ++pageX)
            entries[pageZ * kPagesPerSide + pageX] = SlotOfPage(pageX, pageZ);
    return entries;
}

// Today's ring slot: header and shapes, one settled fade a slot, then the entries.
std::vector<uint32> TableBufferWords()
{
    std::vector<uint32> words = TableRegionHeader();
    words.insert(words.end(), kSlotCount, std::bit_cast<uint32>(1.0f));
    const std::vector<uint32> entries = TableEntries();
    words.insert(words.end(), entries.begin(), entries.end());
    return words;
}

// The table texture: the region (header, shapes, entries) at its base, the settled fades at theirs.
std::vector<uint32> TableTextureWords()
{
    std::vector<uint32> words(size_t(kTableTextureWidth) * kTableTextureRows, 0u);
    std::vector<uint32> region = TableRegionHeader();
    const std::vector<uint32> entries = TableEntries();
    region.insert(region.end(), entries.begin(), entries.end());
    std::copy(region.begin(), region.end(), words.begin() + kTableTextureBase);
    std::fill_n(words.begin() + kTableTextureFadeBase, kSlotCount, std::bit_cast<uint32>(1.0f));
    return words;
}

// The per-pass time of each form and pattern in one round, in ms.
using RoundTimes = std::array<std::array<double, kPatterns.size()>, kForms.size()>;

// One measurement of a pattern: its recorded rounds, timed at `PassesPerSpan` passes a span.
struct PatternRounds
{
    std::vector<RoundTimes> Rounds;
    uint32 PassesPerSpan = 0;
};

class PageReadCost : public ::testing::TestWithParam<GraphicsAPI>
{
  protected:
    void SetUp() override
    {
        DeviceDesc desc{};
        desc.preferredAPI = GetParam();
        desc.enableSwapchain = false;
        desc.enableDynamicRendering = true;
        std::string skipReason;
        // A device of its own, not the shared one: the timing test measures on a device no earlier test used.
        m_Device = TestUtils::CreateRecordedTestDevice(desc, skipReason);
        if (!m_Device)
            GTEST_SKIP() << skipReason;
        const std::vector<uint8_t> vertex = ReadSpirv("vertex");
        ASSERT_FALSE(vertex.empty()) << "the page read cost shaders are missing from " << PAGE_READ_COST_SPV_DIR;
        m_VertexShader = std::make_shared<const std::vector<uint8_t>>(vertex);
        ASSERT_NO_FATAL_FAILURE(CreateTarget());
        ASSERT_NO_FATAL_FAILURE(CreateCache());
        ASSERT_NO_FATAL_FAILURE(CreateTables());
        for (PageReadForm form : kForms)
            ASSERT_NO_FATAL_FAILURE(CreateForm(form));
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_TableBuffer.IsValid())
            m_Device->DestroyBuffer(m_TableBuffer);
        for (TextureHandle texture : {m_Target, m_Cache, m_TableTexture})
            if (texture.IsValid())
                m_Device->DestroyTexture(texture);
        for (SamplerHandle sampler : {m_LinearClamp, m_PointClamp})
            if (sampler.IsValid())
                m_Device->DestroySampler(sampler);
        m_Device->Shutdown();
    }

    void CreateTarget()
    {
        TextureDesc desc{};
        desc.width = kTargetSide;
        desc.height = kTargetSide;
        desc.format = static_cast<uint32>(TextureFormat::R32_FLOAT);
        desc.usage = static_cast<uint32>(TextureUsage::RenderTarget) | static_cast<uint32>(TextureUsage::TransferSrc);
        desc.persistent = true;
        desc.debugName = "PageReadCost.Target";
        m_Target = m_Device->CreateTexture(desc);
        ASSERT_TRUE(m_Target.IsValid());
    }

    TextureHandle UploadTexture(TextureFormat format, uint32 width, uint32 height, const void* texels, const char* name)
    {
        TextureDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.format = static_cast<uint32>(format);
        desc.usage = static_cast<uint32>(TextureUsage::ShaderResource) | static_cast<uint32>(TextureUsage::TransferDst);
        desc.persistent = true;
        desc.debugName = name;
        const TextureHandle texture = m_Device->CreateTexture(desc);
        if (!texture.IsValid())
            return texture;
        const size_t bytes = size_t(width) * height * sizeof(uint32);
        const BufferHandle staging = m_Device->CreateUploadBuffer(bytes, "PageReadCost.Staging");
        m_Device->UpdateBuffer(staging, 0, bytes, texels);
        auto list = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        list->Begin();
        list->CopyBufferToTextureSubresource(staging, texture, 0, 0, width, height, 0, size_t(width) * sizeof(uint32), 1,
                                             0, 0, 0, ResourceState::Undefined);
        list->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
        list->End();
        m_Device->ExecuteCommandLists({list.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(staging);
        return texture;
    }

    // Every cache texel holds its own index (to float precision), so a read from a wrong slot gives another height.
    void CreateCache()
    {
        std::vector<float32> texels(size_t(kCacheSide) * kCacheSide);
        for (size_t i = 0; i < texels.size(); ++i)
            texels[i] = float32(i);
        m_Cache = UploadTexture(TextureFormat::R32_FLOAT, kCacheSide, kCacheSide, texels.data(), "PageReadCost.Cache");
        ASSERT_TRUE(m_Cache.IsValid());
        m_LinearClamp = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("PageReadCost.LinearClamp"));
        m_PointClamp = m_Device->CreateSampler(SamplerDesc::PointClamp("PageReadCost.PointClamp"));
        ASSERT_TRUE(m_LinearClamp.IsValid());
        ASSERT_TRUE(m_PointClamp.IsValid());
    }

    void CreateTables()
    {
        m_TableBufferWords = TableBufferWords();
        BufferDesc desc{};
        desc.size = m_TableBufferWords.size() * sizeof(uint32);
        desc.usage = static_cast<uint32>(BufferUsage::Storage) | static_cast<uint32>(BufferUsage::TransferDst);
        desc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        desc.debugName = "PageReadCost.TableBuffer";
        m_TableBuffer = m_Device->CreateBuffer(desc);
        ASSERT_TRUE(m_TableBuffer.IsValid());
        m_Device->UpdateBuffer(m_TableBuffer, 0, desc.size, m_TableBufferWords.data());
        const std::vector<uint32> textureWords = TableTextureWords();
        m_TableTexture = UploadTexture(TextureFormat::R32_UINT, kTableTextureWidth, kTableTextureRows, textureWords.data(),
                                       "PageReadCost.TableTexture");
        ASSERT_TRUE(m_TableTexture.IsValid());
    }

    void CreateForm(PageReadForm form)
    {
        static constexpr std::array<const char*, kForms.size()> kVariants = {"floor", "direct", "table_buffer", "table_texture",
                                                                             "table_texture_header_buffer"};
        const std::vector<uint8_t> fragment = ReadSpirv(kVariants[uint32(form)]);
        ASSERT_FALSE(fragment.empty()) << FormName(form);
        GraphicsPipelineDesc pipeline{};
        pipeline.Kind = GraphicsPipelineKind::VertexFragment;
        pipeline.VertexShader = m_VertexShader;
        pipeline.PixelShader = std::make_shared<const std::vector<uint8_t>>(fragment);
        pipeline.Topology = PrimitiveTopology::TriangleList;
        pipeline.Rasterization.cullMode = CullModeFlagBits::None;
        pipeline.DepthStencil.depthTestEnable = false;
        pipeline.DepthStencil.depthWriteEnable = false;
        pipeline.ColorBlend.attachments.push_back(ColorBlendAttachmentState{});
        DynamicStateInfo dynamicState{};
        dynamicState.states = {DynamicState::Viewport, DynamicState::Scissor};
        pipeline.DynamicState = std::move(dynamicState);
        pipeline.PushConstants = {0u, uint32(sizeof(PageReadParams)), kShaderStageFragment};
        pipeline.DebugName = std::string("PageReadCost.") + FormName(form);

        FormPass& pass = m_Passes[uint32(form)];
        if (form != PageReadForm::Floor)
        {
            // Binding 0 the cache, then the table buffer, then the table texture, as the form reads them.
            const bool readsBuffer = form == PageReadForm::TableInBuffer || form == PageReadForm::TableInTextureHeaderInBuffer;
            const bool readsTexture = form == PageReadForm::TableInTexture || form == PageReadForm::TableInTextureHeaderInBuffer;
            std::vector<DescriptorType> types = {DescriptorType::CombinedImageSampler};
            if (readsBuffer)
                types.push_back(DescriptorType::StorageBuffer);
            if (readsTexture)
                types.push_back(DescriptorType::CombinedImageSampler);
            DescriptorSetLayoutDesc layout{};
            layout.debugName = "PageReadCost.SetLayout";
            for (uint32 binding = 0; binding < uint32(types.size()); ++binding)
            {
                DescriptorBinding entry{};
                entry.binding = binding;
                entry.type = types[binding];
                entry.count = 1u;
                entry.shaderStages = kShaderStageFragment;
                layout.bindings.push_back(entry);
            }
            pipeline.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
            DescriptorSetDesc setDesc{};
            setDesc.layout = layout;
            setDesc.debugName = "PageReadCost.Set";
            pass.Set = m_Device->CreateDescriptorSet(setDesc);
            ASSERT_TRUE(pass.Set.IsValid());
            m_Device->UpdateCombinedImageSamplerBinding(pass.Set, 0, m_Cache, m_LinearClamp);
            if (readsBuffer)
                m_Device->UpdateStorageBufferBinding(pass.Set, 1, m_TableBuffer, 0, m_TableBufferWords.size() * sizeof(uint32));
            if (readsTexture)
                m_Device->UpdateCombinedImageSamplerBinding(pass.Set, uint32(types.size()) - 1u, m_TableTexture, m_PointClamp);
        }
        PipelineFormatKey formats{};
        formats.ColorFormats[0] = TextureFormat::R32_FLOAT;
        formats.ColorCount = 1;
        pass.Pipeline = m_Device->GetOrCreateGraphicsPipeline(m_Device->InternGraphicsPipeline(pipeline), formats);
        ASSERT_TRUE(pass.Pipeline.IsValid()) << FormName(form);
    }

    static PageReadParams ParamsOf(PageReadPattern pattern)
    {
        PageReadParams params{};
        params.Pattern = uint32(pattern);
        params.TargetSide = kTargetSide;
        params.BufferBase = 0u;
        params.TableBase = kTableTextureBase;
        params.FadeBase = kTableTextureFadeBase;
        params.SlotMultiplier = kSlotMultiplier;
        params.PagesPerSide = kPagesPerSide;
        params.SlotsPerRow = kSlotsPerRow;
        params.Level0Samples = kPagesPerSide * PageStreaming::kPageOwnedSamples + 1u;
        return params;
    }

    // One render pass, one full-screen triangle. The pass first waits for the target's last write, as the render
    // graph orders two passes that write one target, so no interface runs two passes at once.
    void RecordPass(CommandList& list, PageReadForm form, PageReadPattern pattern)
    {
        list.Barrier(ResourceBarrier::CreateTextureBarrier(m_Target, m_TargetState, ResourceState::RenderTarget));
        m_TargetState = ResourceState::RenderTarget;
        const FormPass& pass = m_Passes[uint32(form)];
        RenderPassDesc renderPass{};
        renderPass.colorTargets[0] = m_Target;
        renderPass.colorTargetCount = 1;
        renderPass.clearColor[0] = true;
        renderPass.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        list.BeginRenderPass(renderPass);
        list.SetViewport(0, 0, float(kTargetSide), float(kTargetSide));
        list.SetScissor(0, 0, kTargetSide, kTargetSide);
        list.SetPipeline(pass.Pipeline);
        if (pass.Set.IsValid())
            list.BindDescriptorSet(0, pass.Set, pass.Pipeline);
        list.SetPushConstants(ParamsOf(pattern));
        list.Draw(3, 1);
        list.EndRenderPass();
    }

    // One timed span of the form with an untimed Floor pass of its pattern on each side: a timestamp that lands on a
    // neighboring pass lands on the same cheap pass for every form.
    void TimeSpan(IQueryPool& pool, PageReadForm form, PageReadPattern pattern, uint32 passes, const std::string& name,
                  double& outMs)
    {
        TimeSpanOfPasses(
            *m_Device, pool, passes, [&](CommandList& list) { RecordPass(list, PageReadForm::Floor, pattern); },
            [&](CommandList& list) { RecordPass(list, form, pattern); }, name, outMs);
    }

    // The rounds of `patterns` at `passesPerSpan` passes a span of each; round 0 is not recorded. When
    // `passesFromRound0`, round 0's Direct spans, run among the other forms with the clock up, set the passes a span of
    // the recorded rounds (the short calibration spans ran slower than the rounds).
    void MeasureRounds(IQueryPool& pool, std::span<const PageReadPattern> patterns, bool encoderSpans,
                       bool passesFromRound0, std::array<uint32, kPatterns.size()>& passesPerSpan,
                       std::vector<RoundTimes>& outRounds)
    {
        const uint32 spansPerRound = uint32(kForms.size() * patterns.size());
        for (uint32 round = 0; round < kTimedRounds; ++round)
        {
            // Each round starts at another span, so no form always runs first or last.
            RoundTimes times{};
            for (uint32 order = 0; order < spansPerRound; ++order)
            {
                const uint32 index = (order + round) % spansPerRound;
                const PageReadForm form = kForms[index % kForms.size()];
                const PageReadPattern pattern = patterns[index / kForms.size()];
                const uint32 passes = passesPerSpan[uint32(pattern)];
                const std::string name = std::format("{}.{} round {}", FormName(form), PatternName(pattern), round);
                double spanMs = 0.0;
                ASSERT_NO_FATAL_FAILURE(TimeSpan(pool, form, pattern, passes, name, spanMs));
                EXPECT_GT(spanMs, 0.0) << name;
                times[uint32(form)][uint32(pattern)] = spanMs / double(passes);
            }
            if (round > 0u)
            {
                outRounds.push_back(times);
                continue;
            }
            if (!passesFromRound0)
                continue;
            for (PageReadPattern pattern : patterns)
            {
                uint32& passes = passesPerSpan[uint32(pattern)];
                const double spanMs = times[uint32(PageReadForm::Direct)][uint32(pattern)] * double(passes);
                const std::string name = std::string("round 0 ") + PatternName(pattern);
                ASSERT_NO_FATAL_FAILURE(PassesPerSpanFor(spanMs, passes, encoderSpans, name, passes));
            }
        }
    }

    // The pattern's rounds timed again alone at `passesPerSpan` passes a span; nothing when the measurement failed.
    std::optional<PatternRounds> MeasureAgain(IQueryPool& pool, PageReadPattern pattern, bool encoderSpans,
                                              uint32 passesPerSpan)
    {
        std::array<uint32, kPatterns.size()> passesOfEachPattern{};
        passesOfEachPattern[uint32(pattern)] = passesPerSpan;
        PatternRounds measured{{}, passesPerSpan};
        MeasureRounds(pool, std::span(&pattern, 1u), encoderSpans, false, passesOfEachPattern, measured.Rounds);
        if (HasFatalFailure())
            return std::nullopt;
        return measured;
    }

    // The form's heights at every pixel.
    std::vector<float32> Draw(PageReadForm form, PageReadPattern pattern)
    {
        const size_t bytes = size_t(kTargetSide) * kTargetSide * sizeof(float32);
        const BufferHandle readback = m_Device->CreateReadbackBuffer(bytes, "PageReadCost.Readback");
        auto list = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        list->Begin();
        RecordPass(*list, form, pattern);
        list->Barrier(ResourceBarrier::CreateTextureBarrier(m_Target, ResourceState::RenderTarget, ResourceState::CopySource));
        m_TargetState = ResourceState::CopySource;
        list->CopyTextureToBuffer(m_Target, readback, kTargetSide, kTargetSide);
        list->End();
        m_Device->ExecuteCommandLists({list.get()});
        m_Device->WaitForIdle();
        std::vector<float32> heights(size_t(kTargetSide) * kTargetSide);
        const void* mapped = m_Device->MapBuffer(readback);
        if (mapped != nullptr)
            std::memcpy(heights.data(), mapped, bytes);
        m_Device->UnmapBuffer(readback);
        m_Device->DestroyBuffer(readback);
        return heights;
    }

    struct FormPass
    {
        PipelineHandle Pipeline{};
        DescriptorSetHandle Set{};
    };

    std::unique_ptr<IDevice> m_Device;
    std::shared_ptr<const std::vector<uint8_t>> m_VertexShader;
    std::array<FormPass, kForms.size()> m_Passes{};
    std::vector<uint32> m_TableBufferWords;
    BufferHandle m_TableBuffer{};
    TextureHandle m_Target{};
    TextureHandle m_Cache{};
    TextureHandle m_TableTexture{};
    SamplerHandle m_LinearClamp{};
    SamplerHandle m_PointClamp{};
    ResourceState m_TargetState = ResourceState::Undefined;
};

// A form's time for one pass of a pattern in one round, in milliseconds.
double MsPerPass(const RoundTimes& times, PageReadForm form, PageReadPattern pattern)
{
    return times[uint32(form)][uint32(pattern)];
}

// (Direct - Floor) / pixels: what the direct read itself costs a pixel.
double DirectReadNsPerPixel(const RoundTimes& times, PageReadPattern pattern)
{
    return (MsPerPass(times, PageReadForm::Direct, pattern) - MsPerPass(times, PageReadForm::Floor, pattern)) * 1.0e6 /
           kTargetPixels;
}

// (lookup - Direct) / pixels: the extra a lookup costs a pixel over a direct read. About zero, and below zero in some
// rounds, for a lookup as cheap as Direct.
double ExtraNsPerPixel(const RoundTimes& times, PageReadForm lookup, PageReadPattern pattern)
{
    return (MsPerPass(times, lookup, pattern) - MsPerPass(times, PageReadForm::Direct, pattern)) * 1.0e6 /
           kTargetPixels;
}

// (lookup - Floor) / (Direct - Floor): a lookup's reads against the direct read's. A round whose Direct is not above
// its Floor has no ratio.
std::optional<double> ReadRatio(const RoundTimes& times, PageReadForm lookup, PageReadPattern pattern)
{
    const double floorMs = MsPerPass(times, PageReadForm::Floor, pattern);
    const double directReadMs = MsPerPass(times, PageReadForm::Direct, pattern) - floorMs;
    if (!(directReadMs > 0.0))
        return std::nullopt;
    return (MsPerPass(times, lookup, pattern) - floorMs) / directReadMs;
}

// The rounds whose Direct is not above their Floor, so they have no ratio.
uint32 RoundsDirectNotAboveFloor(const std::vector<RoundTimes>& rounds, PageReadPattern pattern)
{
    return uint32(std::count_if(rounds.begin(), rounds.end(), [&](const RoundTimes& times)
                                { return !(DirectReadNsPerPixel(times, pattern) > 0.0); }));
}

double MedianMsPerMegapixel(const std::vector<RoundTimes>& rounds, PageReadForm form, PageReadPattern pattern)
{
    return Median(FigureOfEachRound(rounds, [&](const RoundTimes& times)
                                    { return MsPerPass(times, form, pattern) / kTargetMegapixels; }));
}

// Empty when the pattern's read cost and ratios stand: its median Direct span is not short against the noise, its
// direct read (Direct - Floor, median over the rounds) is over kMinDifferenceOverSpread times its spread, and each
// lookup is above the floor.
std::string ReasonTheReadCostCannotStand(const std::vector<RoundTimes>& rounds, PageReadPattern pattern,
                                         double directSpanMs)
{
    if (directSpanMs < kMinSpanMs)
        return std::format("the Direct spans are short against the noise, a median of {:.2f} ms against {:.0f} ms",
                           directSpanMs, kMinSpanMs);
    const MedianAndSpread directRead = MedianAndSpreadOf(
        FigureOfEachRound(rounds, [&](const RoundTimes& times)
                          { return DirectReadNsPerPixel(times, pattern); }));
    if (!(directRead.Value > 0.0))
        return "the direct read is not above the floor";
    if (!(directRead.Value > kMinDifferenceOverSpread * directRead.Spread))
        return std::format("the direct read is not over {} times its spread, {:.4f} against a spread of {:.4f} ns per "
                           "pixel",
                           kMinDifferenceOverSpread, directRead.Value, directRead.Spread);
    for (PageReadForm lookup : kLookups)
    {
        const double ratio = Median(
            FigureOfEachRound(rounds, [&](const RoundTimes& times)
                              { return ReadRatio(times, lookup, pattern); }));
        if (!(ratio > 0.0))
            return std::format("the {} read is not above the floor, a median of {:.4f} ms per megapixel",
                               FormName(lookup), MedianMsPerMegapixel(rounds, lookup, pattern));
    }
    return {};
}

// Formats why a pattern's read cost cannot stand with its median Direct and Floor.
std::string FormatCannotStand(const std::vector<RoundTimes>& rounds, PageReadPattern pattern,
                              const std::string& reason)
{
    return std::format("{}: {} (Direct {:.4f}, Floor {:.4f} ms per megapixel in {} rounds)", PatternName(pattern),
                       reason, MedianMsPerMegapixel(rounds, PageReadForm::Direct, pattern),
                       MedianMsPerMegapixel(rounds, PageReadForm::Floor, pattern), rounds.size());
}

// Why a pattern's read cost cannot stand, with its median Direct and Floor, or nothing when it stands.
std::optional<std::string> WhyTheReadCostCannotStand(const std::vector<RoundTimes>& rounds, PageReadPattern pattern,
                                                     double directSpanMs)
{
    const std::string reason = ReasonTheReadCostCannotStand(rounds, pattern, directSpanMs);
    if (reason.empty())
        return std::nullopt;
    return FormatCannotStand(rounds, pattern, reason);
}

// The pattern's median Direct span, in milliseconds.
double MedianDirectSpanMs(const PatternRounds& measured, PageReadPattern pattern)
{
    return Median(FigureOfEachRound(measured.Rounds, [&](const RoundTimes& times)
                                    { return MsPerPass(times, PageReadForm::Direct, pattern) * double(measured.PassesPerSpan); }));
}

// Why a longer measurement was refused: its Direct time per pass differed from `ReferenceMeasurement` (1-based) by more
// than kMaxPassTimeFactor.
struct PassTimeRefusal
{
    uint32 ReferenceMeasurement = 0;
    double ReferenceMsPerPass = 0.0;
    double DirectMsPerPass = 0.0;
};

// What the sizing sees of one measurement of a pattern: its passes a span, its median Direct span in ms, its direct
// read (Direct - Floor) in ns a pixel as a median with its spread, and any pass-time refusal.
struct MeasurementSeen
{
    uint32 PassesPerSpan = 0;
    double DirectSpanMs = 0.0;
    MedianAndSpread DirectRead;
    std::optional<PassTimeRefusal> Refusal;
};

MeasurementSeen SeenOf(const PatternRounds& measured, PageReadPattern pattern)
{
    return {measured.PassesPerSpan, MedianDirectSpanMs(measured, pattern),
            MedianAndSpreadOf(FigureOfEachRound(measured.Rounds, [&](const RoundTimes& times)
                                                { return DirectReadNsPerPixel(times, pattern); }))};
}

// The measurement's median Direct time per pass, in milliseconds.
double DirectMsPerPass(const MeasurementSeen& seen)
{
    return seen.DirectSpanMs / double(seen.PassesPerSpan);
}

// Returns a refusal when `seen`'s Direct time per pass differs from `reference` (`referenceMeasurement`, 1-based) by
// more than kMaxPassTimeFactor, or nothing when the two agree within that factor.
std::optional<PassTimeRefusal> PassTimeRefusalAgainst(const MeasurementSeen& seen, const MeasurementSeen& reference,
                                                      uint32 referenceMeasurement)
{
    if (seen.PassesPerSpan == 0u || reference.PassesPerSpan == 0u)
        return std::nullopt;
    const double currentMsPerPass = DirectMsPerPass(seen);
    const double referenceMsPerPass = DirectMsPerPass(reference);
    if (!(currentMsPerPass > 0.0 && referenceMsPerPass > 0.0))
        return std::nullopt;
    if (currentMsPerPass <= kMaxPassTimeFactor * referenceMsPerPass &&
        referenceMsPerPass <= kMaxPassTimeFactor * currentMsPerPass)
        return std::nullopt;
    return PassTimeRefusal{referenceMeasurement, referenceMsPerPass, currentMsPerPass};
}

// Why measurement `measurement` (1-based) was refused for a changed Direct pass time.
std::string PassTimeRefusalText(uint32 measurement, const PassTimeRefusal& refusal)
{
    return std::format("measurement {} ran Direct at {:.3f} ms a pass against {:.3f} ms a pass in measurement {}, "
                       "over {} times apart",
                       measurement, refusal.DirectMsPerPass, refusal.ReferenceMsPerPass, refusal.ReferenceMeasurement,
                       kMaxPassTimeFactor);
}

// True when the Direct spans are not short and the direct read is above the floor but not over
// kMinDifferenceOverSpread times its spread: the one reason that longer spans can remove.
bool OnlyLongerSpansCanStand(const MeasurementSeen& seen)
{
    return seen.DirectSpanMs >= kMinSpanMs && seen.DirectRead.Value > 0.0 &&
           !(seen.DirectRead.Value > kMinDifferenceOverSpread * seen.DirectRead.Spread);
}

// True when the sizing should measure the pattern again: either only longer spans can make the direct read stand, or
// this measurement was refused for a changed Direct pass time.
bool MeasurementAsksForAnother(const MeasurementSeen& seen)
{
    return OnlyLongerSpansCanStand(seen) || seen.Refusal.has_value();
}

// Why the sizing measured a pattern no more while another measurement was asked for. None when the rule asked for no
// other measurement, or when the next measurement failed.
enum class SizingStop
{
    None,
    MeasurementCount,
    PassCap,
    SpansPastTheNextTarget,
};

// The measurement of a pattern whose figures are recorded, what the sizing saw of each measurement in order, and the
// stop that ended the sizing.
struct SizedRounds
{
    PatternRounds Measured;
    std::vector<MeasurementSeen> Trail;
    SizingStop Stop = SizingStop::None;
};

// A pattern's rounds timed at a number of passes a span; nothing when the measurement failed.
using MeasureAtPasses = std::function<std::optional<PatternRounds>(uint32 passesPerSpan)>;

// The longest Direct span the sizing asks for: the target of the last measurement it allows.
constexpr double kLongestSizedSpanMs = kTargetSpanMs * double(1u << (kMostMeasurementsOfAPattern - 1u));

// The Direct span that the measurement after `measurements` of them aims at: twice the last one's target.
double NextTargetSpanMs(size_t measurements)
{
    return kTargetSpanMs * double(1u << measurements);
}

// The passes a span whose Direct span lasts about the next target, from the last measurement's passes and median
// Direct span, so a GPU that slowed down gets fewer passes, not longer spans; never more than `passCap`.
uint32 PassesOfTheNextMeasurement(const SizedRounds& sized, uint32 passCap)
{
    const MeasurementSeen& last = sized.Trail.back();
    const double wanted =
        std::ceil(NextTargetSpanMs(sized.Trail.size()) * double(last.PassesPerSpan) / last.DirectSpanMs);
    return uint32(std::min(wanted, double(passCap)));
}

// While only longer spans can make the pattern's read cost stand or the last measurement was refused for a changed
// Direct pass time, measures it again with Direct spans of twice the target: at most kMostMeasurementsOfAPattern
// measurements in all, never more than `passCap` passes a span.
SizedRounds SizeTheSpansToTheSpread(PageReadPattern pattern, PatternRounds first, uint32 passCap,
                                    const MeasureAtPasses& measureAt)
{
    SizedRounds sized{std::move(first)};
    sized.Trail.push_back(SeenOf(sized.Measured, pattern));
    size_t referenceIndex = 0u;
    while (MeasurementAsksForAnother(sized.Trail.back()))
    {
        if (sized.Trail.size() >= kMostMeasurementsOfAPattern)
        {
            sized.Stop = SizingStop::MeasurementCount;
            break;
        }
        const uint32 passes = PassesOfTheNextMeasurement(sized, passCap);
        if (passes <= sized.Measured.PassesPerSpan)
        {
            sized.Stop = passes == passCap ? SizingStop::PassCap : SizingStop::SpansPastTheNextTarget;
            break;
        }
        std::optional<PatternRounds> again = measureAt(passes);
        if (!again.has_value())
            break;
        sized.Measured = std::move(*again);
        MeasurementSeen seen = SeenOf(sized.Measured, pattern);
        seen.Refusal = PassTimeRefusalAgainst(seen, sized.Trail[referenceIndex], uint32(referenceIndex + 1u));
        if (!seen.Refusal.has_value())
            referenceIndex = sized.Trail.size();
        sized.Trail.push_back(std::move(seen));
    }
    return sized;
}

// The stop that ended the sizing, as the skip reason names it.
std::string StopName(const SizedRounds& sized)
{
    switch (sized.Stop)
    {
    case SizingStop::MeasurementCount:
        return "the measurement count";
    case SizingStop::PassCap:
        return "the pass cap";
    case SizingStop::SpansPastTheNextTarget:
        return std::format("spans that ran past the next target of {:.0f} ms", NextTargetSpanMs(sized.Trail.size()));
    case SizingStop::None:
        break;
    }
    return "a failed measurement";
}

// Why the sized pattern's read cost cannot stand, or nothing. When longer spans or another measurement was asked for,
// the reason names the last measurement's passes a span and median Direct span, the stop that applied and the caps.
std::optional<std::string> WhyTheSizedReadCostCannotStand(const SizedRounds& sized, PageReadPattern pattern,
                                                          uint32 passCap)
{
    const MeasurementSeen& last = sized.Trail.back();
    std::optional<std::string> why;
    if (last.Refusal.has_value())
        why = FormatCannotStand(sized.Measured.Rounds, pattern,
                                PassTimeRefusalText(uint32(sized.Trail.size()), *last.Refusal));
    else
        why = WhyTheReadCostCannotStand(sized.Measured.Rounds, pattern, last.DirectSpanMs);
    if (why.has_value() && MeasurementAsksForAnother(last))
        *why += std::format(", after {} measurements, the last at {} passes a span and a median Direct span of {:.2f} "
                            "ms, stopped by {} (the cap: {} measurements, Direct spans of {:.0f} ms, {} passes a span)",
                            sized.Trail.size(), last.PassesPerSpan, last.DirectSpanMs, StopName(sized),
                            kMostMeasurementsOfAPattern, kLongestSizedSpanMs, passCap);
    return why;
}

// Each measurement in order, separated by spaces, as <passes a span>:<median Direct span in ms>:<direct read in ns a
// pixel>:<direct read over its spread>; a spread of zero writes inf, -inf or a NaN.
std::string TrailText(const std::vector<MeasurementSeen>& trail)
{
    std::string text;
    for (const MeasurementSeen& seen : trail)
        text += std::format("{}{}:{:.2f}:{:.4f}:{:.2f}", text.empty() ? "" : " ", seen.PassesPerSpan, seen.DirectSpanMs,
                            seen.DirectRead.Value, seen.DirectRead.Value / seen.DirectRead.Spread);
    return text;
}

// Each refused measurement in order, separated by "; ", or empty when no measurement was refused.
std::string RefusedMeasurementsText(const std::vector<MeasurementSeen>& trail)
{
    std::vector<std::string> entries;
    for (size_t index = 0; index < trail.size(); ++index)
    {
        if (!trail[index].Refusal.has_value())
            continue;
        entries.push_back(PassTimeRefusalText(uint32(index + 1u), *trail[index].Refusal));
    }
    return Join(entries, "; ");
}

// Records the pattern's figures from its sized measurement and the trail of each measurement, also when they cannot
// stand: the read cost and the ratios only when they stand. Returns why they cannot stand, or nothing.
std::optional<std::string> RecordPatternFigures(const SizedRounds& sized, PageReadPattern pattern, uint32 passCap)
{
    const std::string patternName = PatternName(pattern);
    const std::vector<RoundTimes>& recorded = sized.Measured.Rounds;
    ::testing::Test::RecordProperty(patternName + ".passesPerSpan", int(sized.Measured.PassesPerSpan));
    ::testing::Test::RecordProperty(patternName + ".measurements", int(sized.Trail.size()));
    ::testing::Test::RecordProperty(patternName + ".eachMeasurement", TrailText(sized.Trail));
    const std::string refused = RefusedMeasurementsText(sized.Trail);
    if (!refused.empty())
        ::testing::Test::RecordProperty(patternName + ".refusedMeasurements", refused);
    ::testing::Test::RecordProperty(patternName + ".directSpanMs",
                                    std::format("{:.2f}", MedianDirectSpanMs(sized.Measured, pattern)));
    ::testing::Test::RecordProperty(patternName + ".roundsDirectNotAboveFloor",
                                    int(RoundsDirectNotAboveFloor(recorded, pattern)));
    for (PageReadForm form : kForms)
        RecordMedianAndSpread(std::string(FormName(form)) + "." + patternName + ".msPerMegapixel",
                              FigureOfEachRound(recorded, [form, pattern](const RoundTimes& times)
                                                { return MsPerPass(times, form, pattern) / kTargetMegapixels; }),
                              4);
    for (PageReadForm form : kLookups)
        RecordMedianAndSpread(std::string(FormName(form)) + "." + patternName + ".extraNsPerPixel",
                              FigureOfEachRound(recorded, [form, pattern](const RoundTimes& times)
                                                { return ExtraNsPerPixel(times, form, pattern); }),
                              4);
    const std::optional<std::string> why = WhyTheSizedReadCostCannotStand(sized, pattern, passCap);
    if (why.has_value())
        return why;
    RecordMedianAndSpread("Direct." + patternName + ".readNsPerPixel",
                          FigureOfEachRound(recorded, [pattern](const RoundTimes& times)
                                            { return DirectReadNsPerPixel(times, pattern); }),
                          4);
    for (PageReadForm form : kLookups)
        RecordMedianAndSpread(std::string(FormName(form)) + "." + patternName + ".readRatio",
                              FigureOfEachRound(recorded, [form, pattern](const RoundTimes& times)
                                                { return ReadRatio(times, form, pattern); }),
                              3);
    return std::nullopt;
}

constexpr double kFloorMs = 0.010;
constexpr double kDirectMs = 0.020;
constexpr double kLookupMs = 0.030;

// One round whose forms take these ms a pass on both patterns; every lookup takes `lookupMs`.
RoundTimes RoundOf(double floorMs, double directMs, double lookupMs)
{
    RoundTimes times{};
    for (PageReadPattern pattern : kPatterns)
    {
        times[uint32(PageReadForm::Floor)][uint32(pattern)] = floorMs;
        times[uint32(PageReadForm::Direct)][uint32(pattern)] = directMs;
        for (PageReadForm lookup : kLookups)
            times[uint32(lookup)][uint32(pattern)] = lookupMs;
    }
    return times;
}

// The timing test's recorded rounds on a quiet machine: Direct varies by 1 percent, far above its Floor.
std::vector<RoundTimes> QuietRounds(double lookupMs)
{
    std::vector<RoundTimes> rounds;
    for (uint32 round = 1; round < kTimedRounds; ++round)
        rounds.push_back(RoundOf(kFloorMs, kDirectMs * (1.0 + 0.005 * double(round % 3u)), lookupMs));
    return rounds;
}

// The start of the answer for a pattern whose direct read does not stand against its spread: the factor from
// kMinDifferenceOverSpread.
std::string DirectReadNotOverItsSpread(const char* pattern)
{
    return std::format("{}: the direct read is not over {} times its spread", pattern, kMinDifferenceOverSpread);
}

// Rounds whose direct read (Direct - Floor) is 0.012 ms a pass in all but two: 0.010 in one and 0.010 + `spreadMs` in
// another, so its median is 0.012 ms against a spread of `spreadMs`.
std::vector<RoundTimes> RoundsWithDirectReadSpread(double spreadMs)
{
    std::vector<RoundTimes> rounds(kTimedRounds - 1u, RoundOf(kFloorMs, kFloorMs + 0.012, kLookupMs));
    rounds[3] = RoundOf(kFloorMs, kFloorMs + 0.010, kLookupMs);
    rounds[9] = RoundOf(kFloorMs, kFloorMs + 0.010 + spreadMs, kLookupMs);
    return rounds;
}

} // namespace

TEST(PageReadCostFigures, ARoundWhoseDirectIsNotAboveItsFloorHasNoRatio)
{
    for (PageReadForm lookup : kLookups)
    {
        EXPECT_FALSE(ReadRatio(RoundOf(kFloorMs, kFloorMs * 0.9, kLookupMs), lookup, PageReadPattern::PageAligned))
            << FormName(lookup);
        EXPECT_FALSE(ReadRatio(RoundOf(kFloorMs, kFloorMs, kLookupMs), lookup, PageReadPattern::Scattered))
            << FormName(lookup);
        const std::optional<double> ratio = ReadRatio(RoundOf(kFloorMs, kDirectMs, kLookupMs), lookup,
                                                      PageReadPattern::PageAligned);
        ASSERT_TRUE(ratio.has_value()) << FormName(lookup);
        EXPECT_DOUBLE_EQ(*ratio, (kLookupMs - kFloorMs) / (kDirectMs - kFloorMs)) << FormName(lookup);
    }
}

TEST(PageReadCostFigures, OneRoundWhoseDirectIsNotAboveItsFloorIsCountedLeftOutAndVoidsThePattern)
{
    std::vector<RoundTimes> rounds = QuietRounds(kLookupMs);
    rounds[7] = RoundOf(kFloorMs, kFloorMs * 0.9, kLookupMs);
    EXPECT_EQ(RoundsDirectNotAboveFloor(rounds, PageReadPattern::PageAligned), 1u);
    for (PageReadForm lookup : kLookups)
    {
        const std::vector<double> ratios = FigureOfEachRound(
            rounds, [&](const RoundTimes& times)
            { return ReadRatio(times, lookup, PageReadPattern::PageAligned); });
        EXPECT_EQ(ratios.size(), rounds.size() - 1u) << FormName(lookup);
        for (double ratio : ratios)
            EXPECT_TRUE(std::isfinite(ratio) && ratio > 0.0) << FormName(lookup) << ": " << ratio;
    }
    const std::optional<std::string> why = WhyTheReadCostCannotStand(rounds, PageReadPattern::PageAligned, kTargetSpanMs);
    ASSERT_TRUE(why.has_value());
    EXPECT_TRUE(why->starts_with(DirectReadNotOverItsSpread("PageAligned"))) << *why;
}

TEST(PageReadCostFigures, ADirectReadUnderTwiceItsSpreadVoidsThePatternAndOneAboveTwiceStands)
{
    const std::optional<std::string> why =
        WhyTheReadCostCannotStand(RoundsWithDirectReadSpread(0.008), PageReadPattern::PageAligned, kTargetSpanMs);
    ASSERT_TRUE(why.has_value()) << "a direct read at 1.5 times its spread stood";
    EXPECT_TRUE(why->starts_with(DirectReadNotOverItsSpread("PageAligned"))) << *why;
    EXPECT_FALSE(
        WhyTheReadCostCannotStand(RoundsWithDirectReadSpread(0.004), PageReadPattern::PageAligned, kTargetSpanMs)
            .has_value())
        << "a direct read at 3 times its spread did not stand";
}

TEST(PageReadCostFigures, AMedianDirectNotAboveItsFloorVoidsThePatternAndNamesBothMedians)
{
    std::vector<RoundTimes> rounds = QuietRounds(kLookupMs);
    for (size_t round = 0; round < rounds.size(); round += 2u)
        rounds[round] = RoundOf(kFloorMs, kFloorMs * 0.9, kLookupMs);
    EXPECT_EQ(RoundsDirectNotAboveFloor(rounds, PageReadPattern::Scattered), 11u);
    const std::optional<std::string> why = WhyTheReadCostCannotStand(rounds, PageReadPattern::Scattered, kTargetSpanMs);
    ASSERT_TRUE(why.has_value());
    EXPECT_EQ(*why, "Scattered: the direct read is not above the floor (Direct 0.0005, Floor 0.0006 ms per megapixel "
                    "in 21 rounds)");
}

TEST(PageReadCostFigures, ALookupBelowDirectStandsAndALookupNotAboveTheFloorDoesNot)
{
    const std::vector<RoundTimes> rounds = QuietRounds((kFloorMs + kDirectMs) / 2.0);
    EXPECT_FALSE(WhyTheReadCostCannotStand(rounds, PageReadPattern::PageAligned, kTargetSpanMs).has_value());
    EXPECT_LT(ExtraNsPerPixel(rounds[0], PageReadForm::TableInBuffer, PageReadPattern::PageAligned), 0.0);
    const std::optional<double> ratio = ReadRatio(rounds[0], PageReadForm::TableInBuffer, PageReadPattern::PageAligned);
    ASSERT_TRUE(ratio.has_value());
    EXPECT_GT(*ratio, 0.0);
    EXPECT_LT(*ratio, 1.0);
    const std::optional<std::string> why =
        WhyTheReadCostCannotStand(QuietRounds(kFloorMs), PageReadPattern::PageAligned, kTargetSpanMs);
    ASSERT_TRUE(why.has_value());
    EXPECT_EQ(*why, "PageAligned: the TableInBuffer read is not above the floor, a median of 0.0006 ms per megapixel "
                    "(Direct 0.0012, Floor 0.0006 ms per megapixel in 21 rounds)");
}

TEST(PageReadCostFigures, AQuietPatternStandsAboveZeroUnlessItsDirectSpansAreShort)
{
    const std::vector<RoundTimes> rounds = QuietRounds(kLookupMs);
    for (PageReadPattern pattern : kPatterns)
    {
        EXPECT_FALSE(WhyTheReadCostCannotStand(rounds, pattern, kTargetSpanMs).has_value()) << PatternName(pattern);
        EXPECT_EQ(RoundsDirectNotAboveFloor(rounds, pattern), 0u) << PatternName(pattern);
        EXPECT_GT(Median(FigureOfEachRound(rounds, [&](const RoundTimes& times)
                                           { return DirectReadNsPerPixel(times, pattern); })),
                  0.0);
        const std::optional<std::string> why = WhyTheReadCostCannotStand(rounds, pattern, kMinSpanMs * 0.75);
        ASSERT_TRUE(why.has_value()) << PatternName(pattern);
        EXPECT_TRUE(why->starts_with(std::string(PatternName(pattern)) + ": the Direct spans are short against the noise"))
            << *why;
    }
}

constexpr double kSizedFloorMs = 0.1;
constexpr double kSizedDirectMs = 0.7;

// A pattern timed at `passesPerSpan` passes a span with these ms a pass in every round but one, which reads `spreadMs`
// longer on Direct.
PatternRounds RoundsWithTimesAtPasses(uint32 passesPerSpan, double floorMs, double directMs, double spreadMs,
                                      double lookupMs)
{
    std::vector<RoundTimes> rounds(kTimedRounds - 1u, RoundOf(floorMs, directMs, lookupMs));
    rounds[5] = RoundOf(floorMs, directMs + spreadMs, lookupMs);
    return {std::move(rounds), passesPerSpan};
}

// A pattern timed at `passesPerSpan` passes a span: Direct 0.7 ms a pass over a Floor of 0.1 in every round but one,
// which reads `spreadMs` longer; every lookup takes `lookupMs`. The direct read stands while `spreadMs` is under 0.3.
PatternRounds RoundsAtPasses(uint32 passesPerSpan, double spreadMs, double lookupMs)
{
    return RoundsWithTimesAtPasses(passesPerSpan, kSizedFloorMs, kSizedDirectMs, spreadMs, lookupMs);
}

// A measurement at `passesPerSpan` passes whose spread falls as 1 / passes from 0.9 ms at 23 passes, as an
// intrusion of fixed length does. Its lookups take 0.8 ms plus 0.001 ms a pass, so each measurement is told apart.
PatternRounds RoundsWhoseSpreadFallsWithThePasses(uint32 passesPerSpan)
{
    return RoundsAtPasses(passesPerSpan, 0.9 * 23.0 / double(passesPerSpan), 0.8 + 0.001 * double(passesPerSpan));
}

// RoundsWhoseSpreadFallsWithThePasses with a Scattered Floor 0.001 ms lower for each pass a span, so each measurement's
// direct read differs as well as its spread.
PatternRounds RoundsWhoseReadAndSpreadChangeWithThePasses(uint32 passesPerSpan)
{
    PatternRounds measured = RoundsWhoseSpreadFallsWithThePasses(passesPerSpan);
    for (RoundTimes& times : measured.Rounds)
        times[uint32(PageReadForm::Floor)][uint32(PageReadPattern::Scattered)] -= 0.001 * double(passesPerSpan);
    return measured;
}

// The value that the running test recorded for `key`, or nothing.
std::optional<std::string> RecordedProperty(const std::string& key)
{
    const ::testing::TestResult& result = *::testing::UnitTest::GetInstance()->current_test_info()->result();
    for (int index = 0; index < result.test_property_count(); ++index)
        if (result.GetTestProperty(index).key() == key)
            return result.GetTestProperty(index).value();
    return std::nullopt;
}

TEST(PageReadCostFigures, APatternThatStandsAtTheFirstMeasurementIsNotMeasuredAgain)
{
    uint32 asked = 0u;
    const MeasureAtPasses measureAt = [&](uint32 passesPerSpan) -> std::optional<PatternRounds>
    {
        ++asked;
        return RoundsWhoseSpreadFallsWithThePasses(passesPerSpan);
    };
    const PatternRounds first = RoundsAtPasses(23u, 0.2, 0.8);
    const SizedRounds sized = SizeTheSpansToTheSpread(PageReadPattern::Scattered, first, kMaxPassesPerSpan, measureAt);
    EXPECT_EQ(asked, 0u);
    EXPECT_EQ(sized.Trail.size(), 1u);
    EXPECT_EQ(sized.Measured.PassesPerSpan, 23u);
    EXPECT_EQ(sized.Measured.Rounds, first.Rounds);
    EXPECT_FALSE(RecordPatternFigures(sized, PageReadPattern::Scattered, kMaxPassesPerSpan).has_value());
    EXPECT_EQ(RecordedProperty("Scattered.eachMeasurement").value_or("none"), "23:16.10:0.0358:3.00");
}

TEST(PageReadCostFigures, EachMeasurementIsRecordedInOrderWithTheFiguresTheRuleSaw)
{
    std::vector<PatternRounds> given = {RoundsWhoseReadAndSpreadChangeWithThePasses(23u)};
    const MeasureAtPasses measureAt = [&](uint32 passesPerSpan) -> std::optional<PatternRounds>
    {
        given.push_back(RoundsWhoseReadAndSpreadChangeWithThePasses(passesPerSpan));
        return given.back();
    };
    const SizedRounds sized =
        SizeTheSpansToTheSpread(PageReadPattern::Scattered, given.front(), kMaxPassesPerSpan, measureAt);
    ASSERT_EQ(given.size(), 3u);
    ASSERT_EQ(sized.Trail.size(), given.size());
    for (size_t index = 0; index < given.size(); ++index)
    {
        const MeasurementSeen seen = SeenOf(given[index], PageReadPattern::Scattered);
        EXPECT_EQ(sized.Trail[index].PassesPerSpan, seen.PassesPerSpan) << index;
        EXPECT_EQ(sized.Trail[index].DirectSpanMs, seen.DirectSpanMs) << index;
        EXPECT_EQ(sized.Trail[index].DirectRead.Value, seen.DirectRead.Value) << index;
        EXPECT_EQ(sized.Trail[index].DirectRead.Spread, seen.DirectRead.Spread) << index;
    }
    // Direct reads of 0.623, 0.646 and 0.692 ms a pass against spreads of 0.9, 0.45 and 0.225; Direct 0.7 ms a pass.
    EXPECT_FALSE(RecordPatternFigures(sized, PageReadPattern::Scattered, kMaxPassesPerSpan).has_value());
    EXPECT_EQ(RecordedProperty("Scattered.eachMeasurement").value_or("none"),
              "23:16.10:0.0371:0.69 46:32.20:0.0385:1.44 92:64.40:0.0412:3.08");
}

TEST(PageReadCostFigures, ShortSpansOrADirectReadNotAboveTheFloorAreNotMeasuredAgain)
{
    uint32 asked = 0u;
    const MeasureAtPasses measureAt = [&](uint32 passesPerSpan) -> std::optional<PatternRounds>
    {
        ++asked;
        return RoundsWhoseSpreadFallsWithThePasses(passesPerSpan);
    };
    // Eight passes of 0.7 ms are a 5.6 ms span; 160 passes of a Direct as fast as its Floor are a 16 ms span with no
    // read to average.
    const PatternRounds shortSpans = RoundsAtPasses(8u, 0.9, 0.8);
    PatternRounds noDirectRead = RoundsAtPasses(160u, 0.9, 0.8);
    for (RoundTimes& times : noDirectRead.Rounds)
        times[uint32(PageReadForm::Direct)][uint32(PageReadPattern::Scattered)] = kSizedFloorMs;
    for (const PatternRounds& first : {shortSpans, noDirectRead})
    {
        const SizedRounds sized = SizeTheSpansToTheSpread(PageReadPattern::Scattered, first, kMaxPassesPerSpan, measureAt);
        EXPECT_EQ(sized.Trail.size(), 1u);
        EXPECT_TRUE(WhyTheSizedReadCostCannotStand(sized, PageReadPattern::Scattered, kMaxPassesPerSpan).has_value());
    }
    EXPECT_EQ(asked, 0u);
}

TEST(PageReadCostFigures, APatternThatStandsOnlyWithLongerSpansKeepsTheMeasurementThatStood)
{
    std::vector<uint32> asked;
    const MeasureAtPasses measureAt = [&](uint32 passesPerSpan) -> std::optional<PatternRounds>
    {
        asked.push_back(passesPerSpan);
        return RoundsWhoseSpreadFallsWithThePasses(passesPerSpan);
    };
    const SizedRounds sized = SizeTheSpansToTheSpread(PageReadPattern::Scattered, RoundsWhoseSpreadFallsWithThePasses(23u),
                                                      kMaxPassesPerSpan, measureAt);
    EXPECT_EQ(asked, (std::vector<uint32>{46u, 92u}));
    EXPECT_EQ(sized.Trail.size(), 3u);
    EXPECT_EQ(sized.Measured.PassesPerSpan, 92u);
    EXPECT_EQ(sized.Measured.Rounds, RoundsWhoseSpreadFallsWithThePasses(92u).Rounds);
    EXPECT_FALSE(WhyTheSizedReadCostCannotStand(sized, PageReadPattern::Scattered, kMaxPassesPerSpan).has_value());
}

TEST(PageReadCostFigures, APatternThatNeverStandsStopsAfterTheMostMeasurementsAndNamesTheCap)
{
    std::vector<uint32> asked;
    const MeasureAtPasses measureAt = [&](uint32 passesPerSpan) -> std::optional<PatternRounds>
    {
        asked.push_back(passesPerSpan);
        return RoundsAtPasses(passesPerSpan, 0.9, 0.8);
    };
    const SizedRounds sized =
        SizeTheSpansToTheSpread(PageReadPattern::Scattered, RoundsAtPasses(23u, 0.9, 0.8), kMaxPassesPerSpan, measureAt);
    // Direct spans of about 32, 64 and 128 ms at 0.7 ms a pass.
    EXPECT_EQ(asked, (std::vector<uint32>{46u, 92u, 183u}));
    EXPECT_EQ(sized.Trail.size(), kMostMeasurementsOfAPattern);
    const std::optional<std::string> why =
        WhyTheSizedReadCostCannotStand(sized, PageReadPattern::Scattered, kMaxPassesPerSpan);
    ASSERT_TRUE(why.has_value());
    EXPECT_TRUE(why->starts_with(DirectReadNotOverItsSpread("Scattered"))) << *why;
    EXPECT_TRUE(why->ends_with(", after 4 measurements, the last at 183 passes a span and a median Direct span of "
                               "128.10 ms, stopped by the measurement count (the cap: 4 measurements, Direct spans of "
                               "128 ms, 1024 passes a span)"))
        << *why;
    // A skip's record holds each measurement too.
    EXPECT_TRUE(RecordPatternFigures(sized, PageReadPattern::Scattered, kMaxPassesPerSpan).has_value());
    EXPECT_EQ(RecordedProperty("Scattered.eachMeasurement").value_or("none"),
              "23:16.10:0.0358:0.67 46:32.20:0.0358:0.67 92:64.40:0.0358:0.67 183:128.10:0.0358:0.67");
}

TEST(PageReadCostFigures, AMeasurementWhoseSpansRanPastTheNextTargetIsTheLast)
{
    std::vector<uint32> asked;
    const MeasureAtPasses measureAt = [&](uint32 passesPerSpan) -> std::optional<PatternRounds>
    {
        asked.push_back(passesPerSpan);
        // Outside work slows Direct to 2.8 ms a pass: 46 passes are a 129 ms span, past the next target of 64 ms.
        PatternRounds slowed = RoundsAtPasses(passesPerSpan, 1.5, 0.8);
        for (RoundTimes& times : slowed.Rounds)
            times[uint32(PageReadForm::Direct)][uint32(PageReadPattern::Scattered)] += 2.1;
        return slowed;
    };
    const SizedRounds sized =
        SizeTheSpansToTheSpread(PageReadPattern::Scattered, RoundsAtPasses(23u, 0.9, 0.8), kMaxPassesPerSpan, measureAt);
    EXPECT_EQ(asked, (std::vector<uint32>{46u}));
    EXPECT_EQ(sized.Trail.size(), 2u);
    const std::optional<std::string> why =
        WhyTheSizedReadCostCannotStand(sized, PageReadPattern::Scattered, kMaxPassesPerSpan);
    ASSERT_TRUE(why.has_value());
    // 46 passes of 2.8 ms are a 128.8 ms span; the third measurement's target is 64 ms.
    EXPECT_TRUE(why->ends_with(", after 2 measurements, the last at 46 passes a span and a median Direct span of "
                               "128.80 ms, stopped by spans that ran past the next target of 64 ms (the cap: 4 "
                               "measurements, Direct spans of 128 ms, 1024 passes a span)"))
        << *why;
}

TEST(PageReadCostFigures, LongerSpansStopAtThePassCap)
{
    std::vector<uint32> asked;
    const MeasureAtPasses measureAt = [&](uint32 passesPerSpan) -> std::optional<PatternRounds>
    {
        asked.push_back(passesPerSpan);
        return RoundsAtPasses(passesPerSpan, 0.9, 0.8);
    };
    constexpr uint32 kPassCap = 69u;
    const SizedRounds sized =
        SizeTheSpansToTheSpread(PageReadPattern::Scattered, RoundsAtPasses(23u, 0.9, 0.8), kPassCap, measureAt);
    EXPECT_EQ(asked, (std::vector<uint32>{46u, kPassCap}));
    EXPECT_EQ(sized.Trail.size(), 3u);
    const std::optional<std::string> why = WhyTheSizedReadCostCannotStand(sized, PageReadPattern::Scattered, kPassCap);
    ASSERT_TRUE(why.has_value());
    EXPECT_TRUE(why->ends_with(", after 3 measurements, the last at 69 passes a span and a median Direct span of "
                               "48.30 ms, stopped by the pass cap (the cap: 4 measurements, Direct spans of 128 ms, "
                               "69 passes a span)"))
        << *why;
}

TEST(PageReadCostFigures, AFailedMeasurementEndsTheSizingWithTheLastMeasurementThatExists)
{
    std::vector<uint32> asked;
    const MeasureAtPasses measureAt = [&](uint32 passesPerSpan) -> std::optional<PatternRounds>
    {
        asked.push_back(passesPerSpan);
        if (asked.size() > 1u)
            return std::nullopt;
        return RoundsAtPasses(passesPerSpan, 0.9, 0.8);
    };
    const SizedRounds sized =
        SizeTheSpansToTheSpread(PageReadPattern::Scattered, RoundsAtPasses(23u, 0.9, 0.8), kMaxPassesPerSpan, measureAt);
    EXPECT_EQ(asked, (std::vector<uint32>{46u, 92u}));
    EXPECT_EQ(sized.Trail.size(), 2u);
    EXPECT_EQ(sized.Stop, SizingStop::None);
    EXPECT_EQ(sized.Measured.PassesPerSpan, 46u);
    EXPECT_EQ(sized.Measured.Rounds, RoundsAtPasses(46u, 0.9, 0.8).Rounds);
    const std::optional<std::string> why =
        WhyTheSizedReadCostCannotStand(sized, PageReadPattern::Scattered, kMaxPassesPerSpan);
    ASSERT_TRUE(why.has_value());
    EXPECT_TRUE(why->ends_with(", after 2 measurements, the last at 46 passes a span and a median Direct span of "
                               "32.20 ms, stopped by a failed measurement (the cap: 4 measurements, Direct spans of "
                               "128 ms, 1024 passes a span)"))
        << *why;
}

TEST(PageReadCostFigures, AMeasurementThreeTimesSlowerPerPassDoesNotStandAndRecordsTheRefusal)
{
    std::vector<uint32> asked;
    const SizedRounds sized = SizeTheSpansToTheSpread(
        PageReadPattern::Scattered, RoundsWithTimesAtPasses(30u, 0.08, 0.55, 1.0, 0.90), kMaxPassesPerSpan,
        [&asked](uint32 passesPerSpan) -> std::optional<PatternRounds>
        {
            asked.push_back(passesPerSpan);
            // Three times slower per pass (1.65 against 0.55 ms) with a small spread and ratios near 1.
            return RoundsWithTimesAtPasses(passesPerSpan, 0.08, 1.65, 0.05, 1.65);
        });
    EXPECT_EQ(asked, (std::vector<uint32>{59u}));
    EXPECT_EQ(sized.Trail.size(), 2u);
    const std::optional<std::string> why = RecordPatternFigures(sized, PageReadPattern::Scattered, kMaxPassesPerSpan);
    ASSERT_TRUE(why.has_value()) << "a measurement three times slower per pass stood";
    const std::string expectedRefusal =
        "measurement 2 ran Direct at 1.650 ms a pass against 0.550 ms a pass in measurement 1, over 1.5 times apart";
    EXPECT_TRUE(why->starts_with("Scattered: " + expectedRefusal)) << *why;
    EXPECT_TRUE(why->ends_with(", after 2 measurements, the last at 59 passes a span and a median Direct span of "
                               "97.35 ms, stopped by spans that ran past the next target of 64 ms (the cap: 4 "
                               "measurements, Direct spans of 128 ms, 1024 passes a span)"))
        << *why;
    EXPECT_FALSE(RecordedProperty("Direct.Scattered.readNsPerPixel").has_value());
    EXPECT_FALSE(RecordedProperty("TableInBuffer.Scattered.readRatio").has_value());
    EXPECT_EQ(RecordedProperty("Scattered.refusedMeasurements").value_or("none"), expectedRefusal);
}

TEST(PageReadCostFigures, ATransientPassTimeDriftIsMeasuredAgainAndRecoversAgainstTheBaseline)
{
    std::vector<uint32> asked;
    const SizedRounds sized = SizeTheSpansToTheSpread(
        PageReadPattern::Scattered, RoundsWithTimesAtPasses(32u, 0.10, 0.50, 0.80, 0.80), kMaxPassesPerSpan,
        [&asked](uint32 passesPerSpan) -> std::optional<PatternRounds>
        {
            asked.push_back(passesPerSpan);
            if (asked.size() == 1u)
                return RoundsWithTimesAtPasses(passesPerSpan, 0.10, 0.85, 0.05, 0.85);
            // Recovers to 0.425 ms a pass: within 1.5 times measurement 1's 0.500, though 2 times faster than
            // measurement 2.
            return RoundsWithTimesAtPasses(passesPerSpan, 0.10, 0.425, 0.05, 0.70);
        });
    EXPECT_EQ(asked, (std::vector<uint32>{64u, 76u}));
    EXPECT_EQ(sized.Trail.size(), 3u);
    EXPECT_EQ(sized.Measured.PassesPerSpan, 76u);
    EXPECT_FALSE(RecordPatternFigures(sized, PageReadPattern::Scattered, kMaxPassesPerSpan).has_value());
    EXPECT_TRUE(RecordedProperty("Direct.Scattered.readNsPerPixel").has_value());
    EXPECT_TRUE(RecordedProperty("TableInBuffer.Scattered.readRatio").has_value());
    EXPECT_EQ(RecordedProperty("Scattered.refusedMeasurements").value_or("none"),
              "measurement 2 ran Direct at 0.850 ms a pass against 0.500 ms a pass in measurement 1, over 1.5 times "
              "apart");
}

TEST(PageReadCostFigures, ASustainedPassTimeDriftRefusesEveryLaterMeasurementAndDoesNotStand)
{
    std::vector<uint32> asked;
    const SizedRounds sized = SizeTheSpansToTheSpread(
        PageReadPattern::Scattered, RoundsWithTimesAtPasses(32u, 0.10, 0.50, 0.80, 0.80), kMaxPassesPerSpan,
        [&asked](uint32 passesPerSpan) -> std::optional<PatternRounds>
        {
            asked.push_back(passesPerSpan);
            return RoundsWithTimesAtPasses(passesPerSpan, 0.10, 0.85, 0.05, 0.85);
        });
    EXPECT_EQ(asked, (std::vector<uint32>{64u, 76u, 151u}));
    EXPECT_EQ(sized.Trail.size(), kMostMeasurementsOfAPattern);
    const std::optional<std::string> why = RecordPatternFigures(sized, PageReadPattern::Scattered, kMaxPassesPerSpan);
    ASSERT_TRUE(why.has_value()) << "a sustained 1.7 times slowdown stood";
    EXPECT_TRUE(why->starts_with("Scattered: measurement 4 ran Direct at 0.850 ms a pass against 0.500 ms a pass in "
                                 "measurement 1, over 1.5 times apart"))
        << *why;
    EXPECT_TRUE(why->ends_with(", after 4 measurements, the last at 151 passes a span and a median Direct span of "
                               "128.35 ms, stopped by the measurement count (the cap: 4 measurements, Direct spans of "
                               "128 ms, 1024 passes a span)"))
        << *why;
    EXPECT_FALSE(RecordedProperty("Direct.Scattered.readNsPerPixel").has_value());
    EXPECT_EQ(RecordedProperty("Scattered.refusedMeasurements").value_or("none"),
              "measurement 2 ran Direct at 0.850 ms a pass against 0.500 ms a pass in measurement 1, over 1.5 times "
              "apart; measurement 3 ran Direct at 0.850 ms a pass against 0.500 ms a pass in measurement 1, over 1.5 "
              "times apart; measurement 4 ran Direct at 0.850 ms a pass against 0.500 ms a pass in measurement 1, over "
              "1.5 times apart");
}

TEST(PageReadCostFigures, APassTimeWithinTheFactorStandsAndAFasterPassTimeDriftIsRefused)
{
    // A normal warm-up drop (0.540 to 0.455 to 0.435 ms a pass) stands with no refused measurement.
    {
        uint32 step = 0u;
        const SizedRounds sized = SizeTheSpansToTheSpread(
            PageReadPattern::Scattered, RoundsWithTimesAtPasses(30u, 0.10, 0.54, 0.90, 0.70), kMaxPassesPerSpan,
            [&step](uint32 passesPerSpan) -> std::optional<PatternRounds>
            {
                ++step;
                if (step == 1u)
                    return RoundsWithTimesAtPasses(passesPerSpan, 0.10, 0.455, 0.50, 0.70);
                return RoundsWithTimesAtPasses(passesPerSpan, 0.10, 0.435, 0.05, 0.70);
            });
        EXPECT_EQ(sized.Trail.size(), 3u);
        EXPECT_FALSE(RecordPatternFigures(sized, PageReadPattern::Scattered, kMaxPassesPerSpan).has_value());
        EXPECT_FALSE(RecordedProperty("Scattered.refusedMeasurements").has_value());
    }
    // Exactly 1.5 times slower (0.50 to 0.75 ms) and exactly 1.5 times faster (0.75 to 0.50 ms) both stand.
    {
        const SizedRounds slower = SizeTheSpansToTheSpread(
            PageReadPattern::Scattered, RoundsWithTimesAtPasses(32u, 0.10, 0.50, 0.80, 0.90), kMaxPassesPerSpan,
            [](uint32 passesPerSpan) -> std::optional<PatternRounds>
            { return RoundsWithTimesAtPasses(passesPerSpan, 0.10, 0.75, 0.05, 0.90); });
        EXPECT_EQ(slower.Trail.size(), 2u);
        EXPECT_FALSE(WhyTheSizedReadCostCannotStand(slower, PageReadPattern::Scattered, kMaxPassesPerSpan).has_value());

        const SizedRounds faster = SizeTheSpansToTheSpread(
            PageReadPattern::Scattered, RoundsWithTimesAtPasses(22u, 0.10, 0.75, 1.00, 0.90), kMaxPassesPerSpan,
            [](uint32 passesPerSpan) -> std::optional<PatternRounds>
            { return RoundsWithTimesAtPasses(passesPerSpan, 0.10, 0.50, 0.05, 0.90); });
        EXPECT_EQ(faster.Trail.size(), 2u);
        EXPECT_FALSE(WhyTheSizedReadCostCannotStand(faster, PageReadPattern::Scattered, kMaxPassesPerSpan).has_value());
    }
    // More than 1.5 times faster (0.75 to 0.45 ms) is refused and does not stand.
    {
        const SizedRounds faster = SizeTheSpansToTheSpread(
            PageReadPattern::Scattered, RoundsWithTimesAtPasses(22u, 0.10, 0.75, 1.00, 0.90), kMaxPassesPerSpan,
            [](uint32 passesPerSpan) -> std::optional<PatternRounds>
            { return RoundsWithTimesAtPasses(passesPerSpan, 0.10, 0.45, 0.05, 0.90); });
        EXPECT_EQ(faster.Trail.size(), kMostMeasurementsOfAPattern);
        const std::optional<std::string> why =
            WhyTheSizedReadCostCannotStand(faster, PageReadPattern::Scattered, kMaxPassesPerSpan);
        ASSERT_TRUE(why.has_value()) << "a measurement 1.67 times faster per pass stood";
        EXPECT_TRUE(why->starts_with("Scattered: measurement 4 ran Direct at 0.450 ms a pass against 0.750 ms a pass in "
                                     "measurement 1, over 1.5 times apart"))
            << *why;
    }
}

TEST_P(PageReadCost, EachLookupReadsTheDirectReadsTexels)
{
    for (PageReadPattern pattern : kPatterns)
    {
        const std::vector<float32> direct = Draw(PageReadForm::Direct, pattern);
        const auto [lowest, highest] = std::minmax_element(direct.begin(), direct.end());
        ASSERT_LT(*lowest, *highest) << "the direct read is constant: the cache did not reach the pass";
        for (PageReadForm form : kLookups)
        {
            const std::vector<float32> lookup = Draw(form, pattern);
            size_t differing = 0;
            size_t first = direct.size();
            for (size_t i = 0; i < direct.size(); ++i)
            {
                if (std::bit_cast<uint32>(lookup[i]) == std::bit_cast<uint32>(direct[i]))
                    continue;
                ++differing;
                first = std::min(first, i);
            }
            EXPECT_EQ(differing, 0u) << FormName(form) << " " << PatternName(pattern) << ": first at pixel ("
                                     << first % kTargetSide << ", " << first / kTargetSide << ")";
        }
    }
}

// Use --gtest_also_run_disabled_tests for a quiet Release measurement. The readback checks run by default.
// Each property is <Form>.<Pattern>.<figure> with <figure>Spread beside it; each figure is the median over the rounds
// of a difference taken within one round.
TEST_P(PageReadCost, DISABLED_RecordsEachFormsGpuTimePerMegapixel)
{
    IQueryPool* pool = m_Device->GetQueryPool();
    if (pool == nullptr || !pool->IsValid())
        GTEST_SKIP() << "the device has no timestamp pool";
    const bool encoderSpans = pool->GetTimestampSemantics() == TimestampSemantics::EncoderSpan;
    RecordProperty("timestamps", encoderSpans ? "EncoderSpan" : "PipelinePoint");
    RecordProperty("megapixels", std::format("{:.3f}", kTargetMegapixels));
    RecordProperty("rounds", int(kTimedRounds - 1u));

    // Warm the clock and the caches, then time a short Direct span of each pattern: round 0's passes a span.
    std::array<uint32, kPatterns.size()> passesPerSpan{};
    {
        auto list = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        list->Begin();
        for (PageReadPattern pattern : kPatterns)
            for (uint32 pass = 0; pass < kWarmPasses; ++pass)
                RecordPass(*list, PageReadForm::Direct, pattern);
        list->End();
        m_Device->ExecuteCommandLists({list.get()});
        m_Device->WaitForIdle();
        for (PageReadPattern pattern : kPatterns)
        {
            const std::string name = std::string("calibration ") + PatternName(pattern);
            double spanMs = 0.0;
            ASSERT_NO_FATAL_FAILURE(TimeSpan(*pool, PageReadForm::Direct, pattern, kCalibrationPasses, name, spanMs));
            ASSERT_GT(spanMs, 0.0) << name;
            ASSERT_NO_FATAL_FAILURE(
                PassesPerSpanFor(spanMs, kCalibrationPasses, encoderSpans, name, passesPerSpan[uint32(pattern)]));
        }
    }

    std::vector<RoundTimes> recorded;
    ASSERT_NO_FATAL_FAILURE(MeasureRounds(*pool, kPatterns, encoderSpans, true, passesPerSpan, recorded));

    // A pattern whose direct read does not clear its spread, or whose longer measurement shifts Direct pass time past
    // kMaxPassTimeFactor, is measured again alone. A pattern that cannot stand records no read cost or ratio and skips.
    const uint32 passCap = PassesPerSpanCap(encoderSpans);
    std::vector<std::string> voidPatterns;
    for (PageReadPattern pattern : kPatterns)
    {
        const SizedRounds sized = SizeTheSpansToTheSpread(
            pattern, {recorded, passesPerSpan[uint32(pattern)]}, passCap,
            [this, pool, pattern, encoderSpans](uint32 passesAgain)
            { return MeasureAgain(*pool, pattern, encoderSpans, passesAgain); });
        if (HasFatalFailure())
            return;
        const std::optional<std::string> why = RecordPatternFigures(sized, pattern, passCap);
        if (why.has_value())
            voidPatterns.push_back(*why);
    }
    if (!voidPatterns.empty())
        GTEST_SKIP() << Join(voidPatterns, "; ");
}

INSTANTIATE_TEST_SUITE_P(Interfaces, PageReadCost, ::testing::ValuesIn(TestUtils::GraphicsInterfacesInThisBuild()),
                         TestUtils::GraphicsInterfaceInstanceName);
