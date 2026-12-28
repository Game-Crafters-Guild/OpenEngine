// UI::TakesPointerPressAt answers where a press at a point goes, and a real press through
// UIManager::OnMouseButton goes there. Each case asks the query first, then presses at the same
// point, and checks both against the case's expectation.

#include <gtest/gtest.h>

#include <cmath>
#include <memory>
#include <string>

#include "IsolatedUIFixture.h"

#include "Mathematics/Rect.h"
#include "Mathematics/Vector2.h"
#include "UI/Controls/ScrollView.h"
#include "UI/Interaction/DismissablePopup.h"
#include "UI/Interaction/InputQueries.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

using GameEngine::UITesting::IsolatedUIFixture;
using namespace GameEngine;

namespace
{

#define BUILD_OR_SKIP(fx, xml, css)                       \
    IsolatedUIFixture fx;                                 \
    {                                                     \
        const bool built_ = fx.Build(1.0f, xml, css);     \
        if (!fx.DeviceAvailable())                        \
            GTEST_SKIP() << "No Vulkan device available"; \
        ASSERT_TRUE(built_) << fx.Diagnostic();           \
    }

// What a real press did: the first element that its MouseDown reached, and whether a control
// or an open popup took it.
struct RoutedPress
{
    UIElement* Receiver = nullptr;
    bool Consumed = false;
};

// The first element that a press reaches, set by the handlers that RecordPressesUnder adds.
struct PressRecorder
{
    UIElement* FirstReached = nullptr;
};

void RecordPressesUnder(UIElement& element, PressRecorder& recorder)
{
    element.RegisterEventHandler(kEventMouseDown, [&recorder](UIEvent& e) {
        if (!recorder.FirstReached)
            recorder.FirstReached = e.Target;
    });
    for (const auto& child : element.GetChildren())
        RecordPressesUnder(*child, recorder);
}

// Presses and releases the primary button at `point` through the manager, as the platform does.
RoutedPress PressThroughTheRouter(IsolatedUIFixture& fx, PressRecorder& recorder, Mathematics::Vector2 point)
{
    recorder.FirstReached = nullptr;
    UIManager& ui = fx.Manager();
    ui.OnMouseMove(point.x, point.y);
    RoutedPress press;
    press.Consumed = ui.OnMouseButton(0, true);
    press.Receiver = recorder.FirstReached;
    ui.OnMouseButton(0, false);
    fx.StepFrame();
    return press;
}

Mathematics::Vector2 CenterOf(const UIElement& element)
{
    const Mathematics::Rect rect = element.GetWindowRect();
    return Mathematics::Vector2(rect.X + rect.Width * 0.5f, rect.Y + rect.Height * 0.5f);
}

// An element that reports open or closed and closes when the manager asks it to.
class TestPopup : public UIElement, public DismissablePopup
{
  public:
    TestPopup() : DismissablePopup(this) {}

    void OnOwnerManagerChanged(UIManager* owner) override { UpdatePopupRegistration(owner); }
    bool IsPopupOpen() const override { return Open; }
    void DismissPopup() override { Open = false; }

    bool Open = false;
};

constexpr char kHudCss[] = R"(
#root  { position: relative; width: 800px; height: 600px; }
#fire  { position: absolute; left: 40px; top: 40px; width: 120px; height: 40px; }
#glass { position: absolute; left: 30px; top: 30px; width: 300px; height: 120px; pointer-events: none; }
#panel { position: absolute; left: 400px; top: 40px; width: 200px; height: 100px; pointer-events: none; }
)";

constexpr char kHolderXml[] = R"(<uielement id="root"><button id="fire"/><uielement id="handle"/></uielement>)";
constexpr char kHolderCss[] = R"(
#root   { position: relative; width: 800px; height: 600px; }
#fire   { position: absolute; left: 40px; top: 40px; width: 120px; height: 40px; }
#handle { position: absolute; left: 400px; top: 300px; width: 40px; height: 40px; }
)";

} // namespace

