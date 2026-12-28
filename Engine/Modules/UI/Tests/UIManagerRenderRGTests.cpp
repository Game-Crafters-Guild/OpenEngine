// Slice 8b — declare-level pins for UIManager::RenderRG (the RenderGraph UI arm).
// Headless: no swapchain, no draws executed — these tests pin the DECLARED
// shape (pass, reads, attachment ops) and the per-frame publish validity
// rules, which is exactly the layer a real-GPU run cannot isolate.
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <string_view>

#include "IsolatedUIFixture.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/ScratchScope.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "RGPassQuery.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "UI/Parsers/XMLParser.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIManager.h"
#include "UIManagerSdfRingAccess.h"
#include "UIRgTestHarness.h"

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::UIParsing;
namespace RGQuery = GameEngine::Testing::RGQuery;

namespace
{

// Pools-by-convention fixture (mirrors Engine/Tests/RenderPipelineDeclareTests.cpp).
struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* d) : Persistent(d), Transient(d), Ring(d, 2, 262144) {}
};

const RenderGraph::RGAttachmentRec* FindColorAttachment(const RenderGraph::RGFrame& frame, RenderGraph::RGPassId pass)
{
    for (const auto& rec : frame.Attachments())
        if (rec.Pass == pass && !rec.IsDepth && rec.Slot == 0)
            return &rec;
    return nullptr;
}

TextureDesc MakeTargetDesc(const char* name)
{
    TextureDesc td{};
    td.width = 256;
    td.height = 128;
    td.mipLevels = 1;
    td.arrayLayers = 1;
    td.sampleCount = 1;
    td.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::RenderTarget) |
               static_cast<uint32_t>(TextureUsage::ShaderResource);
    td.debugName = name;
    return td;
}

struct UiFixture
{
    std::unique_ptr<UIManager> Ui;
    bool Ok = false;

    UiFixture(IDevice* dev, bool withExternalBinding)
    {
        UIRegistration::RegisterBuiltInControls();
        const std::string xml = withExternalBinding
            ? R"(<uielement id='root'><uielement id='panel' /><uielement id='viewport' /></uielement>)"
            : R"(<uielement id='root'><uielement id='panel' /></uielement>)";
        std::unique_ptr<UIElement> root;
        if (!XMLParser::ParseLayoutFromString(xml, root))
            return;
        Ui = std::make_unique<UIManager>(dev);
        Ui->SetRoot(std::move(root));

        const auto tmpDir = std::filesystem::temp_directory_path();
        const auto css = tmpDir / (withExternalBinding ? "ui_renderrg_ext.css" : "ui_renderrg.css");
        {
            std::ofstream f(css);
            f << R"(
#root { display: flex; width: 256px; height: 128px; }
#panel { width: 64px; height: 64px; background-color: #336699; }
)";
            if (withExternalBinding)
                f << "#viewport { width: 128px; height: 64px; background-image: engine(test_src); }\n";
        }
        if (!Ui->AttachStyleFromFile(css.string()))
            return;
        Ok = true;
    }
};

} // namespace

TEST(UIManagerRenderRGTests, DeclaresPassReadsAndClearAttachment)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UiFixture fx(dev.get(), /*withExternalBinding=*/true);
        ASSERT_TRUE(fx.Ok);

        // Register the RenderGraph external name BEFORE layout so primitive gen
        // resolves it through the publish path.
        fx.Ui->SetExternalTextureRG("test_src", 128, 64, UI::UITextureSpace::SrgbAuthored(),
                                     Rendering::TextureFormat::RGBA8_SRGB);
        fx.Ui->Update(0.0f, /*interactive=*/false);

        FramePools pools(dev.get());
        RenderGraph::RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(1);

        const RenderGraph::RGTexture src = frame.CreateTexture("Test.Src", MakeTargetDesc("Test.Src"));
        const RenderGraph::RGTexture target =
            frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
        ASSERT_TRUE(src.IsValid());
        ASSERT_TRUE(target.IsValid());

        fx.Ui->PublishExternalTextureRG("test_src", frame, src);
        fx.Ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr());

        // (1) Exactly one UI pass.
        EXPECT_EQ(RGQuery::CountDeclared(frame.Graph(), RGQuery::Exact{"UI Overlay"}), 1u);
        const RenderGraph::RGPassId pass = RGQuery::FindDeclared(frame.Graph(), RGQuery::Exact{"UI Overlay"});
        ASSERT_NE(pass, RenderGraph::kInvalidId);

        // (2) The published binding became a declared sampled read — the
        //     barrier that orders the producer before the UI samples it.
        EXPECT_TRUE(frame.Graph().HasReadAccess(pass, src.Id))
            << "RenderRG must declare a read of the published texture";

        // (3) The SSBO ring imports are declared reads (resource names are
        //     the import keys).
        uint32_t ssboReads = 0;
        for (size_t r = 0; r < frame.Graph().ResourceCount(); ++r)
        {
            const std::string name = frame.Graph().ResourceName(static_cast<RenderGraph::RGResourceId>(r));
            if (name == "UISdfPrims" || name == "UISdfClips" || name == "UISdfDrawOrder" ||
                name == "UISdfTransforms" || name == "UISdfShapeParts")
                if (frame.Graph().HasReadAccess(pass, static_cast<RenderGraph::RGResourceId>(r)))
                    ++ssboReads;
        }
        EXPECT_EQ(ssboReads, 5u) << "the five SDF SSBO ring buffers must be declared reads";

        // (4) Slot-0 color attachment: the target, Clear (the DEFAULT load-op —
        //     the UI owns/clears the target, the editor chrome contract), Store,
        //     opaque black. (The Load path is covered by CompositesWithLoadOp.)
        const RenderGraph::RGAttachmentRec* att = FindColorAttachment(frame, pass);
        ASSERT_NE(att, nullptr);
        EXPECT_EQ(att->Tex, target.Id);
        EXPECT_EQ(att->Ops.Load, RenderGraph::RGLoadOp::Clear);
        EXPECT_EQ(att->Ops.Store, RenderGraph::RGStoreOp::Store);
        EXPECT_FLOAT_EQ(att->Ops.Clear.Color.a, 1.0f);

        frame.Execute();
        dev->WaitForIdle();
    }
    dev->Shutdown();
}

