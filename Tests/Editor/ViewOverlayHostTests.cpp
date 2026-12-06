// The view overlay host: a view panel publishes its viewport, the host adds one overlay layer to it
// and presents every registered overlay there, whichever came first. The Scene View's load banner
// is the first registered overlay.

#include <gtest/gtest.h>

#include "Editor/RenderPipeline/RenderPipelineStandInNotice.h"
#include "EditorContext.h"
#include "Engine/Rendering/FrameOrchestrator.h"
#include "Scene/SceneLoadProgressOverlay.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/ViewOverlay/ViewOverlayForms.h"
#include "UI/ViewOverlay/ViewOverlayHost.h"

#include "InspectorLayoutFixture.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using GameEngine::Editor::ViewOverlay;
using GameEngine::Editor::ViewOverlayCamera;
using GameEngine::Editor::ViewOverlayHost;
using GameEngine::Editor::ViewOverlayView;

namespace
{

struct Presentation
{
    ViewOverlayView View = ViewOverlayView::Scene;
    UIElement* Layer = nullptr;
    SceneViewController* Camera = nullptr;
};

class RecordingOverlay final : public ViewOverlay
{
  public:
    explicit RecordingOverlay(std::vector<Presentation>& presentations, int& updates)
        : m_Presentations(presentations), m_Updates(updates)
    {
    }
    void Present(ViewOverlayView view, UIElement& layer, const ViewOverlayCamera& camera) override
    {
        m_Presentations.push_back({view, &layer, camera ? camera() : nullptr});
    }
    void Update() override { ++m_Updates; }

  private:
    std::vector<Presentation>& m_Presentations;
    int& m_Updates;
};

std::vector<UIElement*> LayersOf(const UIElement& viewport)
{
    std::vector<UIElement*> layers;
    for (const auto& child : viewport.GetChildren())
    {
        if (child && child->HasClass("view-overlay-layer"))
            layers.push_back(child.get());
    }
    return layers;
}

UIElement* OnlyChild(const UIElement& layer)
{
    return layer.GetChildren().size() == 1 ? layer.GetChildren().front().get() : nullptr;
}

UIElement* ChildWithClass(const UIElement& layer, const char* className)
{
    for (const auto& child : layer.GetChildren())
    {
        if (child && child->HasClass(className))
            return child.get();
    }
    return nullptr;
}

// A plain element that offers forms of fixed widths, widest first, for the host's fit rule. Like the brush bar, a
// form wider than the region it is laid out in is squeezed to it, so it fits only at its whole width.
class FormsBox final : public UIElement, public Editor::ViewOverlayForms
{
  public:
    explicit FormsBox(std::vector<float> widths) : m_Widths(std::move(widths))
    {
        Style().Set(Style::MaxWidth, StyleLength::Percent(100.0f));
        auto shown = std::make_unique<UIElement>();
        m_Shown = shown.get();
        m_Shown->Style().Set(Style::MaxWidth, StyleLength::Percent(100.0f));
        AddChild(std::move(shown));
        ApplyWidth();
    }

    int GetFormCount() const override { return static_cast<int>(m_Widths.size()); }
    // Every form keeps all of what the box shows: the column holds it while any form fits there.
    int GetFormParts(int /*form*/) const override { return 1; }
    bool CanLeaveColumn(int /*form*/) const override { return true; }
    // The box's forms have fixed widths: the region does not size them.
    void SetRegionWidth(float /*width*/) override {}
    void ShowForm(int form) override
    {
        m_Form = form;
        ApplyWidth();
    }
    bool FitsWidth(float width) const override
    {
        const float laidOut = m_Shown->GetLayoutWidth();
        return laidOut >= m_Widths[static_cast<size_t>(m_Form)] - kSqueezeTolerancePx && laidOut <= width;
    }
    uint64_t GetContentVersion() const override { return m_Version; }

    // What the box shows changes width.
    void SetWidths(std::vector<float> widths)
    {
        m_Widths = std::move(widths);
        ++m_Version;
        ApplyWidth();
    }
    int GetForm() const { return m_Form; }

  private:
    void ApplyWidth()
    {
        m_Shown->Style().Set(Style::Width, StyleLength::Px(m_Widths[static_cast<size_t>(m_Form)]))
            .Set(Style::Height, StyleLength::Px(kBoxHeight));
    }

