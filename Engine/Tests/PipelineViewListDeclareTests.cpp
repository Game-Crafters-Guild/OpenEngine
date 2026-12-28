// A node that adds or releases a view while the pipeline declares: every later read of a declaring
// view through ViewDeclare::View names that view and reads storage that is still alive.
#include "Engine/Rendering/Pipeline/PipelineFrameResources.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "HeldPipelineBuilds.h"
#include "SharedHeadlessDevice.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::ViewRegistry;
using GameEngine::Engine::Renderer::Pipeline::IRenderPipelineNode;
using GameEngine::Engine::Renderer::Pipeline::RenderPipelineBlueprint;
using GameEngine::Engine::Renderer::Pipeline::RenderPipelineInstance;
using GameEngine::Engine::Renderer::Pipeline::RenderPipelineNodeRegistry;
using GameEngine::Engine::Renderer::Pipeline::ViewDeclare;
using GameEngine::Engine::Renderer::Pipeline::ViewPipelinesAhead;
using GameEngine::Engine::Renderer::Pipeline::ViewTargetsRG;
using GameEngine::Rendering::CameraId;
using GameEngine::Rendering::IDevice;
using GameEngine::Rendering::TextureDesc;
using GameEngine::Rendering::TextureFormat;
using GameEngine::Rendering::TextureUsage;
using GameEngine::Rendering::ViewDesc;
using GameEngine::Rendering::ViewId;
using GameEngine::Rendering::ViewParticipation;
using GameEngine::Rendering::ViewPurpose;
namespace RenderGraph = GameEngine::Rendering::RenderGraph;

// What one DeclareForView call read through ViewDeclare::View, and where that view lived.
struct SeenView
{
    std::string NodeId;
    ViewId Id = 0;
    CameraId Camera = 0;
    uint64_t WorldId = 0;
    std::uintptr_t Address = 0;
};

std::vector<SeenView>* s_Seen = nullptr;
// What the reader node's RequestPipelinesAhead read through ViewPipelinesAhead::View; null records nothing.
std::vector<SeenView>* s_SeenAhead = nullptr;
// The view the change node releases at its first declare; 0 makes it add a view instead.
ViewId s_ViewToRelease = 0;

void Record(std::vector<SeenView>& seen, const char* nodeId, const ViewDesc& view)
{
    seen.push_back({nodeId, view.id, view.cameraId, view.worldId, reinterpret_cast<std::uintptr_t>(&view)});
}

void RecordSeen(const ViewDeclare& d)
{
    Record(*s_Seen, d.NodeId, d.View);
}

// Changes the view list at its first declare, as the ocean's depth capture and mirror do, then reads its view.
struct ViewListChangeNode final : IRenderPipelineNode
{
    bool Changed = false;

    const char* GetTypeName() const override { return "ViewListChange"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        if (!Changed)
        {
            Changed = true;
            ViewRegistry& views = d.Services.Views();
            if (s_ViewToRelease != 0)
                views.ReleaseView(s_ViewToRelease);
            else
                views.SetViewActiveRenderPipeline(
                    views.AllocateView("ViewList.Added", 0, ViewPurpose::UtilityCapture, ViewParticipation::OnDemand),
                    false);
        }
        RecordSeen(d);
    }
};

