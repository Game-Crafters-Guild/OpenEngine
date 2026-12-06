#pragma once

namespace GameEngine::Input
{
class InputSystem;
}

namespace GameEngine::Editor
{
class WindowCursorLock;

/// Grants the game's pointer lock request (Input::InputSystem::LockPointer)
/// inside the editor, and applies the outcome to the window's cursor lock. The game
/// reads the outcome from Input::InputSystem::GetPointerLockState.
class GameViewPointerLock
{
  public:
    /// refused: the editor refuses every pointer lock that a game asks for, for the whole run
    /// (--refuse-pointer-lock). The game then reads PointerLockState::Pending, as when the Game View has no focus.
    explicit GameViewPointerLock(bool refused);

    /// Once a frame, after the session's input state for the frame is settled.
    /// gameViewCursorLock is the cursor lock of the window whose Game View is the active tab, or null.
    void Update(Input::InputSystem& runtimeInput, WindowCursorLock* gameViewCursorLock, bool playing);

    /// Every key an editor window receives, before it is routed. Never consumes.
    void OnKey(int key, int action);

    /// A press on the Game View's viewport.
    void OnGameViewPressed();

    /// The window of this cursor lock is about to be destroyed; the lock is never touched again.
    void ForgetCursorLock(const WindowCursorLock* cursorLock);

    /// Whether the game holds the pointer in this cursor lock's window now.
    bool IsLockedTo(const WindowCursorLock* cursorLock) const;

    /// Whether the editor started with --refuse-pointer-lock.
    bool IsRefused() const;

  private:
    friend struct GameViewPointerLockTestAccess;
    // One frame of the grant rule with this lock's refusal, hand-back and events, and the window
    // facts as parameters. Returns whether the rule grants the lock. Update calls it; it touches no window.
    bool StepGrantRule(const Input::InputSystem& runtimeInput, bool gameViewActive, bool windowFocused, bool playing);

    const bool m_Refused;
    // Null while unlocked: the rule's Locked state is m_LockedCursor != nullptr.
    WindowCursorLock* m_LockedCursor = nullptr;
    // The pointer was handed back to the editor while the game still asks.
    bool m_HandedBack = false;
    // Events since the last Update, read by the next one.
    bool m_EscapePressed = false;
    bool m_GameViewPressed = false;
};

} // namespace GameEngine::Editor
