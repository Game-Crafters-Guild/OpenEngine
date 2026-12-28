#include "AssetCore/AssetTreeWalk.h"

#include "AssetCore/AssetIgnoreRules.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <utility>

namespace GameEngine
{

namespace
{
// The kind of an entry; `none` when it does not tell. The listing has the answer for a file. A folder is asked for
// itself, because is_directory goes through a Windows junction and could then walk round a loop.
std::filesystem::file_type KindOf(const std::filesystem::directory_entry& entry, std::error_code& error)
{
    return entry.is_regular_file(error) ? std::filesystem::file_type::regular : entry.symlink_status(error).type();
}

// True also for a folder that is there and gives no answer.
bool IsStillFolder(const std::filesystem::path& folder)
{
    std::error_code error;
    std::filesystem::path extended;
    const std::filesystem::file_type kind =
        std::filesystem::symlink_status(FileSystem::SystemPathOf(folder, extended), error).type();
    return kind == std::filesystem::file_type::directory || kind == std::filesystem::file_type::none;
}
} // namespace

std::error_code ReadAssetFolder(const std::filesystem::path& root, const std::filesystem::path& folder,
                                const AssetIgnoreRules& rules, AssetEntryVisitor visit)
{
    // The extended form reaches entries past the 260 characters of a plain Windows path.
    const std::filesystem::path extendedFolder = FileSystem::ExtendedLengthPath(folder);
    std::error_code listError;
    std::error_code kindError;
    std::filesystem::directory_iterator it(extendedFolder, listError);
    for (; !listError && it != std::filesystem::directory_iterator(); it.increment(listError))
    {
        std::error_code error;
        const std::filesystem::file_type kind = KindOf(*it, error);
        if (kind == std::filesystem::file_type::none)
            kindError = error;
        const bool isFolder = kind == std::filesystem::file_type::directory;
        if (!isFolder && kind != std::filesystem::file_type::regular)
            continue;
        std::filesystem::path path = FileSystem::SpelledUnderRoot(folder, extendedFolder, it->path());
        if (isFolder ? rules.ShouldIgnoreDirectory(path, root) : rules.ShouldIgnoreFile(path, root))
            continue;
        if (visit(path, *it, isFolder) == AssetWalkStep::Stop)
            return {};
    }
    return listError ? listError : kindError;
}

std::vector<std::filesystem::path> WalkAssetTree(const std::filesystem::path& root, const AssetIgnoreRules& rules,
                                                 AssetEntryVisitor visit)
{
    std::vector<std::filesystem::path> unread;
    bool isStopped = false;
    std::vector<std::filesystem::path> pending{root};
    const auto take = [&](std::filesystem::path& path, const std::filesystem::directory_entry& entry, bool isFolder)
    {
        const AssetWalkStep step = visit(path, entry, isFolder);
        isStopped = step == AssetWalkStep::Stop;
        if (isFolder && step == AssetWalkStep::Continue)
            pending.push_back(std::move(path));
        return step;
    };
    while (!pending.empty() && !isStopped)
    {
        std::filesystem::path folder = std::move(pending.back());
        pending.pop_back();
        const std::error_code error = ReadAssetFolder(root, folder, rules, take);
        if (!error || (folder != root && !IsStillFolder(folder)))
            continue;
        Logger::Log::Warning("The asset folder '{}' cannot be read: {}. Its new files become assets at the next start "
                             "that can read it. Make it readable for this user, or name it in .assetignore.",
                             PathToUtf8(folder), FileSystem::SystemReason(error));
        unread.push_back(std::move(folder));
    }
    return unread;
}

std::vector<std::filesystem::path> ListAssetFiles(const std::filesystem::path& root, const AssetIgnoreRules& rules)
{
    std::vector<std::filesystem::path> files;
    const auto take = [&files](std::filesystem::path& path, const std::filesystem::directory_entry&, bool isFolder)
    {
        if (!isFolder)
            files.push_back(std::move(path));
        return AssetWalkStep::Continue;
    };
    (void)WalkAssetTree(root, rules, take);
    return files;
}

} // namespace GameEngine
