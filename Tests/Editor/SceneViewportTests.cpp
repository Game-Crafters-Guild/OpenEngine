// One Scene View pane: its place in the live list while it is bound, the slot ids of the children its layout
// builds, its overlays bound to its controller, the hover actions it sends to its host, the pointer inside its
// bounds, the end of its camera drag, the host label over it, no activation while another pane drags, the
// active tool's turn at a key before the camera keys, and the end of the tool's hover when the pointer goes onto a
// control over the pane or out of the pane with no press held.

#include <gtest/gtest.h>

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Mathematics/Vector2.h"
#include "SceneView/SceneViewController.h"
#include "SceneView/SceneViewTools.h"
#include "SceneView/SceneViewport/SceneViewport.h"
#include "SceneView/SceneViewport/SceneViewportBinding.h"
#include "SceneView/SceneViewport/SceneViewportHost.h"
#include "SceneView/SceneViewport/SceneViewportMeasureSettings.h"
#include "SceneView/SceneViewport/SceneViewportRegistry.h"
#include "Types/StringId.h"
#include "UI/Controls/Widgets/SceneView/SceneViewMeasureOverlay.h"
#include "UI/Controls/Widgets/SceneView/SceneViewRulerOverlay.h"
#include "UI/Controls/Widgets/ViewportRotationGizmo.h"
#include "UI/Internal/LayoutAccess.h"
#include "UI/StyleProperties.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UIStyle.h"
#include "UI/ViewOverlay/ViewOverlay.h"
#include "UI/ViewOverlay/ViewOverlayHost.h"

#include "SceneViewportLeafStubs.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using GameEngine::SceneViewController;
using GameEngine::SceneViewport;
using GameEngine::SceneViewportBinding;
using GameEngine::SceneViewportHost;
using GameEngine::SceneViewportRegistry;
using GameEngine::UIEvent;

bool IsLive(const SceneViewport& pane)
{
    const auto live = SceneViewportRegistry::GetLive();
    return std::find(live.begin(), live.end(), &pane) != live.end();
}

/// Three controllers for bindings: zeroed storage of the controller's size and alignment, never constructed. The
/// stub overlays store them; the pane reads only their inline members, which read as no tool and no mode.
SceneViewController* ZeroedController(std::size_t index = 0)
{
    alignas(SceneViewController) static std::byte s_Storage[3][sizeof(SceneViewController)] = {};
    return reinterpret_cast<SceneViewController*>(s_Storage[index]);
}

SceneViewportBinding BindingTo(SceneViewController* controller)
{
    SceneViewportBinding binding;
    binding.Controller = controller;
    return binding;
}

// The slots in the order of their slot index, and the id suffixes each slot gives the pane's children.
constexpr std::string_view kSlots[] = {"perspective", "top", "front", "side"};
constexpr std::string_view kIdSuffixes[] = {"", "Top", "Front", "Side"};
constexpr std::string_view kLabelIdSuffixes[] = {"Perspective", "Top", "Front", "Side"};

std::string SlotId(std::string_view baseId, std::size_t slotIndex)
{
    return std::string(baseId) + std::string(kIdSuffixes[slotIndex]);
}

struct HoverCall
{
    SceneViewport* Pane = nullptr;
    bool Inside = false;
};

/// Records the activations and the hover actions and shows `Label` as its own label; the other actions are not
/// part of these tests.
class RecordingHost final : public SceneViewportHost
{
public:
    void ActivateViewport(SceneViewport& pane) override { Activated.push_back(&pane); }
    void HoverViewport(SceneViewport& pane, bool inside) override { HoverCalls.push_back({&pane, inside}); }
    bool IsPanHoldDown() const override { return false; }
    void MarkPanHoldDragged() override {}
    bool HandleViewportKey(SceneViewport&, UIEvent&, bool) override { return false; }
    bool ShowViewportContextMenu(const GameEngine::Mathematics::Vector2&) override { return false; }
    void ExitMeasureTool(SceneViewController&) override {}
    bool IsSplitView() const override { return false; }
    const GameEngine::UIElement* GetHostLabel() const override { return Label; }
    void NotifyRotationGizmoOrbit(SceneViewport&) override {}
    void NotifyRotationGizmoAxisSnap(SceneViewport&, int) override {}

    std::vector<SceneViewport*> Activated;
    std::vector<HoverCall> HoverCalls;
    const GameEngine::UIElement* Label = nullptr;
};

/// Adds a label of `box` (window pixels) to `parent` and returns it.
GameEngine::UIElement& AddLabel(GameEngine::UIElement& parent, const GameEngine::Mathematics::Rect& box)
{
    auto label = std::make_unique<GameEngine::UIElement>();
    GameEngine::UIElement& added = *label;
    parent.AddChild(std::move(label));
    GameEngine::UILayoutAccess::SetLastLayoutRect(added, box.X, box.Y, box.Width, box.Height);
    return added;
}

SceneViewportBinding HostBinding(RecordingHost& host, std::size_t controllerIndex)
{
    SceneViewportBinding binding = BindingTo(ZeroedController(controllerIndex));
    binding.Host = &host;
    return binding;
}

