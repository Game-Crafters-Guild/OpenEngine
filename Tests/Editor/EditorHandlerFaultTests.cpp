// The Editor's side of the UI fault guard: its host (HandlerFaultReporter) tells the user once for
// each failing handler, and a context menu's command that throws is stopped at the menu.

#include <gtest/gtest.h>

#include "Diagnostics/HandlerFaultReporter.h"
#include "EditorContextMenu/InterceptableContextMenu.h"
#include "SceneViewNoticeRecorder.h"
#include "UI/HandlerFaultGuard.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"

#include <memory>
#include <stdexcept>
#include <string>

using namespace GameEngine;

namespace
{

// A backend that keeps the command handler it is given and shows nothing.
class RecordingMenuBackend final : public INativeContextMenu
{
  public:
    explicit RecordingMenuBackend(CommandCallback* handler) : m_Handler(handler) {}

    void Clear() override {}
    uint32_t AddSubMenu(uint32_t, const std::string&) override { return 1; }
    void AddItem(uint32_t, const std::string&, uint32_t, uint32_t) override {}
    void AddSeparator(uint32_t) override {}
    void SetCommandHandler(CommandCallback cb) override { *m_Handler = std::move(cb); }
    void SetStateProvider(StateProviderCallback) override {}
    void SetItemEnabled(uint32_t, bool) override {}
    void SetItemChecked(uint32_t, bool) override {}
    void Show(Platform::Window*, int, int) override {}

  private:
    CommandCallback* m_Handler;
};

void DispatchMouseDown(UIElement& element)
{
    UIEvent e{};
    e.Id = kEventMouseDown;
    element.DispatchEvent(e);
}

} // namespace

// The notice is shown once for a handler that throws twice.
TEST(EditorHandlerFaultTests, AFailingHandlerShowsTheNoticeOnce)
{
    Editor::TestStubs::SceneViewNoticeCount() = 0;
    Editor::TestStubs::LastSceneViewNotice().clear();
    Editor::HandlerFaultReporter reporter;
    UIElement element;
    element.RegisterEventHandler(kEventMouseDown, [](UIEvent&) { throw std::runtime_error("asset row"); });

    ASSERT_NO_THROW(DispatchMouseDown(element));
    ASSERT_NO_THROW(DispatchMouseDown(element));

    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "An action failed and was stopped. Your scene is still open. Check your last change before you save. "
              "Details are in the Log panel.");
}

// Without a dump folder (no Editor main set one), the reporter writes no dump and says so with an empty path.
TEST(EditorHandlerFaultTests, NoDumpIsWrittenWithoutADumpFolder)
{
    Editor::HandlerFaultReporter reporter;
    EXPECT_TRUE(reporter.WriteFaultDump(UI::HandlerFault{"test handler", "test exception"}).empty());
}

// Every editor menu goes through InterceptableContextMenu: the command reaches its backend, and the
// automation's capture, under the guard, so the backend's own close step still runs after a throw.
TEST(EditorHandlerFaultTests, AMenuCommandThatThrowsIsStoppedAtTheMenu)
{
    INativeContextMenu::CommandCallback backendHandler;
    InterceptableContextMenu menu(std::make_unique<RecordingMenuBackend>(&backendHandler));
    int ran = 0;
    menu.SetCommandHandler(
        [&ran](uint32_t)
        {
            ++ran;
            throw std::runtime_error("menu command");
        });
    ASSERT_TRUE(backendHandler) << "the backend holds the guarded command";

    const std::uint64_t faultsBefore = UI::Detail::HandlerFaultCount();
    ASSERT_NO_THROW(backendHandler(1));
    ASSERT_NO_THROW(backendHandler(2));
    EXPECT_EQ(ran, 2) << "each command runs; each throw is stopped";
    EXPECT_EQ(UI::Detail::HandlerFaultCount() - faultsBefore, 2u);
}
