#include <gtest/gtest.h>

#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrainECS/CBTWaterPlane.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Mathematics/Angle.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/WorldPosition.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanClipSim.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanSplineRaster.h"
#include "Ocean/OceanTypes.h"
#include "Ocean/OceanWaterMaterial.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"
#include "OceanPatternFrame.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <optional>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Ocean;

namespace
{
// The probes sample one-LOD cascades of 4x4 one-metre texels. Every row of the
// probe texture holds the same four columns.
constexpr uint32_t kProbeExtent = 4;
constexpr uint32_t kSampledCascades = static_cast<uint32_t>(OceanSampledCascade::Count);
// Set 2 binding 4 is the OceanCascadeLayout block.
constexpr uint32_t kCascadeLayoutSet = 2;
constexpr uint32_t kCascadeLayoutBinding = 4;

// The clip probe's cascade: columns x < 2 m hold water (0), columns x >= 2 m are
// clipped (1), so the body's east edge sits at x = 2 m.
constexpr float kWater = 0.0f;
constexpr float kClipped = 1.0f;
// Returned outside every baked cascade; distinct from both baked values.
constexpr float kDefaultClippingState = 0.5f;

// The slots probe's texture: 1 only in column 2, so a helper reads 1 only at its
// own point (column 2 of its own layout) and 0 or its unavailable value when it
// places the point with another cascade's layout (outside the tile, or clamped
// to column 0 or 3).
constexpr std::array<float, kProbeExtent> kSlotColumns{0.0f, 0.0f, 1.0f, 0.0f};
// World distance between the cascades' origins in the slots probe: far beyond
// one 4 m tile.
constexpr float kSlotOriginSpacing = 100.0f;

struct ClipProbeData
{
    std::array<float, 8> PointsXZ{};
    std::array<float, 4> Result{};
};

struct SlotsProbeData
{
    std::array<std::array<float, 4>, kSampledCascades> PointsXZ{};
    std::array<float, 8> Results{};
};

std::vector<uint8_t> LoadProbe(const char* fileName)
{
    return Utils::ReadFile((TestPaths::StagedRoot() / "Shaders" / fileName).string());
}

DescriptorBinding ComputeBinding(uint32_t slot, DescriptorType type)
{
    DescriptorBinding value{};
    value.binding = slot;
    value.type = type;
    value.count = 1;
    value.shaderStages = kShaderStageCompute;
    return value;
}

// One-LOD layout with 1 m texels and its origin at (originX, 0).
OceanCascadeLayoutGPU ProbeLayout(float originX)
{
    OceanCascadeLayoutGPU layout{};
    layout.CascadeOriginScale[0][0] = originX;
    layout.CascadeOriginScale[0][2] = 1.0f;
    layout.CascadeOriginScale[0][3] = 1.0f;
    layout.LodCount = 1;
    return layout;
}

class OceanCascadeLayoutTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_FoamSet.IsValid())
            m_Device->DestroyDescriptorSet(m_FoamSet);
        if (m_FoamOutput.IsValid())
            m_Device->DestroyTexture(m_FoamOutput);
        if (m_View.IsValid())
            m_Device->DestroyTextureView(m_View);
        if (m_Texture.IsValid())
            m_Device->DestroyTexture(m_Texture);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        for (const auto buffer : m_Buffers)
        {
            if (buffer.IsValid())
                m_Device->DestroyBuffer(buffer);
        }
        m_Device->Shutdown();
    }

    BufferHandle MakeBuffer(size_t size, BufferUsage usage, const void* data)
    {
        BufferDesc desc{};
        desc.size = size;
        desc.usage = static_cast<uint32_t>(usage);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        auto buffer = m_Device->CreateBuffer(desc);
        m_Buffers.push_back(buffer);
        if (buffer.IsValid())
        {
            void* mapped = m_Device->MapBuffer(buffer);
            EXPECT_NE(mapped, nullptr);
            if (mapped)
                std::memcpy(mapped, data, size);
            m_Device->UnmapBuffer(buffer);
        }
        return buffer;
    }

    // A one-layer R32_FLOAT cascade texture whose every row holds `columns`,
    // with a linear-clamp sampler: the texture every probe binding samples.
    void CreateProbeTexture(const std::array<float, kProbeExtent>& columns)
    {
        TextureDesc textureDesc{};
        textureDesc.width = textureDesc.height = kProbeExtent;
        textureDesc.depth = textureDesc.mipLevels = textureDesc.arrayLayers = textureDesc.sampleCount = 1;
        textureDesc.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
        textureDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        m_Texture = m_Device->CreateTexture(textureDesc);
        ASSERT_TRUE(m_Texture.IsValid());
        TextureViewDesc viewDesc{};
        viewDesc.viewType = TextureViewType::View2DArray;
        viewDesc.levelCount = viewDesc.layerCount = 1;
        m_View = m_Device->CreateTextureView(m_Texture, viewDesc);
        ASSERT_TRUE(m_View.IsValid());
        m_Sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("CascadeProbe"));
        ASSERT_TRUE(m_Sampler.IsValid());
        std::array<float, kProbeExtent * kProbeExtent> texels{};
        for (uint32_t row = 0; row < kProbeExtent; ++row)
            for (uint32_t column = 0; column < kProbeExtent; ++column)
                texels[row * kProbeExtent + column] = columns[column];
        const auto upload = MakeBuffer(sizeof(texels), BufferUsage::TransferSrc, texels.data());
        ASSERT_TRUE(upload.IsValid());
        auto copy = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        copy->Begin();
        copy->Barrier(ResourceBarrier::CreateTextureBarrier(m_Texture, ResourceState::Undefined, ResourceState::CopyDest));
        copy->CopyBufferToTextureSubresource(upload, m_Texture, 0, 0, kProbeExtent, kProbeExtent);
        copy->Barrier(ResourceBarrier::CreateTextureBarrier(m_Texture, ResourceState::CopyDest, ResourceState::ShaderResource));
        copy->End();
        m_Device->ExecuteCommandLists({copy.get()});
        m_Device->WaitForIdle();
    }

    // One dispatch of `pipeline` with the probe set at set 0 and the ocean set at set 2.
    void DispatchOnce(PipelineHandle pipeline, DescriptorSetHandle probeSet, DescriptorSetHandle oceanSet)
    {
        auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        command->Begin();
        command->SetPipeline(pipeline);
        command->BindDescriptorSet(0, probeSet, pipeline);
        command->BindDescriptorSet(2, oceanSet, pipeline);
        command->Dispatch(1, 1, 1);
        command->End();
        m_Device->ExecuteCommandLists({command.get()});
        m_Device->WaitForIdle();
    }

    // A confined spline river along X from x 550 to 700 (8 m half width), baked
    // through OceanClipSim with `extraSources` and rasterized through
    // OceanSplineRaster with the camera at (cameraX, 0) and the default state
    // clipped, then sampled with the shipped OceanSampleClip at the four XZ points.
    std::array<float, 4> BakeRiverAndSampleClip(float cameraX, const OceanClipSourceGPU* extraSources,
                                                uint32 extraSourceCount, const std::array<float, 8>& pointsXZ)
    {
        std::array<float, 4> result{-17.0f, -17.0f, -17.0f, -17.0f};
        OceanClipSim clip;
        EXPECT_TRUE(clip.Initialize(m_Device.get()));
        clip.SetDefaultClippingState(kClipped);
        clip.SetSources(extraSources, extraSourceCount);
        OceanSplineRaster raster;
        OceanRibbonStyle style{};
        style.Width = 8.0f;
        style.Feather = 1.0f;
        style.Flags = 4u | 16u; // clip + confine: restore water inside the band
        raster.SetTriangles(BuildOceanRibbon({{550, 0, 0, 1, 0}, {700, 0, 0, 1, 0}}, style));
        clip.SetSplineActive(raster.HasField(2), true);
        float bounds[4] = {};
        EXPECT_TRUE(raster.ClipBoundsXZ(bounds[0], bounds[1], bounds[2], bounds[3]));
        clip.SetSplineBounds(true, bounds[0], bounds[1], bounds[2], bounds[3]);
        EXPECT_TRUE(clip.BeginFrame(OceanSnapEye{OceanAnchor{}, cameraX, 0.0f}));

        RenderGraph::RGResourcePool persistent(m_Device.get());
        RenderGraph::RGTransientPool transient(m_Device.get());
        RenderGraph::RGUploadRing ring(m_Device.get(), 2, 262144);
        {
            RenderGraph::RGFrame frame(m_Device.get(), &persistent, &transient, &ring);
            frame.BeginFrame(0);
            const auto params = frame.AllocUpload<OceanClipParamsGPU>();
            EXPECT_TRUE(params.Valid());
            if (!params.Valid())
                return result;
            clip.FillParams(*params.Ptr);
            const RenderGraph::RGTexture clipRG = clip.ImportRG(frame);
            frame.AddPass(
                "OceanClipSim", PassPhase::kEarlySetup,
                [&](RenderGraph::RGPassBuilder& p) { p.Write(clipRG, RenderGraph::RGTextureWrite::Storage); },
                [&clip, buffer = params.Buffer, offset = params.Offset](RenderGraph::RGContext& ctx)
                { clip.RecordDispatch(ctx.GetDevice(), ctx.Cmd, buffer, offset); });
            frame.MarkOutput(clipRG, RenderGraph::RGImageLayout::ShaderReadOnly);
            EXPECT_TRUE(raster.Declare(frame, m_Device.get(), 2u, clipRG, clip.GetLayout(), clip.GetResolution()));
            frame.Execute();
            m_Device->FinalizeFrame();
            m_Device->WaitForIdle();
        }

        const auto bytes = LoadProbe("ocean_clip_probe.comp.spv");
        EXPECT_FALSE(bytes.empty());
        DescriptorSetLayoutDesc probeLayout{}, emptyLayout{}, oceanLayout{};
        probeLayout.bindings = {ComputeBinding(0, DescriptorType::StorageBuffer)};
        oceanLayout.bindings = {ComputeBinding(1, DescriptorType::StorageBuffer),
                                ComputeBinding(4, DescriptorType::UniformBuffer),
                                ComputeBinding(10, DescriptorType::CombinedImageSampler)};
        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(bytes);
        for (const auto& layout : {probeLayout, emptyLayout, oceanLayout})
            pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
        const auto pipeline =
            m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pipelineDesc));
        EXPECT_TRUE(pipeline.IsValid());

        OceanParamsGPU oceanParams{};
        oceanParams.ClipAvailable = 1;
        oceanParams.DefaultClippingState = kClipped;
        OceanSampledCascadeLayoutsGPU cascades{};
        cascades[OceanSampledCascade::Clip] = clip.GetLayout();
        ClipProbeData probe{};
        probe.PointsXZ = pointsXZ;
        probe.Result = result;
        const auto paramsBuffer = MakeBuffer(sizeof(oceanParams), BufferUsage::Storage, &oceanParams);
        const auto cascadeBuffer = MakeBuffer(sizeof(cascades), BufferUsage::Uniform, &cascades);
        const auto probeBuffer = MakeBuffer(sizeof(probe), BufferUsage::Storage, &probe);
        DescriptorSetDesc descriptor{};
        descriptor.layout = probeLayout;
        const auto probeSet = m_Device->CreateDescriptorSet(descriptor);
        descriptor.layout = oceanLayout;
        const auto oceanSet = m_Device->CreateDescriptorSet(descriptor);
        m_Device->UpdateStorageBufferBinding(probeSet, 0, probeBuffer, 0, sizeof(probe));
        m_Device->UpdateStorageBufferBinding(oceanSet, 1, paramsBuffer, 0, sizeof(oceanParams));
        m_Device->UpdateBufferBinding(oceanSet, 4, cascadeBuffer, 0, sizeof(cascades));
        m_Device->UpdateCombinedImageSamplerBinding(oceanSet, 10, clip.GetClipTexture(), clip.GetClipSampler());
        DispatchOnce(pipeline, probeSet, oceanSet);
        ClipProbeData read{};
        if (void* mapped = m_Device->MapBuffer(probeBuffer))
        {
            std::memcpy(&read, mapped, sizeof(read));
            m_Device->UnmapBuffer(probeBuffer);
        }
        return read.Result;
    }

    std::unique_ptr<IDevice> m_Device;
    std::vector<BufferHandle> m_Buffers;
    DescriptorSetHandle m_FoamSet{};
    TextureHandle m_FoamOutput{};
    TextureHandle m_Texture{};
    TextureViewHandle m_View{};
    SamplerHandle m_Sampler{};
};

