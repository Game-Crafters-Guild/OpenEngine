// Toolbar drag-drop container matching, across the repeated Setup the toolbar performs.
//
// SceneViewToolbar::OnPostLayout calls ToolbarDragDrop::Setup on every layout pass, by
// design: UXML mounts buttons late, and a button that appears after the first pass still
// needs drag handlers. That makes Setup a per-frame path, so it resolves its containers by
// precomputed class id and reads the caller's config through the object rather than copying
// it into each handler's captures.
//
// What these arms hold down is the behaviour that refactor must not change: a button is
// draggable exactly when its parent is one of the registered containers, and that stays true
// after Setup has re-run. The membership test is the part that moved — from a per-handler
// copy of the config to m_Containers' ClassId — so it is the part worth pinning.
//
// "The drag armed" is observed through the ghost element: the mouse-move handler creates the
// drag ghost and insertion indicator under the ghost root once the pointer passes the drag
// threshold, and creates nothing at all for a button it never armed on.

#include "UI/ToolbarDragDrop.h"
#include "UI/Controls/Button.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/ResolvedStyle.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIStyle.h"
#include "UI/UiContext.h"
#include "UI/UiDispatcher.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::Button;
using GameEngine::DisplayMode;
using GameEngine::UIElement;
using GameEngine::operator""_sid;
using GameEngine::UIEvent;
using GameEngine::UILayoutAccess;
using GameEngine::Editor::ToolbarDragDrop;

namespace
{
constexpr const char* kRegisteredContainerClass = "sceneview-toolbar-right";
constexpr const char* kRegisteredSettingsKey = "ui.sceneview.toolbar.order";
constexpr const char* kStrangerContainerClass = "some-other-toolbar";

const std::vector<ToolbarDragDrop::ContainerConfig>& Containers()
{
    static const std::vector<ToolbarDragDrop::ContainerConfig> kConfig = {
        {kRegisteredContainerClass, kRegisteredSettingsKey},
    };
    return kConfig;
}

// Root
//  |- container(kRegisteredContainerClass) -- RegisteredButton
//  |- container(kStrangerContainerClass)   -- StrangerButton
//
// The root doubles as the ghost root, which is what the production wiring does (the ghost
// belongs above everything, so it goes on the global UI root).
struct ToolbarTree
{
    std::unique_ptr<UIElement> Root = std::make_unique<UIElement>();
    Button* RegisteredButton = nullptr;
    Button* StrangerButton = nullptr;

    ToolbarTree()
    {
        RegisteredButton = AddContainerWithButton(kRegisteredContainerClass, "RegisteredButton");
        StrangerButton = AddContainerWithButton(kStrangerContainerClass, "StrangerButton");
    }

    size_t GhostRootChildCount() const { return Root->GetChildren().size(); }

  private:
    Button* AddContainerWithButton(const char* containerClass, const char* buttonId)
    {
        auto container = std::make_unique<UIElement>();
        container->AddClass(containerClass);

        auto button = std::make_unique<Button>();
        button->SetId(buttonId);
        Button* raw = button.get();
        container->AddChild(std::move(button));

        Root->AddChild(std::move(container));
        return raw;
    }
};

// Press, then move far enough to cross the 5px drag threshold. Returns nothing: the
// observable is what appeared under the ghost root.
void PressAndDrag(Button* button)
{
    UIEvent down{};
    down.Id = GameEngine::kEventMouseDown;
    down.Button = 0;
    down.X = 0.0f;
    down.Y = 0.0f;
    down.Target = button;
    down.CurrentTarget = button;
    button->DispatchEvent(down);

    UIEvent move{};
    move.Id = GameEngine::kEventMouseMove;
    move.Button = 0;
    move.X = 80.0f;
    move.Y = 40.0f;
    move.Target = button;
    move.CurrentTarget = button;
    button->DispatchEvent(move);
}
} // namespace

// The baseline the other arms are read against: a button inside a registered container arms
// the drag, and the ghost proves it.
TEST(ToolbarDragDropSetupTests, ButtonInRegisteredContainerArmsTheDrag)
{
    ToolbarTree tree;
    ToolbarDragDrop dragDrop;
    dragDrop.Setup(tree.Root.get(), Containers(), tree.Root.get());

    const size_t before = tree.GhostRootChildCount();
    PressAndDrag(tree.RegisteredButton);

    EXPECT_GT(tree.GhostRootChildCount(), before)
        << "a button in a registered container never armed the drag — container matching is broken";

    UIElement* ghost = tree.Root->FindById("toolbar-drag-ghost"_sid);
    ASSERT_NE(ghost, nullptr);
    EXPECT_TRUE(ghost->HasClass("drag-ghost"));
    EXPECT_TRUE(ghost->HasClass("toolbar-drag-ghost"));
}

