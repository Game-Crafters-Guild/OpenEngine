#pragma once

#include <filesystem>
#include <vector>

namespace GameEngine::Editor
{

class IEditorCommand;
class UndoRedoService;

/// The notice about deleted files that the trash of the system does not have, so only the undo of their delete brings
/// them back. It names the files and stays until the user closes it or an undo brings them back. While the delete of
/// one of them is the newest step, it has an Undo button. Main thread only.
namespace NotInTrashNotice
{
/// `step` deleted `files`. `history` gets the step, and the Undo button undoes it there; null for no button. The files
/// of a second call for `step` take the place of the first ones.
void Add(const IEditorCommand& step, std::vector<std::filesystem::path> files, UndoRedoService* history);

/// `files` were deleted without a copy, so nothing brings them back.
void AddGoneForGood(std::vector<std::filesystem::path> files);

/// The files of `step` are back.
void Remove(const IEditorCommand& step);

/// `step` leaves the history. The copies of its files go with it, or stay in the project when `keepsCopies`: an undo
/// could not bring the files back, and the Log has the folder of the copies.
void OnStepGone(const IEditorCommand& step, bool keepsCopies);
} // namespace NotInTrashNotice

} // namespace GameEngine::Editor
