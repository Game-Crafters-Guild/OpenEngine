#pragma once

#include <functional>
#include <memory>

namespace GameEngine
{
class DeferredActionQueue;
class DockNode;
class DockingManager;
class UIManager;

namespace Editor
{
class PlayModeManager;

/// Collapses the main editor dock layout to the Game View and expands the main window while the
/// game plays. Every method runs on the main thread.
class PlayModeFullscreen
{
  public:
    /// Callbacks into the main editor window and dock model. Non-owning: pointers returned by
    /// GetDocking and GetUi stay valid while the main window is alive.
    struct Host
    {
        std::function<bool()> HasWindow;
        std::function<DockingManager*()> GetDocking;
        std::function<UIManager*()> GetUi;
        std::function<void(bool)> SetWindowFullscreen;
        std::function<void()> FocusWindowIfAllowed;
    };

    explicit PlayModeFullscreen(Host host);
    ~PlayModeFullscreen();

    PlayModeFullscreen(const PlayModeFullscreen&) = delete;
    PlayModeFullscreen& operator=(const PlayModeFullscreen&) = delete;

    /// Sets whether the next Play entry expands into fullscreen.
    void SetEnabledOnEnter(bool enabled);
    /// True when the next Play entry expands into fullscreen.
    bool IsEnabledOnEnter() const;
    /// True while the editor is in the play-fullscreen layout.
    bool IsActive() const;
    /// Returns the dock layout saved before entering play fullscreen, or nullptr when inactive.
    const DockNode* GetSavedDockLayout() const;

    /// True when fullscreen-on-play is enabled, play fullscreen is inactive, and a main window exists.
    bool CanEnter() const;
    /// Saves the dock layout, collapses it to the Game View, and switches the main window to fullscreen.
    void Enter();
    /// Leaves window fullscreen and restores the dock layout saved by Enter.
    void Exit();
    /// Waits on the play entry gate while scripts build and stops when the latest build failed; otherwise queues a
    /// Play entry that enters fullscreen only after PlayModeManager enters Play or Paused. Callers keep *this,
    /// playMode, and preUiActions alive until a held or queued entry runs or clears.
    void RequestEnterAndPlay(PlayModeManager& playMode, DeferredActionQueue& preUiActions);
    /// Re-applies Game View focus for the remaining frames after Enter.
    void TickFocus();

  private:
    bool HasWindow() const;
    bool HoldOnEntryGate(PlayModeManager& playMode, DeferredActionQueue& preUiActions);
    void ExecuteDeferredEnterAndPlay(PlayModeManager& playMode, DeferredActionQueue& preUiActions);

    Host m_Host;
    bool m_EnabledOnEnter = false;
    bool m_Active = false;
    int m_FocusFrames = 0;
    std::unique_ptr<DockNode> m_SavedDockLayout;
};

} // namespace Editor
} // namespace GameEngine