// The negative control for the same matching rule. Without this, an arm that matched
// *every* container would pass the test above for the wrong reason.
TEST(ToolbarDragDropSetupTests, ButtonOutsideRegisteredContainersDoesNotArm)
{
    ToolbarTree tree;
    ToolbarDragDrop dragDrop;
    dragDrop.Setup(tree.Root.get(), Containers(), tree.Root.get());

    const size_t before = tree.GhostRootChildCount();
    PressAndDrag(tree.StrangerButton);

    EXPECT_EQ(tree.GhostRootChildCount(), before)
        << "a button outside every registered container armed the drag";
}

// The per-frame path. Setup re-runs on every layout pass, so the config it matches against
// has to survive re-resolution — this is the arm that fails if the container ids or settings
// keys are lost when the rows are reused instead of rebuilt.
TEST(ToolbarDragDropSetupTests, MatchingSurvivesRepeatedSetup)
{
    ToolbarTree tree;
    ToolbarDragDrop dragDrop;
    for (int pass = 0; pass < 5; ++pass)
        dragDrop.Setup(tree.Root.get(), Containers(), tree.Root.get());

    const size_t before = tree.GhostRootChildCount();
    PressAndDrag(tree.RegisteredButton);

    EXPECT_GT(tree.GhostRootChildCount(), before)
        << "container matching stopped working after Setup re-ran";
}

// A button that mounts after the first pass is the reason Setup re-runs at all. It must be
// picked up, and it must be matched against the same container rules.
TEST(ToolbarDragDropSetupTests, LateMountedButtonIsArmedByALaterSetup)
{
    ToolbarTree tree;
    ToolbarDragDrop dragDrop;
    dragDrop.Setup(tree.Root.get(), Containers(), tree.Root.get());

    // Mount a second button into the registered container, as async UXML would.
    UIElement* registeredContainer = tree.RegisteredButton->GetParent();
    ASSERT_NE(registeredContainer, nullptr);
    auto lateButton = std::make_unique<Button>();
    lateButton->SetId("LateButton");
    Button* late = lateButton.get();
    registeredContainer->AddChild(std::move(lateButton));

    dragDrop.Setup(tree.Root.get(), Containers(), tree.Root.get());

    const size_t before = tree.GhostRootChildCount();
    PressAndDrag(late);

    EXPECT_GT(tree.GhostRootChildCount(), before)
        << "a button that mounted after the first Setup never got drag handlers";
}

// The top toolbar hugs its icons so the gaps between them are not menu space, then names
// the stretched section as the drop zone so a drag can still land in the empty bar.
// Hit-testing the hugging container would silently drop that second property: the pointer
// is over empty bar, the drop misses, and the insertion indicator stays hidden.
namespace
{
constexpr const char* kIconRunClass = "toolbar-icons-left";
constexpr const char* kSectionClass = "top-toolbar-left";
constexpr const char* kTopToolbarSettingsKey = "ui.toolbar.left.v3.order";

// Section (400x32) owns the empty bar; the icon run (80x32) hugs the button.
// A pointer at x=200 is inside the section and outside the icon run.
struct HuggingIconTree
{
    std::unique_ptr<UIElement> Root = std::make_unique<UIElement>();
    Button* IconButton = nullptr;
    UIElement* IconRun = nullptr;
    UIElement* Section = nullptr;

    HuggingIconTree()
    {
        auto section = std::make_unique<UIElement>();
        section->AddClass(kSectionClass);
        Section = section.get();

        auto iconRun = std::make_unique<UIElement>();
        iconRun->AddClass(kIconRunClass);
        IconRun = iconRun.get();

        auto button = std::make_unique<Button>();
        button->SetId("TopToolbarLeft1");
        IconButton = button.get();
        iconRun->AddChild(std::move(button));
        section->AddChild(std::move(iconRun));
        Root->AddChild(std::move(section));

        UILayoutAccess::SetLastLayoutRect(*Section, 0.0f, 0.0f, 400.0f, 32.0f);
        UILayoutAccess::SetLastLayoutRect(*IconRun, 0.0f, 0.0f, 80.0f, 32.0f);
        UILayoutAccess::SetLastLayoutRect(*IconButton, 0.0f, 0.0f, 32.0f, 32.0f);
    }
};

void PressAndDragTo(Button* button, float x, float y)
{
    UIEvent down{};
    down.Id = GameEngine::kEventMouseDown;
    down.Button = 0;
    down.X = 16.0f;
    down.Y = 16.0f;
    down.Target = button;
    down.CurrentTarget = button;
    button->DispatchEvent(down);

    UIEvent move{};
    move.Id = GameEngine::kEventMouseMove;
    move.Button = 0;
    move.X = x;
    move.Y = y;
    move.Target = button;
    move.CurrentTarget = button;
    button->DispatchEvent(move);
}

DisplayMode IndicatorDisplay(UIElement* root)
{
    UIElement* indicator = root->FindById("toolbar-insertion-indicator"_sid);
    if (!indicator)
        return DisplayMode::None;
    return indicator->Style().Get(GameEngine::Style::Display).value_or(DisplayMode::None);
}
} // namespace

