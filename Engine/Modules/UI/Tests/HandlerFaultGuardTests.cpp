// An exception that leaves a UI handler is caught at the boundary that called the handler
// (UI::InvokeHandlerGuarded): one Error log line, one dump request and one notice to the user for
// each handler, and the work behind it goes on. One test for each boundary of the UI module; the
// Editor's boundaries are in EditorTests. A drop target that was destroyed during a drag is not a handler that
// fails: the drag calls it no more, and nothing is reported.
//
// The host here records what the guard asks for, so no test writes a real dump.
#include <gtest/gtest.h>

#include "ElementOverwrittenWhenFreed.h"
#include "UIRgTestHarness.h"

#include "Input/KeyCodes.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/ScrollView.h"
#include "UI/HandlerFaultGuard.h"
#include "UI/Interaction/DismissablePopup.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/Interaction/Payload.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UiContext.h"
#include "UI/UiDispatcher.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

// Records what the guard asks the application for. A host's registration starts a new session.
class RecordingHost final : public UI::IHandlerFaultHost
{
  public:
    RecordingHost() { UI::SetHandlerFaultHost(this); }
    ~RecordingHost() override { UI::SetHandlerFaultHost(nullptr); }

    std::string WriteFaultDump(const UI::HandlerFault& fault) override
    {
        DumpRequests.emplace_back(fault.Handler);
        return {};
    }
    void NotifyUser(const UI::HandlerFault& fault) override { Notices.emplace_back(fault.Handler); }

    std::vector<std::string> DumpRequests;
    std::vector<std::string> Notices;
};

// The Error lines of the guard ("UI handler failed: ...") that the logger delivers while this object lives.
class FaultLogLines
{
  public:
    FaultLogLines()
    {
        static Logger::CallbackSink* s_Sink = []
        {
            Logger::Log::Initialize({});
            auto sink = std::make_unique<Logger::CallbackSink>();
            Logger::CallbackSink* raw = sink.get();
            Logger::Log::AddSink(std::move(sink));
            return raw;
        }();
        m_Sink = s_Sink;
        // The logger delivers lines later; earlier tests' lines go out before the callback is set.
        Logger::Log::Flush();
        m_CallbackId = m_Sink->RegisterCallback(
            [lines = m_Lines](const Logger::LogMessage& message)
            {
                if (message.Level == Logger::LogLevel::Error && message.Message.starts_with("UI handler failed:"))
                {
                    std::lock_guard lock(lines->Mutex);
                    lines->Text.push_back(message.Message);
                }
            });
    }
    ~FaultLogLines() { m_Sink->UnregisterCallback(m_CallbackId); }

    std::vector<std::string> Read() const
    {
        Logger::Log::Flush();
        std::lock_guard lock(m_Lines->Mutex);
        return m_Lines->Text;
    }

  private:
    struct Lines
    {
        std::mutex Mutex;
        std::vector<std::string> Text;
    };
    std::shared_ptr<Lines> m_Lines = std::make_shared<Lines>();
    Logger::CallbackSink* m_Sink = nullptr;
    std::uint64_t m_CallbackId = 0;
};

// A Button under a 200x40 root, a 100x40 ScrollView beside it, and the cursor over the button.
struct PointerFixture
{
    std::unique_ptr<Rendering::IDevice> Dev;
    std::unique_ptr<UiRgHarness> Rg;
    std::unique_ptr<UIManager> Ui;
    Button* Btn = nullptr;
    UIElement* Field = nullptr;