UIEvent MouseMoveAt(float x, float y)
{
    UIEvent move;
    move.Id = GameEngine::kEventMouseMove;
    move.X = x;
    move.Y = y;
    return move;
}

bool HasChildWithId(SceneViewport& pane, std::string_view id)
{
    return pane.FindById(GameEngine::HashStringId(id)) != nullptr;
}

TEST(SceneViewportTests, APaneIsLiveWhileBoundAndLeavesTheListWhenDestroyed)
{
    auto pane = std::make_unique<SceneViewport>();
    const SceneViewport* address = pane.get();
    EXPECT_FALSE(IsLive(*pane));

    SceneViewportBinding binding;
    binding.Controller = ZeroedController();
    pane->Bind(binding);
    EXPECT_TRUE(IsLive(*pane));
    pane->Bind(binding);
    EXPECT_EQ(std::count(SceneViewportRegistry::GetLive().begin(), SceneViewportRegistry::GetLive().end(), address), 1);

    pane.reset();
    const auto live = SceneViewportRegistry::GetLive();
    EXPECT_EQ(std::find(live.begin(), live.end(), address), live.end());
}

TEST(SceneViewportTests, APaneUnboundFromItsControllerLeavesTheList)
{
    SceneViewport pane;
    SceneViewportBinding binding;
    binding.Controller = ZeroedController();
    pane.Bind(binding);
    ASSERT_TRUE(IsLive(pane));

    pane.Bind(SceneViewportBinding{});
    EXPECT_FALSE(IsLive(pane));
}

TEST(SceneViewportTests, TheSlotIdsArePresentAfterSetSlotAndUnchangedByASecondSetSlot)
{
    SceneViewport pane;
    pane.SetSlot("top");
    const size_t childCount = pane.GetChildren().size();
    ASSERT_GT(childCount, 0u);
    EXPECT_TRUE(HasChildWithId(pane, "SceneViewViewportLabelTop"));
    EXPECT_TRUE(HasChildWithId(pane, "SceneViewRulerOverlayTop"));
    EXPECT_TRUE(HasChildWithId(pane, "SceneViewMeasureOverlayTop"));
    EXPECT_TRUE(HasChildWithId(pane, "ViewportRotationGizmoTop"));
    EXPECT_FALSE(HasChildWithId(pane, "SceneViewRulerOverlay"));

    // A layout hot reload sets the slot attribute again on the live pane.
    pane.SetSlot("top");
    EXPECT_EQ(pane.GetChildren().size(), childCount);
    EXPECT_TRUE(HasChildWithId(pane, "SceneViewRulerOverlayTop"));
    EXPECT_FALSE(HasChildWithId(pane, "SceneViewRulerOverlayTopTop"));
}

TEST(SceneViewportTests, EverySlotGivesEachChildItsSlotId)
{
    constexpr std::string_view kBaseIds[] = {"SceneViewRulerOverlay", "SceneViewMeasureOverlay", "ViewportRotationGizmo",
                                             "SceneViewHoverPill", "SceneViewHdrTestPatternOverlay"};
    for (std::size_t index = 0; index < std::size(kSlots); ++index)
    {
        SceneViewport pane;
        pane.SetSlot(std::string(kSlots[index]));
        EXPECT_TRUE(HasChildWithId(pane, "SceneViewViewportLabel" + std::string(kLabelIdSuffixes[index])))
            << kSlots[index];
        for (std::string_view baseId : kBaseIds)
            EXPECT_TRUE(HasChildWithId(pane, SlotId(baseId, index))) << SlotId(baseId, index);
    }
}

/// The three overlays of a pane with a slot, found by their slot ids.
struct PaneOverlays
{
    const GameEngine::ViewportRotationGizmo* Gizmo = nullptr;
    const GameEngine::SceneViewRulerOverlay* Ruler = nullptr;
    const GameEngine::SceneViewMeasureOverlay* Measure = nullptr;
};

PaneOverlays FindOverlays(SceneViewport& pane, std::size_t slotIndex)
{
    PaneOverlays overlays;
    overlays.Gizmo = dynamic_cast<const GameEngine::ViewportRotationGizmo*>(
        pane.FindById(GameEngine::HashStringId(SlotId("ViewportRotationGizmo", slotIndex))));
    overlays.Ruler = dynamic_cast<const GameEngine::SceneViewRulerOverlay*>(
        pane.FindById(GameEngine::HashStringId(SlotId("SceneViewRulerOverlay", slotIndex))));
    overlays.Measure = dynamic_cast<const GameEngine::SceneViewMeasureOverlay*>(
        pane.FindById(GameEngine::HashStringId(SlotId("SceneViewMeasureOverlay", slotIndex))));
    return overlays;
}