    static constexpr float kBoxHeight = 24.0f;
    static constexpr float kSqueezeTolerancePx = 0.5f;
    UIElement* m_Shown = nullptr; // the form's box
    std::vector<float> m_Widths;
    int m_Form = 0;
    uint64_t m_Version = 0;
};

// The layer's side insets (ViewOverlayLayer.css): the column is the pane less these.
constexpr float kColumnInsetsPx = 2.0f * 102.0f;
constexpr int kSettleFrames = 30;
constexpr float kFrameSeconds = 1.0f / 60.0f;
const std::vector<float> kBoxWidths = {600.0f, 450.0f, 300.0f, 150.0f};

// A pane with an overlay layer that holds one FormsBox, laid out over the editor's layer sheet.
struct BoxInPane
{
    InspectorLayoutTesting::InspectorLayoutFixture Fixture;
    ViewOverlayHost Host;
    UIElement* Viewport = nullptr;
    FormsBox* Box = nullptr;
    float Width = 1000.0f;
    std::unique_ptr<UIElement> Control; // another control of the view, added to the viewport by Build

    bool Build(std::vector<float> widths = kBoxWidths)
    {
        Fixture.ViewportW = 1400;
        Fixture.ViewportH = 800;
        Fixture.ExtraSheets = {"Assets/UI/controls/ViewOverlay/ViewOverlayLayer.css"};
        auto viewport = std::make_unique<UIElement>();
        Viewport = viewport.get();
        if (Control)
            Viewport->AddChild(std::move(Control));
        UIElement* layer = Host.PublishViewport(ViewOverlayView::Scene, *Viewport, {});
        auto box = std::make_unique<FormsBox>(std::move(widths));
        Box = box.get();
        layer->AddChild(std::move(box));
        return Fixture.Build(std::move(viewport));
    }

    // One editor frame that sets the pane's size: the host's update, then the layout.
    void Frame()
    {
        Viewport->Style().Set(Style::Width, StyleLength::Px(Width)).Set(Style::Height, StyleLength::Px(600.0f));
        IdleFrame();
    }

    // A frame in which nothing sets a style: the editor at rest.
    void IdleFrame()
    {
        Host.Update();
        Fixture.Ui->Update(kFrameSeconds, /*interactive=*/true);
    }

    // One frame at the pane's width, then the editor at rest.
    void Settle()
    {
        Frame();
        for (int frame = 0; frame < kSettleFrames; ++frame)
            IdleFrame();
    }

    bool InColumn() const { return !Box->HasClass("view-overlay-free") && !Box->HasClass("view-overlay-unfit"); }
};

// The form a host that never saw another width shows: the widest that fits the column whole.
int WidestFitting(const std::vector<float>& widths, float paneWidth)
{
    const float column = paneWidth - kColumnInsetsPx;
    for (size_t form = 0; form < widths.size(); ++form)
    {
        if (widths[form] <= column)
            return static_cast<int>(form);
    }
    return -1;
}

} // namespace

TEST(ViewOverlayHostTests, AnOverlayIsPresentedOnEveryPublishedViewportOnce)
{
    ViewOverlayHost host;
    auto sceneViewport = std::make_unique<UIElement>();
    UIElement gameViewport;
    host.PublishViewport(ViewOverlayView::Scene, *sceneViewport, {});

    std::vector<Presentation> first;
    int firstUpdates = 0;
    host.Register(std::make_unique<RecordingOverlay>(first, firstUpdates));
    ASSERT_EQ(LayersOf(*sceneViewport).size(), 1u);
    ASSERT_EQ(first.size(), 1u) << "an overlay registered after a viewport was published was not presented on it";
    EXPECT_EQ(first[0].View, ViewOverlayView::Scene);
    EXPECT_EQ(first[0].Layer, LayersOf(*sceneViewport)[0]);

    host.PublishViewport(ViewOverlayView::Game, gameViewport, {});
    host.PublishViewport(ViewOverlayView::Scene, *sceneViewport, {});
    EXPECT_EQ(LayersOf(*sceneViewport).size(), 1u) << "publishing again added a second layer";
    ASSERT_EQ(LayersOf(gameViewport).size(), 1u);
    ASSERT_EQ(first.size(), 2u) << "publishing again presented the overlay again";
    EXPECT_EQ(first[1].View, ViewOverlayView::Game);
    EXPECT_EQ(first[1].Layer, LayersOf(gameViewport)[0]);

    host.Update();
    EXPECT_EQ(firstUpdates, 1);

    // A destroyed viewport is not presented on again.
    sceneViewport.reset();
    std::vector<Presentation> second;
    int secondUpdates = 0;
    host.Register(std::make_unique<RecordingOverlay>(second, secondUpdates));
    ASSERT_EQ(second.size(), 1u);
    EXPECT_EQ(second[0].View, ViewOverlayView::Game);
}