    bool Init()
    {
        Dev = MakeHeadlessDevice();
        if (!Dev)
            return false;
        Rg = std::make_unique<UiRgHarness>(Dev.get());
        UIRegistration::RegisterBuiltInControls();

        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        auto button = std::make_unique<Button>();
        Btn = button.get();
        Btn->SetId("btn");
        auto field = std::make_unique<UIElement>();
        Field = field.get();
        Field->SetId("field");
        root->AddChild(std::move(button));
        root->AddChild(std::move(field));

        Ui = std::make_unique<UIManager>(Dev.get());
        Ui->SetRoot(std::move(root));
        const auto css = std::filesystem::temp_directory_path() / "ui_handler_fault_guard.css";
        {
            std::ofstream f(css);
            f << R"(
#root { display: flex; width: 200px; height: 40px; }
#btn { width: 100px; height: 20px; }
#field { width: 100px; height: 20px; }
)";
        }
        if (!Ui->AttachStyleFromFile(css.string()))
            return false;
        Ui->Update(0.0f, /*interactive=*/false);
        DriveUiRender(*Ui, *Rg);
        Ui->OnMouseMove(Btn->GetLayoutX() + 5.0f, Btn->GetLayoutY() + 5.0f);
        Frame();
        return true;
    }

    void Frame(float deltaSeconds = 0.0f)
    {
        Ui->Update(deltaSeconds, /*interactive=*/true);
        DriveUiRender(*Ui, *Rg);
    }
};

// Throws on its first call only, so a test can show that the next event of the same kind is delivered.
struct ThrowOnce
{
    bool Armed = true;
    void operator()()
    {
        if (!Armed)
            return;
        Armed = false;
        throw std::runtime_error("the narrow conversion of a folder name failed");
    }
};

} // namespace

// The class of issue 9730: a click handler throws. The click is stopped and reported once, the press
// lets go of the capture it asked for, and the next click is delivered.
TEST(HandlerFaultGuardTests, AClickHandlerThatThrowsIsStoppedAndTheNextClickIsDelivered)
{
    PointerFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";
    RecordingHost host;
    FaultLogLines log;

    ThrowOnce throwOnce;
    int presses = 0;
    int clicks = 0;
    std::vector<PointerCancelCause> cancels;
    f.Btn->RegisterEventHandler(kEventMouseDown,
                                [&](UIEvent& e)
                                {
                                    ++presses;
                                    e.Capture(f.Btn);
                                    throwOnce();
                                });
    f.Btn->RegisterEventHandler(kEventButtonClick, [&](UIEvent&) { ++clicks; });
    f.Btn->RegisterEventHandler(kEventMouseCancel, [&](UIEvent& e) { cancels.push_back(e.CancelCause); });

    bool consumed = false;
    ASSERT_NO_THROW(consumed = f.Ui->OnMouseButton(0, true));
    EXPECT_TRUE(consumed) << "the failed press counts as handled";
    EXPECT_FALSE(f.Ui->IsMouseCaptured()) << "the capture that the failed handler asked for is refused";
    ASSERT_EQ(cancels.size(), 1u) << "the armed button is told that the press ended";
    EXPECT_EQ(cancels[0], PointerCancelCause::HandlerFailed);
    EXPECT_NO_THROW(f.Ui->OnMouseButton(0, false));
    EXPECT_EQ(clicks, 0) << "a press that failed activates nothing";

    ASSERT_EQ(host.DumpRequests.size(), 1u);
    ASSERT_EQ(host.Notices.size(), 1u);
    EXPECT_NE(host.Notices[0].find("UI.MouseDown handler on <"), std::string::npos) << host.Notices[0];
    EXPECT_NE(host.Notices[0].find("'btn'"), std::string::npos) << host.Notices[0];
    const std::vector<std::string> lines = log.Read();
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_NE(lines[0].find("threw \"the narrow conversion of a folder name failed\""), std::string::npos) << lines[0];
    EXPECT_NE(lines[0].find("This is a defect in the handler: report it with this log."), std::string::npos)
        << lines[0];

    f.Frame();
    f.Ui->OnMouseButton(0, true);
    f.Ui->OnMouseButton(0, false);
    EXPECT_EQ(presses, 2) << "the next press is delivered";
    EXPECT_EQ(clicks, 1) << "the next click activates the button";
}

