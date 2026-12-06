#include "Startup/WindowForegroundRule.h"

namespace GameEngine::Editor::Startup
{
WindowForegroundRule::WindowForegroundRule(bool startedUnfocused)
    : m_StartedUnfocused(startedUnfocused)
{
}

bool WindowForegroundRule::MayAskForForeground(bool editorWindowFocused) const
{
    return !m_StartedUnfocused || editorWindowFocused;
}
} // namespace GameEngine::Editor::Startup
