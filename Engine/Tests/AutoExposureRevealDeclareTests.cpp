// Auto exposure at the first shown frame that skips no draw: it takes that frame's own target. A frame
// is one grey; it skips draws when it asks for a pipeline that a held build keeps pending.
// Part of RenderPipelineDeclareTests.
#include "Engine/Rendering/ExposureReadbackFeature.h"
#include "Engine/Rendering/Pipeline/Nodes/AutoExposureNode.h"
#include "Engine/Rendering/Pipeline/Nodes/DepthResolveNode.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Engine/Rendering/RenderServices.h"
#include "HeldPipelineBuilds.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "SharedHeadlessDevice.h"
#include "TestCameraEye.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Engine::Renderer::Pipeline;

namespace
{
constexpr uint32_t kSize = 16;
constexpr uint64 kWorld = 77u;
constexpr float kFrameSeconds = 1.0f / 60.0f;
// How far, in stops, an exposure may sit from the settled one and still count as settled. A fade from
// another frame's exposure is stops away at its first frame.
constexpr float kSettledStops = 0.05f;
// Linear greys: the scene's ground, the darker ground of the next scene, and a brighter frame.
constexpr float kLitGrey = 0.18f;
constexpr float kDimGrey = 0.01f;
constexpr float kBrightGrey = 0.72f;
// A frame that skipped its draws shows nothing: black, which meters the floor of the window.
constexpr float kNothingDrawn = 0.0f;
// A specialization constant that the resolve shader does not declare: it gives the building pipeline
// an id of its own.
constexpr uint32_t kUnusedConstantId = 4093u;

TextureDesc TargetDesc(TextureFormat format, uint32_t usage)
{
    TextureDesc d{};
    d.width = kSize;
    d.height = kSize;
    d.depth = 1;
    d.mipLevels = 1;
    d.arrayLayers = 1;
    d.sampleCount = 1;
    d.format = static_cast<uint32_t>(format);
    d.usage = usage;
    return d;
}

// What the next frame draws: one grey over the metered colour, and the pipeline its skipped draws ask
// for (invalid: the frame skips nothing).
struct FrameContent
{
    float Grey = kLitGrey;
    ComputePipelineId Skipped{};
};

// Clears the metered colour to the frame's grey and the view depth to the far plane. A frame that skips
// draws asks the device for a building pipeline while it records, as a skipped draw does.
class ExposureFillNode final : public IRenderPipelineNode
{
  public:
    explicit ExposureFillNode(const FrameContent& content) : m_Content(content) {}
    const char* GetTypeName() const override { return "ExposureFill"; }
    bool Initialize(std::string, std::string, std::string*) override { return true; }
    void DeclareForView(ViewDeclare& d) override
    {
        const RenderGraph::RGTexture color = d.ResolveTexture("SceneColor");
        const RenderGraph::RGTexture depth = d.ViewDepth;
        if (!color.IsValid() || !depth.IsValid())
            return;
        IDevice* device = d.Services.GetDevice();
        const float grey = m_Content.Grey;
        const ComputePipelineId skipped = m_Content.Skipped;
        d.Frame.AddPass(
            "ExposureFill", PassPhase::kDefault,
            [&](RenderGraph::RGPassBuilder& p)
            {
                RenderGraph::RGAttachmentOps colorOps{};
                colorOps.Load = RenderGraph::RGLoadOp::Clear;
                colorOps.Clear.Color = ColorLinear(grey, grey, grey, 1.0f);
                p.AttachColor(0, color, colorOps);
                RenderGraph::RGAttachmentOps depthOps{};
                depthOps.Load = RenderGraph::RGLoadOp::Clear;
                p.AttachDepth(depth, depthOps);
            },
            [device, skipped](RenderGraph::RGContext&)
            {
                if (skipped.IsValid())
                    EXPECT_EQ(device->RequestComputePipeline(skipped), PipelineBuildState::Pending);
            });
    }