/// Each overlay has ticked and read `controller` on its last tick.
void ExpectOverlaysTickedWith(const PaneOverlays& overlays, const SceneViewController* controller)
{
    const GameEngine::UIElement* elements[] = {overlays.Gizmo, overlays.Ruler, overlays.Measure};
    for (const GameEngine::UIElement* overlay : elements)
    {
        const GameEngine::Editor::TestStubs::OverlayRecord* record =
            GameEngine::Editor::TestStubs::FindRecord(overlay);
        ASSERT_NE(record, nullptr) << "the overlay did not tick";
        EXPECT_GT(record->Ticks, 0);
        EXPECT_EQ(record->Controller, controller);
    }
}

TEST(SceneViewportTests, AfterBindEachOverlayOfEverySlotTicksWithTheBoundControllerAndNoPanel)
{
    for (std::size_t index = 0; index < std::size(kSlots); ++index)
    {
        GameEngine::Editor::TestStubs::ClearRecords();
        SceneViewport pane;
        pane.SetSlot(std::string(kSlots[index]));
        const PaneOverlays overlays = FindOverlays(pane, index);
        ASSERT_NE(overlays.Gizmo, nullptr) << kSlots[index];
        ASSERT_NE(overlays.Ruler, nullptr) << kSlots[index];
        ASSERT_NE(overlays.Measure, nullptr) << kSlots[index];

        pane.Bind(BindingTo(ZeroedController(0)));
        pane.TickOverlays();
        ExpectOverlaysTickedWith(overlays, ZeroedController(0));
        const GameEngine::Editor::TestStubs::OverlayRecord* gizmo =
            GameEngine::Editor::TestStubs::FindRecord(overlays.Gizmo);
        ASSERT_NE(gizmo, nullptr);
        EXPECT_EQ(gizmo->Pane, &pane) << kSlots[index];
        EXPECT_EQ(gizmo->ViewportIndex, index) << kSlots[index];
        EXPECT_EQ(pane.GetRotationGizmo(), overlays.Gizmo) << kSlots[index];
        pane.Bind(SceneViewportBinding{});
    }
    GameEngine::Editor::TestStubs::ClearRecords();
}

TEST(SceneViewportTests, APaneReboundToAnotherControllerTicksItsOverlaysWithTheNewController)
{
    GameEngine::Editor::TestStubs::ClearRecords();
    SceneViewport pane;
    pane.SetSlot("front");
    const PaneOverlays overlays = FindOverlays(pane, 2);
    ASSERT_NE(overlays.Gizmo, nullptr);
    ASSERT_NE(overlays.Ruler, nullptr);
    ASSERT_NE(overlays.Measure, nullptr);
    pane.Bind(BindingTo(ZeroedController(0)));
    pane.TickOverlays();

    pane.Bind(BindingTo(ZeroedController(1)));
    pane.TickOverlays();
    ExpectOverlaysTickedWith(overlays, ZeroedController(1));
    pane.Bind(SceneViewportBinding{});
    GameEngine::Editor::TestStubs::ClearRecords();
}

TEST(SceneViewportTests, APointerMoveInsideThePaneSetsTheRulerCursorInPanePixels)
{
    GameEngine::Editor::TestStubs::ClearRecords();
    SceneViewport pane;
    pane.SetSlot("top");
    const PaneOverlays overlays = FindOverlays(pane, 1);
    ASSERT_NE(overlays.Ruler, nullptr);
    GameEngine::UILayoutAccess::SetLastLayoutRect(pane, 100.0f, 50.0f, 200.0f, 100.0f);
    pane.Bind(BindingTo(ZeroedController(0)));
    // With the measure tool on, the move ends before the controller's tool context, which zeroed storage lacks.
    GameEngine::SceneViewportMeasureSettings measure;
    measure.Enabled = true;
    pane.SetMeasureSettings(measure);

    UIEvent move = MouseMoveAt(150.0f, 80.0f);
    pane.DispatchEvent(move);
    const GameEngine::Editor::TestStubs::OverlayRecord* ruler =
        GameEngine::Editor::TestStubs::FindRecord(overlays.Ruler);
    ASSERT_NE(ruler, nullptr) << "the move did not reach the ruler";
    EXPECT_TRUE(ruler->CursorInside);
    EXPECT_FLOAT_EQ(ruler->Cursor.x, 50.0f);
    EXPECT_FLOAT_EQ(ruler->Cursor.y, 30.0f);
    pane.Bind(SceneViewportBinding{});
    GameEngine::Editor::TestStubs::ClearRecords();
}

TEST(SceneViewportTests, TheMeasureSettingsReachThePaneMeasureOverlay)
{
    GameEngine::Editor::TestStubs::ClearRecords();
    SceneViewport pane;
    pane.SetSlot("side");
    const PaneOverlays overlays = FindOverlays(pane, 3);
    ASSERT_NE(overlays.Measure, nullptr);

    GameEngine::SceneViewportMeasureSettings settings;
    settings.Enabled = true;
    settings.Units = GameEngine::SceneViewMeasureOverlay::UnitSystem::Imperial;
    settings.TwoDMode = GameEngine::SceneViewMeasureOverlay::TwoDMode::Points;
    pane.SetMeasureSettings(settings);
    const GameEngine::Editor::TestStubs::OverlayRecord* measure =
        GameEngine::Editor::TestStubs::FindRecord(overlays.Measure);
    ASSERT_NE(measure, nullptr) << "the settings did not reach the measure overlay";
    EXPECT_TRUE(measure->MeasureEnabled);
    EXPECT_EQ(measure->Units, GameEngine::SceneViewMeasureOverlay::UnitSystem::Imperial);
    EXPECT_EQ(measure->TwoDMode, GameEngine::SceneViewMeasureOverlay::TwoDMode::Points);
    GameEngine::Editor::TestStubs::ClearRecords();
}

