// The Terrain Brush bar in Scene View panes of the sizes a user can give the view, laid out by the view overlay host
// over the REAL editor sheets: the bar stays inside the host's column with whole groups in at most three lines, or
// its plate shows the brush's state; the plate keeps clear of the pane's other controls.

#include <gtest/gtest.h>

#include "Terrain/TerrainBrush/TerrainBrushBar.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"
#include "UI/ViewOverlay/ViewOverlayHost.h"

#include "InspectorLayoutFixture.h"

#include "Input/InputSystem.h"
#include "Mathematics/Rect.h"
#include "Types/StringId.h"
#include "UI/Controls/Label.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UIStyle.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine;
using GameEngine::Editor::TerrainBrushBar;
using GameEngine::Editor::ViewOverlayHost;
using GameEngine::Editor::ViewOverlayView;
using GameEngine::Editor::SceneTools::TerrainBrushMode;
using GameEngine::Editor::SceneTools::TerrainBrushSettings;
using GameEngine::Editor::SceneTools::TerrainStrokeSurface;
using Mathematics::Rect;

// The Scene View pane widths the tests lay out, from the default layout to the dock's narrowest pane.
constexpr std::array<float, 8> kPaneWidths = {1146.0f, 900.0f, 724.0f, 538.0f, 440.0f, 344.0f, 260.0f, 86.0f};
constexpr float kPaneHeight = 659.0f;
// The narrowest of those panes in which the bar, in its narrowest form, still shows: Paint with a zone in three lines.
constexpr float kNarrowestBarPane = 538.0f;
// The orientation gizmo's corner: 80 px at 14 px from the pane's top and right edges, kept clear by 8 px.
constexpr float kGizmoReachPx = 14.0f + 80.0f + 8.0f;
// The tool strip's size in the Scene View, which centers it on the pane's left edge.
constexpr float kToolStripWidth = 38.0f;
constexpr float kToolStripHeight = 285.0f;
// Enough host frames for the host to step through every form and to settle.
constexpr int kFitFrames = 40;
// A drag of the splitter changes the pane by about this much each frame, so the bar meets every width between.
constexpr float kDragStepPx = 6.0f;
constexpr float kFrameSeconds = 1.0f / 60.0f;
constexpr float kTolerancePx = 0.5f;
// The space the plate keeps from the pane's edges, and from every other control of the pane.
constexpr float kEdgeInsetPx = 14.0f;
constexpr float kClearancePx = 8.0f;

// Hidden by the bar, or by the host: no form fits, or the host has not judged the form yet.
bool Hidden(const UIElement& element)
{
    return element.HasClass("hidden") || element.HasClass("view-overlay-unfit") ||
           element.HasClass("view-overlay-unjudged");
}

// A group's vertical center: the groups of one line are centered on it.
float Center(const UIElement& group)
{
    return group.GetLayoutY() + 0.5f * group.GetLayoutHeight();
}

UIElement* FindClass(UIElement* root, const std::string& className)
{
    return InspectorLayoutTesting::FindByClass(root, className);
}

Rect BoxOf(const UIElement& element)
{
    return Rect{element.GetLayoutX(), element.GetLayoutY(), element.GetLayoutWidth(), element.GetLayoutHeight()};
}

// Every shown descendant of `element` with a box lies inside `container`'s box.
void ExpectInside(const UIElement& container, const UIElement& element, float paneWidth)
{
    for (const auto& child : element.GetChildren())
    {
        if (!child || Hidden(*child) || child->GetLayoutWidth() <= 0.0f || child->GetLayoutHeight() <= 0.0f)
            continue;
        EXPECT_GE(child->GetLayoutX(), container.GetLayoutX() - kTolerancePx)
            << "pane " << paneWidth << ": " << child->GetId() << " leaves the plate";
        EXPECT_LE(child->GetLayoutX() + child->GetLayoutWidth(),
                  container.GetLayoutX() + container.GetLayoutWidth() + kTolerancePx)
            << "pane " << paneWidth << ": a control leaves the plate";
        ExpectInside(container, *child, paneWidth);
    }
}

enum class GizmoCorner
{
    TopRight,
    TopLeft,
    BottomRight,
    BottomLeft,
};

// The pane's other controls, as the Scene View places them: the orientation gizmo in its corner, the tool strip,
// the 2D rulers and the FPS label.
struct PaneControls
{
    bool Present = false;
    GizmoCorner Corner = GizmoCorner::TopRight;
    bool Rulers = false;
    bool Fps = false;
    bool PointerPill = false; // a hover pill over the column, which follows the pointer
};

struct BarInPane
{
    InspectorLayoutTesting::InspectorLayoutFixture Fixture;
    TerrainBrushSettings Settings;
    UIElement* Viewport = nullptr;
    UIElement* Layer = nullptr;
    TerrainBrushBar* Bar = nullptr;
    std::vector<UIElement*> Controls; // the boxes the plate keeps clear of
    float Width = kPaneWidths.front();
    float Height = kPaneHeight;
    std::string Material = "Dirt";
    std::string Target = "Hand Paint (Dirt)";
    ECS::EntityHandle TargetZone{};
    TerrainStrokeSurface Surface = TerrainStrokeSurface::HandZone;
    bool BindOnBuild = true; // false: the brush is not picked until the test binds the bar

    bool Build(const PaneControls& controls = {})
    {
        Fixture.ViewportW = 1400;
        Fixture.ViewportH = 800;
        Fixture.ExtraSheets = {
            "Assets/UI/theme/widgets.css",
            "Assets/UI/theme/views.css",
            "Assets/UI/panels/SceneViewPanel.css",
            "Assets/UI/controls/SceneViewport/SceneViewport.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Button.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/FloatField.css",
            GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Dropdown.css",
            "Assets/UI/controls/ViewOverlay/ViewOverlayLayer.css",
            "Assets/UI/controls/TerrainBrushBar/TerrainBrushBar.css",
        };
        auto viewport = std::make_unique<UIElement>();
        Viewport = viewport.get();
        // The Scene View's viewport lays its children in a row, which centers the tool strip on the left edge.
        Viewport->Style().Set(Style::FlexDir, FlexDirection::Row);
        if (controls.Present)
            AddControls(controls);
        ViewOverlayHost::Get().Reset();
        Layer = ViewOverlayHost::Get().PublishViewport(ViewOverlayView::Scene, *Viewport, {});
        auto bar = std::make_unique<TerrainBrushBar>();
        Bar = bar.get();
        Layer->AddChild(std::move(bar));
        Settings.SetMode(TerrainBrushMode::Paint);
        if (BindOnBuild)
            Bar->Bind(&Settings);
        Refresh();
        return Fixture.Build(std::move(viewport));
    }

    UIElement* AddControl(std::unique_ptr<UIElement> control)
    {
        UIElement* added = control.get();
        Viewport->AddChild(std::move(control));
        return added;
    }

