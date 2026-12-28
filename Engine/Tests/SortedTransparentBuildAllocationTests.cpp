// The sorted transparent per-view build on a real device: once the view's retained staging has
// grown, a frame's build takes nothing from the heap (its working sets live in a ScratchScope);
// the Scene View's build leaves out a pane its eye hides; and the build stages its records in
// the order of their instances, whatever their order in the view.

#include "ExtractionHarness.h"
#include "RenderServicesTestAccess.h"

#include "Components/SceneViewHidden.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/GPUScene.h"

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Testing::ExtractionFastPath
{
namespace
{

constexpr int kWarmupFrames = 8;
constexpr int kMeasuredFrames = 32;

// Two order-dependent Blend materials, so the build discovers two runs.
Material* RegisterBlendMaterial(ExtractionHarness& h, const GUID& guid, const char* name,
                                uint32_t gpuSceneMaterialIndex)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    doc.alphaMode = MaterialAlphaMode::Blend;
    Material* material = h.rs.Materials().Registry().Register(guid, doc);
    if (!material)
        return nullptr;
    Material::TestFactory::SetGraphicsPipelineId(*material, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(*material, gpuSceneMaterialIndex);
    return material;
}

using SortedTransparentBuildAllocationTest = ExtractionFrameLoopTest;

TEST_F(SortedTransparentBuildAllocationTest, SortedTransparencyAllocatesNothingPerViewAfterWarmup)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device.get(), /*fastPath=*/true));
    if (!m_Device->GetCapabilities().supportsBufferDeviceAddress)
        GTEST_SKIP() << "the sorted transparent path needs buffer device addresses";

    const GUID glassA = FixedGuid(0x41);
    const GUID glassB = FixedGuid(0x42);
    ASSERT_NE(RegisterBlendMaterial(h, glassA, "GlassA", 1u), nullptr);
    ASSERT_NE(RegisterBlendMaterial(h, glassB, "GlassB", 2u), nullptr);
    for (int i = 0; i < 6; ++i)
    {
        h.materialGuid = (i % 2 == 0) ? glassA : glassB;
        h.SpawnRenderable(-0.5f + 0.2f * static_cast<float>(i), 0.0f, 0.5f);
    }

    Rendering::GPUScene* scene = h.rs.GetGPUScene();
    ASSERT_NE(scene, nullptr);
    uint64_t measuredAllocations = 0;
    uint32_t previousFrameIndex = ~0u;
    for (int frame = 0; frame < kWarmupFrames + kMeasuredFrames; ++frame)
    {
        ASSERT_TRUE(m_Device->BeginFrame());
        scene->AdvanceFrameSlot();
        h.rs.BeginWorldDrawFrame();
        h.StepFrame();
        h.rs.BuildWorldBatchKeys(); // merges the frame's submissions per view
        scene->FlushGPUBuffers();
        // The build runs once per device frame index; an unchanged index would measure its
        // early return instead of a build.
        ASSERT_NE(m_Device->GetFrameIndex(), previousFrameIndex) << "frame " << frame;
        previousFrameIndex = m_Device->GetFrameIndex();

        uint64_t allocations = 0;
        {
            Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
            h.rs.BuildSortedTransparentForView(h.viewId);
            allocations = count.Count();
        }
        ASSERT_TRUE(h.rs.IsSortedTransparentActive(h.viewId)) << "frame " << frame << " staged nothing";
        if (frame >= kWarmupFrames)
            measuredAllocations += allocations;

        scene->EndFrame();
        m_Device->Present();
    }
    m_Device->WaitForIdle();
    EXPECT_EQ(measuredAllocations, 0u) << "over " << kMeasuredFrames << " builds";
}

