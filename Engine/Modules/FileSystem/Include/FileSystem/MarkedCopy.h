#pragma once

#include <cstdint>
#include <filesystem>

// A copy of a project that is known as unfinished when a closed page or a crash of the browser stops it. The browser's
// storage has no rename of a folder, so a copy cannot be made beside its place and then moved there.
namespace GameEngine::FileSystem
{

/// What a folder says about a copy into it.
enum class CopyMarker : std::uint8_t
{
    None,       // no marker, or one without its whole text: no copy began, or the last one is whole
    Whole,      // a copy did not finish. The folder holds nothing of the user, because the editor opens none like it
    Unreadable, // the system does not say which of the two it is, so do not open the folder and change nothing in it
};

/// Reads Platform::kUnfinishedCopyMarker in `folder`.
CopyMarker ReadCopyMarker(const std::filesystem::path& folder);

/// Makes the folder `to` a copy of the folder `from`, with Platform::kUnfinishedCopyMarker in it until the copy is
/// whole. What `to` had is deleted, so ask IsFreeForCopy or the user first, and let no other copy write to it. False,
/// with the reason in the Log, when the copy fails. When the marker cannot be read or written whole, the files in `to`
/// are as they were. Else `to` is gone, or is still marked when the system does not delete it.
[[nodiscard]] bool CopyTreeMarked(const std::filesystem::path& from, const std::filesystem::path& to);

/// True when the folder `folder` holds nothing of the user: it is an unfinished copy, or it has no entry but a marker.
/// False also when the system does not list it or does not give the text of its marker.
bool IsFreeForCopy(const std::filesystem::path& folder);

/// What CopySeedProject did.
enum class SeedProjectCopy : std::uint8_t
{
    Kept,   // a project is there, and it belongs to the user
    Copied, // the destination is a new copy of the seed
    Failed, // the Log has the reason
};

/// Copies `seed`, a project that comes with the editor, to `destination`, so that a new library has a project to open.
/// A project that is there stays unless `replace` is set. A copy that an earlier start did not finish holds nothing of
/// the user: this start deletes it with its marker and copies again. The marker of a copy that runs in another tab
/// looks the same, so the caller must keep the other tabs out.
SeedProjectCopy CopySeedProject(const std::filesystem::path& seed, const std::filesystem::path& destination,
                                bool replace);

} // namespace GameEngine::FileSystem
