#include <gtest/gtest.h>

#include "../Source/FileCopyInternal.h"
#include "../Source/FileHolders_Win32.h"
#include "../Source/ReplacementFile.h"
#include "ActDuringCopy.h"
#include "Editor/NetworkPathOf.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileRestorePoint.h"
#include "FileSystem/FileTime.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/ScopedFileLock.h"
#include "FileSystem/SharedFileRead.h"
#include "FileSystem/TreeRemoval.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "ScopedDeepTempDir.h"
#include "ScopedFileRangeHold.h"
#include "ScopedFileSizeLimit.h"
#include "ScopedSubstDrive.h"
#include "TestLinks.h"
#include "TestTempDir.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <share.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace
{

std::filesystem::path MakeTempDir()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = std::filesystem::temp_directory_path() / ("ge_filesystem_" + std::to_string(stamp));
    std::filesystem::create_directories(dir);
    return dir;
}

using GameEngine::FileSystem::ExistingFiles;
using GameEngine::FileSystem::Links;
using GameEngine::TestUtils::ActDuringCopy;
using GameEngine::TestUtils::FolderOfLength;
using GameEngine::TestUtils::kCannotMakeFileLink;
using GameEngine::TestUtils::LinkTargetOf;
using GameEngine::TestUtils::LongRelativeFolder;
using GameEngine::TestUtils::MakeFolderLink;
using GameEngine::TestUtils::MakeNewFile;
using GameEngine::TestUtils::MakeUniqueTempDirectory;
using GameEngine::TestUtils::ScopedTempDir;

// SystemPathOf can return `path` itself, so a temporary `path` would leave the result dangling.
template <typename Path>
concept TakesSystemPathOf = requires(Path&& path, std::filesystem::path& extended) {
    GameEngine::FileSystem::SystemPathOf(std::forward<Path>(path), extended);
};
static_assert(TakesSystemPathOf<const std::filesystem::path&>);
static_assert(!TakesSystemPathOf<std::filesystem::path>, "a temporary path is taken");
static_assert(!TakesSystemPathOf<const std::filesystem::path>, "a temporary const path is taken");

std::string ReadAll(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The names of the entries of `folder` as it lists them, sorted.
std::vector<std::string> NamesIn(const std::filesystem::path& folder)
{
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(folder))
        names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

std::ptrdiff_t EntryCount(const std::filesystem::path& folder)
{
    return std::distance(std::filesystem::directory_iterator(folder), std::filesystem::directory_iterator());
}

} // namespace

TEST(FileSystem, CopiesFileBytesAndCreatesParent)
{
    const auto root = MakeTempDir();
    const auto from = root / "src" / "hello.bin";
    const auto to = root / "dst" / "nested" / "hello.bin";
    std::filesystem::create_directories(from.parent_path());
    {
        std::ofstream out(from, std::ios::binary);
        out << "payload-42";
    }

    ASSERT_TRUE(GameEngine::FileSystem::CopyFileContents(from, to));
    EXPECT_EQ(ReadAll(to), "payload-42");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, CopiesEmptySourceFile)
{
    // A zero-byte source must copy as a zero-byte destination, not report failure.
    // A seed project ships empty .lock files, so a false here fails the whole
    // PlantSeedProject copy.
    const auto root = MakeTempDir();
    const auto from = root / "src";
    std::filesystem::create_directories(from);
    { std::ofstream empty(from / "empty.lock"); }
    {
        std::ofstream a(from / "a.txt");
        a << "A";
    }

    const auto to = root / "dst";
    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(from, to));
    EXPECT_TRUE(std::filesystem::exists(to / "empty.lock"));
    EXPECT_EQ(std::filesystem::file_size(to / "empty.lock"), 0u);
    EXPECT_EQ(ReadAll(to / "a.txt"), "A");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, CopiesNestedTree)
{
    const auto root = MakeTempDir();
    const auto from = root / "src";
    std::filesystem::create_directories(from / "sub");
    {
        std::ofstream a(from / "a.txt");
        a << "A";
        std::ofstream b(from / "sub" / "b.txt");
        b << "B";
    }

    const auto to = root / "dst" / "copied";
    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(from, to));
    EXPECT_EQ(ReadAll(to / "a.txt"), "A");
    EXPECT_EQ(ReadAll(to / "sub" / "b.txt"), "B");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// ExistingFiles::Keep adds what the destination does not have and writes into no file that it has.
TEST(FileSystem, CopiesOnlyTheMissingFilesOfATree)
{
    const auto root = MakeTempDir();
    const auto from = root / "src";
    const auto to = root / "dst";
    std::filesystem::create_directories(from / "sub" / "empty");
    std::filesystem::create_directories(to / "sub");
    std::ofstream(from / "a.txt") << "A";
    std::ofstream(from / "sub" / "b.txt") << "B";
    std::ofstream(from / "sub" / "c.txt") << "C";
    std::ofstream(to / "sub" / "b.txt") << "kept";

    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(from, to, GameEngine::FileSystem::ExistingFiles::Keep));
    EXPECT_EQ(ReadAll(to / "a.txt"), "A");
    EXPECT_EQ(ReadAll(to / "sub" / "b.txt"), "kept");
    EXPECT_EQ(ReadAll(to / "sub" / "c.txt"), "C");
    EXPECT_TRUE(std::filesystem::is_directory(to / "sub" / "empty"));

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

#ifndef _WIN32
// A full disk cuts the file that the copy makes. It goes, because the next copy would take it for a whole one. A file
// that was there stays as it is, also a cut one.
TEST(FileSystem, ACopyOfTheMissingFilesLeavesNoFileThatAFullDiskCut)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_full"));
    const auto from = temp.Path() / "Copy";
    const auto to = temp.Path() / "Tree";
    std::filesystem::create_directories(from);
    std::filesystem::create_directories(to);
    { std::ofstream(from / "missing.txt") << "whole"; }
    { std::ofstream(from / "there.txt") << "whole"; }
    { std::ofstream(to / "there.txt") << "w"; }

    std::string reason;
    bool isCopied = true;
    {
        const GameEngine::TestUtils::ScopedFileSizeLimit twoBytesFit(2);
        isCopied = GameEngine::FileSystem::CopyTree(from, to, ExistingFiles::Keep, Links::Keep, &reason);
    }
    EXPECT_FALSE(isCopied);
    EXPECT_FALSE(reason.empty());
    EXPECT_FALSE(std::filesystem::exists(to / "missing.txt")) << ReadAll(to / "missing.txt");
    EXPECT_EQ(ReadAll(to / "there.txt"), "w");

    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(from, to, ExistingFiles::Keep));
    EXPECT_EQ(ReadAll(to / "missing.txt"), "whole");
}
#endif

// Another program can make a file while a copy with ExistingFiles::Keep is on its way to that name. Its file stays.
TEST(FileSystem, ANewFileTakesOnlyAFreeName)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_new"));
    const auto staged = temp.Path() / "a.staged";
    const auto target = temp.Path() / "a.txt";
    std::string reason;
    { std::ofstream(staged) << "first"; }
    ASSERT_TRUE(GameEngine::FileSystem::PublishNewFile(staged, target, reason)) << reason;
    EXPECT_EQ(ReadAll(target), "first");
    EXPECT_FALSE(std::filesystem::exists(staged));

    { std::ofstream(staged) << "second"; }
    EXPECT_FALSE(GameEngine::FileSystem::PublishNewFile(staged, target, reason));
    EXPECT_EQ(ReadAll(target), "first");
    EXPECT_FALSE(std::filesystem::exists(staged));
    EXPECT_EQ(reason, "another program made 'a.txt' during the copy; the file is as it was");

    // A folder has its name too, and so has a link without a target.
    const auto folder = temp.Path() / "folder";
    const auto link = temp.Path() / "link";
    std::filesystem::create_directories(folder);
    std::filesystem::create_directories(temp.Path() / "gone");
    ASSERT_TRUE(MakeFolderLink(link, temp.Path() / "gone"));
    std::filesystem::remove(temp.Path() / "gone");
    for (const auto& taken : {folder, link})
    {
        SCOPED_TRACE(taken.filename().string());
        const auto before = std::filesystem::symlink_status(taken).type();
        { std::ofstream(staged) << "third"; }
        EXPECT_FALSE(GameEngine::FileSystem::PublishNewFile(staged, taken, reason));
        EXPECT_EQ(std::filesystem::symlink_status(taken).type(), before);
        EXPECT_FALSE(std::filesystem::exists(staged));
    }
}

// Another program makes the file while a copy with ExistingFiles::Keep still writes its temporary file.
TEST(FileSystem, ACopyOfTheMissingFilesLeavesAFileThatComesDuringTheCopy)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_comes"));
    const auto from = temp.Path() / "Copy";
    const auto to = temp.Path() / "Tree";
    const auto target = to / "big.bin";
    std::filesystem::create_directories(from);
    std::filesystem::create_directories(to);
    { std::ofstream(from / "big.bin", std::ios::binary) << std::string(std::size_t{64} << 20, 'c'); }

    bool isMade = false;
    for (int copy = 0; copy < ActDuringCopy::kMostTries && !isMade; ++copy)
    {
        std::filesystem::remove(target);
        ActDuringCopy other(to, [&target](const std::filesystem::path&) { return MakeNewFile(target, "other"); });
        std::string reason;
        const bool isCopied = GameEngine::FileSystem::CopyTree(from, to, ExistingFiles::Keep, Links::Keep, &reason);
        isMade = other.End();
        ASSERT_EQ(isCopied, !isMade) << reason;
        if (isMade)
            EXPECT_TRUE(reason.starts_with("another program made 'big.bin' during the copy")) << reason;
    }
    if (!isMade)
        GTEST_SKIP() << "the disk copies 64 MB before another thread sees the temporary file";
    EXPECT_EQ(ReadAll(target), "other");
    EXPECT_EQ(EntryCount(to), 1);
}

// ExistingFiles::Refuse is for a new destination: an item of any kind stops the copy before it writes, also a link
// without a target.
TEST(FileSystem, ACopyToANewPlaceRefusesAnItemThatIsThere)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_refuse"));
    const std::filesystem::path& root = temp.Path();
    std::filesystem::create_directories(root / "Tree" / "Sub");
    std::filesystem::create_directories(root / "folder");
    { std::ofstream(root / "Tree" / "Sub" / "a.txt") << "A"; }
    { std::ofstream(root / "b.txt") << "B"; }
    { std::ofstream(root / "taken.txt") << "T"; }
    ASSERT_TRUE(MakeFolderLink(root / "Link", root / "folder"));
    ASSERT_TRUE(MakeFolderLink(root / "Lost", root / "Gone"));

    for (const char* from : {"Tree", "b.txt", "Link"})
        for (const char* to : {"folder", "taken.txt", "Lost"})
        {
            SCOPED_TRACE(std::string(from) + " to " + to);
            std::string reason;
            EXPECT_FALSE(GameEngine::FileSystem::CopyTree(root / from, root / to, ExistingFiles::Refuse, Links::Keep,
                                                          &reason));
            EXPECT_EQ(reason, "an item has that name");
        }
    EXPECT_TRUE(std::filesystem::is_empty(root / "folder"));
    EXPECT_EQ(ReadAll(root / "taken.txt"), "T");
    EXPECT_EQ(LinkTargetOf(root / "Lost"), root / "Gone");
    EXPECT_FALSE(std::filesystem::exists(root / "Gone"));

    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(root / "Tree", root / "New" / "Tree", ExistingFiles::Refuse));
    EXPECT_EQ(ReadAll(root / "New" / "Tree" / "Sub" / "a.txt"), "A");
}

// Another program makes a folder in the new folder while the copy is on its way. The copy stops and takes away what it
// made. What the other program made stays, and so does the original.
TEST(FileSystem, ACopyToANewPlaceThatStopsTakesAwayOnlyWhatItMade)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_refuse"));
    const auto from = temp.Path() / "Trees";
    const auto to = temp.Path() / "Forest";
    const std::string bytes(std::size_t{32} << 20, 'c');
    for (const char* folder : {"Bark", "Wood"})
    {
        std::filesystem::create_directories(from / folder);
        std::ofstream(from / folder / "big.bin", std::ios::binary) << bytes;
    }

    std::filesystem::path made; // by the other program: the folder that the copy does not have yet
    bool isMade = false;
    for (int copy = 0; copy < ActDuringCopy::kMostTries && !isMade; ++copy)
    {
        std::filesystem::remove_all(to);
        ActDuringCopy other(to,
                            [&to, &made](const std::filesystem::path& temporary)
                            {
                                made = to / (temporary.parent_path().filename() == "Bark" ? "Wood" : "Bark");
                                std::error_code error;
                                return std::filesystem::create_directory(made, error) &&
                                       MakeNewFile(made / "own.txt", "own");
                            });
        std::string reason;
        const bool isCopied = GameEngine::FileSystem::CopyTree(from, to, ExistingFiles::Refuse, Links::Keep, &reason);
        isMade = other.End();
        ASSERT_EQ(isCopied, !isMade) << reason;
        if (isMade)
            EXPECT_EQ(reason, "another program made '" + made.filename().string() + "' during the copy");
    }
    if (!isMade)
        GTEST_SKIP() << "the disk copies 32 MB before another thread sees the temporary file";
    EXPECT_EQ(EntryCount(to), 1);
    EXPECT_EQ(EntryCount(made), 1);
    EXPECT_EQ(ReadAll(made / "own.txt"), "own");
    for (const char* folder : {"Bark", "Wood"})
        EXPECT_EQ(std::filesystem::file_size(from / folder / "big.bin"), bytes.size());
}

// A move to another drive asks this before it deletes the original.
TEST(FileSystem, ACopyIsWholeOnlyWithEachItemInItsKindAndLength)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_whole"));
    const std::filesystem::path& root = temp.Path();
    const auto tree = root / "Tree";
    const auto copy = root / "Copy";
    std::filesystem::create_directories(root / "Shared");
    std::filesystem::create_directories(tree / "Sub" / "Empty");
    { std::ofstream(tree / "Sub" / "a.txt") << "whole"; }
    ASSERT_TRUE(MakeFolderLink(tree / "Link", root / "Shared"));
    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(tree, copy));
    const auto notCopied = [&tree, &copy]
    { return GameEngine::FileSystem::FindNotCopied(tree, copy).value_or(std::filesystem::path()); };
    EXPECT_EQ(notCopied(), std::filesystem::path());

    { std::ofstream(copy / "Sub" / "a.txt") << "who"; }
    EXPECT_EQ(notCopied(), tree / "Sub" / "a.txt");
    { std::ofstream(copy / "Sub" / "a.txt") << "whole"; }

    std::filesystem::remove(copy / "Sub" / "Empty");
    EXPECT_EQ(notCopied(), tree / "Sub" / "Empty");
    { std::ofstream(copy / "Sub" / "Empty") << "a file"; }
    EXPECT_EQ(notCopied(), tree / "Sub" / "Empty");
    std::filesystem::remove(copy / "Sub" / "Empty");
    std::filesystem::create_directories(copy / "Sub" / "Empty");

    std::filesystem::remove(copy / "Link");
    std::filesystem::create_directories(copy / "Link");
    EXPECT_EQ(notCopied(), tree / "Link");
    std::filesystem::remove(copy / "Link");
    ASSERT_TRUE(MakeFolderLink(copy / "Link", root / "Shared"));
    EXPECT_EQ(notCopied(), std::filesystem::path());

    { std::ofstream(tree / "late.txt") << "late"; }
    EXPECT_EQ(notCopied(), tree / "late.txt");
    EXPECT_FALSE(GameEngine::FileSystem::FindNotCopied(root / "none", copy)) << "an original that is gone";
}

// A link that the destination has already does not stop the copy of the files that it does not have. An item of another
// kind is a failure, and nothing is written into it.
TEST(FileSystem, CopiesTheMissingFilesBesideALinkThatIsThere)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_links"));
    const auto shared = temp.Path() / "Shared";
    const auto from = temp.Path() / "Copy";
    const auto to = temp.Path() / "Tree";
    std::filesystem::create_directories(shared);
    std::filesystem::create_directories(from);
    std::filesystem::create_directories(to);
    ASSERT_TRUE(MakeFolderLink(from / "a_link", shared));
    ASSERT_TRUE(MakeFolderLink(to / "a_link", shared));
    ASSERT_TRUE(MakeFolderLink(from / "b_link", shared));
    { std::ofstream(from / "c.txt") << "C"; }

    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(from, to, ExistingFiles::Keep));
    EXPECT_EQ(LinkTargetOf(to / "a_link"), shared);
    EXPECT_EQ(LinkTargetOf(to / "b_link"), shared);
    EXPECT_EQ(ReadAll(to / "c.txt"), "C");

    std::filesystem::remove(to / "c.txt");
    std::filesystem::remove(to / "a_link");
    std::filesystem::create_directories(to / "a_link");
    EXPECT_FALSE(GameEngine::FileSystem::CopyTree(from, to, ExistingFiles::Keep));
    EXPECT_FALSE(GameEngine::FileSystem::IsLink(to / "a_link"));
    EXPECT_EQ(ReadAll(to / "c.txt"), "C") << "the copy stopped at the folder that has the name of a link";
}

// A copy of a tree keeps the links in it as links, also a link whose target is missing.
TEST(FileSystem, ACopyOfATreeKeepsTheLinksInIt)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_links"));
    const std::filesystem::path& root = temp.Path();
    const auto shared = root / "Shared";
    const auto tree = root / "Tree";
    std::filesystem::create_directories(shared);
    std::filesystem::create_directories(tree);
    { std::ofstream(shared / "a.txt") << "A"; }
    { std::ofstream(tree / "own.txt") << "own"; }
    ASSERT_TRUE(MakeFolderLink(tree / "Linked", shared));
    ASSERT_TRUE(MakeFolderLink(tree / "Missing", root / "Gone"));

    const auto copy = root / "Copy";
    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(tree, copy));

    EXPECT_EQ(ReadAll(copy / "own.txt"), "own");
    EXPECT_EQ(LinkTargetOf(copy / "Linked"), shared);
    EXPECT_EQ(LinkTargetOf(copy / "Missing"), root / "Gone");
    EXPECT_EQ(EntryCount(shared), 1);
}