// A glass pane the Scene View eye hides stages no sorted record in the Scene View, and the Game View
// over the same camera still sorts and draws it.
TEST_F(SortedTransparentBuildAllocationTest, TheSceneViewLeavesOutAPaneItsEyeHides)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device.get(), /*fastPath=*/true));
    if (!m_Device->GetCapabilities().supportsBufferDeviceAddress)
        GTEST_SKIP() << "the sorted transparent path needs buffer device addresses";

    const GUID glass = FixedGuid(0x43);
    ASSERT_NE(RegisterBlendMaterial(h, glass, "Glass", 1u), nullptr);
    h.materialGuid = glass;
    ECS::Entity pane = h.SpawnRenderable(0.0f, 0.0f, 0.5f);
    h.world->AddComponentImmediate<Components::SceneViewHidden>(pane.GetHandle(), {});
    const ViewId sceneView =
        h.rs.Views().AllocateView("EyeSceneView", h.cameraId, Rendering::ViewPurpose::EditorScene);
    h.rs.Views().SetViewWorldId(sceneView, h.worldId);
    h.rs.Views().SetViewRenderLayerMask(sceneView, Rendering::RenderLayerMask::Default());

    Rendering::GPUScene* scene = h.rs.GetGPUScene();
    ASSERT_NE(scene, nullptr);
    ASSERT_TRUE(m_Device->BeginFrame());
    scene->AdvanceFrameSlot();
    h.rs.BeginWorldDrawFrame();
    h.StepFrame();
    h.rs.BuildWorldBatchKeys();
    scene->FlushGPUBuffers();
    h.rs.BuildSortedTransparentForView(h.viewId);
    h.rs.BuildSortedTransparentForView(sceneView);
    EXPECT_TRUE(h.rs.IsSortedTransparentActive(h.viewId)) << "the Game View sorts the pane";
    EXPECT_FALSE(h.rs.IsSortedTransparentActive(sceneView)) << "the Scene View stages nothing for it";
    scene->EndFrame();
    m_Device->Present();
    m_Device->WaitForIdle();
}

// One device frame that builds the batch keys and the sorted transparent records of the view, and
// returns the instances of the staged records. With no `records`, the extraction submits the frame.
std::vector<uint32_t> StageSortedTransparents(ExtractionHarness& h, Rendering::IDevice& device,
                                              std::span<const WorldSubmissionRecord> records)
{
    Rendering::GPUScene* scene = h.rs.GetGPUScene();
    if (!device.BeginFrame())
        return {};
    scene->AdvanceFrameSlot();
    h.rs.BeginWorldDrawFrame();
    if (records.empty())
        h.StepFrame();
    else
        h.rs.SubmitWorldSubmissions(records);
    h.rs.BuildWorldBatchKeys();
    scene->FlushGPUBuffers();
    h.rs.BuildSortedTransparentForView(h.viewId);
    std::vector<uint32_t> staged = RenderServicesTestAccess::SortedTransparentInstancesOf(h.rs, h.viewId);
    scene->EndFrame();
    device.Present();
    return staged;
}

// The order of the records in a view is not defined between record sets, so the build stages its
// records in the order of their instances: panes at one view depth draw in the same order when
// their records change places in the view.
TEST_F(SortedTransparentBuildAllocationTest, RecordsStageInInstanceOrderWhateverTheirOrderInTheView)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device.get(), /*fastPath=*/true));
    if (!m_Device->GetCapabilities().supportsBufferDeviceAddress)
        GTEST_SKIP() << "the sorted transparent path needs buffer device addresses";

    const GUID glass = FixedGuid(0x44);
    ASSERT_NE(RegisterBlendMaterial(h, glass, "Glass", 1u), nullptr);
    h.materialGuid = glass;
    for (int i = 0; i < 3; ++i)
        h.SpawnRenderable(-0.4f + 0.4f * static_cast<float>(i), 0.0f, 0.5f);

    const std::vector<uint32_t> extracted = StageSortedTransparents(h, *m_Device, {});
    ASSERT_EQ(extracted.size(), 3u) << "the extraction stages the three panes";
    std::vector<WorldSubmissionRecord> reversed;
    for (const WorldSubmissionRecord& record : h.rs.GetWorldDrawBuilder().GetSubmissions(h.viewId))
    {
        if (record.material)
            reversed.push_back(record);
    }
    std::reverse(reversed.begin(), reversed.end());
    ASSERT_EQ(reversed.size(), 3u);

    const std::vector<uint32_t> fromReversed = StageSortedTransparents(h, *m_Device, reversed);
    m_Device->WaitForIdle();
    EXPECT_EQ(fromReversed, extracted);
    EXPECT_TRUE(std::is_sorted(extracted.begin(), extracted.end()));
}

} // namespace
} // namespace GameEngine::Testing::ExtractionFastPath