TEST(ToolbarDragDropSetupTests, DropZoneCssClassAcceptsADropOutsideTheHuggingContainer)
{
    HuggingIconTree tree;
    ToolbarDragDrop dragDrop;
    const std::vector<ToolbarDragDrop::ContainerConfig> config = {
        {kIconRunClass, kTopToolbarSettingsKey, kSectionClass},
    };
    dragDrop.Setup(tree.Root.get(), config, tree.Root.get());

    PressAndDragTo(tree.IconButton, 200.0f, 16.0f);

    EXPECT_EQ(IndicatorDisplay(tree.Root.get()), DisplayMode::Block)
        << "a pointer in the section's empty bar never hit the drop zone — drops would "
           "only land on the hugging icon run";
}

TEST(ToolbarDragDropSetupTests, HuggingContainerIsTheHitBoxWhenNoDropZoneIsNamed)
{
    HuggingIconTree tree;
    ToolbarDragDrop dragDrop;
    const std::vector<ToolbarDragDrop::ContainerConfig> config = {
        {kIconRunClass, kTopToolbarSettingsKey},
    };
    dragDrop.Setup(tree.Root.get(), config, tree.Root.get());

    PressAndDragTo(tree.IconButton, 200.0f, 16.0f);

    EXPECT_EQ(IndicatorDisplay(tree.Root.get()), DisplayMode::None)
        << "a pointer outside the hugging container still hit a drop — the unnamed "
           "drop-zone fallback is not the container itself";
}

// A .uxml hot reload can destroy a registered container and mount a replacement with the
// same class between two Setup passes. Until the next Setup, a drag must not read the
// destroyed container; after it, the replacement is the drop target.
namespace
{
constexpr const char* kSourceClass = "anim-toolbar-edit";
constexpr const char* kTargetClass = "anim-toolbar-view";

std::unique_ptr<UIElement> MakeTargetContainer()
{
    auto target = std::make_unique<UIElement>();
    target->AddClass(kTargetClass);
    UILayoutAccess::SetLastLayoutRect(*target, 200.0f, 0.0f, 100.0f, 32.0f);
    return target;
}

void Release(Button* button)
{
    UIEvent up{};
    up.Id = GameEngine::kEventMouseUp;
    up.Button = 0;
    up.Target = button;
    up.CurrentTarget = button;
    button->DispatchEvent(up);
}
} // namespace

TEST(ToolbarDragDropSetupTests, ReplacedContainerIsNotReadAndTheNextSetupUsesItsReplacement)
{
    auto root = std::make_unique<UIElement>();
    auto source = std::make_unique<UIElement>();
    source->AddClass(kSourceClass);
    auto button = std::make_unique<Button>();
    button->SetId("SourceButton");
    Button* dragged = button.get();
    source->AddChild(std::move(button));
    UILayoutAccess::SetLastLayoutRect(*source, 0.0f, 0.0f, 80.0f, 32.0f);
    UILayoutAccess::SetLastLayoutRect(*dragged, 0.0f, 0.0f, 32.0f, 32.0f);
    root->AddChild(std::move(source));
    auto first = MakeTargetContainer();
    UIElement* destroyed = first.get();
    root->AddChild(std::move(first));

    ToolbarDragDrop dragDrop;
    const std::vector<ToolbarDragDrop::ContainerConfig> config = {
        {kSourceClass, "ui.test.toolbar.source.order"},
        {kTargetClass, "ui.test.toolbar.target.order"},
    };
    dragDrop.Setup(root.get(), config, root.get());

    root->RemoveChild(destroyed);
    root->AddChild(MakeTargetContainer());

    PressAndDragTo(dragged, 250.0f, 16.0f);
    EXPECT_EQ(IndicatorDisplay(root.get()), DisplayMode::None)
        << "the drag hit-tested the destroyed container instead of skipping it";
    Release(dragged);

    dragDrop.Setup(root.get(), config, root.get());
    PressAndDragTo(dragged, 250.0f, 16.0f);
    EXPECT_EQ(IndicatorDisplay(root.get()), DisplayMode::Block)
        << "the next Setup did not resolve the replacement container";
}

