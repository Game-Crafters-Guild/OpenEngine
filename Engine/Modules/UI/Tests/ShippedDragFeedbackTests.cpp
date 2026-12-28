// What a drag shows over the rows, as the editor ships it: the overlay of the UI module
// (DragDropOverlay) under the editor theme's sheets. A refused drop's reason sits under and right of
// the pointer, clear of the row under it, on an opaque plate that holds every line of the reason. A drag
// keeps both when the window gets a new root.

#include "ElementOverwrittenWhenFreed.h"
#include "IsolatedUIFixture.h"
#include "UIRgTestHarness.h"

#include "Core/ApplicationPaths.h"
#include "Mathematics/Rect.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TreeView.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UI/UIPrimitive.h"

#include <cmath>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

constexpr float kTolerance = 0.5f;
// The row under the pointer in the fixture: a strip at the height of a tree row.
constexpr float kRowTop = 100.0f;
constexpr float kRowHeight = 22.0f;
// A reason long enough to wrap to two lines at the plate's width.
constexpr const char* kLongReason =
    "A behavior has one root state. Drop the state on the root to put it under the root, or on another state.";

std::string ReadShippedSheet(const char* relative)
{
    std::ifstream in(ApplicationPaths::GetExecutableDirectory() / "Assets" / "UI" / relative, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

// A row-shaped drop target that refuses every drop with a long reason and reports its span, as a
// tree row does.
class RefusingRow : public UIElement, public UI::Interaction::IDropTarget
{
  public:
    bool AcceptsPayload(UI::Interaction::PayloadTypeId) const override { return true; }
    bool HitTestDropTarget(float x, float y, UI::Interaction::DropHit& out) const override
    {
        if (!ContainsPoint(x, y))
            return false;
        out.TargetId = 1;
        out.ItemTop = GetLayoutY();
        out.ItemBottom = GetLayoutY() + GetLayoutHeight();
        out.HasItemSpan = true;
        return true;
    }
    UI::Interaction::DropFeedback CanDrop(const UI::Interaction::DropRequest&) const override
    {
        return {false, kLongReason};
    }
    void PerformDrop(const UI::Interaction::DropRequest&) override {}
    void SetDropPreview(const UI::Interaction::DropPreviewState&) override {}
};

// The style sheets of the fixture's window.
enum class Sheets
{
    EditorTheme,
    ModuleDefaultsOnly,
};

// A window with one refusing row, with a drag of a labelled payload held over the row.
class DragOverRowFixture
{
  public:
    // False with the reason when the host has no device (a skip) or the sheets are missing (a failure).
    bool Init(Sheets sheets, std::string* skipReason, std::string* failure)
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
        {
            *skipReason = "No Vulkan device available";
            return false;
        }
        Stylesheet sheet{};
        if (sheets == Sheets::EditorTheme)
        {
            const std::string theme = ReadShippedSheet("theme/tokens.css") + "\n" + ReadShippedSheet("theme/widgets.css") +
                                      "\n" + ReadShippedSheet("theme/views.css");
            if (theme.size() < 100)
            {
                *failure = "the theme sheets are not staged next to the test exe";
                return false;
            }
            if (!UIParsing::CSSParser::ParseStylesFromString(theme, sheet))
            {
                *failure = "the theme did not parse";
                return false;
            }
        }
        m_Rg = std::make_unique<UiRgHarness>(m_Device);
        Ui = std::make_unique<UIManager>(m_Device);
        Ui->SetLayoutSizeOverride(800, 600);
        SetRootWithRow();
        if (sheets == Sheets::EditorTheme)
            Ui->AddStylesheet(std::make_shared<const Stylesheet>(sheet));
        Frames(2);
        return true;
    }

    // Gives the window a new tree with the row in it. The tree that was there is destroyed.
    void SetRootWithRow()
    {
        auto root = std::make_unique<UIElement>();
        auto row = std::make_unique<UITesting::OverwrittenWhenFreed<RefusingRow>>();
        Row = row.get();
        Row->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PositionLeft, StyleLength::Px(0.0f))
            .Set(Style::PositionTop, StyleLength::Px(kRowTop))
            .Set(Style::Width, StyleLength::Px(400.0f))
            .Set(Style::Height, StyleLength::Px(kRowHeight));
        root->AddChild(std::move(row));
        Ui->SetRoot(std::move(root));
    }

    // Starts a drag of a payload named `label` and holds the pointer at (x, y).
    void DragTo(const char* label, float x, float y)
    {
        UI::Interaction::DragPayload payload = UI::Interaction::DragPayload::Create(1);
        payload.DisplayLabel = label;
        Ui->GetDragDropManager()->BeginDrag(std::move(payload));
        HoldPointerAt(x, y);
    }

    void HoldPointerAt(float x, float y)
    {
        Ui->OnMouseMove(x, y);
        Frames(4);
    }

    void Frames(int count)
    {
        for (int i = 0; i < count; ++i)
        {
            Ui->Update(0.016f, /*interactive=*/true);
            DriveUiRender(*Ui, *m_Rg);
        }
    }

    UIElement* Find(StringId id) const { return Ui->GetRootElement()->FindById(id); }

    // First member: destroyed last, once the fixture's UIManager has released its buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    std::unique_ptr<UIManager> Ui;
    RefusingRow* Row = nullptr;

  private:
    Rendering::IDevice* m_Device = nullptr;
    std::unique_ptr<UiRgHarness> m_Rg;
};