// Expects every origin of `moved`, a layout of `stored` taken from `anchor` into `view`, composed with the view's
// sector origin, to be the world origin of `stored` within half a unit in the last place; texels and scales keep
// their bits.
void ExpectSameWorldOrigins(const OceanCascadeLayoutGPU& stored, const OceanAnchor& anchor,
                            const OceanCascadeLayoutGPU& moved, const OceanAnchor& view)
{
    const Mathematics::WorldPosition anchorOrigin = OceanAnchorOrigin(anchor);
    const Mathematics::WorldPosition viewOrigin = OceanAnchorOrigin(view);
    ASSERT_GT(stored.LodCount, 2u);
    ASSERT_EQ(moved.LodCount, stored.LodCount);
    for (uint32_t lod = 0; lod < stored.LodCount; ++lod)
    {
        const Mathematics::Vector4& from = stored.CascadeOriginScale[lod];
        const Mathematics::Vector4& to = moved.CascadeOriginScale[lod];
        for (uint32_t axis = 0; axis < 2u; ++axis)
        {
            const double fromOrigin = axis == 0u ? anchorOrigin.X : anchorOrigin.Z;
            const double toOrigin = axis == 0u ? viewOrigin.X : viewOrigin.Z;
            const float magnitude = std::abs(to[axis]);
            const double halfUlp = 0.5 * static_cast<double>(std::nextafter(magnitude, INFINITY) - magnitude);
            EXPECT_LE(std::abs((toOrigin + to[axis]) - (fromOrigin + from[axis])), halfUlp) << "lod " << lod;
        }
        EXPECT_EQ(to[2], from[2]);
        EXPECT_EQ(to[3], from[3]);
    }
}

} // namespace

// A 9x9 field leaves one live column and row in the last 8x8 groups. Their
// neighbors outside the output still supply displacement for the difference.
TEST_F(OceanCascadeLayoutTest, FoamBreaksOnBothSidesOfAPartialWorkgroupBoundary)
{
    constexpr uint32_t extent = 9;
    const auto bytes = LoadProbe("ocean_foam_sim.comp.spv");
    ASSERT_FALSE(bytes.empty());
    DescriptorSetDesc set{};
    set.layout.bindings = {ComputeBinding(0, DescriptorType::UniformBuffer),
                           ComputeBinding(1, DescriptorType::CombinedImageSampler),
                           ComputeBinding(2, DescriptorType::CombinedImageSampler),
                           ComputeBinding(3, DescriptorType::StorageImage),
                           ComputeBinding(4, DescriptorType::CombinedImageSampler),
                           ComputeBinding(5, DescriptorType::CombinedImageSampler),
                           ComputeBinding(6, DescriptorType::CombinedImageSampler)};
    ComputePipelineDesc desc{};
    desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(bytes);
    desc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(set.layout));
    const auto pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(desc));
    ASSERT_TRUE(pipeline.IsValid());

    // The input snaps six meters east of the output. Only columns 7 and 8
    // straddle the step from +2 to -2 meters of X displacement.
    ASSERT_NO_FATAL_FAILURE(CreateProbeTexture({2.0f, 2.0f, -2.0f, -2.0f}));
    OceanFoamParamsGPU params{};
    params.Resolution = extent;
    params.LodCount = 1;
    params.DeltaTime = 1.0f;
    params.ShapeRespectShallowAttenuation = 0.0f;
    params.CombinedDisplacementAvailable = 1;
    params.Cascade = ProbeLayout(0.0f);
    params.CombineCascade = ProbeLayout(6.0f);
    const auto uniform = MakeBuffer(sizeof(params), BufferUsage::Uniform, &params);
    ASSERT_TRUE(uniform.IsValid());
    const auto readback = m_Device->CreateReadbackBuffer(extent * extent * 4u * sizeof(uint16_t));
    ASSERT_TRUE(readback.IsValid());
    m_Buffers.push_back(readback);
    TextureDesc output{};
    output.width = output.height = extent;
    output.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    output.flags = TextureCreateFlags::ForceArrayView;
    output.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::TransferSrc);
    m_FoamOutput = m_Device->CreateTexture(output);
    ASSERT_TRUE(m_FoamOutput.IsValid());
    m_FoamSet = m_Device->CreateDescriptorSet(set);
    ASSERT_TRUE(m_FoamSet.IsValid());
    m_Device->UpdateBufferBinding(m_FoamSet, 0, uniform, 0, sizeof(params));
    for (const uint32_t slot : {1u, 2u, 4u, 5u, 6u})
        m_Device->UpdateCombinedImageSamplerBinding(m_FoamSet, slot, m_View, m_Sampler);
    m_Device->UpdateStorageImageBinding(m_FoamSet, 3, m_FoamOutput);

    auto command = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    command->Begin();
    command->Barrier(ResourceBarrier::CreateTextureBarrier(m_FoamOutput, ResourceState::Undefined,
                                                           ResourceState::UnorderedAccess));
    command->SetPipeline(pipeline);
    command->BindDescriptorSet(0, m_FoamSet, pipeline);
    command->Dispatch(2, 2, 1);
    command->Barrier(ResourceBarrier::CreateTextureBarrier(m_FoamOutput, ResourceState::UnorderedAccess,
                                                           ResourceState::CopySource));
    command->CopyTextureToBuffer(m_FoamOutput, readback, extent, extent);
    command->End();
    m_Device->ExecuteCommandLists({command.get()});
    m_Device->WaitForIdle();
    const auto* texels = static_cast<const uint16_t*>(m_Device->MapBuffer(readback));
    ASSERT_NE(texels, nullptr);
    for (uint32_t y = 0; y < extent; ++y)
        for (uint32_t x = 0; x < extent; ++x)
        {
            // Jacobian = 1 + (-2 - 2) / 2 = -1 at the fold. One second
            // deposits 1 + 0.35 there and zero on the flat part.
            const float expected = x >= 7u ? 1.35f : 0.0f;
            const float foam = Mathematics::HalfToFloat(texels[(y * extent + x) * 4u]);
            EXPECT_NEAR(foam, expected, 0.001f) << "x=" << x << " y=" << y;
        }
    m_Device->UnmapBuffer(readback);
}