  private:
    const FrameContent& m_Content;
};

struct RevealFixture
{
    IDevice* Device = nullptr;
    std::unique_ptr<RenderServices> Rs;
    RenderPipelineNodeRegistry Registry;
    std::unique_ptr<RenderPipelineInstance> Instance;
    std::unique_ptr<RenderGraph::RGResourcePool> Persistent;
    std::unique_ptr<RenderGraph::RGTransientPool> Transient;
    std::unique_ptr<RenderGraph::RGUploadRing> Ring;
    std::unique_ptr<RenderGraph::RGFrame> Frame;
    ExposureReadbackFeature* Readback = nullptr;
    Rendering::ViewId View{};
    FrameContent Content;
    ComputePipelineId Building{};
    uint64_t FrameIndex = 0;

    bool Up()
    {
        Device = SharedHeadlessDevice();
        if (!Device)
            return false;
        Rs = std::make_unique<RenderServices>();
        EXPECT_TRUE(Rs->Initialize(Device));
        PostProcessSettings pp{};
        pp.AutoExposureActive = true;
        const Rendering::ViewId warmView = AllocateView("ExposureRevealWarmView", pp);
        View = AllocateView("ExposureRevealView", pp);
        Rs->Views().SetViewWorldId(View, kWorld);
        Rs->Views().SetViewWorldPauseFollowsActiveCamera(View);
        Readback = &Rs->EnsureFeature<ExposureReadbackFeature>(Rs->Views());
        Readback->SetReadbackEnabled(View, true);

        EXPECT_TRUE(Registry.Register(
            "ExposureFill", [this] { return std::make_unique<ExposureFillNode>(Content); }, true));
        EXPECT_TRUE(Registry.Register(
            "DepthResolve", [] { return std::make_unique<Nodes::DepthResolveNode>(); }, true));
        EXPECT_TRUE(Registry.Register(
            "AutoExposure", [] { return std::make_unique<Nodes::AutoExposureNode>(); }, true));
        Instance = std::make_unique<RenderPipelineInstance>(*Rs, Registry);
        Instance->SetBlueprint(Blueprint());
        Persistent = std::make_unique<RenderGraph::RGResourcePool>(Device);
        Transient = std::make_unique<RenderGraph::RGTransientPool>(Device);
        Ring = std::make_unique<RenderGraph::RGUploadRing>(Device, 2, 262144);
        Frame = std::make_unique<RenderGraph::RGFrame>(Device, Persistent.get(), Transient.get(), Ring.get());
        Building = BuildingPipeline();
        // One frame of another view builds the pipelines of the nodes, so that no build of theirs is held
        // when a test holds the builds.
        DeclareAndExecute(warmView, kFrameSeconds);
        return Building.IsValid();
    }

    Rendering::ViewId AllocateView(const char* name, const PostProcessSettings& pp)
    {
        const CameraId cam = Rs->Views().AllocateCamera(name);
        Rs->Views().SetCameraData(cam, ::GameEngine::Tests::TestCameraWithEye(CameraData{}), CameraRanges{});
        const Rendering::ViewId view = Rs->Views().AllocateView(name, cam);
        Rs->Views().SetViewRenderLayerMask(view, GameEngine::Rendering::RenderLayerMask::Default());
        Rs->Views().SetViewTargets(view, 0, 0, 0, Rendering::ViewClearConfig{});
        Rs->Views().SetViewPostProcessOverride(view, pp);
        return view;
    }

    static RenderPipelineBlueprint::Pass Step(const char* id, const char* type, const char* json)
    {
        RenderPipelineBlueprint::Pass p;
        p.id = id;
        p.type = type;
        p.enabled = true;
        p.perView = true;
        p.passJson = json;
        return p;
    }

    static RenderPipelineBlueprint Blueprint()
    {
        RenderPipelineBlueprint bp;
        bp.pipelineName = "ExposureReveal";
        bp.resources.push_back(
            {"SceneColor",
             R"({"kind":"texture","scope":"perView","format":"r16g16b16a16_float","extent":{"scale":[1,1]},"usage":["renderTarget","shaderResource"]})"});
        bp.passes.push_back(Step("Fill", "ExposureFill", R"({"id":"Fill","type":"ExposureFill"})"));
        bp.passes.push_back(Step("DepthResolve", "DepthResolve", R"({"id":"DepthResolve","type":"DepthResolve"})"));
        bp.passes.push_back(
            Step("AutoExposure", "AutoExposure", R"({"id":"AutoExposure","type":"AutoExposure","input":"SceneColor"})"));
        bp.outputs.push_back({"FinalColor", "View.Resolve"});
        return bp;
    }

