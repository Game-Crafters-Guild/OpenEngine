// The route of a notice that has a dialog title: the Scene View's banner while a Scene View reaches its window's root,
// else the one-button dialog, once per notice.

#include <gtest/gtest.h>

#include "EditorContext.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

constexpr const char* kTitle = "Create failed";
constexpr const char* kText = "AI Program was not created in the folder \"Locked\". The Log has the details.";

// The first element under `root`, `root` included, that has `className`.
UIElement* FindByClass(UIElement& root, const char* className)
{
    if (root.HasClass(className))
        return &root;
    for (const auto& child : root.GetChildren())
    {
        if (UIElement* found = FindByClass(*child, className))
            return found;
    }
    return nullptr;
}

UIElement* FindBanner(UIElement& layer)
{
    for (const auto& child : layer.GetChildren())
    {
        if (child->HasClass("scene-view-notice"))
            return child.get();
    }
    return nullptr;
}

// The buttons under `root` that show, in their order.
std::vector<Button*> ShownButtonsOf(UIElement& root)
{
    std::vector<Button*> buttons;
    if (root.HasClass("hidden"))
        return buttons;
    if (auto* button = dynamic_cast<Button*>(&root))
        buttons.push_back(button);
    for (const auto& child : root.GetChildren())
        for (Button* button : ShownButtonsOf(*child))
            buttons.push_back(button);
    return buttons;
}

class SceneViewNoticeOverlayTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        Ui.SetRoot(std::make_unique<UIElement>());
        SetSceneViewNoticeDialog(
            [this](const std::string& title, const std::string& text, const SceneViewNoticeAction& action,
                   const SceneViewNoticeAction& close) { DialogCalls.push_back({title, text, action, close}); });
    }
    void TearDown() override
    {
        SetSceneViewNoticeDialog({});
        // The process keeps the notice that was raised last. This one is over when the next test begins.
        ShowSceneViewNotice({});
        Overlay.UpdateAt(std::chrono::steady_clock::now() - std::chrono::hours{1});
        ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::ChangedSceneFile);
        ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::KeptBackup);
        ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::NotInTrash);
        ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::BrokenSettings);
    }

    struct DialogCall
    {
        std::string Title;
        std::string Text;
        SceneViewNoticeAction Action;
        SceneViewNoticeAction Close;
    };

    UIManager Ui{nullptr};
    EditorContext Context;
    SceneViewNoticeOverlay Overlay{Context};
    std::vector<DialogCall> DialogCalls;
};

} // namespace

// A Scene View whose banner reaches the root shows the notice; the dialog stays closed.
TEST_F(SceneViewNoticeOverlayTests, ASceneViewOnScreenShowsTheBannerAndNoDialog)
{
    auto ownedLayer = std::make_unique<UIElement>();
    UIElement& layer = *ownedLayer;
    Ui.GetRootElement()->AddChild(std::move(ownedLayer));
    Overlay.Present(ViewOverlayView::Scene, layer, {});

    ShowSceneViewNoticeOrDialog(kTitle, kText);
    Overlay.Update();

    UIElement* banner = FindBanner(layer);
    ASSERT_NE(banner, nullptr);
    EXPECT_FALSE(banner->HasClass("hidden")) << "the banner of a Scene View on screen stayed hidden";
    EXPECT_TRUE(DialogCalls.empty()) << "the dialog opened while a Scene View was on screen";
}

// A Scene View that keeps its owner but does not reach the root, as an inactive dock tab, hands the notice to the
// dialog with the same title and text, once.
TEST_F(SceneViewNoticeOverlayTests, ASceneViewOffScreenHandsTheNoticeToTheDialogOnce)
{
    UIElement layer;
    layer.SetOwnerManager(&Ui);
    Overlay.Present(ViewOverlayView::Scene, layer, {});

    ShowSceneViewNoticeOrDialog(kTitle, kText);
    Overlay.Update();
    Overlay.Update();

    ASSERT_EQ(DialogCalls.size(), 1u) << "the dialog did not open once for a notice that no Scene View shows";
    EXPECT_EQ(DialogCalls.front().Title, kTitle);
    EXPECT_EQ(DialogCalls.front().Text, kText);
    UIElement* banner = FindBanner(layer);
    ASSERT_NE(banner, nullptr);
    EXPECT_TRUE(banner->HasClass("hidden")) << "the banner shows a notice that went to the dialog";
    layer.SetOwnerManager(nullptr);
}