// A positional overlay projects with the camera of the viewport its layer sits on: each layer
// hands its overlays that viewport's camera, whichever was registered first.
TEST(ViewOverlayHostTests, EachLayerHandsItsOverlaysItsViewportsCamera)
{
    // Stand-ins: the host only passes the controllers along, it never calls them.
    std::array<std::byte, 2> controllers{};
    auto* perspective = reinterpret_cast<SceneViewController*>(&controllers[0]);
    auto* front = reinterpret_cast<SceneViewController*>(&controllers[1]);

    ViewOverlayHost host;
    UIElement perspectiveViewport;
    UIElement frontViewport;
    host.PublishViewport(ViewOverlayView::Scene, perspectiveViewport, [perspective]() { return perspective; });

    std::vector<Presentation> presentations;
    int updates = 0;
    host.Register(std::make_unique<RecordingOverlay>(presentations, updates));
    host.PublishViewport(ViewOverlayView::Scene, frontViewport, [front]() { return front; });

    ASSERT_EQ(presentations.size(), 2u);
    EXPECT_EQ(presentations[0].Layer, LayersOf(perspectiveViewport)[0]);
    EXPECT_EQ(presentations[0].Camera, perspective);
    EXPECT_EQ(presentations[1].Layer, LayersOf(frontViewport)[0]);
    EXPECT_EQ(presentations[1].Camera, front);
}

TEST(ViewOverlayHostTests, TheSceneLoadBannerShowsTheProgressOnTheSceneViewOnly)
{
    uint64_t processed = 3;
    uint64_t total = 10;
    EditorContext context;
    context.SceneBuildProgress = [&](uint64_t& outProcessed, uint64_t& outTotal)
    {
        outProcessed = processed;
        outTotal = total;
        return total > 0;
    };
    ViewOverlayHost host;
    UIElement sceneViewport;
    UIElement gameViewport;
    host.Register(std::make_unique<Editor::SceneLoadProgressOverlay>(context));
    host.PublishViewport(ViewOverlayView::Scene, sceneViewport, {});
    host.PublishViewport(ViewOverlayView::Game, gameViewport, {});
    ASSERT_EQ(LayersOf(gameViewport).size(), 1u);
    EXPECT_TRUE(LayersOf(gameViewport)[0]->GetChildren().empty()) << "the load banner was put on the Game View";
    ASSERT_EQ(LayersOf(sceneViewport).size(), 1u);
    UIElement* banner = OnlyChild(*LayersOf(sceneViewport)[0]);
    ASSERT_NE(banner, nullptr);
    EXPECT_TRUE(banner->HasClass("hidden")) << "the banner shows before any update";

    host.Update();
    EXPECT_FALSE(banner->HasClass("hidden"));
    EXPECT_EQ(banner->GetTextContent(), "Loading scene... 3 / 10");

    processed = 7;
    host.Update();
    EXPECT_EQ(banner->GetTextContent(), "Loading scene... 7 / 10");

    total = 0;
    host.Update();
    EXPECT_TRUE(banner->HasClass("hidden")) << "the banner stayed up after the load";
}