// True when the primitive's rectangle lies inside `outer`, within `tolerance`.
bool PrimitiveInside(const UI::UIPrimitive& primitive, const Mathematics::Rect& outer, float tolerance)
{
    return primitive.X >= outer.X - tolerance && primitive.Y >= outer.Y - tolerance &&
           primitive.X + primitive.W <= outer.Right() + tolerance && primitive.Y + primitive.H <= outer.Bottom() + tolerance;
}

// The edge primitive that `row` draws: a stroke of `width` logical px in `argb` on all four sides, with no fill,
// inside the row's own box and inside its clip, so all four sides are drawn after the cut. Null when the row draws
// no such edge. Primitives and clips are in physical px, the layout times `contentScale`.
std::optional<UI::UIPrimitive> EdgeDrawnInsideRow(const UIManager& ui, const UIElement& row, uint32_t argb, float width,
                                                  float contentScale)
{
    // Clip and paint edges snap to whole pixels: a drawn side is inside its clip or a whole pixel outside it,
    // so a small tolerance tells the two apart.
    constexpr float kClipTolerance = 0.01f;
    const Mathematics::Rect rowRect{row.GetLayoutX() * contentScale, row.GetLayoutY() * contentScale,
                                    row.GetLayoutWidth() * contentScale, row.GetLayoutHeight() * contentScale};
    for (uint16_t index = 0;; ++index)
    {
        const UI::UIPrimitive* p = ui.PeekPrimitiveForTesting(row, index);
        if (!p)
            break;
        if (UI::GetMode(p->ModeAndFlags) != UI::PrimitiveMode::Rect)
            continue;
        const bool strokeOnly = (p->FillColor & 0xFF000000u) == 0u && p->BorderColor == UI::PackFromARGB(argb);
        bool allEdges = true;
        for (const float edge : p->BorderWidths)
            allEdges = allEdges && std::abs(edge - width * contentScale) < 0.01f;
        const UI::UIClipRect* clip = ui.PeekClipRectForTesting(UI::GetClipIndex(p->ModeAndFlags));
        const bool insideClip =
            !clip || PrimitiveInside(*p, {clip->Rect[0], clip->Rect[1], clip->Rect[2], clip->Rect[3]}, kClipTolerance);
        if (strokeOnly && allEdges && PrimitiveInside(*p, rowRect, kTolerance) && insideClip)
            return *p;
    }
    return std::nullopt;
}

// Two rows under one root, the tree of the edge test.
class TwoRowProvider final : public TreeChangeTrackingProvider
{
  public:
    int GetRootCount() const override { return 1; }
    TreeId GetRootId(int) const override { return 1; }
    int GetChildCount(TreeId parent) const override { return parent == 1 ? 1 : 0; }
    TreeId GetChildId(TreeId, int) const override { return 2; }
    const char* GetLabel(TreeId id) const override { return id == 1 ? "Ground" : "Sphere"; }
    bool IsExpandable(TreeId id) const override { return id == 1; }
};