// The clip cascade and the foam cascade snap to the camera on different frames,
// so when only the camera moves the foam layout can differ from the layout the
// clip was baked with. The body's edges must stay where the clip was baked.
TEST_F(OceanCascadeLayoutTest, ClipRegionEdgesStayPutWhenOnlyTheCameraMoves)
{
    const auto bytes = LoadProbe("ocean_clip_probe.comp.spv");
    ASSERT_FALSE(bytes.empty());
    DescriptorSetLayoutDesc probeLayout{}, emptyLayout{}, oceanLayout{};
    probeLayout.bindings = {ComputeBinding(0, DescriptorType::StorageBuffer)};
    oceanLayout.bindings = {ComputeBinding(1, DescriptorType::StorageBuffer),
                            ComputeBinding(4, DescriptorType::UniformBuffer),
                            ComputeBinding(10, DescriptorType::CombinedImageSampler)};
    ComputePipelineDesc pipelineDesc{};
    pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(bytes);
    for (const auto& layout : {probeLayout, emptyLayout, oceanLayout})
        pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
    const auto pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pipelineDesc));
    ASSERT_TRUE(pipeline.IsValid());
    ASSERT_NO_FATAL_FAILURE(CreateProbeTexture({kWater, kWater, kClipped, kClipped}));

    OceanParamsGPU params{};
    params.ClipAvailable = 1;
    params.DefaultClippingState = kDefaultClippingState;
    OceanSampledCascadeLayoutsGPU cascades{};
    cascades[OceanSampledCascade::Clip] = ProbeLayout(0.0f);
    OceanCascadeLayoutGPU& foamLayout = cascades[OceanSampledCascade::Foam];
    foamLayout = ProbeLayout(0.0f);
    // Texel centres either side of the east edge, on the middle row.
    ClipProbeData probe{};
    probe.PointsXZ = {0.5f, 1.5f, 1.5f, 1.5f, 2.5f, 1.5f, 3.5f, 1.5f};
    probe.Result = {-17.0f, -17.0f, -17.0f, -17.0f};
    const auto paramsBuffer = MakeBuffer(sizeof(params), BufferUsage::Storage, &params);
    const auto cascadeBuffer = MakeBuffer(sizeof(cascades), BufferUsage::Uniform, &cascades);
    const auto probeBuffer = MakeBuffer(sizeof(probe), BufferUsage::Storage, &probe);
    ASSERT_TRUE(paramsBuffer.IsValid());
    ASSERT_TRUE(cascadeBuffer.IsValid());
    ASSERT_TRUE(probeBuffer.IsValid());
    DescriptorSetDesc descriptor{};
    descriptor.layout = probeLayout;
    const auto probeSet = m_Device->CreateDescriptorSet(descriptor);
    descriptor.layout = oceanLayout;
    const auto oceanSet = m_Device->CreateDescriptorSet(descriptor);
    ASSERT_TRUE(probeSet.IsValid());
    ASSERT_TRUE(oceanSet.IsValid());
    m_Device->UpdateStorageBufferBinding(probeSet, 0, probeBuffer, 0, sizeof(probe));
    m_Device->UpdateStorageBufferBinding(oceanSet, 1, paramsBuffer, 0, sizeof(params));
    m_Device->UpdateBufferBinding(oceanSet, 4, cascadeBuffer, 0, sizeof(cascades));
    m_Device->UpdateCombinedImageSamplerBinding(oceanSet, 10, m_View, m_Sampler);

    // The camera moves along x by whole texels; only the foam cascade has
    // re-snapped to it.
    for (const float foamOriginX : {0.0f, -2.0f, 2.0f, -64.0f})
    {
        SCOPED_TRACE(::testing::Message() << "foam origin x=" << foamOriginX);
        foamLayout.CascadeOriginScale[0][0] = foamOriginX;
        m_Device->UpdateBuffer(cascadeBuffer, 0, sizeof(cascades), &cascades);
        m_Device->UpdateBuffer(probeBuffer, 0, sizeof(probe), &probe);
        DispatchOnce(pipeline, probeSet, oceanSet);
        ClipProbeData read{};
        void* mapped = m_Device->MapBuffer(probeBuffer);
        ASSERT_NE(mapped, nullptr);
        std::memcpy(&read, mapped, sizeof(read));
        m_Device->UnmapBuffer(probeBuffer);
        EXPECT_FLOAT_EQ(read.Result[0], kWater);
        EXPECT_FLOAT_EQ(read.Result[1], kWater);
        EXPECT_FLOAT_EQ(read.Result[2], kClipped);
        EXPECT_FLOAT_EQ(read.Result[3], kClipped);
    }
}