// A button takes the press. A decorative panel with pointer-events: none passes it to what lies
// under it: the button under the glass, and the root, which stands for no element, elsewhere.
TEST(PointerPressQueryTests, AButtonTakesThePressAndADecorativePanelPassesItThrough)
{
    constexpr char kXml[] = R"(<uielement id="root">
  <button id="fire"/>
  <uielement id="glass"/>
  <uielement id="panel"/>
</uielement>)";
    PressRecorder recorder;
    BUILD_OR_SKIP(fx, kXml, kHudCss);
    RecordPressesUnder(*fx.Manager().GetRootElement(), recorder);
    UIElement* fire = fx.Element("fire");
    UIElement* panel = fx.Element("panel");
    ASSERT_NE(fire, nullptr);
    ASSERT_NE(panel, nullptr);

    UIElement* receiver = nullptr;
    EXPECT_TRUE(UI::TakesPointerPressAt(fx.Manager(), CenterOf(*fire), &receiver));
    EXPECT_EQ(receiver, fire) << "the glass over the button has pointer-events: none";
    EXPECT_EQ(fx.Manager().GetHoveredElement(), nullptr) << "the query moves no hover";
    EXPECT_EQ(recorder.FirstReached, nullptr) << "the query sends no event";
    const RoutedPress onFire = PressThroughTheRouter(fx, recorder, CenterOf(*fire));
    EXPECT_EQ(onFire.Receiver, fire);
    EXPECT_TRUE(onFire.Consumed);

    receiver = fire;
    EXPECT_FALSE(UI::TakesPointerPressAt(fx.Manager(), CenterOf(*panel), &receiver));
    EXPECT_EQ(receiver, nullptr);
    const RoutedPress onPanel = PressThroughTheRouter(fx, recorder, CenterOf(*panel));
    EXPECT_EQ(onPanel.Receiver, fx.Manager().GetRootElement()) << "the press passes the panel to the root";
    EXPECT_FALSE(onPanel.Consumed);
}

// The press rule sends a press on a disabled element to its first enabled ancestor, and the query
// follows it: inside an enabled group the group receives the press; directly under the root only
// the root does, so nothing takes it.
TEST(PointerPressQueryTests, APressOnADisabledControlGoesToItsFirstEnabledAncestor)
{
    constexpr char kXml[] = R"(<uielement id="root">
  <uielement id="shop"><button id="buy"/></uielement>
  <button id="lone"/>
</uielement>)";
    constexpr char kCss[] = R"(
#root { position: relative; width: 800px; height: 600px; }
#shop { position: absolute; left: 40px; top: 200px; width: 300px; height: 60px; }
#buy  { position: absolute; left: 10px; top: 10px; width: 100px; height: 40px; }
#lone { position: absolute; left: 400px; top: 200px; width: 100px; height: 40px; }
)";
    PressRecorder recorder;
    BUILD_OR_SKIP(fx, kXml, kCss);
    RecordPressesUnder(*fx.Manager().GetRootElement(), recorder);
    UIElement* shop = fx.Element("shop");
    UIElement* buy = fx.Element("buy");
    UIElement* lone = fx.Element("lone");
    ASSERT_NE(shop, nullptr);
    ASSERT_NE(buy, nullptr);
    ASSERT_NE(lone, nullptr);
    buy->SetEnabled(false);
    lone->SetEnabled(false);
    fx.Settle();

    UIElement* receiver = nullptr;
    EXPECT_TRUE(UI::TakesPointerPressAt(fx.Manager(), CenterOf(*buy), &receiver));
    EXPECT_EQ(receiver, shop);
    const RoutedPress onBuy = PressThroughTheRouter(fx, recorder, CenterOf(*buy));
    EXPECT_EQ(onBuy.Receiver, shop);

    EXPECT_FALSE(UI::TakesPointerPressAt(fx.Manager(), CenterOf(*lone), &receiver));
    EXPECT_EQ(receiver, nullptr);
    const RoutedPress onLone = PressThroughTheRouter(fx, recorder, CenterOf(*lone));
    EXPECT_EQ(onLone.Receiver, fx.Manager().GetRootElement());
    EXPECT_FALSE(onLone.Consumed);
}