    // A compute pipeline that no node interns: the resolve's shader with a constant that it does not
    // declare. A held build keeps it pending.
    ComputePipelineId BuildingPipeline()
    {
        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg("Shaders/auto_exposure_resolve.shaderpkg", Device->PreferredShaderSource(), pkg, &err))
        {
            ADD_FAILURE() << err;
            return {};
        }
        ComputePipelineDesc cd{};
        cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(pkg.stageBytes.at("cs"));
        cd.DebugName = "ExposureReveal.Building";
        EXPECT_TRUE(MaterialHelper::ApplyShaderMetaToComputeDesc(*Device, pkg.meta, cd, MaterialBuilder::MergeMode::Auto,
                                                                 {true, 128}, {}, &err))
            << err;
        SpecializationConstants unused;
        unused.AddConstant(kUnusedConstantId, 1u);
        cd.Specialization = std::move(unused);
        return Device->InternComputePipeline(std::move(cd));
    }

    void SetHidden(bool hidden)
    {
        Rs->Views().HoldActiveCameraViewsWorld(kWorld, hidden ? WorldDrawingHold::Hidden : WorldDrawingHold::None);
    }

    // Declares and executes one frame of `view` with the current content.
    void DeclareAndExecute(Rendering::ViewId view, float dt)
    {
        Frame->BeginFrame(FrameIndex++);
        const RenderGraph::RGTexture color = Frame->ImportPersistentTexture(
            "ER.Color", TargetDesc(TextureFormat::R16G16B16A16_FLOAT,
                                   static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource)));
        const RenderGraph::RGTexture depth = Frame->ImportPersistentTexture(
            "ER.Depth", TargetDesc(TextureFormat::D32_FLOAT,
                                   static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource)));
        Rs->BeginWorldDrawFrame();
        const std::vector<ViewTargetsRG> targets = {ViewTargetsRG{view, color, depth, color}};
        const std::vector<Rendering::ViewDesc> views(Rs->Views().GetViews().begin(), Rs->Views().GetViews().end());
        Instance->Declare(*Frame, targets, views, dt);
        Frame->MarkOutput(color);
        Frame->Execute();
        Device->WaitForIdle();
        Readback->OnFrameSubmittedRG(*Frame, Frame->SubmissionToken());
    }

    // One frame of the test view filled with `grey`. Returns the adapted scale that its resolve wrote, or
    // nothing when the readback holds another frame's.
    std::optional<float> RunFrame(float grey, bool skipsDraws, float dt = kFrameSeconds)
    {
        Content.Grey = grey;
        Content.Skipped = skipsDraws ? Building : ComputePipelineId{};
        const uint64_t index = FrameIndex;
        DeclareAndExecute(View, dt);
        float scale = 0.0f;
        uint64_t sampleFrame = ~0ull;
        if (!Readback->TryResolveAdaptedExposure(View, scale, &sampleFrame) || sampleFrame != index)
            return std::nullopt;
        return scale;
    }

    // The scale that `grey` settles at: complete frames of the longest step that the node smooths by.
    float Settle(float grey)
    {
        constexpr int kSettleFrames = 200;
        constexpr float kLongestStepSeconds = 0.1f;
        std::optional<float> scale;
        for (int i = 0; i < kSettleFrames; ++i)
            scale = RunFrame(grey, false, kLongestStepSeconds);
        EXPECT_TRUE(scale.has_value());
        return scale.value_or(0.0f);
    }

    void Down()
    {
        Device->WaitForIdle();
        Frame.reset();
        Instance.reset();
        Ring.reset();
        Transient.reset();
        Persistent.reset();
        Rs->Shutdown();
    }
};

float StopsBetween(float a, float b)
{
    return std::abs(std::log2(a / b));
}
} // namespace