// The refused-pipeline notice is on both views and hidden while no stand-in draws; its text names the
// requested pipeline, says what the stand-in leaves out, and gives the reason.
TEST(ViewOverlayHostTests, ThePipelineStandInNoticeIsOnBothViewsAndNamesTheRequestTheStandInAndTheReason)
{
    EditorContext context;
    ViewOverlayHost host;
    UIElement sceneViewport;
    UIElement gameViewport;
    host.Register(std::make_unique<Editor::RenderPipelineStandInNotice>(context));
    host.PublishViewport(ViewOverlayView::Scene, sceneViewport, {});
    host.PublishViewport(ViewOverlayView::Game, gameViewport, {});
    host.Update();
    for (UIElement* viewport : {&sceneViewport, &gameViewport})
    {
        ASSERT_EQ(LayersOf(*viewport).size(), 1u);
        UIElement* notice = ChildWithClass(*LayersOf(*viewport)[0], "render-pipeline-stand-in-notice");
        ASSERT_NE(notice, nullptr) << "the notice is missing from a view";
        EXPECT_TRUE(notice->HasClass("hidden")) << "the notice shows with no stand-in drawing";
        UIElement* waitNote = ChildWithClass(*LayersOf(*viewport)[0], "render-pipeline-waiting-note");
        ASSERT_NE(waitNote, nullptr) << "the waiting note is missing from a view's overlay layer";
        EXPECT_TRUE(waitNote->HasClass("hidden")) << "the waiting note shows with nothing waiting";
    }

    Engine::Renderer::PipelineStandIn standIn;
    standIn.RequestedPath = "RenderPipelines/ForwardPlus.rendergraph";
    standIn.StandInName = "ForwardPlus";
    standIn.Reason = "Unknown pass type 'MissionFog': no loaded scripts register it.";
    EXPECT_EQ(Editor::RenderPipelineStandInNotice::Describe(standIn),
              "'RenderPipelines/ForwardPlus.rendergraph' can't be used, so this view draws the engine's default "
              "pipeline instead. Unknown pass type 'MissionFog': no loaded scripts register it.");
    standIn.StandInName.clear();
    standIn.StandInFailure = "The engine's pipeline file is missing (RenderPipelines/ForwardPlus.rendergraph).";
    EXPECT_EQ(Editor::RenderPipelineStandInNotice::Describe(standIn),
              "'RenderPipelines/ForwardPlus.rendergraph' can't be used, and the engine's default pipeline can't "
              "stand in for it, so this view draws nothing. Unknown pass type 'MissionFog': no loaded scripts "
              "register it. The engine's pipeline file is missing (RenderPipelines/ForwardPlus.rendergraph).");

    // While the request waits for scripts, the note says what draws meanwhile and counts the seconds.
    standIn.WaitingForModules = true;
    standIn.PendingPasses = {"MissionFog"};
    standIn.StandInName.clear();
    standIn.StandInFailure.clear();
    EXPECT_EQ(Editor::RenderPipelineStandInNotice::DescribeWait(standIn, 12),
              "'RenderPipelines/ForwardPlus.rendergraph' uses a pass from the project's scripts ('MissionFog'), "
              "which are still building (12 s so far). This view draws the rest of the pipeline until then; that "
              "pass joins once the scripts are built.");
    standIn.WaitingReaders = {"FogComposite"};
    EXPECT_EQ(Editor::RenderPipelineStandInNotice::DescribeWait(standIn, 12),
              "'RenderPipelines/ForwardPlus.rendergraph' uses a pass from the project's scripts ('MissionFog'), "
              "which are still building (12 s so far); 'FogComposite' reads its output and waits with it. This view "
              "draws the rest of the pipeline until then; they join once the scripts are built.");
    standIn.PendingPasses = {"MissionFog", "MissionRain"};
    standIn.WaitingReaders.clear();
    EXPECT_EQ(Editor::RenderPipelineStandInNotice::DescribeWait(standIn, 12),
              "'RenderPipelines/ForwardPlus.rendergraph' uses passes from the project's scripts ('MissionFog', "
              "'MissionRain'), which are still building (12 s so far). This view draws the rest of the pipeline "
              "until then; they join once the scripts are built.");
    standIn.PendingPasses = {"MissionFog"};
    standIn.StandInName = "ForwardPlus";
    EXPECT_EQ(Editor::RenderPipelineStandInNotice::DescribeWait(standIn, 12),
              "'RenderPipelines/ForwardPlus.rendergraph' uses a pass from the project's scripts ('MissionFog'), "
              "which are still building (12 s so far). The pipeline's output comes from that pass, so this view "
              "draws the engine's default pipeline until then; the project's pipeline replaces it once its scripts "
              "are built.");
    standIn.StandInName.clear();
    standIn.LastVersionDraws = true;
    EXPECT_EQ(Editor::RenderPipelineStandInNotice::DescribeWait(standIn, 12),
              "'RenderPipelines/ForwardPlus.rendergraph' uses a pass from the project's scripts ('MissionFog'), "
              "which are still building (12 s so far). The pipeline's output comes from that pass, so this view "
              "keeps the pipeline's last version until then.");
}