TEST(FileSystem, ACopyOfAFolderLinkIsALink)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_links"));
    const auto shared = temp.Path() / "Shared";
    std::filesystem::create_directories(shared);
    ASSERT_TRUE(MakeFolderLink(temp.Path() / "Link", shared));

    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(temp.Path() / "Link", temp.Path() / "Copies" / "Link"));

    EXPECT_EQ(LinkTargetOf(temp.Path() / "Copies" / "Link"), shared);

    const auto taken = temp.Path() / "Taken";
    std::filesystem::create_directories(taken);
    std::string reason;
    EXPECT_FALSE(GameEngine::FileSystem::CopyTree(temp.Path() / "Link", taken, ExistingFiles::Replace, Links::Keep, &reason));
    EXPECT_EQ(reason, "an item has that name");
}

TEST(FileSystem, ACopyOfAFileLinkIsALink)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_links"));
    const auto file = temp.Path() / "real.txt";
    { std::ofstream(file) << "real"; }
    const auto tree = temp.Path() / "Tree";
    std::filesystem::create_directories(tree);
    std::error_code linkError;
    std::filesystem::create_symlink(file, tree / "link.txt", linkError);
    if (linkError)
        GTEST_SKIP() << kCannotMakeFileLink << linkError.message();

    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(tree / "link.txt", temp.Path() / "alone.txt"));
    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(tree, temp.Path() / "Copy"));

    EXPECT_EQ(LinkTargetOf(temp.Path() / "alone.txt"), file);
    EXPECT_EQ(LinkTargetOf(temp.Path() / "Copy" / "link.txt"), file);
    EXPECT_EQ(ReadAll(file), "real");
}

// Links::Follow gives real files and folders, for a tree that comes from another place.
TEST(FileSystem, ACopyThatFollowsLinksHoldsWhatTheyPointAt)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_links"));
    const auto shared = temp.Path() / "Shared";
    const auto tree = temp.Path() / "Tree";
    std::filesystem::create_directories(shared);
    std::filesystem::create_directories(tree);
    { std::ofstream(shared / "a.txt") << "A"; }
    ASSERT_TRUE(MakeFolderLink(tree / "Linked", shared));

    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(tree, temp.Path() / "Copy", ExistingFiles::Replace, Links::Follow));

    EXPECT_FALSE(GameEngine::FileSystem::IsLink(temp.Path() / "Copy" / "Linked"));
    EXPECT_EQ(ReadAll(temp.Path() / "Copy" / "Linked" / "a.txt"), "A");
}

// A copy that follows links refuses a link that leads back to a folder above it, and says which. Two links to one
// folder are no circle.
TEST(FileSystem, ACopyThatFollowsLinksRefusesACircle)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_links"));
    const auto shared = temp.Path() / "Shared";
    const auto tree = temp.Path() / "Tree";
    std::filesystem::create_directories(shared);
    std::filesystem::create_directories(tree / "Sub");
    { std::ofstream(shared / "a.txt") << "A"; }
    ASSERT_TRUE(MakeFolderLink(tree / "Linked", shared));
    ASSERT_TRUE(MakeFolderLink(tree / "Sub" / "Linked", shared));
    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(tree, temp.Path() / "Copy", ExistingFiles::Replace, Links::Follow));
    EXPECT_EQ(ReadAll(temp.Path() / "Copy" / "Sub" / "Linked" / "a.txt"), "A");

    ASSERT_TRUE(MakeFolderLink(tree / "Sub" / "Back", tree));
    std::string reason;
    EXPECT_FALSE(GameEngine::FileSystem::CopyTree(tree, temp.Path() / "Second", ExistingFiles::Replace, Links::Follow,
                                                  &reason));
    EXPECT_EQ(reason, "the link 'Back' in it leads back to a folder that holds it, so the copy has no end");
    EXPECT_FALSE(std::filesystem::exists(temp.Path() / "Second"));
}

// A path that ends in a link names the link, and a path through a link names the item behind it.
TEST(FileSystem, EntryAsOnDiskKeepsALinkAtTheEndOfAPathAndResolvesTheFoldersAboveIt)
{
    using GameEngine::FileSystem::EntryAsOnDisk;
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_links"));
    const std::filesystem::path& root = temp.Path();
    std::filesystem::create_directories(root / "Real" / "Props");
    { std::ofstream(root / "Real" / "Rock.txt") << "rock"; }
    ASSERT_TRUE(MakeFolderLink(root / "Link", root / "Real"));
    ASSERT_TRUE(MakeFolderLink(root / "Real" / "Inner", root / "Real" / "Props"));
    ASSERT_TRUE(MakeFolderLink(root / "Missing", root / "Gone"));

    EXPECT_EQ(EntryAsOnDisk(root / "Link"), root / "Link");
    EXPECT_EQ(EntryAsOnDisk(root / "Link" / ""), root / "Link") << "a separator at the end";
    EXPECT_EQ(EntryAsOnDisk(root / "Missing"), root / "Missing");
    EXPECT_EQ(EntryAsOnDisk(root / "Link" / "Inner"), root / "Real" / "Inner");
    EXPECT_EQ(EntryAsOnDisk(root / "Link" / "Rock.txt"), root / "Real" / "Rock.txt");
    EXPECT_EQ(EntryAsOnDisk(root / "Real" / "none.txt"), root / "Real" / "none.txt");
}

TEST(FileSystem, ALinkIsAnEntryAlsoWhenItsTargetIsMissing)
{
    using GameEngine::FileSystem::IsEntryOnDisk;
    using GameEngine::FileSystem::IsLink;
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_links"));
    const std::filesystem::path& root = temp.Path();
    std::filesystem::create_directories(root / "Real");
    { std::ofstream(root / "file.txt") << "x"; }
    ASSERT_TRUE(MakeFolderLink(root / "Link", root / "Real"));
    ASSERT_TRUE(MakeFolderLink(root / "Missing", root / "Gone"));

    EXPECT_TRUE(IsLink(root / "Link"));
    EXPECT_TRUE(IsLink(root / "Missing"));
    EXPECT_TRUE(IsEntryOnDisk(root / "Missing"));
    EXPECT_FALSE(IsLink(root / "Real"));
    EXPECT_FALSE(IsLink(root / "file.txt"));
    EXPECT_FALSE(IsLink(root / "none"));
    EXPECT_FALSE(IsEntryOnDisk(root / "none"));
}

TEST(FileSystem, TwoPathsAreTheSameItemWhenTheyLeadToOneFileOrFolder)
{
    using GameEngine::FileSystem::IsSameItem;
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "Real");
    std::filesystem::create_directories(root / "Other");
    std::ofstream(root / "Real" / "a.txt", std::ios::binary) << "a";
    std::ofstream(root / "Other" / "a.txt", std::ios::binary) << "a";
    std::filesystem::create_hard_link(root / "Real" / "a.txt", root / "Second.txt");
    ASSERT_TRUE(MakeFolderLink(root / "Link", root / "Real"));

    EXPECT_TRUE(IsSameItem(root / "Real" / "a.txt", root / "Second.txt"));
    EXPECT_TRUE(IsSameItem(root / "Real" / "a.txt", root / "Link" / "a.txt"));
    EXPECT_TRUE(IsSameItem(root / "Real", root / "Link"));
    EXPECT_FALSE(IsSameItem(root / "Real" / "a.txt", root / "Other" / "a.txt"));
    EXPECT_FALSE(IsSameItem(root / "Real", root / "Other"));
    EXPECT_FALSE(IsSameItem(root / "Real" / "a.txt", root / "none.txt"));
    EXPECT_FALSE(IsSameItem(root / "none.txt", root / "none.txt"));
}

// A caller that moves a file by a copy removes the first file after it. The memory ends at each allocation of the copy.
TEST(FileSystem, ACopyOntoTheSameFileKeepsItWhenTheMemoryEnds)
{
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    const auto root = MakeTempDir();
    const auto file = root / "Names.txt";
    const auto second = root / "Second.txt";
    std::ofstream(file, std::ios::binary) << "names";
    std::filesystem::create_hard_link(file, second);
    constexpr std::uint32_t kMostAllocations = 200;
    std::uint32_t match = 1;
    for (bool denied = true; denied && match <= kMostAllocations; ++match)
    {
        const GameEngine::Memory::Testing::ScopedAllocationFault fault(0, match,
                                                                       GameEngine::Memory::Testing::FaultRepeat::Once);
        try
        {
            EXPECT_FALSE(GameEngine::FileSystem::CopyFileContents(file, second)) << match;
        }
        catch (const std::bad_alloc&)
        {
        }
        denied = fault.Fired();
    }
    EXPECT_GT(match, 2u) << "control: the memory ended in the copy";
    EXPECT_LE(match, kMostAllocations) << "the copy never ended without a failed allocation";
    EXPECT_EQ(ReadAll(file), "names");
}

// A link and what it points at are two items, so a rename of one to the name of the other replaces an item. A new
// letter case of a name does not.
TEST(FileSystem, ARenameWouldReplaceALinkOrWhatItPointsAt)
{
    using GameEngine::FileSystem::RenameWouldReplace;
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_links"));
    const std::filesystem::path& root = temp.Path();
    std::filesystem::create_directories(root / "Real");
    ASSERT_TRUE(MakeFolderLink(root / "Link", root / "Real"));
    ASSERT_TRUE(MakeFolderLink(root / "Second", root / "Real"));
    ASSERT_TRUE(MakeFolderLink(root / "Missing", root / "Gone"));

    EXPECT_TRUE(RenameWouldReplace(root / "Link", root / "Real"));
    EXPECT_TRUE(RenameWouldReplace(root / "Real", root / "Link"));
    EXPECT_TRUE(RenameWouldReplace(root / "Link", root / "Second"));
    EXPECT_TRUE(RenameWouldReplace(root / "Real", root / "Missing"));
    EXPECT_FALSE(RenameWouldReplace(root / "Link", root / "Link"));
    EXPECT_FALSE(RenameWouldReplace(root / "Link", root / "Free"));
    EXPECT_FALSE(RenameWouldReplace(root / "Link", root / "LINK"));
    EXPECT_FALSE(RenameWouldReplace(root / "Real", root / "REAL"));
}

TEST(FileSystem, ListDirectoriesIsSingleLevelAndSkipsFiles)
{
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "alpha" / "inner");
    std::filesystem::create_directories(root / "beta");
    { std::ofstream file(root / "loose.txt"); }

    auto listed = GameEngine::FileSystem::ListDirectories(root);
    std::sort(listed.begin(), listed.end());

    ASSERT_EQ(listed.size(), 2u);
    EXPECT_EQ(listed[0], root / "alpha");
    EXPECT_EQ(listed[1], root / "beta");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, ListDirectoriesOfMissingRootIsEmpty)
{
    const auto root = MakeTempDir();
    EXPECT_TRUE(GameEngine::FileSystem::ListDirectories(root / "absent").empty());

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, ListFilesUnderGivesNestedFilesAndNoFolders)
{
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "Nested" / "Empty");
    { std::ofstream file(root / "top.bin"); }
    { std::ofstream file(root / "Nested" / "deep.bin"); }

    auto listed = GameEngine::FileSystem::ListFilesUnder(root);
    std::sort(listed.begin(), listed.end());

    ASSERT_EQ(listed.size(), 2u);
    EXPECT_EQ(listed[0], root / "Nested" / "deep.bin");
    EXPECT_EQ(listed[1], root / "top.bin");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, TreeRemovalRemovesNestedTree)
{
    const auto root = MakeTempDir();
    const auto tree = root / "project";
    std::filesystem::create_directories(tree / "Assets" / "deep");
    { std::ofstream file(tree / "Assets" / "deep" / "scene.scene"); }

    // Inline mode (0 workers) runs the removal synchronously, so the result is
    // observable as soon as the call returns.
    ::JobSystem::WorkStealingThreadPool inlinePool(0);
    GameEngine::FileSystem::TreeRemoval removal(inlinePool);
    removal.Remove(tree);

    std::error_code ec;
    EXPECT_FALSE(std::filesystem::exists(tree, ec));
    EXPECT_TRUE(std::filesystem::exists(root, ec));

    std::filesystem::remove_all(root, ec);
}