// The drop is posted on mouse-up and runs later. A hot reload that destroys the target
// container or the dragged button in between, or a teardown of the toolbar that owns the
// drag-drop, must cancel the drop rather than act through the destroyed object; the button
// stays where it was.
namespace
{
// Root -- source(kSourceClass) -- SourceButton
//      -- target(kTargetClass), empty, at x 200-300
//
// Drag() takes SourceButton over the target and releases it, which posts the drop to the
// dispatcher the fixture installs; nothing moves until Drain().
struct PostedDropTree
{
    GameEngine::UI::UiDispatcher Dispatcher;
    GameEngine::UI::UiContextScope Scope{&Dispatcher, nullptr};
    std::unique_ptr<UIElement> Root = std::make_unique<UIElement>();
    UIElement* Source = nullptr;
    UIElement* Target = nullptr;
    Button* Dragged = nullptr;
    std::unique_ptr<ToolbarDragDrop> DragDrop = std::make_unique<ToolbarDragDrop>();

    PostedDropTree()
    {
        auto source = std::make_unique<UIElement>();
        source->AddClass(kSourceClass);
        Source = source.get();
        auto button = std::make_unique<Button>();
        button->SetId("SourceButton");
        Dragged = button.get();
        source->AddChild(std::move(button));
        UILayoutAccess::SetLastLayoutRect(*Source, 0.0f, 0.0f, 80.0f, 32.0f);
        UILayoutAccess::SetLastLayoutRect(*Dragged, 0.0f, 0.0f, 32.0f, 32.0f);
        Root->AddChild(std::move(source));
        auto target = MakeTargetContainer();
        Target = target.get();
        Root->AddChild(std::move(target));

        static const std::vector<ToolbarDragDrop::ContainerConfig> kConfig = {
            {kSourceClass, "ui.test.toolbar.source.order"},
            {kTargetClass, "ui.test.toolbar.target.order"},
        };
        DragDrop->Setup(Root.get(), kConfig, Root.get());
    }

    // False when the drag never reached the target, so no drop was posted.
    bool Drag()
    {
        PressAndDragTo(Dragged, 250.0f, 16.0f);
        const bool overTarget = IndicatorDisplay(Root.get()) == DisplayMode::Block;
        Release(Dragged);
        return overTarget;
    }
};
} // namespace

TEST(ToolbarDragDropSetupTests, PostedDropIsCancelledWhenItsTargetContainerIsDestroyed)
{
    PostedDropTree tree;
    ASSERT_TRUE(tree.Drag()) << "the drag never reached the target container, so no drop is posted";

    tree.Root->RemoveChild(tree.Target);
    tree.Dispatcher.Drain();

    ASSERT_EQ(tree.Source->GetChildren().size(), 1u)
        << "the posted drop moved the button into the destroyed container";
    EXPECT_EQ(tree.Source->GetChildren()[0].get(), tree.Dragged);
}

// The reload replaces the dragged button with a new one in the same container. The drop
// was for the destroyed button, so the replacement must stay put.
TEST(ToolbarDragDropSetupTests, PostedDropIsCancelledWhenItsButtonIsDestroyed)
{
    PostedDropTree tree;
    ASSERT_TRUE(tree.Drag()) << "the drag never reached the target container, so no drop is posted";

    tree.Source->RemoveChild(tree.Dragged);
    auto replacement = std::make_unique<Button>();
    replacement->SetId("SourceButton");
    UIElement* const replacementButton = replacement.get();
    tree.Source->AddChild(std::move(replacement));
    tree.Dispatcher.Drain();

    EXPECT_TRUE(tree.Target->GetChildren().empty())
        << "the posted drop moved a button other than the one that was dragged";
    ASSERT_EQ(tree.Source->GetChildren().size(), 1u);
    EXPECT_EQ(tree.Source->GetChildren()[0].get(), replacementButton);
}

TEST(ToolbarDragDropSetupTests, PostedDropIsCancelledWhenTheDragDropIsDestroyed)
{
    PostedDropTree tree;
    ASSERT_TRUE(tree.Drag()) << "the drag never reached the target container, so no drop is posted";

    tree.DragDrop.reset();
    tree.Dispatcher.Drain();

    EXPECT_TRUE(tree.Target->GetChildren().empty())
        << "the posted drop ran after the drag-drop that posted it was destroyed";
}