TEST(UIManagerRenderRGTests, OpaqueInteriorsDeclareAClearedDepthAttachment)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UiFixture fx(dev.get(), /*withExternalBinding=*/false);
        ASSERT_TRUE(fx.Ok);
        fx.Ui->Update(0.0f, /*interactive=*/false);

        FramePools pools(dev.get());
        RenderGraph::RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(1);
        const RenderGraph::RGTexture target =
            frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
        ASSERT_TRUE(target.IsValid());
        fx.Ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr());
        ASSERT_GT(UIManagerSdfRingAccess::OpaqueInteriorCount(*fx.Ui), 0u) << "#panel is an opaque rect";

        const RenderGraph::RGPassId pass = RGQuery::FindDeclared(frame.Graph(), RGQuery::Exact{"UI Overlay"});
        ASSERT_NE(pass, RenderGraph::kInvalidId);

        // The depth only orders the pass's own draws: D16 at the target's
        // size, cleared to the reverse-Z far value, never stored.
        const RenderGraph::RGAttachmentRec* depth = nullptr;
        for (const auto& rec : frame.Attachments())
            if (rec.Pass == pass && rec.IsDepth)
                depth = &rec;
        ASSERT_NE(depth, nullptr);
        EXPECT_FALSE(depth->ReadOnly);
        EXPECT_EQ(depth->Ops.Load, RenderGraph::RGLoadOp::Clear);
        EXPECT_EQ(depth->Ops.Store, RenderGraph::RGStoreOp::DontCare);
        EXPECT_FLOAT_EQ(depth->Ops.Clear.Depth, 0.0f);
        const RenderGraph::RGResourceDesc& depthDesc = frame.Graph().ResourceDesc(depth->Tex);
        EXPECT_EQ(depthDesc.Width, 256u);
        EXPECT_EQ(depthDesc.Height, 128u);
        EXPECT_EQ(depthDesc.Format, static_cast<uint32_t>(TextureFormat::D16_UNORM));

        bool readsInteriors = false;
        for (size_t r = 0; r < frame.Graph().ResourceCount(); ++r)
            if (std::string(frame.Graph().ResourceName(static_cast<RenderGraph::RGResourceId>(r))) == "UISdfOpaque")
                readsInteriors = frame.Graph().HasReadAccess(pass, static_cast<RenderGraph::RGResourceId>(r));
        EXPECT_TRUE(readsInteriors) << "the interiors ring must be a declared read";

        frame.Execute();
        dev->WaitForIdle();
    }
    dev->Shutdown();
}

TEST(UIManagerRenderRGTests, CompositesWithLoadOp)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UiFixture fx(dev.get(), /*withExternalBinding=*/false);
        ASSERT_TRUE(fx.Ok);
        fx.Ui->Update(0.0f, /*interactive=*/false);

        FramePools pools(dev.get());
        RenderGraph::RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(1);

        const RenderGraph::RGTexture target =
            frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
        ASSERT_TRUE(target.IsValid());

        // Pass Load: the UI composites OVER the target's existing content (a game
        // HUD over the scene's FinalColor) instead of clearing it.
        fx.Ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr(), RenderGraph::RGLoadOp::Load);

        const RenderGraph::RGPassId pass = RGQuery::FindDeclared(frame.Graph(), RGQuery::Exact{"UI Overlay"});
        ASSERT_NE(pass, RenderGraph::kInvalidId);
        const RenderGraph::RGAttachmentRec* att = FindColorAttachment(frame, pass);
        ASSERT_NE(att, nullptr);
        EXPECT_EQ(att->Tex, target.Id);
        EXPECT_EQ(att->Ops.Load, RenderGraph::RGLoadOp::Load)
            << "RenderRG(..., Load) must attach the target with Load so the scene survives";
        EXPECT_EQ(att->Ops.Store, RenderGraph::RGStoreOp::Store);

        frame.Execute();
        dev->WaitForIdle();
    }
    dev->Shutdown();
}

