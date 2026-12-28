#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"

#include "FolderEntries.h"
#include "TemporarySiblingName.h"

#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include <cassert>
#include <new>
#include <optional>
#include <string>
#include <system_error>

namespace GameEngine::FileSystem
{
namespace
{
// Removes the temporary siblings in `directory` whose writer no longer runs and whose target's name ends
// in `targetName`, or, with `wholeTargetName`, is `targetName`.
std::size_t RemoveOrphans(const std::filesystem::path& directory, std::string_view targetName, bool wholeTargetName)
{
    assert(!NoFileIoScope::IsOn() && "RemoveOrphanedTemporaryFiles lists a folder inside a NoFileIoScope mark");
    const uint64_t self = Platform::GetCurrentProcessId();
    std::size_t removed = 0;
    std::error_code ignored; // the next sweep removes what a listing that fails leaves
    for (const auto& entry : FolderEntries(ExtendedLengthPath(directory), ignored))
    {
        const std::string name = PathToUtf8(entry.path().filename());
        const std::optional<TemporarySiblingName> temporary = ReadTemporarySiblingName(name);
        if (!temporary)
            continue;
        const bool isOfTarget =
            wholeTargetName ? temporary->Target == targetName : temporary->Target.ends_with(targetName);
        if (!isOfTarget || temporary->Process == self)
            continue;
        if (Platform::IsProcessRunning(static_cast<int>(temporary->Process)))
            continue;
        std::error_code removeEc;
        if (std::filesystem::remove(entry.path(), removeEc))
            ++removed;
    }
    return removed;
}
} // namespace

std::size_t RemoveOrphanedTemporaryFiles(const std::filesystem::path& directory, std::string_view targetSuffix)
{
    return RemoveOrphans(directory, targetSuffix, /*wholeTargetName=*/false);
}

std::size_t RemoveOrphanedTemporarySiblingsOf(const std::filesystem::path& target)
{
    try
    {
        return RemoveOrphans(target.parent_path(), PathToUtf8(target.filename()), /*wholeTargetName=*/true);
    }
    catch (const std::bad_alloc&)
    {
        return 0; // The caller's write is good, and its next write removes the files.
    }
}

} // namespace GameEngine::FileSystem