// Reset returns a container to the authored order LoadButtonOrder snapshotted. A .uxml hot
// reload that replaces the container mounts a new authored order, and Reset must return to
// that one, not to the order of the container it replaced.
namespace
{
constexpr const char* kResetClass = "anim-toolbar-snap";

std::unique_ptr<UIElement> MakeResetContainer(const char* firstId, const char* secondId)
{
    auto container = std::make_unique<UIElement>();
    container->AddClass(kResetClass);
    for (const char* id : {firstId, secondId})
    {
        auto button = std::make_unique<Button>();
        button->SetId(id);
        container->AddChild(std::move(button));
    }
    return container;
}

std::vector<std::string> ChildIds(const UIElement* container)
{
    std::vector<std::string> ids;
    for (const auto& child : container->GetChildren())
        ids.push_back(child->GetId());
    return ids;
}
} // namespace

TEST(ToolbarDragDropSetupTests, ResetReturnsTheAuthoredOrderOfAReplacementContainer)
{
    auto root = std::make_unique<UIElement>();
    auto first = MakeResetContainer("A", "B");
    UIElement* replaced = first.get();
    root->AddChild(std::move(first));

    ToolbarDragDrop dragDrop;
    // A key no preferences file carries, so LoadButtonOrder applies no saved order and
    // ResetButtonOrder has nothing to remove or save.
    const std::vector<ToolbarDragDrop::ContainerConfig> config = {
        {kResetClass, "ui.test.toolbar.reset.order"},
    };
    dragDrop.LoadButtonOrder(root.get(), config);

    root->RemoveChild(replaced);
    auto second = MakeResetContainer("B", "A");
    UIElement* replacement = second.get();
    root->AddChild(std::move(second));
    dragDrop.LoadButtonOrder(root.get(), config);

    // The user reorders the replacement, then resets it.
    replacement->AddChild(replacement->TakeChild(replacement->GetChildren().front().get()));
    ASSERT_EQ(ChildIds(replacement), (std::vector<std::string>{"A", "B"}));
    dragDrop.ResetButtonOrder(root.get(), config);

    EXPECT_EQ(ChildIds(replacement), (std::vector<std::string>{"B", "A"}))
        << "Reset returned to the authored order of the container the reload replaced";
}

// When flex-wrap splits a toolbar into two rows whose buttons share X ranges, a drop picks
// the row by pointer Y first (including row-gap and container edge padding) and resolves the
// slot and insertion indicator inside that row alone.
namespace
{
struct IndicatorBox
{
    DisplayMode Display = DisplayMode::None;
    float Left = -1.0f;
    float Top = -1.0f;
    float Height = -1.0f;
};

IndicatorBox ReadIndicatorBox(UIElement* root)
{
    IndicatorBox box;
    UIElement* indicator = root->FindById("toolbar-insertion-indicator"_sid);
    if (!indicator)
        return box;
    EXPECT_TRUE(indicator->HasClass("toolbar-insertion-indicator"));
    box.Display = indicator->Style().Get(GameEngine::Style::Display).value_or(DisplayMode::None);
    if (const auto left = indicator->Style().Get(GameEngine::Style::PositionLeft); left.has_value())
        box.Left = left->Value;
    if (const auto top = indicator->Style().Get(GameEngine::Style::PositionTop); top.has_value())
        box.Top = top->Value;
    if (const auto height = indicator->Style().Get(GameEngine::Style::Height); height.has_value())
        box.Height = height->Value;
    return box;
}

// Two wrapped right-aligned rows with 4 px row-gap and overlapping X columns:
//   Row 1 (y 40..64): Btn0 [100..124], Btn1 [130..154], Btn2 [160..184], Btn3 [190..214]
//   Row 2 (y 68..92):                  Btn4 [130..154], Btn5 [160..184], Btn6 [190..214]
struct WrappedTwoRowTree
{
    static constexpr float kRow1TopPx = 40.0f;
    static constexpr float kRow2TopPx = 68.0f;
    static constexpr float kButtonSizePx = 24.0f;

    GameEngine::UI::UiDispatcher Dispatcher;
    GameEngine::UI::UiContextScope Scope{&Dispatcher, nullptr};
    std::unique_ptr<UIElement> Root = std::make_unique<UIElement>();
    UIElement* Container = nullptr;
    std::array<Button*, 7> Buttons{};
    ToolbarDragDrop DragDrop;

