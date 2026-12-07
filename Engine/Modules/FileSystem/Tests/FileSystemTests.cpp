#include <gtest/gtest.h>

#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/ScopedFileLock.h"
#include "FileSystem/SharedFileRead.h"
#include "FileSystem/TreeRemoval.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "ScopedFileRangeHold.h"
#include "TestTempDir.h"
#include "Types/ByteBuffer.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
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

using GameEngine::TestUtils::FolderOfLength;
using GameEngine::TestUtils::LongRelativeFolder;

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
    // `out << in.rdbuf()` sets failbit on an empty source; a seed project ships
    // empty .lock files, so a false here fails the whole PlantSeedProject copy.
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

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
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
    // The shape that deadlocks WASMFS: several threads publishing into one
    // directory while others resolve paths in the same tree. Native hosts must
    // stay correct under it, and the browser host must not stop making progress.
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

TEST(FileSystem, ReplaceFileContentsWhosePublishFailsKeepsTheTarget)
{
    // A folder at the target path cannot be replaced by a file.
    const auto root = MakeTempDir();
    const auto target = root / "kept";
    std::filesystem::create_directory(target);
    { std::ofstream(target / "sentinel.bin", std::ios::binary) << "keep-me"; }

    EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, "replacement"));
    EXPECT_EQ(ReadAll(target / "sentinel.bin"), "keep-me");
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(root), std::filesystem::directory_iterator()), 1)
        << "the temporary file was left beside the target";
    std::filesystem::remove_all(root);
}

#if defined(_WIN32)
// Another program holds the target, so it can be neither written past its end nor replaced: the
// target keeps every byte and no temporary file stays.
TEST(FileSystem, ReplaceFileContentsOfATargetAnotherProgramHoldsKeepsItsBytes)
{
    const auto root = MakeTempDir();
    const auto target = root / "authored.material";
    const std::string authored = "authored";
    { std::ofstream(target, std::ios::binary) << authored; }
    {
        const GameEngine::TestUtils::ScopedFileRangeHold hold(target, authored.size());
        ASSERT_TRUE(hold.IsHeld());

        EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, "a longer replacement"));
        EXPECT_EQ(ReadAll(target), authored);
    }
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(root), std::filesystem::directory_iterator()), 1)
        << "the temporary file was left beside the target";
    std::filesystem::remove_all(root);
}
#endif

#if !defined(__EMSCRIPTEN__)
// Removing every write permission makes a file read-only on Windows too. The browser build
// publishes by a copy (FileSystemCore_Web.cpp), which these tests do not cover.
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

    EXPECT_FALSE(GameEngine::FileSystem::ReplaceFileContents(target, "replacement"));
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
    const auto orphan = dir / "store-1.gepage.2147483600-77-0.tmp";
    const auto ownWrite = GameEngine::FileSystem::MakeTemporarySiblingPath(target);
    const auto otherTarget = dir / "scene.getbake.2147483600-77-0.tmp";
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
    const auto file = dir / ("store-1.gepage." + std::to_string(liveWriter) + "-77-0.tmp");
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
    const auto otherEnd = dir / "entry-1.bin.7-7-0.tmp";
    for (const auto& path : {kept[0], kept[1], older, otherEntry, otherEnd})
        std::ofstream(path, std::ios::binary) << "x";

    GameEngine::FileSystem::RemoveSupersededSiblings(kept, "entry-", ".bin", [] { return false; });
    EXPECT_TRUE(std::filesystem::exists(older)) << "an entry that is no longer current removed a file";

    GameEngine::FileSystem::RemoveSupersededSiblings(kept, "entry-", ".bin", {});
    EXPECT_FALSE(std::filesystem::exists(older));
    for (const auto& path : {kept[0], kept[1], otherEntry, otherEnd})
        EXPECT_TRUE(std::filesystem::exists(path)) << path.filename().string();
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

// The sweep for one file removes a stale temporary sibling whose target is that file's whole name.
TEST(FileSystem, TheSweepOfOneFileRemovesItsStaleTemporarySibling)
{
    const auto dir = MakeTempDir();
    const auto stale = dir / "CMakeLists.txt.2147483600-77-0.tmp";
    std::ofstream(stale, std::ios::binary) << "x";
    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporarySiblingsOf(dir / "CMakeLists.txt"), 1u);
    EXPECT_FALSE(std::filesystem::exists(stale)) << "the stale sibling of the file stayed";
    std::filesystem::remove_all(dir);
}

// A temporary sibling of a longer name that only ends in the file's name is another file's: it stays.
TEST(FileSystem, TheSweepOfOneFileKeepsTheSiblingOfALongerName)
{
    const auto dir = MakeTempDir();
    const auto longer = dir / "MyCMakeLists.txt.2147483600-77-0.tmp";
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
    const auto file = dir / ("CMakeLists.txt." + std::to_string(liveWriter) + "-77-0.tmp");
    std::ofstream(file, std::ios::binary) << "x";
    EXPECT_EQ(GameEngine::FileSystem::RemoveOrphanedTemporarySiblingsOf(dir / "CMakeLists.txt"), 0u);
    EXPECT_TRUE(std::filesystem::exists(file)) << "a running writer's temporary file was removed";
    std::filesystem::remove_all(dir);
}

TEST(FileSystem, RecognizesTheNameOfATemporarySibling)
{
    const auto temp = GameEngine::FileSystem::MakeTemporarySiblingPath("slot/save.bin");
    EXPECT_TRUE(GameEngine::FileSystem::IsTemporarySiblingName(temp.filename().string()));
    EXPECT_FALSE(GameEngine::FileSystem::IsTemporarySiblingName("save.bin"));
    EXPECT_FALSE(GameEngine::FileSystem::IsTemporarySiblingName("notes.tmp"));
}

TEST(FileSystem, NamesTheTargetOfATemporarySibling)
{
    const auto temp = GameEngine::FileSystem::MakeTemporarySiblingPath("slot/save.bin");
    EXPECT_EQ(GameEngine::FileSystem::TemporarySiblingTarget(temp.filename().string()), "save.bin");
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

TEST(FileSystem, RemovesTheOrphanedTemporaryFilesOfAFolderWhosePathIsLongerThan260Characters)
{
    using GameEngine::FileSystem::ExtendedLengthPath;
    const auto root = MakeTempDir();
    const auto dir = FolderOfLength(root, 300);
    ASSERT_TRUE(std::filesystem::create_directories(ExtendedLengthPath(dir)));
    const auto orphan = dir / "store-1.gepage.2147483600-77-0.tmp";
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
    const auto orphan = dir / "store-1.gepage.2147483600-77-0.tmp";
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
