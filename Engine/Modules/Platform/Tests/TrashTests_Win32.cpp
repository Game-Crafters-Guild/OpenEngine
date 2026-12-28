// MoveToTrash gives a true answer for each path, also when the Recycle Bin does not take it. The tests run the shell.
#include <gtest/gtest.h>

#include "Platform/Trash.h"

#include "Editor/NetworkPathOf.h"
#include "FileSystem/FileSystem.h"
#include "RecycleBinItems.h"
#include "ScopedDeepTempDir.h"
#include "TestTempDir.h"

#include <objbase.h>
#include <share.h>
#include <windows.h>
#include <winioctl.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace GameEngine;
namespace fs = std::filesystem;
using Platform::TrashResult;

constexpr const char* kNoLargerFile = "the file system of the temp folder has no sparse file larger than its drive";

// Gives `file` a size that its drive does not have. The file is sparse, so it uses no space.
bool MakeLargerThanItsDrive(const fs::path& file)
{
    constexpr std::uintmax_t kGigabyte = 1ull << 30;
    std::error_code ec;
    const fs::space_info drive = fs::space(file.parent_path(), ec);
    EXPECT_FALSE(ec) << ec.message();
    const HANDLE handle =
        CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    EXPECT_NE(handle, INVALID_HANDLE_VALUE);
    DWORD returned = 0;
    LARGE_INTEGER size{};
    size.QuadPart = static_cast<LONGLONG>(drive.capacity + kGigabyte);
    const bool isSparse = DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr) &&
                          SetFilePointerEx(handle, size, nullptr, FILE_BEGIN) && SetEndOfFile(handle);
    CloseHandle(handle);
    return isSparse;
}

class TrashTest : public ::testing::Test
{
  protected:
    TrashTest() : m_Dir(TestUtils::MakeUniqueTempDirectory("ge_trash")) {}

    fs::path MakeFile(const fs::path& name) const
    {
        const fs::path file = m_Dir.Path() / name;
        fs::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary) << "bytes";
        return file;
    }

    std::size_t CountInBin(const fs::path& path) const { return TestUtils::FindInRecycleBin(path, m_Start).size(); }

    // Another program reads the file, and nobody can write, move or delete it meanwhile.
    using HeldFile = std::unique_ptr<std::FILE, decltype(&std::fclose)>;
    static HeldFile Hold(const fs::path& file) { return {_wfsopen(file.c_str(), L"rb", _SH_DENYWR), &std::fclose}; }

    TestUtils::ScopedTempDir m_Dir;
    // The file system keeps coarser times than the clock.
    const fs::file_time_type m_Start = fs::file_time_type::clock::now() - std::chrono::seconds(2);
};

// Another program holds the second file, and a file in the folder. Both stay whole, and the others go to the bin. The
// thread that asks has a multithreaded apartment, in which the shell itself deletes nothing.
TEST_F(TrashTest, OnlyWhatAnotherProgramHoldsStays)
{
    const fs::path heldFile = MakeFile("2_held.bin");
    const fs::path folder = m_Dir.Path() / "3_folder";
    const fs::path heldInFolder = MakeFile("3_folder/b_held.bin");
    const std::vector<fs::path> beside{MakeFile("3_folder/a_first.bin"), MakeFile("3_folder/c_last.bin")};
    const std::vector<fs::path> paths{MakeFile("1_first.bin"), heldFile, folder, MakeFile("4_last.bin")};
    const std::vector<fs::file_time_type> times{fs::last_write_time(beside[0]), fs::last_write_time(beside[1])};

    std::vector<TrashResult> results;
    HRESULT apartment = E_FAIL;
    {
        const HeldFile first = Hold(heldFile);
        const HeldFile second = Hold(heldInFolder);
        ASSERT_TRUE(first && second);
        std::thread(
            [&]
            {
                apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                results = Platform::MoveToTrash(paths);
                if (SUCCEEDED(apartment))
                    CoUninitialize();
            })
            .join();
    }
    ASSERT_TRUE(SUCCEEDED(apartment));
    EXPECT_EQ(results, (std::vector{TrashResult::Moved, TrashResult::Failed, TrashResult::Failed, TrashResult::Moved}));
    EXPECT_EQ(CountInBin(paths.front()), 1u);
    EXPECT_EQ(CountInBin(paths.back()), 1u);
    EXPECT_FALSE(fs::exists(paths.front()) || fs::exists(paths.back()));
    EXPECT_TRUE(fs::exists(heldFile) && fs::exists(heldInFolder));
    for (std::size_t index = 0; index < beside.size(); ++index)
        EXPECT_EQ(fs::last_write_time(beside[index]), times[index]) << beside[index];
}