    void AddControls(const PaneControls& controls)
    {
        constexpr std::array<const char*, 4> kCornerClasses = {"corner-top-right", "corner-top-left",
                                                               "corner-bottom-right", "corner-bottom-left"};
        const bool top = controls.Corner == GizmoCorner::TopRight || controls.Corner == GizmoCorner::TopLeft;
        auto gizmo = std::make_unique<UIElement>();
        gizmo->AddClass("viewport-rotation-gizmo");
        gizmo->AddClass(kCornerClasses[static_cast<size_t>(controls.Corner)]);
        if (controls.Rulers)
            gizmo->AddClass("rulers-visible");
        // The gizmo moves below the FPS label in its top corner (ViewportRotationGizmo::Tick).
        if (controls.Fps && top)
            gizmo->AddClass("fps-active");
        Controls.push_back(AddControl(std::move(gizmo)));

        auto strip = std::make_unique<UIElement>();
        strip->AddClass("scene-tool-overlay");
        strip->Style().Set(Style::Width, StyleLength::Px(kToolStripWidth))
            .Set(Style::Height, StyleLength::Px(kToolStripHeight));
        Controls.push_back(AddControl(std::move(strip)));

        if (controls.Rulers)
        {
            auto rulers = std::make_unique<UIElement>();
            rulers->AddClass("scene-view-ruler-overlay");
            for (const char* band : {"scene-view-ruler-band-top", "scene-view-ruler-band-left"})
            {
                auto box = std::make_unique<UIElement>();
                box->AddClass("scene-view-ruler-band");
                box->AddClass(band);
                Controls.push_back(box.get());
                rulers->AddChild(std::move(box));
            }
            AddControl(std::move(rulers));
        }

        if (controls.Fps)
        {
            // The FPS label in the gizmo's corner when that corner is at the top, else at the top right.
            auto fps = std::make_unique<UIElement>();
            fps->AddClass("fps-counter");
            const bool left = controls.Corner == GizmoCorner::TopLeft;
            fps->Style().Set(Style::PositionTop, StyleLength::Px(14.0f));
            fps->Style().Set(left ? Style::PositionLeft : Style::PositionRight, StyleLength::Px(14.0f));
            Controls.push_back(AddControl(std::move(fps)));
        }

        if (controls.PointerPill)
        {
            // The hover pill's opt-out class: an element that follows the pointer is not a control to keep clear of.
            constexpr float kPillLeft = 300.0f;
            constexpr float kPillWidth = 300.0f;
            constexpr float kPillHeight = 30.0f;
            auto pill = std::make_unique<UIElement>();
            pill->AddClass("view-overlay-follows-pointer");
            pill->Style()
                .Set(Style::Position, PositionType::Absolute)
                .Set(Style::PositionLeft, StyleLength::Px(kPillLeft))
                .Set(Style::PositionTop, StyleLength::Px(14.0f))
                .Set(Style::Width, StyleLength::Px(kPillWidth))
                .Set(Style::Height, StyleLength::Px(kPillHeight));
            AddControl(std::move(pill));
        }
    }

    void Refresh() { Bar->Refresh(Surface, TargetZone, Target, Material); }

    // Drags the pane from its width to `paneWidth` a few pixels a frame, as a splitter drag does, then lets it settle.
    void LayOut(float paneWidth)
    {
        while (Width != paneWidth)
        {
            Width = Width > paneWidth ? std::max(Width - kDragStepPx, paneWidth) : std::min(Width + kDragStepPx, paneWidth);
            Frame();
        }
        Settle();
    }

    // One frame at the pane's width, then the editor at rest: what the plate shows after it is what a user sees once
    // nothing else changes.
    void Settle()
    {
        Frame();
        for (int frame = 0; frame < kFitFrames; ++frame)
            IdleFrame();
    }

    // A frame that sets the pane's size.
    void Frame()
    {
        Viewport->Style().Set(Style::Width, StyleLength::Px(Width)).Set(Style::Height, StyleLength::Px(Height));
        IdleFrame();
    }

    // A frame in which nothing sets a style: the editor at rest.
    void IdleFrame()
    {
        Refresh();
        ViewOverlayHost::Get().Update();
        Fixture.Ui->Update(kFrameSeconds, /*interactive=*/true);
    }

    // A layout at the pane's size with no host update before it, as the editor's live resize, a file drop and a
    // window it attaches or undocks lay out.
    void LayoutWithNoHostUpdate()
    {
        Viewport->Style().Set(Style::Width, StyleLength::Px(Width)).Set(Style::Height, StyleLength::Px(Height));
        Fixture.Ui->Update(0.0f, /*interactive=*/false);
    }

    // The plate's text while it shows the brush's state; empty while it shows the bar or hides.
    std::string StateText() const
    {
        const auto* state = dynamic_cast<const Label*>(Bar->FindById(HashStringId("terrain-brush-state")));
        if (!state || Hidden(*Bar) || Hidden(*state))
            return {};
        return state->GetText();
    }

    std::string StateTooltip() const
    {
        const auto* state = dynamic_cast<const Label*>(Bar->FindById(HashStringId("terrain-brush-state")));
        return state ? state->GetTooltip() : std::string();
    }

    ~BarInPane() { ViewOverlayHost::Get().Reset(); }
};

// A box of the view that the user can move into the column's span (the FPS label, the tool strip), relative to the
// pane: `inset` from the left edge, or from the right edge when `fromRight` is true.
UIElement* AddMovedControl(BarInPane& pane, float inset, float top, const Rect& size, bool fromRight)
{
    auto box = std::make_unique<UIElement>();
    box->Style()
        .Set(Style::Position, PositionType::Absolute)
        .Set(fromRight ? Style::PositionRight : Style::PositionLeft, StyleLength::Px(inset))
        .Set(Style::PositionTop, StyleLength::Px(top))
        .Set(Style::Width, StyleLength::Px(size.Width))
        .Set(Style::Height, StyleLength::Px(size.Height));
    return pane.AddControl(std::move(box));
}

// The lines of the plate's shown groups: the groups of one line share a center.
int LinesOf(const UIElement& plate)
{
    std::vector<float> rows;
    for (const auto& group : plate.GetChildren())
    {
        if (!group || Hidden(*group) || group->GetLayoutWidth() <= 0.0f)
            continue;
        const float center = Center(*group);
        if (std::none_of(rows.begin(), rows.end(), [center](float row) { return std::abs(row - center) <= 1.0f; }))
            rows.push_back(center);
    }
    return static_cast<int>(rows.size());
}

// How far the state line runs past the plate's padding box, in pixels; 0 or less while it lies inside.
float StateOverrun(const BarInPane& pane)
{
    const UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    const UIElement* line = pane.Bar->FindById(HashStringId("terrain-brush-state"));
    const LayoutInputs& style = plate->GetResolvedStyle().Layout;
    const float left = plate->GetLayoutX() + style.Padding.Left + style.BorderWidth.Left;
    const float right = plate->GetLayoutX() + plate->GetLayoutWidth() - style.Padding.Right - style.BorderWidth.Right;
    return std::max(left - line->GetLayoutX(), line->GetLayoutX() + line->GetLayoutWidth() - right);
}

// What the plate shows and where, relative to the pane, for a failure message.
std::string Where(const BarInPane& pane)
{
    const UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    const std::string text = pane.StateText();
    std::string where = Hidden(*pane.Bar) ? std::string("nothing")
                        : text.empty()    ? "a bar of " + std::to_string(LinesOf(*plate)) + " lines"
                                          : "\"" + text + "\"";
    where += pane.Bar->HasClass("view-overlay-free") ? " at a free place " : " in the column ";
    return where + std::to_string(static_cast<int>(plate->GetLayoutX() - pane.Viewport->GetLayoutX())) + ", " +
           std::to_string(static_cast<int>(plate->GetLayoutY() - pane.Viewport->GetLayoutY())) + " w " +
           std::to_string(static_cast<int>(plate->GetLayoutWidth()));
}

// The plate shows a whole form: a bar of at most kMaxLines lines with every control inside the plate, or a state
// line inside the plate's padding.
void ExpectWholeForm(const BarInPane& pane, const std::string& when)
{
    if (Hidden(*pane.Bar))
        return;
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    if (!pane.StateText().empty())
    {
        EXPECT_LE(StateOverrun(pane), kTolerancePx) << when << ": " << Where(pane);
        return;
    }
    EXPECT_LE(LinesOf(*plate), TerrainBrushBar::kMaxLines) << when << ": " << Where(pane);
    ExpectInside(*plate, *plate, pane.Width);
}

} // namespace