TEST(SceneViewportTests, ThePerspectiveSlotKeepsTheBaseIds)
{
    SceneViewport pane;
    pane.SetSlot("perspective");
    EXPECT_TRUE(HasChildWithId(pane, "SceneViewViewportLabelPerspective"));
    EXPECT_TRUE(HasChildWithId(pane, "SceneViewRulerOverlay"));
    EXPECT_TRUE(HasChildWithId(pane, "SceneViewMeasureOverlay"));
}

TEST(SceneViewportTests, ThePointerEnteringAndLeavingAPaneHoversItInItsHost)
{
    RecordingHost host;
    SceneViewport pane;
    SceneViewportBinding binding;
    binding.Host = &host;
    pane.Bind(binding);

    UIEvent enter;
    enter.Id = GameEngine::kEventMouseEnter;
    pane.DispatchEvent(enter);
    UIEvent leave;
    leave.Id = GameEngine::kEventMouseLeave;
    pane.DispatchEvent(leave);

    ASSERT_EQ(host.HoverCalls.size(), 2u);
    EXPECT_EQ(host.HoverCalls[0].Pane, &pane);
    EXPECT_TRUE(host.HoverCalls[0].Inside);
    EXPECT_EQ(host.HoverCalls[1].Pane, &pane);
    EXPECT_FALSE(host.HoverCalls[1].Inside);
}

TEST(SceneViewportTests, AMoveInsideThePaneBoundsIsInsideAndAMoveOutsideIsNot)
{
    SceneViewport pane;
    GameEngine::UILayoutAccess::SetLastLayoutRect(pane, 100.0f, 50.0f, 200.0f, 100.0f);

    UIEvent inside = MouseMoveAt(150.0f, 80.0f);
    pane.DispatchEvent(inside);
    EXPECT_TRUE(pane.IsPointerInside());
    EXPECT_FLOAT_EQ(pane.GetPointerLocalPosition().x, 50.0f);
    EXPECT_FLOAT_EQ(pane.GetPointerLocalPosition().y, 30.0f);

    // A captured move outside the pane keeps the last position inside.
    UIEvent outside = MouseMoveAt(400.0f, 80.0f);
    pane.DispatchEvent(outside);
    EXPECT_FALSE(pane.IsPointerInside());
    EXPECT_FLOAT_EQ(pane.GetPointerLocalPosition().x, 50.0f);
}

TEST(SceneViewportTests, ADragWithAltAndThePrimaryModifierPans)
{
    SceneViewport pane;
    pane.Bind(BindingTo(ZeroedController()));
    UIEvent press;
    press.Id = GameEngine::kEventMouseDown;
    press.Button = GameEngine::Input::kMouseButton_Left;
    press.Mods = GameEngine::Input::kModAlt | GameEngine::Input::kModControl;
    press.Target = &pane;
    pane.DispatchEvent(press);
    EXPECT_TRUE(pane.GetCameraGesture().Panning);

    UIEvent move = MouseMoveAt(60.0f, 50.0f);
    move.Target = &pane;
    move.Mods = press.Mods;
    pane.DispatchEvent(move);
    EXPECT_TRUE(pane.GetCameraGesture().Panning) << "each move reads the modifiers again";
}

TEST(SceneViewportTests, AReleaseOrACancelOfTheDragButtonEndsTheCameraDrag)
{
    SceneViewport pane;
    GameEngine::SceneViewCameraGesture& gesture = pane.GetCameraGesture();
    const GameEngine::Mathematics::Vector2 pressPosition(10.0f, 10.0f);

    gesture.BeginPress(GameEngine::Input::kMouseButton_Left, pressPosition, false, false, false, false);
    UIEvent release;
    release.Id = GameEngine::kEventMouseUp;
    release.Button = GameEngine::Input::kMouseButton_Left;
    pane.DispatchEvent(release);
    EXPECT_FALSE(gesture.Dragging);

    // The UI manager cancels a press when it disables the capturing element, with no release.
    gesture.BeginPress(GameEngine::Input::kMouseButton_Right, pressPosition, false, false, false, false);
    ASSERT_TRUE(gesture.IsInteracting());
    UIEvent cancel;
    cancel.Id = GameEngine::kEventMouseCancel;
    cancel.Button = GameEngine::Input::kMouseButton_Right;
    pane.DispatchEvent(cancel);
    EXPECT_FALSE(gesture.Dragging);
    EXPECT_FALSE(gesture.IsInteracting());
}