// Something keeps a file in a folder below, with other files before and after it. The removal gives that file and the
// system's reason for it, not the folder that is then not empty.
TEST(FileSystem, ARemovalOfATreeGivesTheFileThatStopsItAndItsReason)
{
    const GameEngine::TestUtils::ScopedTempDir dir(MakeTempDir());
    const std::filesystem::path tree = dir.Path() / "Props";
    const std::filesystem::path held = tree / "Rocks" / "b.bin";
    std::filesystem::create_directories(held.parent_path());
    for (const std::filesystem::path& file :
         {tree / "a.bin", held.parent_path() / "a.bin", held, held.parent_path() / "c.bin", tree / "z.bin"})
        std::ofstream(file) << "x";

    std::optional<GameEngine::FileSystem::StoppedRemoval> stopped;
#ifdef _WIN32
    const std::error_code reason(32, std::system_category()); // ERROR_SHARING_VIOLATION
    {
        const std::ifstream open(held); // open without delete sharing, as another program opens it
        ASSERT_TRUE(open.is_open());
        stopped = GameEngine::FileSystem::RemoveTree(tree);
    }
#else
    if (::geteuid() == 0)
        GTEST_SKIP() << "takes the write permission of a folder away, which does not stop the root user";
    const std::error_code reason = std::make_error_code(std::errc::permission_denied);
    for (const char* file : {"a.bin", "c.bin"})
        std::filesystem::remove(held.parent_path() / file);
    std::filesystem::permissions(held.parent_path(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::remove);
    stopped = GameEngine::FileSystem::RemoveTree(tree);
    std::filesystem::permissions(held.parent_path(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
#endif
    ASSERT_TRUE(stopped);
    EXPECT_EQ(stopped->At, held);
    EXPECT_EQ(stopped->Reason, reason) << stopped->Reason.message();
    EXPECT_TRUE(std::filesystem::exists(held));

    EXPECT_FALSE(GameEngine::FileSystem::RemoveTree(tree)) << "nothing stops this one";
    EXPECT_FALSE(std::filesystem::exists(tree));
    EXPECT_FALSE(GameEngine::FileSystem::RemoveTree(tree)) << "nothing is there";
}

// A removal holds no compute worker: with the pool's only worker parked, the
// tree is still removed (on a blocking thread of the "Tree removals" channel).
TEST(FileSystem, TreeRemovalHoldsNoComputeWorker)
{
    const auto root = MakeTempDir();
    const auto tree = root / "project";
    std::filesystem::create_directories(tree / "Assets");
    { std::ofstream file(tree / "Assets" / "scene.scene"); }

    // Declared before the pool: the parked worker can still read it after the release.
    std::atomic<bool> release{false};
    ::JobSystem::WorkStealingThreadPool pool(1);
    std::atomic<bool> workerParked{false};
    pool.EnqueueWork([&]
    {
        workerParked.store(true);
        while (!release.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
    while (!workerParked.load())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    bool removed = false;
    {
        GameEngine::FileSystem::TreeRemoval removal(pool);
        removal.Remove(tree);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        std::error_code ec;
        while (std::filesystem::exists(tree, ec) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        removed = !std::filesystem::exists(tree, ec);
        release.store(true);
    }
    EXPECT_TRUE(removed) << "the removal waited for the parked compute worker";

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// A removal once asked for is never dropped: one still queued when its
// TreeRemoval is destroyed runs anyway. The pool's only blocking thread is held
// by another channel's job; the first removal takes the channel's one slot and
// waits for that thread, so the second waits in the channel's queue when the
// TreeRemoval is destroyed.
TEST(FileSystem, TreeRemovalQueuedAtDestructionStillRuns)
{
    const auto root = MakeTempDir();
    const auto first = root / "first";
    const auto second = root / "second";
    for (const auto& tree : {first, second})
    {
        std::filesystem::create_directories(tree / "Assets");
        std::ofstream file(tree / "Assets" / "scene.scene");
    }

    // Declared before the pool: the held job can still be inside changed.wait() after the release.
    std::mutex mutex;
    std::condition_variable changed;
    bool holding = false;
    bool release = false;
    ::JobSystem::WorkStealingThreadPool pool(1, 1);
    auto holder = std::make_unique<::JobSystem::JobChannel>(
        pool, ::JobSystem::JobChannelDesc{.Name = "Test blocking thread holder", .MaxRunning = 1});
    ::JobSystem::TaskHandle held = holder->Submit([&]
    {
        std::unique_lock<std::mutex> lock(mutex);
        holding = true;
        changed.notify_all();
        changed.wait(lock, [&] { return release; });
    });
    {
        std::unique_lock<std::mutex> lock(mutex);
        ASSERT_TRUE(changed.wait_for(lock, std::chrono::seconds(10), [&] { return holding; }));
    }

    {
        GameEngine::FileSystem::TreeRemoval removal(pool);
        removal.Remove(first);
        removal.Remove(second);
    }
    std::error_code ec;
    const bool queuedAtDestruction = std::filesystem::exists(first, ec) && std::filesystem::exists(second, ec);

    {
        std::lock_guard<std::mutex> lock(mutex);
        release = true;
    }
    changed.notify_all();
    held.Wait();
    holder.reset();
    pool.Shutdown();

    EXPECT_TRUE(queuedAtDestruction) << "a removal ran before its TreeRemoval was destroyed; the test proves nothing";
    EXPECT_FALSE(std::filesystem::exists(first, ec)) << "the removal holding the channel's slot was dropped";
    EXPECT_FALSE(std::filesystem::exists(second, ec)) << "a removal queued when its TreeRemoval was destroyed was dropped";
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, CopyToSelfPreservesSource)
{
    const auto root = MakeTempDir();
    const auto file = root / "source.txt";
    { std::ofstream out(file); out << "preserve this payload"; }
    EXPECT_FALSE(GameEngine::FileSystem::CopyFileContents(file, file));
    EXPECT_EQ(ReadAll(file), "preserve this payload");
    EXPECT_FALSE(GameEngine::FileSystem::CopyTree(file, file));
    EXPECT_EQ(ReadAll(file), "preserve this payload");
    std::filesystem::remove_all(root);
}

TEST(FileSystem, MissingSourcePreservesExistingDestination)
{
    const auto root = MakeTempDir();
    const auto to = root / "existing.txt";
    { std::ofstream out(to); out << "existing payload"; }
    EXPECT_FALSE(GameEngine::FileSystem::CopyFileContents(root / "missing.txt", to));
    EXPECT_EQ(ReadAll(to), "existing payload");
    std::filesystem::remove_all(root);
}

#if defined(_WIN32)
// Another program holds the second file, so the copy of the folder stops there.
TEST(FileSystem, AFolderCopyThatStopsLeavesNoNewFolder)
{
    const auto root = MakeTempDir();
    const auto from = root / "Trees";
    std::filesystem::create_directories(from / "Bark");
    { std::ofstream(from / "Bark" / "a.png") << "first"; }
    { std::ofstream(from / "b.png") << "held"; }
    const auto kept = root / "Kept";
    std::filesystem::create_directories(kept);
    { std::ofstream(kept / "own.png") << "own"; }
    {
        const GameEngine::TestUtils::ScopedFileRangeHold hold(from / "b.png", 0,
                                                              GameEngine::TestUtils::HeldAccess::ReadAndWrite);
        ASSERT_TRUE(hold.IsHeld());
        for (const ExistingFiles existing : {ExistingFiles::Replace, ExistingFiles::Refuse})
        {
            EXPECT_FALSE(GameEngine::FileSystem::CopyTree(from, root / "New", existing));
            EXPECT_FALSE(std::filesystem::exists(root / "New"));
        }
        EXPECT_FALSE(GameEngine::FileSystem::CopyTree(from, kept));
        EXPECT_EQ(ReadAll(kept / "own.png"), "own");
    }
    EXPECT_EQ(ReadAll(from / "Bark" / "a.png"), "first");
    std::filesystem::remove_all(root);
}
#endif

// Each name leads into the folder. The log tells a refusal from a copy that stops because its path gets too long.
TEST(FileSystem, AFolderIsNotCopiedIntoItself)
{
    const auto root = MakeTempDir();
    const auto folder = root / "Assets";
    std::filesystem::create_directories(folder / "Sub");
    { std::ofstream(folder / "bark.png") << "bark"; }
    const auto link = root / "Link";
    ASSERT_TRUE(MakeFolderLink(link, folder / "Sub"));
    const std::string absent(200, 'c');
    std::vector<std::filesystem::path> targets{folder, folder / "Sub", folder / "Sub" / absent, link / absent,
                                               root / "Absent" / ".." / "Assets" / absent};
#if defined(_WIN32)
    const GameEngine::TestUtils::ScopedSubstDrive driveAbove(root);
    const GameEngine::TestUtils::ScopedSubstDrive driveOfTheFolder(folder);
    ASSERT_FALSE(driveAbove.Root().empty() || driveOfTheFolder.Root().empty());
    targets.insert(targets.end(), {root / "ASSETS" / absent, driveAbove.Root() / "Assets" / absent,
                                   driveOfTheFolder.Root() / absent});
#endif
    Logger::Log::Initialize({Logger::LogLevel::Debug, false});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* const callbacks = sink.get();
    Logger::Log::AddSink(std::move(sink));
    std::atomic<std::size_t> refusals{0};
    const auto callbackId = callbacks->RegisterCallback([&refusals](const Logger::LogMessage& message) {
        if (message.Message.find("a folder cannot be copied into itself") != std::string::npos)
            ++refusals;
    });

    for (const std::filesystem::path& target : targets)
        EXPECT_FALSE(GameEngine::FileSystem::CopyTree(folder, target)) << GameEngine::PathToUtf8(target);
    Logger::Log::Flush();
    callbacks->UnregisterCallback(callbackId);
    EXPECT_EQ(refusals.load(), targets.size());
    EXPECT_EQ(EntryCount(folder), 2);
    EXPECT_EQ(EntryCount(folder / "Sub"), 0);

    EXPECT_TRUE(GameEngine::FileSystem::CopyTree(folder, root / "Assets2"));
    EXPECT_EQ(ReadAll(root / "Assets2" / "bark.png"), "bark");
    std::filesystem::remove_all(GameEngine::FileSystem::ExtendedLengthPath(root));
}

#if defined(_WIN32)
// Another program holds the second half of the source, so the copy stops in the middle.
TEST(FileSystem, ACopyThatStopsKeepsTheOldFileAndLeavesNoPart)
{
    const auto root = MakeTempDir();
    const auto from = root / "from.bin";
    const auto to = root / "to.bin";
    constexpr std::size_t kHalf = std::size_t{128} * 1024;
    { std::ofstream(from, std::ios::binary) << std::string(2 * kHalf, 'a'); }
    {
        const GameEngine::TestUtils::ScopedFileRangeHold hold(from, kHalf,
                                                              GameEngine::TestUtils::HeldAccess::ReadAndWrite);
        ASSERT_TRUE(hold.IsHeld());
        EXPECT_FALSE(GameEngine::FileSystem::CopyFileContents(from, to));
        EXPECT_EQ(GameEngine::FileSystem::ListFilesUnder(root).size(), 1u);
        { std::ofstream(to) << "old"; }
        EXPECT_FALSE(GameEngine::FileSystem::CopyFileContents(from, to));
        EXPECT_EQ(ReadAll(to), "old");
        EXPECT_EQ(GameEngine::FileSystem::ListFilesUnder(root).size(), 2u);
    }
    std::filesystem::remove_all(root);
}
#endif

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
// The process may write no more than half of the file, as on a disk that is full.
TEST(FileSystem, ACopyThatTheSystemStopsKeepsTheOldFileAndLeavesNoPart)
{
    const auto root = MakeTempDir();
    const auto from = root / "from.bin";
    const auto to = root / "to.bin";
    constexpr rlim_t kHalf = rlim_t{128} * 1024;
    { std::ofstream(from, std::ios::binary) << std::string(2 * kHalf, 'a'); }
    { std::ofstream(to) << "old"; }
    rlimit before{};
    ASSERT_EQ(::getrlimit(RLIMIT_FSIZE, &before), 0);
    // Without a handler, the signal of a write past the limit ends the process.
    const auto handler = std::signal(SIGXFSZ, SIG_IGN);
    const rlimit half{kHalf, before.rlim_max};
    ASSERT_EQ(::setrlimit(RLIMIT_FSIZE, &half), 0);
    const bool isCopied = GameEngine::FileSystem::CopyFileContents(from, to);
    const bool isNewCopied = GameEngine::FileSystem::CopyFileContents(from, root / "new.bin");
    ::setrlimit(RLIMIT_FSIZE, &before);
    std::signal(SIGXFSZ, handler);
    EXPECT_FALSE(isCopied);
    EXPECT_FALSE(isNewCopied);
    EXPECT_EQ(ReadAll(to), "old");
    EXPECT_EQ(GameEngine::FileSystem::ListFilesUnder(root).size(), 2u);
    std::filesystem::remove_all(root);
}

TEST(FileSystem, NativeCopiesPreserveExecutablePermissions)
{
    const auto root = MakeTempDir();
    const auto from = root / "src" / "script.sh";
    std::filesystem::create_directory(from.parent_path());
    { std::ofstream out(from); out << "#!/bin/sh\nexit 0\n"; }
    const auto expected = std::filesystem::perms::owner_read |
                          std::filesystem::perms::owner_write |
                          std::filesystem::perms::owner_exec;
    std::filesystem::permissions(from, expected);
    ASSERT_TRUE(GameEngine::FileSystem::CopyFileContents(from, root / "single.sh"));
    EXPECT_EQ(std::filesystem::status(root / "single.sh").permissions(), expected);
    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(from.parent_path(), root / "tree"));
    EXPECT_EQ(std::filesystem::status(root / "tree" / "script.sh").permissions(), expected);
    std::filesystem::remove_all(root);
}
#endif
TEST(FileSystem, PublishFileReplacesDestinationAndConsumesTemp)
{
    const auto root = MakeTempDir();
    const auto target = root / "cache" / "artifact.bin";
    const auto temp = root / "cache" / "artifact.bin.tmp";
    std::filesystem::create_directories(target.parent_path());
    { std::ofstream(target, std::ios::binary) << "old-bytes"; }
    { std::ofstream(temp, std::ios::binary) << "new-bytes-longer"; }

    ASSERT_TRUE(GameEngine::FileSystem::PublishFile(temp, target));
    EXPECT_EQ(ReadAll(target), "new-bytes-longer");

    std::error_code ec;
    EXPECT_FALSE(std::filesystem::exists(temp, ec));

    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, PublishFileCreatesAbsentDestination)
{
    const auto root = MakeTempDir();
    const auto target = root / "cache" / "fresh.bin";
    const auto temp = root / "cache" / "fresh.bin.tmp";
    std::filesystem::create_directories(target.parent_path());
    { std::ofstream(temp, std::ios::binary) << "first"; }

    ASSERT_TRUE(GameEngine::FileSystem::PublishFile(temp, target));
    EXPECT_EQ(ReadAll(target), "first");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, PublishFileWithMissingTempFailsWithoutRetryAndLeavesDestinationIntact)
{
    // The destination is never unlinked speculatively: a failed publish must not
    // be able to leave the caller with no file at all.
    const auto root = MakeTempDir();
    const auto target = root / "cache" / "kept.bin";
    std::filesystem::create_directories(target.parent_path());
    { std::ofstream(target, std::ios::binary) << "keep-me"; }

    const auto started = std::chrono::steady_clock::now();
    const bool published = GameEngine::FileSystem::PublishFile(root / "cache" / "absent.tmp", target);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_FALSE(published);
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 150)
        << "A missing source cannot recover during the 200 ms retry delay";
    EXPECT_EQ(ReadAll(target), "keep-me");

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, PublishFileFromManyThreadsIntoOneDirectory)
{
    // Several threads publish into one directory while others resolve paths in the same tree. For the browser's file
    // system, Tests/Wasm/FileSystemSmoke.cpp has the same shape.
    const auto root = MakeTempDir();
    const auto dir = root / "cache" / "Tex";
    std::filesystem::create_directories(dir);

    constexpr int kThreads = 4;
    constexpr int kPerThread = 40;
    std::atomic<int> published{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back(
            [&, t]
            {
                for (int i = 0; i < kPerThread; ++i)
                {
                    const auto target = dir / ("t" + std::to_string(t) + "-" + std::to_string(i) + ".bin");
                    auto temp = target;
                    temp += ".tmp";
                    { std::ofstream(temp, std::ios::binary) << "payload" << t << i; }
                    if (GameEngine::FileSystem::PublishFile(temp, target))
                        ++published;
                    std::ifstream probe(target, std::ios::binary);
                    (void)probe.peek();
                }
            });
    }
    for (auto& thread : threads)
        thread.join();

    EXPECT_EQ(published.load(), kThreads * kPerThread);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, PublishToSelfPreservesFile)
{
    const auto root = MakeTempDir();
    const auto file = root / "kept.bin";
    { std::ofstream(file, std::ios::binary) << "keep-me"; }
    EXPECT_TRUE(GameEngine::FileSystem::PublishFile(file, file));
    EXPECT_EQ(ReadAll(file), "keep-me");
    std::filesystem::remove_all(root);
}

TEST(FileSystem, FailedPublicationPreservesDestinationDirectory)
{
    const auto root = MakeTempDir();
    const auto target = root / "kept";
    const auto temp = root / "replacement.tmp";
    std::filesystem::create_directory(target);
    { std::ofstream(target / "sentinel.bin", std::ios::binary) << "keep-me"; }
    { std::ofstream(temp, std::ios::binary) << "replacement"; }
    EXPECT_FALSE(GameEngine::FileSystem::PublishFile(temp, target));
    EXPECT_EQ(ReadAll(target / "sentinel.bin"), "keep-me");
    EXPECT_FALSE(std::filesystem::exists(temp));
    std::filesystem::remove_all(root);
}

// The path of a loaded asset is in lower case on a disk that takes `Paint` and `paint` for one name, and its save uses
// that path. On any other disk these are two files, and the save makes the second one.
TEST(FileSystem, AReplacedFileKeepsTheLettersOfItsName)
{
    using Names = std::vector<std::string>;
    const auto root = MakeTempDir();
    for (const bool isPublished : {false, true})
    {
        SCOPED_TRACE(isPublished ? "PublishFile" : "ReplaceFileContents");
        const auto folder = root / (isPublished ? "published" : "replaced");
        std::filesystem::create_directories(folder);
        { std::ofstream(folder / "Paint.material", std::ios::binary) << "old"; }
        const auto asked = folder / "paint.material";
        if (isPublished)
        {
            const auto temp = GameEngine::FileSystem::MakeTemporarySiblingPath(asked);
            { std::ofstream(temp, std::ios::binary) << "new"; }
            EXPECT_TRUE(GameEngine::FileSystem::PublishFile(temp, asked));
        }
        else
            EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(asked, "new"));

        const bool isOther = GameEngine::FileSystem::IsCaseSensitive();
        EXPECT_EQ(NamesIn(folder), isOther ? Names({"Paint.material", "paint.material"}) : Names({"Paint.material"}));
        EXPECT_EQ(ReadAll(asked), "new");
        EXPECT_EQ(ReadAll(folder / "Paint.material"), isOther ? "old" : "new");
    }

    // A name that no file has comes as given.
    const auto folder = root / "made";
    std::filesystem::create_directories(folder);
    EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(folder / "Rust.Material", "new"));
    EXPECT_EQ(NamesIn(folder), Names({"Rust.Material"}));
    std::filesystem::remove_all(root);
}

// A file takes the place of a folder link and the name of the link in its letters, not the name of the linked folder.
TEST(FileSystem, AFileThatReplacesAFolderLinkTakesTheNameOfTheLink)
{
    const auto root = MakeTempDir();
    const auto project = root / "project";
    const auto linked = root / "shared" / "Rust";
    std::filesystem::create_directories(project);
    std::filesystem::create_directories(linked);
    const auto link = project / "Linked";
    ASSERT_TRUE(MakeFolderLink(link, linked));
    const auto asked = GameEngine::FileSystem::IsCaseSensitive() ? link : project / "linked";
    const auto temp = GameEngine::FileSystem::MakeTemporarySiblingPath(asked);
    { std::ofstream(temp, std::ios::binary) << "new"; }

    EXPECT_TRUE(GameEngine::FileSystem::PublishFile(temp, asked));
    EXPECT_EQ(NamesIn(project), std::vector<std::string>({"Linked"}));
    EXPECT_EQ(ReadAll(link), "new");
    EXPECT_TRUE(std::filesystem::is_empty(linked));
    // On a failure the link goes first, so the removal of the tree never goes through it.
    std::filesystem::remove(link);
    std::filesystem::remove_all(root);
}

// PublishFile decides what stays on the disk after a refusal: the file at the temporary path can have the only whole
// contents. So the owner of the temporary file removes nothing after Publish returned.
TEST(FileSystem, AFileThatARefusedPublishLeavesStaysOnTheDisk)
{
    const auto root = MakeTempDir();
    const auto target = root / "kept";
    const auto temp = root / "replacement.tmp";
    std::filesystem::create_directory(target);
    {
        GameEngine::FileSystem::ReplacementFile replacement(temp);
        const std::error_code createError = replacement.Create();
        ASSERT_FALSE(createError) << createError.message();
        replacement.Stream() << "new";
        ASSERT_TRUE(replacement.EndWrite());
        // A file cannot replace a folder.
        ASSERT_FALSE(replacement.Publish(target, nullptr));
        ASSERT_FALSE(std::filesystem::exists(temp)) << "the refused publish did not remove its file";
        { std::ofstream(temp, std::ios::binary) << "the only whole contents"; }
    }
    EXPECT_EQ(ReadAll(temp), "the only whole contents");
    std::filesystem::remove_all(root);
}

// Denies the first allocation of a save, then the second, until a save asks for no more. A path past the plain Windows
// limit takes memory after the write and before the rename.
TEST(FileSystem, ASaveWithoutMemoryKeepsTheOldFileAndLeavesNoTemporaryFile)
{
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    using GameEngine::FileSystem::ExtendedLengthPath;
    using GameEngine::Memory::Testing::FaultRepeat;
    constexpr std::uint32_t kMostAllocations = 1000;
    for (const std::size_t extraFolders : {std::size_t{1}, std::size_t{300}})
    {
        SCOPED_TRACE(extraFolders);
        const auto root = MakeTempDir();
        const auto folder = root / LongRelativeFolder(extraFolders);
        const auto target = folder / "Names.scene";
        ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath(folder)));
        std::uint32_t failed = 0;
        std::uint32_t match = 1;
        for (bool denied = true; denied && match <= kMostAllocations; ++match)
        {
            { std::ofstream(ExtendedLengthPath(target), std::ios::binary) << "old"; }
            bool saved = false;
            {
                const GameEngine::Memory::Testing::ScopedAllocationFault fault(0, match, FaultRepeat::Once);
                try
                {
                    saved = GameEngine::FileSystem::ReplaceFileContents(target, "new");
                }
                catch (const std::bad_alloc&)
                {
                }
                denied = fault.Fired();
            }
            failed += saved ? 0 : 1;
            ASSERT_EQ(ReadAll(ExtendedLengthPath(target)), saved ? "new" : "old") << "allocation " << match;
            ASSERT_EQ(EntryCount(ExtendedLengthPath(folder)), 1) << "allocation " << match << ": a file was left";
        }
        EXPECT_LE(match, kMostAllocations);
        EXPECT_GT(failed, 0u);
        std::filesystem::remove_all(ExtendedLengthPath(root));
    }
}

// A name that is taken, by a file or a folder, stays as it is. Of many callers at one moment one gets the name.
TEST(FileSystem, CreateNewFileTakesOnlyAFreeName)
{
    using GameEngine::FileSystem::CreateNewFile;
    const std::filesystem::path folder = MakeTempDir();
    std::error_code error;
    EXPECT_TRUE(CreateNewFile(folder / "free.txt", error)) << error.message();
    EXPECT_EQ(std::filesystem::file_size(folder / "free.txt"), 0u);

    std::ofstream(folder / "taken.txt") << "old";
    std::filesystem::create_directory(folder / "folder");
    for (const std::filesystem::path& path : {folder / "taken.txt", folder / "folder"})
    {
        EXPECT_FALSE(CreateNewFile(path, error)) << path;
        EXPECT_EQ(error, std::errc::file_exists) << path << ": " << error.message();
    }
    EXPECT_EQ(std::filesystem::file_size(folder / "taken.txt"), 3u);

    EXPECT_FALSE(CreateNewFile(folder / "missing" / "new.txt", error));
    EXPECT_TRUE(error && error != std::errc::file_exists) << error.message();

    std::atomic<int> winners{0};
    std::vector<std::thread> callers;
    for (int caller = 0; caller < 8; ++caller)
        callers.emplace_back([&winners, path = folder / "wanted.txt"]
                             {
                                 std::error_code ignored;
                                 winners += CreateNewFile(path, ignored);
                             });
    for (std::thread& caller : callers)
        caller.join();
    EXPECT_EQ(winners, 1);
    std::filesystem::remove_all(folder);
}

// The target of a link can be outside of the project, so a link to nothing counts as taken and its target is not made.
TEST(FileSystem, CreateNewFileDoesNotMakeTheTargetOfALinkToNothing)
{
    const std::filesystem::path folder = MakeTempDir();
    std::error_code error;
    std::filesystem::create_symlink(folder / "nowhere.txt", folder / "link.txt", error);
    if (error)
    {
        std::filesystem::remove_all(folder);
        GTEST_SKIP() << "This process cannot make a symbolic link to a file: " << error.message();
    }

    EXPECT_FALSE(GameEngine::FileSystem::CreateNewFile(folder / "link.txt", error));
    EXPECT_EQ(error, std::errc::file_exists) << error.message();
    EXPECT_FALSE(std::filesystem::exists(folder / "nowhere.txt"));
    EXPECT_TRUE(std::filesystem::is_symlink(folder / "link.txt"));
    std::filesystem::remove_all(folder);
}

TEST(FileSystem, ReplaceFileContentsWritesTheWholeFileAndLeavesNoTemporaryFile)
{
    const auto root = MakeTempDir();
    const auto target = root / "settings.json";
    { std::ofstream(target, std::ios::binary) << "old-bytes-that-are-longer"; }

    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, "new"));
    EXPECT_EQ(ReadAll(target), "new");
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(root), std::filesystem::directory_iterator()), 1);
    std::filesystem::remove_all(root);
}