TEST(TerrainBrushBarLayout, AtEachPaneWidthTheBarFitsItsColumnWithWholeGroupsOrItsPlateShowsTheBrushState)
{
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    ASSERT_NE(plate, nullptr);
    UIElement* intoCaption = pane.Bar->FindById(HashStringId("terrain-brush-into-caption"));
    ASSERT_NE(intoCaption, nullptr);

    for (const float width : kPaneWidths)
    {
        pane.LayOut(width);
        const float paneLeft = pane.Viewport->GetLayoutX();
        const float paneTop = pane.Viewport->GetLayoutY();
        ASSERT_NEAR(pane.Viewport->GetLayoutWidth(), width, kTolerancePx) << "the pane did not lay out at " << width;
        const bool shown = !Hidden(*pane.Bar);
        const bool state = !pane.StateText().empty();
        if (!shown)
            continue;
        EXPECT_GE(plate->GetLayoutX(), paneLeft - kTolerancePx) << "pane " << width;
        EXPECT_LE(plate->GetLayoutX() + plate->GetLayoutWidth(), paneLeft + width + kTolerancePx)
            << "pane " << width << ": the plate leaves the pane";
        EXPECT_GE(plate->GetLayoutY(), paneTop - kTolerancePx) << "pane " << width;
        ExpectInside(*plate, *plate, width);
        if (width >= kNarrowestBarPane)
            EXPECT_FALSE(state) << "pane " << width << ": a pane this wide shows the state, not the bar";
        if (state)
            continue;
        // The bar's forms show in the host's column, which keeps the gizmo's reach on both sides.
        EXPECT_GE(plate->GetLayoutX(), paneLeft + kGizmoReachPx - kTolerancePx) << "pane " << width;
        EXPECT_LE(plate->GetLayoutX() + plate->GetLayoutWidth(), paneLeft + width - kGizmoReachPx + kTolerancePx)
            << "pane " << width << ": the bar reaches the orientation gizmo";
        std::vector<float> rows;
        for (const auto& group : plate->GetChildren())
        {
            if (!group || Hidden(*group))
                continue;
            bool known = false;
            for (const float row : rows)
                known = known || std::abs(row - Center(*group)) <= 1.0f;
            if (!known)
                rows.push_back(Center(*group));
        }
        EXPECT_LE(rows.size(), static_cast<size_t>(TerrainBrushBar::kMaxLines)) << "pane " << width;

        if (width == kPaneWidths.front())
            EXPECT_FALSE(Hidden(*intoCaption)) << "the default pane drops the word Into";
    }
    EXPECT_FALSE(Hidden(*pane.Bar)) << "the dock's narrowest pane hides the plate";
}

// Where no form of the bar fits, the plate reads the state the brush keys change, current after every key, and
// drops its parts with the mode last.
TEST(TerrainBrushBarLayout, WhereNoFormOfTheBarFitsThePlateReadsTheBrushStateAfterEveryKey)
{
    constexpr float kNoBarPane = 300.0f;
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.LayOut(kNoBarPane);
    EXPECT_EQ(pane.StateText(), "Paint, Dirt, 8 m, 100 %");
    const std::string tooltip = pane.StateTooltip();
    EXPECT_NE(tooltip.find("Paint, Dirt, radius 8 m, opacity 100 %"), std::string::npos) << tooltip;
    EXPECT_NE(tooltip.find("Widen the Scene View to show the brush bar"), std::string::npos) << tooltip;
    EXPECT_NE(tooltip.find("The 1, 2 and 3 keys set the mode. The [ and ] keys set the radius. The - and = keys set "
                           "the opacity."),
              std::string::npos)
        << tooltip;

    struct KeyStep
    {
        char Key;
        const char* Text;
    };
    constexpr std::array<KeyStep, 7> kSteps = {{
        {TerrainBrushSettings::kSmallerKey, "Paint, Dirt, 7 m, 100 %"},
        {TerrainBrushSettings::kLargerKey, "Paint, Dirt, 8 m, 100 %"},
        {TerrainBrushSettings::kWeakerKey, "Paint, Dirt, 8 m, 90 %"},
        {TerrainBrushSettings::kStrongerKey, "Paint, Dirt, 8 m, 100 %"},
        {TerrainBrushSettings::kRaiseKey, "Raise, 8 m, 6 m/s"},
        {TerrainBrushSettings::kLowerKey, "Lower, 8 m, 6 m/s"},
        {TerrainBrushSettings::kPaintKey, "Paint, Dirt, 8 m, 100 %"},
    }};
    for (const KeyStep& step : kSteps)
    {
        ASSERT_TRUE(pane.Settings.ApplyKey(static_cast<uint32_t>(step.Key), TerrainStrokeSurface::HandZone));
        pane.Target = pane.Settings.IsSculpt() ? "Hand Sculpt" : "Hand Paint (Dirt)";
        pane.Settle();
        EXPECT_EQ(pane.StateText(), step.Text) << "after the key " << step.Key;
    }
    pane.Settings.ApplyKey(static_cast<uint32_t>(TerrainBrushSettings::kRaiseKey), TerrainStrokeSurface::HandZone);
    pane.Target = "Hand Sculpt";
    pane.Settle();
    EXPECT_NE(pane.StateTooltip().find("Raise, radius 8 m, strength 6 m/s"), std::string::npos)
        << pane.StateTooltip();
    EXPECT_NE(pane.StateTooltip().find("The - and = keys set the strength."), std::string::npos)
        << pane.StateTooltip();

    // Narrowed until not even the free place holds the whole state, it drops the size, then the material, then the
    // opacity.
    ASSERT_TRUE(pane.Settings.ApplyKey(static_cast<uint32_t>(TerrainBrushSettings::kPaintKey),
                                       TerrainStrokeSurface::HandZone));
    pane.Target = "Hand Paint (Dirt)";
    constexpr float kNarrowestSweptPane = 60.0f;
    std::vector<std::string> seen;
    for (float width = kNoBarPane; width >= kNarrowestSweptPane; width -= 2.0f)
    {
        pane.LayOut(width);
        const std::string text = pane.StateText();
        if (!text.empty() && (seen.empty() || seen.back() != text))
            seen.push_back(text);
    }
    const std::vector<std::string> dropped = {"Paint, Dirt, 8 m, 100 %", "Paint, Dirt, 100 %", "Paint, 100 %",
                                              "Paint"};
    ASSERT_GE(seen.size(), dropped.size());
    EXPECT_TRUE(std::equal(dropped.begin(), dropped.end(), seen.begin()))
        << "the plate showed, narrowing: " << seen[0] << " | " << seen[1] << " | " << seen[2] << " | " << seen[3];
}

// In a pane of any height, with the gizmo in any corner and the rulers and the FPS label on or off, the plate shows
// inside the pane and keeps 8 px from every other control.
TEST(TerrainBrushBarLayout, ThePlateKeepsClearOfThePanesOtherControlsAtEachHeightAndGizmoCorner)
{
    constexpr std::array<float, 4> kHeights = {300.0f, 400.0f, 545.0f, 659.0f};
    constexpr std::array<float, 3> kWidths = {344.0f, 260.0f, 86.0f};
    constexpr std::array<GizmoCorner, 4> kCorners = {GizmoCorner::TopRight, GizmoCorner::TopLeft,
                                                    GizmoCorner::BottomRight, GizmoCorner::BottomLeft};
    InspectorLayoutTesting::EditorSheets sheets;
    for (const GizmoCorner corner : kCorners)
    {
        for (const bool rulers : {false, true})
        {
            for (const bool fps : {false, true})
            {
                BarInPane pane;
                pane.Fixture.ReuseSheets = &sheets;
                if (!pane.Build({true, corner, rulers, fps}))
                    GTEST_SKIP() << pane.Fixture.Diagnostic;
                UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
                ASSERT_NE(plate, nullptr);
                for (const float height : kHeights)
                {
                    pane.Height = height;
                    for (const float width : kWidths)
                    {
                        pane.LayOut(width);
                        const std::string where = "pane " + std::to_string(static_cast<int>(width)) + " x " +
                                                  std::to_string(static_cast<int>(height)) + ", corner " +
                                                  std::to_string(static_cast<int>(corner)) + (rulers ? ", rulers" : "") +
                                                  (fps ? ", FPS" : "");
                        if (width >= 260.0f)
                            EXPECT_FALSE(Hidden(*pane.Bar)) << where << ": the plate hides";
                        if (Hidden(*pane.Bar))
                            continue;
                        const Rect box = BoxOf(*plate);
                        const Rect paneBox = BoxOf(*pane.Viewport);
                        ExpectInside(*plate, *plate, width);
                        EXPECT_GE(box.X, paneBox.X - kTolerancePx) << where;
                        EXPECT_GE(box.Y, paneBox.Y - kTolerancePx) << where;
                        EXPECT_LE(box.Right(), paneBox.Right() + kTolerancePx) << where;
                        EXPECT_LE(box.Bottom(), paneBox.Bottom() + kTolerancePx) << where;
                        for (const UIElement* control : pane.Controls)
                        {
                            const Rect other = BoxOf(*control).Inflated(kClearancePx - kTolerancePx);
                            EXPECT_FALSE(box.Overlaps(other))
                                << where << ": the plate at " << box.X - paneBox.X << ", " << box.Y - paneBox.Y
                                << " meets a control at " << other.X - paneBox.X << ", " << other.Y - paneBox.Y;
                        }
                    }
                }
            }
        }
    }
}