// Every sample helper that reads the layout block places its texture with its
// own cascade's slot: each cascade's layout sits 100 m from the others, and each
// helper reads its marked texel only through its own slot.
TEST_F(OceanCascadeLayoutTest, EachHelperSamplesWithItsOwnCascadeLayout)
{
    const auto bytes = LoadProbe("ocean_cascade_slots_probe.comp.spv");
    ASSERT_FALSE(bytes.empty());
    // The bindings of the seven sampled cascade textures, in OceanSampledCascade
    // order: foam, seabed depth, flow, dynamic waves, wave mask, clip, albedo.
    constexpr std::array<uint32_t, kSampledCascades> textureBindings{3, 6, 8, 9, 16, 10, 11};
    DescriptorSetLayoutDesc probeLayout{}, emptyLayout{}, oceanLayout{};
    probeLayout.bindings = {ComputeBinding(0, DescriptorType::StorageBuffer)};
    oceanLayout.bindings = {ComputeBinding(1, DescriptorType::StorageBuffer),
                            ComputeBinding(4, DescriptorType::UniformBuffer)};
    for (const uint32_t slot : textureBindings)
        oceanLayout.bindings.push_back(ComputeBinding(slot, DescriptorType::CombinedImageSampler));
    ComputePipelineDesc pipelineDesc{};
    pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(bytes);
    for (const auto& layout : {probeLayout, emptyLayout, oceanLayout})
        pipelineDesc.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(layout));
    const auto pipeline = m_Device->GetOrCreateComputePipeline(m_Device->InternComputePipeline(pipelineDesc));
    ASSERT_TRUE(pipeline.IsValid());
    ASSERT_NO_FATAL_FAILURE(CreateProbeTexture(kSlotColumns));

    OceanParamsGPU params{};
    params.SeabedDepthAvailable = 1;
    params.FlowAvailable = 1;
    params.DynamicWavesAvailable = 1;
    params.WaveMaskAvailable = 1;
    params.ClipAvailable = 1;
    params.DefaultClippingState = kDefaultClippingState;
    params.AlbedoAvailable = 1;
    OceanSampledCascadeLayoutsGPU cascades{};
    SlotsProbeData probe{};
    for (uint32_t index = 0; index < kSampledCascades; ++index)
    {
        const float originX = kSlotOriginSpacing * static_cast<float>(index);
        cascades.Layouts[index] = ProbeLayout(originX);
        // Column 2, row 2 of this cascade's own tile.
        probe.PointsXZ[index] = {originX + 2.5f, 2.5f, 0.0f, 0.0f};
    }
    probe.Results.fill(-17.0f);
    const auto paramsBuffer = MakeBuffer(sizeof(params), BufferUsage::Storage, &params);
    const auto cascadeBuffer = MakeBuffer(sizeof(cascades), BufferUsage::Uniform, &cascades);
    const auto probeBuffer = MakeBuffer(sizeof(probe), BufferUsage::Storage, &probe);
    ASSERT_TRUE(paramsBuffer.IsValid());
    ASSERT_TRUE(cascadeBuffer.IsValid());
    ASSERT_TRUE(probeBuffer.IsValid());
    DescriptorSetDesc descriptor{};
    descriptor.layout = probeLayout;
    const auto probeSet = m_Device->CreateDescriptorSet(descriptor);
    descriptor.layout = oceanLayout;
    const auto oceanSet = m_Device->CreateDescriptorSet(descriptor);
    ASSERT_TRUE(probeSet.IsValid());
    ASSERT_TRUE(oceanSet.IsValid());
    m_Device->UpdateStorageBufferBinding(probeSet, 0, probeBuffer, 0, sizeof(probe));
    m_Device->UpdateStorageBufferBinding(oceanSet, 1, paramsBuffer, 0, sizeof(params));
    m_Device->UpdateBufferBinding(oceanSet, 4, cascadeBuffer, 0, sizeof(cascades));
    for (const uint32_t slot : textureBindings)
        m_Device->UpdateCombinedImageSamplerBinding(oceanSet, slot, m_View, m_Sampler);

    DispatchOnce(pipeline, probeSet, oceanSet);
    SlotsProbeData read{};
    void* mapped = m_Device->MapBuffer(probeBuffer);
    ASSERT_NE(mapped, nullptr);
    std::memcpy(&read, mapped, sizeof(read));
    m_Device->UnmapBuffer(probeBuffer);
    constexpr std::array<const char*, kSampledCascades> names{
        "foam", "seabed depth", "flow", "dynamic waves", "wave mask", "clip", "albedo"};
    for (uint32_t index = 0; index < kSampledCascades; ++index)
        EXPECT_FLOAT_EQ(read.Results[index], 1.0f) << names[index];
}

// The block the helpers read is the array the CPU uploads: one
// OceanCascadeLayoutGPU per OceanSampledCascade, std140, nothing else.
TEST(OceanCascadeLayoutBlock, ReflectedBlockMatchesTheUploadedStructs)
{
    const auto bytes = LoadProbe("ocean_cascade_slots_probe.comp.spv");
    ASSERT_FALSE(bytes.empty());
    ASSERT_EQ(bytes.size() % sizeof(uint32_t), 0u);
    std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    StageReflectionResult stage{};
    ReflectionOptions options{};
    std::string error;
    ASSERT_TRUE(ReflectSpirv(ShaderStageKind::Compute, words.data(), words.size(),
                            options, stage, &error)) << error;
    const auto meta = MergeStages({stage});
    const BlockLayout* block = nullptr;
    for (const auto& set : meta.Sets)
    {
        if (set.Set != kCascadeLayoutSet)
            continue;
        for (const auto& binding : set.Bindings)
            if (binding.Binding == kCascadeLayoutBinding && binding.Block)
                block = &*binding.Block;
    }
    ASSERT_NE(block, nullptr);
    EXPECT_EQ(block->Size, sizeof(OceanSampledCascadeLayoutsGPU));
    ASSERT_EQ(block->Members.size(), 1u);
    const Member& cascades = block->Members[0];
    EXPECT_EQ(cascades.Offset, 0u);
    ASSERT_EQ(cascades.Type.ArrayDims, std::vector<uint32_t>{kSampledCascades});
    ASSERT_TRUE(cascades.ArrayStride.has_value());
    EXPECT_EQ(*cascades.ArrayStride, sizeof(OceanCascadeLayoutGPU));
    // Reflection records nested members' types, not their offsets. A vec4 per LOD
    // then a uvec4 is std140 offsets 0 and 16 * kMaxOceanLodCascades: the CPU
    // struct's CascadeOriginScale and LodCount lane.
    ASSERT_EQ(cascades.Type.StructMembers.size(), 2u);
    const TypeDesc& originScale = cascades.Type.StructMembers[0].Type;
    EXPECT_EQ(originScale.Kind, TypeKind::Vector);
    EXPECT_EQ(originScale.Base, BaseType::Float);
    EXPECT_EQ(originScale.VecSize, 4u);
    EXPECT_EQ(originScale.ArrayDims, std::vector<uint32_t>{kMaxOceanLodCascades});
    EXPECT_EQ(offsetof(OceanCascadeLayoutGPU, LodCount), 16u * kMaxOceanLodCascades);
    const TypeDesc& lodCountLane = cascades.Type.StructMembers[1].Type;
    EXPECT_EQ(lodCountLane.Kind, TypeKind::Vector);
    EXPECT_EQ(lodCountLane.Base, BaseType::UInt);
    EXPECT_EQ(lodCountLane.VecSize, 4u);
    EXPECT_TRUE(lodCountLane.ArrayDims.empty());
}

// The CPU fill: each slot carries its own sim's snapped layout, clamped by the
// authored LOD limit except the clip's, whose coarsest layer covers all authored
// water; a cascade the consumer does not bind keeps LodCount 0.
TEST_F(OceanCascadeLayoutTest, SampledCascadeLayoutsTakesEachSimsOwnLayout)
{
    OceanRenderFeature feature;
    IDevice* device = m_Device.get();
    ASSERT_TRUE(feature.GetFoamSim().Initialize(device));
    ASSERT_TRUE(feature.GetSeabedDepth().Initialize(device));
    ASSERT_TRUE(feature.GetFlow().Initialize(device));
    ASSERT_TRUE(feature.GetDynWaves().Initialize(device));
    ASSERT_TRUE(feature.GetWaveMask().Initialize(device));
    ASSERT_TRUE(feature.GetClip().Initialize(device));
    ASSERT_TRUE(feature.GetAlbedo().Initialize(device));
    // Each sim snapped to a different camera, as when they snap on different frames.
    feature.GetFoamSim().BeginFrame(OceanSnapEye{OceanAnchor{}, -1000.0f, 0.0f});
    feature.GetSeabedDepth().BeginFrame(OceanSnapEye{OceanAnchor{}, -600.0f, 0.0f});
    feature.GetFlow().BeginFrame(OceanSnapEye{OceanAnchor{}, -200.0f, 0.0f});
    feature.GetDynWaves().BeginFrame(OceanSnapEye{OceanAnchor{}, 200.0f, 0.0f});
    feature.GetWaveMask().BeginFrame(OceanSnapEye{OceanAnchor{}, 600.0f, 0.0f});
    feature.GetClip().BeginFrame(OceanSnapEye{OceanAnchor{}, 1000.0f, 0.0f});
    feature.GetAlbedo().BeginFrame(OceanSnapEye{OceanAnchor{}, 1400.0f, 0.0f});
    const std::array<const OceanCascadeLayoutGPU*, kSampledCascades> own{
        &feature.GetFoamSim().GetFoamLayout(), &feature.GetSeabedDepth().GetLayout(),
        &feature.GetFlow().GetLayout(),        &feature.GetDynWaves().GetLayout(),
        &feature.GetWaveMask().GetLayout(),    &feature.GetClip().GetLayout(),
        &feature.GetAlbedo().GetLayout()};

    OceanRenderFeature::SampledCascadeAvailability available{};
    for (uint32_t index = 0; index < kSampledCascades; ++index)
        available.Available[index] = true;
    const OceanSampledCascadeLayoutsGPU all = feature.SampledCascadeLayouts(available, OceanAnchor{});
    for (uint32_t index = 0; index < kSampledCascades; ++index)
    {
        SCOPED_TRACE(::testing::Message() << "cascade " << index);
        ASSERT_GT(own[index]->LodCount, 2u);
        EXPECT_EQ(std::memcmp(&all.Layouts[index], own[index], sizeof(OceanCascadeLayoutGPU)), 0);
        for (uint32_t other = 0; other < index; ++other)
            EXPECT_NE(all.Layouts[index].CascadeOriginScale[0][0], all.Layouts[other].CascadeOriginScale[0][0]);
    }

    available[OceanSampledCascade::Albedo] = false;
    feature.SetLodCountLimit(2);
    const OceanSampledCascadeLayoutsGPU limited = feature.SampledCascadeLayouts(available, OceanAnchor{});
    EXPECT_EQ(limited[OceanSampledCascade::Albedo].LodCount, 0u);
    for (uint32_t index = 0; index < kSampledCascades; ++index)
    {
        if (index == static_cast<uint32_t>(OceanSampledCascade::Albedo))
            continue;
        SCOPED_TRACE(::testing::Message() << "cascade " << index);
        const bool clip = index == static_cast<uint32_t>(OceanSampledCascade::Clip);
        EXPECT_EQ(limited.Layouts[index].LodCount, clip ? own[index]->LodCount : 2u);
        EXPECT_EQ(std::memcmp(limited.Layouts[index].CascadeOriginScale, own[index]->CascadeOriginScale,
                              sizeof(own[index]->CascadeOriginScale)),
                  0);
    }
}