// A handler that throws in each event is one handler: one dump and one notice, however often it throws,
// and a log line for each of its first faults.
TEST(HandlerFaultGuardTests, AHandlerThatThrowsInEachEventNotifiesOnce)
{
    RecordingHost host;
    FaultLogLines log;
    UIElement element;
    element.SetId("ticker");
    int after = 0;
    element.RegisterEventHandler(kEventKeyDown, [](UIEvent&) { throw std::logic_error("each frame"); });
    element.RegisterEventHandler(kEventKeyDown, [&](UIEvent&) { ++after; });

    const std::uint64_t faultsBefore = UI::Detail::HandlerFaultCount();
    for (int i = 0; i < 3; ++i)
    {
        UIEvent e{};
        e.Id = kEventKeyDown;
        ASSERT_NO_THROW(element.DispatchEvent(e));
        EXPECT_TRUE(e.Handled) << "a failed handler's event counts as handled";
    }

    EXPECT_EQ(UI::Detail::HandlerFaultCount() - faultsBefore, 3u);
    EXPECT_EQ(after, 0) << "no subscriber after the failed one runs for that event";
    EXPECT_EQ(host.DumpRequests.size(), 1u);
    EXPECT_EQ(host.Notices.size(), 1u);
    EXPECT_EQ(log.Read().size(), 3u);
}

// The rows of a list that share one click handler are one handler: one notice and one dump, not one
// for each row.
TEST(HandlerFaultGuardTests, RowsThatShareAClickHandlerAreOneHandler)
{
    RecordingHost host;
    const auto failingClick = [](UIEvent&) { throw std::runtime_error("row"); };
    std::vector<std::unique_ptr<UIElement>> rows;
    for (int i = 0; i < 3; ++i)
    {
        auto row = std::make_unique<UIElement>();
        row->SetId("row-" + std::to_string(i));
        row->RegisterEventHandler(kEventMouseDown, failingClick);
        rows.push_back(std::move(row));
    }

    for (const std::unique_ptr<UIElement>& row : rows)
    {
        UIEvent e{};
        e.Id = kEventMouseDown;
        ASSERT_NO_THROW(row->DispatchEvent(e));
    }

    EXPECT_EQ(host.Notices.size(), 1u);
    EXPECT_EQ(host.DumpRequests.size(), 1u);
}

// A control's own OnEvent that throws stops the event before its subscribers.
TEST(HandlerFaultGuardTests, AControlWhoseOwnHandlingThrowsStopsTheEvent)
{
    class FailingControl final : public UIElement
    {
      public:
        void OnEvent(UIEvent&) override { throw std::runtime_error("control failed"); }
    };
    RecordingHost host;
    FailingControl control;
    bool subscriberRan = false;
    control.RegisterEventHandler(kEventMouseUp, [&](UIEvent&) { subscriberRan = true; });

    UIEvent e{};
    e.Id = kEventMouseUp;
    ASSERT_NO_THROW(control.DispatchEvent<kEventMouseUp>(e));
    EXPECT_TRUE(e.Handled);
    EXPECT_FALSE(subscriberRan);
    ASSERT_EQ(host.Notices.size(), 1u);
    EXPECT_NE(host.Notices[0].find("FailingControl"), std::string::npos) << host.Notices[0];
}

// A held capture whose move handler throws is released, and the press ends.
TEST(HandlerFaultGuardTests, ACaptureWhoseMoveHandlerThrowsIsReleased)
{
    PointerFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";
    RecordingHost host;
    f.Btn->RegisterEventHandler(kEventMouseDown, [&](UIEvent& e) { e.Capture(f.Btn); });
    ThrowOnce throwOnce;
    f.Btn->RegisterEventHandler(kEventMouseMove, [&](UIEvent&) { throwOnce(); });

    f.Ui->OnMouseButton(0, true);
    ASSERT_TRUE(f.Ui->IsMouseCaptured()) << "precondition: the press holds the capture";
    f.Ui->OnMouseMove(f.Btn->GetLayoutX() + 9.0f, f.Btn->GetLayoutY() + 6.0f);
    ASSERT_NO_THROW(f.Frame());

    EXPECT_FALSE(f.Ui->IsMouseCaptured());
    EXPECT_EQ(host.Notices.size(), 1u);
}