// Reads its view, as every later node of the frame does, also when the pipeline asks it for its pipelines ahead.
struct ViewReaderNode final : IRenderPipelineNode
{
    const char* GetTypeName() const override { return "ViewReader"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override { RecordSeen(d); }
    void RequestPipelinesAhead(const ViewPipelinesAhead& ahead) override
    {
        if (s_SeenAhead)
            Record(*s_SeenAhead, "read (ahead)", ahead.View);
    }
};

TextureDesc TargetDesc(TextureFormat format, TextureUsage usage)
{
    TextureDesc desc{};
    desc.width = 64;
    desc.height = 64;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(usage | TextureUsage::ShaderResource);
    return desc;
}

RenderPipelineBlueprint::Pass PerViewPass(const char* id, const char* type)
{
    RenderPipelineBlueprint::Pass pass;
    pass.id = id;
    pass.type = type;
    pass.perView = true;
    pass.passJson = "{}";
    return pass;
}

// A registry with views A and B, a pipeline whose first node changes the view list during A's declare and
// whose second node reads every view, and the frame that declares A and B.
class PipelineViewListTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = ::SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(m_Nodes.Register("ViewListChange", [] { return std::make_unique<ViewListChangeNode>(); }, true));
        ASSERT_TRUE(m_Nodes.Register("ViewReader", [] { return std::make_unique<ViewReaderNode>(); }, true));
        s_Seen = &m_Seen;
        s_ViewToRelease = 0;
    }

    void TearDown() override
    {
        s_Seen = nullptr;
        s_SeenAhead = nullptr;
        s_ViewToRelease = 0;
        if (m_Device)
            m_Device->WaitForIdle();
        if (m_ServicesInitialized)
            m_Services.Shutdown();
    }

    ViewId AddDeclaringView(const char* name, uint64_t worldId)
    {
        ViewRegistry& views = m_Services.Views();
        const CameraId camera = views.AllocateCamera(name);
        const ViewId view = views.AllocateView(name, camera);
        views.SetViewWorldId(view, worldId);
        m_Cameras.push_back(camera);
        return view;
    }

    void ExpectView(const SeenView& seen, ViewId view, CameraId camera, uint64_t worldId)
    {
        EXPECT_EQ(seen.Id, view) << seen.NodeId << " reads another view";
        EXPECT_EQ(seen.Camera, camera) << seen.NodeId << " reads another camera";
        EXPECT_EQ(seen.WorldId, worldId) << seen.NodeId << " reads another world";
    }

    void Declare(ViewId first, ViewId second)
    {
        RenderPipelineBlueprint blueprint;
        blueprint.pipelineName = "ViewListTest";
        blueprint.passes.push_back(PerViewPass("change", "ViewListChange"));
        blueprint.passes.push_back(PerViewPass("read", "ViewReader"));
        blueprint.outputs.push_back({"FinalColor", "View.Resolve"});
        RenderPipelineInstance instance(m_Services, m_Nodes);
        instance.SetBlueprint(blueprint);

        RenderGraph::RGResourcePool persistent(m_Device);
        RenderGraph::RGTransientPool transient(m_Device);
        RenderGraph::RGUploadRing ring(m_Device, 2, 262144);
        RenderGraph::RGFrame frame(m_Device, &persistent, &transient, &ring);
        frame.BeginFrame(0);
        const RenderGraph::RGTexture color = frame.ImportPersistentTexture(
            "ViewList.Color", TargetDesc(TextureFormat::RGBA8_UNORM, TextureUsage::RenderTarget));
        const RenderGraph::RGTexture depth = frame.ImportPersistentTexture(
            "ViewList.Depth", TargetDesc(TextureFormat::D32_FLOAT, TextureUsage::DepthStencil));
        const std::vector<ViewTargetsRG> targets = {{first, color, depth, {}}, {second, color, depth, {}}};
        // As the frame orchestrator does: the views go in as a span over the registry's own list.
        instance.Declare(frame, targets, m_Services.Views().GetViews());
    }

    IDevice* m_Device = nullptr;
    RenderServices m_Services;
    bool m_ServicesInitialized = false;
    RenderPipelineNodeRegistry m_Nodes;
    std::vector<SeenView> m_Seen;
    std::vector<CameraId> m_Cameras;
};

// The ocean adds its depth capture view and its mirror views inside the declare. An add into a full list
// moves the list and frees the old storage, which can still hold the old bytes, so the test also checks
// that no read refers into that storage. The pipeline also asks the nodes for the pipelines of the new
// passes after the node loop, which reads the views too.
TEST_F(PipelineViewListTest, AViewAddedDuringTheDeclareLeavesEveryDeclaringViewReadable)
{
    m_ServicesInitialized = m_Services.Initialize(m_Device);
    ASSERT_TRUE(m_ServicesInitialized);
    GameEngine::Testing::HeldPipelineBuilds builds(*m_Device);
    if (!m_Device->BuildsPipelineRequestsOffCallingThread())
        GTEST_SKIP() << "the device builds no pipeline request off the calling thread, so no node is asked ahead";
    std::vector<SeenView> seenAhead;
    s_SeenAhead = &seenAhead;

    const ViewId first = AddDeclaringView("ViewList.A", 11u);
    const ViewId second = AddDeclaringView("ViewList.B", 22u);
    ViewRegistry& views = m_Services.Views();
    while (views.GetViews().size() != views.GetViews().capacity())
        views.SetViewActiveRenderPipeline(
            views.AllocateView("ViewList.Filler", 0, ViewPurpose::UtilityCapture, ViewParticipation::OnDemand), false);
    const std::uintptr_t storageBegin = reinterpret_cast<std::uintptr_t>(views.GetViews().data());
    const std::uintptr_t storageEnd = storageBegin + views.GetViews().capacity() * sizeof(ViewDesc);

    Declare(first, second);

    ASSERT_NE(reinterpret_cast<std::uintptr_t>(views.GetViews().data()), storageBegin)
        << "the add did not move the view list, so the test proves nothing";
    ASSERT_EQ(m_Seen.size(), 4u) << "two nodes declare for two views";
    for (size_t index = 0; index < m_Seen.size(); ++index)
    {
        const SeenView& seen = m_Seen[index];
        const bool firstView = index % 2u == 0u;
        ExpectView(seen, firstView ? first : second, m_Cameras[firstView ? 0 : 1], firstView ? 11u : 22u);
        EXPECT_FALSE(seen.Address >= storageBegin && seen.Address < storageEnd)
            << seen.NodeId << " reads view " << seen.Id << " from the storage that the add freed";
    }
    ASSERT_EQ(seenAhead.size(), 2u) << "the first frame asks the reader node ahead for both views";
    for (size_t index = 0; index < seenAhead.size(); ++index)
    {
        const SeenView& seen = seenAhead[index];
        ExpectView(seen, index == 0u ? first : second, m_Cameras[index], index == 0u ? 11u : 22u);
        EXPECT_FALSE(seen.Address >= storageBegin && seen.Address < storageEnd)
            << seen.NodeId << " reads view " << seen.Id << " from the storage that the add freed";
    }
    builds.RunAll();
}