// A view in another sector reads every camera-snapped layout, the combined layout and the water-material
// footprints in its own frame. Each moves from the anchor it was written in by the exact sector step, rounded
// once, so its origin composed with the view's sector origin is its world origin within half a unit in the last
// place. In the frame of its anchor each upload is the stored one, byte for byte (guard (a) at sector (0,0)).
TEST_F(OceanCascadeLayoutTest, AViewInAnotherSectorReadsEveryLayoutAndFootprintInItsOwnFrame)
{
    OceanRenderFeature feature;
    IDevice* device = m_Device.get();
    ASSERT_TRUE(feature.GetFoamSim().Initialize(device));
    ASSERT_TRUE(feature.GetSeabedDepth().Initialize(device));
    ASSERT_TRUE(feature.GetFlow().Initialize(device));
    ASSERT_TRUE(feature.GetDynWaves().Initialize(device));
    ASSERT_TRUE(feature.GetWaveMask().Initialize(device));
    ASSERT_TRUE(feature.GetClip().Initialize(device));
    ASSERT_TRUE(feature.GetAlbedo().Initialize(device));
    ASSERT_TRUE(feature.GetCombineSim().Initialize(device));
    // Each array keeps the anchor of its own last snap: two of them snapped before a sector crossing.
    constexpr OceanAnchor kAnchor{293, -294};
    constexpr OceanAnchor kBefore{292, -294};
    constexpr OceanAnchor kView{294, -293};
    const OceanAnchor written[kSampledCascades] = {kAnchor, kBefore, kAnchor, kAnchor, kBefore, kAnchor, kAnchor};
    feature.GetFoamSim().BeginFrame(OceanSnapEye{written[0], 12.37f, -19.83f});
    feature.GetSeabedDepth().BeginFrame(OceanSnapEye{written[1], 1036.37f, -19.83f});
    feature.GetFlow().BeginFrame(OceanSnapEye{written[2], 12.37f, -19.83f});
    feature.GetDynWaves().BeginFrame(OceanSnapEye{written[3], 12.37f, -19.83f});
    feature.GetWaveMask().BeginFrame(OceanSnapEye{written[4], 1036.37f, -19.83f});
    feature.GetClip().BeginFrame(OceanSnapEye{written[5], 12.37f, -19.83f});
    feature.GetAlbedo().BeginFrame(OceanSnapEye{written[6], 12.37f, -19.83f});
    feature.GetCombineSim().BeginFrame(OceanSnapEye{kAnchor, 12.37f, -19.83f});
    const std::array<const OceanCascadeLayoutGPU*, kSampledCascades> own{
        &feature.GetFoamSim().GetFoamLayout(), &feature.GetSeabedDepth().GetLayout(),
        &feature.GetFlow().GetLayout(),        &feature.GetDynWaves().GetLayout(),
        &feature.GetWaveMask().GetLayout(),    &feature.GetClip().GetLayout(),
        &feature.GetAlbedo().GetLayout()};

    OceanRenderFeature::SampledCascadeAvailability available{};
    for (uint32_t index = 0; index < kSampledCascades; ++index)
        available.Available[index] = true;
    const OceanSampledCascadeLayoutsGPU folded = feature.SampledCascadeLayouts(available, kView);
    for (uint32_t index = 0; index < kSampledCascades; ++index)
    {
        SCOPED_TRACE(::testing::Message() << "cascade " << index);
        ExpectSameWorldOrigins(*own[index], written[index], folded.Layouts[index], kView);
    }
    {
        SCOPED_TRACE("combine");
        ExpectSameWorldOrigins(feature.GetCombineSim().GetLayout(), kAnchor,
                               feature.GetCombineSim().LayoutInAnchor(kView), kView);
    }
    const OceanCascadeLayoutGPU combineInItsAnchor = feature.GetCombineSim().LayoutInAnchor(kAnchor);
    EXPECT_EQ(std::memcmp(&combineInItsAnchor, &feature.GetCombineSim().GetLayout(), sizeof(OceanCascadeLayoutGPU)),
              0);

    OceanWaterMaterialGPU material{};
    material.Bounds = Mathematics::Vector4(-40.25f, 10.5f, 60.75f, 90.125f);
    material.Points[0] = Mathematics::Vector4(-40.25f, 10.5f, 0.0f, 0.0f);
    material.Points[1] = Mathematics::Vector4(60.75f, 10.5f, 0.0f, 0.0f);
    material.Points[2] = Mathematics::Vector4(10.0f, 90.125f, 0.0f, 0.0f);
    material.PointCount = 3.0f;
    material.Priority = 7;
    feature.SetAnchor(kAnchor);
    feature.SetWaterMaterials({material});
    RenderGraph::RGResourcePool persistent(device);
    RenderGraph::RGTransientPool transient(device);
    RenderGraph::RGUploadRing ring(device, 2, 262144);
    RenderGraph::RGFrame frame(device, &persistent, &transient, &ring);
    frame.BeginFrame(0);
    const Mathematics::WorldPosition anchorOrigin = OceanAnchorOrigin(kAnchor);
    const Mathematics::WorldPosition viewOrigin = OceanAnchorOrigin(kView);
    for (const OceanAnchor& viewFrame : {kAnchor, kView})
    {
        SCOPED_TRACE(::testing::Message() << "materials in frame x " << viewFrame.SectorX);
        uint64 bytes = 0;
        const auto upload = feature.UploadWaterMaterials(frame, viewFrame, bytes);
        ASSERT_TRUE(upload.Valid());
        ASSERT_EQ(bytes, 16u + sizeof(OceanWaterMaterialGPU));
        EXPECT_EQ(static_cast<const uint32*>(upload.Ptr)[0], 1u);
        OceanWaterMaterialGPU uploaded{};
        std::memcpy(&uploaded, static_cast<const uint8*>(upload.Ptr) + 16u, sizeof(uploaded));
        const OceanScalePatternFrameGPU ownFrame =
            ComputeOceanScalePatternFrame(viewFrame, material.Surface[1], material.FoamDetail[1]);
        EXPECT_EQ(std::memcmp(&uploaded.PatternFrame, &ownFrame, sizeof(ownFrame)), 0)
            << "the record carries the view's pattern frame at the material's own scales";
        if (viewFrame == kAnchor)
        {
            EXPECT_EQ(std::memcmp(&uploaded, &material, offsetof(OceanWaterMaterialGPU, PatternFrame)), 0);
            continue;
        }
        // The test footprint holds values that move by whole sectors without rounding.
        for (uint32_t corner = 0; corner < 2u; ++corner)
        {
            EXPECT_EQ(viewOrigin.X + uploaded.Bounds[2 * corner], anchorOrigin.X + material.Bounds[2 * corner]);
            EXPECT_EQ(viewOrigin.Z + uploaded.Bounds[2 * corner + 1],
                      anchorOrigin.Z + material.Bounds[2 * corner + 1]);
        }
        for (uint32_t point = 0; point < 3u; ++point)
        {
            EXPECT_EQ(viewOrigin.X + uploaded.Points[point][0], anchorOrigin.X + material.Points[point][0]);
            EXPECT_EQ(viewOrigin.Z + uploaded.Points[point][1], anchorOrigin.Z + material.Points[point][1]);
        }
        EXPECT_EQ(std::memcmp(&uploaded.PointCount, &material.PointCount,
                              offsetof(OceanWaterMaterialGPU, PatternFrame) - offsetof(OceanWaterMaterialGPU, PointCount)),
                  0)
            << "only the footprint and the pattern frame change";
    }
}