    WrappedTwoRowTree()
    {
        auto container = std::make_unique<UIElement>();
        container->AddClass(kRegisteredContainerClass);
        Container = container.get();
        UILayoutAccess::SetLastLayoutRect(*Container, 100.0f, kRow1TopPx, 114.0f, 52.0f);

        struct ButtonSpec
        {
            const char* Id;
            float X;
            float Y;
        };
        const std::array<ButtonSpec, 7> specs = {{
            {"Btn0", 100.0f, kRow1TopPx},
            {"Btn1", 130.0f, kRow1TopPx},
            {"Btn2", 160.0f, kRow1TopPx},
            {"Btn3", 190.0f, kRow1TopPx},
            {"Btn4", 130.0f, kRow2TopPx},
            {"Btn5", 160.0f, kRow2TopPx},
            {"Btn6", 190.0f, kRow2TopPx},
        }};

        for (size_t buttonIndex = 0; buttonIndex < specs.size(); ++buttonIndex)
        {
            auto button = std::make_unique<Button>();
            button->SetId(specs[buttonIndex].Id);
            Buttons[buttonIndex] = button.get();
            UILayoutAccess::SetLastLayoutRect(*Buttons[buttonIndex], specs[buttonIndex].X,
                                              specs[buttonIndex].Y, kButtonSizePx, kButtonSizePx);
            Container->AddChild(std::move(button));
        }

        Root->AddChild(std::move(container));

        // Empty settings key keeps SaveButtonOrder a no-op so the test never writes Preferences.json.
        const std::vector<ToolbarDragDrop::ContainerConfig> config = {
            {kRegisteredContainerClass, ""},
        };
        DragDrop.Setup(Root.get(), config, Root.get());
    }

    IndicatorBox DragAndDrop(Button* dragged, float targetX, float targetY)
    {
        UIEvent down{};
        down.Id = GameEngine::kEventMouseDown;
        down.Button = 0;
        down.X = dragged->GetLayoutX() + dragged->GetLayoutWidth() * 0.5f;
        down.Y = dragged->GetLayoutY() + dragged->GetLayoutHeight() * 0.5f;
        down.Target = dragged;
        down.CurrentTarget = dragged;
        dragged->DispatchEvent(down);

        UIEvent move{};
        move.Id = GameEngine::kEventMouseMove;
        move.Button = 0;
        move.X = targetX;
        move.Y = targetY;
        move.Target = dragged;
        move.CurrentTarget = dragged;
        dragged->DispatchEvent(move);

        const IndicatorBox indicator = ReadIndicatorBox(Root.get());
        Release(dragged);
        Dispatcher.Drain();
        return indicator;
    }
};
} // namespace

TEST(ToolbarDragDropSetupTests, WrappedTwoRowDropPicksRowByYBeforeSlotByX)
{
    // Before row 2's first button (under row 1's empty left margin).
    {
        WrappedTwoRowTree tree;
        const IndicatorBox indicator = tree.DragAndDrop(tree.Buttons[0], 115.0f, 80.0f);
        EXPECT_EQ(indicator.Display, DisplayMode::Block);
        EXPECT_FLOAT_EQ(indicator.Left, 130.0f);
        EXPECT_FLOAT_EQ(indicator.Top, WrappedTwoRowTree::kRow2TopPx);
        EXPECT_FLOAT_EQ(indicator.Height, WrappedTwoRowTree::kButtonSizePx);
        EXPECT_EQ(ChildIds(tree.Container),
                  (std::vector<std::string>{"Btn1", "Btn2", "Btn3", "Btn0", "Btn4", "Btn5", "Btn6"}));
    }

    // Between row 2's Btn4 and Btn5 (exact same X range as row 1's Btn1 and Btn2).
    {
        WrappedTwoRowTree tree;
        const IndicatorBox indicator = tree.DragAndDrop(tree.Buttons[0], 156.0f, 80.0f);
        EXPECT_EQ(indicator.Display, DisplayMode::Block);
        EXPECT_FLOAT_EQ(indicator.Left, 160.0f);
        EXPECT_FLOAT_EQ(indicator.Top, WrappedTwoRowTree::kRow2TopPx);
        EXPECT_FLOAT_EQ(indicator.Height, WrappedTwoRowTree::kButtonSizePx);
        EXPECT_EQ(ChildIds(tree.Container),
                  (std::vector<std::string>{"Btn1", "Btn2", "Btn3", "Btn4", "Btn0", "Btn5", "Btn6"}));
    }

    // After row 2's last button Btn6 (exact same X range as row 1's Btn3).
    {
        WrappedTwoRowTree tree;
        const IndicatorBox indicator = tree.DragAndDrop(tree.Buttons[0], 212.0f, 80.0f);
        EXPECT_EQ(indicator.Display, DisplayMode::Block);
        EXPECT_FLOAT_EQ(indicator.Left, 214.0f);
        EXPECT_FLOAT_EQ(indicator.Top, WrappedTwoRowTree::kRow2TopPx);
        EXPECT_FLOAT_EQ(indicator.Height, WrappedTwoRowTree::kButtonSizePx);
        EXPECT_EQ(ChildIds(tree.Container),
                  (std::vector<std::string>{"Btn1", "Btn2", "Btn3", "Btn4", "Btn5", "Btn6", "Btn0"}));
    }

    // Row 2 button dragged to the end of row 1 (after Btn3, before row 2's Btn4).
    {
        WrappedTwoRowTree tree;
        const IndicatorBox indicator = tree.DragAndDrop(tree.Buttons[6], 212.0f, 52.0f);
        EXPECT_EQ(indicator.Display, DisplayMode::Block);
        EXPECT_FLOAT_EQ(indicator.Left, 214.0f);
        EXPECT_FLOAT_EQ(indicator.Top, WrappedTwoRowTree::kRow1TopPx);
        EXPECT_FLOAT_EQ(indicator.Height, WrappedTwoRowTree::kButtonSizePx);
        EXPECT_EQ(ChildIds(tree.Container),
                  (std::vector<std::string>{"Btn0", "Btn1", "Btn2", "Btn3", "Btn6", "Btn4", "Btn5"}));
    }

    // Row 2 button reordered before Btn4 within row 2.
    {
        WrappedTwoRowTree tree;
        const IndicatorBox indicator = tree.DragAndDrop(tree.Buttons[6], 135.0f, 80.0f);
        EXPECT_EQ(indicator.Display, DisplayMode::Block);
        EXPECT_FLOAT_EQ(indicator.Left, 130.0f);
        EXPECT_FLOAT_EQ(indicator.Top, WrappedTwoRowTree::kRow2TopPx);
        EXPECT_FLOAT_EQ(indicator.Height, WrappedTwoRowTree::kButtonSizePx);
        EXPECT_EQ(ChildIds(tree.Container),
                  (std::vector<std::string>{"Btn0", "Btn1", "Btn2", "Btn3", "Btn6", "Btn4", "Btn5"}));
    }
}