TEST(SceneViewportTests, TheHostLabelBoxIsTheShownLabelOverThisPaneAndEmptyOtherwise)
{
    RecordingHost host;
    SceneViewport pane;
    SceneViewport otherPane;
    pane.Bind(HostBinding(host, 0));
    otherPane.Bind(HostBinding(host, 1));
    const GameEngine::Mathematics::Rect box{120.0f, 210.0f, 100.0f, 28.0f};
    const GameEngine::UIElement& labelOverPane = AddLabel(pane, box);
    const GameEngine::UIElement& labelOverOtherPane = AddLabel(otherPane, box);

    host.Label = &labelOverPane;
    const GameEngine::Mathematics::Rect shown = pane.GetHostLabelBox();
    EXPECT_FLOAT_EQ(shown.X, box.X);
    EXPECT_FLOAT_EQ(shown.Y, box.Y);
    EXPECT_FLOAT_EQ(shown.Width, box.Width);
    EXPECT_FLOAT_EQ(shown.Height, box.Height);
    EXPECT_TRUE(otherPane.GetHostLabelBox().IsEmpty()) << "the label is over another pane";

    host.Label = &labelOverOtherPane;
    EXPECT_TRUE(pane.GetHostLabelBox().IsEmpty()) << "the label is over another pane";

    // A hidden label keeps its layout box; the host then shows no label.
    host.Label = nullptr;
    EXPECT_TRUE(pane.GetHostLabelBox().IsEmpty()) << "the host label is hidden";
    EXPECT_TRUE(otherPane.GetHostLabelBox().IsEmpty()) << "the host label is hidden";
}

TEST(SceneViewportTests, APressWhileAnotherPaneDragsDoesNotActivateThePaneUntilTheDragEnds)
{
    RecordingHost host;
    SceneViewport dragging;
    SceneViewport pressed;
    dragging.Bind(HostBinding(host, 0));
    pressed.Bind(HostBinding(host, 1));
    GameEngine::SceneViewCameraGesture& gesture = dragging.GetCameraGesture();
    gesture.BeginPress(GameEngine::Input::kMouseButton_Right, GameEngine::Mathematics::Vector2(10.0f, 10.0f), false,
                       false, false, false);
    ASSERT_TRUE(gesture.Dragging);

    // The rotation gizmo's press calls Activate: the dragging pane keeps the active slot.
    pressed.Activate();
    EXPECT_TRUE(host.Activated.empty());
    // The dragging pane itself still activates.
    dragging.Activate();
    ASSERT_EQ(host.Activated.size(), 1u);
    EXPECT_EQ(host.Activated[0], &dragging);

    gesture.EndPress(GameEngine::Input::kMouseButton_Right);
    ASSERT_FALSE(gesture.Dragging);
    pressed.Activate();
    ASSERT_EQ(host.Activated.size(), 2u);
    EXPECT_EQ(host.Activated[1], &pressed);
}

TEST(SceneViewportTests, TheHostDragsWhileAPaneOfThatHostDragsAndNotForAnotherHost)
{
    RecordingHost host;
    RecordingHost otherHost;
    SceneViewport dragging;
    SceneViewport idle;
    SceneViewport otherHostPane;
    dragging.Bind(HostBinding(host, 0));
    idle.Bind(HostBinding(host, 1));
    otherHostPane.Bind(HostBinding(otherHost, 2));
    EXPECT_FALSE(SceneViewport::IsHostDragging(host, nullptr));

    GameEngine::SceneViewCameraGesture& gesture = dragging.GetCameraGesture();
    gesture.BeginPress(GameEngine::Input::kMouseButton_Right, GameEngine::Mathematics::Vector2(10.0f, 10.0f), false,
                       false, false, false);
    ASSERT_TRUE(gesture.Dragging);

    // The quad toggle asks with no pane to skip; a pane asks with itself.
    EXPECT_TRUE(SceneViewport::IsHostDragging(host, nullptr));
    EXPECT_TRUE(SceneViewport::IsHostDragging(host, &idle));
    EXPECT_FALSE(SceneViewport::IsHostDragging(host, &dragging)) << "the pane skips its own drag";
    EXPECT_FALSE(SceneViewport::IsHostDragging(otherHost, nullptr)) << "a drag in another host";

    gesture.EndPress(GameEngine::Input::kMouseButton_Right);
    EXPECT_FALSE(SceneViewport::IsHostDragging(host, nullptr));
}

/// A tool that uses one key, as the Terrain Brush uses [ and ]: it records each key it is offered, the phase
/// of each pointer event it gets and how many times its hover ended.
class OneKeyTool final : public GameEngine::Editor::SceneTools::ISceneTool
{
public:
    explicit OneKeyTool(int usedKey) : m_UsedKey(usedKey) {}

    const char* GetName() const override { return "OneKeyTool"; }
    void OnPointerEvent(const GameEngine::Editor::SceneTools::ScenePointerEvent& event) override
    {
        Phases.push_back(event.phase);
    }
    void OnPointerLeft() override { ++HoverEnds; }
    bool OnKeyEvent(const GameEngine::Editor::SceneTools::SceneKeyEvent& event) override
    {
        if (event.pressed)
            Offered.push_back(static_cast<int>(event.keyCode));
        return event.pressed && static_cast<int>(event.keyCode) == m_UsedKey;
    }
    void GatherGizmos(GameEngine::Editor::SceneTools::GizmoCollector&) override {}