TEST(UIManagerRenderRGTests, TargetSpaceDrivesResolvedOutputState)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UiFixture fx(dev.get(), /*withExternalBinding=*/false);
        ASSERT_TRUE(fx.Ok);
        fx.Ui->Update(0.0f, /*interactive=*/false);

        FramePools pools(dev.get());

        // The resolved output state follows the DECLARED target space, not any
        // device/display property (#784): the same manager on the same device
        // stamps 0 for an SDR declaration and 2 for a PQ declaration.
        {
            RenderGraph::RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
            frame.BeginFrame(1);
            const RenderGraph::RGTexture target =
                frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
            ASSERT_TRUE(target.IsValid());
            fx.Ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr());
            EXPECT_EQ(fx.Ui->GetLastResolvedOutputEncoding(), 0);
            frame.Execute();
            dev->WaitForIdle();
        }
        {
            RenderGraph::RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
            frame.BeginFrame(2);
            const RenderGraph::RGTexture target =
                frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
            ASSERT_TRUE(target.IsValid());
            fx.Ui->RenderRG(frame, target, UI::UITargetSpace::HdrPq());
            EXPECT_EQ(fx.Ui->GetLastResolvedOutputEncoding(), 2);
            EXPECT_FALSE(fx.Ui->GetLastTextSubpixelActive())
                << "an HDR-declared target must resolve the grayscale pipeline";
            frame.Execute();
            dev->WaitForIdle();
        }
    }
    dev->Shutdown();
}

TEST(UIManagerRenderRGTests, StalePublishIsNeverConsumed)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UiFixture fx(dev.get(), /*withExternalBinding=*/true);
        ASSERT_TRUE(fx.Ok);
        fx.Ui->SetExternalTextureRG("test_src", 128, 64, UI::UITextureSpace::SrgbAuthored(),
                                     Rendering::TextureFormat::RGBA8_SRGB);
        fx.Ui->Update(0.0f, /*interactive=*/false);

        FramePools pools(dev.get());
        RenderGraph::RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

        // Frame 1: publish + declare (consumed).
        frame.BeginFrame(1);
        RenderGraph::RGTexture src1 = frame.CreateTexture("Test.Src", MakeTargetDesc("Test.Src"));
        RenderGraph::RGTexture target1 =
            frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
        fx.Ui->PublishExternalTextureRG("test_src", frame, src1);
        fx.Ui->RenderRG(frame, target1, UI::UITargetSpace::LinearSdr());
        const RenderGraph::RGPassId pass1 = RGQuery::FindDeclared(frame.Graph(), RGQuery::Exact{"UI Overlay"});
        ASSERT_NE(pass1, RenderGraph::kInvalidId);
        EXPECT_TRUE(frame.Graph().HasReadAccess(pass1, src1.Id));
        frame.Execute();
        dev->WaitForIdle();

        // Frame 2: NO republish — the frame-1 publish has a stale frameIndex
        // stamp and must be skipped (no read of any frame-1 id; the binding
        // simply doesn't declare).
        frame.BeginFrame(2);
        RenderGraph::RGTexture target2 =
            frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
        fx.Ui->RenderRG(frame, target2, UI::UITargetSpace::LinearSdr());
        const RenderGraph::RGPassId pass2 = RGQuery::FindDeclared(frame.Graph(), RGQuery::Exact{"UI Overlay"});
        ASSERT_NE(pass2, RenderGraph::kInvalidId);
        // Frame-2 ids are dense and REUSED (frame-1's src id aliases frame-2's
        // first resource), so a name scan alone can't catch a deleted
        // FrameIndex compare. The real pin: pass 2 reads NOTHING except the
        // SSBO imports (the opaque interiors among them) — any other read means
        // the stale publish was consumed through an aliased id.
        for (size_t r = 0; r < frame.Graph().ResourceCount(); ++r)
        {
            const auto rid = static_cast<RenderGraph::RGResourceId>(r);
            const std::string name = frame.Graph().ResourceName(rid);
            if (name == "Test.Src")
                FAIL() << "a stale publish must never materialize the previous frame's texture";
            if (frame.Graph().HasReadAccess(pass2, rid))
            {
                EXPECT_TRUE(name == "UISdfPrims" || name == "UISdfClips" ||
                            name == "UISdfDrawOrder" || name == "UISdfTransforms" ||
                            name == "UISdfShapeParts" || name == "UISdfOpaque")
                    << "unexpected UI-pass read of '" << name
                    << "' — a stale publish leaked through an aliased frame-local id";
            }
        }
        frame.Execute();
        dev->WaitForIdle();

        // Removing and re-registering within the same frame must also forget the old publication.
        // The frame stamp still matches, so only removal can prevent a stale read here.
        frame.BeginFrame(3);
        const auto oldSource = frame.CreateTexture("Test.Removed", MakeTargetDesc("Test.Removed"));
        const auto target3 = frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
        fx.Ui->PublishExternalTextureRG("test_src", frame, oldSource);
        fx.Ui->RemoveExternalTexture("test_src");
        fx.Ui->SetExternalTextureRG("test_src", 128, 64, UI::UITextureSpace::SrgbAuthored(),
                                    Rendering::TextureFormat::RGBA8_SRGB);
        fx.Ui->Update(0.0f, false);
        ASSERT_TRUE(fx.Ui->RenderRG(frame, target3, UI::UITargetSpace::LinearSdr()));
        const auto pass3 = RGQuery::FindDeclared(frame.Graph(), RGQuery::Exact{"UI Overlay"});
        ASSERT_NE(pass3, RenderGraph::kInvalidId);
        EXPECT_FALSE(frame.Graph().HasReadAccess(pass3, oldSource.Id));
        frame.Execute();
        dev->WaitForIdle();
    }
    dev->Shutdown();
}

