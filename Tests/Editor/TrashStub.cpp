// The trash of the delete tests: a folder in the temp folder of the test program, so no test fills the trash of the
// user. This definition replaces the one of Engine in the test program and gives the answers of Trash_Win32.cpp and
// Trash_mac.mm. PlatformFileDropTests (TrashTests_Win32.cpp) is the program that tests the real Recycle Bin.
#include "Platform/Trash.h"

#include "FileSystem/FileSystem.h"

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace GameEngine::Platform
{

namespace
{
// Windows has none for a network drive, also when a link in the folder of `path` goes to it.
bool HasTrash(const std::filesystem::path& path)
{
    std::error_code ec;
    const std::filesystem::path folder = std::filesystem::canonical(path.parent_path(), ec);
    // The name of a drive has two characters, and the name of a network drive has more. Other systems have no names.
    return (ec ? path : folder).root_name().native().size() <= 2;
}
} // namespace

std::vector<TrashResult> MoveToTrash(std::span<const std::filesystem::path> paths)
{
    static std::size_t s_Count = 0;
    std::vector<TrashResult> results(paths.size(), TrashResult::Failed);
    // All places first: a test can end the memory, and an exception must not come after a file is gone.
    std::vector<std::filesystem::path> places(paths.size());
    for (std::size_t index = 0; index < paths.size(); ++index)
    {
        if (!FileSystem::IsEntryOnDisk(paths[index]))
            continue;
        if (!HasTrash(paths[index]))
        {
            results[index] = TrashResult::NoTrash;
            continue;
        }
        const std::filesystem::path folder =
            std::filesystem::temp_directory_path() / "test_trash" / std::to_string(++s_Count);
        std::filesystem::create_directories(folder);
        places[index] = folder / paths[index].filename();
    }
    // The system refuses a file, and a folder with a file, that another program holds. It stays whole then.
    for (std::size_t index = 0; index < paths.size(); ++index)
        if (!places[index].empty() && !FileSystem::RenameOnSameDrive(paths[index], places[index]))
            results[index] = TrashResult::Moved;
    return results;
}

} // namespace GameEngine::Platform
