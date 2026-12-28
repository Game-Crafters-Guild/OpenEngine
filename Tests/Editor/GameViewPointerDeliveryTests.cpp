#include <gtest/gtest.h>

#include "Core/WindowInputRouter.h"
#include "EditorPanelIds.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Engine/GameUI/GameUIHost.h"
#include "Panels/GameViewPanel.h"
#include "UI/Controls/Button.h"
#include "UI/HandlerFaultGuard.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"

#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{
struct GameViewPanelTestAccess
{
    static void BindViewport(GameViewPanel& panel) { panel.RefreshElementPointers(); }
    // The layout-applied state a real .uxml bind leaves behind, without the editor
    // asset mount this fixture does not have.
    static void MarkLayoutApplied(GameViewPanel& panel) { panel.m_BindApplied = true; }
};
}

using namespace GameEngine;

namespace
{
class GameViewPointerDeliveryTests : public testing::Test
{
protected:
    GameUIHost Host{nullptr, nullptr, nullptr};
    UIManager Editor{nullptr};
    GameViewPanel* Panel = nullptr;
    UIElement* Viewport = nullptr;
    Button* Target = nullptr;
    int Clicks = 0;
    int AncestorPresses = 0;
    std::vector<bool> Edges;

    // The gameplay tree: one button under the viewport point Press() uses.
    void BuildHostTree()
    {
        auto root = std::make_unique<UIElement>();
        auto button = std::make_unique<Button>();
        Target = button.get();
        Target->SetId("target");
        Target->SetOnClick([this](auto&) { ++Clicks; });
        Target->RegisterEventHandler(kEventMouseDown, [this](auto&) { Edges.push_back(true); });
        Target->RegisterEventHandler(kEventMouseUp, [this](auto&) { Edges.push_back(false); });
        root->AddChild(std::move(button));
        Host.GetUIManager()->SetRoot(std::move(root));
        UILayoutAccess::SetLastLayoutRect(*Host.GetUIManager()->GetRootElement(), 0, 0, 800, 400);
        UILayoutAccess::SetLastLayoutRect(*Target, 200, 100, 100, 80);
    }

    // What UIHotReload raises on the panel after reconciling its .uxml.
    void AnnounceReconcile()
    {
        UIEvent reconciled{};
        reconciled.Id = kEventLayoutReconciled;
        reconciled.Target = Panel;
        reconciled.CurrentTarget = Panel;
        Panel->DispatchEvent(reconciled);
    }

    void SetUp() override
    {
        BuildHostTree();

        auto panel = std::make_unique<GameViewPanel>();
        Panel = panel.get();
        auto viewport = std::make_unique<UIElement>();
        Viewport = viewport.get();
        Viewport->SetId(EditorPanelIds::GameViewViewport);
        Panel->AddChild(std::move(viewport));
        Editor.SetRoot(std::move(panel));
        UILayoutAccess::SetLastLayoutRect(*Panel, 0, 0, 600, 400);
        UILayoutAccess::SetLastLayoutRect(*Viewport, 100, 50, 400, 200);
        GameViewPanelTestAccess::BindViewport(*Panel);
        // The editor's wiring (GameViewController): moves and button edges reach the host's
        // event entries, and a view that stops delivering cancels without waiting for a release.
        Panel->SetPointerCallbacks(
            [this](bool over, float x, float y, int mods) {
                if (!over)
                {
                    Host.CancelPointer(GameUIHost::PrimaryButtonState::Released);
                    return;
                }
                Host.GetUIManager()->ReconcileModifierKeys(mods);
                Host.OnMouseMove({x * 800, y * 400});
            },
            [this](int button, bool pressed, int mods) { Host.OnMouseButton(button, pressed, mods); });
        Panel->RegisterEventHandler(kEventMouseDown, [this](auto&) { ++AncestorPresses; });
    }

    void TearDown() override
    {
        // Destroy the source first and finish its cancellation while the sink is
        // alive. Production window teardown similarly owns the dispatcher/host.
        Editor.SetRoot(nullptr);
        Editor.GetDispatcher()->Drain();
    }