// The dialog gets the button too, so the user can answer in each layout.
TEST_F(SceneViewNoticeOverlayTests, ASceneViewOffScreenHandsTheButtonOfTheNoticeToTheDialog)
{
    int clicks = 0;
    ShowSceneViewNoticeOrDialog(kTitle, kText, {"Delete", "Deletes it", [&clicks]() { ++clicks; }});
    Overlay.Update();

    ASSERT_EQ(DialogCalls.size(), 1u);
    EXPECT_EQ(DialogCalls.front().Text, kText);
    EXPECT_EQ(DialogCalls.front().Action.Label, "Delete");
    ASSERT_TRUE(DialogCalls.front().Action.OnAction) << "the dialog cannot run the action of the button";
    DialogCalls.front().Action.OnAction();
    EXPECT_EQ(clicks, 1);
}

// A notice stays for the time that a reader needs for its text, and one with a button for ten seconds at least. The
// time starts at the first update that finds the notice.
TEST_F(SceneViewNoticeOverlayTests, ANoticeStaysForTheTimeThatAReaderNeeds)
{
    auto ownedLayer = std::make_unique<UIElement>();
    UIElement& layer = *ownedLayer;
    Ui.GetRootElement()->AddChild(std::move(ownedLayer));
    Overlay.Present(ViewOverlayView::Scene, layer, {});
    UIElement* banner = FindBanner(layer);
    UIElement* withButton = FindByClass(layer, "scene-view-action-notice");
    ASSERT_TRUE(banner && withButton);

    struct Case
    {
        const char* Name;
        std::size_t Length;
        bool HasButton;
        std::chrono::milliseconds Time;
    };
    const Case cases[] = {
        {"short", 60, false, std::chrono::milliseconds(4000)},
        {"long", 271, false, std::chrono::milliseconds(12440)},
        {"short, with a button", 60, true, std::chrono::milliseconds(10000)},
        {"long, with a button", 271, true, std::chrono::milliseconds(12440)},
    };
    constexpr std::chrono::steady_clock::time_point kStart{};
    for (const Case& shown : cases)
    {
        SCOPED_TRACE(shown.Name);
        if (shown.HasButton)
            ShowSceneViewNoticeWithAction(std::string(shown.Length, 'a'), "Action", "", []() {});
        else
            ShowSceneViewNotice(std::string(shown.Length, 'a'));
        const UIElement& notice = shown.HasButton ? *withButton : *banner;
        Overlay.UpdateAt(kStart);
        Overlay.UpdateAt(kStart + shown.Time - std::chrono::milliseconds(1));
        EXPECT_FALSE(notice.HasClass("hidden")) << "the notice went away before a reader is at its end";
        Overlay.UpdateAt(kStart + shown.Time);
        EXPECT_TRUE(notice.HasClass("hidden")) << "the notice stays after its time";
    }
}