namespace
{
// A UI timer that arms itself again and throws on each tick, as a broken animation does.
struct FailingTicker
{
    Scheduler::IScheduler* Timers = nullptr;
    void operator()() const
    {
        Timers->ScheduleNext(*this);
        throw std::runtime_error("animation tick");
    }
};
} // namespace

// A UI timer is a handler of its own: when it fails during a drag, the drag goes on.
TEST(HandlerFaultGuardTests, ATimerThatFailsDuringADragLeavesTheDragAlone)
{
    PointerFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";
    RecordingHost host;
    std::vector<PointerCancelCause> cancels;
    f.Btn->RegisterEventHandler(kEventMouseDown, [&](UIEvent& e) { e.Capture(f.Btn); });
    f.Btn->RegisterEventHandler(kEventMouseCancel, [&](UIEvent& e) { cancels.push_back(e.CancelCause); });
    Scheduler::IScheduler* timers = f.Ui->GetScheduler();
    timers->ScheduleNext(FailingTicker{timers});

    ASSERT_NO_THROW(f.Ui->OnMouseButton(0, true));
    EXPECT_TRUE(f.Ui->IsMouseCaptured()) << "the press keeps the capture it asked for";
    f.Ui->OnMouseMove(f.Btn->GetLayoutX() + 9.0f, f.Btn->GetLayoutY() + 6.0f);
    ASSERT_NO_THROW(f.Frame());

    EXPECT_TRUE(f.Ui->IsMouseCaptured()) << "the drag keeps the capture";
    EXPECT_TRUE(cancels.empty()) << "no part of the drag is cancelled";
    EXPECT_EQ(host.Notices.size(), 1u) << "the timer gets its own notice";
}

TEST(HandlerFaultGuardTests, AKeyHandlerThatThrowsIsStoppedAndTheNextKeyIsDelivered)
{
    PointerFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";
    RecordingHost host;
    ThrowOnce throwOnce;
    int keys = 0;
    f.Field->RegisterEventHandler(kEventKeyDown,
                                  [&](UIEvent& e)
                                  {
                                      ++keys;
                                      throwOnce();
                                      e.Stop();
                                  });
    f.Ui->SetFocusById("field");

    bool consumed = false;
    ASSERT_NO_THROW(consumed = f.Ui->OnKey(Input::kKeyCode_A, /*press*/ 1, 0));
    EXPECT_TRUE(consumed) << "the failed key counts as handled, so no shortcut behind the UI acts on it too";
    EXPECT_TRUE(f.Ui->OnKey(Input::kKeyCode_A, /*press*/ 1, 0));
    EXPECT_EQ(keys, 2);
    EXPECT_EQ(host.Notices.size(), 1u);
}

TEST(HandlerFaultGuardTests, ATextHandlerThatThrowsIsStoppedAndTheNextCharacterIsDelivered)
{
    PointerFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";
    RecordingHost host;
    ThrowOnce throwOnce;
    int characters = 0;
    f.Field->RegisterEventHandler(kEventTextInput,
                                  [&](UIEvent& e)
                                  {
                                      ++characters;
                                      throwOnce();
                                      e.Stop();
                                  });
    f.Ui->SetFocusById("field");

    bool consumed = false;
    ASSERT_NO_THROW(consumed = f.Ui->OnChar(U'a'));
    EXPECT_TRUE(consumed);
    EXPECT_TRUE(f.Ui->OnChar(U'b'));
    EXPECT_EQ(characters, 2);
    EXPECT_EQ(host.Notices.size(), 1u);
}