// A pane that narrows from the default width to 344 px in one frame (a dock or maximize change), with nothing laid out
// after it but what the host asks for, ends on the form that fits: the host's search does not stop with the layout's
// passes.
TEST(TerrainBrushBarLayout, APaneNarrowedInOneFrameEndsOnTheFormThatFitsWithNoFurtherLayout)
{
    constexpr float kNarrowPane = 344.0f;
    constexpr int kIdleFrames = 30;
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.LayOut(kPaneWidths.front());
    ASSERT_TRUE(pane.StateText().empty()) << "the default pane shows the state, not the bar";
    pane.Width = kNarrowPane;
    pane.Frame();
    for (int frame = 0; frame < kIdleFrames; ++frame)
        pane.IdleFrame();
    EXPECT_EQ(pane.StateText(), "Paint, Dirt, 8 m, 100 %") << "the search stopped on an unjudged form";
}

namespace
{
// How many parts of the brush's state the plate shows: all four in a bar form, else the parts of the state line.
int PartsShown(const BarInPane& pane)
{
    if (Hidden(*pane.Bar))
        return -1;
    const std::string text = pane.StateText();
    if (text.empty())
        return 4;
    if (text == "Brush")
        return 0;
    return static_cast<int>(std::count(text.begin(), text.end(), ',')) + 1;
}

// Narrows the pane from `widest` to the dock's narrowest pane, 2 px at a time, and expects at each width: no more
// parts than a wider pane showed, the plate no higher than in a wider pane, and a state plate as wide as its line.
void ExpectNarrowingNeverShowsMoreParts(BarInPane& pane, float widest)
{
    constexpr float kNarrowestPane = 86.0f;
    constexpr float kStepPx = 2.0f;
    // A plate with the state line alone is as wide as the line and its padding (7 px a side).
    constexpr float kStateChromePx = 14.0f;
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    const UIElement* state = pane.Bar->FindById(HashStringId("terrain-brush-state"));
    int previousParts = 4;
    float previousTop = 0.0f;
    for (float width = widest; width >= kNarrowestPane; width -= kStepPx)
    {
        pane.LayOut(width);
        const int parts = PartsShown(pane);
        EXPECT_LE(parts, previousParts) << "pane " << width << " shows more parts than a wider pane";
        previousParts = parts;
        if (parts < 0)
            continue;
        const float top = plate->GetLayoutY() - pane.Viewport->GetLayoutY();
        EXPECT_GE(top, previousTop - kTolerancePx)
            << "pane " << width << ": the plate moved up as the pane narrowed: " << Where(pane);
        previousTop = top;
        if (!pane.StateText().empty())
            EXPECT_LE(plate->GetLayoutWidth(), state->GetLayoutWidth() + kStateChromePx + 1.0f)
                << "pane " << width << ": the plate is wider than its state line";
    }
}
} // namespace

// Narrowed from 600 px to the dock's narrowest pane among the Scene View's controls, the plate shows at each width the
// most parts it can show, and no narrower pane shows more: the free place takes over from the column before the plate
// drops a part. At 259 px the whole state shows.
TEST(TerrainBrushBarLayout, NarrowedAmongTheViewsControlsThePlateNeverShowsMorePartsInANarrowerPane)
{
    constexpr float kWidestPane = 600.0f;
    BarInPane pane;
    if (!pane.Build({true, GizmoCorner::TopRight, false, false}))
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    ExpectNarrowingNeverShowsMoreParts(pane, kWidestPane);
    for (const float width : {300.0f, 259.0f, 240.0f})
    {
        pane.LayOut(width);
        EXPECT_EQ(pane.StateText(), "Paint, Dirt, 8 m, 100 %") << "pane " << width;
    }
}

// A hover pill over the column follows the pointer: the column stays where it is, at the top of the pane.
TEST(TerrainBrushBarLayout, AHoverPillOverTheColumnLeavesTheBarAtTheTop)
{
    BarInPane pane;
    if (!pane.Build({true, GizmoCorner::TopRight, false, false, true}))
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    ASSERT_NE(plate, nullptr);
    pane.LayOut(kPaneWidths.front());
    EXPECT_TRUE(pane.StateText().empty()) << "the default pane shows the state, not the bar";
    EXPECT_NEAR(plate->GetLayoutY() - pane.Viewport->GetLayoutY(), 14.0f, 1.0f) << "the bar moved below the pill";
    EXPECT_GE(plate->GetLayoutX() - pane.Viewport->GetLayoutX(), kGizmoReachPx - kTolerancePx)
        << "the bar left the column";
}

namespace
{
// The plate's padding and border: 10 px and 1 px a side (TerrainBrushBar.css).
constexpr float kPlateChromePx = 22.0f;

// The width in pixels of the plate's widest line of groups; `lines` takes the number of lines.
float WidestLine(const UIElement& plate, int& lines)
{
    float widest = 0.0f;
    float lineLeft = 0.0f;
    float lineRight = 0.0f;
    float lineCenter = -1.0f;
    lines = 0;
    for (const auto& group : plate.GetChildren())
    {
        if (!group || Hidden(*group) || group->GetLayoutWidth() <= 0.0f)
            continue;
        if (lineCenter < 0.0f || std::abs(Center(*group) - lineCenter) > 1.0f)
        {
            widest = std::max(widest, lineRight - lineLeft);
            lineCenter = Center(*group);
            lineLeft = group->GetLayoutX();
            ++lines;
        }
        lineRight = group->GetLayoutX() + group->GetLayoutWidth();
    }
    return std::max(widest, lineRight - lineLeft);
}
} // namespace

// A bar form on more than one line is as wide as its widest line, so no empty plate covers the view; after the pane
// widens it takes the room again.
TEST(TerrainBrushBarLayout, AWrappedBarIsAsWideAsItsWidestLine)
{
    constexpr float kWrappedPane = 1146.0f;
    constexpr float kWiderPane = 1400.0f;
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    ASSERT_NE(plate, nullptr);
    for (const float width : {kWrappedPane, kWiderPane, kWrappedPane})
    {
        pane.LayOut(width);
        ASSERT_TRUE(pane.StateText().empty()) << "pane " << width << " shows the state, not the bar";
        int lines = 0;
        const float widest = WidestLine(*plate, lines);
        if (width == kWiderPane)
            EXPECT_EQ(lines, 1) << "the widened pane keeps the bar on the lines of the narrower one";
        if (lines < 2)
            continue;
        EXPECT_LE(plate->GetLayoutWidth(), widest + kPlateChromePx + 1.0f)
            << "pane " << width << ": the plate is wider than its widest line, " << lines << " lines";
    }
}