// `stillCurrent` is asked after the last byte: false keeps the old file and leaves no temporary file and no reason.
TEST(FileSystem, ReplaceFileContentsKeepsTheTargetWhenItIsNoLongerCurrent)
{
    const auto root = MakeTempDir();
    const auto target = root / "AssetDatabase.assetdb";
    { std::ofstream(target, std::ios::binary) << "old"; }
    bool written = false;
    bool askedAfterTheWrite = false;
    std::string reason;
    const auto write = [&written](std::ostream& out)
    {
        out << "new";
        written = true;
    };

    EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, write, &reason, [&] {
        askedAfterTheWrite = written;
        return false;
    }));
    EXPECT_TRUE(askedAfterTheWrite);
    EXPECT_EQ(reason, "");
    EXPECT_EQ(ReadAll(target), "old");
    EXPECT_EQ(EntryCount(root), 1) << "the temporary file was left beside the target";

    EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, write, &reason, [] { return true; }));
    EXPECT_EQ(ReadAll(target), "new");
    std::filesystem::remove_all(root);
}

// A read of the engine (the watcher, an import, a hash) is open during the save. The save goes through, and the read
// keeps the bytes of the file that it opened.
TEST(FileSystem, AFileIsReplacedWhileAnEngineReadHasItOpen)
{
    const auto root = MakeTempDir();
    const auto target = root / "Game.scene";
    { std::ofstream(target, std::ios::binary) << "old"; }
    GameEngine::SharedFileReader reader(target);
    ASSERT_TRUE(reader.IsOpen());

    std::string reason;
    EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, "new", &reason)) << reason;
    char read[4] = {};
    EXPECT_EQ(reader.Read(read, sizeof(read)), 3);
    EXPECT_EQ(std::string(read, 3), "old");
    reader.Close();
    EXPECT_EQ(ReadAll(target), "new");
    EXPECT_EQ(EntryCount(root), 1);
    std::filesystem::remove_all(root);
}

#ifdef _WIN32
// Opens `path` as the C runtime does: it shares read and write, not delete. A virus scanner can hold a file like that.
std::FILE* OpenWithoutSharingDelete(const std::filesystem::path& path)
{
    return ::_wfsopen(path.c_str(), L"rb", _SH_DENYNO);
}

// A program that opens each new file tries to hold the temporary file of a save until the save is over.
TEST(FileSystem, AProgramThatOpensTheTemporaryFileOfASaveDoesNotStopTheSave)
{
    const auto root = MakeTempDir();
    const auto target = root / "Names.scene";
    { std::ofstream(target, std::ios::binary) << "old"; }

    std::FILE* held = nullptr;
    std::string reason;
    EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, [&](std::ostream& out) {
        out << "new";
        for (const auto& entry : std::filesystem::directory_iterator(root))
            if (entry.path() != target)
                held = OpenWithoutSharingDelete(entry.path());
    }, &reason)) << reason;
    if (held)
        std::fclose(held);
    EXPECT_EQ(ReadAll(target), "new");
    EXPECT_EQ(EntryCount(root), 1);
    std::filesystem::remove_all(root);
}

// A child program inherits each inheritable handle that is open when it starts, and keeps it for its whole life.
TEST(FileSystem, AChildProgramThatStartsDuringASaveDoesNotStopTheSave)
{
    const auto root = MakeTempDir();
    const auto target = root / "Names.scene";
    { std::ofstream(target, std::ios::binary) << "old"; }

    std::FILE* child = nullptr;
    std::string reason;
    EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, [&](std::ostream& out) {
        out << "new";
        // Three seconds: longer than all attempts of a refused rename.
        child = ::_popen("ping -n 4 127.0.0.1 > nul", "r");
    }, &reason)) << reason;
    ASSERT_NE(child, nullptr);
    ::_pclose(child);
    EXPECT_EQ(ReadAll(target), "new");
    std::filesystem::remove_all(root);
}

// Long enough for the answer beside large builds.
constexpr std::chrono::milliseconds kPatience = std::chrono::minutes(1);

// The holders of `file`, which has at least one. While an earlier question still runs there is no answer, so this asks
// again until it has ended.
std::string HoldersOf(const std::filesystem::path& file)
{
    const auto deadline = std::chrono::steady_clock::now() + kPatience;
    std::string holders;
    while (holders.empty() && std::chrono::steady_clock::now() < deadline)
    {
        holders = GameEngine::FileSystem::DescribeFileHolders(file, kPatience);
        if (holders.empty())
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return holders;
}

bool NamesWhoHasTheFile(std::string_view reason)
{
    return reason.find("; the file is open in ") != std::string_view::npos ||
           reason.find("; this program itself has the file open") != std::string_view::npos;
}

// The reason of a refused save of `target`. A save whose question passes its limit names no program, so the save is made
// again when that question has ended. Empty when Windows is too slow for the limit each time.
std::string ReasonOfARefusedSave(const std::filesystem::path& target, std::string_view bytes)
{
    constexpr int kMostSaves = 10;
    std::string reason;
    bool isTooSlow = false;
    for (int save = 0; save < kMostSaves && !NamesWhoHasTheFile(reason); ++save)
    {
        const auto asked = std::chrono::steady_clock::now();
        (void)HoldersOf(target);
        isTooSlow = std::chrono::steady_clock::now() - asked >= GameEngine::FileSystem::kMostHolderWait;
        reason.clear();
        EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, bytes, &reason));
    }
    return isTooSlow && !NamesWhoHasTheFile(reason) ? std::string{} : reason;
}

constexpr const char* kWindowsTooSlow = "Windows needs longer for the names than a save waits";

// A child program has the target open and does not share delete, so the save is refused. The reason names the program.
TEST(FileSystem, ARefusedSaveNamesTheProgramThatHasTheFileOpen)
{
    const auto root = MakeTempDir();
    const auto target = root / "Names.scene";
    { std::ofstream(target, std::ios::binary) << "old"; }

    std::FILE* const inherited = OpenWithoutSharingDelete(target);
    ASSERT_NE(inherited, nullptr);
    // It reads its input until _pclose ends that, so it has the target open for each attempt and for the question.
    std::FILE* const child = ::_popen("findstr x > nul", "w");
    const std::string both = HoldersOf(target);
    std::fclose(inherited);
    ASSERT_NE(child, nullptr);
    EXPECT_NE(both.find("'cmd.exe' (process "), std::string::npos) << both;
    EXPECT_NE(both.find(", and in this program itself"), std::string::npos) << both;
    const std::string reason = ReasonOfARefusedSave(target, "new");
    ::_pclose(child);
    if (reason.empty())
        GTEST_SKIP() << kWindowsTooSlow;
    EXPECT_NE(reason.find("; the file is open in "), std::string::npos) << reason;
    EXPECT_NE(reason.find("'cmd.exe' (process "), std::string::npos) << reason;
    EXPECT_EQ(reason.find("this program itself"), std::string::npos) << reason;
    EXPECT_EQ(ReadAll(target), "old");
    EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, "new"));
    std::filesystem::remove_all(root);
}

// A virus scanner holds the temporary file of a copy with ExistingFiles::Keep. The user must not look at the new file.
TEST(FileSystem, ARefusedNewFileNamesTheTemporaryFileAndWhoHoldsIt)
{
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_held"));
    const auto staged = temp.Path() / "a.staged";
    { std::ofstream(staged) << "new"; }
    std::FILE* const held = OpenWithoutSharingDelete(staged);
    ASSERT_NE(held, nullptr);
    const auto asked = std::chrono::steady_clock::now();
    (void)HoldersOf(staged);
    const bool isTooSlow = std::chrono::steady_clock::now() - asked >= GameEngine::FileSystem::kMostHolderWait;
    std::string reason;
    EXPECT_FALSE(GameEngine::FileSystem::PublishNewFile(staged, temp.Path() / "a.txt", reason));
    std::fclose(held);
    EXPECT_NE(reason.find(": '" + GameEngine::PathToUtf8(staged) + "'"), std::string::npos) << reason;
    EXPECT_TRUE(reason.ends_with("; no file was written")) << reason;
    if (isTooSlow)
        GTEST_SKIP() << kWindowsTooSlow;
    EXPECT_NE(reason.find("; this program itself has the file open"), std::string::npos) << reason;
}

// The question for the programs follows a refused save, so a lack of memory does not hide that refusal.
TEST(FileSystem, TheNamesOfTheHoldersWithoutMemoryThrowNothing)
{
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    const auto root = MakeTempDir();
    const auto file = root / "Names.scene";
    { std::ofstream(file, std::ios::binary) << "old"; }
    std::FILE* const held = OpenWithoutSharingDelete(file);
    ASSERT_NE(held, nullptr);
    ASSERT_NE(HoldersOf(file), "") << "an earlier question still runs";
    constexpr std::uint32_t kMostAllocations = 50;
    std::uint32_t match = 1;
    for (bool denied = true; denied && match <= kMostAllocations; ++match)
    {
        const GameEngine::Memory::Testing::ScopedAllocationFault fault(0, match,
                                                                       GameEngine::Memory::Testing::FaultRepeat::Once);
        EXPECT_NO_THROW((void)GameEngine::FileSystem::DescribeFileHolders(file, kPatience)) << "allocation " << match;
        denied = fault.Fired();
    }
    EXPECT_GT(match, 2u) << "the question asked for no memory";
    // Not the whole text: a virus scanner can have the new file open too.
    const std::string holders = HoldersOf(file);
    EXPECT_NE(holders.find("this program itself"), std::string::npos) << holders;
    std::fclose(held);
    std::filesystem::remove_all(root);
}

// Windows needs seconds for the answer beside large builds. A save does not wait for it past the limit.
TEST(FileSystem, TheQuestionForTheHoldersEndsAtItsLimit)
{
    const auto root = MakeTempDir();
    const auto file = root / "Names.scene";
    { std::ofstream(file, std::ios::binary) << "old"; }
    std::FILE* const held = OpenWithoutSharingDelete(file);
    ASSERT_NE(held, nullptr);
    // An answer can still be in time when the PC stops this thread for as long as the question takes.
    constexpr int kMostQuestions = 20;
    int answered = 0;
    while (answered < kMostQuestions &&
           !GameEngine::FileSystem::DescribeFileHolders(file, std::chrono::milliseconds(0)).empty())
        ++answered;
    EXPECT_LT(answered, kMostQuestions) << "each question waited for its answer";
    EXPECT_NE(HoldersOf(file), "") << "the same question has an answer";
    std::fclose(held);
    std::filesystem::remove_all(root);
}

// The thread of a question goes on after its limit. A second refused save starts no thread beside it.
TEST(FileSystem, AQuestionForTheHoldersBesideAnotherHasNoAnswer)
{
    const auto root = MakeTempDir();
    const auto file = root / "Names.scene";
    { std::ofstream(file, std::ios::binary) << "old"; }
    std::FILE* const held = OpenWithoutSharingDelete(file);
    ASSERT_NE(held, nullptr);
    // The first question can have ended when the PC stops this thread between the two.
    constexpr int kMostPairs = 20;
    int answered = 0;
    std::string second;
    do
    {
        (void)GameEngine::FileSystem::DescribeFileHolders(file, std::chrono::milliseconds(0));
        second = GameEngine::FileSystem::DescribeFileHolders(file, kPatience);
    } while (!second.empty() && ++answered < kMostPairs);
    EXPECT_LT(answered, kMostPairs) << "each second question had an answer";
    EXPECT_NE(HoldersOf(file), "") << "a question after the first has ended has an answer";
    std::fclose(held);
    std::filesystem::remove_all(root);
}

// A program that holds a caller's own temporary file without sharing delete stops its publication. The reason names the
// temporary file, and the target keeps its bytes.
TEST(FileSystem, PublishFileNamesATemporaryFileThatAnotherProgramHolds)
{
    const auto root = MakeTempDir();
    const auto target = root / "Names.scene";
    const auto temp = root / "Names.scene.tmp";
    { std::ofstream(target, std::ios::binary) << "old"; }
    { std::ofstream(temp, std::ios::binary) << "new"; }

    std::FILE* const held = OpenWithoutSharingDelete(temp);
    ASSERT_NE(held, nullptr);
    std::string reason;
    EXPECT_FALSE(GameEngine::FileSystem::PublishFile(temp, target, &reason));
    std::fclose(held);
    EXPECT_NE(reason.find("'" + GameEngine::PathToUtf8(temp) + "'"), std::string::npos) << reason;
    EXPECT_EQ(ReadAll(target), "old");
    std::filesystem::remove_all(root);
}

// A program that polls for the new file can open it at any moment, also between the two opens that make it. It shares
// delete and not write, as a program does that reads a file which must not change meanwhile.
TEST(FileSystem, AProgramThatOpensTheNewFileOfASaveAtOnceDoesNotStopItsCreate)
{
    const auto root = MakeTempDir();
    const auto temp = root / "Names.scene.tmp";
    std::atomic<bool> stop{false};
    std::thread reader([&] {
        while (!stop.load())
        {
            const HANDLE file = ::CreateFileW(temp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE)
                ::CloseHandle(file);
        }
    });
    constexpr int kSaves = 2000;
    int refused = 0;
    for (int save = 0; save < kSaves; ++save)
        refused += GameEngine::FileSystem::ReplacementFile(temp).Create() ? 1 : 0;
    stop.store(true);
    reader.join();
    EXPECT_EQ(refused, 0) << "of " << kSaves;
    std::filesystem::remove_all(root);
}

// The path of the folder `root` through the PC's own network share. Empty when this user cannot open the share.
std::filesystem::path NetworkPathOf(const std::filesystem::path& root)
{
    std::wstring shared = L"\\\\localhost\\" + root.native();
    shared[shared.find(L':')] = L'$';
    std::error_code error;
    return std::filesystem::is_directory(shared, error) ? std::filesystem::path(shared) : std::filesystem::path();
}

// A network share takes no POSIX rename, so the save uses the plain one there, by the same open file.
TEST(FileSystem, ASaveOnANetworkShareReplacesTheFile)
{
    const auto root = MakeTempDir();
    const std::filesystem::path shared = NetworkPathOf(root);
    if (shared.empty())
    {
        std::filesystem::remove_all(root);
        GTEST_SKIP() << "This user cannot open the drive's administrative share";
    }
    { std::ofstream(root / "Names.scene", std::ios::binary) << "old"; }

    std::string reason;
    EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(shared / "Names.scene", "new", &reason)) << reason;
    EXPECT_EQ(ReadAll(root / "Names.scene"), "new");
    EXPECT_EQ(EntryCount(root), 1);
    std::filesystem::remove_all(root);
}

// The share refuses the POSIX form with an error that no wait can clear. The save waits for the error of the plain one.
TEST(FileSystem, ASaveOnANetworkShareWaitsForAProgramThatHoldsTheFile)
{
    const auto root = MakeTempDir();
    const std::filesystem::path shared = NetworkPathOf(root);
    if (shared.empty())
    {
        std::filesystem::remove_all(root);
        GTEST_SKIP() << "This user cannot open the drive's administrative share";
    }
    const auto target = root / "Names.scene";
    { std::ofstream(target, std::ios::binary) << "old"; }
    std::FILE* const held = OpenWithoutSharingDelete(target);
    ASSERT_NE(held, nullptr);
    std::thread program([held] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::fclose(held);
    });
    std::string reason;
    EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(shared / "Names.scene", "new", &reason)) << reason;
    program.join();
    EXPECT_EQ(ReadAll(target), "new");
    std::filesystem::remove_all(root);
}
#endif