// A confined river far from the camera: its spline water lies beyond every
// camera-snapped clip layer (more than 235.5 m away at the default 64 m base
// scale), so only the anchored layer over the authored water can carry it. The
// water must be there wherever the camera is.
TEST_F(OceanCascadeLayoutTest, ConfinedSplineWaterBeyondTheCameraLayersStaysWater)
{
    // On the river 600 m and 650 m from the camera; 40 m beside it; at the camera.
    const auto read = BakeRiverAndSampleClip(0.0f, nullptr, 0u,
                                             {600.0f, 0.0f, 650.0f, 0.0f, 600.0f, 40.0f, 0.0f, 0.0f});
    EXPECT_FLOAT_EQ(read[0], kWater) << "on the river, 600 m out";
    EXPECT_FLOAT_EQ(read[1], kWater) << "on the river, 650 m out";
    EXPECT_FLOAT_EQ(read[2], kClipped) << "beside the river";
    EXPECT_FLOAT_EQ(read[3], kClipped) << "at the camera, no water authored";
}

// Authored water far away widens the anchored layer until its texels are wider
// than a river. The anchored layer is added beyond the camera layers, not in
// place of the outermost one, so a river 150 m from the camera stays inside the
// camera layers and reads water however far away the other water is.
TEST_F(OceanCascadeLayoutTest, DistantWaterDoesNotCoarsenTheCameraLayers)
{
    OceanClipSourceGPU far{};
    far.OriginExtent[0] = -5000.0f;
    far.OriginExtent[2] = 20.0f;
    far.OriginExtent[3] = 20.0f;
    far.ClipState[0] = kWater;
    const auto read = BakeRiverAndSampleClip(450.0f, &far, 1u,
                                             {600.0f, 0.0f, 650.0f, 0.0f, 600.0f, 40.0f, 450.0f, 0.0f});
    EXPECT_FLOAT_EQ(read[0], kWater) << "on the river, 150 m from the camera";
    EXPECT_FLOAT_EQ(read[1], kWater) << "on the river, 200 m from the camera";
    EXPECT_FLOAT_EQ(read[2], kClipped) << "beside the river";
    EXPECT_FLOAT_EQ(read[3], kClipped) << "at the camera, no water authored";
}

// The uniform block at set 0, binding 0 of a staged compute shader; empty when the shader does not
// load, reflect or hold that block.
std::optional<BlockLayout> ReflectComputeParamsBlock(const char* fileName)
{
    const auto bytes = LoadProbe(fileName);
    if (bytes.empty() || bytes.size() % sizeof(uint32_t) != 0u)
        return std::nullopt;
    std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    StageReflectionResult stage{};
    ReflectionOptions options{};
    std::string error;
    if (!ReflectSpirv(ShaderStageKind::Compute, words.data(), words.size(), options, stage, &error))
        return std::nullopt;
    const auto meta = MergeStages({stage});
    for (const auto& set : meta.Sets)
    {
        if (set.Set != 0u)
            continue;
        for (const auto& binding : set.Bindings)
            if (binding.Binding == 0u && binding.Block)
                return *binding.Block;
    }
    return std::nullopt;
}

// The combine block is one packed mirror of OceanCombineParamsGPU: every member starts where the
// previous one ended, the embedded cascade layout starts at the CPU struct's Cascade offset, and
// the block ends where the CPU struct ends.
TEST(OceanCombineParamsBlock, ReflectedBlockMatchesTheUploadedStruct)
{
    const std::optional<BlockLayout> reflected = ReflectComputeParamsBlock("ocean_combine.comp.spv");
    ASSERT_TRUE(reflected.has_value());
    const BlockLayout* block = &*reflected;
    EXPECT_EQ(block->Size, sizeof(OceanCombineParamsGPU));
    uint32_t cursor = 0;
    for (const auto& member : block->Members)
    {
        EXPECT_EQ(member.Offset, cursor) << member.Name;
        if (member.Name == "uCascadeOriginScale")
            EXPECT_EQ(member.Offset, offsetof(OceanCombineParamsGPU, Cascade));
        if (member.Name == "uPatternOffsetX")
            EXPECT_EQ(member.Offset, offsetof(OceanCombineParamsGPU, PatternOffsetX));
        cursor += member.Size;
    }
    EXPECT_EQ(cursor, sizeof(OceanCombineParamsGPU));
}

// The wave-mask block ends with the local waves' anchor phases, where the CPU struct holds them.
TEST(OceanWaveMaskParamsBlock, ReflectedBlockMatchesTheUploadedStruct)
{
    const std::optional<BlockLayout> block = ReflectComputeParamsBlock("ocean_wavemask_sim.comp.spv");
    ASSERT_TRUE(block.has_value());
    EXPECT_EQ(block->Size, sizeof(OceanWaveMaskParamsGPU));
    bool foundSourcePhases = false;
    bool foundPolygonPhases = false;
    for (const auto& member : block->Members)
    {
        if (member.Name == "uSourceWavePhases")
        {
            foundSourcePhases = true;
            EXPECT_EQ(member.Offset, offsetof(OceanWaveMaskParamsGPU, SourceWavePhases));
        }
        if (member.Name == "uPolygonWavePhases")
        {
            foundPolygonPhases = true;
            EXPECT_EQ(member.Offset, offsetof(OceanWaveMaskParamsGPU, PolygonWavePhases));
        }
    }
    EXPECT_TRUE(foundSourcePhases);
    EXPECT_TRUE(foundPolygonPhases);
}

// The underwater pass and the light shafts read the wave mask at positions in the view's ocean frame: the layout
// they get for a camera 300 km out is the mask's layout moved into the camera's sector, not the world frame's.
TEST_F(OceanCascadeLayoutTest, TheWaveMaskLayoutOfAViewIsInTheViewsSector)
{
    OceanRenderFeature feature;
    ASSERT_TRUE(feature.GetWaveMask().Initialize(m_Device.get()));
    constexpr OceanAnchor kAnchor{293, -294};
    constexpr OceanAnchor kView{294, -294};
    feature.GetWaveMask().BeginFrame(OceanSnapEye{kAnchor, 1036.37f, -19.83f});
    const Mathematics::WorldPosition viewOrigin = OceanAnchorOrigin(kView);
    CameraData camera{};
    Engine::Renderer::SetCameraEye(camera, {viewOrigin.X + 12.37, 6.21, viewOrigin.Z - 19.83});
    ASSERT_EQ(OceanCameraSector(camera), kView);

    const OceanCascadeLayoutGPU inView = feature.GetWaveMask().LayoutInAnchor(kView);
    const OceanCascadeLayoutGPU inWorld = feature.GetWaveMask().LayoutInAnchor(OceanAnchor{});
    ASSERT_NE(std::memcmp(&inView, &inWorld, sizeof(OceanCascadeLayoutGPU)), 0);
    const OceanCascadeLayoutGPU got = feature.GetWaveMaskLayoutForView(camera);
    EXPECT_EQ(std::memcmp(&got, &inView, sizeof(OceanCascadeLayoutGPU)), 0);
}

namespace
{
// The ocean of the seabed cover tests: a fog that hides the seabed, refraction, and a dynamic-wave clamp of 3 m.
OceanParamsGPU SeabedCoverParams()
{
    OceanParamsGPU params{};
    params.DepthFogDensity = {0.4f, 0.3f, 0.35f};
    params.RefractionStrength = 0.5f;
    params.DynWavesDisplacementClamp = 3.0f;
    return params;
}

// A camera at (eyeX, eyeY, 0), over the sea level 0, that looks 20 degrees down at the sea along +Z.
Rendering::CameraData SeabedCoverCamera(float eyeY = 100.0f, float eyeX = 0.0f)
{
    Rendering::CameraData camera{};
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(Mathematics::ToRadians(60.0f), 16.0f / 9.0f, 0.1f,
                                                             1000.0f);
    const Mathematics::Vector3 eye(eyeX, eyeY, 0.0f);
    camera.view = Mathematics::MakeLookAtLH(eye, eye + Mathematics::Vector3(0.0f, -0.34f, 0.94f),
                                            Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition{double(eyeX), double(eyeY), 0.0});
    return camera;
}
} // namespace

