#include "FileSystem/MarkedCopy.h"

#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "FolderEntries.h"

#include "Logger/Logger.h"
#include "Platform/UnfinishedCopyMarker.h"
#include "Types/PathUtils.h"

#include <cstddef>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

namespace GameEngine::FileSystem
{
namespace
{

// Deletes each entry of `folder` but `marker`, so that a stop in the middle leaves the folder marked.
void RemoveAllButMarker(const std::filesystem::path& folder, const std::filesystem::path& marker, std::error_code& ec)
{
    std::vector<std::filesystem::path> entries;
    for (const auto& entry : FolderEntries(folder, ec))
    {
        if (entry.path().filename() != marker.filename())
            entries.push_back(entry.path());
    }
    for (std::size_t index = 0; !ec && index < entries.size(); ++index)
        std::filesystem::remove_all(entries[index], ec);
}

std::string CauseText(const std::error_code& ec)
{
    return ec ? " (" + SystemReason(ec) + ")" : std::string();
}

// Puts `marker` into `folder`. False when the marker is not whole after that; the copy must not begin then, because
// nothing would mark a folder that it leaves unfinished.
bool MarkAsUnfinished(const std::filesystem::path& folder, const std::filesystem::path& marker)
{
    // A second write can cut a marker that is whole, or one that cannot be read and can be whole.
    if (const CopyMarker before = ReadCopyMarker(folder); before != CopyMarker::None)
        return before == CopyMarker::Whole;
    std::ofstream(marker, std::ios::binary) << Platform::kUnfinishedCopyText;
    if (ReadCopyMarker(folder) == CopyMarker::Whole)
        return true;
    std::error_code ignored;
    std::filesystem::remove(marker, ignored); // marks nothing
    return false;
}

} // namespace

bool CopyTreeMarked(const std::filesystem::path& from, const std::filesystem::path& to)
{
    const std::filesystem::path folder = ExtendedLengthPath(to);
    const std::filesystem::path marker = folder / Platform::kUnfinishedCopyMarker;
    std::error_code ec;
    const bool isNew = std::filesystem::create_directories(folder, ec);
    if (ec || !MarkAsUnfinished(folder, marker))
    {
        LOG_ERROR("FileSystem: '{}' cannot take a copy of '{}'{}. Make sure that you can read and write the files in "
                  "it and that the storage has free space.",
                  PathToUtf8(to), PathToUtf8(from), CauseText(ec));
        if (isNew)
            std::filesystem::remove(folder, ec);
        return false;
    }
    RemoveAllButMarker(folder, marker, ec);
    if (!ec && CopyTree(from, to))
    {
        std::filesystem::remove(marker, ec);
        if (!ec)
            return true;
    }
    LOG_ERROR("FileSystem: the copy of '{}' to '{}' did not finish{}. Make sure that the storage has free space, then "
              "copy again.",
              PathToUtf8(from), PathToUtf8(to), CauseText(ec));
    RemoveAllButMarker(folder, marker, ec);
    if (!ec)
        std::filesystem::remove_all(folder, ec);
    if (ec)
        LOG_ERROR("FileSystem: '{}' stays as an unfinished copy{}", PathToUtf8(to), CauseText(ec));
    return false;
}

CopyMarker ReadCopyMarker(const std::filesystem::path& folder)
{
    std::string text;
    if (ReadFileTextShared(folder / Platform::kUnfinishedCopyMarker, text))
        return text == Platform::kUnfinishedCopyText ? CopyMarker::Whole : CopyMarker::None;
    // An error of the browser's storage can read as "not found", so only the list of the folder shows that no marker is
    // there.
    std::error_code ec;
    for (const auto& entry : FolderEntries(ExtendedLengthPath(folder), ec))
    {
        if (entry.path().filename() == Platform::kUnfinishedCopyMarker)
            return CopyMarker::Unreadable;
    }
    return !ec || ec == std::errc::no_such_file_or_directory ? CopyMarker::None : CopyMarker::Unreadable;
}

bool IsFreeForCopy(const std::filesystem::path& folder)
{
    if (const CopyMarker marker = ReadCopyMarker(folder); marker != CopyMarker::None)
        return marker == CopyMarker::Whole;
    std::error_code ec;
    for (const auto& entry : FolderEntries(ExtendedLengthPath(folder), ec))
    {
        if (entry.path().filename() != Platform::kUnfinishedCopyMarker)
            return false;
    }
    return !ec;
}

SeedProjectCopy CopySeedProject(const std::filesystem::path& seed, const std::filesystem::path& destination,
                                bool replace)
{
    // An error of the browser's storage can read as "not found", so only the list of the folder shows that no project
    // is there: a list that fails keeps the folder.
    std::error_code ec;
    const bool isNew = std::filesystem::create_directories(destination, ec);
    if (ec)
    {
        LOG_ERROR("FileSystem: the folder '{}' for the sample project was not made ({})", PathToUtf8(destination),
                  SystemReason(ec));
        return SeedProjectCopy::Failed;
    }
    if (ReadCopyMarker(destination) == CopyMarker::Unreadable)
    {
        LOG_ERROR("FileSystem: the sample project was not copied to '{}', because its file '{}' cannot be read. The folder "
                  "stays as it is.",
                  PathToUtf8(destination), Platform::kUnfinishedCopyMarker);
        return SeedProjectCopy::Failed;
    }
    if (!replace && !IsFreeForCopy(destination))
        return SeedProjectCopy::Kept;
    if (CopyTreeMarked(seed, destination))
        return SeedProjectCopy::Copied;
    if (isNew)
        std::filesystem::remove(destination, ec); // an empty folder would open as a project
    return SeedProjectCopy::Failed;
}

} // namespace GameEngine::FileSystem