// A scene load: the view shows a lit ground, then it is hidden while the next scene loads (its draws
// skipped, then complete on a darker ground), then it is revealed. The first revealed frame is exposed
// at the darker ground's own target. It does not fade from the frames before it.
TEST(RenderPipelineDeclareTests, TheFirstRevealedFrameIsExposedAtItsOwnTarget)
{
    RevealFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(f.RunFrame(kLitGrey, false).has_value());

    f.SetHidden(true);
    {
        GameEngine::Testing::HeldPipelineBuilds held(*f.Device);
        for (int i = 0; i < 4; ++i)
            ASSERT_TRUE(f.RunFrame(kNothingDrawn, true).has_value());
    }
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(f.RunFrame(kDimGrey, false).has_value());

    f.SetHidden(false);
    const std::optional<float> revealed = f.RunFrame(kDimGrey, false);
    ASSERT_TRUE(revealed.has_value());
    const float settled = f.Settle(kDimGrey);
    EXPECT_LT(StopsBetween(*revealed, settled), kSettledStops)
        << "the first revealed frame is exposed at " << *revealed << "; the settled scale is " << settled;
    f.Down();
}

// A view that is shown from its first frame while its draws wait for pipelines (a load without a
// hidden phase): its exposure does not come from those frames. The first complete frame takes its own
// target, and the frames after it adapt by the speeds.
TEST(RenderPipelineDeclareTests, TheFirstCompleteFrameOfAShownViewIsExposedAtItsOwnTargetAndThenAdapts)
{
    RevealFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    {
        GameEngine::Testing::HeldPipelineBuilds held(*f.Device);
        for (int i = 0; i < 4; ++i)
            ASSERT_TRUE(f.RunFrame(kNothingDrawn, true).has_value());
    }
    const std::optional<float> complete = f.RunFrame(kLitGrey, false);
    ASSERT_TRUE(complete.has_value());
    const std::optional<float> brighter = f.RunFrame(kBrightGrey, false);
    ASSERT_TRUE(brighter.has_value());

    const float settledLit = f.Settle(kLitGrey);
    EXPECT_LT(StopsBetween(*complete, settledLit), kSettledStops)
        << "the first complete frame is exposed at " << *complete << "; the settled scale is " << settledLit;
    const float settledBright = f.Settle(kBrightGrey);
    EXPECT_LT(*brighter, *complete) << "a brighter frame darkens the exposure";
    EXPECT_GT(StopsBetween(*brighter, settledBright), kSettledStops)
        << "a frame after the first complete one adapts by the speed; it does not take its target at once";
    f.Down();
}

// A shown view whose draw never gets a pipeline (a failed compile asks again every frame): its frames
// reset the exposure for at most AutoExposureNode::kMaxShownSecondsWithoutHistory of shown time, and
// then adapt by the speeds. The frames alternate between two greys two stops apart.
TEST(RenderPipelineDeclareTests, AShownViewWhoseDrawNeverGetsAPipelineAdaptsAfterTheBound)
{
    RevealFixture f;
    if (!f.Up())
        GTEST_SKIP() << "No Vulkan device available";
    const int framesInBound =
        static_cast<int>(std::ceil(Nodes::AutoExposureNode::kMaxShownSecondsWithoutHistory / kFrameSeconds));
    // A reset frame moves the exposure the whole two stops; an adapting frame moves it a small part of them.
    constexpr float kResetJumpStops = 1.9f;
    constexpr float kAdaptJumpStops = 0.5f;
    GameEngine::Testing::HeldPipelineBuilds held(*f.Device);
    std::optional<float> previous = f.RunFrame(kLitGrey, true);
    ASSERT_TRUE(previous.has_value());
    float smallestJumpInBound = 100.0f;
    float largestJumpAfterBound = 0.0f;
    for (int i = 1; i < framesInBound + 30; ++i)
    {
        const std::optional<float> scale = f.RunFrame(i % 2 == 0 ? kLitGrey : kBrightGrey, true);
        ASSERT_TRUE(scale.has_value());
        const float jump = StopsBetween(*scale, *previous);
        if (i < framesInBound - 1)
            smallestJumpInBound = std::min(smallestJumpInBound, jump);
        else if (i > framesInBound + 1)
            largestJumpAfterBound = std::max(largestJumpAfterBound, jump);
        previous = scale;
    }
    EXPECT_GT(smallestJumpInBound, kResetJumpStops) << "inside the bound, each frame takes its own target";
    EXPECT_LT(largestJumpAfterBound, kAdaptJumpStops)
        << "after the bound, the exposure adapts by the speeds; it does not take each frame's target";
    f.Down();
}