TEST(ToolbarDragDropSetupTests, WrappedTwoRowDropInRowGapAndEdgePaddingPicksNearestRow)
{
    // Inside the 4 px row-gap [64, 68], closer to row 2 (y = 67).
    {
        WrappedTwoRowTree tree;
        const IndicatorBox indicator = tree.DragAndDrop(tree.Buttons[0], 156.0f, 67.0f);
        EXPECT_EQ(indicator.Display, DisplayMode::Block);
        EXPECT_FLOAT_EQ(indicator.Left, 160.0f);
        EXPECT_FLOAT_EQ(indicator.Top, WrappedTwoRowTree::kRow2TopPx);
        EXPECT_EQ(ChildIds(tree.Container),
                  (std::vector<std::string>{"Btn1", "Btn2", "Btn3", "Btn4", "Btn0", "Btn5", "Btn6"}));
    }

    // Inside the 4 px row-gap [64, 68], closer to row 1 (y = 65).
    {
        WrappedTwoRowTree tree;
        const IndicatorBox indicator = tree.DragAndDrop(tree.Buttons[0], 156.0f, 65.0f);
        EXPECT_EQ(indicator.Display, DisplayMode::Block);
        EXPECT_FLOAT_EQ(indicator.Left, 160.0f);
        EXPECT_FLOAT_EQ(indicator.Top, WrappedTwoRowTree::kRow1TopPx);
        EXPECT_EQ(ChildIds(tree.Container),
                  (std::vector<std::string>{"Btn1", "Btn0", "Btn2", "Btn3", "Btn4", "Btn5", "Btn6"}));
    }

    // Above row 1 inside the container hit padding (y = 38).
    {
        WrappedTwoRowTree tree;
        const IndicatorBox indicator = tree.DragAndDrop(tree.Buttons[0], 156.0f, 38.0f);
        EXPECT_EQ(indicator.Display, DisplayMode::Block);
        EXPECT_FLOAT_EQ(indicator.Left, 160.0f);
        EXPECT_FLOAT_EQ(indicator.Top, WrappedTwoRowTree::kRow1TopPx);
        EXPECT_EQ(ChildIds(tree.Container),
                  (std::vector<std::string>{"Btn1", "Btn0", "Btn2", "Btn3", "Btn4", "Btn5", "Btn6"}));
    }

    // Below row 2 inside the container hit padding (y = 94).
    {
        WrappedTwoRowTree tree;
        const IndicatorBox indicator = tree.DragAndDrop(tree.Buttons[0], 156.0f, 94.0f);
        EXPECT_EQ(indicator.Display, DisplayMode::Block);
        EXPECT_FLOAT_EQ(indicator.Left, 160.0f);
        EXPECT_FLOAT_EQ(indicator.Top, WrappedTwoRowTree::kRow2TopPx);
        EXPECT_EQ(ChildIds(tree.Container),
                  (std::vector<std::string>{"Btn1", "Btn2", "Btn3", "Btn4", "Btn0", "Btn5", "Btn6"}));
    }
}