// A writer that streams the contents replaces the file as the bytes form does; a writer whose stream fails keeps the
// old file and leaves no temporary file.
TEST(FileSystem, ReplaceFileContentsWritesWhatAStreamWriterPutsAndKeepsTheTargetWhenTheStreamFails)
{
    const auto root = MakeTempDir();
    const auto target = root / "cache.bin";
    { std::ofstream(target, std::ios::binary) << "old-bytes-that-are-longer"; }

    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, [](std::ostream& out) { out << "new" << 42; }));
    EXPECT_EQ(ReadAll(target), "new42");
    EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, [](std::ostream& out)
                                                             { out << "cut"; out.setstate(std::ios::badbit); }));
    EXPECT_EQ(ReadAll(target), "new42");
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(root), std::filesystem::directory_iterator()), 1)
        << "the temporary file was left beside the target";
    std::filesystem::remove_all(root);
}

TEST(FileSystem, ReplaceFileContentsWhoseTemporaryFileCannotBeWrittenWritesNothing)
{
    // The folder of the target does not exist, so the temporary file cannot be written.
    const auto root = MakeTempDir();
    const auto target = root / "missing" / "settings.json";

    EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, "new"));
    EXPECT_FALSE(std::filesystem::exists(target.parent_path()));
    EXPECT_TRUE(std::filesystem::is_empty(root));
    std::filesystem::remove_all(root);
}

// The warning of a failed write names the file, the system's reason and what to do.
TEST(FileSystem, ReplaceFileContentsWhoseWriteFailsLogsThePathTheSystemsReasonAndTheFix)
{
    const auto root = MakeTempDir();
    const auto target = root / "missing" / "settings.json";
    Logger::Log::Initialize({Logger::LogLevel::Debug, false});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* const callbacks = sink.get();
    Logger::Log::AddSink(std::move(sink));
    std::mutex linesMutex;
    std::vector<std::string> warnings;
    Logger::Log::Flush(); // The queue can hold a warning of an earlier test.
    const auto callbackId = callbacks->RegisterCallback([&](const Logger::LogMessage& message) {
        if (message.Level != Logger::LogLevel::Warning)
            return;
        const std::lock_guard lock(linesMutex);
        warnings.push_back(message.Message);
    });

    std::string reason;
    EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, "new", &reason));
    Logger::Log::Flush();
    callbacks->UnregisterCallback(callbackId);

    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("could not write '" + GameEngine::PathToUtf8(target) + "'"), std::string::npos)
        << warnings[0];
#ifdef _WIN32
    const std::error_code noFolder(ERROR_PATH_NOT_FOUND, std::system_category());
#else
    const std::error_code noFolder(ENOENT, std::generic_category());
#endif
    EXPECT_EQ(reason, GameEngine::FileSystem::SystemReason(noFolder) + "; no file was written");
    EXPECT_NE(warnings[0].find("(" + reason + ")"), std::string::npos) << warnings[0];
    EXPECT_NE(warnings[0].find("its folder exists and is writable and that the disk has free space"), std::string::npos)
        << warnings[0];
    std::filesystem::remove_all(root);
}

// macOS and Linux refuse a look at such a name with an error of its own. Only they can fail this test.
TEST(FileSystem, ANameThatIsTooLongForTheSystemIsFree)
{
    const auto root = MakeTempDir();
    const auto file = root / (std::string(300, 'n') + ".scene");
    GameEngine::String text;
    EXPECT_FALSE(GameEngine::FileSystem::IsNameTaken(file));
    EXPECT_EQ(GameEngine::ReadOptionalFileText(file, text), GameEngine::OptionalFileRead::Absent);
    std::filesystem::remove_all(root);
}

TEST(FileSystem, AReadOfAnOptionalFileTellsAMissingFileFromOneThatDoesNotRead)
{
    using GameEngine::OptionalFileRead;
    const auto root = MakeTempDir();
    const auto file = root / "settings.json";
    GameEngine::String text = "earlier";
    EXPECT_EQ(GameEngine::ReadOptionalFileText(file, text), OptionalFileRead::Absent);
    EXPECT_TRUE(text.empty());
    EXPECT_FALSE(GameEngine::FileSystem::IsNameTaken(file));

    // No read opens a folder, and it has the name.
    std::filesystem::create_directory(file);
    EXPECT_EQ(GameEngine::ReadOptionalFileText(file, text), OptionalFileRead::Unreadable);
    EXPECT_TRUE(GameEngine::FileSystem::IsNameTaken(file));

    std::filesystem::remove(file);
    { std::ofstream(file, std::ios::binary) << "{}"; }
    EXPECT_EQ(GameEngine::ReadOptionalFileText(file, text), OptionalFileRead::Whole);
    EXPECT_EQ(text, "{}");
    std::filesystem::remove_all(root);
}

TEST(FileSystem, ReplaceFileContentsWhosePublishFailsKeepsTheTarget)
{
    // A folder at the target path cannot be replaced by a file.
    const auto root = MakeTempDir();
    const auto target = root / "kept";
    std::filesystem::create_directory(target);
    { std::ofstream(target / "sentinel.bin", std::ios::binary) << "keep-me"; }

    std::string reason;
    EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, "replacement", &reason));
    EXPECT_FALSE(reason.empty());
    EXPECT_EQ(ReadAll(target / "sentinel.bin"), "keep-me");
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(root), std::filesystem::directory_iterator()), 1)
        << "the temporary file was left beside the target";
    std::filesystem::remove_all(root);
}

#if defined(_WIN32)
// Another program holds the target and does not share delete, so it can be neither written past its end nor replaced:
// the target keeps every byte, no temporary file stays, and the reason names the held file.
TEST(FileSystem, ReplaceFileContentsOfATargetAnotherProgramHoldsKeepsItsBytes)
{
    const auto root = MakeTempDir();
    const auto target = root / "authored.material";
    const std::string authored = "authored";
    { std::ofstream(target, std::ios::binary) << authored; }
    {
        const GameEngine::TestUtils::ScopedFileRangeHold hold(target, authored.size());
        ASSERT_TRUE(hold.IsHeld());

        const std::string reason = ReasonOfARefusedSave(target, "a longer replacement");
        EXPECT_EQ(ReadAll(target), authored);
        if (reason.empty())
            GTEST_SKIP() << kWindowsTooSlow;

        const std::error_code held(ERROR_SHARING_VIOLATION, std::system_category());
        EXPECT_TRUE(reason.starts_with(GameEngine::FileSystem::SystemReason(held) + "; ")) << reason;
        EXPECT_NE(reason.find("this program itself"), std::string::npos) << reason;
        EXPECT_TRUE(reason.ends_with("; the file is as it was")) << reason;
    }
    EXPECT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, "a longer replacement"));
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(root), std::filesystem::directory_iterator()), 1)
        << "the temporary file was left beside the target";
    std::filesystem::remove_all(root);
}
#endif

// A save through a symbolic link writes the file that the link names and keeps the link. A relative link reads
// against the folder of the link.
TEST(FileSystem, AReplaceThroughASymbolicLinkKeepsTheLinkAndWritesTheLinkedFile)
{
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "shared");
    std::filesystem::create_directories(root / "project");
    const auto linked = root / "shared" / "fire.particlestack";
    const auto link = root / "project" / "fire.particlestack";
    const auto linkText = std::filesystem::path("..") / "shared" / "fire.particlestack";
    { std::ofstream(linked, std::ios::binary) << "old-bytes-that-are-longer"; }
    std::error_code linkError;
    std::filesystem::create_symlink(linkText, link, linkError);
    if (linkError)
    {
        std::filesystem::remove_all(root);
        GTEST_SKIP() << "This process cannot make a symbolic link to a file: " << linkError.message();
    }

    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(link, "new"));
    ASSERT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_EQ(std::filesystem::read_symlink(link), linkText);
    EXPECT_EQ(ReadAll(linked), "new");
    EXPECT_EQ(EntryCount(root / "shared"), 1) << "the temporary file was left beside the linked file";
    EXPECT_EQ(EntryCount(root / "project"), 1);
    std::filesystem::remove_all(root);
}

// A copy onto a link writes the file that the link names and keeps the link, as a save does.
TEST(FileSystem, ACopyOntoALinkWritesTheFileThatItNamesAndKeepsTheLink)
{
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "shared");
    const auto linked = root / "shared" / "intro.timeline";
    const auto link = root / "intro.timeline";
    const auto from = root / "new.timeline";
    { std::ofstream(linked, std::ios::binary) << "old"; }
    { std::ofstream(from, std::ios::binary) << "new"; }
    std::error_code linkError;
    std::filesystem::create_symlink(linked, link, linkError);
    if (linkError)
    {
        std::filesystem::remove_all(root);
        GTEST_SKIP() << "This process cannot make a symbolic link to a file: " << linkError.message();
    }

    EXPECT_TRUE(GameEngine::FileSystem::CopyFileContents(from, link));
    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_EQ(ReadAll(linked), "new");
    EXPECT_EQ(EntryCount(root / "shared"), 1) << "the temporary file was left beside the linked file";
    std::filesystem::remove_all(root);
}

// A save through a link to a file that is missing makes that file and keeps the link.
TEST(FileSystem, AReplaceThroughALinkToAMissingFileMakesThatFileAndKeepsTheLink)
{
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "shared");
    const auto linked = root / "shared" / "intro.timeline";
    const auto link = root / "intro.timeline";
    std::error_code linkError;
    std::filesystem::create_symlink(linked, link, linkError);
    if (linkError)
    {
        std::filesystem::remove_all(root);
        GTEST_SKIP() << "This process cannot make a symbolic link to a file: " << linkError.message();
    }

    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(link, "new"));
    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_EQ(ReadAll(linked), "new");
    EXPECT_EQ(EntryCount(root / "shared"), 1) << "the temporary file was left beside the linked file";
    std::filesystem::remove_all(root);
}

// A save of a file whose folder is a link writes the file in the linked folder and keeps the folder link.
TEST(FileSystem, AReplaceOfAFileInALinkedFolderWritesTheFileThereAndKeepsTheFolderLink)
{
    const auto root = MakeTempDir();
    const auto real = root / "real";
    const auto linkedFolder = root / "linked";
    std::filesystem::create_directories(real);
    { std::ofstream(real / "walk.anim", std::ios::binary) << "old-bytes-that-are-longer"; }
    ASSERT_TRUE(MakeFolderLink(linkedFolder, real));

    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(linkedFolder / "walk.anim", "new"));
    EXPECT_EQ(ReadAll(real / "walk.anim"), "new");
    EXPECT_NE(std::filesystem::symlink_status(linkedFolder).type(), std::filesystem::file_type::directory);
    EXPECT_TRUE(std::filesystem::equivalent(linkedFolder, real));
    EXPECT_EQ(EntryCount(real), 1) << "the temporary file was left beside the file";
    // The link goes first, so the removal of the tree never goes through it.
    EXPECT_TRUE(std::filesystem::remove(linkedFolder));
    std::filesystem::remove_all(root);
}

// A save through a chain of relative links writes the file at the end of the chain and keeps each link.
TEST(FileSystem, AReplaceThroughAChainOfRelativeLinksWritesTheFileAtTheEndAndKeepsEachLink)
{
    const auto root = MakeTempDir();
    const auto linked = root / "terrain.layer";
    { std::ofstream(linked, std::ios::binary) << "old-bytes-that-are-longer"; }
    std::error_code linkError;
    std::filesystem::create_symlink("terrain.layer", root / "third.layer", linkError);
    if (linkError)
    {
        std::filesystem::remove_all(root);
        GTEST_SKIP() << "This process cannot make a symbolic link to a file: " << linkError.message();
    }
    std::filesystem::create_symlink("third.layer", root / "second.layer");
    std::filesystem::create_symlink("second.layer", root / "first.layer");

    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(root / "first.layer", "new"));
    EXPECT_EQ(ReadAll(linked), "new");
    EXPECT_EQ(std::filesystem::read_symlink(root / "first.layer"), "second.layer");
    EXPECT_EQ(std::filesystem::read_symlink(root / "second.layer"), "third.layer");
    EXPECT_EQ(std::filesystem::read_symlink(root / "third.layer"), "terrain.layer");
    EXPECT_EQ(EntryCount(root), 4) << "the temporary file was left beside the linked file";
    std::filesystem::remove_all(root);
}

// A save through a loop of links fails with one warning that names the link and the fix. Both links stay, and no
// temporary file stays.
TEST(FileSystem, AReplaceThroughALoopOfLinksFailsWithAWarningAndKeepsBothLinks)
{
    const auto root = MakeTempDir();
    const auto link = root / "loop.material";
    std::error_code linkError;
    std::filesystem::create_symlink("back.material", link, linkError);
    if (linkError)
    {
        std::filesystem::remove_all(root);
        GTEST_SKIP() << "This process cannot make a symbolic link to a file: " << linkError.message();
    }
    std::filesystem::create_symlink("loop.material", root / "back.material");
    Logger::Log::Initialize({Logger::LogLevel::Debug, false});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* const callbacks = sink.get();
    Logger::Log::AddSink(std::move(sink));
    std::mutex linesMutex;
    std::vector<std::string> warnings;
    Logger::Log::Flush(); // The queue can hold a warning of an earlier test.
    const auto callbackId = callbacks->RegisterCallback([&](const Logger::LogMessage& message) {
        if (message.Level != Logger::LogLevel::Warning)
            return;
        const std::lock_guard lock(linesMutex);
        warnings.push_back(message.Message);
    });

    std::string reason;
    EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(link, "new", &reason));
    EXPECT_NE(reason.find("symbolic link"), std::string::npos) << reason;
    Logger::Log::Flush();
    callbacks->UnregisterCallback(callbackId);

    ASSERT_EQ(warnings.size(), 1u);
    EXPECT_NE(warnings[0].find("could not write '" + GameEngine::PathToUtf8(link) + "'"), std::string::npos)
        << warnings[0];
    EXPECT_NE(warnings[0].find("Point the link at a file, then try again."), std::string::npos) << warnings[0];
    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_TRUE(std::filesystem::is_symlink(root / "back.material"));
    EXPECT_EQ(EntryCount(root), 2) << "a temporary file was left";
    std::filesystem::remove_all(root);
}

// The old file is back with its bytes and its write time, also when no allocation works and the path is longer than the
// 260 characters of a plain Windows path. No other file stays.
TEST(FileRestorePointTests, ARestoreGivesTheOldFileBackWithoutMemory)
{
    const GameEngine::TestUtils::ScopedDeepTempDir dir("ge_file_restore");
    for (const std::filesystem::path& folder :
         {dir.Path() / "short", dir.Path() / LongRelativeFolder(300)})
    {
        const std::filesystem::path target = folder / "Crate.prefab";
        const std::filesystem::path onDisk = GameEngine::FileSystem::ExtendedLengthPath(target);
        std::filesystem::create_directories(onDisk.parent_path());
        std::ofstream(onDisk, std::ios::binary) << "old";
        std::filesystem::last_write_time(onDisk,
                                         std::filesystem::last_write_time(onDisk) - std::chrono::hours(1));
        const std::filesystem::file_time_type written = std::filesystem::last_write_time(onDisk);

        GameEngine::FileSystem::FileRestorePoint before;
        std::string reason;
        ASSERT_TRUE(before.Capture(target, reason)) << reason;
        EXPECT_TRUE(before.HadFile());
        ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, "new", &reason)) << reason;
        ASSERT_EQ(ReadAll(onDisk), "new");

        std::error_code error;
        bool isBack = false;
        {
            const GameEngine::Memory::Testing::ScopedAllocationFault fault(
                0, 1u, GameEngine::Memory::Testing::FaultRepeat::Every);
            isBack = before.Restore(error);
        }
        EXPECT_TRUE(isBack) << error.message();
        EXPECT_EQ(ReadAll(onDisk), "old");
        EXPECT_EQ(std::filesystem::last_write_time(onDisk), written);
        EXPECT_EQ(EntryCount(onDisk.parent_path()), 1);
    }
}

// With no Restore the new file stays, and the second name of the old one goes with the restore point.
TEST(FileRestorePointTests, AChangeThatStaysLeavesNoSecondFile)
{
    const GameEngine::TestUtils::ScopedTempDir dir(MakeTempDir());
    const std::filesystem::path target = dir.Path() / "Crate.prefab";
    std::ofstream(target, std::ios::binary) << "old";
    {
        GameEngine::FileSystem::FileRestorePoint before;
        std::string reason;
        ASSERT_TRUE(before.Capture(target, reason)) << reason;
        EXPECT_EQ(ReadAll(before.GetKeptPath()), "old");
        EXPECT_EQ(before.GetKeptPath().extension(), ".tmp") << "the watcher and the asset database read the file";
        ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, "new", &reason)) << reason;
    }
    EXPECT_EQ(ReadAll(target), "new");
    EXPECT_EQ(EntryCount(dir.Path()), 1);
}

TEST(FileRestorePointTests, APathThatHadNoFileHasNoneAgain)
{
    const GameEngine::TestUtils::ScopedTempDir dir(MakeTempDir());
    const std::filesystem::path target = dir.Path() / "Crate.prefab";
    GameEngine::FileSystem::FileRestorePoint before;
    std::string reason;
    ASSERT_TRUE(before.Capture(target, reason)) << reason;
    EXPECT_FALSE(before.HadFile());
    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, "new", &reason)) << reason;
    std::error_code error;
    EXPECT_TRUE(before.Restore(error)) << error.message();
    EXPECT_EQ(EntryCount(dir.Path()), 0);
}