TEST(HandlerFaultGuardTests, AWheelHandlerThatThrowsIsStoppedAndTheNextWheelIsDelivered)
{
    PointerFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";
    RecordingHost host;
    ThrowOnce throwOnce;
    int wheels = 0;
    f.Btn->RegisterEventHandler(kEventScroll,
                                [&](UIEvent& e)
                                {
                                    ++wheels;
                                    throwOnce();
                                    e.Stop();
                                });

    bool consumed = false;
    ASSERT_NO_THROW(consumed = f.Ui->OnScroll(0.0f, 1.0f));
    EXPECT_TRUE(consumed);
    EXPECT_TRUE(f.Ui->OnScroll(0.0f, 1.0f));
    EXPECT_EQ(wheels, 2);
    EXPECT_EQ(host.Notices.size(), 1u);
}

// A posted action that throws does not end the drain: the actions after it run, and so does the next drain.
TEST(HandlerFaultGuardTests, APostedActionThatThrowsLeavesTheDrainWhole)
{
    RecordingHost host;
    UI::UiDispatcher dispatcher;
    int ran = 0;
    dispatcher.Post([] { throw std::runtime_error("posted"); });
    dispatcher.Post([&] { ++ran; });

    ASSERT_NO_THROW(dispatcher.Drain());
    EXPECT_EQ(ran, 1);
    dispatcher.Post([&] { ++ran; });
    dispatcher.Drain();
    EXPECT_EQ(ran, 2) << "the drain is not stuck in its draining state";
    EXPECT_EQ(dispatcher.PendingCount(), 0u);
    EXPECT_EQ(host.Notices.size(), 1u);
}

// An element's posted action is its own handler, whatever the element wraps around it: an action that
// keeps failing uses up only its own log lines, and a second action that fails is logged and gets its
// own notice. PostAction and PostSafeAction both wrap their actions.
TEST(HandlerFaultGuardTests, EachPostedActionOfAnElementIsItsOwnHandler)
{
    RecordingHost host;
    FaultLogLines log;
    UIManager ui(nullptr);
    auto rootOwned = std::make_unique<UIElement>();
    UIElement* root = rootOwned.get();
    ui.SetRoot(std::move(rootOwned));
    UI::UiContextScope scope(ui.GetDispatcher(), nullptr);

    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(root->PostAction([] { throw std::runtime_error("first action"); }));
    ui.DrainDeferredActionsOnce();
    ASSERT_TRUE(root->PostAction([] { throw std::runtime_error("second action"); }));
    ASSERT_TRUE(root->PostSafeAction([] { throw std::runtime_error("third action"); }));
    ASSERT_TRUE(root->PostSafeAction([] { throw std::runtime_error("fourth action"); }));
    ui.DrainDeferredActionsOnce();

    EXPECT_EQ(host.Notices.size(), 4u) << "four pieces of code are four handlers";
    const std::vector<std::string> lines = log.Read();
    EXPECT_EQ(lines.size(), 13u) << "ten lines for the first action, then one for each other action";
    for (const char* text : {"second action", "third action", "fourth action"})
    {
        EXPECT_EQ(std::count_if(lines.begin(), lines.end(),
                                [text](const std::string& line) { return line.find(text) != std::string::npos; }),
                  1)
            << text;
    }
}

// Outside a UI update, PostSafeAction posts through the element's route, with a wrapper of its own: each
// action posted there is its own handler too.
TEST(HandlerFaultGuardTests, EachSafeActionPostedOutsideAnUpdateIsItsOwnHandler)
{
    RecordingHost host;
    UIManager ui(nullptr);
    auto rootOwned = std::make_unique<UIElement>();
    UIElement* root = rootOwned.get();
    ui.SetRoot(std::move(rootOwned));

    ASSERT_TRUE(root->PostSafeAction([] { throw std::runtime_error("first safe action"); }));
    ASSERT_TRUE(root->PostSafeAction([] { throw std::runtime_error("second safe action"); }));
    ui.DrainDeferredActionsOnce();

    EXPECT_EQ(host.Notices.size(), 2u) << "two pieces of code are two handlers";
}

