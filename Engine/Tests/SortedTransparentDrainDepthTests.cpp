// The sorted transparent drain on a real device: its pass attaches the view depth read-only unless a run's material
// writes depth, so a later copy of the unchanged view depth can reuse a copy taken before the pass.

#include "ExtractionHarness.h"

#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <cstdint>
#include <optional>
#include <string_view>

namespace GameEngine::Testing::ExtractionFastPath
{
namespace
{

namespace RenderGraph = Rendering::RenderGraph;

Material* RegisterBlendMaterial(ExtractionHarness& h, const GUID& guid, const char* name,
                                uint32_t gpuSceneMaterialIndex, std::optional<bool> zWrite)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    doc.alphaMode = MaterialAlphaMode::Blend;
    doc.zWrite = zWrite;
    Material* material = h.rs.Materials().Registry().Register(guid, doc);
    if (!material)
        return nullptr;
    Material::TestFactory::SetGraphicsPipelineId(*material, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(*material, gpuSceneMaterialIndex);
    return material;
}

TextureDesc TargetDesc(TextureFormat format, TextureUsage usage)
{
    TextureDesc d{};
    d.width = 64;
    d.height = 64;
    d.depth = 1;
    d.mipLevels = 1;
    d.arrayLayers = 1;
    d.sampleCount = 1;
    d.format = static_cast<uint32_t>(format);
    d.usage = static_cast<uint32_t>(usage);
    return d;
}

// What the passes of one declared drain did with the view depth.
struct DrainDepthDecl
{
    uint32_t DrainPassesAttachingDepth = 0; // positive control: the drain declared its pass
    bool ReadOnly = false;
    bool WritesDepth = false;
    bool GpuSorted = false;
    uint64_t WarmAllocations = 0;
};

// Builds the view's sorted set for one device frame and declares its drain into a frame that never executes.
DrainDepthDecl DeclareDrain(Rendering::IDevice& device, ExtractionHarness& h)
{
    DrainDepthDecl out{};
    Rendering::GPUScene* scene = h.rs.GetGPUScene();
    if (!scene || !device.BeginFrame())
        return out;
    scene->AdvanceFrameSlot();
    h.rs.BeginWorldDrawFrame();
    h.StepFrame();
    h.rs.BuildWorldBatchKeys();
    scene->FlushGPUBuffers();
    h.rs.BuildSortedTransparentForView(h.viewId);

    RenderGraph::RGResourcePool persistent(&device);
    RenderGraph::RGTransientPool transient(&device);
    RenderGraph::RGUploadRing ring(&device, 2, 65536);
    {
        RenderGraph::RGFrame frame(&device, &persistent, &transient, &ring);
        // The first declaration warms the view's buffers, pipeline and frame storage.
        for (uint64_t i = 0; i < 2; ++i)
        {
            frame.BeginFrame(i);
            RenderServices::WorldPassTargetsRG targets{};
            targets.Color = frame.ImportPersistentTexture(
                "Drain.Color", TargetDesc(TextureFormat::R16G16B16A16_FLOAT,
                                          TextureUsage::RenderTarget | TextureUsage::ShaderResource));
            targets.Depth = frame.ImportPersistentTexture(
                "Drain.Depth",
                TargetDesc(TextureFormat::D32_FLOAT, TextureUsage::DepthStencil | TextureUsage::ShaderResource));
            {
                const Memory::AllocationCountScope declare(Memory::CountWindow::ThisThread);
                h.rs.AddSortedTransparentDrainForView(frame, h.viewId, targets, MaterialKeyword::None);
                out.WarmAllocations = declare.Count();
            }
            if (i == 0)
            {
                frame.DiscardRecordedPasses();
                continue;
            }

            for (RenderGraph::RGPassId pass = 0; pass < frame.Graph().PassCount(); ++pass)
                if (std::string_view(frame.Graph().PassName(pass)).starts_with("SortedTransparentDrain["))
                    out.GpuSorted = true;

            for (const auto& att : frame.Attachments())
            {
                if (!att.IsDepth || att.Tex != targets.Depth.Id ||
                    !std::string_view(frame.Graph().PassName(att.Pass)).starts_with("SortedTransparent["))
                    continue;
                ++out.DrainPassesAttachingDepth;
                out.ReadOnly = att.ReadOnly;
                for (const RenderGraph::RGAccessRecord& a : frame.Graph().Accesses())
                    out.WritesDepth = out.WritesDepth || (a.Pass == att.Pass && a.Resource == targets.Depth.Id &&
                                                          RenderGraph::IsWrite(a.Access));
            }
            frame.DiscardRecordedPasses();
        }
    }
    scene->EndFrame();
    device.Present();
    device.WaitForIdle();
    return out;
}

using SortedTransparentDrainDepthTest = ExtractionFrameLoopTest;

TEST_F(SortedTransparentDrainDepthTest, ADrainOfBlendPanesOnlyReadsTheViewDepth)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device.get(), /*fastPath=*/true));
    if (!m_Device->GetCapabilities().supportsBufferDeviceAddress)
        GTEST_SKIP() << "the sorted transparent path needs buffer device addresses";

    const GUID glass = FixedGuid(0x51);
    ASSERT_NE(RegisterBlendMaterial(h, glass, "Glass", 1u, std::nullopt), nullptr);
    h.materialGuid = glass;
    h.SpawnRenderable(-0.2f, 0.0f, 0.5f);
    h.SpawnRenderable(0.2f, 0.0f, 0.5f);

    const DrainDepthDecl decl = DeclareDrain(*m_Device, h);
    ASSERT_EQ(decl.DrainPassesAttachingDepth, 1u) << "the drain declared no pass";
    EXPECT_TRUE(decl.ReadOnly);
    if (decl.GpuSorted && Memory::Testing::kEngineAllocationsCounted)
        EXPECT_EQ(decl.WarmAllocations, 0u);
    EXPECT_FALSE(decl.WritesDepth) << "a later copy of the view depth cannot reuse a copy taken before the drain";
}

TEST_F(SortedTransparentDrainDepthTest, ADrainWithAMaterialThatSetsZWriteWritesTheViewDepth)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device.get(), /*fastPath=*/true));
    if (!m_Device->GetCapabilities().supportsBufferDeviceAddress)
        GTEST_SKIP() << "the sorted transparent path needs buffer device addresses";

    const GUID glass = FixedGuid(0x52);
    const GUID foliage = FixedGuid(0x53);
    ASSERT_NE(RegisterBlendMaterial(h, glass, "Glass", 1u, std::nullopt), nullptr);
    ASSERT_NE(RegisterBlendMaterial(h, foliage, "DepthWritingFoliage", 2u, true), nullptr);
    h.materialGuid = glass;
    h.SpawnRenderable(-0.2f, 0.0f, 0.5f);
    h.materialGuid = foliage;
    h.SpawnRenderable(0.2f, 0.0f, 0.5f);

    const DrainDepthDecl decl = DeclareDrain(*m_Device, h);
    ASSERT_EQ(decl.DrainPassesAttachingDepth, 1u) << "the drain declared no pass";
    EXPECT_FALSE(decl.ReadOnly);
    EXPECT_TRUE(decl.WritesDepth) << "the zWrite material's depth would be lost";
}

} // namespace
} // namespace GameEngine::Testing::ExtractionFastPath
