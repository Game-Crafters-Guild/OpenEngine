#pragma once

namespace GameEngine::Editor::Startup
{
/// Decides when an editor window path may ask the operating system for the focus: always without
/// --start-unfocused, else only while an editor window holds the keyboard focus.
class WindowForegroundRule
{
  public:
    WindowForegroundRule() = default;
    explicit WindowForegroundRule(bool startedUnfocused);

    /// True when the path may ask for the focus or the foreground now.
    bool MayAskForForeground(bool editorWindowFocused) const;

  private:
    bool m_StartedUnfocused = false;
};
} // namespace GameEngine::Editor::Startup