// Gives the tree a ghost and a reason plate whose memory a stale pointer cannot take for live ones. The overlay
// adopts those that it finds in the tree, and adds the parts that they lack.
void AddFeedbackOverwrittenWhenFreed(UIElement& root)
{
    using Element = UITesting::OverwrittenWhenFreed<UIElement>;
    using Text = UITesting::OverwrittenWhenFreed<Label>;
    auto ghost = std::make_unique<Element>();
    ghost->SetId("ui-dnd-ghost");
    auto ghostIcon = std::make_unique<Element>();
    ghostIcon->SetId("ui-dnd-ghost-icon");
    ghost->AddChild(std::move(ghostIcon));
    auto ghostText = std::make_unique<Text>();
    ghostText->SetId("ui-dnd-ghost-text");
    ghost->AddChild(std::move(ghostText));
    root.AddChild(std::move(ghost));
    auto plate = std::make_unique<Element>();
    plate->SetId("ui-dnd-tooltip");
    auto reason = std::make_unique<Text>();
    reason->SetId("ui-dnd-tooltip-text");
    plate->AddChild(std::move(reason));
    root.AddChild(std::move(plate));
}

#define DRAG_OVER_ROW_FIXTURE(fx, sheets)                                                                              \
    DragOverRowFixture fx;                                                                                             \
    {                                                                                                                  \
        std::string skipReason;                                                                                        \
        std::string failure;                                                                                           \
        if (!fx.Init(sheets, &skipReason, &failure))                                                                   \
        {                                                                                                              \
            if (!skipReason.empty())                                                                                   \
                GTEST_SKIP() << skipReason;                                                                            \
            FAIL() << failure;                                                                                         \
        }                                                                                                              \
    }

} // namespace

// The refusal states its fix in its second line, so the plate holds both lines, covers neither the
// pointer nor the row under it, and hides the rows beneath it.
TEST(ShippedDragFeedbackTests, ARefusalReasonSitsUnderThePointerOnAPlateThatHoldsEveryLine)
{
    DRAG_OVER_ROW_FIXTURE(fixture, Sheets::EditorTheme);
    const float pointerX = 120.0f;
    const float pointerY = kRowTop + 4.0f;
    fixture.DragTo("", pointerX, pointerY);

    UIElement* plate = fixture.Find("ui-dnd-tooltip"_sid);
    auto* text = dynamic_cast<Label*>(fixture.Find("ui-dnd-tooltip-text"_sid));
    ASSERT_NE(plate, nullptr) << "no reason shown for a refused drop";
    ASSERT_NE(text, nullptr);
    EXPECT_EQ(text->GetText(), kLongReason);
    const float lineHeight = text->GetResolvedStyle().Visual.FontSize;
    ASSERT_GT(text->GetLayoutHeight(), 1.5f * lineHeight) << "the reason does not wrap; the test is vacuous";

    const float plateBottom = plate->GetLayoutY() + plate->GetLayoutHeight();
    EXPECT_LE(plate->GetLayoutY(), text->GetLayoutY() + kTolerance);
    EXPECT_LE(text->GetLayoutY() + text->GetLayoutHeight(), plateBottom + kTolerance) << "the text runs out of its plate";
    EXPECT_GE(plate->GetLayoutX(), pointerX) << "the plate covers the pointer";
    EXPECT_GE(plate->GetLayoutY(), kRowTop + kRowHeight) << "the plate covers the row under the pointer";
    EXPECT_EQ(plate->GetResolvedStyle().Visual.BackgroundColor >> 24, 0xFFu) << "the plate lets the rows show through";
    fixture.Ui->GetDragDropManager()->CancelDrag();
}

// The ghost names what the drag moves. It is opaque and sits under and right of the pointer, clear
// of the row under it, and a refusal reason sits under the ghost, not over it.
TEST(ShippedDragFeedbackTests, TheGhostIsOpaqueUnderThePointerWithTheReasonUnderIt)
{
    DRAG_OVER_ROW_FIXTURE(fixture, Sheets::EditorTheme);
    const float pointerX = 120.0f;
    const float pointerY = kRowTop + 4.0f;
    fixture.DragTo("State Patrol", pointerX, pointerY);

    UIElement* ghost = fixture.Find("ui-dnd-ghost"_sid);
    UIElement* plate = fixture.Find("ui-dnd-tooltip"_sid);
    ASSERT_NE(ghost, nullptr) << "no ghost for a labelled drag";
    ASSERT_NE(plate, nullptr);
    ASSERT_GT(ghost->GetLayoutHeight(), 0.0f);

    EXPECT_GE(ghost->GetLayoutX(), pointerX) << "the ghost covers the pointer";
    EXPECT_GE(ghost->GetLayoutY(), kRowTop + kRowHeight) << "the ghost covers the row under the pointer";
    EXPECT_FLOAT_EQ(ghost->GetResolvedStyle().Visual.Opacity, 1.0f) << "the ghost is translucent";
    EXPECT_EQ(ghost->GetResolvedStyle().Visual.BackgroundColor >> 24, 0xFFu) << "the rows show through the ghost";
    EXPECT_GE(plate->GetLayoutY(), ghost->GetLayoutY() + ghost->GetLayoutHeight() - kTolerance)
        << "the reason covers the ghost";
    fixture.Ui->GetDragDropManager()->CancelDrag();
}

