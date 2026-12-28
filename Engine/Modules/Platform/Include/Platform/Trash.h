#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace GameEngine::Platform
{

/// What MoveToTrash did with one file or folder.
enum class TrashResult : uint8_t
{
    Moved,          ///< The trash has it.
    NoTrash,        ///< It is still there. Its place has no trash, as a network drive of Windows or a browser.
    DeletedForGood, ///< It is gone, and the trash does not have it. Windows does this with what is larger than its bin.
    Failed,         ///< It, or a part of a folder, is still there, for example because a program has it open.
};

/// The name of the trash in a sentence for the user.
#if defined(_WIN32)
inline constexpr const char* kTrashName = "the Recycle Bin";
#else
inline constexpr const char* kTrashName = "the trash";
#endif

/// Moves each file or folder of `paths` to the trash of the system, where the user can take it back outside the editor,
/// and gives one answer for each path, in the same order. Give all paths of a delete in one call: a question to the
/// system can take a tenth of a second on a network drive. What an undo needs must be copied before the call, because
/// of DeletedForGood.
[[nodiscard]] std::vector<TrashResult> MoveToTrash(std::span<const std::filesystem::path> paths);

} // namespace GameEngine::Platform
