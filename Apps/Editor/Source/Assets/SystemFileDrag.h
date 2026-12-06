#pragma once

namespace GameEngine
{
class UIManager;
namespace Platform
{
class Window;
struct FileDragEvent;
} // namespace Platform
} // namespace GameEngine

namespace GameEngine::Editor
{

/// Drives the drag session of `ui` from one step of a drag of files from another program over its
/// window, so a drop target shows its frame during the drag as it does for a drag from the Assets panel.
/// Enter begins a session that carries the existing files of the drag (Editor::AssetPathsDragPayload,
/// copy only) and is marked DrivenBySystemDrag. Enter and Drop run one update of `ui` to resolve the target
/// at their point; Over only moves the pointer, and the frame's own update resolves it. Leave ends the
/// session with no drop.
/// Drop resolves the target at its point and returns; the next update of `ui` commits the drop once.
/// A platform that reports only Drop gets the whole session from that one step.
/// @param window The window of `ui`, for the client-to-UI scale; null keeps client pixels.
/// @return Whether the resolved drop target takes the files (for Over, the target of the last update);
/// false for Leave.
/// Main thread, outside UI event dispatch.
bool RouteSystemFileDrag(Platform::Window* window, UIManager& ui, const Platform::FileDragEvent& event);

} // namespace GameEngine::Editor