// A new root destroys the old tree with the ghost, the reason's plate and the row under the pointer. The drag goes
// on in the new tree with all three.
TEST(ShippedDragFeedbackTests, ADragShowsItsGhostAndReasonInTheNewTreeAfterTheRootIsReplaced)
{
    DRAG_OVER_ROW_FIXTURE(fixture, Sheets::ModuleDefaultsOnly);
    const float pointerX = 120.0f;
    const float pointerY = kRowTop + 4.0f;
    AddFeedbackOverwrittenWhenFreed(*fixture.Ui->GetRootElement());
    fixture.DragTo("State Patrol", pointerX, pointerY);
    const UIElement::WeakRef<> oldGhost = UIElement::MakeWeakRef(fixture.Find("ui-dnd-ghost"_sid));
    const UIElement::WeakRef<> oldPlate = UIElement::MakeWeakRef(fixture.Find("ui-dnd-tooltip"_sid));
    ASSERT_EQ(fixture.Find("ui-dnd-ghost-text"_sid)->GetTextContent(), "State Patrol")
        << "the overlay did not adopt the test's ghost; the test is vacuous";
    ASSERT_EQ(fixture.Find("ui-dnd-tooltip-text"_sid)->GetTextContent(), kLongReason)
        << "the overlay did not adopt the test's plate; the test is vacuous";

    fixture.SetRootWithRow();
    ASSERT_EQ(oldGhost.Get(), nullptr) << "the old ghost outlived its tree; the test is vacuous";
    ASSERT_EQ(oldPlate.Get(), nullptr) << "the old plate outlived its tree; the test is vacuous";
    fixture.HoldPointerAt(pointerX, pointerY);

    const auto* ghostText = dynamic_cast<const Label*>(fixture.Find("ui-dnd-ghost-text"_sid));
    const auto* reasonText = dynamic_cast<const Label*>(fixture.Find("ui-dnd-tooltip-text"_sid));
    ASSERT_NE(ghostText, nullptr) << "the new tree has no ghost";
    ASSERT_NE(reasonText, nullptr) << "the new tree has no reason";
    EXPECT_EQ(ghostText->GetText(), "State Patrol");
    EXPECT_EQ(reasonText->GetText(), kLongReason);
    fixture.Ui->GetDragDropManager()->CancelDrag();
}

// A game UI with no theme gets the same overlay from the UI module's default sheet: the ghost and the
// reason on filled plates with one left edge and one radius, and the reason's plate edged in the error
// tone, so a refusal reads as one before its text is read.
TEST(ShippedDragFeedbackTests, WithoutAThemeTheGhostAndTheRefusalHavePlates)
{
    DRAG_OVER_ROW_FIXTURE(fixture, Sheets::ModuleDefaultsOnly);
    constexpr uint32_t kErrorTone = 0xFFFF6B6Bu; // --ui_color_error_text of defaults.css
    fixture.DragTo("State Patrol", 120.0f, kRowTop + 4.0f);

    UIElement* ghost = fixture.Find("ui-dnd-ghost"_sid);
    UIElement* plate = fixture.Find("ui-dnd-tooltip"_sid);
    ASSERT_NE(ghost, nullptr) << "no ghost for a labelled drag";
    ASSERT_NE(plate, nullptr) << "no reason shown for a refused drop";
    const VisualStyle& ghostLook = ghost->GetResolvedStyle().Visual;
    const VisualStyle& plateLook = plate->GetResolvedStyle().Visual;

    EXPECT_EQ(ghostLook.BackgroundColor >> 24, 0xFFu) << "the ghost has no plate without a theme";
    EXPECT_EQ(plateLook.BackgroundColor >> 24, 0xFFu) << "the reason has no plate without a theme";
    EXPECT_NEAR(plate->GetLayoutX(), ghost->GetLayoutX(), kTolerance) << "the two plates do not share a left edge";
    EXPECT_EQ(plateLook.BorderRadius, ghostLook.BorderRadius) << "the two plates have two radii";
    EXPECT_EQ(plateLook.BorderColor.Left, kErrorTone) << "the reason's plate does not read as a refusal";
    fixture.Ui->GetDragDropManager()->CancelDrag();
}

