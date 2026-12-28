#include "Assets/SystemFileDrag.h"

#include "Core/WindowInputRouter.h"
#include "Editor/DragDropPayloads.h"
#include "Logger/Logger.h"
#include "Platform/FileDragEvent.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/UIManager.h"

#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
using UI::Interaction::DragDropManager;

// The files and folders of the drag that exist, absolute and normalized. The list comes from another program.
std::vector<std::filesystem::path> ExistingPaths(const std::vector<std::filesystem::path>& paths)
{
    std::vector<std::filesystem::path> existing;
    existing.reserve(paths.size());
    for (const std::filesystem::path& path : paths)
    {
        if (path.empty())
            continue;
        std::error_code error;
        std::filesystem::path absolute = std::filesystem::absolute(path, error);
        if (error)
            absolute = path;
        if (std::filesystem::exists(absolute, error))
            existing.push_back(absolute.lexically_normal());
    }
    return existing;
}

// Begins the session that carries `paths` (not empty), in place of any session of the window.
void BeginSession(DragDropManager& dragDrop, std::vector<std::filesystem::path> paths)
{
    AssetPathsDragPayload files;
    files.displayLabel = paths.size() == 1 ? PathToUtf8(paths.front().filename())
                                           : PathToUtf8(paths.front().filename()) + " + " +
                                                 std::to_string(paths.size() - 1);
    files.paths = std::move(paths);
    // A drop from another program imports a copy and never moves the user's files.
    files.copyOnly = true;
    UI::Interaction::DragPayload payload = UI::Interaction::DragPayload::Create(files);
    payload.DisplayLabel = files.displayLabel;
    payload.GhostIconKind = UI::Interaction::DragGhostIconKind::AssetFile;
    UI::Interaction::DragSessionContext context;
    context.DrivenBySystemDrag = true;
    // A platform that staged the files in transient storage frees them once the session ends.
    context.OnDragEnded = [staged = files.paths] { Platform::ReleaseTransientFiles(staged); };
    dragDrop.BeginDrag(std::move(payload), std::move(context));
}

bool OwnsSession(const DragDropManager& dragDrop)
{
    return dragDrop.IsDragging() && dragDrop.GetContext().DrivenBySystemDrag;
}

// Ends the session of the system drag with no drop.
void CancelSession(DragDropManager& dragDrop)
{
    const std::function<void()> onDragEnded = dragDrop.GetContext().OnDragEnded;
    dragDrop.CancelDrag();
    if (onDragEnded)
        onDragEnded();
}

// Moves the pointer of `ui` to the client point. Returns whether the target that the last hover resolved
// takes the files; the next update of `ui` resolves the target under the new point.
bool MovePointer(Platform::Window* window, UIManager& ui, const DragDropManager& dragDrop,
                 Mathematics::Vector2 clientPoint)
{
    float x = clientPoint.x;
    float y = clientPoint.y;
    WindowInputRouter::ClientToUiLogical(window, &ui, clientPoint.x, clientPoint.y, x, y);
    ui.OnMouseMove(x, y);
    return dragDrop.GetCurrentFeedback().Allowed;
}

// Moves the pointer and resolves the drop target under it now, with one update of `ui`. For Enter and Drop,
// whose answer and drop must be for their own point. Returns whether that target takes the files.
bool ResolveAt(Platform::Window* window, UIManager& ui, const DragDropManager& dragDrop,
               Mathematics::Vector2 clientPoint)
{
    MovePointer(window, ui, dragDrop, clientPoint);
    ui.Update(0.0f, /*interactive=*/true);
    return dragDrop.GetCurrentFeedback().Allowed;
}

bool DropFiles(Platform::Window* window, UIManager& ui, DragDropManager& dragDrop, const Platform::FileDragEvent& event)
{
    const std::vector<std::filesystem::path> existing = ExistingPaths(event.Paths);
    if (existing.empty())
    {
        if (OwnsSession(dragDrop))
            CancelSession(dragDrop);
        return false;
    }
    Logger::Log::Info("Editor: received a file drop from another program with {} path(s)", existing.size());
    // The session takes the list of the release; a platform that reports only the release starts it here.
    BeginSession(dragDrop, existing);
    const bool taken = ResolveAt(window, ui, dragDrop, event.Position);
    if (!taken)
        Logger::Log::Info("Editor: the file drop was ignored because no drop target under the pointer takes files");
    // The other program waits for this step to return, so the target copies the files in the next UI update.
    dragDrop.RequestCommit();
    return taken;
}
} // namespace

bool RouteSystemFileDrag(Platform::Window* window, UIManager& ui, const Platform::FileDragEvent& event)
{
    DragDropManager* dragDrop = ui.GetDragDropManager();
    if (!dragDrop)
        return false;
    switch (event.Phase)
    {
    case Platform::FileDragPhase::Enter:
    {
        std::vector<std::filesystem::path> existing = ExistingPaths(event.Paths);
        if (existing.empty())
            return false;
        BeginSession(*dragDrop, std::move(existing));
        return ResolveAt(window, ui, *dragDrop, event.Position);
    }
    case Platform::FileDragPhase::Over:
        return OwnsSession(*dragDrop) && MovePointer(window, ui, *dragDrop, event.Position);
    case Platform::FileDragPhase::Leave:
        if (OwnsSession(*dragDrop))
        {
            CancelSession(*dragDrop);
            // The pointer is outside the window, or the drag ended over it with no drop.
            ui.OnCursorEnter(false);
        }
        return false;
    case Platform::FileDragPhase::Drop:
        return DropFiles(window, ui, *dragDrop, event);
    }
    return false;
}

} // namespace GameEngine::Editor