    void Press(float x = 225, float y = 120)
    {
        Editor.OnMouseMove(x, y);
        Editor.OnMouseButton(0, true);
    }
    void Release(float x = 225, float y = 120)
    {
        Editor.OnMouseMove(x, y);
        Editor.OnMouseButton(0, false);
    }
    void Send(EventId id, float x = 225, float y = 120)
    {
        UIEvent event;
        event.Id = id;
        event.X = x;
        event.Y = y;
        event.Button = 0;
        event.Target = Viewport;
        event.CurrentTarget = Viewport;
        Viewport->DispatchEvent(event);
        Editor.GetDispatcher()->Drain();
    }
    // A left click at an editor point through the window chain. True when the game's input read
    // the press in the frame of the press. The game polls the button each frame, which claims its presses.
    bool ClickReachesTheGame(const WindowInputRouterConfig& chain, Input::InputSystem& game, float x, float y)
    {
        (void)game.WasMouseButtonPressed(Input::kMouseButton_Left);
        Editor.OnMouseMove(x, y);
        WindowInputRouter::RouteMouseButton(chain, Input::kMouseButton_Left, /*pressed=*/true, 0);
        game.Update(0.016f);
        const bool pressed = game.WasMouseButtonPressed(Input::kMouseButton_Left);
        WindowInputRouter::RouteMouseButton(chain, Input::kMouseButton_Left, /*pressed=*/false, 0);
        game.Update(0.016f);
        return pressed;
    }
    // The editor's window chain during play: the viewport points the game UI from inside the chrome
    // stage, and the game's input is the gameplay stage, as EditorApplication::GetPlaySurface binds them.
    WindowInputRouterConfig PlayChain(Input::InputSystem& game)
    {
        game.SetPlaySurface(Mathematics::Vector2(400.0f, 200.0f), 1.0f);
        WindowInputRouterConfig chain{};
        chain.getUi = [this]() { return &Editor; };
        chain.getPlaySurface = [this, &game]()
        {
            WindowInputRouterConfig::PlaySurface surface;
            surface.gameUi = &Host;
            surface.gameplaySink = &game;
            surface.isUnderPointer = [this]() { return Panel->IsUnderPointer(); };
            return surface;
        };
        return chain;
    }
};

TEST_F(GameViewPointerDeliveryTests, ShortClickAndOuterBubbleFinishWithoutAnyComposite)
{
    Press();
    EXPECT_EQ(AncestorPresses, 1) << "the inner manager must not overwrite the outer bubble chain";
    EXPECT_EQ(Edges, std::vector<bool>{true});
    Release();
    EXPECT_EQ(Clicks, 1);
    EXPECT_EQ(Edges, (std::vector<bool>{true, false}));
}

TEST_F(GameViewPointerDeliveryTests, RepeatedClicksPreserveEveryEdgeWhileRenderingIsSkipped)
{
    for (int i = 0; i < 12; ++i)
    {
        Press();
        Release();
    }
    EXPECT_EQ(Clicks, 12);
    EXPECT_EQ(AncestorPresses, 12);
    EXPECT_EQ(Edges.size(), 24u);
    Editor.GetDispatcher()->Drain();
    EXPECT_EQ(Clicks, 12) << "an empty drain cannot replay input";
}

TEST_F(GameViewPointerDeliveryTests, ReleaseModifiersReachTheHudBeforeTheNextFrame)
{
    std::vector<int> activations;
    Target->SetOnClick([&activations](UIEvent& event) { activations.push_back(event.Mods); });
    Editor.ReconcileModifierKeys(Input::kModControl);
    Press();
    Editor.ReconcileModifierKeys(Input::kModShift);
    Release();
    Editor.ReconcileModifierKeys(0);
    Press();
    Release();
    EXPECT_EQ(activations, (std::vector<int>{Input::kModShift, 0}));
}

TEST_F(GameViewPointerDeliveryTests, DeferredBridgeKeepsTheSnapshotWhenAnOuterHandlerChangesModifiers)
{
    int modifiers = -1;
    Target->SetOnClick([&modifiers](UIEvent& event) { modifiers = event.Mods; });
    Panel->RegisterEventHandler(kEventMouseUp, [this](UIEvent&) { Editor.ReconcileModifierKeys(0); });
    Press();
    Editor.ReconcileModifierKeys(Input::kModShift | Input::kModControl);
    Release();
    EXPECT_EQ(Editor.GetModifierKeys(), 0);
    EXPECT_EQ(modifiers, Input::kModShift | Input::kModControl);
}

TEST_F(GameViewPointerDeliveryTests, CancellingClearsThePrivateManagersModifiers)
{
    Editor.ReconcileModifierKeys(Input::kModShift);
    Press();
    EXPECT_EQ(Host.GetUIManager()->GetModifierKeys(), Input::kModShift);
    Send(kEventMouseCancel);
    EXPECT_EQ(Host.GetUIManager()->GetModifierKeys(), 0);
    EXPECT_EQ(Clicks, 0);
}

TEST_F(GameViewPointerDeliveryTests, ReleaseUsesItsOwnPositionWithoutAMouseMoveEvent)
{
    Press();
    // UIManager receives the new position but no Update emits a MouseMove event
    // to the panel. Its MouseUp must normalize that edge's own coordinates.
    Release(350, 120);
    EXPECT_EQ(Clicks, 0);
    EXPECT_EQ(Edges, (std::vector<bool>{true, false}));
}

TEST_F(GameViewPointerDeliveryTests, CancelAndLeaveDisarmWithoutAnOrphanRelease)
{
    for (const auto event : {kEventMouseCancel, kEventMouseLeave})
    {
        Press();
        Send(event);
        Release();
        EXPECT_EQ(Clicks, 0);
        EXPECT_FALSE(Target->HasClass("pressed"));
    }
    Press();
    Release();
    EXPECT_EQ(Clicks, 1);
}

TEST_F(GameViewPointerDeliveryTests, HiddenPanelCancelsADeliveredPress)
{
    Press();
    ASSERT_TRUE(Target->HasClass("pressed")) << "nothing was delivered, so the cancel below proves nothing";
    Panel->OnMountVisibilityChanged(false);
    Editor.GetDispatcher()->Drain();
    Release();
    EXPECT_EQ(Clicks, 0);
    EXPECT_FALSE(Target->HasClass("pressed"));
}

TEST_F(GameViewPointerDeliveryTests, ReplacedTreeRequiresReleaseBeforeReplacementCanBeArmed)
{
    Press();
    BuildHostTree();
    Host.OnMouseMove({250, 140}); // a held move over the replaced tree
    Release();
    EXPECT_EQ(Clicks, 0);
    EXPECT_EQ(Edges, std::vector<bool>{true}) << "cancel must not emit a raw orphan MouseUp";
    Press();
    Release();
    EXPECT_EQ(Clicks, 1);
}

TEST_F(GameViewPointerDeliveryTests, DocumentResetCancelsWithoutWaitingForRendering)
{
    Press();
    Host.ResetBoundDocuments();
    Release();
    EXPECT_EQ(Clicks, 0);
    EXPECT_FALSE(Target->HasClass("pressed"));
    Press();
    Release();
    EXPECT_EQ(Clicks, 1);
}

TEST_F(GameViewPointerDeliveryTests, InvalidPointerCancelsTheGesture)
{
    Press();
    ASSERT_TRUE(Target->HasClass("pressed")) << "nothing was delivered, so the cancel below proves nothing";
    UIEvent invalid;
    invalid.Id = kEventMouseMove;
    invalid.X = std::numeric_limits<float>::quiet_NaN();
    invalid.Y = 120;
    invalid.Target = Viewport;
    invalid.CurrentTarget = Viewport;
    Viewport->DispatchEvent(invalid);
    Editor.GetDispatcher()->Drain();
    Release();
    EXPECT_EQ(Clicks, 0);
    EXPECT_FALSE(Target->HasClass("pressed"));
}

TEST_F(GameViewPointerDeliveryTests, DetachedViewportOutlivingPanelHasNoHandlers)
{
    Press();
    Release();
    ASSERT_EQ(Clicks, 1) << "delivery is dead, so the detached-viewport assertion below is vacuous";
    Clicks = 0;
    auto detached = Panel->TakeChild(Viewport);
    ASSERT_TRUE(detached);
    Editor.SetRoot(nullptr);
    Editor.GetDispatcher()->Drain();
    UIEvent event;
    event.Id = kEventMouseDown;
    event.X = 225;
    event.Y = 120;
    event.Target = detached.get();
    event.CurrentTarget = detached.get();
    detached->DispatchEvent(event);
    Editor.GetDispatcher()->Drain();
    EXPECT_EQ(Clicks, 0);
}

TEST_F(GameViewPointerDeliveryTests, QueuedEdgesAreInvalidatedWhenViewportIsReplaced)
{
    UIEvent down;
    down.Id = kEventMouseDown;
    down.X = 225;
    down.Y = 120;
    down.Button = 0;
    down.Target = Viewport;
    down.CurrentTarget = Viewport;
    Viewport->DispatchEvent(down); // queue without draining the editor dispatcher
    auto oldViewport = Panel->TakeChild(Viewport);
    auto replacement = std::make_unique<UIElement>();
    Viewport = replacement.get();
    Viewport->SetId(EditorPanelIds::GameViewViewport);
    Panel->AddChild(std::move(replacement));
    UILayoutAccess::SetLastLayoutRect(*Viewport, 100, 50, 400, 200);
    GameViewPanelTestAccess::BindViewport(*Panel);
    Editor.GetDispatcher()->Drain();
    EXPECT_TRUE(Edges.empty());
    oldViewport->DispatchEvent(down);
    Editor.GetDispatcher()->Drain();
    EXPECT_TRUE(Edges.empty());
    Press();
    Release();
    EXPECT_EQ(Clicks, 1);
}

TEST_F(GameViewPointerDeliveryTests, QueuedPressCannotOutliveItsPanel)
{
    Press();
    Release();
    ASSERT_EQ(Clicks, 1) << "delivery is dead, so the queued-press assertions below are vacuous";
    Clicks = 0;
    Edges.clear();
    UIEvent down;
    down.Id = kEventMouseDown;
    down.X = 225;
    down.Y = 120;
    down.Button = 0;
    down.Target = Viewport;
    down.CurrentTarget = Viewport;
    Viewport->DispatchEvent(down);
    Editor.SetRoot(nullptr);
    Editor.GetDispatcher()->Drain();
    EXPECT_TRUE(Edges.empty());
    EXPECT_EQ(Clicks, 0);
}

TEST_F(GameViewPointerDeliveryTests, ViewportReplacementAtSameAddressGetsFreshHandlers)
{
    auto old = Panel->TakeChild(Viewport);
    ASSERT_TRUE(old);
    auto* storage = old.release();
    const auto oldId = storage->GetInstanceId();
    // Keep the allocation while ending the old element lifetime. This forces
    // allocator address reuse instead of hoping the ordinary heap chooses it.
    storage->~UIElement();
    Viewport = new (storage) UIElement();
    ASSERT_NE(Viewport->GetInstanceId(), oldId);
    Viewport->SetId(EditorPanelIds::GameViewViewport);
    Panel->AddChild(std::unique_ptr<UIElement>(Viewport));
    UILayoutAccess::SetLastLayoutRect(*Viewport, 100, 50, 400, 200);
    GameViewPanelTestAccess::BindViewport(*Panel);
    Editor.GetDispatcher()->Drain();
    EXPECT_EQ(Panel->GetViewportElement(), Viewport);
    Press();
    Release();
    EXPECT_EQ(Clicks, 1);
}

TEST_F(GameViewPointerDeliveryTests, DestroyingSourceTerminatesAnAlreadyDeliveredPress)
{
    Press();
    ASSERT_TRUE(Target->HasClass("pressed"));
    Editor.SetRoot(nullptr);
    Editor.GetDispatcher()->Drain();
    EXPECT_FALSE(Target->HasClass("pressed"));
    EXPECT_FALSE(Host.GetUIManager()->IsMouseCaptured());
    EXPECT_EQ(Clicks, 0);
}

TEST_F(GameViewPointerDeliveryTests, OwnerQuiescenceRevokesQueuedCallbacksBeforeSinkDestruction)
{
    Press();
    Release();
    ASSERT_EQ(Clicks, 1) << "delivery is dead, so the revoked-callback assertions below are vacuous";
    Clicks = 0;
    Edges.clear();
    UIEvent down;
    down.Id = kEventMouseDown;
    down.X = 225;
    down.Y = 120;
    down.Button = 0;
    down.Target = Viewport;
    down.CurrentTarget = Viewport;
    Viewport->DispatchEvent(down);
    Host.OnPointerLeave();
    Panel->ClearPointerCallback();
    Editor.SetRoot(nullptr);
    Editor.GetDispatcher()->Drain();
    EXPECT_TRUE(Edges.empty());
    EXPECT_EQ(Clicks, 0);
}

TEST_F(GameViewPointerDeliveryTests, ReconcileReresolvesTheViewportAndLayoutPassesDoNot)
{
    GameViewPanelTestAccess::MarkLayoutApplied(*Panel);
    auto replaced = Panel->TakeChild(Viewport);
    ASSERT_TRUE(replaced);
    auto fresh = std::make_unique<UIElement>();
    Viewport = fresh.get();
    Viewport->SetId(EditorPanelIds::GameViewViewport);
    Panel->AddChild(std::move(fresh));
    UILayoutAccess::SetLastLayoutRect(*Viewport, 100, 50, 400, 200);

    // No reconcile was announced, so the layout pass must not walk the subtree.
    for (int pass = 0; pass < 4; ++pass)
        Panel->OnPostLayout();
    EXPECT_EQ(Panel->GetViewportElement(), replaced.get())
        << "OnPostLayout re-resolved the viewport without a reconcile";

    AnnounceReconcile();
    EXPECT_EQ(Panel->GetViewportElement(), Viewport);
    Press();
    Release();
    EXPECT_EQ(Clicks, 1) << "the re-resolved viewport must deliver again";
}

TEST_F(GameViewPointerDeliveryTests, ReconcileKeepingTheViewportDoesNotWireItTwice)
{
    int forwards = 0;
    Panel->SetPointerCallbacks([&forwards](bool, float, float, int) { ++forwards; }, {});
    Editor.GetDispatcher()->Drain();

    AnnounceReconcile();
    EXPECT_EQ(Panel->GetViewportElement(), Viewport) << "the reconcile kept the viewport, so it must stay resolved";
    if (Panel->GetViewportElement() == Viewport)
    {
        forwards = 0;
        Send(kEventMouseMove);
        EXPECT_EQ(forwards, 1) << "the preserved viewport was wired again and forwards each event twice";
    }
    Panel->ClearPointerCallback();
}

TEST_F(GameViewPointerDeliveryTests, RebindingSinkCancelsOldHostAndDoesNotReplayQueuedPress)
{
    Press();
    ASSERT_TRUE(Target->HasClass("pressed")) << "nothing reached the old host, so the rebind proves nothing";
    int newHostEdges = 0;
    Panel->SetPointerCallbacks([](bool, float, float, int) {}, [&newHostEdges](int, bool, int) { ++newHostEdges; });
    Editor.GetDispatcher()->Drain();
    EXPECT_FALSE(Target->HasClass("pressed"));
    EXPECT_EQ(Clicks, 0);
    EXPECT_EQ(newHostEdges, 0) << "the new sink received a button edge queued for the old one";
    Panel->SetPointerCallbacks({}, {});
    Editor.GetDispatcher()->Drain();
}

TEST_F(GameViewPointerDeliveryTests, RightPressReachesTheHudWithButtonOne)
{
    int button = -1;
    Target->RegisterEventHandler(kEventMouseDown, [&button](UIEvent& e) { button = e.Button; });

    Editor.OnMouseMove(225, 120);
    Editor.OnMouseButton(Input::kMouseButton_Right, true);
    Editor.GetDispatcher()->Drain();

    EXPECT_EQ(button, Input::kMouseButton_Right) << "a right-press reached the HUD as button " << button;
}

TEST_F(GameViewPointerDeliveryTests, LeftPressIsDeliveredExactlyOnce)
{
    int presses = 0;
    Target->RegisterEventHandler(kEventMouseDown, [&presses](UIEvent&) { ++presses; });

    Editor.OnMouseMove(225, 120);
    Editor.OnMouseButton(0, true);
    Editor.GetDispatcher()->Drain();

    EXPECT_EQ(presses, 1) << "position and button paths both synthesized a press";
}

TEST_F(GameViewPointerDeliveryTests, RightPressDraggedOutOfTheViewDoesNotEatTheNextClick)
{
    Editor.OnMouseMove(225, 120);
    Editor.OnMouseButton(Input::kMouseButton_Right, true);
    // The pointer leaves the viewport with the button held and is released outside it,
    // so the game UI never receives the release.
    Send(kEventMouseLeave);
    Editor.OnMouseMove(50, 20);
    Editor.OnMouseButton(Input::kMouseButton_Right, false);
    Editor.GetDispatcher()->Drain();

    Press();
    Release();
    EXPECT_EQ(Clicks, 1) << "the right press left the game UI's pressed latch down";
}

// The view holds the editor pointer for its press: a HUD press dragged out of the
// view and back is still the HUD button's, and its release is a click.
TEST_F(GameViewPointerDeliveryTests, AHudPressDraggedOutOfTheViewAndBackIsAClick)
{
    Press();
    ASSERT_TRUE(Target->HasClass("pressed")) << "nothing was delivered, so the drag below proves nothing";
    Send(kEventMouseMove, 50, 20);
    Send(kEventMouseMove, 225, 120);
    Release();
    EXPECT_EQ(Clicks, 1) << "leaving the view ended the HUD press";
}

// A release outside the view still reaches the HUD, so the press ends there with
// no click, and the next click works.
TEST_F(GameViewPointerDeliveryTests, AReleaseOutsideTheViewEndsTheHudPressWithoutAClick)
{
    Press();
    Release(50, 20);
    EXPECT_EQ(Edges, (std::vector<bool>{true, false})) << "the release outside the view never reached the HUD";
    EXPECT_EQ(Clicks, 0);
    EXPECT_FALSE(Target->HasClass("pressed"));
    Press();
    Release();
    EXPECT_EQ(Clicks, 1);
}

// The view's press takes the keyboard focus from a focused editor field and gives it to the
// viewport, so the view holds the keyboard and the keys during play reach the game first.
TEST_F(GameViewPointerDeliveryTests, PressingTheViewGivesItTheKeyboardFromAnEditorField)
{
    auto field = std::make_unique<UIElement>();
    field->SetId("field");
    field->SetFocusable(true);
    UILayoutAccess::SetLastLayoutRect(*field, 0, 300, 100, 40);
    Panel->AddChild(std::move(field));
    Editor.SetFocusById("field");
    ASSERT_EQ(Editor.GetFocusedElementId(), "field");
    ASSERT_FALSE(Panel->HoldsKeyboard());
    Press();
    EXPECT_TRUE(Panel->HoldsKeyboard()) << "the view's own press must not keep the keyboard from it";
    Release();
    EXPECT_EQ(Editor.GetFocusedElementId(), EditorPanelIds::GameViewViewport)
        << "the field kept the focus after a click in the view";
    EXPECT_TRUE(Panel->HoldsKeyboard());
}

// An editor element that holds the pointer keeps the keyboard from the view while it holds it,
// though the viewport keeps the focus: a drag in the editor keeps its Escape.
TEST_F(GameViewPointerDeliveryTests, TheViewDoesNotHoldTheKeyboardWhileAnEditorElementHoldsThePointer)
{
    auto handle = std::make_unique<UIElement>();
    UIElement* handlePtr = handle.get();
    handle->SetId("slider-handle");
    handle->RegisterEventHandler(kEventMouseDown, [handlePtr](UIEvent& press) { press.Capture(handlePtr); });
    UILayoutAccess::SetLastLayoutRect(*handle, 0, 300, 100, 40);
    Panel->AddChild(std::move(handle));
    Editor.SetFocusById(EditorPanelIds::GameViewViewport);
    ASSERT_TRUE(Panel->HoldsKeyboard());

    Press(20, 320);
    ASSERT_TRUE(Editor.IsMouseCaptured());
    ASSERT_EQ(Editor.GetFocusedElementId(), EditorPanelIds::GameViewViewport);
    EXPECT_FALSE(Panel->HoldsKeyboard());
    Release(20, 320);
    EXPECT_TRUE(Panel->HoldsKeyboard());
}

// A press that the game UI takes in the view stops there, as it does in the Player.
TEST_F(GameViewPointerDeliveryTests, APressTheGameUiTakesDoesNotReachTheGamesInput)
{
    Input::InputSystem game{Input::SinkRole::Gameplay};
    const WindowInputRouterConfig chain = PlayChain(game);

    // Control first: empty game UI space takes no press, so the game hears it.
    EXPECT_TRUE(ClickReachesTheGame(chain, game, 450, 220)) << "a press on empty game UI space must reach the game";
    EXPECT_FALSE(ClickReachesTheGame(chain, game, 225, 120))
        << "a press that the game UI button took also reached the game";
    EXPECT_EQ(Clicks, 1) << "the game UI button never got its click";
    EXPECT_FALSE(game.IsMouseButtonDown(Input::kMouseButton_Left)) << "every release must reach the game";
}

// An idle part of the editor beside the view takes no press and no wheel, and the game does not get them either.
TEST_F(GameViewPointerDeliveryTests, APressAndAWheelBesideTheViewAreNotTheGames)
{
    constexpr Input::ContextId kContext = Input::HashInput("Test.Game");
    constexpr Input::ActionId kZoom = Input::HashInput("Test.Game.Zoom");
    Input::InputSystem game{Input::SinkRole::Gameplay};
    game.RegisterAction(kContext, {kZoom, {{Input::DeviceType::Mouse, Input::kMouseScrollAxisY, 1.0f}}, /*isAxis=*/true});
    game.PushContext(kContext);
    const WindowInputRouterConfig chain = PlayChain(game);
    const auto zoomAt = [&](float x, float y)
    {
        Editor.OnMouseMove(x, y);
        WindowInputRouter::RouteScroll(chain, 0.0f, 1.0f, 0);
        game.Update(0.016f);
        return game.GetActionState(kZoom).value;
    };

    EXPECT_FALSE(ClickReachesTheGame(chain, game, 50, 20));
    EXPECT_EQ(zoomAt(50, 20), 0.0f);
    EXPECT_TRUE(ClickReachesTheGame(chain, game, 450, 220));
    EXPECT_EQ(zoomAt(450, 220), 1.0f);

    // A press that began in the view holds the pointer, so a second button beside the view is still the game's.
    Press(450, 220);
    EXPECT_TRUE(Panel->IsUnderPointer());
    Editor.OnMouseMove(50, 20);
    EXPECT_TRUE(Panel->IsUnderPointer());
    Release(50, 20);
    EXPECT_FALSE(Panel->IsUnderPointer());

    // A drag of another element that crosses the view keeps the wheel from the game.
    Editor.CaptureMouse(Panel);
    EXPECT_EQ(zoomAt(450, 220), 0.0f);
    EXPECT_FALSE(Panel->IsUnderPointer());
    Editor.ReleaseMouseCapture();
    EXPECT_EQ(zoomAt(450, 220), 1.0f);
}

// Counts the notices that the UI fault guard asks the application to show.
class NoticeCounter final : public UI::IHandlerFaultHost
{
  public:
    NoticeCounter() { UI::SetHandlerFaultHost(this); }
    ~NoticeCounter() override { UI::SetHandlerFaultHost(nullptr); }