// A bar on one line is as wide as its line: after the brush reaches a planet from a Paint bar on two lines, the plate
// keeps no width of the Paint bar, and it is as wide as on a planet where the brush was never in Paint.
TEST(TerrainBrushBarLayout, ABarOnOneLineIsAsWideAsItsLineAfterTheBrushReachesAPlanet)
{
    constexpr float kPane = 1146.0f;
    float freshWidth = 0.0f;
    {
        BarInPane fresh;
        fresh.Surface = TerrainStrokeSurface::Planet;
        if (!fresh.Build())
            GTEST_SKIP() << fresh.Fixture.Diagnostic;
        fresh.Settings.SetMode(TerrainBrushMode::Raise);
        fresh.LayOut(kPane);
        freshWidth = FindClass(fresh.Bar, "terrain-brush-bar")->GetLayoutWidth();
    }
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    pane.LayOut(kPane);
    int lines = 0;
    WidestLine(*plate, lines);
    ASSERT_EQ(lines, 2) << "the Paint bar at " << kPane << " px is not on two lines: " << Where(pane);
    pane.Settings.SetMode(TerrainBrushMode::Raise);
    pane.Surface = TerrainStrokeSurface::Planet;
    pane.Settle();
    const float widest = WidestLine(*plate, lines);
    ASSERT_EQ(lines, 1) << Where(pane);
    EXPECT_LE(plate->GetLayoutWidth(), widest + kPlateChromePx + 1.0f) << "the plate is wider than its line";
    EXPECT_NEAR(plate->GetLayoutWidth(), freshWidth, 1.0f) << "the plate is not as wide as a fresh planet bar";
}

namespace
{
// The mouse buttons as UIManager::OnMouseButton numbers them.
constexpr std::array<int, 3> kMouseButtons = {0, 1, 2};

// Presses and releases `button` at `x`, `y`, a frame for each step.
void PressAt(BarInPane& pane, float x, float y, int button = 0)
{
    pane.Fixture.Ui->OnMouseMove(x, y);
    pane.IdleFrame();
    pane.Fixture.Ui->OnMouseButton(button, true);
    pane.IdleFrame();
    pane.Fixture.Ui->OnMouseButton(button, false);
    pane.IdleFrame();
}
} // namespace

// A press of any button on the plate, the bar's or the state line's, stays on it: it never reaches the view under it,
// where the left button would start a stroke and the others a camera move.
TEST(TerrainBrushBarLayout, APressOnThePlateNeverReachesTheViewUnderIt)
{
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    int viewPresses = 0;
    pane.Viewport->RegisterEventHandler(kEventMouseDown, [&viewPresses](UIEvent&) { ++viewPresses; });
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    ASSERT_NE(plate, nullptr);
    UIElement* state = pane.Bar->FindById(HashStringId("terrain-brush-state"));
    ASSERT_NE(state, nullptr);

    pane.LayOut(300.0f);
    ASSERT_FALSE(pane.StateText().empty()) << "a 300 px pane shows the bar, not the state";
    for (const int button : kMouseButtons)
    {
        PressAt(pane, state->GetLayoutX() + 0.5f * state->GetLayoutWidth(),
                state->GetLayoutY() + 0.5f * state->GetLayoutHeight(), button);
        EXPECT_EQ(viewPresses, 0) << "a press of button " << button << " on the state line reached the view";
    }

    pane.LayOut(kPaneWidths.front());
    ASSERT_TRUE(pane.StateText().empty());
    for (const int button : kMouseButtons)
    {
        // The plate's own background: its top left corner, inside its padding, with no control under it.
        PressAt(pane, plate->GetLayoutX() + 3.0f, plate->GetLayoutY() + 3.0f, button);
        EXPECT_EQ(viewPresses, 0) << "a press of button " << button << " on the bar's plate reached the view";
    }

    // The view itself still takes a press.
    PressAt(pane, pane.Viewport->GetLayoutX() + 0.5f * pane.Viewport->GetLayoutWidth(),
            pane.Viewport->GetLayoutY() + 0.8f * pane.Viewport->GetLayoutHeight());
    EXPECT_EQ(viewPresses, 1) << "the test's press does not reach the view at all";
}

// A move or a click on the plate stays on it: the view under it, whose tool aims the brush's ring with each move and
// each release, never gets them, so a click on the target list does not move the ring or the target the list names.
TEST(TerrainBrushBarLayout, AMoveOrAClickOnThePlateNeverReachesTheViewUnderIt)
{
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    ASSERT_NE(plate, nullptr);
    UIElement* target = pane.Bar->FindById(HashStringId("terrain-brush-target"));
    ASSERT_NE(target, nullptr);
    ASSERT_GT(target->GetLayoutWidth(), 0.0f);
    // The plate counts what reaches it, so a zero at the view is a stop and not a move that never came.
    int plateMoves = 0;
    int plateReleases = 0;
    int viewMoves = 0;
    int viewReleases = 0;
    plate->RegisterEventHandler(kEventMouseMove, [&plateMoves](UIEvent&) { ++plateMoves; });
    plate->RegisterEventHandler(kEventMouseUp, [&plateReleases](UIEvent&) { ++plateReleases; });
    pane.Viewport->RegisterEventHandler(kEventMouseMove, [&viewMoves](UIEvent&) { ++viewMoves; });
    pane.Viewport->RegisterEventHandler(kEventMouseUp, [&viewReleases](UIEvent&) { ++viewReleases; });

    PressAt(pane, target->GetLayoutX() + 0.5f * target->GetLayoutWidth(),
            target->GetLayoutY() + 0.5f * target->GetLayoutHeight());
    ASSERT_GE(plateMoves, 1) << "the test's move does not reach the plate";
    ASSERT_GE(plateReleases, 1) << "the test's release does not reach the plate";
    EXPECT_EQ(viewMoves, 0) << "a move on the target list reached the view";
    EXPECT_EQ(viewReleases, 0) << "a release on the target list reached the view";
}

// A press in the view that the pointer carries onto the plate still ends in the view: the view captures its press,
// as ViewOverlayHost::PublishViewport asks, so its release does not pass the layer, which stops releases.
TEST(TerrainBrushBarLayout, APressInTheViewReleasedOnThePlateEndsInTheView)
{
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    UIElement* viewport = pane.Viewport;
    int viewPresses = 0;
    int viewReleases = 0;
    viewport->RegisterEventHandler(kEventMouseDown, [viewport, &viewPresses](UIEvent& event) {
        ++viewPresses;
        event.Capture(viewport);
    });
    viewport->RegisterEventHandler(kEventMouseUp, [&viewReleases](UIEvent&) { ++viewReleases; });
    UIElement* target = pane.Bar->FindById(HashStringId("terrain-brush-target"));
    ASSERT_NE(target, nullptr);
    pane.LayOut(kPaneWidths.front());
    ASSERT_TRUE(pane.StateText().empty()) << "the default pane shows the state line, not the bar";

    pane.Fixture.Ui->OnMouseMove(viewport->GetLayoutX() + 0.5f * viewport->GetLayoutWidth(),
                                 viewport->GetLayoutY() + 0.8f * viewport->GetLayoutHeight());
    pane.IdleFrame();
    pane.Fixture.Ui->OnMouseButton(0, true);
    pane.IdleFrame();
    ASSERT_EQ(viewPresses, 1) << "the test's press does not reach the view";
    pane.Fixture.Ui->OnMouseMove(target->GetLayoutX() + 0.5f * target->GetLayoutWidth(),
                                 target->GetLayoutY() + 0.5f * target->GetLayoutHeight());
    pane.IdleFrame();
    pane.Fixture.Ui->OnMouseButton(0, false);
    pane.IdleFrame();
    EXPECT_EQ(viewReleases, 1) << "the release of a stroke that ended on the plate did not reach the view";
}