// The seabed cover takes the clearest water of the ocean and its materials (least fog density, largest refraction
// strength), as an ocean authored with it gives. Moving dynamic waves lower the floor by their clamp, and it holds
// when they stop; quiescent ones, which the surface does not draw, leave it. A volume or an exclusion that breaks the
// surface leaves no cover.
TEST_F(OceanCascadeLayoutTest, SeabedCoverTakesTheClearestWaterAndNoCoverWhereTheSurfaceBreaks)
{
    OceanRenderFeature feature;
    ASSERT_TRUE(feature.Initialize(m_Device.get()));
    ASSERT_TRUE(feature.IsDynWavesReady());
    const OceanParamsGPU params = SeabedCoverParams();
    feature.SetParams(params);
    feature.SetHasOcean(true);

    const Rendering::CameraData camera = SeabedCoverCamera();
    const OceanSeabedCover plain = feature.GetSeabedCover(camera, 0.1f);
    ASSERT_GT(plain.HiddenPathM, 0.0f);

    OceanWaterMaterialGPU material{};
    material.Fog = Mathematics::Vector4(0.9f, 0.1f, 0.9f, 1.5f);
    feature.SetWaterMaterials({material});
    const OceanSeabedCover blended = feature.GetSeabedCover(camera, 0.1f);
    feature.SetWaterMaterials({});
    OceanParamsGPU clearest = params;
    clearest.DepthFogDensity = {0.4f, 0.1f, 0.35f};
    clearest.RefractionStrength = 1.5f;
    feature.SetParams(clearest);
    const OceanSeabedCover authored = feature.GetSeabedCover(camera, 0.1f);
    feature.SetParams(params);
    EXPECT_GT(blended.HiddenPathM, plain.HiddenPathM);
    EXPECT_EQ(blended.HiddenPathM, authored.HiddenPathM);
    EXPECT_EQ(blended.FaintPathM, authored.FaintPathM);
    EXPECT_EQ(blended.RefractionReach, authored.RefractionReach);
    EXPECT_NEAR(blended.RefractionReach, plain.RefractionReach * 3.0f, 1e-6f);

    feature.SetDynWavesEnabled(true);
    ASSERT_TRUE(feature.GetDynWaves().IsQuiescent());
    EXPECT_EQ(feature.GetSeabedCover(camera, 0.1f).SurfaceFloorY, plain.SurfaceFloorY) << "quiescent dynamic waves";
    const OceanWaveImpulseGPU impulse{Mathematics::Vector4(0.0f, 0.0f, 2.0f, 1.0f)};
    feature.GetDynWaves().SetFrameInputs(&impulse, 1u, 1.0f, 0.0f, 0.016f);
    EXPECT_EQ(feature.GetSeabedCover(camera, 0.1f).SurfaceFloorY, plain.SurfaceFloorY - 3.0f);
    feature.SetDynWavesEnabled(false);
    EXPECT_EQ(feature.GetSeabedCover(camera, 0.1f).SurfaceFloorY, plain.SurfaceFloorY - 3.0f) << "the floor holds";

    const OceanRenderFeature::UnderwaterVolumeBox box{Mathematics::Vector3(0.0f, -5.0f, 50.0f),
                                                      Mathematics::Vector3(10.0f, 5.0f, 10.0f)};
    feature.SetUnderwaterVolumes({box});
    EXPECT_EQ(feature.GetSeabedCover(camera, 0.1f).HiddenPathM, 0.0f) << "an underwater volume";
    feature.SetUnderwaterVolumes({});
    feature.SetUnderwaterExclusionVolumes({box});
    EXPECT_EQ(feature.GetSeabedCover(camera, 0.1f).HiddenPathM, 0.0f) << "an exclusion";
    feature.SetUnderwaterExclusionVolumes({});
    EXPECT_EQ(feature.GetSeabedCover(camera, 0.1f).HiddenPathM, plain.HiddenPathM);
}

// An ocean that covers the seabed from SeabedCoverCamera() until a test breaks, reshapes or raises its surface.
class OceanSeabedCoverTest : public OceanCascadeLayoutTest
{
  protected:
    void SetUp() override
    {
        OceanCascadeLayoutTest::SetUp();
        if (IsSkipped())
            return;
        ASSERT_TRUE(m_Feature.Initialize(m_Device.get()));
        m_Feature.SetParams(SeabedCoverParams());
        m_Feature.SetHasOcean(true);
        ASSERT_GT(HiddenPathM(), 0.0f);
    }

    float HiddenPathM() const { return m_Feature.GetSeabedCover(m_Camera, 0.1f).HiddenPathM; }

    OceanRenderFeature m_Feature;
    const Rendering::CameraData m_Camera = SeabedCoverCamera();
};

// A clip source cuts a hole in the surface, where the far plane would show through a culled seabed: no cover. The
// clip with no source keeps it.
TEST_F(OceanSeabedCoverTest, NoCoverWhereAClipSourceCutsTheSurface)
{
    m_Feature.SetClipEnabled(true);
    ASSERT_TRUE(m_Feature.IsClipReady());
    EXPECT_GT(HiddenPathM(), 0.0f) << "the clip with no source";
    OceanClipSourceGPU hole{};
    hole.OriginExtent = Mathematics::Vector4(0.0f, 50.0f, 10.0f, 10.0f);
    m_Feature.GetClip().SetSources(&hole, 1u);
    EXPECT_EQ(HiddenPathM(), 0.0f);
}

// Water bodies that confine the surface leave open ground between them: no cover. Bodies that do not confine it keep it.
TEST_F(OceanSeabedCoverTest, NoCoverWhereWaterBodiesConfineTheSurface)
{
    OceanRenderFeature::WaterBodyBox body{};
    body.CenterXZ = Mathematics::Vector2(0.0f, 50.0f);
    body.HalfExtentXZ = Mathematics::Vector2(20.0f, 20.0f);
    m_Feature.SetWaterBodies({body}, false);
    EXPECT_GT(HiddenPathM(), 0.0f) << "a body that does not confine the surface";
    m_Feature.SetWaterBodies({body}, true);
    EXPECT_EQ(HiddenPathM(), 0.0f);
}

// An underwater volume polygon confines the underwater look to a bounded body: no cover.
TEST_F(OceanSeabedCoverTest, NoCoverWhereAnUnderwaterVolumePolygonBoundsTheWater)
{
    OceanRenderFeature::UnderwaterVolumePolygon polygon{};
    polygon.SurfaceY = 0.0f;
    polygon.Depth = 10.0f;
    polygon.PointCount = 3u;
    polygon.PointsXZ[0] = Mathematics::Vector2(-10.0f, 40.0f);
    polygon.PointsXZ[1] = Mathematics::Vector2(10.0f, 40.0f);
    polygon.PointsXZ[2] = Mathematics::Vector2(0.0f, 60.0f);
    m_Feature.SetUnderwaterVolumePolygons({polygon});
    EXPECT_EQ(HiddenPathM(), 0.0f);
}

// A height or animated-wave input moves the surface past the wave bound: no cover. Another family keeps it.
TEST_F(OceanSeabedCoverTest, NoCoverWhereAnInputMovesTheSurfaceHeight)
{
    OceanInputDrawPacket input{};
    input.CenterZ = 50.0f;
    input.ExtentX = 20.0f;
    input.ExtentZ = 20.0f;
    input.Family = OceanInputFamily::Clip;
    m_Feature.SetTypedInputPackets({input});
    EXPECT_GT(HiddenPathM(), 0.0f) << "a clip input";
    for (const OceanInputFamily family : {OceanInputFamily::Height, OceanInputFamily::AnimatedWaves})
    {
        input.Family = family;
        m_Feature.SetTypedInputPackets({input});
        EXPECT_EQ(HiddenPathM(), 0.0f) << static_cast<int>(family);
    }
}

// A spline ribbon with an underwater volume bounds the water under it: no cover. A ribbon with surface only keeps it.
TEST_F(OceanSeabedCoverTest, NoCoverWhereASplineRibbonHasAnUnderwaterVolume)
{
    OceanRibbonTriangleGPU ribbon{};
    ribbon.A[0] = -5.0f;
    ribbon.A[1] = 45.0f;
    ribbon.B[0] = 5.0f;
    ribbon.B[1] = 45.0f;
    ribbon.C[0] = 0.0f;
    ribbon.C[1] = 55.0f;
    ribbon.Meta[0] = 16u;
    m_Feature.GetSplineRaster().SetTriangles({ribbon});
    EXPECT_GT(HiddenPathM(), 0.0f) << "a surface ribbon";
    ribbon.Meta[0] = 16u | 32u;
    m_Feature.GetSplineRaster().SetTriangles({ribbon});
    ASSERT_TRUE(m_Feature.GetSplineRaster().HasUnderwater());
    EXPECT_EQ(HiddenPathM(), 0.0f);
}