// A row of a scrolled list that the list's viewport cuts takes no press where it is cut, and takes
// the press where it shows.
TEST(PointerPressQueryTests, TheClippedPartOfAScrolledListTakesNoPress)
{
    constexpr char kXml[] = R"(<uielement id="root"><scrollview id="list"/></uielement>)";
    constexpr char kCss[] = R"(
#root { position: relative; width: 800px; height: 600px; }
#list { position: absolute; left: 40px; top: 200px; width: 200px; height: 100px; }
.scroll-row { display: flex; flex-direction: row; flex-grow: 1; min-width: 0; min-height: 0; }
.scroll-viewport { display: flex; flex-direction: column; flex-grow: 1; min-width: 0; min-height: 0; overflow: hidden; }
.scroll-content { display: flex; flex-direction: column; min-width: 0; }
.row { width: 160px; height: 40px; min-height: 40px; flex-shrink: 0; }
)";
    PressRecorder recorder;
    BUILD_OR_SKIP(fx, kXml, kCss);
    auto* list = dynamic_cast<ScrollView*>(fx.Element("list"));
    ASSERT_NE(list, nullptr);
    UIElement* firstRow = nullptr;
    for (int index = 0; index < 10; ++index)
    {
        auto row = std::make_unique<UIElement>();
        row->SetId("row" + std::to_string(index));
        row->AddClass("row");
        if (!firstRow)
            firstRow = row.get();
        list->AddContent(std::move(row));
    }
    fx.Settle();
    list->SetScrollY(30.0f);
    fx.Settle();
    RecordPressesUnder(*fx.Manager().GetRootElement(), recorder);

    const Mathematics::Rect listRect = list->GetWindowRect();
    const Mathematics::Rect rowRect = firstRow->GetWindowRect();
    ASSERT_LT(rowRect.Y, listRect.Y) << "precondition: the scroll moved the first row past the list's top";
    ASSERT_GT(rowRect.Bottom(), listRect.Y + 5.0f) << "precondition: part of the first row still shows";

    const Mathematics::Vector2 cut(rowRect.X + 10.0f, (rowRect.Y + listRect.Y) * 0.5f);
    UIElement* receiver = nullptr;
    EXPECT_FALSE(UI::TakesPointerPressAt(fx.Manager(), cut, &receiver));
    EXPECT_EQ(receiver, nullptr);
    const RoutedPress onCut = PressThroughTheRouter(fx, recorder, cut);
    EXPECT_EQ(onCut.Receiver, fx.Manager().GetRootElement());

    const Mathematics::Vector2 shown(rowRect.X + 10.0f, listRect.Y + 5.0f);
    EXPECT_TRUE(UI::TakesPointerPressAt(fx.Manager(), shown, &receiver));
    EXPECT_EQ(receiver, firstRow);
    const RoutedPress onShown = PressThroughTheRouter(fx, recorder, shown);
    EXPECT_EQ(onShown.Receiver, firstRow);
}

// While a popup is open, a press outside it closes it and reaches no element: the UI takes the
// press, with no receiver. A press inside the popup goes to the popup.
TEST(PointerPressQueryTests, AnOpenPopupTakesAPressOutsideIt)
{
    constexpr char kXml[] = R"(<uielement id="root"><button id="fire"/></uielement>)";
    constexpr char kCss[] = R"(
#root  { position: relative; width: 800px; height: 600px; }
#fire  { position: absolute; left: 40px; top: 40px; width: 120px; height: 40px; }
#popup { position: absolute; left: 400px; top: 300px; width: 100px; height: 100px; }
)";
    PressRecorder recorder;
    BUILD_OR_SKIP(fx, kXml, kCss);
    auto popupOwned = std::make_unique<TestPopup>();
    TestPopup* popup = popupOwned.get();
    popup->SetId("popup");
    fx.Manager().GetRootElement()->AddChild(std::move(popupOwned));
    popup->Open = true;
    fx.Settle();
    RecordPressesUnder(*fx.Manager().GetRootElement(), recorder);
    UIElement* fire = fx.Element("fire");
    ASSERT_NE(fire, nullptr);

    UIElement* receiver = fire;
    EXPECT_TRUE(UI::TakesPointerPressAt(fx.Manager(), CenterOf(*fire), &receiver));
    EXPECT_EQ(receiver, nullptr) << "a popup takes the press, and no element receives it";
    EXPECT_TRUE(popup->Open) << "the query closes nothing";
    const RoutedPress outside = PressThroughTheRouter(fx, recorder, CenterOf(*fire));
    EXPECT_EQ(outside.Receiver, nullptr);
    EXPECT_TRUE(outside.Consumed);
    EXPECT_FALSE(popup->Open);

    popup->Open = true;
    EXPECT_TRUE(UI::TakesPointerPressAt(fx.Manager(), CenterOf(*popup), &receiver));
    EXPECT_EQ(receiver, popup);
    const RoutedPress inside = PressThroughTheRouter(fx, recorder, CenterOf(*popup));
    EXPECT_EQ(inside.Receiver, popup);
}