    std::string WriteFaultDump(const UI::HandlerFault&) override { return {}; }
    void NotifyUser(const UI::HandlerFault&) override { ++Notices; }

    int Notices = 0;
};

// A game UI handler that throws during a press in the view ends the press. The game UI counts the press
// as taken and the editor's view consumes it, so the game's input does not get it. The next press is the button's.
TEST_F(GameViewPointerDeliveryTests, APressWhoseGameUiHandlerThrowsDoesNotReachTheGamesInput)
{
    NoticeCounter notices;
    bool throwOnPress = true;
    Target->RegisterEventHandler(kEventMouseDown,
                                 [&throwOnPress](UIEvent&)
                                 {
                                     if (std::exchange(throwOnPress, false))
                                         throw std::runtime_error("game UI press handler failed");
                                 });
    Input::InputSystem game{Input::SinkRole::Gameplay};
    const WindowInputRouterConfig chain = PlayChain(game);

    EXPECT_FALSE(ClickReachesTheGame(chain, game, 225, 120))
        << "a press whose game UI handler threw also reached the game";
    ASSERT_FALSE(throwOnPress) << "the game UI handler never ran, so the press proves nothing";
    EXPECT_EQ(notices.Notices, 1);
    EXPECT_EQ(Clicks, 0) << "the press that failed still gave a click";

    EXPECT_FALSE(ClickReachesTheGame(chain, game, 225, 120));
    EXPECT_EQ(Clicks, 1) << "the press after the failed one did not reach the game UI button";
    EXPECT_FALSE(game.IsMouseButtonDown(Input::kMouseButton_Left)) << "every release must reach the game";
}
}