// The host's fit rule over a plain element that offers forms. After what the element shows changes width, the host
// shows the form a fresh host shows at that width.
TEST(ViewOverlayHostTests, AfterTheContentChangesTheHostShowsTheFormAFreshHostShows)
{
    constexpr float kWidth = 620.0f;
    const std::vector<float> narrower = {400.0f, 380.0f, 200.0f, 100.0f};
    BoxInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.Width = kWidth;
    pane.Settle();
    ASSERT_EQ(pane.Box->GetForm(), WidestFitting(kBoxWidths, kWidth));
    pane.Box->SetWidths(narrower);
    pane.Settle();
    EXPECT_EQ(pane.Box->GetForm(), WidestFitting(narrower, kWidth)) << "the host kept a form of the old content";
}

// Widened from a pane no form fits, the element comes back to the column and holds one form at each width at rest.
TEST(ViewOverlayHostTests, APaneWidenedFromTheNarrowestShowsTheElementAgainAndHoldsOneFormAtRest)
{
    BoxInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.Width = 300.0f;
    pane.Settle();
    EXPECT_FALSE(pane.InColumn()) << "a column of 96 px holds a form 150 px wide";
    for (const float width : {360.0f, 520.0f, 660.0f, 820.0f})
    {
        pane.Width = width;
        pane.Settle();
        EXPECT_TRUE(pane.InColumn()) << "pane " << width;
        const int settled = pane.Box->GetForm();
        EXPECT_EQ(settled, WidestFitting(kBoxWidths, width)) << "pane " << width;
        int changes = 0;
        for (int frame = 0; frame < kSettleFrames; ++frame)
        {
            pane.IdleFrame();
            changes += pane.Box->GetForm() != settled ? 1 : 0;
        }
        EXPECT_EQ(changes, 0) << "pane " << width << ": the form changes at rest";
    }
}

// A slow widening drag, one pixel a frame with pauses, meets each form at the width a fresh host shows it.
TEST(ViewOverlayHostTests, ASlowWideningDragWithPausesShowsAtEachPauseTheFormAFreshHostShows)
{
    BoxInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.Width = 360.0f;
    pane.Settle();
    constexpr float kPauseEveryPx = 37.0f;
    float nextPause = pane.Width + kPauseEveryPx;
    while (pane.Width < 820.0f)
    {
        pane.Width += 1.0f;
        pane.Frame();
        if (pane.Width < nextPause)
            continue;
        nextPause += kPauseEveryPx;
        pane.Settle();
        EXPECT_EQ(pane.Box->GetForm(), WidestFitting(kBoxWidths, pane.Width)) << "paused at " << pane.Width;
    }
}

// Narrowed one pixel a frame, the element shows at each frame the form a fresh host shows: the host judges each
// layout with the widths of that layout.
TEST(ViewOverlayHostTests, ANarrowingDragShowsAtEachFrameTheFormAFreshHostShows)
{
    BoxInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.Width = 820.0f;
    pane.Settle();
    while (pane.Width > 360.0f)
    {
        pane.Width -= 1.0f;
        pane.Frame();
        EXPECT_EQ(pane.Box->GetForm(), WidestFitting(kBoxWidths, pane.Width)) << "narrowed to " << pane.Width;
    }
}