    std::vector<int> Offered;
    std::vector<GameEngine::Editor::SceneTools::PointerPhase> Phases;
    int HoverEnds = 0;

private:
    int m_UsedKey = 0;
};

void PressKey(SceneViewport& pane, int key)
{
    UIEvent press;
    press.Id = GameEngine::kEventKeyDown;
    press.Key = key;
    pane.DispatchEvent(press);
}

TEST(SceneViewportTests, TheActiveToolGetsAKeyBeforeTheCameraAndAKeyItUsesDoesNotStepTheCameraHistory)
{
    using GameEngine::Input::kKeyCode_LeftBracket;
    using GameEngine::Input::kKeyCode_RightBracket;
    SceneViewController* controller = ZeroedController();
    SceneViewport pane;
    pane.Bind(BindingTo(controller));
    int& steps = GameEngine::Editor::TestStubs::CameraHistorySteps();
    steps = 0;

    OneKeyTool brushLike(kKeyCode_LeftBracket);
    controller->GetToolContext().SetActiveTool(&brushLike);
    PressKey(pane, kKeyCode_LeftBracket);
    EXPECT_EQ(steps, 0) << "the camera history stepped on a key the active tool used";
    PressKey(pane, kKeyCode_RightBracket);
    EXPECT_EQ(steps, 1) << "a key the active tool does not use reaches the camera";
    EXPECT_EQ(brushLike.Offered, (std::vector<int>{kKeyCode_LeftBracket, kKeyCode_RightBracket}));

    OneKeyTool otherTool(GameEngine::Input::kKeyCode_X);
    controller->GetToolContext().SetActiveTool(&otherTool);
    PressKey(pane, kKeyCode_LeftBracket);
    EXPECT_EQ(steps, 0) << "with another tool active, [ steps the camera history back";

    controller->GetToolContext().SetActiveTool(nullptr);
    steps = 0;
}

TEST(SceneViewportTests, ACancelledLeftPressReachesTheActiveToolAsARelease)
{
    using GameEngine::Editor::SceneTools::PointerPhase;
    SceneViewController* controller = ZeroedController();
    SceneViewport pane;
    pane.Bind(BindingTo(controller));
    OneKeyTool tool(0);
    controller->GetToolContext().SetActiveTool(&tool);

    pane.GetCameraGesture().BeginPress(GameEngine::Input::kMouseButton_Left, GameEngine::Mathematics::Vector2(10.0f, 10.0f),
                                       false, false, false, false);
    UIEvent cancel;
    cancel.Id = GameEngine::kEventMouseCancel;
    cancel.Button = GameEngine::Input::kMouseButton_Left;
    pane.DispatchEvent(cancel);
    EXPECT_EQ(tool.Phases, (std::vector<PointerPhase>{PointerPhase::Up}))
        << "a press the editor cancelled left the tool's press open";

    cancel.Button = GameEngine::Input::kMouseButton_Right;
    pane.DispatchEvent(cancel);
    EXPECT_EQ(tool.Phases.size(), 1u) << "a cancelled camera press reached the tool";

    controller->GetToolContext().SetActiveTool(nullptr);
}

// A pointer move that the UI manager bubbles up from `target`, a control over the pane, or from the pane itself.
UIEvent MouseMoveOn(GameEngine::UIElement& target, float x, float y)
{
    UIEvent move = MouseMoveAt(x, y);
    move.Target = &target;
    return move;
}

constexpr float kFrameSeconds = 1.0f / 60.0f;
constexpr float kControlledPaneWidth = 400.0f;
constexpr float kControlledPaneHeight = 200.0f;
constexpr float kOverlayLayerHeight = 40.0f;
constexpr float kControlSize = 30.0f;
// A point on the pane clear of both controls.
const GameEngine::Mathematics::Vector2 kOnThePane{150.0f, 150.0f};

GameEngine::Mathematics::Vector2 CenterOf(const GameEngine::UIElement& element)
{
    return {element.GetLayoutX() + 0.5f * element.GetLayoutWidth(),
            element.GetLayoutY() + 0.5f * element.GetLayoutHeight()};
}

/// A bound pane under a real UI manager, with a control on the overlay layer that ViewOverlayHost adds (the brush
/// bar: the layer stops each move on it) and a control on the pane (the rotation gizmo: it passes its moves on).
/// The pointer styles copy ViewOverlayLayer.css and TerrainBrushBar.css: the layer takes no pointer input.
struct PaneUnderControls
{
    explicit PaneUnderControls(GameEngine::Rendering::IDevice* device) : Ui(device) {}