TEST(UIManagerRenderRGTests, EmptyUiStillDeclaresClearOnlyPass)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        // Root present but zero drawable primitives (no styles attached): the
        // pass must still declare with ClearOps — the UI pass is the
        // backbuffer/FinalLinear clearer even on empty layouts.
        UIRegistration::RegisterBuiltInControls();
        std::unique_ptr<UIElement> root;
        ASSERT_TRUE(
            XMLParser::ParseLayoutFromString(R"(<uielement id='root'></uielement>)", root));
        UIManager ui(dev.get());
        ui.SetRoot(std::move(root));
        ui.Update(0.0f, /*interactive=*/false);

        FramePools pools(dev.get());
        RenderGraph::RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
        frame.BeginFrame(1);
        const RenderGraph::RGTexture target =
            frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
        ui.RenderRG(frame, target, UI::UITargetSpace::LinearSdr());

        const RenderGraph::RGPassId pass = RGQuery::FindDeclared(frame.Graph(), RGQuery::Exact{"UI Overlay"});
        ASSERT_NE(pass, RenderGraph::kInvalidId) << "zero primitives must still declare the clear";
        const RenderGraph::RGAttachmentRec* att = FindColorAttachment(frame, pass);
        ASSERT_NE(att, nullptr);
        EXPECT_EQ(att->Ops.Load, RenderGraph::RGLoadOp::Clear);

        frame.Execute();
        dev->WaitForIdle();
    }
    dev->Shutdown();
}

// Drain regression: a visual-only re-emit must seed opacity from the ancestor
// product, not the baked primitive value (which already includes self opacity
// and would compound per drain: 0.5 -> 0.25 -> 0.125).
TEST(UIManagerRenderRGTests, DrainDoesNotCompoundElementOpacity)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UIRegistration::RegisterBuiltInControls();
        std::unique_ptr<UIElement> root;
        ASSERT_TRUE(XMLParser::ParseLayoutFromString(
            R"(<uielement id='root'><uielement id='panel' /></uielement>)", root));
        auto ui = std::make_unique<UIManager>(dev.get());
        ui->SetRoot(std::move(root));

        const auto css = std::filesystem::temp_directory_path() / "ui_drain_opacity.css";
        {
            std::ofstream f(css);
            f << "#root { display: flex; width: 256px; height: 128px; }\n"
                 "#panel { width: 64px; height: 64px; background-color: #336699; opacity: 0.5; }\n";
        }
        ASSERT_TRUE(ui->AttachStyleFromFile(css.string()));

        FramePools pools(dev.get());
        uint64_t frameIdx = 0;
        auto pump = [&]() {
            ui->Update(0.016f, /*interactive=*/false);
            RenderGraph::RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);
            frame.BeginFrame(++frameIdx);
            const RenderGraph::RGTexture target =
                frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
            ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr());
            frame.Execute();
            dev->WaitForIdle();
        };
        // Settle: first frames run full regen + layout solves.
        for (int i = 0; i < 3; ++i)
            pump();

        UIElement* panel = ui->GetRootElement()->FindById("panel"_sid);
        ASSERT_NE(panel, nullptr);
        const UI::UIPrimitive* p = ui->PeekPrimitiveForTesting(*panel, 0);
        ASSERT_NE(p, nullptr);
        EXPECT_NEAR(p->Opacity, 0.5f, 1e-3f) << "baked opacity after full regen";

        // Two visual-only drains: opacity must stay at the element's own value.
        for (int i = 0; i < 2; ++i)
        {
            panel->MarkDirty(UIElement::VisualDirty);
            pump();
            p = ui->PeekPrimitiveForTesting(*panel, 0);
            ASSERT_NE(p, nullptr);
            EXPECT_NEAR(p->Opacity, 0.5f, 1e-3f) << "after drain " << (i + 1);
        }
    }
    dev->Shutdown();
}