// The row a drop lands on draws all four sides of its edge inside its clip: 1 px accent for an allowed drop, 2 px
// error tone for a refused one. In each case the view's right edge falls between two device pixels, as a docked
// panel's often does. The test reads the primitive drawn after the clip, not the style.
TEST(ShippedDragFeedbackTests, TheRowADropLandsOnDrawsItsEdge)
{
    constexpr uint32_t kAccent = 0xFF4C9AFFu;    // --ui_color_accent_blue_hover of the theme
    constexpr uint32_t kErrorTone = 0xFFFF6B6Bu; // --ui_color_error_text of the theme
    constexpr TreeId kTargetRow = 2;
    constexpr const char* kTreeXml = R"(<uielement id="host"><treeview id="tree"/></uielement>)";
    struct ViewCase
    {
        const char* Name;
        float ContentScale;
        const char* Geometry;
        float NarrowedWidth; // the width the view takes after the first bind; 0 keeps it
    };
    constexpr ViewCase kCases[] = {
        {"a fractional width", 1.0f, "#tree { width: 300.25px; height: 200px; }", 0.0f},
        {"a fractional left", 1.0f, "#tree { margin-left: 4.6px; width: 300.6px; height: 200px; }", 0.0f},
        {"content scale 2", 2.0f, "#tree { width: 300.6px; height: 200px; }", 0.0f},
        {"a view that narrows", 1.0f, "#tree { margin-left: 4.6px; width: 300.95px; height: 200px; }", 300.6f},
    };
    const std::string theme = ReadShippedSheet("theme/tokens.css") + "\n" + ReadShippedSheet("theme/widgets.css") +
                              "\n" + ReadShippedSheet("theme/views.css");
    ASSERT_GT(theme.size(), 100u) << "the theme sheets are not staged next to the test exe";

    for (const ViewCase& view : kCases)
    {
        SCOPED_TRACE(view.Name);
        TwoRowProvider provider; // outlives the tree that reads it
        UITesting::IsolatedUIFixture fx;
        if (!fx.Build(view.ContentScale, kTreeXml, theme + "\n" + view.Geometry))
        {
            if (!fx.DeviceAvailable())
                GTEST_SKIP() << fx.Diagnostic();
            FAIL() << fx.Diagnostic();
        }
        auto* tree = dynamic_cast<TreeView*>(fx.Element("tree"));
        ASSERT_NE(tree, nullptr);
        tree->SetDataProvider(&provider);
        tree->SetExpanded(1, true);
        tree->RefreshFromProvider();
        fx.Settle();
        if (view.NarrowedWidth > 0.0f)
        {
            tree->Style().Set(Style::Width, StyleLength::Px(view.NarrowedWidth));
            fx.Settle();
        }
        const float viewRightPhysical = (tree->GetLayoutX() + tree->GetViewportWidth()) * view.ContentScale;
        ASSERT_NE(std::fmod(viewRightPhysical, 1.0f), 0.0f)
            << "the view ends on a whole device pixel; the case is vacuous";

        UI::Interaction::DropHit hit{};
        hit.TargetId = kTargetRow;
        hit.Location = UI::Interaction::DropLocation::OnItem;
        tree->SetDropPreview({true, /*allowed=*/true, hit, {}});
        fx.Settle();
        ASSERT_NE(tree->FindBoundRow(kTargetRow), nullptr);
        EXPECT_TRUE(EdgeDrawnInsideRow(fx.Manager(), *tree->FindBoundRow(kTargetRow), kAccent, 1.0f, view.ContentScale)
                        .has_value())
            << "the row of an allowed drop does not show a 1 px accent edge on all four sides";

        tree->SetDropPreview({true, /*allowed=*/false, hit, {}});
        fx.Settle();
        EXPECT_TRUE(
            EdgeDrawnInsideRow(fx.Manager(), *tree->FindBoundRow(kTargetRow), kErrorTone, 2.0f, view.ContentScale)
                .has_value())
            << "the row of a refused drop does not show a 2 px error edge on all four sides";
    }
}