// A modifier's name too long for the target list loses letters before its number, never the number, which is all
// that tells two modifiers of one material apart; the tooltip holds the whole name.
TEST(TerrainBrushBarLayout, ALongModifierNameKeepsItsNumberInEveryBarForm)
{
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    const std::string longName = "Hand Paint (Weathered Cobblestone Path Moss) (2)";
    const ECS::EntityHandleRun run{9u, 1u};
    const std::vector<TerrainBrushBar::Modifier> modifiers{{ECS::EntityHandle(31u, 1), longName}};
    pane.Bar->SetModifiers(modifiers, run);
    pane.Settings.PinZone(ECS::EntityHandle(31u, 1), run);
    pane.TargetZone = ECS::EntityHandle(31u, 1);
    pane.Target = longName;
    auto* list = dynamic_cast<Dropdown*>(pane.Bar->FindById(HashStringId("terrain-brush-target")));
    ASSERT_NE(list, nullptr);

    for (const float width : {kPaneWidths.front(), kNarrowestBarPane})
    {
        pane.LayOut(width);
        ASSERT_TRUE(pane.StateText().empty()) << "pane " << width << " shows the state line, not the bar";
        pane.IdleFrame();
        const std::string header = list->GetHeaderLabel()->GetText();
        EXPECT_TRUE(header.ends_with(" (2)")) << "pane " << width << ": the header lost the number: " << header;
        EXPECT_NE(header, longName) << "pane " << width << ": the whole name fits, so the test shows nothing";
        EXPECT_LE(list->WidthForLabel(header), list->GetLayoutWidth() + 0.5f) << "pane " << width << ": " << header;
        EXPECT_NE(list->GetTooltip().find(longName), std::string::npos) << "the tooltip lost the whole name";
    }
}

// On a planet the target list is off and as wide as its text, "Planet", which it shows whole in every frame.
TEST(TerrainBrushBarLayout, OnAPlanetTheTargetListShowsPlanetWhole)
{
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    auto* list = dynamic_cast<Dropdown*>(pane.Bar->FindById(HashStringId("terrain-brush-target")));
    ASSERT_NE(list, nullptr);
    pane.Settings.SetMode(TerrainBrushMode::Raise);
    pane.Surface = TerrainStrokeSurface::Planet;
    pane.Target.clear();
    pane.LayOut(kPaneWidths.front());
    for (int frame = 0; frame < 4; ++frame)
        pane.IdleFrame();
    EXPECT_EQ(list->GetHeaderLabel()->GetText(), "Planet");
    EXPECT_GE(list->GetLayoutWidth() + 0.5f, list->WidthForLabel("Planet")) << "the list is narrower than its text";

    // The planet of a subscene that keeps no stroke.
    pane.Surface = TerrainStrokeSurface::SubscenePlanet;
    for (int frame = 0; frame < 4; ++frame)
        pane.IdleFrame();
    EXPECT_EQ(list->GetHeaderLabel()->GetText(), "Nothing here");
    EXPECT_GE(list->GetLayoutWidth() + 0.5f, list->WidthForLabel("Nothing here"));
}

// After a click on the plate the brush keys still reach the view: with the pointer on the plate and with the pointer
// back over the view.
TEST(TerrainBrushBarLayout, AfterAClickOnThePlateTheBrushKeysStillReachTheView)
{
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.Viewport->SetId("scene-view-pane");
    pane.Viewport->SetFocusable(true);
    int viewKeys = 0;
    pane.Viewport->RegisterEventHandler(kEventKeyDown, [&viewKeys](UIEvent&) { ++viewKeys; });
    pane.LayOut(300.0f);
    UIElement* state = pane.Bar->FindById(HashStringId("terrain-brush-state"));
    ASSERT_FALSE(pane.StateText().empty()) << "a 300 px pane shows the bar, not the state";
    const float viewX = pane.Viewport->GetLayoutX() + 0.5f * pane.Viewport->GetLayoutWidth();
    const float viewY = pane.Viewport->GetLayoutY() + 0.8f * pane.Viewport->GetLayoutHeight();
    // The user works in the view, then clicks the plate.
    PressAt(pane, viewX, viewY);
    PressAt(pane, state->GetLayoutX() + 0.5f * state->GetLayoutWidth(),
            state->GetLayoutY() + 0.5f * state->GetLayoutHeight());

    pane.Fixture.Ui->OnKey(static_cast<int>(TerrainBrushSettings::kLargerKey), Input::kKeyActionPress, 0);
    EXPECT_EQ(viewKeys, 1) << "a brush key with the pointer on the plate did not reach the view";
    pane.Fixture.Ui->OnMouseMove(viewX, viewY);
    pane.IdleFrame();
    pane.Fixture.Ui->OnKey(static_cast<int>(TerrainBrushSettings::kSmallerKey), Input::kKeyActionPress, 0);
    EXPECT_EQ(viewKeys, 2) << "a brush key with the pointer back over the view did not reach the view";
}

// The plate with the 2D rulers on (the default in a 2D view): at the default pane width the bar shows, below the top
// band by the clearance.
TEST(TerrainBrushBarLayout, WithTheRulersTheDefaultPaneShowsTheBarBelowTheTopBand)
{
    BarInPane pane;
    if (!pane.Build({true, GizmoCorner::TopRight, true, false}))
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    const UIElement* band = FindClass(pane.Viewport, "scene-view-ruler-band-top");
    ASSERT_NE(band, nullptr);
    pane.LayOut(kPaneWidths.front());
    EXPECT_TRUE(pane.StateText().empty() && !Hidden(*pane.Bar)) << "the rulers hide the bar: " << Where(pane);
    EXPECT_GE(plate->GetLayoutY(), band->GetLayoutY() + band->GetLayoutHeight() + kClearancePx - kTolerancePx)
        << Where(pane);
}

// A control in a top corner that meets the column's span (the FPS label, 100 by 28 px): at the default pane width
// the bar shows, below the control by the clearance.
TEST(TerrainBrushBarLayout, WithAControlInATopCornerTheDefaultPaneShowsTheBarBelowIt)
{
    constexpr float kFpsLabelWidth = 100.0f;
    constexpr float kFpsLabelHeight = 28.0f;
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    const UIElement* label = AddMovedControl(pane, kEdgeInsetPx, kEdgeInsetPx,
                                             Rect{0.0f, 0.0f, kFpsLabelWidth, kFpsLabelHeight}, true);
    pane.LayOut(kPaneWidths.front());
    EXPECT_TRUE(pane.StateText().empty() && !Hidden(*pane.Bar)) << "the label hides the bar: " << Where(pane);
    EXPECT_FALSE(BoxOf(*plate).Overlaps(BoxOf(*label).Inflated(kClearancePx - kTolerancePx))) << Where(pane);
}

// Narrowed with the rulers on from the default pane to the dock's narrowest pane, the plate never shows more parts in
// a narrower pane, never moves up, and a state plate is as wide as its line. The default pane shows the bar, so where
// the plate shows the state, a wider pane shows the bar.
TEST(TerrainBrushBarLayout, NarrowedWithTheRulersFromTheDefaultPaneThePlateNeverShowsMorePartsInANarrowerPane)
{
    BarInPane pane;
    if (!pane.Build({true, GizmoCorner::TopRight, true, false}))
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.LayOut(kPaneWidths.front());
    ASSERT_TRUE(pane.StateText().empty() && !Hidden(*pane.Bar)) << "the default pane hides the bar: " << Where(pane);
    ExpectNarrowingNeverShowsMoreParts(pane, kPaneWidths.front());
}

// A control the user moved into the column's span below the top (a 100 by 24 px box centered in the pane): the bar
// shows below it by the clearance, at each depth from 20 to 60 px, and stays there over idle frames.
TEST(TerrainBrushBarLayout, AControlInTheColumnsSpanBelowTheTopKeepsTheBarClearOfIt)
{
    constexpr float kControlWidth = 100.0f;
    constexpr float kControlHeight = 24.0f;
    constexpr int kIdleFrames = 20;
    for (const float top : {20.0f, 30.0f, 40.0f, 50.0f, 60.0f})
    {
        BarInPane pane;
        if (!pane.Build())
            GTEST_SKIP() << pane.Fixture.Diagnostic;
        UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
        const UIElement* control =
            AddMovedControl(pane, 0.5f * (kPaneWidths.front() - kControlWidth), top,
                            Rect{0.0f, 0.0f, kControlWidth, kControlHeight}, false);
        pane.LayOut(kPaneWidths.front());
        const std::string settled = Where(pane);
        EXPECT_TRUE(pane.StateText().empty() && !Hidden(*pane.Bar)) << "control at " << top << ": " << settled;
        EXPECT_FALSE(BoxOf(*plate).Overlaps(BoxOf(*control).Inflated(kClearancePx - kTolerancePx)))
            << "control at " << top << ": " << settled;
        for (int frame = 0; frame < kIdleFrames; ++frame)
            pane.IdleFrame();
        EXPECT_EQ(Where(pane), settled) << "control at " << top << ": the plate moved at rest";
    }
}