// A UI timer that throws does not end the scheduler's pass: the tasks due after it run.
TEST(HandlerFaultGuardTests, AScheduledTaskThatThrowsLeavesTheOtherTasksToRun)
{
    RecordingHost host;
    UIManager ui(nullptr);
    Scheduler::IScheduler* scheduler = ui.GetScheduler();
    ASSERT_NE(scheduler, nullptr);
    int ran = 0;
    scheduler->ScheduleNext([] { throw std::runtime_error("timer"); });
    scheduler->ScheduleNext([&] { ++ran; });

    std::size_t processed = 0;
    ASSERT_NO_THROW(processed = scheduler->ProcessDue());
    EXPECT_EQ(processed, 2u);
    EXPECT_EQ(ran, 1);
    EXPECT_EQ(scheduler->PendingCount(), 0u);
    EXPECT_EQ(host.Notices.size(), 1u);
}

TEST(HandlerFaultGuardTests, APeriodicRefreshThatThrowsLeavesTheOtherRefreshesToRun)
{
    PointerFixture f;
    if (!f.Init())
        GTEST_SKIP() << "Device init failed";
    RecordingHost host;
    int ran = 0;
    const std::uint64_t failing = f.Ui->RegisterPeriodicRefresh([] { throw std::runtime_error("refresh"); });
    const std::uint64_t counting = f.Ui->RegisterPeriodicRefresh([&] { ++ran; });

    ASSERT_NO_THROW(f.Frame(1.0f));
    EXPECT_EQ(ran, 1);
    EXPECT_EQ(host.Notices.size(), 1u);
    f.Ui->UnregisterPeriodicRefresh(failing);
    f.Ui->UnregisterPeriodicRefresh(counting);
}

// The deferred scroll callbacks of the layout pass: one that throws leaves the other views' callbacks to run.
TEST(HandlerFaultGuardTests, AScrollCallbackThatThrowsLeavesTheOtherViewsToFlush)
{
    std::unique_ptr<Rendering::IDevice> dev = MakeHeadlessDevice();
    if (!dev)
        GTEST_SKIP() << "Device init failed";
    UiRgHarness rg(dev.get());
    UIRegistration::RegisterBuiltInControls();
    RecordingHost host;

    auto root = std::make_unique<UIElement>();
    root->SetId("root");
    std::vector<ScrollView*> views;
    for (const char* id : {"first", "second"})
    {
        auto view = std::make_unique<ScrollView>();
        view->SetId(id);
        auto tall = std::make_unique<UIElement>();
        tall->AddClass("tall");
        view->AddChild(std::move(tall));
        views.push_back(view.get());
        root->AddChild(std::move(view));
    }
    UIManager ui(dev.get());
    ui.SetRoot(std::move(root));
    const auto css = std::filesystem::temp_directory_path() / "ui_handler_fault_scroll.css";
    {
        std::ofstream f(css);
        f << R"(
#root { display: flex; width: 200px; height: 100px; }
#first { width: 100px; height: 100px; }
#second { width: 100px; height: 100px; }
.tall { width: 100px; height: 1000px; }
)";
    }
    ASSERT_TRUE(ui.AttachStyleFromFile(css.string()));
    ui.Update(0.0f, /*interactive=*/true);
    DriveUiRender(ui, rg);

    int secondFlushes = 0;
    views[0]->SetOnScrollChanged([](float, float) { throw std::runtime_error("scroll callback"); });
    views[1]->SetOnScrollChanged([&](float, float) { ++secondFlushes; });
    views[0]->SetScrollY(20.0f);
    views[1]->SetScrollY(20.0f);

    ASSERT_NO_THROW(ui.Update(0.0f, /*interactive=*/true));
    EXPECT_EQ(secondFlushes, 1);
    EXPECT_EQ(host.Notices.size(), 1u);
}

namespace
{
// An open popup whose close code throws on request.
class ClosingPopup final : public UIElement, public DismissablePopup
{
  public:
    explicit ClosingPopup(bool throws) : DismissablePopup(this), m_Throws(throws) {}

    bool IsPopupOpen() const override { return Open; }
    void DismissPopup() override
    {
        if (m_Throws)
            throw std::runtime_error("dialog cancel callback");
        Open = false;
    }