// Under a linear fog with an automatic end, the end follows the blended density of a water material, which no least
// density bounds: no cover. A material dense in one channel ends the fog at 4 m, where it shows 30 percent of the
// seabed, but the least densities end it at 23 m, past the faint path. An authored end keeps the cover.
TEST_F(OceanSeabedCoverTest, NoCoverWhereAWaterMaterialMovesAnAutomaticFogEnd)
{
    OceanParamsGPU params = SeabedCoverParams();
    params.DepthFogFalloffMode = 1.0f;
    params.DepthFogEndDistance = 200.0f;
    m_Feature.SetParams(params);
    OceanWaterMaterialGPU material{};
    material.Fog = Mathematics::Vector4(0.3f, 0.3f, 2.0f, 0.5f);
    m_Feature.SetWaterMaterials({material});
    EXPECT_GT(m_Feature.GetSeabedCover(m_Camera, 0.1f).FaintPathM, 0.0f) << "an authored end";
    params.DepthFogEndDistance = 0.0f;
    m_Feature.SetParams(params);
    EXPECT_EQ(m_Feature.GetSeabedCover(m_Camera, 0.1f).FaintPathM, 0.0f);
}

namespace
{
// A live sea of one Gerstner wave 4 m high and 60 m long, along +X, with dynamic waves that are on and quiescent.
OceanParamsGPU LiveSeaParams()
{
    OceanParamsGPU params = SeabedCoverParams();
    params.GerstnerWaveCount = 1u;
    params.Waves[0].Amplitude = 4.0f;
    params.Waves[0].Wavelength = 60.0f;
    params.Time = 2.0f;
    return params;
}

// The X of the lowest and the highest surface along the wave, sampled each meter.
void FindTroughAndCrest(const OceanRenderFeature& feature, float& troughX, float& crestX)
{
    float lowest = 1.0e30f;
    float highest = -1.0e30f;
    for (int32 x = 0; x < 60; ++x)
    {
        const float height = feature.SampleSurfaceForRendering(Mathematics::WorldPosition{double(x), 0.0, 0.0}).Height;
        if (height < lowest)
        {
            lowest = height;
            troughX = float(x);
        }
        if (height > highest)
        {
            highest = height;
            crestX = float(x);
        }
    }
}
} // namespace

// The eye takes the crest under it and its near plane, not the bound of the whole sea (4 m, which an eye needs 6 m
// over the sea level to clear): over a trough, an eye 5 m over the sea level keeps the cover and an eye 2 m over it
// gets none; over the crest, an eye 5 m over the sea level gets none.
TEST_F(OceanSeabedCoverTest, AnEyeOverALiveSeaKeepsTheCoverAboveTheCrestUnderIt)
{
    m_Feature.SetParams(LiveSeaParams());
    m_Feature.SetDynWavesEnabled(true);
    float troughX = 0.0f;
    float crestX = 0.0f;
    FindTroughAndCrest(m_Feature, troughX, crestX);
    const OceanSeabedCover overTrough = m_Feature.GetSeabedCover(SeabedCoverCamera(5.0f, troughX), 0.1f);
    EXPECT_GT(overTrough.HiddenPathM, 0.0f);
    EXPECT_EQ(overTrough.SurfaceFloorY, -4.0f);
    EXPECT_EQ(m_Feature.GetSeabedCover(SeabedCoverCamera(2.0f, troughX), 0.1f).HiddenPathM, 0.0f);
    EXPECT_EQ(m_Feature.GetSeabedCover(SeabedCoverCamera(5.0f, crestX), 0.1f).HiddenPathM, 0.0f);
}

// An eye with no cover (2 m over the trough of the live sea) keeps the terrain's rule for an eye over a calm sea: the
// seabed its visible depth under the sea level coarsens, so the eye draws no more seabed than with no cover at all.
// The eye 5 m over the trough coarsens the seabed past its cover's faint path.
TEST_F(OceanSeabedCoverTest, AnEyeWithNoCoverCoarsensTheSeabedPastItsVisibleDepth)
{
    m_Feature.SetParams(LiveSeaParams());
    m_Feature.SetDynWavesEnabled(true);
    float troughX = 0.0f;
    float crestX = 0.0f;
    FindTroughAndCrest(m_Feature, troughX, crestX);
    const OceanParamsGPU params = m_Feature.GetParams();
    const float visibleDepthM = OceanSeabedVisibleDepthM(params);
    ASSERT_GT(visibleDepthM, CBTTerrain::kCBTWaterShoreSlackM);

    const OceanSeabedCover none = m_Feature.GetSeabedCover(SeabedCoverCamera(2.0f, troughX), 0.1f);
    ASSERT_EQ(none.FaintPathM, 0.0f);
    const CBTTerrainECS::CBTWaterPlane calm = CBTTerrainECS::ResolveOceanWaterPlane(params.SeaLevel, visibleDepthM, none);
    EXPECT_EQ(calm.SurfaceY, params.SeaLevel);
    EXPECT_EQ(calm.MarginM, 0.0f) << "opaque: every box past the shore depth coarsens";
    EXPECT_EQ(calm.ShoreDepthM, visibleDepthM);
    EXPECT_EQ(calm.OpaqueDepthM, visibleDepthM);
    EXPECT_EQ(calm.SubmergedCoarsen, CBTTerrainECS::kCBTSubmergedCoarsen);

    const OceanSeabedCover cover = m_Feature.GetSeabedCover(SeabedCoverCamera(5.0f, troughX), 0.1f);
    ASSERT_GT(cover.FaintPathM, 0.0f);
    const CBTTerrainECS::CBTWaterPlane covered =
        CBTTerrainECS::ResolveOceanWaterPlane(params.SeaLevel, visibleDepthM, cover);
    EXPECT_EQ(covered.SurfaceY, cover.SurfaceFloorY);
    EXPECT_EQ(covered.MarginM, cover.FaintPathM);
    EXPECT_EQ(covered.ShoreDepthM, CBTTerrain::kCBTWaterShoreSlackM);
    // The seabed past the visible depth under the sea level coarsens on every ray, as with no cover.
    ASSERT_LT(params.SeaLevel - cover.SurfaceFloorY, visibleDepthM - CBTTerrain::kCBTWaterShoreSlackM);
    EXPECT_NEAR(covered.SurfaceY - covered.OpaqueDepthM, params.SeaLevel - visibleDepthM, 1.0e-3f);
    EXPECT_EQ(covered.SubmergedCoarsen, CBTTerrainECS::kCBTSubmergedCoarsen);
    // The faint path counts each ray that a refracted read can take (CBT_WaterCoarsensBox).
    ASSERT_GT(cover.RefractionReach, 0.0f);
    EXPECT_EQ(covered.RefractionReach, cover.RefractionReach);
    // The camera's axis drops 0.34 a meter and its vertical field is 60 degrees: its lowest ray drops 0.34 + 0.94 x
    // tan 30 degrees a meter of eye depth, and no read lands on seabed nearer than its drop over that.
    EXPECT_NEAR(cover.SteepestRayDrop, 0.8831f, 1.0e-3f);
    EXPECT_EQ(covered.SteepestRayDrop, cover.SteepestRayDrop);
}

// Moving dynamic waves rise past what the readback under the eye shows: the eye takes the bound of the whole sea, and
// one 5 m over a trough gets no cover.
TEST_F(OceanSeabedCoverTest, AnEyeOverMovingDynamicWavesTakesTheWholeSeasBound)
{
    m_Feature.SetParams(LiveSeaParams());
    m_Feature.SetDynWavesEnabled(true);
    float troughX = 0.0f;
    float crestX = 0.0f;
    FindTroughAndCrest(m_Feature, troughX, crestX);
    const OceanWaveImpulseGPU impulse{Mathematics::Vector4(0.0f, 0.0f, 2.0f, 1.0f)};
    m_Feature.GetDynWaves().SetFrameInputs(&impulse, 1u, 1.0f, 0.0f, 0.016f);
    ASSERT_FALSE(m_Feature.GetDynWaves().IsQuiescent());
    EXPECT_EQ(m_Feature.GetSeabedCover(SeabedCoverCamera(5.0f, troughX), 0.1f).HiddenPathM, 0.0f);
}