    void Mount(SceneViewController* controller)
    {
        using namespace GameEngine;
        Ui.SetLayoutSizeOverride(static_cast<uint32_t>(kControlledPaneWidth),
                                 static_cast<uint32_t>(kControlledPaneHeight));
        auto root = std::make_unique<UIElement>();
        root->Style()
            .Set(Style::Width, StyleLength::Px(kControlledPaneWidth))
            .Set(Style::Height, StyleLength::Px(kControlledPaneHeight));
        auto pane = std::make_unique<SceneViewport>();
        Pane = pane.get();
        Pane->Style()
            .Set(Style::Width, StyleLength::Px(kControlledPaneWidth))
            .Set(Style::Height, StyleLength::Px(kControlledPaneHeight));
        auto paneControl = std::make_unique<UIElement>();
        PaneControl = paneControl.get();
        PaneControl->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PositionRight, StyleLength::Px(0.0f))
            .Set(Style::PositionBottom, StyleLength::Px(0.0f))
            .Set(Style::Width, StyleLength::Px(kControlSize))
            .Set(Style::Height, StyleLength::Px(kControlSize));
        Pane->AddChild(std::move(paneControl));

        UIElement* layer = Overlays.PublishViewport(Editor::ViewOverlayView::Scene, *Pane, {});
        layer->Style()
            .Set(Style::Position, PositionType::Absolute)
            .Set(Style::PositionLeft, StyleLength::Px(0.0f))
            .Set(Style::PositionTop, StyleLength::Px(0.0f))
            .Set(Style::Width, StyleLength::Px(kControlledPaneWidth))
            .Set(Style::Height, StyleLength::Px(kOverlayLayerHeight))
            .Set(Style::PointerEvents, false);
        auto overlayControl = std::make_unique<UIElement>();
        OverlayControl = overlayControl.get();
        OverlayControl->Style()
            .Set(Style::Width, StyleLength::Px(kControlSize))
            .Set(Style::Height, StyleLength::Px(kControlSize))
            .Set(Style::PointerEvents, true);
        layer->AddChild(std::move(overlayControl));
        Pane->WatchOverlayLayer(*layer);

        Pane->Bind(BindingTo(controller));
        root->AddChild(std::move(pane));
        Ui.SetRoot(std::move(root));
        Ui.Update(0.0f, /*interactive=*/false);
    }

    void MoveTo(const GameEngine::Mathematics::Vector2& point)
    {
        Ui.OnMouseMove(point.x, point.y);
        Ui.Update(kFrameSeconds, /*interactive=*/true);
    }

    void SetLeftButton(bool down)
    {
        Ui.OnMouseButton(0, down);
        Ui.Update(kFrameSeconds, /*interactive=*/true);
    }

    GameEngine::UIManager Ui;
    // Declared after the manager, so it is destroyed first: it holds the layer weakly.
    GameEngine::Editor::ViewOverlayHost Overlays;
    SceneViewport* Pane = nullptr;
    GameEngine::UIElement* OverlayControl = nullptr;
    GameEngine::UIElement* PaneControl = nullptr;
};

// A press on either control does not reach the tool, so a move onto it ends the tool's hover, through the overlay
// layer for the brush bar and through the pane's own move for the rotation gizmo. A move back onto the pane hovers.
TEST(SceneViewportTests, AMoveOntoAControlOverThePaneEndsTheToolsHoverAndAMoveBackOntoThePaneHoversAgain)
{
    using GameEngine::Editor::SceneTools::PointerPhase;
    GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    SceneViewController* controller = ZeroedController();
    PaneUnderControls view(device);
    view.Mount(controller);
    OneKeyTool tool(0);
    controller->GetToolContext().SetActiveTool(&tool);

    view.MoveTo(kOnThePane);
    ASSERT_EQ(tool.Phases, (std::vector<PointerPhase>{PointerPhase::Move}))
        << "the test's move on the pane does not hover";
    const std::pair<const GameEngine::UIElement*, const char*> controls[] = {
        {view.OverlayControl, "the overlay layer's control"},
        {view.PaneControl, "the pane's control"},
    };
    for (const auto& [control, name] : controls)
    {
        tool.Phases.clear();
        tool.HoverEnds = 0;
        view.MoveTo(CenterOf(*control));
        EXPECT_EQ(tool.HoverEnds, 1) << "a move onto " << name << " did not end the tool's hover";
        EXPECT_TRUE(tool.Phases.empty()) << "a move onto " << name << " reached the tool as a hover";

        const int hoverEndsOnControl = tool.HoverEnds;
        view.MoveTo(kOnThePane);
        EXPECT_EQ(tool.Phases, (std::vector<PointerPhase>{PointerPhase::Move}))
            << "a move from " << name << " back onto the pane did not hover";
        EXPECT_EQ(tool.HoverEnds, hoverEndsOnControl)
            << "a move from " << name << " back onto the pane ended the hover";
    }

    controller->GetToolContext().SetActiveTool(nullptr);
}