// A state line in a column narrower than the line and the plate's padding is not shown there: at each width the line
// lies inside the plate's padding. Raise, laid out fresh at 300 px, shows its line at a free place.
TEST(TerrainBrushBarLayout, TheStateLineAlwaysLiesInsideThePlatesPadding)
{
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    for (const float width : {440.0f, 328.0f, 324.0f, 318.0f})
    {
        pane.LayOut(width);
        ASSERT_FALSE(pane.StateText().empty()) << "pane " << width << ": " << Where(pane);
        EXPECT_LE(StateOverrun(pane), kTolerancePx) << "pane " << width << ": " << Where(pane);
    }

    BarInPane raise;
    if (!raise.Build())
        GTEST_SKIP() << raise.Fixture.Diagnostic;
    raise.Settings.SetMode(TerrainBrushMode::Raise);
    raise.Target = "Hand Sculpt";
    raise.Width = 300.0f;
    raise.Settle();
    EXPECT_TRUE(raise.Bar->HasClass("view-overlay-free")) << "Raise at 300 px: " << Where(raise);
    EXPECT_LE(StateOverrun(raise), kTolerancePx) << "Raise at 300 px: " << Where(raise);
}

// Wherever the bar shows, its radius and strength carry their units, so a narrower pane never tells less than the
// state line of a pane a little narrower: "8 m, 100 %".
TEST(TerrainBrushBarLayout, WhereverTheBarShowsItsFieldsCarryTheirUnits)
{
    constexpr float kWidestPane = 600.0f;
    constexpr float kNarrowestPane = 440.0f;
    constexpr float kStepPx = 2.0f;
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    const UIElement* sizeUnit = pane.Bar->FindById(HashStringId("terrain-brush-size-unit"));
    const UIElement* strengthUnit = pane.Bar->FindById(HashStringId("terrain-brush-strength-unit"));
    ASSERT_TRUE(sizeUnit && strengthUnit);
    for (float width = kWidestPane; width >= kNarrowestPane; width -= kStepPx)
    {
        pane.LayOut(width);
        if (Hidden(*pane.Bar) || !pane.StateText().empty())
            continue;
        EXPECT_FALSE(Hidden(*sizeUnit) || Hidden(*strengthUnit)) << "pane " << width << ": " << Where(pane);
    }
}

// A pane laid out fresh at 226 px, with no wider width before it: the column is narrower than any group of the bar,
// and the plate shows the state line, not a bar the plate squeezes.
TEST(TerrainBrushBarLayout, AFreshPaneNarrowerThanAnyGroupShowsTheStateLine)
{
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.Width = 226.0f;
    pane.Settle();
    EXPECT_FALSE(pane.StateText().empty()) << Where(pane);
}

namespace
{
// Applies `key` and reads the plate at each of the frames that follow, against where it settles.
void ExpectEachFrameAfterTheKeyShowsWhereThePlateSettles(BarInPane& pane, char key, const std::string& when)
{
    constexpr int kFramesAfterKey = 12;
    ASSERT_TRUE(pane.Settings.ApplyKey(static_cast<uint32_t>(key), TerrainStrokeSurface::HandZone));
    pane.Target = pane.Settings.IsSculpt() ? "Hand Sculpt" : "Hand Paint (Dirt)";
    std::vector<std::string> frames;
    for (int frame = 0; frame < kFramesAfterKey; ++frame)
    {
        pane.IdleFrame();
        frames.push_back(Where(pane));
    }
    pane.Settle();
    const std::string settled = Where(pane);
    for (size_t frame = 0; frame < frames.size(); ++frame)
        EXPECT_EQ(frames[frame], settled) << when << ", the key " << key << ", frame " << frame;
}
} // namespace

// After a brush key in a pane too narrow for the bar, every frame shows the state line where it settles: no bar form
// and no other place shows for a frame. In the column at 400 px, at a free place at 300 px, and at 330 px, where the
// Raise line fits the column and the Paint line does not.
TEST(TerrainBrushBarLayout, ABrushKeyInANarrowPaneNeverShowsAnotherFormForAFrame)
{
    constexpr std::array<char, 5> kKeys = {TerrainBrushSettings::kLargerKey, TerrainBrushSettings::kSmallerKey,
                                           TerrainBrushSettings::kWeakerKey, TerrainBrushSettings::kRaiseKey,
                                           TerrainBrushSettings::kPaintKey};
    for (const float width : {400.0f, 330.0f, 300.0f})
    {
        BarInPane pane;
        if (!pane.Build())
            GTEST_SKIP() << pane.Fixture.Diagnostic;
        pane.LayOut(width);
        ASSERT_FALSE(pane.StateText().empty()) << "pane " << width << ": " << Where(pane);
        for (const char key : kKeys)
            ExpectEachFrameAfterTheKeyShowsWhereThePlateSettles(pane, key,
                                                                "pane " + std::to_string(static_cast<int>(width)));
    }
}

// After a mode key the plate stays where it is while the new line fits there: at 330 px the Paint line is at a free
// place, and the Raise line, which fits the column too, stays at that place.
TEST(TerrainBrushBarLayout, AfterAModeKeyThePlateStaysWhereItIsWhileTheNewLineFitsThere)
{
    constexpr float kPane = 330.0f;
    BarInPane pane;
    if (!pane.Build())
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.LayOut(kPane);
    ASSERT_TRUE(pane.Bar->HasClass("view-overlay-free")) << "the Paint line is not at a free place: " << Where(pane);
    const UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
    const float left = plate->GetLayoutX();
    const float top = plate->GetLayoutY();
    for (const char key : {TerrainBrushSettings::kRaiseKey, TerrainBrushSettings::kPaintKey,
                           TerrainBrushSettings::kLowerKey})
    {
        ASSERT_TRUE(pane.Settings.ApplyKey(static_cast<uint32_t>(key), TerrainStrokeSurface::HandZone));
        pane.Target = pane.Settings.IsSculpt() ? "Hand Sculpt" : "Hand Paint (Dirt)";
        pane.Settle();
        EXPECT_TRUE(pane.Bar->HasClass("view-overlay-free")) << "after the key " << key << ": " << Where(pane);
        EXPECT_NEAR(plate->GetLayoutX(), left, kTolerancePx) << "after the key " << key << ": " << Where(pane);
        EXPECT_NEAR(plate->GetLayoutY(), top, kTolerancePx) << "after the key " << key << ": " << Where(pane);
    }
}

// A splitter drag changes the pane by 10 px a frame, and the gizmo moves with the pane's right edge: at every frame,
// narrowing from 600 to 200 px and widening back, the plate shows a whole form.
TEST(TerrainBrushBarLayout, AtEveryFrameOfASplitterDragThePlateShowsAWholeForm)
{
    constexpr float kWidePane = 600.0f;
    constexpr float kNarrowPane = 200.0f;
    constexpr float kStepPx = 10.0f;
    BarInPane pane;
    if (!pane.Build({true, GizmoCorner::TopRight, false, false}))
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.LayOut(kWidePane);
    for (float width = kWidePane - kStepPx; width >= kNarrowPane; width -= kStepPx)
    {
        pane.Width = width;
        pane.Frame();
        ExpectWholeForm(pane, "narrowing, pane " + std::to_string(static_cast<int>(width)));
    }
    for (float width = kNarrowPane + kStepPx; width <= kWidePane; width += kStepPx)
    {
        pane.Width = width;
        pane.Frame();
        ExpectWholeForm(pane, "widening, pane " + std::to_string(static_cast<int>(width)));
    }
}