// A folder that is at the path now stops the rename. The old file stays under its second name after the restore point,
// also through the sweep of a later write, because it is the only copy.
TEST(FileRestorePointTests, AnOldFileThatCannotComeBackStaysUnderItsSecondName)
{
    const GameEngine::TestUtils::ScopedTempDir dir(MakeTempDir());
    const std::filesystem::path target = dir.Path() / "Crate.prefab";
    std::ofstream(target, std::ios::binary) << "old";
    std::filesystem::path kept;
    {
        GameEngine::FileSystem::FileRestorePoint before;
        std::string reason;
        ASSERT_TRUE(before.Capture(target, reason)) << reason;
        kept = before.GetKeptPath();
        std::filesystem::remove(target);
        std::filesystem::create_directory(target);
        std::ofstream(target / "sentinel.bin", std::ios::binary) << "keep-me";
        std::error_code error;
        EXPECT_FALSE(before.Restore(error));
        EXPECT_TRUE(error);
    }
    EXPECT_EQ(ReadAll(kept), "old");
    const std::string keptName = kept.filename().string();
    EXPECT_NE(GameEngine::FileSystem::TemporarySiblingTarget(keptName), target.filename().string())
        << "RemoveOrphanedTemporarySiblingsOf of the file removes it";
}

// Another file has the second name already. Nothing is kept, and that file stays.
TEST(FileRestorePointTests, AFileThatHasTheSecondNameAlreadyStays)
{
    const GameEngine::TestUtils::ScopedTempDir dir(MakeTempDir());
    const std::filesystem::path target = dir.Path() / "Crate.prefab";
    std::ofstream(target, std::ios::binary) << "old";
    // The name ends in "-<counter>.tmp", and the counter goes up by one with each name.
    const std::string last =
        GameEngine::FileSystem::MakeTemporarySiblingPath(dir.Path() / "Crate.prefab.old").string();
    const std::size_t counter = last.rfind('-') + 1;
    const std::filesystem::path taken =
        last.substr(0, counter) + std::to_string(std::stoull(last.substr(counter)) + 1) + ".tmp";
    std::ofstream(taken, std::ios::binary) << "of another process";
    {
        GameEngine::FileSystem::FileRestorePoint before;
        std::string reason;
        EXPECT_FALSE(before.Capture(target, reason));
        EXPECT_EQ(before.GetKeptPath(), taken);
        EXPECT_FALSE(reason.empty());
    }
    EXPECT_EQ(ReadAll(taken), "of another process");
    EXPECT_EQ(ReadAll(target), "old");
}

// A symbolic link stays, and the file behind it is the one that comes back.
TEST(FileRestorePointTests, ARestoreThroughASymbolicLinkGivesTheLinkedFileBack)
{
    const GameEngine::TestUtils::ScopedTempDir dir(MakeTempDir());
    std::filesystem::create_directories(dir.Path() / "shared");
    const std::filesystem::path linked = dir.Path() / "shared" / "Crate.prefab";
    const std::filesystem::path link = dir.Path() / "Crate.prefab";
    std::ofstream(linked, std::ios::binary) << "old";
    std::error_code error;
    std::filesystem::create_symlink(linked, link, error);
    if (error)
        GTEST_SKIP() << "This process cannot make a symbolic link to a file: " << error.message();

    GameEngine::FileSystem::FileRestorePoint before;
    std::string reason;
    ASSERT_TRUE(before.Capture(link, reason)) << reason;
    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(link, "new", &reason)) << reason;
    EXPECT_TRUE(before.Restore(error)) << error.message();
    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_EQ(ReadAll(linked), "old");
    EXPECT_EQ(EntryCount(dir.Path() / "shared"), 1);
}

// The temporary file of a save through a link is beside the linked file, so the rename stays on the volume of that
// file when the link is on another volume.
TEST(FileSystem, AReplaceThroughALinkMakesTheTemporaryFileBesideTheLinkedFile)
{
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "shared");
    std::filesystem::create_directories(root / "project");
    const auto linked = root / "shared" / "f.txt";
    const auto link = root / "project" / "f.txt";
    { std::ofstream(linked, std::ios::binary) << "old-bytes-that-are-longer"; }
    std::error_code linkError;
    std::filesystem::create_symlink(linked, link, linkError);
    if (linkError)
    {
        std::filesystem::remove_all(root);
        GTEST_SKIP() << "This process cannot make a symbolic link to a file: " << linkError.message();
    }

    std::ptrdiff_t sharedEntriesDuringWrite = 0;
    std::ptrdiff_t projectEntriesDuringWrite = 0;
    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(link, [&](std::ostream& out) {
        sharedEntriesDuringWrite = EntryCount(root / "shared");
        projectEntriesDuringWrite = EntryCount(root / "project");
        out << "new";
    }));
    EXPECT_EQ(sharedEntriesDuringWrite, 2) << "the temporary file is not beside the linked file";
    EXPECT_EQ(projectEntriesDuringWrite, 1) << "the temporary file is beside the link";
    EXPECT_TRUE(std::filesystem::is_symlink(link));
    EXPECT_EQ(ReadAll(linked), "new");
    std::filesystem::remove_all(root);
}

#if !defined(__EMSCRIPTEN__)
// Removing every write permission makes a file read-only on Windows too. The browser's storage has no permissions.
constexpr auto kAllWrite =
    std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;

TEST(FileSystem, PublishFileKeepsATargetTheUserCannotWrite)
{
    const auto root = MakeTempDir();
    const auto target = root / "authored.material";
    const auto temp = GameEngine::FileSystem::MakeTemporarySiblingPath(target);
    { std::ofstream(target, std::ios::binary) << "authored"; }
    { std::ofstream(temp, std::ios::binary) << "replacement"; }
    std::filesystem::permissions(target, kAllWrite, std::filesystem::perm_options::remove);
    Logger::Log::Initialize({Logger::LogLevel::Debug, false});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* const callbacks = sink.get();
    Logger::Log::AddSink(std::move(sink));
    std::atomic<int> fixWarnings{0};
    const auto callbackId = callbacks->RegisterCallback([&fixWarnings](const Logger::LogMessage& message) {
        if (message.Level == Logger::LogLevel::Warning && message.Message.find("Make it writable") != std::string::npos)
            ++fixWarnings;
    });

    EXPECT_FALSE(GameEngine::FileSystem::PublishFile(temp, target));
    Logger::Log::Flush();
    callbacks->UnregisterCallback(callbackId);
    EXPECT_EQ(ReadAll(target), "authored");
    EXPECT_FALSE(std::filesystem::exists(temp));
    EXPECT_EQ(fixWarnings.load(), 1) << "one warning states the fix, with no retry before it";

    std::filesystem::permissions(target, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    std::filesystem::remove_all(root);
}

TEST(FileSystem, PublishFileKeepsATargetTheUserCannotWriteInAFolderTheUserCannotWrite)
{
    const auto root = MakeTempDir();
    const auto folder = root / "checkout";
    const auto target = folder / "authored.material";
    const auto temp = GameEngine::FileSystem::MakeTemporarySiblingPath(target);
    std::filesystem::create_directories(folder);
    { std::ofstream(target, std::ios::binary) << "authored"; }
    { std::ofstream(temp, std::ios::binary) << "replacement"; }
    std::filesystem::permissions(target, kAllWrite, std::filesystem::perm_options::remove);
    std::filesystem::permissions(folder, kAllWrite, std::filesystem::perm_options::remove);

    // The temporary file can stay: POSIX cannot remove a file from a folder the user cannot write.
    EXPECT_FALSE(GameEngine::FileSystem::PublishFile(temp, target));
    EXPECT_EQ(ReadAll(target), "authored");

    std::filesystem::permissions(folder, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    std::filesystem::permissions(target, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    std::filesystem::remove_all(root);
}

TEST(FileSystem, PublishingAFileTheUserCannotWriteAsItselfKeepsIt)
{
    const auto root = MakeTempDir();
    const auto file = root / "authored.material";
    { std::ofstream(file, std::ios::binary) << "authored"; }
    std::filesystem::permissions(file, kAllWrite, std::filesystem::perm_options::remove);

    EXPECT_TRUE(GameEngine::FileSystem::PublishFile(file, file));
    EXPECT_EQ(ReadAll(file), "authored");

    std::filesystem::permissions(file, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    std::filesystem::remove_all(root);
}

TEST(FileSystem, ReplaceFileContentsKeepsATargetTheUserCannotWrite)
{
    const auto root = MakeTempDir();
    const auto target = root / "authored.material";
    { std::ofstream(target, std::ios::binary) << "authored"; }
    std::filesystem::permissions(target, kAllWrite, std::filesystem::perm_options::remove);

    std::string reason;
    EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, "replacement", &reason));
    EXPECT_EQ(reason, "the file is read-only; the file is as it was");
    EXPECT_EQ(ReadAll(target), "authored");
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(root), std::filesystem::directory_iterator()), 1)
        << "the temporary file was left beside the target";

    std::filesystem::permissions(target, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    std::filesystem::remove_all(root);
}

#ifndef _WIN32
TEST(FileSystem, PublishFileReplacesALinkToAFileTheUserCannotWrite)
{
    const auto root = MakeTempDir();
    const auto pointedTo = root / "authored.material";
    const auto link = root / "linked.material";
    const auto temp = GameEngine::FileSystem::MakeTemporarySiblingPath(link);
    { std::ofstream(pointedTo, std::ios::binary) << "authored"; }
    { std::ofstream(temp, std::ios::binary) << "replacement"; }
    std::filesystem::create_symlink(pointedTo, link);
    std::filesystem::permissions(pointedTo, kAllWrite, std::filesystem::perm_options::remove);

    // A rename replaces the link itself, so the file it points to stays as it was.
    EXPECT_TRUE(GameEngine::FileSystem::PublishFile(temp, link));
    EXPECT_FALSE(std::filesystem::is_symlink(link));
    EXPECT_EQ(ReadAll(link), "replacement");
    EXPECT_EQ(ReadAll(pointedTo), "authored");

    std::filesystem::permissions(pointedTo, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    std::filesystem::remove_all(root);
}
#endif
#endif

#ifndef _WIN32
// The write time of a file and of a link to it equals std::filesystem::last_write_time. A folder and a link to
// nothing give no time: the folder without an error, the missing target with ENOENT.
TEST(FileSystem, ReadRegularFileWriteTimeGivesTheLastWriteTimeOfAFileAndOfALinkToIt)
{
    const auto root = MakeTempDir();
    const auto file = root / "terrain.png";
    const auto link = root / "linked.png";
    const auto dangling = root / "dangling.png";
    { std::ofstream(file, std::ios::binary) << "png"; }
    std::filesystem::create_symlink(file, link);
    std::filesystem::create_symlink(root / "missing.png", dangling);
    const std::filesystem::file_time_type expected = std::filesystem::last_write_time(file);

    std::error_code error;
    EXPECT_EQ(GameEngine::FileSystem::ReadRegularFileWriteTime(file.c_str(), error), expected);
    EXPECT_FALSE(error);
    EXPECT_EQ(GameEngine::FileSystem::ReadRegularFileWriteTime(link.c_str(), error), expected);
    EXPECT_FALSE(error);
    EXPECT_FALSE(GameEngine::FileSystem::ReadRegularFileWriteTime(root.c_str(), error).has_value());
    EXPECT_FALSE(error);
    EXPECT_FALSE(GameEngine::FileSystem::ReadRegularFileWriteTime(dangling.c_str(), error).has_value());
    EXPECT_EQ(error, std::errc::no_such_file_or_directory);

    std::filesystem::remove_all(root);
}
#endif

TEST(FileSystem, RemovesOnlyTheTemporaryFilesOfWritersNoLongerRunning)
{
    const auto dir = MakeTempDir();
    const auto target = dir / "store-1.gepage";
    // A writer that is gone (no process has this id), this process's own in-flight write, another
    // target's temporary file, and a file that is not a temporary sibling at all.
    const auto orphan = dir / "store-1.gepage.ge-2147483600-77-0.tmp";
    const auto ownWrite = GameEngine::FileSystem::MakeTemporarySiblingPath(target);
    const auto otherTarget = dir / "scene.getbake.ge-2147483600-77-0.tmp";
    const auto unrelated = dir / "store-1.gepage";
    for (const auto& path : {orphan, ownWrite, otherTarget, unrelated})
        std::ofstream(path, std::ios::binary) << "x";

    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporaryFiles(dir, ".gepage"), 1u);
    EXPECT_FALSE(std::filesystem::exists(orphan));
    EXPECT_TRUE(std::filesystem::exists(ownWrite));
    EXPECT_TRUE(std::filesystem::exists(otherTarget));
    EXPECT_TRUE(std::filesystem::exists(unrelated));
    std::filesystem::remove_all(dir);
}

TEST(FileSystem, KeepsTheTemporaryFileOfAnotherRunningWriter)
{
    const auto dir = MakeTempDir();
#ifdef _WIN32
    const int liveWriter = 4; // the System process: always running, never this process
#else
    const int liveWriter = static_cast<int>(getppid()); // the process that started this test
#endif
    const auto file = dir / ("store-1.gepage.ge-" + std::to_string(liveWriter) + "-77-0.tmp");
    std::ofstream(file, std::ios::binary) << "x";
    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporaryFiles(dir, ".gepage"), 0u);
    EXPECT_TRUE(std::filesystem::exists(file)) << "a running writer's temporary file was removed";
    std::filesystem::remove_all(dir);
}

// The older files of an entry go; the kept files, other entries' files, files with another end, and every file once
// the entry is no longer current stay.
TEST(FileSystem, RemovesTheSupersededFilesOfOneEntryWhileItIsCurrent)
{
    const auto dir = MakeTempDir();
    const std::filesystem::path kept[] = {dir / "entry-2.bin", dir / "entry-2.companion.bin"};
    const auto older = dir / "entry-1.bin";
    const auto otherEntry = dir / "other-1.bin";
    const auto otherEnd = dir / "entry-1.bin.ge-7-7-0.tmp";
    for (const auto& path : {kept[0], kept[1], older, otherEntry, otherEnd})
        std::ofstream(path, std::ios::binary) << "x";

    GameEngine::FileSystem::RemoveSupersededSiblings(kept, "entry-", ".bin", [] { return false; });
    EXPECT_TRUE(std::filesystem::exists(older)) << "an entry that is no longer current removed a file";

    GameEngine::FileSystem::RemoveSupersededSiblings(kept, "entry-", ".bin", {});
    EXPECT_FALSE(std::filesystem::exists(older));
    for (const auto& path : {kept[0], kept[1], otherEntry, otherEnd})
        EXPECT_TRUE(std::filesystem::exists(path)) << GameEngine::PathToUtf8(path.filename());
    std::filesystem::remove_all(dir);
}

// The removal reads every name in the folder, also a name that is not ASCII; such a name does not stop it.
TEST(FileSystem, RemovesTheSupersededFilesBesideANameThatIsNotAscii)
{
    const auto dir = MakeTempDir();
    const std::filesystem::path kept[] = {dir / "entry-2.bin"};
    const auto older = dir / "entry-1.bin";
    const auto notAscii = dir / std::filesystem::path(u8"中.bin");
    for (const auto& path : {kept[0], older, notAscii})
        std::ofstream(path, std::ios::binary) << "x";

    EXPECT_NO_THROW(GameEngine::FileSystem::RemoveSupersededSiblings(kept, "entry-", ".bin", {}));
    EXPECT_FALSE(std::filesystem::exists(older));
    EXPECT_TRUE(std::filesystem::exists(notAscii));
    std::filesystem::remove_all(dir);
}

// The removal works in a folder whose path is longer than the 260 characters of a plain Windows path.
TEST(FileSystem, RemovesTheSupersededFilesInAFolderLongerThan260Characters)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    const auto root = MakeTempDir();
    const auto deep = FolderOfLength(root / "deep", 300);
    ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath(deep)));
    const std::filesystem::path kept[] = {deep / "entry-2.bin"};
    const auto older = deep / "entry-1.bin";
    for (const auto& path : {kept[0], older})
        std::ofstream(ExtendedLengthPath(path), std::ios::binary) << "x";

    GameEngine::FileSystem::RemoveSupersededSiblings(kept, "entry-", ".bin", {});
    EXPECT_FALSE(std::filesystem::exists(ExtendedLengthPath(older))) << "the older file stayed";
    EXPECT_TRUE(std::filesystem::exists(ExtendedLengthPath(kept[0])));
    std::error_code ec;
    std::filesystem::remove_all(ExtendedLengthPath(root), ec);
}

// The folder goes away while a sweep lists it, so the listing fails in the middle. The sweep ends without an exception.
TEST(FileSystem, ASweepWhoseListingFailsInTheMiddleThrowsNothing)
{
    const GameEngine::TestUtils::ScopedTempDir dir(MakeTempDir());
    // More names than one read of the listing takes.
    const auto makeFolder = [&dir](const char* name)
    {
        const std::filesystem::path folder = dir.Path() / name;
        std::filesystem::create_directory(folder);
        for (int file = 0; file < 600; ++file)
            std::ofstream(folder / ("entry-" + std::to_string(file) + std::string(100, 'n') + ".bin")) << "x";
        return folder;
    };
    std::error_code ignored;
    std::error_code listError;
    {
        const std::filesystem::path listed = makeFolder("listed");
        std::filesystem::directory_iterator it(listed, listError);
        ASSERT_FALSE(listError) << listError.message();
        std::filesystem::remove_all(listed, ignored);
        while (!listError && it != std::filesystem::directory_iterator())
            it.increment(listError);
    }
    if (!listError)
        GTEST_SKIP() << "This system ends the listing of a folder that is gone without an error.";

    const std::filesystem::path swept = makeFolder("swept");
    const std::filesystem::path kept[] = {swept / "kept.bin"};
    const auto removeFolder = [&swept, &ignored]
    {
        std::filesystem::remove_all(swept, ignored);
        return true;
    };
    EXPECT_NO_THROW(GameEngine::FileSystem::RemoveSupersededSiblings(kept, "entry-", ".bin", removeFolder));
    EXPECT_FALSE(std::filesystem::exists(swept));
}

