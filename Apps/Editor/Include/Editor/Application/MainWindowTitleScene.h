#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace GameEngine::Editor
{
/// The scene that the main window's titles were last built from: its path and the name the scene was
/// given. The titles print the given name, else the path's file name. The editor reads it every frame,
/// so a frame in which neither changed copies nothing.
class MainWindowTitleScene
{
  public:
    /// Returns true when `scenePath` or `givenName` differs from the last call's (both start empty), and
    /// then keeps a copy of them. The compare is byte for byte, so a new spelling of a path counts as a change.
    bool Update(const std::optional<std::filesystem::path>& scenePath, const std::optional<std::string>& givenName);

  private:
    std::optional<std::filesystem::path> m_ScenePath;
    std::optional<std::string> m_GivenName;
};
} // namespace GameEngine::Editor