namespace
{

void PumpUiFrame(IDevice* dev, UIManager& ui, FramePools& pools, uint64_t frameIndex)
{
    ui.Update(0.016f, /*interactive=*/false);
    RenderGraph::RGFrame frame(dev, &pools.Persistent, &pools.Transient, &pools.Ring);
    frame.BeginFrame(frameIndex);
    const RenderGraph::RGTexture target = frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
    ui.RenderRG(frame, target, UI::UITargetSpace::LinearSdr());
    frame.Execute();
    dev->WaitForIdle();
}

} // namespace

// A small UI must not reserve an editor-scale primitive ring on its first frame: the first
// allocation then opens a new memory block, and that waits behind the GPU work in flight.
TEST(UIManagerRenderRGTests, SmallUiStartsWithASmallPrimitiveRing)
{
    constexpr size_t kSmallUiRingLimit = 16384;
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UiFixture fx(dev.get(), /*withExternalBinding=*/false);
        ASSERT_TRUE(fx.Ok);
        EXPECT_EQ(UIManagerSdfRingAccess::PrimitiveCapacity(*fx.Ui), 0u) << "no ring before the first frame";

        FramePools pools(dev.get());
        PumpUiFrame(dev.get(), *fx.Ui, pools, 1);

        const size_t capacity = UIManagerSdfRingAccess::PrimitiveCapacity(*fx.Ui);
        EXPECT_GE(capacity, UIManagerSdfRingAccess::PrimitiveSlots(*fx.Ui));
        EXPECT_LT(capacity, kSmallUiRingLimit);
    }
    dev->Shutdown();
}

// A UI with more primitives than the first capacity grows the ring and keeps drawing.
TEST(UIManagerRenderRGTests, LargeUiGrowsThePrimitiveRing)
{
    constexpr int kCellCount = 6000;
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UIRegistration::RegisterBuiltInControls();
        std::string xml = "<uielement id='root'>";
        for (int i = 0; i < kCellCount; ++i)
            xml += "<uielement class='cell' />";
        xml += "</uielement>";
        std::unique_ptr<UIElement> root;
        ASSERT_TRUE(XMLParser::ParseLayoutFromString(xml, root));
        auto ui = std::make_unique<UIManager>(dev.get());
        ui->SetRoot(std::move(root));
        const auto css = std::filesystem::temp_directory_path() / "ui_renderrg_ring_growth.css";
        {
            std::ofstream f(css);
            f << "#root { display: flex; flex-wrap: wrap; width: 256px; height: 128px; }\n"
                 ".cell { width: 2px; height: 2px; background-color: #336699; }\n";
        }
        ASSERT_TRUE(ui->AttachStyleFromFile(css.string()));

        FramePools pools(dev.get());
        PumpUiFrame(dev.get(), *ui, pools, 1);
        PumpUiFrame(dev.get(), *ui, pools, 2);

        const size_t slots = UIManagerSdfRingAccess::PrimitiveSlots(*ui);
        EXPECT_GE(slots, static_cast<size_t>(kCellCount));
        EXPECT_GE(UIManagerSdfRingAccess::PrimitiveCapacity(*ui), slots);
    }
    dev->Shutdown();
}

namespace
{
// Exercise the real paint walk without counting the renderer's graph and driver allocations.
uint64_t CountPaintRequests(UIManager& ui, Memory::CountWindow window)
{
    Memory::AllocationCountScope requests(window);
    UIManagerSdfRingAccess::GeneratePrimitives(ui);
    return requests.Count();
}
} // namespace