// The standing notice shows with its two buttons until its owner clears it. A notice shown after it does not hide it,
// and a button's click runs that button's action.
TEST_F(SceneViewNoticeOverlayTests, AStandingNoticeStaysBesideOtherNoticesUntilItIsCleared)
{
    auto ownedLayer = std::make_unique<UIElement>();
    UIElement& layer = *ownedLayer;
    Ui.GetRootElement()->AddChild(std::move(ownedLayer));
    Overlay.Present(ViewOverlayView::Scene, layer, {});
    int firstClicks = 0;
    int secondClicks = 0;

    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::KeptBackup, "Autosaved changes wait.",
                                {"Restore", "Restore them", [&firstClicks]() { ++firstClicks; }},
                                {"Discard", "Delete them", [&secondClicks]() { ++secondClicks; }});
    Overlay.Update();
    ShowSceneViewNotice("Another notice.");
    Overlay.Update();

    UIElement* standing = nullptr;
    for (const auto& child : layer.GetChildren())
    {
        const auto* text = dynamic_cast<Label*>(FindByClass(*child, "inspector-notice-text"));
        if (text && text->GetText() == "Autosaved changes wait.")
            standing = child.get();
    }
    ASSERT_NE(standing, nullptr) << "no notice shows the standing text";
    EXPECT_FALSE(standing->HasClass("hidden")) << "another notice hid the standing notice";
    auto* first = dynamic_cast<Button*>(FindByClass(*standing, "inspector-notice-action"));
    auto* second = dynamic_cast<Button*>(FindByClass(*standing, "inspector-notice-second-action"));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(first->GetText(), "Restore");
    EXPECT_EQ(second->GetText(), "Discard");
    EXPECT_FALSE(second->HasClass("hidden")) << "the second button is hidden";
    second->TriggerClick();
    EXPECT_EQ(firstClicks, 0);
    EXPECT_EQ(secondClicks, 1);

    ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::KeptBackup);
    Overlay.Update();
    EXPECT_TRUE(standing->HasClass("hidden")) << "the cleared standing notice still shows";
}

TEST_F(SceneViewNoticeOverlayTests, AStandingNoticeAboutTheSceneFileShowsBeforeOneAboutABackup)
{
    auto ownedLayer = std::make_unique<UIElement>();
    UIElement& layer = *ownedLayer;
    Ui.GetRootElement()->AddChild(std::move(ownedLayer));
    Overlay.Present(ViewOverlayView::Scene, layer, {});
    const auto shownText = [&]
    {
        Overlay.Update();
        const auto* text = dynamic_cast<const Label*>(FindByClass(layer, "inspector-notice-text"));
        return text ? text->GetText() : std::string();
    };

    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::ChangedSceneFile, "The file changed.", {}, {});
    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::KeptBackup, "Autosaved changes wait.", {}, {});
    EXPECT_EQ(shownText(), "The file changed.");
    ClearSceneViewStandingNotice(SceneViewStandingNoticeKind::ChangedSceneFile);
    EXPECT_EQ(shownText(), "Autosaved changes wait.") << "the second notice is lost";
}

// The first button of a standing notice goes while its condition is false, and the second one takes its place. No call
// changes the notice between the updates.
TEST_F(SceneViewNoticeOverlayTests, TheFirstButtonOfAStandingNoticeFollowsItsCondition)
{
    auto ownedLayer = std::make_unique<UIElement>();
    UIElement& layer = *ownedLayer;
    Ui.GetRootElement()->AddChild(std::move(ownedLayer));
    Overlay.Present(ViewOverlayView::Scene, layer, {});
    UIElement* notice = FindByClass(layer, "scene-view-action-notice");
    ASSERT_NE(notice, nullptr);

    bool isNewest = true;
    int undone = 0;
    int closed = 0;
    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::NotInTrash, "Deleted, but not in the Recycle Bin: a.png.",
                                {"Undo", {}, [&undone] { ++undone; }, [&isNewest] { return isNewest; }},
                                {"Close", {}, [&closed] { ++closed; }});
    for (const bool hasUndo : {true, false, true})
    {
        SCOPED_TRACE(hasUndo);
        isNewest = hasUndo;
        Overlay.Update();
        const std::vector<Button*> buttons = ShownButtonsOf(*notice);
        ASSERT_EQ(buttons.size(), hasUndo ? 2u : 1u);
        EXPECT_EQ(buttons.back()->GetText(), "Close");
        undone = 0;
        closed = 0;
        buttons.front()->TriggerClick();
        EXPECT_EQ(undone, hasUndo ? 1 : 0);
        EXPECT_EQ(closed, hasUndo ? 0 : 1);
    }
}

