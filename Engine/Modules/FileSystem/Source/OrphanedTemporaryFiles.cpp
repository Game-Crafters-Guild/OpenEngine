#include "FileSystem/FileSystem.h"
#include "FileSystem/NoFileIoScope.h"

#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Types/PathUtils.h"

#include <cassert>
#include <charconv>
#include <string>
#include <system_error>

namespace GameEngine::FileSystem
{
namespace
{

constexpr std::string_view kTemporaryExtension = ".tmp";

// The writing process of a temporary sibling named <target>.<pid>-<thread>-<counter>.tmp
// (MakeTemporarySiblingPath), or -1 when the name has another shape. `targetSuffix` must end the
// target's own name.
int64_t TemporaryWriterProcess(std::string_view name, std::string_view targetSuffix)
{
    if (name.size() <= kTemporaryExtension.size() || !name.ends_with(kTemporaryExtension))
        return -1;
    const std::string_view stem = name.substr(0, name.size() - kTemporaryExtension.size());
    const std::size_t dot = stem.rfind('.');
    if (dot == std::string_view::npos || dot < targetSuffix.size() ||
        stem.substr(dot - targetSuffix.size(), targetSuffix.size()) != targetSuffix)
        return -1;
    int64_t pid = -1;
    const char* first = stem.data() + dot + 1;
    const char* last = stem.data() + stem.size();
    const auto [end, error] = std::from_chars(first, last, pid);
    if (error != std::errc{} || end == first || end == last || *end != '-')
        return -1;
    return pid;
}

} // namespace

bool IsTemporarySiblingName(std::string_view fileName)
{
    return TemporaryWriterProcess(fileName, {}) >= 0;
}

std::string_view TemporarySiblingTarget(std::string_view fileName)
{
    if (!IsTemporarySiblingName(fileName))
        return {};
    const std::string_view stem = fileName.substr(0, fileName.size() - kTemporaryExtension.size());
    return stem.substr(0, stem.rfind('.'));
}

namespace
{
// Removes the temporary siblings in `directory` whose writer no longer runs and whose target's name ends
// in `targetName`, or, with `wholeTargetName`, is `targetName`.
std::size_t RemoveOrphans(const std::filesystem::path& directory, std::string_view targetName, bool wholeTargetName)
{
    assert(!NoFileIoScope::IsOn() && "RemoveOrphanedTemporaryFiles lists a folder inside a NoFileIoScope mark");
    const int64_t self = static_cast<int64_t>(Platform::GetCurrentProcessId());
    std::size_t removed = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(ExtendedLengthPath(directory), ec))
    {
        const std::string name = PathToUtf8(entry.path().filename());
        const int64_t writer = TemporaryWriterProcess(name, targetName);
        if (writer < 0 || (wholeTargetName && TemporarySiblingTarget(name) != targetName))
            continue;
        if (writer == self || Platform::IsProcessRunning(static_cast<int>(writer)))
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
    return RemoveOrphans(target.parent_path(), PathToUtf8(target.filename()), /*wholeTargetName=*/true);
}

} // namespace GameEngine::FileSystem
