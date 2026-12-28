#pragma once

#include "UI/UIElement.h"

#include <functional>
#include <string>

namespace GameEngine
{

// Crash-recovery prompt shown when opening a scene that has autosave staging
// left over from an unclean shutdown. Two explicit, honestly-labeled buttons:
// Restore (promote the autosaved work) / Discard (delete the autosaved work that
// is still staged, then open the scene). No Escape shortcut — Discard is
// destructive, so dismissing the prompt must be a deliberate click.
class RestoreSceneBackupModal final : public UIElement
{
  public:
    RestoreSceneBackupModal();

    // Enter answers Restore only when `enterRestores` is true: pass false when neither answer is the safe one.
    // False, with one error that names the layout, when the layout did not load: then nothing shows.
    bool Show(const std::string& title, const std::string& message, bool enterRestores);
    // Hides the dialog and drops both answers: a hidden dialog answers nothing, also through a focused button.
    void Hide();
    bool IsVisible() const { return m_Visible; }

    void SetOnRestore(std::function<void()> cb) { m_OnRestore = std::move(cb); }
    void SetOnDiscard(std::function<void()> cb) { m_OnDiscard = std::move(cb); }

    // Programmatic equivalents of the buttons (debug-server respond_modal).
    void ChooseRestore() { OnRestoreClicked(); }
    void ChooseDiscard() { OnDiscardClicked(); }

  private:
    friend struct RestoreSceneBackupModalTestAccess;

    void OnRestoreClicked();
    void OnDiscardClicked();

    UIElement* m_Backdrop = nullptr;
    UIElement* m_Title = nullptr;
    UIElement* m_Message = nullptr;
    UIElement* m_Restore = nullptr;

    bool m_Visible = false;
    bool m_EnterRestores = true;

    std::function<void()> m_OnRestore;
    std::function<void()> m_OnDiscard;
};

} // namespace GameEngine