#ifdef _WIN32
// A superseded file that another handle holds without delete sharing stays, and one warning names its folder. The
// next sweep removes it when the handle is closed.
TEST(FileSystem, ASupersededFileThatStaysIsLoggedAndTheNextSweepRemovesIt)
{
    const auto dir = MakeTempDir();
    const std::filesystem::path kept[] = {dir / "entry-2.bin"};
    const auto older = dir / "entry-1.bin";
    for (const auto& path : {kept[0], older})
        std::ofstream(path, std::ios::binary) << "x";
    Logger::Log::Initialize({Logger::LogLevel::Debug, false});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* const callbacks = sink.get();
    Logger::Log::AddSink(std::move(sink));
    const std::string folderText = GameEngine::PathToUtf8(dir);
    std::atomic<int> warnings{0};
    const auto callbackId = callbacks->RegisterCallback([&warnings, &folderText](const Logger::LogMessage& message) {
        if (message.Level == Logger::LogLevel::Warning && message.Message.find(folderText) != std::string::npos)
            ++warnings;
    });
    {
        // The C runtime opens a stream without delete sharing.
        std::ifstream holder(older, std::ios::binary);
        EXPECT_TRUE(holder.is_open());
        GameEngine::FileSystem::RemoveSupersededSiblings(kept, "entry-", ".bin", {});
        EXPECT_TRUE(std::filesystem::exists(older));
    }
    Logger::Log::Flush();
    callbacks->UnregisterCallback(callbackId);
    EXPECT_EQ(warnings.load(), 1) << "a superseded file that stays is not logged";

    GameEngine::FileSystem::RemoveSupersededSiblings(kept, "entry-", ".bin", {});
    EXPECT_FALSE(std::filesystem::exists(older));
    std::filesystem::remove_all(dir);
}
#endif

// The sweep for one file removes a stale temporary sibling whose target is that file's whole name.
TEST(FileSystem, TheSweepOfOneFileRemovesItsStaleTemporarySibling)
{
    const auto dir = MakeTempDir();
    const auto stale = dir / "CMakeLists.txt.ge-2147483600-77-0.tmp";
    std::ofstream(stale, std::ios::binary) << "x";
    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporarySiblingsOf(dir / "CMakeLists.txt"), 1u);
    EXPECT_FALSE(std::filesystem::exists(stale)) << "the stale sibling of the file stayed";
    std::filesystem::remove_all(dir);
}

// The sweep follows a good write, so a lack of memory does not make that write a failed one.
TEST(FileSystem, TheSweepOfOneFileWithoutMemoryThrowsNothing)
{
#if defined(__GLIBCXX__)
    GTEST_SKIP() << "libstdc++ ends the program when a step of std::filesystem::directory_iterator gets no memory, so "
                    "the engine cannot catch it. A user sees this only with no memory left: the program closes right "
                    "after it saved a file.";
#endif
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    const auto dir = MakeTempDir();
    const auto stale = dir / "CMakeLists.txt.ge-2147483600-77-0.tmp";
    const auto target = dir / "CMakeLists.txt";
    std::ofstream(stale, std::ios::binary) << "x";
    constexpr std::uint32_t kMostAllocations = 100;
    std::uint32_t match = 1;
    for (bool denied = true; denied && match <= kMostAllocations; ++match)
    {
        const GameEngine::Memory::Testing::ScopedAllocationFault fault(0, match,
                                                                       GameEngine::Memory::Testing::FaultRepeat::Once);
        EXPECT_NO_THROW((void)GameEngine::FileSystem::RemoveOrphanedTemporarySiblingsOf(target)) << "allocation " << match;
        denied = fault.Fired();
    }
    EXPECT_GT(match, 2u) << "the sweep asked for no memory";
    EXPECT_FALSE(std::filesystem::exists(stale));
    std::filesystem::remove_all(dir);
}

// A copy that a person named with a date has three numbers and the ending too, but not the mark of the engine. No
// process 2026 runs on Windows, where each process id is a multiple of 4.
TEST(FileSystem, ASweepKeepsACopyThatAPersonNamedWithADate)
{
    const auto dir = MakeTempDir();
    const auto target = dir / "Camp.scene";
    const auto copy = dir / "Camp.scene.2026-12-26.tmp";
    std::ofstream(copy, std::ios::binary) << "x";
    EXPECT_FALSE(GameEngine::FileSystem::IsTemporarySiblingName("Camp.scene.2026-12-26.tmp"));
    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporarySiblingsOf(target), 0u);
    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporaryFiles(dir, {}), 0u);
    EXPECT_TRUE(std::filesystem::exists(copy));
    std::filesystem::remove_all(dir);
}

// A name with the mark is the engine's only in its whole form. A person who renames a left file and adds a word keeps
// it; one who keeps the whole form gives it to the next sweep of that target.
TEST(FileSystem, ASweepTakesAMarkedNameOnlyInItsWholeForm)
{
    const auto dir = MakeTempDir();
    const auto target = dir / "Camp.scene";
    const auto whole = dir / "Camp.scene.ge-2147483600-77-0.tmp";
    std::ofstream(whole, std::ios::binary) << "x";
    const char* const kept[] = {
        "Camp.scene.ge-old.tmp",
        "Camp.scene.ge-2147483600.tmp",
        "Camp.scene.ge-2147483600-77-0-1.tmp",
        "Camp.scene.ge-2147483600-77-0 keep.tmp",
        "Camp.scene.ge-2147483600-77-0.tmp.bak",
        "Camp.scene.ge-2147483600-77-0.bak",
        "Camp 2.scene.ge-2147483600-77-0.tmp",
    };
    for (const char* const name : kept)
        std::ofstream(dir / name, std::ios::binary) << "x";
    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporarySiblingsOf(target), 1u);
    EXPECT_FALSE(std::filesystem::exists(whole));
    for (const char* const name : kept)
        EXPECT_TRUE(std::filesystem::exists(dir / name)) << name;
    std::filesystem::remove_all(dir);
}

// A temporary sibling of a longer name that only ends in the file's name is another file's: it stays.
TEST(FileSystem, TheSweepOfOneFileKeepsTheSiblingOfALongerName)
{
    const auto dir = MakeTempDir();
    const auto longer = dir / "MyCMakeLists.txt.ge-2147483600-77-0.tmp";
    std::ofstream(longer, std::ios::binary) << "x";
    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporarySiblingsOf(dir / "CMakeLists.txt"), 0u);
    EXPECT_TRUE(std::filesystem::exists(longer)) << "the sweep removed the sibling of another file";
    std::filesystem::remove_all(dir);
}

// The sweep of one file keeps the temporary sibling of a writer that still runs.
TEST(FileSystem, TheSweepOfOneFileKeepsTheSiblingOfARunningWriter)
{
    const auto dir = MakeTempDir();
#ifdef _WIN32
    const int liveWriter = 4; // the System process: always running, never this process
#else
    const int liveWriter = static_cast<int>(getppid()); // the process that started this test
#endif
    const auto file = dir / ("CMakeLists.txt.ge-" + std::to_string(liveWriter) + "-77-0.tmp");
    std::ofstream(file, std::ios::binary) << "x";
    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporarySiblingsOf(dir / "CMakeLists.txt"), 0u);
    EXPECT_TRUE(std::filesystem::exists(file)) << "a running writer's temporary file was removed";
    std::filesystem::remove_all(dir);
}

TEST(FileSystem, RecognizesTheNameOfATemporarySibling)
{
    const auto temp = GameEngine::FileSystem::MakeTemporarySiblingPath("slot/save.bin");
    EXPECT_TRUE(GameEngine::FileSystem::IsTemporarySiblingName(GameEngine::PathToUtf8(temp.filename())));
    EXPECT_FALSE(GameEngine::FileSystem::IsTemporarySiblingName("save.bin"));
    EXPECT_FALSE(GameEngine::FileSystem::IsTemporarySiblingName("notes.tmp"));
}

TEST(FileSystem, NamesTheTargetOfATemporarySibling)
{
    const auto temp = GameEngine::FileSystem::MakeTemporarySiblingPath("slot/save.bin");
    EXPECT_EQ(GameEngine::FileSystem::TemporarySiblingTarget(GameEngine::PathToUtf8(temp.filename())), "save.bin");
    EXPECT_EQ(GameEngine::FileSystem::TemporarySiblingTarget("save.bin"), "");
    EXPECT_EQ(GameEngine::FileSystem::TemporarySiblingTarget("notes.tmp"), "");
}

TEST(FileSystem, AStreamThatCannotOpenGivesTheSystemsReason)
{
    const auto dir = MakeTempDir();
    errno = 0;
    std::ofstream out(dir / "missing" / "file.txt");
    ASSERT_FALSE(out.is_open());

    EXPECT_EQ(GameEngine::FileSystem::StreamFailureReason("fallback"), std::generic_category().message(ENOENT));
    std::filesystem::remove_all(dir);
}

TEST(FileSystem, PathAsOnDiskKeepsAMissingTail)
{
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "Real");

    EXPECT_EQ(GameEngine::FileSystem::PathAsOnDisk(root / "Real" / "missing.txt"),
              std::filesystem::canonical(root) / "Real" / "missing.txt");
    std::filesystem::remove_all(root);
}

TEST(FileSystem, PathAsOnDiskGivesTheSpellingOnDisk)
{
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "Folder");
    {
        std::ofstream out(root / "Folder" / "File.txt");
    }

    const auto asked = std::filesystem::canonical(root) / "FOLDER" / "file.txt";
    const auto onDisk = std::filesystem::canonical(root) / "Folder" / "File.txt";
    const auto expected = GameEngine::FileSystem::IsCaseSensitive() ? asked : onDisk;
    EXPECT_EQ(GameEngine::FileSystem::PathAsOnDisk(asked), expected);
    std::filesystem::remove_all(root);
}

TEST(FileSystem, EntryNameOnDiskGivesALinkItsOwnName)
{
    using GameEngine::FileSystem::EntryNameOnDisk;
    const auto root = std::filesystem::canonical(MakeTempDir());
    std::filesystem::create_directories(root / "target");
    std::ofstream(root / "target" / "File.txt") << "x";
    ASSERT_TRUE(MakeFolderLink(root / "Link", root / "target"));

    EXPECT_EQ(EntryNameOnDisk(root / "Link"), "Link");
    EXPECT_EQ(EntryNameOnDisk(root / "Link" / "File.txt"), "File.txt");
    EXPECT_EQ(EntryNameOnDisk(root / "Missing.txt"), "Missing.txt");
    EXPECT_EQ(EntryNameOnDisk(root / "F*"), "F*") << "a name is no pattern";
    if (!GameEngine::FileSystem::IsCaseSensitive())
    {
        EXPECT_EQ(EntryNameOnDisk(root / "LINK"), "Link");
        EXPECT_EQ(EntryNameOnDisk(root / "link" / "FILE.txt"), "File.txt");
    }
    // The link goes first, so the removal of the tree never goes through it.
    std::filesystem::remove_all(root / "target");
    EXPECT_EQ(EntryNameOnDisk(root / "Link"), "Link") << "its target is gone";
    EXPECT_TRUE(std::filesystem::remove(root / "Link"));
    std::filesystem::remove_all(root);
}

// A folder link at a path longer than 260 characters: a read opens the path in the extended-length form, which
// follows the link. PathAsOnDisk names the file behind the link, and a file at such a path keeps the plain form.
TEST(FileSystem, PathAsOnDiskFollowsAFolderLinkWhosePathIsLongerThan260Characters)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    using GameEngine::FileSystem::PathAsOnDisk;
    const auto root = std::filesystem::canonical(MakeTempDir());
    const auto target = root / "Target";
    std::filesystem::create_directories(target);
    std::ofstream(target / "File.txt") << "x";
    const auto deep = FolderOfLength(root / "deep", 300);
    ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath(deep)));
    std::ofstream(ExtendedLengthPath(deep / "Deep.txt")) << "x";
    const auto link = deep / "Link";
    std::error_code linkError;
    std::filesystem::create_directory_symlink(target, ExtendedLengthPath(link), linkError);
    if (!linkError)
    {
        EXPECT_EQ(PathAsOnDisk(link / "File.txt"), target / "File.txt");
        EXPECT_EQ(PathAsOnDisk(deep / "Deep.txt"), deep / "Deep.txt");
        // The link goes first, so the removal of the tree never goes through it.
        EXPECT_TRUE(std::filesystem::remove(ExtendedLengthPath(link)));
    }
    std::error_code ec;
    std::filesystem::remove_all(ExtendedLengthPath(root), ec);
    if (linkError)
        GTEST_SKIP() << "This process cannot make a folder link: " << linkError.message();
}

TEST(FileSystem, AStreamFailureWithNoErrnoGivesTheFallback)
{
    errno = 0;
    EXPECT_EQ(GameEngine::FileSystem::StreamFailureReason("fallback"), "fallback");
}

TEST(FileSystem, APathBecomesAnAbsoluteExtendedLengthPath)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    const std::string folders = LongRelativeFolder(300);
#ifdef _WIN32
    EXPECT_EQ(ExtendedLengthPath("C:/Folder/file.txt").native(), LR"(\\?\C:\Folder\file.txt)");
    EXPECT_EQ(ExtendedLengthPath("NUL").native(), LR"(\\.\NUL)") << "a device name stays a device";
    EXPECT_TRUE(ExtendedLengthPath({}).empty());

    const std::filesystem::path local = "C:/Root/Skipped/../" + folders + "/./file.txt";
    EXPECT_EQ(ExtendedLengthPath(local).native(),
              (std::filesystem::path(LR"(\\?\C:\Root\)") / folders / "file.txt").make_preferred().native());

    const std::filesystem::path network = R"(\\server\share\)" + folders;
    EXPECT_EQ(ExtendedLengthPath(network).native(),
              (std::filesystem::path(LR"(\\?\UNC\server\share\)") / folders).make_preferred().native());

    const std::filesystem::path extended = std::filesystem::path(LR"(\\?\C:\)") / folders;
    EXPECT_EQ(ExtendedLengthPath(extended).native(), extended.native()) << "an extended-length path stays as given";

    std::filesystem::path underCurrent = LR"(\\?\)";
    underCurrent += (std::filesystem::current_path() / folders).make_preferred();
    EXPECT_EQ(ExtendedLengthPath(folders).native(), underCurrent.native()) << "a relative path";
#else
    EXPECT_EQ(ExtendedLengthPath(folders).native(), folders) << "only Windows has an extended-length form";
#endif
}

TEST(FileSystem, ACallOnOneFileTakesAShortAbsolutePathAsGivenAndAnyOtherInTheExtendedLengthForm)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    using GameEngine::FileSystem::SystemPathOf;
    std::filesystem::path extended;
    const std::filesystem::path shortPath = std::filesystem::current_path() / "file.txt";
    EXPECT_EQ(&SystemPathOf(shortPath, extended), &shortPath) << "a short absolute path is copied";
    EXPECT_TRUE(extended.empty());
#ifdef _WIN32
    const std::filesystem::path longPath = std::filesystem::current_path() / LongRelativeFolder(300);
    EXPECT_EQ(SystemPathOf(longPath, extended).native(), ExtendedLengthPath(longPath).native());
    const std::filesystem::path relative = "file.txt";
    EXPECT_EQ(SystemPathOf(relative, extended).native(), ExtendedLengthPath(relative).native())
        << "the length of a relative path depends on the current folder";
#endif
}

TEST(FileSystem, APathLongerThanTheSystemOpensGetsTheLengthOfTheFormThatTheSystemGetsAndTheLimit)
{
    using GameEngine::FileSystem::LengthPastTheSystemLimit;
#ifdef _WIN32
    constexpr std::size_t kLongestOpenedPath = 32766;
    constexpr std::size_t kLongestPlainPath = kLongestOpenedPath - 4; // the `\\?\` prefix takes four characters
    const std::filesystem::path root = "C:/Root";
#else
    constexpr std::size_t kLongestOpenedPath = PATH_MAX - 1;
    constexpr std::size_t kLongestPlainPath = kLongestOpenedPath;
    const std::filesystem::path root = "/Root";
#endif
    EXPECT_EQ(LengthPastTheSystemLimit(FolderOfLength(root, kLongestPlainPath)), "");
    EXPECT_EQ(LengthPastTheSystemLimit(FolderOfLength(root, kLongestPlainPath + 1)),
              std::to_string(kLongestOpenedPath + 1) + " characters, more than the " +
                  std::to_string(kLongestOpenedPath) + " characters that the file system opens");
}

TEST(FileSystem, TheFileCallsWriteReadAndLockAFileWhosePathIsLongerThan260Characters)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    const auto root = MakeTempDir();
    const auto folder = root / LongRelativeFolder(300);
    const auto target = folder / "settings.json";
    ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath(folder)));

    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(target, "long"));
    GameEngine::ByteBuffer bytes;
    ASSERT_TRUE(GameEngine::ReadFileBytesShared(target, bytes));
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(bytes.Data()), bytes.Size()), "long");
    EXPECT_TRUE(GameEngine::ReadFileIdentity(target).Valid);
    const auto facts = GameEngine::FileSystem::ReadFileFacts(target);
    ASSERT_TRUE(facts.has_value());
    EXPECT_EQ(facts->Size, 4u);
    {
        GameEngine::FileSystem::ScopedFileLock lock(folder / "settings.lock",
                                                    GameEngine::FileSystem::ScopedFileLock::Mode::Exclusive, false);
        EXPECT_TRUE(lock.IsLocked()) << lock.FailureReason();
    }

    EXPECT_TRUE(std::filesystem::remove(ExtendedLengthPath(target)));
    std::filesystem::remove_all(ExtendedLengthPath(root));
    EXPECT_FALSE(std::filesystem::exists(root));
}