// An element that holds the pointer receives every press, wherever it lands, until it lets go.
TEST(PointerPressQueryTests, AnElementThatHoldsThePointerTakesThePressAnywhere)
{
    PressRecorder recorder;
    BUILD_OR_SKIP(fx, kHolderXml, kHolderCss);
    RecordPressesUnder(*fx.Manager().GetRootElement(), recorder);
    UIElement* fire = fx.Element("fire");
    UIElement* handle = fx.Element("handle");
    ASSERT_NE(fire, nullptr);
    ASSERT_NE(handle, nullptr);
    const Mathematics::Vector2 openRoot(700.0f, 500.0f);

    fx.Manager().CaptureMouse(handle);
    UIElement* receiver = nullptr;
    EXPECT_TRUE(UI::TakesPointerPressAt(fx.Manager(), openRoot, &receiver));
    EXPECT_EQ(receiver, handle);
    EXPECT_TRUE(UI::TakesPointerPressAt(fx.Manager(), CenterOf(*fire), &receiver));
    EXPECT_EQ(receiver, handle) << "the capture outranks the button under the point";
    const RoutedPress held = PressThroughTheRouter(fx, recorder, openRoot);
    EXPECT_EQ(held.Receiver, handle);

    ASSERT_FALSE(fx.Manager().IsMouseCaptured()) << "the release ended the capture";
    EXPECT_FALSE(UI::TakesPointerPressAt(fx.Manager(), openRoot, &receiver));
    EXPECT_EQ(receiver, nullptr);
}

// An element that holds the pointer and then leaves the tree takes no press. Until the next update
// ends its capture, a press goes to the element under the pointer.
TEST(PointerPressQueryTests, APressAfterTheHolderLeftTheTreeGoesByThePointer)
{
    PressRecorder recorder;
    BUILD_OR_SKIP(fx, kHolderXml, kHolderCss);
    RecordPressesUnder(*fx.Manager().GetRootElement(), recorder);
    UIElement* fire = fx.Element("fire");
    UIElement* handle = fx.Element("handle");
    ASSERT_NE(fire, nullptr);
    ASSERT_NE(handle, nullptr);

    fx.Manager().CaptureMouse(handle);
    const std::unique_ptr<UIElement> kept = fx.Manager().GetRootElement()->TakeChild(handle);
    ASSERT_NE(kept, nullptr);
    ASSERT_TRUE(fx.Manager().IsMouseCaptured()) << "precondition: no update ended the capture yet";

    UIElement* receiver = handle;
    EXPECT_TRUE(UI::TakesPointerPressAt(fx.Manager(), CenterOf(*fire), &receiver));
    EXPECT_EQ(receiver, fire) << "the query names the element that left the tree";
    const RoutedPress press = PressThroughTheRouter(fx, recorder, CenterOf(*fire));
    EXPECT_EQ(press.Receiver, fire) << "the press did not go by the pointer";
}

// A removed element takes no press: not in the frame it is removed, and not after.
TEST(PointerPressQueryTests, ARemovedElementTakesNoPress)
{
    constexpr char kXml[] = R"(<uielement id="root"><button id="fire"/></uielement>)";
    PressRecorder recorder;
    BUILD_OR_SKIP(fx, kXml, kHudCss);
    RecordPressesUnder(*fx.Manager().GetRootElement(), recorder);
    UIElement* fire = fx.Element("fire");
    ASSERT_NE(fire, nullptr);
    const Mathematics::Vector2 point = CenterOf(*fire);
    ASSERT_TRUE(UI::TakesPointerPressAt(fx.Manager(), point));

    fx.Manager().GetRootElement()->RemoveChild(fire);
    EXPECT_FALSE(UI::TakesPointerPressAt(fx.Manager(), point)) << "in the frame of the removal";
    fx.StepFrame();
    UIElement* receiver = nullptr;
    EXPECT_FALSE(UI::TakesPointerPressAt(fx.Manager(), point, &receiver)) << "in the next frame";
    EXPECT_EQ(receiver, nullptr);
    const RoutedPress press = PressThroughTheRouter(fx, recorder, point);
    EXPECT_EQ(press.Receiver, fx.Manager().GetRootElement());
    EXPECT_FALSE(press.Consumed);
}

// A point that is not a number takes no press.
TEST(PointerPressQueryTests, APointThatIsNotANumberTakesNoPress)
{
    constexpr char kXml[] = R"(<uielement id="root"><button id="fire"/></uielement>)";
    BUILD_OR_SKIP(fx, kXml, kHudCss);
    UIElement* fire = fx.Element("fire");
    ASSERT_NE(fire, nullptr);
    const Mathematics::Vector2 onFire = CenterOf(*fire);
    UIElement* receiver = fire;
    EXPECT_FALSE(UI::TakesPointerPressAt(fx.Manager(), Mathematics::Vector2(std::nanf(""), onFire.y), &receiver));
    EXPECT_EQ(receiver, nullptr);
    EXPECT_FALSE(UI::TakesPointerPressAt(fx.Manager(), Mathematics::Vector2(onFire.x, std::nanf("")), &receiver));
}
