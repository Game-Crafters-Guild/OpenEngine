#pragma once

#include <cstddef>
#include <functional>
#include <string>

namespace GameEngine::Editor::TestStubs
{

/// The text of the last ShowSceneViewNotice call in EditorTests, where SceneViewLeafStubs.cpp records
/// the notice in place of the Scene View overlay. A test clears it before the action it checks. In the
/// targets that link SceneViewNoticeDialogStub.cpp, only this function and SceneViewNoticeCount exist.
std::string& LastSceneViewNotice();

/// The button of the last notice: its label, its tooltip and what a click does. All are empty after a
/// notice with no button.
struct RecordedNoticeAction
{
    std::string Label;
    std::string Tooltip;
    std::function<void()> OnInvoke;
    std::function<bool()> IsShown; // of the first button of a standing notice; empty: always
};
RecordedNoticeAction& LastSceneViewNoticeAction();

/// A standing notice of ShowSceneViewStandingNotice: its text and its two buttons. All are empty after
/// ClearSceneViewStandingNotice.
struct RecordedStandingNotice
{
    std::string Text;
    RecordedNoticeAction First;
    RecordedNoticeAction Second;
};
RecordedStandingNotice& SceneViewStandingNotice(); // about a kept backup
RecordedStandingNotice& ChangedSceneFileNotice();
RecordedStandingNotice& StandingNotInTrashNotice();
RecordedStandingNotice& ReloadedSceneNotice();
RecordedStandingNotice& StandingBrokenSettingsNotice();

/// The count of notices shown, with or without a button. A test sets it to 0 before the action it counts.
std::size_t& SceneViewNoticeCount();

/// Whether the stubbed Scene View is on screen (defaults to true). When false, ShowSceneViewNoticeOrDialog and
/// ShowSceneViewStandingNotice with a dialog title invoke the dialog registered via SetSceneViewNoticeDialog.
bool& SceneViewOnScreen();

/// Sets SceneViewOnScreen until it goes out of scope.
class ScopedSceneViewOnScreen
{
  public:
    explicit ScopedSceneViewOnScreen(bool onScreen) : m_Previous(SceneViewOnScreen())
    {
        SceneViewOnScreen() = onScreen;
    }
    ~ScopedSceneViewOnScreen() { SceneViewOnScreen() = m_Previous; }
    ScopedSceneViewOnScreen(const ScopedSceneViewOnScreen&) = delete;
    ScopedSceneViewOnScreen& operator=(const ScopedSceneViewOnScreen&) = delete;

  private:
    bool m_Previous;
};

} // namespace GameEngine::Editor::TestStubs