TEST(UIManagerRenderRGTests, WarmFullPaintReusesScratchForClipsSortedChildrenAndOverlays)
{
    UITesting::IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, R"(
        <uielement id="root">
            <uielement id="first" class="box" />
            <uielement id="second" class="box" />
            <uielement id="popup" class="box" />
        </uielement>)", R"(
        #root { width: 100px; height: 100px; overflow: hidden; }
        .box { width: 20px; height: 20px; background-color: #306090; }
        #first { z-index: 2; }
        #second { z-index: 1; })");
    if (!fixture.DeviceAvailable()) GTEST_SKIP() << fixture.Diagnostic();
    ASSERT_TRUE(built) << fixture.Diagnostic();
    auto& ui = fixture.Manager();
    auto* popup = fixture.Element("popup");
    ASSERT_NE(popup, nullptr);
    popup->SetOverlayLayer(OverlayLayer::Dropdown);
    for (int i = 0; i < 2; ++i)
    {
        ui.RequestExternalTextureRefresh();
        fixture.StepFrame();
    }
    ASSERT_FALSE(fixture.Primitives("popup").empty());
    const auto idle = CountPaintRequests(ui, Memory::CountWindow::ThisThread);
    const auto before = UIManagerSdfRingAccess::DrawOrderVersion(ui);
    ui.RequestExternalTextureRefresh();
    const auto full = CountPaintRequests(ui, Memory::CountWindow::ThisThread);
    EXPECT_GT(UIManagerSdfRingAccess::DrawOrderVersion(ui), before);
    EXPECT_EQ(full, idle);
}

TEST(UIManagerRenderRGTests, WarmParallelPaintDrainAllocatesNothing)
{
    // The caller can claim both warm-up tasks. Prime the helper's thread-local
    // scratch explicitly so its first use cannot fall inside the process count.
    JobSystem::WorkStealingThreadPool pool(1);
    bool warmed = false;
    auto warmup = pool.Submit([&pool, &warmed] {
        Memory::ScratchScope scratch;
        warmed = JobSystem::WorkStealingThreadPool::IsComputeWorkerOf(&pool);
    });
    warmup.Wait();
    ASSERT_TRUE(warmed);

    UITesting::IsolatedUIFixture fixture;
    constexpr size_t kBoxes = 16;
    std::string xml = R"(<uielement id="root">)";
    for (size_t i = 0; i < kBoxes; ++i)
        xml += R"(<uielement class="box" />)";
    xml += "</uielement>";
    const bool built = fixture.Build(1.0f, xml, R"(
        #root { width: 200px; height: 400px; display: flex; flex-direction: column; }
        .box { width: 20px; height: 20px; background-color: #306090; })");
    if (!fixture.DeviceAvailable()) GTEST_SKIP() << fixture.Diagnostic();
    ASSERT_TRUE(built) << fixture.Diagnostic();
    auto& ui = fixture.Manager();
    ui.SetJobSystem(&pool);
    ui.SetUpdateProfilingEnabled(true);
    const auto& boxes = ui.GetRootElement()->GetChildren();
    ASSERT_EQ(boxes.size(), kBoxes);
    for (int i = 0; i < 3; ++i)
    {
        for (const auto& box : boxes)
            box->MarkDirty(UIElement::VisualDirty);
        ui.Update(0.016f, true);
        const auto requests = CountPaintRequests(ui, Memory::CountWindow::Process);
        if (i == 2)
        {
            const auto& history = ui.GetUpdateProfilingHistory();
            ASSERT_FALSE(history.empty());
            EXPECT_EQ(history.back().DrainItems, kBoxes);
            EXPECT_GE(history.back().DrainParallelTasks, 2u);
            EXPECT_EQ(requests, 0u);
        }
    }
}

// Steady-frame external texture publishing (SetExternalTextureRG, PublishExternalTextureRG,
// and idempotent SetExternalTexture) must not allocate on the heap for already-registered
// long texture names.
TEST(UIManagerRenderRGTests, WarmExternalTexturePublishAsksNoMemory)
{
    // Names > 32 bytes defeat small-string optimization so any std::string
    // construction on the per-frame call path shows up in AllocationCountScope.
    constexpr const char* kLongRgName  = "editor_scene_viewport_primary_color_target_rg";
    constexpr const char* kLongDevName = "editor_scene_viewport_primary_color_target_dev";

    UIManager ui(/*device=*/nullptr);
    TextureHandle devTex{};
    devTex.id = 0x12345678u;

    RenderGraph::RGFrame frame(/*device=*/nullptr, nullptr, nullptr, nullptr);
    const RenderGraph::RGTexture src{1u};

    // Cold frame: register and publish once so the map entries exist.
    ui.SetExternalTextureRG(kLongRgName, 128, 64, UI::UITextureSpace::SrgbAuthored(),
                            Rendering::TextureFormat::RGBA8_SRGB);
    ui.SetExternalTexture(kLongDevName, devTex, 256, 128, UI::UITextureSpace::SrgbAuthored());
    ui.PublishExternalTextureRG(kLongRgName, frame, src);

    // Warm calls: re-registering unchanged metadata and re-publishing per frame
    // must not construct temporary strings or grow maps.
    std::uint64_t warmAllocs = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int iteration = 0; iteration < 4; ++iteration)
        {
            ui.SetExternalTextureRG(kLongRgName, 128, 64, UI::UITextureSpace::SrgbAuthored(),
                                    Rendering::TextureFormat::RGBA8_SRGB);
            ui.PublishExternalTextureRG(kLongRgName, frame, src);
            ui.SetExternalTexture(kLongDevName, devTex, 256, 128, UI::UITextureSpace::SrgbAuthored());
        }
        warmAllocs = scope.Count();
    }
    EXPECT_EQ(warmAllocs, 0u) << "warm external texture publishing allocated on the heap";
}

// A producer can drop the previous binding before checking that this frame has a replacement.
// Alternate equally long names so the storage must also serve a different key.
TEST(UIManagerRenderRGTests, WarmRemoveAndRepublishReusesLongTextureNames)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
    GTEST_SKIP() << "the count needs a standard library that makes no request when it moves a string";
#endif

    UIManager ui(/*device=*/nullptr);
    RenderGraph::RGFrame frame(/*device=*/nullptr, nullptr, nullptr, nullptr);
    const auto publish = [&](std::string_view name)
    {
        ui.SetExternalTextureRG(name, 128, 64, UI::UITextureSpace::SrgbAuthored(),
                                Rendering::TextureFormat::RGBA8_SRGB);
        ui.PublishExternalTextureRG(name, frame, RenderGraph::RGTexture{1u});
    };
    constexpr std::string_view first = "mission_minimap_visible_terrain_texture";
    constexpr std::string_view other = "mission_minimap_visited_terrain_texture";
    publish(first);
    ui.RemoveExternalTexture(first);
    publish(first);

    std::uint64_t requests = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int i = 0; i < 4; ++i)
        {
            ui.RemoveExternalTexture(first);
            ui.RemoveExternalTexture(first);
            publish(other);
            ui.RemoveExternalTexture(other);
            publish(first);
        }
        requests = scope.Count();
    }
    EXPECT_EQ(requests, 0u);
}