namespace
{
// The bar has five forms before the state line, and the host climbs one form a frame: a pane widened from the state
// line shows the bar's widest form that fits at most this many frames after the frame that widened it.
constexpr int kFramesToClimb = 6;
// Frames after a change of the pane in which nothing else changes: the editor at rest.
constexpr int kRestFrames = 40;

// Where a host that never showed another width shows the plate in a pane `paneWidth` px wide; empty when the fixture
// cannot build.
std::string WhereAFreshHostShows(float paneWidth, const PaneControls& controls)
{
    BarInPane fresh;
    if (!fresh.Build(controls))
        return {};
    fresh.Width = paneWidth;
    fresh.Settle();
    return Where(fresh);
}
} // namespace

// A pane widened in one frame from 300 px (a neighbor panel closes, the window is maximized), with nothing else after
// it: the plate shows the form a fresh host shows within kFramesToClimb frames, and every frame on the way shows a
// whole form.
TEST(TerrainBrushBarLayout, APaneWidenedInOneFrameShowsTheFormAFreshHostShowsAtRest)
{
    const PaneControls controls{true, GizmoCorner::TopRight, false, false};
    for (const float to : {440.0f, 724.0f, 1146.0f})
    {
        const std::string fresh = WhereAFreshHostShows(to, controls);
        BarInPane pane;
        if (fresh.empty() || !pane.Build(controls))
            GTEST_SKIP() << pane.Fixture.Diagnostic;
        pane.LayOut(300.0f);
        pane.Width = to;
        pane.Frame();
        const std::string when = "300 -> " + std::to_string(static_cast<int>(to));
        std::string frames = Where(pane);
        int reached = frames == fresh ? 0 : -1;
        for (int frame = 1; frame <= kRestFrames; ++frame)
        {
            pane.IdleFrame();
            ExpectWholeForm(pane, when + ", frame " + std::to_string(frame));
            EXPECT_FALSE(Hidden(*pane.Bar)) << when << ", frame " << frame << ": the plate disappears";
            frames += " | " + Where(pane);
            if (reached < 0 && Where(pane) == fresh)
                reached = frame;
        }
        EXPECT_EQ(Where(pane), fresh) << when << ": " << frames;
        EXPECT_GE(reached, 0) << when;
        EXPECT_LE(reached, kFramesToClimb) << when << ": " << frames;
    }
}

// Layouts with no host update before them (the editor's live resize, a file drop, a window it attaches or undocks)
// keep a whole form, and only the first of them may try a wider one: the layouts after it show what it shows. The
// next editor frames climb.
TEST(TerrainBrushBarLayout, LayoutsWithNoHostUpdateTryAWiderFormOnlyInTheFirstAndTheNextFramesClimb)
{
    constexpr int kLayouts = 5;
    const PaneControls controls{true, GizmoCorner::TopRight, false, false};
    const std::string fresh = WhereAFreshHostShows(1146.0f, controls);
    BarInPane pane;
    if (fresh.empty() || !pane.Build(controls))
        GTEST_SKIP() << pane.Fixture.Diagnostic;
    pane.LayOut(300.0f);
    ASSERT_FALSE(pane.StateText().empty()) << Where(pane);
    pane.Width = 1146.0f;
    std::string first;
    for (int layout = 0; layout < kLayouts; ++layout)
    {
        pane.LayoutWithNoHostUpdate();
        ExpectWholeForm(pane, "layout " + std::to_string(layout) + " with no host update");
        if (layout == 0)
            first = Where(pane);
        EXPECT_EQ(Where(pane), first) << "layout " << layout;
    }
    for (int frame = 0; frame <= kFramesToClimb; ++frame)
        pane.IdleFrame();
    EXPECT_EQ(Where(pane), fresh);
}

namespace
{
// The steps of one splitter frame across a boundary of the bar's forms and places, from and to a pane width in px:
// the state line moves from the free place at the top to the one below the gizmo; the bar steps to a narrower form;
// the bar becomes the state line in the column; the state line leaves the column.
struct PaneStep
{
    float From = 0.0f;
    float To = 0.0f;
};
constexpr std::array<PaneStep, 4> kBoundarySteps = {{{250.0f, 241.0f}, {588.0f, 580.0f}, {490.0f, 481.0f},
                                                    {340.0f, 331.0f}}};
} // namespace

// One splitter step across a boundary, then the editor at rest: from the step's own frame on, the plate shows where it
// settles, so no frame shows a place the host judged but did not apply, and every frame keeps the gizmo's clearance.
TEST(TerrainBrushBarLayout, AStepAcrossABoundaryShowsWhereThePlateSettlesFromTheStepsFrame)
{
    const PaneControls controls{true, GizmoCorner::TopRight, false, false};
    for (const PaneStep& step : kBoundarySteps)
    {
        BarInPane pane;
        if (!pane.Build(controls))
            GTEST_SKIP() << pane.Fixture.Diagnostic;
        pane.LayOut(step.From);
        pane.Width = step.To;
        pane.Frame();
        const UIElement* plate = FindClass(pane.Bar, "terrain-brush-bar");
        const std::string when =
            std::to_string(static_cast<int>(step.From)) + " -> " + std::to_string(static_cast<int>(step.To));
        std::vector<std::string> frames;
        for (int frame = 0; frame < kRestFrames; ++frame)
        {
            if (frame > 0)
                pane.IdleFrame();
            frames.push_back(Where(pane));
            const bool clear =
                Hidden(*pane.Bar) ||
                !BoxOf(*plate).Inflated(kClearancePx - kTolerancePx).Overlaps(BoxOf(*pane.Controls.front()));
            EXPECT_TRUE(clear) << when << ", frame " << frame << ": " << frames.back();
        }
        for (std::size_t frame = 0; frame < frames.size(); ++frame)
            EXPECT_EQ(frames[frame], frames.back()) << when << ", frame " << frame;
    }
}

namespace
{
// Picks the brush and reads the frames after the pick: each shows a whole form or nothing. The first frame may show
// nothing while the host judges the forms; from the second frame on, the plate shows where it settles.
void ExpectThePickShowsNoUnjudgedForm(BarInPane& pane, const std::string& settled, const std::string& when)
{
    constexpr int kFramesAfterPick = 6;
    constexpr int kFirstFrameShown = 1;
    pane.Bar->Bind(&pane.Settings);
    for (int frame = 0; frame < kFramesAfterPick; ++frame)
    {
        pane.IdleFrame();
        const std::string at = when + ", frame " + std::to_string(frame) + " after the pick";
        ExpectWholeForm(pane, at);
        if (frame >= kFirstFrameShown)
            EXPECT_EQ(Where(pane), settled) << at;
    }
}
} // namespace

// The brush picked in a narrow pane shows no form that the host has not judged, at any frame, so no form runs past
// its plate: the first pick in the pane and a later pick alike.
TEST(TerrainBrushBarLayout, PickingTheBrushInANarrowPaneShowsNoUnjudgedFormAtAnyFrame)
{
    const PaneControls controls{true, GizmoCorner::TopRight, false, false};
    for (const float width : {300.0f, 440.0f, 600.0f})
    {
        const std::string paneName = "pane " + std::to_string(static_cast<int>(width));
        const std::string fresh = WhereAFreshHostShows(width, controls);
        {
            // The first pick: the bar was never bound in this pane.
            BarInPane pane;
            pane.BindOnBuild = false;
            if (fresh.empty() || !pane.Build(controls))
                GTEST_SKIP() << pane.Fixture.Diagnostic;
            pane.Width = width;
            pane.Settle();
            ExpectThePickShowsNoUnjudgedForm(pane, fresh, paneName + ", the first pick");
        }
        BarInPane pane;
        if (!pane.Build(controls))
            GTEST_SKIP() << pane.Fixture.Diagnostic;
        pane.LayOut(width);
        const std::string settled = Where(pane);
        pane.Bar->Bind(nullptr);
        pane.Settle();
        ExpectThePickShowsNoUnjudgedForm(pane, settled, paneName + ", a later pick");
    }
}
