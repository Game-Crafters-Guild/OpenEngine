#pragma once

#include "UI/UIElement.h"

#include <cstdint>

namespace GameEngine::EditorUI
{

/// A round mark for the state of a setup or a check: one class per state (status-dot-<state>), in the
/// setup step marks' colors (StatusDot.css). Always put the state in words beside it or in a tooltip.
/// A layout declares it as <StatusDot />.
class StatusDot : public UIElement
{
public:
    enum class State : uint8_t
    {
        /// Nothing is known yet: no check has run.
        Idle,
        /// A look or a check runs.
        Running,
        Ready,
        /// Ready with a limit the user should know.
        Warning,
        Failed,
    };

    StatusDot();

    /// Replaces the state class; no other state class stays on the dot.
    void SetState(State state);

private:
    State m_State = State::Idle;
};

} // namespace GameEngine::EditorUI