// The pane captures its press, so a press that the pointer carries onto the overlay layer's control stays the tool's
// drag: the move and the release there reach the tool, and the layer does not end the hover. After the release, the
// pointer rests on the control and the hover ends.
TEST(SceneViewportTests, AHeldPressDraggedOntoAnOverlayControlStaysTheToolsDragAndItsReleaseThereEndsTheHover)
{
    using GameEngine::Editor::SceneTools::PointerPhase;
    GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    SceneViewController* controller = ZeroedController();
    PaneUnderControls view(device);
    view.Mount(controller);
    OneKeyTool tool(0);
    controller->GetToolContext().SetActiveTool(&tool);

    view.MoveTo(kOnThePane);
    view.SetLeftButton(true);
    ASSERT_EQ(std::count(tool.Phases.begin(), tool.Phases.end(), PointerPhase::Down), 1)
        << "the test's press on the pane does not reach the tool";
    // Each interactive frame sends the captured pane a move, so the press's own frame can add one: count from here.
    const auto phasesSince = [&tool](std::size_t start) {
        return std::vector<PointerPhase>(tool.Phases.begin() + static_cast<std::ptrdiff_t>(start), tool.Phases.end());
    };
    const std::size_t beforeDrag = tool.Phases.size();
    view.MoveTo(CenterOf(*view.OverlayControl));
    EXPECT_EQ(phasesSince(beforeDrag), (std::vector<PointerPhase>{PointerPhase::Move}))
        << "a held press dragged onto the overlay layer's control did not reach the tool as its drag";
    EXPECT_EQ(tool.HoverEnds, 0) << "a held press dragged onto the overlay layer's control ended the tool's hover";

    const std::size_t beforeRelease = tool.Phases.size();
    view.SetLeftButton(false);
    EXPECT_EQ(phasesSince(beforeRelease), (std::vector<PointerPhase>{PointerPhase::Up}))
        << "the release on the overlay layer's control did not reach the tool";
    EXPECT_EQ(tool.HoverEnds, 1) << "the pointer rests on the overlay layer's control after the release and the "
                                    "tool's hover stays";

    controller->GetToolContext().SetActiveTool(nullptr);
}

// A quad view publishes a pane's overlay layer again each time the pane becomes active. A second watch of the same
// layer adds no handler, so a move onto the layer's control ends the tool's hover once.
TEST(SceneViewportTests, ASecondWatchOfTheSameOverlayLayerEndsTheToolsHoverOnceOnAMoveOntoItsControl)
{
    GameEngine::Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    SceneViewController* controller = ZeroedController();
    PaneUnderControls view(device);
    view.Mount(controller);
    view.Pane->WatchOverlayLayer(*view.OverlayControl->GetParent());
    OneKeyTool tool(0);
    controller->GetToolContext().SetActiveTool(&tool);

    view.MoveTo(kOnThePane);
    tool.HoverEnds = 0;
    view.MoveTo(CenterOf(*view.OverlayControl));
    EXPECT_EQ(tool.HoverEnds, 1) << "a second watch of the same overlay layer added a handler";

    controller->GetToolContext().SetActiveTool(nullptr);
}

TEST(SceneViewportTests, ThePointerLeavingThePaneEndsTheToolsHover)
{
    SceneViewController* controller = ZeroedController();
    SceneViewport pane;
    pane.Bind(BindingTo(controller));
    OneKeyTool tool(0);
    controller->GetToolContext().SetActiveTool(&tool);

    UIEvent leave;
    leave.Id = GameEngine::kEventMouseLeave;
    pane.DispatchEvent(leave);
    EXPECT_EQ(tool.HoverEnds, 1) << "the pointer left the pane and the tool's hover stays";

    controller->GetToolContext().SetActiveTool(nullptr);
}

// A held press that leaves the pane keeps the tool's pointer: a leave of the pane does not end the hover, and the
// captured move outside the pane and the release reach the tool.
TEST(SceneViewportTests, AHeldPressDraggedOutOfThePaneStaysTheToolsDrag)
{
    using GameEngine::Editor::SceneTools::PointerPhase;
    SceneViewController* controller = ZeroedController();
    SceneViewport pane;
    GameEngine::UILayoutAccess::SetLastLayoutRect(pane, 0.0f, 0.0f, 200.0f, 100.0f);
    pane.Bind(BindingTo(controller));
    OneKeyTool tool(0);
    controller->GetToolContext().SetActiveTool(&tool);

    UIEvent press;
    press.Id = GameEngine::kEventMouseDown;
    press.Button = GameEngine::Input::kMouseButton_Left;
    press.X = 60.0f;
    press.Y = 50.0f;
    press.Target = &pane;
    pane.DispatchEvent(press);
    UIEvent outside = MouseMoveOn(pane, 60.0f, 150.0f);
    pane.DispatchEvent(outside);
    UIEvent leave;
    leave.Id = GameEngine::kEventMouseLeave;
    pane.DispatchEvent(leave);
    UIEvent release;
    release.Id = GameEngine::kEventMouseUp;
    release.Button = GameEngine::Input::kMouseButton_Left;
    pane.DispatchEvent(release);

    EXPECT_EQ(tool.Phases, (std::vector<PointerPhase>{PointerPhase::Down, PointerPhase::Move, PointerPhase::Up}))
        << "a held press dragged out of the pane did not reach the tool as its drag";
    EXPECT_EQ(tool.HoverEnds, 0) << "a held press ended the tool's hover";

    controller->GetToolContext().SetActiveTool(nullptr);
}

} // namespace
