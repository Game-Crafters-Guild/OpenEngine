#pragma once

#include "Mathematics/Vector2.h"

#include <filesystem>
#include <vector>

namespace GameEngine::Platform
{

/// The step of a drag of files from another program, such as the system's file browser, over a window.
enum class FileDragPhase
{
    Enter, ///< The drag came over the window.
    Over,  ///< The drag moved over the window, or stayed over it.
    Leave, ///< The drag left the window, or the user cancelled it.
    Drop,  ///< The user released the drag over the window.
};

/// One step of a file drag over a window, raised by Window::SetFileDragHandler on the main thread.
/// Windows raises every phase. macOS, Linux and the web raise only Drop, at the release.
struct FileDragEvent
{
    FileDragPhase Phase = FileDragPhase::Drop;
    /// The pointer in window client coordinates, the space of the mouse-move handler. Zero for Leave.
    Mathematics::Vector2 Position;
    /// The dragged files and folders, for Enter and Drop. Untrusted: a path can name anything.
    std::vector<std::filesystem::path> Paths;
};

} // namespace GameEngine::Platform