// Warm RenderRG frames with a resolved deferred binding must not allocate more
// than warm frames without one, and two RenderRG calls in one frame must each
// read only their own disjoint range in the retained resolved-bindings buffer.
TEST(UIManagerRenderRGTests, WarmRenderRGResolvedBindingsAvoidExtraAllocationsAndStayDisjoint)
{
    auto dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    {
        UiFixture fx(dev.get(), /*withExternalBinding=*/true);
        ASSERT_TRUE(fx.Ok);

        fx.Ui->SetExternalTextureRG("test_src", 128, 64, UI::UITextureSpace::SrgbAuthored(),
                                    Rendering::TextureFormat::RGBA8_SRGB);
        fx.Ui->Update(0.0f, /*interactive=*/false);

        FramePools pools(dev.get());
        RenderGraph::RGFrame frame(dev.get(), &pools.Persistent, &pools.Transient, &pools.Ring);

        // Warm up the frame graph, rings, pipelines, and retained binding capacity.
        for (uint64_t warmFrame = 1; warmFrame <= 3; ++warmFrame)
        {
            frame.BeginFrame(warmFrame);
            const RenderGraph::RGTexture src = frame.CreateTexture("Test.Src", MakeTargetDesc("Test.Src"));
            const RenderGraph::RGTexture target =
                frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
            frame.MarkOutput(target);
            fx.Ui->PublishExternalTextureRG("test_src", frame, src);
            ASSERT_TRUE(fx.Ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr()));
            frame.Execute();
            dev->WaitForIdle();
        }

        // Frame 4: no publish for this frame -> zero resolved deferred bindings.
        std::uint64_t allocsWithoutBinding = 0;
        {
            frame.BeginFrame(4);
            const RenderGraph::RGTexture target =
                frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
            frame.MarkOutput(target);
            {
                Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
                ASSERT_TRUE(fx.Ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr()));
                allocsWithoutBinding = scope.Count();
            }
            EXPECT_EQ(UIManagerSdfRingAccess::ResolvedRGBindingCount(*fx.Ui), 0u);
            frame.Execute();
            dev->WaitForIdle();
        }

        // Frame 5: one resolved deferred binding -> must match allocation count without one.
        std::uint64_t allocsWithBinding = 0;
        {
            frame.BeginFrame(5);
            const RenderGraph::RGTexture src = frame.CreateTexture("Test.Src", MakeTargetDesc("Test.Src"));
            const RenderGraph::RGTexture target =
                frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
            frame.MarkOutput(target);
            fx.Ui->PublishExternalTextureRG("test_src", frame, src);
            {
                Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
                ASSERT_TRUE(fx.Ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr()));
                allocsWithBinding = scope.Count();
            }
            EXPECT_EQ(UIManagerSdfRingAccess::ResolvedRGBindingCount(*fx.Ui), 1u);
            frame.Execute();
            dev->WaitForIdle();
        }
        EXPECT_EQ(allocsWithBinding, allocsWithoutBinding)
            << "RenderRG with a resolved deferred binding allocated more than without one";

        // Frame 6: two RenderRG passes in the same frame, publishing two distinct
        // textures; each pass must read and apply only its own disjoint range.
        frame.BeginFrame(6);
        TextureDesc firstDesc = MakeTargetDesc("Test.SrcFirst");
        firstDesc.width = 128;
        firstDesc.height = 64;
        TextureDesc secondDesc = MakeTargetDesc("Test.SrcSecond");
        secondDesc.width = 128;
        secondDesc.height = 96;
        const RenderGraph::RGTexture srcFirst = frame.CreateTexture("Test.SrcFirst", firstDesc);
        const RenderGraph::RGTexture srcSecond = frame.CreateTexture("Test.SrcSecond", secondDesc);
        const RenderGraph::RGTexture target =
            frame.CreateTexture("Test.Target", MakeTargetDesc("Test.Target"));
        frame.MarkOutput(target);

        fx.Ui->PublishExternalTextureRG("test_src", frame, srcFirst);
        ASSERT_TRUE(fx.Ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr(),
                                    RenderGraph::RGLoadOp::Clear));
        const RenderGraph::RGPassId passFirst =
            static_cast<RenderGraph::RGPassId>(frame.Graph().PassCount() - 1);

        TextureHandle physicalFirst{};
        TextureHandle physicalSecond{};
        TextureHandle slotAfterFirst{};
        TextureHandle slotAfterSecond{};
        UIManager* uiManager = fx.Ui.get();

        frame.AddPass(
            "Observe First", static_cast<int32_t>(PassPhase::kUI),
            [target, srcFirst, srcSecond](RenderGraph::RGPassBuilder& builder)
            {
                RenderGraph::RGAttachmentOps ops{};
                ops.Load = RenderGraph::RGLoadOp::Load;
                ops.Store = RenderGraph::RGStoreOp::Store;
                builder.AttachColor(0, target, ops);
                builder.Read(srcFirst, RenderGraph::RGTextureRead::Sampled);
                builder.Read(srcSecond, RenderGraph::RGTextureRead::Sampled);
            },
            [uiManager, srcFirst, srcSecond, &physicalFirst, &physicalSecond,
             &slotAfterFirst](RenderGraph::RGContext& context)
            {
                physicalFirst = context.GetTexture(srcFirst);
                physicalSecond = context.GetTexture(srcSecond);
                slotAfterFirst = UIManagerSdfRingAccess::BoundExternalTexture(*uiManager, "test_src");
            });

        fx.Ui->PublishExternalTextureRG("test_src", frame, srcSecond);
        ASSERT_TRUE(fx.Ui->RenderRG(frame, target, UI::UITargetSpace::LinearSdr(),
                                    RenderGraph::RGLoadOp::Load));
        const RenderGraph::RGPassId passSecond =
            static_cast<RenderGraph::RGPassId>(frame.Graph().PassCount() - 1);

        frame.AddPass(
            "Observe Second", static_cast<int32_t>(PassPhase::kUI),
            [target](RenderGraph::RGPassBuilder& builder)
            {
                RenderGraph::RGAttachmentOps ops{};
                ops.Load = RenderGraph::RGLoadOp::Load;
                ops.Store = RenderGraph::RGStoreOp::Store;
                builder.AttachColor(0, target, ops);
                builder.PreventCulling();
            },
            [uiManager, &slotAfterSecond](RenderGraph::RGContext&)
            {
                slotAfterSecond = UIManagerSdfRingAccess::BoundExternalTexture(*uiManager, "test_src");
            });

        EXPECT_EQ(UIManagerSdfRingAccess::ResolvedRGBindingCount(*fx.Ui), 2u);
        EXPECT_TRUE(frame.Graph().HasReadAccess(passFirst, srcFirst.Id));
        EXPECT_FALSE(frame.Graph().HasReadAccess(passFirst, srcSecond.Id));
        EXPECT_TRUE(frame.Graph().HasReadAccess(passSecond, srcSecond.Id));
        EXPECT_FALSE(frame.Graph().HasReadAccess(passSecond, srcFirst.Id));

        frame.Execute();
        dev->WaitForIdle();

        ASSERT_TRUE(physicalFirst.IsValid());
        ASSERT_TRUE(physicalSecond.IsValid());
        ASSERT_NE(physicalFirst.id, physicalSecond.id);
        EXPECT_EQ(slotAfterFirst.id, physicalFirst.id)
            << "first RenderRG pass must bind only its own resolved range";
        EXPECT_EQ(slotAfterSecond.id, physicalSecond.id)
            << "second RenderRG pass must bind only its own resolved range";
    }
    dev->Shutdown();
}