// A walk of the extended-length form of a folder reaches a file past 260 characters, and SpelledUnderRoot gives each
// entry in the spelling of the folder, as a walk of the folder gives it.
TEST(FileSystem, AnEntryOfAWalkOfTheExtendedFormIsSpelledUnderTheRootAsGiven)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    using GameEngine::FileSystem::SpelledUnderRoot;
    const GameEngine::TestUtils::ScopedDeepTempDir temp("ge_filesystem_walk");
    const std::filesystem::path& root = temp.Path();
    const std::filesystem::path relative = std::filesystem::path(LongRelativeFolder(300)) / "deep.txt";
    ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath((root / relative).parent_path())));
    ASSERT_TRUE(GameEngine::FileSystem::ReplaceFileContents(root / relative, "deep"));

    const std::filesystem::path extendedRoot = ExtendedLengthPath(root);
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(extendedRoot, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file())
            files.push_back(SpelledUnderRoot(root, extendedRoot, it->path()));
    EXPECT_FALSE(ec) << ec.message();
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files.front().native(), (root / std::filesystem::path(relative).make_preferred()).native());

    const std::filesystem::path outside = std::filesystem::path("C:/Other") / "file.txt";
    EXPECT_EQ(SpelledUnderRoot(root, extendedRoot, outside).native(), outside.native()) << "an entry of another walk";
}

#if !defined(__EMSCRIPTEN__)
// The folder name holds a Greek and a Hebrew letter. Only the UTF-8 code page holds both, so on any other code page
// path::string() throws for this path. A second lock of this process on the same file is refused as another's is.
TEST(FileSystem, AFileLockThatFailsNamesItsPathAsUtf8)
{
    using GameEngine::FileSystem::ScopedFileLock;
    const auto root = MakeTempDir();
    const auto folder = root / GameEngine::PathFromUtf8("\xCE\xA9\xD7\x90");
    ASSERT_TRUE(std::filesystem::create_directories(folder));
    const auto lockFile = folder / "settings.lock";
    {
        const ScopedFileLock held(lockFile, ScopedFileLock::Mode::Exclusive, false);
        ASSERT_TRUE(held.IsLocked()) << held.FailureReason();
        const ScopedFileLock refused(lockFile, ScopedFileLock::Mode::Exclusive, false);
        EXPECT_FALSE(refused.IsLocked());
        EXPECT_NE(refused.FailureReason().find("could not lock '" + GameEngine::PathToNativeUtf8(lockFile) + "'"),
                  std::string::npos)
            << refused.FailureReason();
    }
    const auto unopened = folder / "missing" / "settings.lock";
    const ScopedFileLock notOpened(unopened, ScopedFileLock::Mode::Exclusive, false);
    EXPECT_FALSE(notOpened.IsLocked());
    EXPECT_NE(notOpened.FailureReason().find("could not open '" + GameEngine::PathToNativeUtf8(unopened) + "'"),
              std::string::npos)
        << notOpened.FailureReason();

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, FileLockReportsContentionOnlyOnContendedNonBlockingAttempt)
{
    using GameEngine::FileSystem::ScopedFileLock;
    const auto root = MakeTempDir();
    const auto lockFile = root / "cook.lock";
    {
        const ScopedFileLock held(lockFile, ScopedFileLock::Mode::Exclusive, false);
        ASSERT_TRUE(held.IsLocked()) << held.FailureReason();
        EXPECT_FALSE(held.HeldByAnotherHolder());

        const ScopedFileLock contendedExclusive(lockFile, ScopedFileLock::Mode::Exclusive, false);
        EXPECT_FALSE(contendedExclusive.IsLocked());
        EXPECT_TRUE(contendedExclusive.HeldByAnotherHolder()) << contendedExclusive.FailureReason();

        const ScopedFileLock contendedShared(lockFile, ScopedFileLock::Mode::Shared, false);
        EXPECT_FALSE(contendedShared.IsLocked());
        EXPECT_TRUE(contendedShared.HeldByAnotherHolder()) << contendedShared.FailureReason();
    }
    {
        const ScopedFileLock sharedHeld(lockFile, ScopedFileLock::Mode::Shared, false);
        ASSERT_TRUE(sharedHeld.IsLocked()) << sharedHeld.FailureReason();
        EXPECT_FALSE(sharedHeld.HeldByAnotherHolder());

        const ScopedFileLock secondShared(lockFile, ScopedFileLock::Mode::Shared, false);
        EXPECT_TRUE(secondShared.IsLocked()) << secondShared.FailureReason();
        EXPECT_FALSE(secondShared.HeldByAnotherHolder());

        const ScopedFileLock contendedByShared(lockFile, ScopedFileLock::Mode::Exclusive, false);
        EXPECT_FALSE(contendedByShared.IsLocked());
        EXPECT_TRUE(contendedByShared.HeldByAnotherHolder()) << contendedByShared.FailureReason();
    }
    {
        const ScopedFileLock acquired(lockFile, ScopedFileLock::Mode::Exclusive, false);
        EXPECT_TRUE(acquired.IsLocked()) << acquired.FailureReason();
        EXPECT_FALSE(acquired.HeldByAnotherHolder());
    }
    {
        const ScopedFileLock blockingAcquired(lockFile, ScopedFileLock::Mode::Exclusive, true);
        EXPECT_TRUE(blockingAcquired.IsLocked()) << blockingAcquired.FailureReason();
        EXPECT_FALSE(blockingAcquired.HeldByAnotherHolder());
    }
    const ScopedFileLock missingParent(root / "missing" / "cook.lock", ScopedFileLock::Mode::Exclusive, false);
    EXPECT_FALSE(missingParent.IsLocked());
    EXPECT_FALSE(missingParent.HeldByAnotherHolder());

    const ScopedFileLock blockingMissingParent(root / "missing" / "cook.lock", ScopedFileLock::Mode::Exclusive, true);
    EXPECT_FALSE(blockingMissingParent.IsLocked());
    EXPECT_FALSE(blockingMissingParent.HeldByAnotherHolder());

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}
#endif

TEST(FileSystem, TreeRemovalRemovesATreeWhosePathsAreLongerThan260Characters)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    const auto root = MakeTempDir();
    const auto tree = root / "project";
    const auto deep = FolderOfLength(tree, 300);
    ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath(deep)));
    std::ofstream(ExtendedLengthPath(deep / "scene.scene")) << "x";

    ::JobSystem::WorkStealingThreadPool inlinePool(0);
    GameEngine::FileSystem::TreeRemoval removal(inlinePool);
    removal.Remove(tree);

    std::error_code ec;
    EXPECT_FALSE(std::filesystem::exists(tree, ec));
    std::filesystem::remove_all(ExtendedLengthPath(root), ec);
}

TEST(FileSystem, CopiesAFileAndATreeWhosePathsAreLongerThan260Characters)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    const auto root = MakeTempDir();
    const auto from = FolderOfLength(root / "src", 300);
    ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath(from)));
    std::ofstream(ExtendedLengthPath(from / "hello.bin"), std::ios::binary) << "payload";

    const auto file = FolderOfLength(root / "file", 300) / "hello.bin";
    ASSERT_TRUE(GameEngine::FileSystem::CopyFileContents(from / "hello.bin", file));
    EXPECT_EQ(ReadAll(ExtendedLengthPath(file)), "payload");
    const auto tree = root / "tree";
    ASSERT_TRUE(GameEngine::FileSystem::CopyTree(root / "src", tree));
    EXPECT_EQ(ReadAll(ExtendedLengthPath(tree / from.lexically_relative(root / "src") / "hello.bin")), "payload");

    std::error_code ec;
    std::filesystem::remove_all(ExtendedLengthPath(root), ec);
}

TEST(FileSystem, ARenameOnTheSameDriveMovesAFileAndAFolder)
{
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "from");
    std::ofstream(root / "a.txt", std::ios::binary) << "A";
    std::ofstream(root / "from" / "b.txt", std::ios::binary) << "B";
    EXPECT_EQ(GameEngine::FileSystem::RenameOnSameDrive(root / "a.txt", root / "moved.txt"), std::error_code());
    EXPECT_EQ(GameEngine::FileSystem::RenameOnSameDrive(root / "from", root / "to"), std::error_code());
    EXPECT_EQ(ReadAll(root / "moved.txt"), "A");
    EXPECT_EQ(ReadAll(root / "to" / "b.txt"), "B");
    EXPECT_FALSE(std::filesystem::exists(root / "a.txt"));
    EXPECT_FALSE(std::filesystem::exists(root / "from"));
    std::filesystem::remove_all(root);
}

// A look before the rename cannot promise this: another program can make the item between the two.
TEST(FileSystem, ARenameToAFreeNameReplacesNothing)
{
    using GameEngine::FileSystem::RenameOnSameDrive;
    using GameEngine::FileSystem::RenameToFreeName;
    const ScopedTempDir temp(MakeUniqueTempDirectory("ge_filesystem_free"));
    const std::filesystem::path& root = temp.Path();
    for (const char* folder : {"folder", "empty"})
        std::filesystem::create_directories(root / folder);
    { std::ofstream(root / "folder" / "b.txt", std::ios::binary) << "B"; }
    { std::ofstream(root / "a.txt", std::ios::binary) << "A"; }
    { std::ofstream(root / "taken.txt", std::ios::binary) << "T"; }

    for (const auto& rename : {&RenameToFreeName, &RenameOnSameDrive})
    {
        SCOPED_TRACE(rename == &RenameToFreeName ? "RenameToFreeName" : "RenameOnSameDrive");
        EXPECT_EQ(rename(root / "a.txt", root / "taken.txt"), std::errc::file_exists);
        EXPECT_EQ(rename(root / "a.txt", root / "empty"), std::errc::file_exists);
        EXPECT_EQ(rename(root / "folder", root / "empty"), std::errc::file_exists);
        EXPECT_EQ(rename(root / "folder", root / "taken.txt"), std::errc::file_exists);
        EXPECT_EQ(ReadAll(root / "a.txt"), "A");
        EXPECT_EQ(ReadAll(root / "taken.txt"), "T");
        EXPECT_EQ(ReadAll(root / "folder" / "b.txt"), "B");
        EXPECT_TRUE(std::filesystem::is_empty(root / "empty"));
    }

    EXPECT_EQ(RenameToFreeName(root / "a.txt", root / "free.txt"), std::error_code());
    EXPECT_EQ(RenameToFreeName(root / "folder", root / "moved"), std::error_code());
    EXPECT_EQ(ReadAll(root / "free.txt"), "A");
    EXPECT_EQ(ReadAll(root / "moved" / "b.txt"), "B");
    EXPECT_FALSE(std::filesystem::exists(root / "a.txt"));
    EXPECT_FALSE(std::filesystem::exists(root / "folder"));

    // Its own name in another letter case.
    EXPECT_EQ(RenameToFreeName(root / "free.txt", root / "Free.txt"), std::error_code());
    EXPECT_EQ(RenameToFreeName(root / "moved", root / "Moved"), std::error_code());
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(root))
        names.push_back(entry.path().filename().string());
    std::ranges::sort(names);
    EXPECT_EQ(names, (std::vector<std::string>{"Free.txt", "Moved", "empty", "taken.txt"}));
}

// Windows can copy a file to another drive for a rename. The caller then cannot tell a file that stays from one that
// moved, so another drive is an error here, and both sides are as before.
TEST(FileSystem, ARenameToAnotherDriveGivesItsOwnErrorAndCopiesNothing)
{
#ifndef _WIN32
    GTEST_SKIP() << "the share that Windows makes of a drive is the other drive";
#else
    const auto root = MakeTempDir();
    std::filesystem::create_directories(root / "folder");
    std::ofstream(root / "a.txt", std::ios::binary) << "A";
    const std::filesystem::path onNetwork = GameEngine::EditorTesting::NetworkPathOf(root);
    if (onNetwork.empty())
        GTEST_SKIP() << "the user cannot open the drive of the temp folder as a share of this computer";
    for (const char* name : {"a.txt", "folder"})
    {
        SCOPED_TRACE(name);
        EXPECT_EQ(GameEngine::FileSystem::RenameOnSameDrive(onNetwork / name, root / "moved"),
                  std::errc::cross_device_link);
        EXPECT_TRUE(std::filesystem::exists(root / name));
        EXPECT_FALSE(std::filesystem::exists(root / "moved"));
    }
    std::filesystem::remove_all(root);
#endif
}

TEST(FileSystem, RemovesTheOrphanedTemporaryFilesOfAFolderWhosePathIsLongerThan260Characters)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    const auto root = MakeTempDir();
    const auto dir = FolderOfLength(root, 300);
    ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath(dir)));
    const auto orphan = dir / "store-1.gepage.ge-2147483600-77-0.tmp";
    std::ofstream(ExtendedLengthPath(orphan), std::ios::binary) << "x";

    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporaryFiles(dir, ".gepage"), 1u);
    EXPECT_FALSE(std::filesystem::exists(ExtendedLengthPath(orphan)));
    std::error_code ec;
    std::filesystem::remove_all(ExtendedLengthPath(root), ec);
}

#ifdef _WIN32
// Half of a surrogate pair: a name that NTFS holds and that no code page converts.
const std::wstring kNameWithNoCodePageForm = std::wstring(L"name-") + wchar_t{0xD800};

TEST(FileSystem, TreeRemovalRemovesAndLogsATreeWhoseNameHasNoCodePageForm)
{
    const auto root = MakeTempDir();
    const auto tree = root / kNameWithNoCodePageForm;
    ASSERT_TRUE(std::filesystem::create_directories(tree / "Assets"));
    Logger::Log::Initialize({Logger::LogLevel::Debug, false});
    auto sink = std::make_unique<Logger::CallbackSink>();
    Logger::CallbackSink* const callbacks = sink.get();
    Logger::Log::AddSink(std::move(sink));
    const std::string treeText = GameEngine::PathToUtf8(tree);
    std::atomic<int> removedLines{0};
    const auto callbackId = callbacks->RegisterCallback([&removedLines, &treeText](const Logger::LogMessage& message) {
        if (message.Level == Logger::LogLevel::Info && message.Message.find(treeText) != std::string::npos)
            ++removedLines;
    });

    ::JobSystem::WorkStealingThreadPool inlinePool(0);
    GameEngine::FileSystem::TreeRemoval removal(inlinePool);
    removal.Remove(tree);
    Logger::Log::Flush();
    callbacks->UnregisterCallback(callbackId);

    std::error_code ec;
    EXPECT_FALSE(std::filesystem::exists(tree, ec));
    EXPECT_EQ(removedLines.load(), 1) << "the removal does not log the tree by its name";
    std::filesystem::remove_all(root, ec);
}

TEST(FileSystem, RemovesTheOrphanedTemporaryFilesOfAFolderThatHoldsANameWithNoCodePageForm)
{
    const auto dir = MakeTempDir();
    const auto orphan = dir / "store-1.gepage.ge-2147483600-77-0.tmp";
    std::ofstream(orphan, std::ios::binary) << "x";
    std::ofstream(dir / kNameWithNoCodePageForm, std::ios::binary) << "x";

    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporaryFiles(dir, ".gepage"), 1u);
    EXPECT_FALSE(std::filesystem::exists(orphan));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
#endif

namespace
{
// Code 1 has a message that ends in a period, as each message of Windows does; code 2 has one without it.
class StandInSystemCategory final : public std::error_category
{
public:
    const char* name() const noexcept override { return "stand-in system"; }
    std::string message(int code) const override
    {
        return code == 1 ? "The system cannot find the path specified." : "No such file or directory";
    }
};
} // namespace

// The text that follows the system's reason in a message starts after the reason without a second period.
TEST(FileSystem, ASystemReasonLeavesOutThePeriodThatEndsTheSystemsMessage)
{
    static const StandInSystemCategory category;
    EXPECT_EQ(GameEngine::FileSystem::SystemReason({1, category}), "The system cannot find the path specified");
    EXPECT_EQ(GameEngine::FileSystem::SystemReason({2, category}), "No such file or directory");
}

// A file written now has a system time of now, so a date that the editor shows for a file is the date of its write.
TEST(FileSystem, AFileWrittenNowHasASystemTimeOfNow)
{
    const GameEngine::TestUtils::ScopedTempDir dir(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_file_time"));
    const std::filesystem::path file = dir.Path() / "written.txt";
    std::ofstream(file) << "x";
    const auto before = std::chrono::system_clock::now();
    const auto written = GameEngine::FileSystem::ToSystemTime(std::filesystem::last_write_time(file));
    EXPECT_LT(std::chrono::abs(written - before), std::chrono::seconds(5));
}

// A file written at a local time reads as that local date and time, in the form that the editor shows for a file.
TEST(FileSystem, AFileTimeReadsAsItsLocalDateAndTime)
{
    std::tm local{};
    local.tm_year = 2026 - 1900;
    local.tm_mon = 11;
    local.tm_mday = 10;
    local.tm_hour = 14;
    local.tm_min = 9;
    local.tm_sec = 30;
    local.tm_isdst = -1;
    const auto systemTime = std::chrono::system_clock::from_time_t(std::mktime(&local));
    const auto fileTime = std::chrono::time_point_cast<std::filesystem::file_time_type::duration>(
        systemTime - std::chrono::system_clock::now() + std::filesystem::file_time_type::clock::now());
    EXPECT_EQ(GameEngine::FileSystem::LocalFileTimeText(fileTime), "10 Dec 2026 14:09");
    EXPECT_EQ(GameEngine::FileSystem::LocalTimeForFileName(systemTime), "2026-12-10-140930");
}

// A file time reads as ISO 8601 in UTC to the second, the form that a tool and the log read.
TEST(FileSystem, AFileTimeReadsAsItsUtcTimeInIso8601)
{
    const auto systemTime = std::chrono::sys_days{std::chrono::year{2026} / 12 / 10} + std::chrono::hours(13) +
                            std::chrono::minutes(9) + std::chrono::milliseconds(31400);
    const auto fileTime = std::chrono::time_point_cast<std::filesystem::file_time_type::duration>(
        systemTime - std::chrono::system_clock::now() + std::filesystem::file_time_type::clock::now());
    EXPECT_EQ(GameEngine::FileSystem::UtcFileTimeText(fileTime), "2026-12-10T13:09:31Z");
}