// Narrowed one pixel a frame beside a control that moves with the pane's right edge (the orientation gizmo), the
// element shows at each frame the form a fresh host shows: a control that moves does not send the host back through
// the forms that did not fit the column.
TEST(ViewOverlayHostTests, ANarrowingDragBesideAControlThatMovesWithThePaneShowsAtEachFrameTheFormAFreshHostShows)
{
    constexpr float kGizmoInsetPx = 14.0f;
    constexpr float kGizmoSizePx = 80.0f;
    BoxInPane pane;
    pane.Control = std::make_unique<UIElement>();
    pane.Control->Style()
        .Set(Style::Position, PositionType::Absolute)
        .Set(Style::PositionRight, StyleLength::Px(kGizmoInsetPx))
        .Set(Style::PositionTop, StyleLength::Px(kGizmoInsetPx))
        .Set(Style::Width, StyleLength::Px(kGizmoSizePx))
        .Set(Style::Height, StyleLength::Px(kGizmoSizePx));
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.Width = 820.0f;
    pane.Settle();
    while (pane.Width > 360.0f)
    {
        pane.Width -= 1.0f;
        pane.Frame();
        EXPECT_EQ(pane.Box->GetForm(), WidestFitting(kBoxWidths, pane.Width)) << "narrowed to " << pane.Width;
    }
}

// A press of any button on an overlay that takes pointer input (the notice with a button) stays on it: it never
// reaches the view under it.
TEST(ViewOverlayHostTests, APressOnAnOverlayThatTakesPointerInputNeverReachesTheView)
{
    constexpr std::array<int, 3> kMouseButtons = {0, 1, 2};
    constexpr float kNoticeHeight = 40.0f;
    BoxInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    int viewPresses = 0;
    pane.Viewport->RegisterEventHandler(kEventMouseDown, [&viewPresses](UIEvent&) { ++viewPresses; });
    auto notice = std::make_unique<UIElement>();
    notice->AddClass("view-overlay-banner");
    notice->AddClass("scene-view-action-notice");
    notice->Style().Set(Style::Height, StyleLength::Px(kNoticeHeight));
    UIElement* shown = notice.get();
    LayersOf(*pane.Viewport)[0]->AddChild(std::move(notice));
    pane.Settle();
    for (const int button : kMouseButtons)
    {
        pane.Fixture.Ui->OnMouseMove(shown->GetLayoutX() + 0.5f * shown->GetLayoutWidth(),
                                     shown->GetLayoutY() + 0.5f * shown->GetLayoutHeight());
        pane.Frame();
        pane.Fixture.Ui->OnMouseButton(button, true);
        pane.Frame();
        pane.Fixture.Ui->OnMouseButton(button, false);
        pane.Frame();
        EXPECT_EQ(viewPresses, 0) << "a press of button " << button << " on the notice reached the view";
    }
    // The view itself still takes a press.
    pane.Fixture.Ui->OnMouseMove(pane.Viewport->GetLayoutX() + 0.5f * pane.Viewport->GetLayoutWidth(),
                                 pane.Viewport->GetLayoutY() + 0.8f * pane.Viewport->GetLayoutHeight());
    pane.Frame();
    pane.Fixture.Ui->OnMouseButton(0, true);
    pane.Frame();
    pane.Fixture.Ui->OnMouseButton(0, false);
    pane.Frame();
    EXPECT_EQ(viewPresses, 1) << "the test's press does not reach the view at all";
}

// A control 7 px beside the column is inside the 8 px clearance only by the layout's 1 px rounding: the column stays
// at the top of the pane.
TEST(ViewOverlayHostTests, AControlInsideTheClearanceByTheRoundingLeavesTheColumnAtTheTop)
{
    constexpr float kPane = 1000.0f;
    constexpr float kColumnRight = kPane - 0.5f * kColumnInsetsPx;
    constexpr float kControlGapPx = 7.0f;
    constexpr float kControlSizePx = 80.0f;
    constexpr float kTopInsetPx = 14.0f;
    BoxInPane pane;
    pane.Control = std::make_unique<UIElement>();
    pane.Control->Style()
        .Set(Style::Position, PositionType::Absolute)
        .Set(Style::PositionLeft, StyleLength::Px(kColumnRight + kControlGapPx))
        .Set(Style::PositionTop, StyleLength::Px(kTopInsetPx))
        .Set(Style::Width, StyleLength::Px(kControlSizePx))
        .Set(Style::Height, StyleLength::Px(kControlSizePx));
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.Width = kPane;
    pane.Settle();
    EXPECT_TRUE(pane.InColumn());
    EXPECT_NEAR(pane.Box->GetLayoutY() - pane.Viewport->GetLayoutY(), kTopInsetPx, 0.5f)
        << "a control 7 px from the column moved the element down";
}
