#pragma once

#include <functional>

namespace GameEngine::Editor
{
class EditorChangeNotifications;
class UndoRedoService;

/// The Day Cycle window's dock id.
inline constexpr const char* kDayCycleWindowPanelId = "DayCycle";

/// Registers the Day Cycle window over the undo history, the change notifications, the editor's selection
/// (EditorUI::EditorSelectedEntities) and whether the editor plays. A project switch closes the profiles'
/// working copies, so the window never shows or saves the previous project's profile.
void RegisterDayCycleWindow(UndoRedoService* undo, EditorChangeNotifications& notifications,
                            std::function<bool()> isPlaying);

} // namespace GameEngine::Editor