TEST(ToolbarDragDropSetupTests, DragGhostAndIndicatorResolveStaticStylesFromCoreStylesheet)
{
    const std::filesystem::path coreCssPath =
        std::filesystem::path(GE_EDITOR_SOURCE_DIR) / "Assets/UI/theme/core.css";
    std::ifstream in(coreCssPath, std::ios::binary);
    ASSERT_TRUE(in) << "failed to open " << coreCssPath.string();
    const std::string cssText((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    GameEngine::Stylesheet coreSheet;
    ASSERT_TRUE(GameEngine::UIParsing::CSSParser::ParseStylesFromString(cssText, coreSheet));
    coreSheet.Origin = GameEngine::StyleOrigin::Author;

    ToolbarTree tree;
    tree.RegisteredButton->AddClass("icon-button");
    ToolbarDragDrop dragDrop;
    dragDrop.Setup(tree.Root.get(), Containers(), tree.Root.get());

    PressAndDrag(tree.RegisteredButton);

    UIElement* ghost = tree.Root->FindById("toolbar-drag-ghost"_sid);
    ASSERT_NE(ghost, nullptr);
    EXPECT_TRUE(ghost->HasClass("icon-button"));
    EXPECT_TRUE(ghost->HasClass("drag-ghost"));
    EXPECT_TRUE(ghost->HasClass("toolbar-drag-ghost"));
    EXPECT_FALSE(ghost->Style().Get(GameEngine::Style::Position).has_value());
    EXPECT_FALSE(ghost->Style().Get(GameEngine::Style::ZIndex).has_value());
    EXPECT_FALSE(ghost->Style().Get(GameEngine::Style::PointerEvents).has_value());

    UIElement* indicator = tree.Root->FindById("toolbar-insertion-indicator"_sid);
    ASSERT_NE(indicator, nullptr);
    EXPECT_TRUE(indicator->HasClass("toolbar-insertion-indicator"));
    EXPECT_FALSE(indicator->Style().Get(GameEngine::Style::Position).has_value());
    EXPECT_FALSE(indicator->Style().Get(GameEngine::Style::Width).has_value());
    EXPECT_FALSE(indicator->Style().Get(GameEngine::Style::ZIndex).has_value());
    EXPECT_FALSE(indicator->Style().Get(GameEngine::Style::PointerEvents).has_value());
    EXPECT_FALSE(indicator->Style().Get(GameEngine::Style::BackgroundColor).has_value());

    const GameEngine::UIParsing::ElementState state{};
    const GameEngine::ResolvedStyle ghostStyle =
        GameEngine::UIParsing::CSSParser::ComputeStyleFor(*ghost, coreSheet, state);
    EXPECT_EQ(ghostStyle.Layout.PositionType, GameEngine::PositionType::Absolute);
    EXPECT_EQ(ghostStyle.Layout.ZIndex, 10000);
    EXPECT_FALSE(ghostStyle.Visual.PointerEvents);
    EXPECT_FLOAT_EQ(ghostStyle.Visual.Opacity, 0.9f);

    const GameEngine::ResolvedStyle indicatorStyle =
        GameEngine::UIParsing::CSSParser::ComputeStyleFor(*indicator, coreSheet, state);
    EXPECT_EQ(indicatorStyle.Layout.PositionType, GameEngine::PositionType::Absolute);
    EXPECT_FLOAT_EQ(indicatorStyle.Layout.Width.Value, 3.0f);
    EXPECT_EQ(indicatorStyle.Layout.ZIndex, 9999);
    EXPECT_FALSE(indicatorStyle.Visual.PointerEvents);
    EXPECT_FLOAT_EQ(indicatorStyle.Visual.Opacity, 0.8f);

    // DragDropOverlay shares .drag-ghost without .toolbar-drag-ghost and must keep its own positioning.
    UIElement overlayGhost;
    overlayGhost.AddClass("drag-ghost");
    const GameEngine::ResolvedStyle overlayStyle =
        GameEngine::UIParsing::CSSParser::ComputeStyleFor(overlayGhost, coreSheet, state);
    EXPECT_NE(overlayStyle.Layout.PositionType, GameEngine::PositionType::Absolute);
    EXPECT_EQ(overlayStyle.Layout.ZIndex, 0);
    EXPECT_FALSE(overlayStyle.Visual.PointerEvents);
    EXPECT_FLOAT_EQ(overlayStyle.Visual.Opacity, 0.9f);
}