// Windows has no Recycle Bin for a network drive. Such a file stays, also behind a link in a local folder, and the
// local ones of the same call go to the bin, whatever the order is.
TEST_F(TrashTest, AFileOnANetworkDriveStaysAndTheLocalOnesGoToTheBin)
{
    std::vector<fs::path> paths;
    for (const char* name : {"1_network.bin", "2_local.bin", "3_network.bin", "4_local.bin"})
        paths.push_back(MakeFile(name));
    for (const std::size_t index : {0, 2})
    {
        paths[index] = EditorTesting::NetworkPathOf(paths[index]);
        if (paths[index].empty())
            GTEST_SKIP() << "the user cannot open the drive of the temp folder as a share of this computer";
    }
    std::vector<TrashResult> expected{TrashResult::NoTrash, TrashResult::Moved, TrashResult::NoTrash,
                                      TrashResult::Moved};
    const fs::path behindLink = MakeFile("shared/5_linked.bin");
    const fs::path link = m_Dir.Path() / "link";
    std::error_code ec;
    fs::create_directory_symlink(EditorTesting::NetworkPathOf(behindLink.parent_path()), link, ec);
    if (!ec) // Windows lets only some users make a link
    {
        paths.push_back(link / behindLink.filename());
        expected.push_back(TrashResult::NoTrash);
    }

    EXPECT_EQ(Platform::MoveToTrash(paths), expected);
    for (std::size_t index = 0; index < paths.size(); ++index)
    {
        const bool isInBin = expected[index] == TrashResult::Moved;
        EXPECT_EQ(fs::exists(paths[index]), !isInBin) << paths[index];
        EXPECT_EQ(CountInBin(paths[index]), isInBin ? 1u : 0u) << paths[index];
    }
}

// A file with a long path is not removed for good.
TEST_F(TrashTest, AFileWithALongPathGoesToTheBin)
{
    const TestUtils::ScopedDeepTempDir dir("ge_trash_long_path");
    const fs::path file = TestUtils::FolderOfLength(dir.Path(), 270) / "long.bin";
    fs::create_directories(FileSystem::ExtendedLengthPath(file.parent_path()));
    std::ofstream(FileSystem::ExtendedLengthPath(file), std::ios::binary) << "bytes";

    EXPECT_EQ(Platform::MoveToTrash(std::vector{file}), std::vector{TrashResult::Moved});
    EXPECT_FALSE(fs::exists(FileSystem::ExtendedLengthPath(file)));
}

// A test program takes its items out of the bin at its end (Tests/TestTempRoot.cpp), and leaves those of other folders.
TEST_F(TrashTest, OnlyTheItemsOfAFolderAreTakenOutOfTheBin)
{
    const std::vector<fs::path> paths{MakeFile("own/file.bin"), MakeFile("own_too/file.bin")};
    ASSERT_EQ(Platform::MoveToTrash(paths), (std::vector{TrashResult::Moved, TrashResult::Moved}));
    ASSERT_EQ(CountInBin(paths[0]), 1u);
    TestUtils::RemoveFromRecycleBin(m_Dir.Path() / "own", m_Start);
    EXPECT_EQ(CountInBin(paths[0]), 0u);
    EXPECT_EQ(CountInBin(paths[1]), 1u);
}

// The bin of a drive is smaller than the drive. Windows deletes a larger file for good, and the answer says so.
TEST_F(TrashTest, AFileLargerThanTheBinIsReportedAsDeletedForGood)
{
    const fs::path file = MakeFile("larger.bin");
    if (!MakeLargerThanItsDrive(file))
        GTEST_SKIP() << kNoLargerFile;

    EXPECT_EQ(Platform::MoveToTrash(std::vector{file}), std::vector{TrashResult::DeletedForGood});
    EXPECT_FALSE(fs::exists(file));
    EXPECT_EQ(CountInBin(file), 0u);
}

// Windows knows the size of a folder before it deletes the first file in it, so a folder with such a file stays whole.
TEST_F(TrashTest, AFolderLargerThanTheBinStaysWhole)
{
    const std::vector<fs::path> files{MakeFile("folder/a_small.bin"), MakeFile("folder/larger.bin"),
                                      MakeFile("folder/z_small.bin")};
    if (!MakeLargerThanItsDrive(files[1]))
        GTEST_SKIP() << kNoLargerFile;

    const fs::path folder = m_Dir.Path() / "folder";
    EXPECT_EQ(Platform::MoveToTrash(std::vector{folder}), std::vector{TrashResult::NoTrash});
    for (const fs::path& file : files)
        EXPECT_TRUE(fs::exists(file)) << file;
    EXPECT_EQ(CountInBin(folder), 0u);
}

} // namespace