    bool Open = true;

  private:
    bool m_Throws;
};
} // namespace

// A popup whose dismissal throws is reported, and the other open popups still close.
TEST(HandlerFaultGuardTests, APopupWhoseDismissalThrowsLeavesTheOthersToClose)
{
    RecordingHost host;
    UIManager ui(nullptr);
    auto root = std::make_unique<UIElement>();
    auto failing = std::make_unique<ClosingPopup>(/*throws=*/true);
    auto closing = std::make_unique<ClosingPopup>(/*throws=*/false);
    ClosingPopup* failingPopup = failing.get();
    ClosingPopup* closingPopup = closing.get();
    root->AddChild(std::move(failing));
    root->AddChild(std::move(closing));
    ui.SetRoot(std::move(root));
    // Registration is the control's own job in production (OnOwnerManagerChanged); these are bare elements.
    ui.RegisterDismissablePopup(failingPopup);
    ui.RegisterDismissablePopup(closingPopup);

    ASSERT_NO_THROW(ui.DismissPopupsForOutsidePress(nullptr));
    EXPECT_FALSE(closingPopup->IsPopupOpen());
    ASSERT_NO_THROW(ui.DismissTopmostPopup()) << "Escape reaches the failing popup too";
    ASSERT_EQ(host.Notices.size(), 1u);
    EXPECT_NE(host.Notices[0].find("ClosingPopup"), std::string::npos) << host.Notices[0];
}

namespace
{
struct DraggedThing
{
    int Value = 0;
};

// A drop target whose CanDrop or PerformDrop throws on request.
class FailingDropTarget final : public UIElement, public UI::Interaction::IDropTarget
{
  public:
    bool AcceptsPayload(UI::Interaction::PayloadTypeId) const override { return true; }
    bool HitTestDropTarget(float, float, UI::Interaction::DropHit& out) const override
    {
        out.Location = UI::Interaction::DropLocation::OnEmptySpace;
        return true;
    }
    UI::Interaction::DropFeedback CanDrop(const UI::Interaction::DropRequest&) const override
    {
        if (ThrowOnCanDrop)
            throw std::runtime_error("can drop");
        return {.Allowed = true};
    }
    void PerformDrop(const UI::Interaction::DropRequest&) override { throw std::runtime_error("perform drop"); }
    void SetDropPreview(const UI::Interaction::DropPreviewState&) override {}

    bool ThrowOnCanDrop = false;
};
} // namespace

TEST(HandlerFaultGuardTests, ADropTargetThatThrowsWhileHoveredEndsTheSession)
{
    RecordingHost host;
    UI::Interaction::DragDropManager manager;
    FailingDropTarget target;
    target.ThrowOnCanDrop = true;
    manager.BeginDrag(UI::Interaction::DragPayload::Create(DraggedThing{1}));
    ASSERT_TRUE(manager.IsDragging());

    ASSERT_NO_THROW(manager.UpdateHover(&target, 5.0f, 5.0f));
    EXPECT_FALSE(manager.IsDragging()) << "a target that failed ends the session";
    EXPECT_EQ(manager.GetCurrentTargetElement(), nullptr);
    EXPECT_EQ(host.Notices.size(), 1u);
}

TEST(HandlerFaultGuardTests, ADropThatThrowsEndsTheSessionWhole)
{
    RecordingHost host;
    UI::Interaction::DragDropManager manager;
    FailingDropTarget target;
    manager.BeginDrag(UI::Interaction::DragPayload::Create(DraggedThing{1}));
    manager.UpdateHover(&target, 5.0f, 5.0f);
    ASSERT_EQ(manager.GetCurrentTargetElement(), &target) << "precondition: the target is hovered";

    ASSERT_NO_THROW(manager.CommitDrop(0));
    EXPECT_FALSE(manager.IsDragging());
    manager.BeginDrag(UI::Interaction::DragPayload::Create(DraggedThing{2}));
    EXPECT_TRUE(manager.IsDragging()) << "the next drag starts clean";
    ASSERT_EQ(host.Notices.size(), 1u);
    EXPECT_NE(host.Notices[0].find("FailingDropTarget"), std::string::npos) << host.Notices[0];
}