// With no Scene View on screen, a standing notice with a dialog title opens the dialog once, with its first button and
// with its second one for the close. A change of another standing notice does not open it again.
TEST_F(SceneViewNoticeOverlayTests, ASceneViewOffScreenHandsAStandingNoticeToTheDialogOnce)
{
    UIElement layer;
    layer.SetOwnerManager(&Ui);
    Overlay.Present(ViewOverlayView::Scene, layer, {});

    bool isNewest = true;
    int closed = 0;
    const auto show = [&]
    {
        ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::NotInTrash, kText,
                                    {"Undo", {}, [] {}, [&isNewest] { return isNewest; }},
                                    {"Close", {}, [&closed] { ++closed; }}, kTitle);
        Overlay.Update();
    };
    show();
    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::KeptBackup, "A backup waits.", {"Restore", {}, [] {}}, {});
    Overlay.Update();
    ASSERT_EQ(DialogCalls.size(), 1u);
    EXPECT_EQ(DialogCalls[0].Title, kTitle);
    EXPECT_EQ(DialogCalls[0].Text, kText);
    EXPECT_EQ(DialogCalls[0].Action.Label, "Undo");
    EXPECT_EQ(DialogCalls[0].Close.Label, "Close");
    ASSERT_TRUE(DialogCalls[0].Close.OnAction);
    DialogCalls[0].Close.OnAction();
    EXPECT_EQ(closed, 1);

    isNewest = false;
    show();
    ASSERT_EQ(DialogCalls.size(), 2u);
    EXPECT_FALSE(DialogCalls[1].Action.OnAction) << "the dialog offers an undo of another step";
}

// Escape runs the second button of the dialog, so a standing notice can keep its second action out of it.
TEST_F(SceneViewNoticeOverlayTests, ADismissLabelKeepsTheSecondActionOutOfTheDialog)
{
    UIElement layer;
    layer.SetOwnerManager(&Ui);
    Overlay.Present(ViewOverlayView::Scene, layer, {});

    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::BrokenSettings, kText,
                                {.Label = "Open the File", .OnAction = [] {}, .DismissLabel = "Later"},
                                {.Label = "Start with Default Settings", .OnAction = [] {}}, kTitle);
    Overlay.Update();
    ASSERT_EQ(DialogCalls.size(), 1u);
    EXPECT_EQ(DialogCalls[0].Action.Label, "Open the File");
    EXPECT_EQ(DialogCalls[0].Close.Label, "Later");
    EXPECT_FALSE(DialogCalls[0].Close.OnAction);
}

// One dialog tells both when a notice and a standing one are new in the same update. Its button is that of the first.
TEST_F(SceneViewNoticeOverlayTests, TwoNewNoticesOffScreenShareOneDialog)
{
    UIElement layer;
    layer.SetOwnerManager(&Ui);
    Overlay.Present(ViewOverlayView::Scene, layer, {});

    ShowSceneViewNoticeOrDialog(kTitle, kText,
                                {.Label = "Delete Without Undo", .OnAction = [] {}, .DismissLabel = "Keep"});
    ShowSceneViewStandingNotice(SceneViewStandingNoticeKind::NotInTrash, "a.png is deleted.", {"Undo", {}, [] {}},
                                {"Close", {}, [] {}}, "Not in the Recycle Bin");
    Overlay.Update();
    Overlay.Update();
    ASSERT_EQ(DialogCalls.size(), 1u);
    EXPECT_EQ(DialogCalls[0].Title, kTitle);
    EXPECT_EQ(DialogCalls[0].Text, std::string(kText) + " a.png is deleted.");
    EXPECT_EQ(DialogCalls[0].Action.Label, "Delete Without Undo");
    EXPECT_EQ(DialogCalls[0].Close.Label, "Keep");
}

} // namespace GameEngine::Editor