// The view registry allows a release inside a declare. The release moves every later view down one place,
// so a reference taken before it names the next view.
TEST_F(PipelineViewListTest, AViewReleasedDuringTheDeclareLeavesEveryDeclaringViewItself)
{
    ViewRegistry& views = m_Services.Views();
    s_ViewToRelease = views.AllocateView("ViewList.Released", 0, ViewPurpose::UtilityCapture, ViewParticipation::OnDemand);
    views.SetViewActiveRenderPipeline(s_ViewToRelease, false);
    const ViewId first = AddDeclaringView("ViewList.A", 11u);
    const ViewId second = AddDeclaringView("ViewList.B", 22u);

    Declare(first, second);

    ASSERT_EQ(views.FindViewDesc(s_ViewToRelease), nullptr) << "the change node released the view";
    ASSERT_EQ(m_Seen.size(), 4u) << "two nodes declare for two views";
    for (size_t index = 0; index < m_Seen.size(); ++index)
    {
        const bool firstView = index % 2u == 0u;
        ExpectView(m_Seen[index], firstView ? first : second, m_Cameras[firstView ? 0 : 1], firstView ? 11u : 22u);
    }
}

// Releases an earlier view and allocates enough views to grow ViewRegistry's storage, then reads d.View.
struct DirectViewListGrowNode final : IRenderPipelineNode
{
    ViewId ReleaseTarget = 0;
    size_t ViewsToAllocate = 0;

    const char* GetTypeName() const override { return "DirectViewListGrow"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        ViewRegistry& views = d.Services.Views();
        if (ReleaseTarget != 0)
            views.ReleaseView(ReleaseTarget);
        for (size_t count = 0; count < ViewsToAllocate; ++count)
            views.SetViewActiveRenderPipeline(
                views.AllocateView("ViewList.DirectAdded", 0, ViewPurpose::UtilityCapture, ViewParticipation::OnDemand),
                false);
        RecordSeen(d);
    }
};

// A caller outside RenderPipelineInstance::Declare can construct ViewDeclare from a live ViewRegistry entry.
// Releasing an earlier view and growing the registry's view list inside DeclareForView leaves d.View intact.
TEST_F(PipelineViewListTest, DirectViewDeclareKeepsItsViewWhenTheRegistryGrowsOrReleases)
{
    constexpr uint64_t kFirstWorldId = 11u;
    constexpr uint64_t kSecondWorldId = 22u;
    constexpr size_t kExtraViewsToAdd = 16u;
    constexpr size_t kUploadRingBytes = 262144u;

    ViewRegistry& views = m_Services.Views();
    const ViewId released =
        views.AllocateView("ViewList.DirectReleased", 0, ViewPurpose::UtilityCapture, ViewParticipation::OnDemand);
    views.SetViewActiveRenderPipeline(released, false);
    const ViewId first = AddDeclaringView("ViewList.DirectA", kFirstWorldId);
    const ViewId second = AddDeclaringView("ViewList.DirectB", kSecondWorldId);
    ASSERT_NE(second, 0u);
    while (views.GetViews().size() != views.GetViews().capacity())
        views.SetViewActiveRenderPipeline(
            views.AllocateView("ViewList.DirectFiller", 0, ViewPurpose::UtilityCapture, ViewParticipation::OnDemand),
            false);

    const std::uintptr_t storageBegin = reinterpret_cast<std::uintptr_t>(views.GetViews().data());
    const std::uintptr_t storageEnd = storageBegin + views.GetViews().capacity() * sizeof(ViewDesc);
    const ViewDesc* liveFirst = views.FindViewDesc(first);
    ASSERT_NE(liveFirst, nullptr);

    RenderGraph::RGResourcePool persistent(m_Device);
    RenderGraph::RGTransientPool transient(m_Device);
    RenderGraph::RGUploadRing ring(m_Device, 2, kUploadRingBytes);
    RenderGraph::RGFrame frame(m_Device, &persistent, &transient, &ring);
    frame.BeginFrame(0);

    ViewDeclare declare(frame, *liveFirst, m_Services, "DirectGrow");
    DirectViewListGrowNode node;
    node.ReleaseTarget = released;
    node.ViewsToAllocate = kExtraViewsToAdd;
    node.DeclareForView(declare);

    ASSERT_EQ(views.FindViewDesc(released), nullptr) << "the node released the earlier view";
    ASSERT_NE(reinterpret_cast<std::uintptr_t>(views.GetViews().data()), storageBegin)
        << "allocating views did not move the view list, so the test proves nothing";
    ASSERT_EQ(m_Seen.size(), 1u);
    ExpectView(m_Seen[0], first, m_Cameras[0], kFirstWorldId);
    EXPECT_FALSE(m_Seen[0].Address >= storageBegin && m_Seen[0].Address < storageEnd)
        << "DirectGrow reads view " << m_Seen[0].Id << " from the storage that growing the list freed";
}

} // namespace