namespace
{
// The calls that a drop target got. It belongs to the test, so a test can read it after the target is destroyed.
struct DropTargetCalls
{
    int Previews = 0;
    int Drops = 0;
    bool PreviewVisible = false;
};

// Accepts each drop and records its calls.
class RecordingDropTarget : public UIElement, public UI::Interaction::IDropTarget
{
  public:
    explicit RecordingDropTarget(DropTargetCalls& calls) : m_Calls(calls) {}

    bool AcceptsPayload(UI::Interaction::PayloadTypeId) const override { return true; }
    bool HitTestDropTarget(float, float, UI::Interaction::DropHit& out) const override
    {
        out.Location = UI::Interaction::DropLocation::OnEmptySpace;
        return true;
    }
    UI::Interaction::DropFeedback CanDrop(const UI::Interaction::DropRequest&) const override
    {
        return {.Allowed = true};
    }
    void PerformDrop(const UI::Interaction::DropRequest&) override { ++m_Calls.Drops; }
    void SetDropPreview(const UI::Interaction::DropPreviewState& state) override
    {
        ++m_Calls.Previews;
        m_Calls.PreviewVisible = state.Visible;
    }

  private:
    DropTargetCalls& m_Calls;
};

// A drag that was over a drop target when the target was destroyed, as when a panel rebuilds its rows.
struct DragOverADestroyedTarget
{
    DragOverADestroyedTarget()
    {
        auto target = std::make_unique<UITesting::OverwrittenWhenFreed<RecordingDropTarget>>(Calls);
        Manager.BeginDrag(UI::Interaction::DragPayload::Create(DraggedThing{1}));
        Manager.UpdateHover(target.get(), 5.0f, 5.0f);
        EXPECT_EQ(Calls.Previews, 1) << "the drag is not over the target; the test is vacuous";
    }

    DropTargetCalls Calls;
    UI::Interaction::DragDropManager Manager;
};
} // namespace

TEST(HandlerFaultGuardTests, ADragGoesOnToTheNextTargetAfterItsTargetIsDestroyed)
{
    RecordingHost host;
    DragOverADestroyedTarget drag;
    DropTargetCalls nextCalls;
    RecordingDropTarget next(nextCalls);

    drag.Manager.UpdateHover(&next, 6.0f, 5.0f);

    EXPECT_TRUE(drag.Manager.IsDragging()) << "the destroyed target ended the drag";
    EXPECT_EQ(drag.Manager.GetCurrentTargetElement(), &next);
    EXPECT_TRUE(nextCalls.PreviewVisible);
    EXPECT_EQ(drag.Calls.Previews, 1) << "the drag called the destroyed target";
    EXPECT_TRUE(host.Notices.empty());
}

TEST(HandlerFaultGuardTests, AReleaseAfterTheTargetIsDestroyedEndsTheDragAndDropsNothing)
{
    RecordingHost host;
    DragOverADestroyedTarget drag;

    drag.Manager.CommitDrop(0);

    EXPECT_FALSE(drag.Manager.IsDragging());
    EXPECT_EQ(drag.Manager.GetCurrentTargetElement(), nullptr);
    EXPECT_EQ(drag.Calls.Drops, 0);
    EXPECT_EQ(drag.Calls.Previews, 1) << "the release called the destroyed target";
    EXPECT_TRUE(host.Notices.empty());
}

TEST(HandlerFaultGuardTests, ACancelAfterTheTargetIsDestroyedEndsTheDrag)
{
    RecordingHost host;
    DragOverADestroyedTarget drag;

    drag.Manager.CancelDrag();

    EXPECT_FALSE(drag.Manager.IsDragging());
    EXPECT_EQ(drag.Calls.Previews, 1) << "the cancel called the destroyed target";
    EXPECT_TRUE(host.Notices.empty());
}
