#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "FileWatcher/FileWatcher.h"
#include "HangGuard.h"
#include "Memory/AllocationCountScope.h"
#include "ReportedFileChangesFixture.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#ifdef PLATFORM_MACOS
#include <CoreServices/CoreServices.h>
#endif

namespace GameEngine
{

class FileWatcherExclusionTest : public ::testing::Test
{
  protected:
    FileWatcher watcher;

    // ShouldExcludeDirectory absolutizes its argument before expressing it
    // relative to the watch base, so the base must be absolute ON THE HOST
    // PLATFORM. "C:/project" is absolute only on Windows; on POSIX it is a
    // relative path named "C:", lexically_relative() against it yields an
    // empty path, and the function's "cannot express relative to the root"
    // guard then answers "not excluded" for every input — which makes the
    // whole fixture silently inert rather than merely failing.
    static std::filesystem::path WatchRoot()
    {
#ifdef _WIN32
        return "C:/project";
#else
        return "/project";
#endif
    }

    void SetUp() override
    {
        // StartWatching() would normally populate these; set them directly so
        // the test needs no on-disk watch directory.
        watcher.m_WatchDirectory = WatchRoot();
        watcher.m_NormalizedWatchBase = WatchRoot().lexically_normal();
    }

    // Cases are written relative to the watch root so they read identically on
    // every platform and cannot re-introduce a host-specific absolute path.
    bool IsExcluded(const std::string& relativePath)
    {
        return watcher.ShouldExcludeDirectory(WatchRoot() / relativePath);
    }

    // Same call, but on a path passed through verbatim instead of joined onto the watch
    // root. Every private access must sit in this class: FileWatcher befriends the fixture,
    // and friendship is not inherited, so a TEST_F body — a derived class — cannot reach
    // ShouldExcludeDirectory itself.
    bool IsExcludedVerbatim(const std::string& absolutePath)
    {
        return watcher.ShouldExcludeDirectory(absolutePath);
    }

    // The file-name filter that every backend applies before an event is reported.
    bool IsWatchedName(const std::string& fileName)
    {
        return watcher.IsWatchedFileName(fileName);
    }
};

// --- Files inside excluded directories (trailing-slash patterns) ---

TEST_F(FileWatcherExclusionTest, ExcludesFileInsideGitDir)
{
    EXPECT_TRUE(IsExcluded(".git/index"));
    EXPECT_TRUE(IsExcluded(".git/refs/heads/main"));
}

TEST_F(FileWatcherExclusionTest, ExcludesGitDirItself)
{
    // Windows can report a change on the directory entry with no trailing slash.
    EXPECT_TRUE(IsExcluded(".git"));
}

TEST_F(FileWatcherExclusionTest, ExcludesFileInsideVsDir)
{
    EXPECT_TRUE(IsExcluded(".vs/settings.json"));
}

TEST_F(FileWatcherExclusionTest, ExcludesVsDirItself)
{
    EXPECT_TRUE(IsExcluded(".vs"));
}

TEST_F(FileWatcherExclusionTest, ExcludesBuildDir)
{
    EXPECT_TRUE(IsExcluded("build/CMakeCache.txt"));
    EXPECT_TRUE(IsExcluded("build"));
}

TEST_F(FileWatcherExclusionTest, ExcludesBinAndObjDirs)
{
    EXPECT_TRUE(IsExcluded("bin/Debug/app.exe"));
    EXPECT_TRUE(IsExcluded("obj/Release/temp.o"));
    EXPECT_TRUE(IsExcluded("bin"));
    EXPECT_TRUE(IsExcluded("obj"));
}

TEST_F(FileWatcherExclusionTest, ExcludesCacheDir)
{
    EXPECT_TRUE(IsExcluded(".Cache/shaders/foo.spv"));
    EXPECT_TRUE(IsExcluded(".Cache"));
}

// --- Paths that should NOT be excluded ---

TEST_F(FileWatcherExclusionTest, DoesNotExcludeNormalSourceFile)
{
    EXPECT_FALSE(IsExcluded("src/main.cpp"));
}

TEST_F(FileWatcherExclusionTest, DoesNotExcludeGitignoreAtRoot)
{
    // .gitignore is NOT inside .git/ — must not be excluded.
    EXPECT_FALSE(IsExcluded(".gitignore"));
}

TEST_F(FileWatcherExclusionTest, DoesNotExcludeGitattributes)
{
    EXPECT_FALSE(IsExcluded(".gitattributes"));
}

TEST_F(FileWatcherExclusionTest, DoesNotExcludeSimilarlyNamedDir)
{
    // A directory named "git-hooks" should not match the ".git" exclusion.
    EXPECT_FALSE(IsExcluded("git-hooks/pre-commit"));
}

TEST_F(FileWatcherExclusionTest, DoesNotExcludeAssetsDir)
{
    EXPECT_FALSE(IsExcluded("Assets/texture.png"));
}

TEST_F(FileWatcherExclusionTest, ReportsTheAssetIgnoreFileButNoOtherHiddenFile)
{
    // The registry loads an asset root's ignore rules again when .assetignore changes.
    EXPECT_TRUE(IsWatchedName(".assetignore"));
    // A volume that ignores case opens this file as the root's ignore file.
    EXPECT_TRUE(IsWatchedName(".AssetIgnore"));
    EXPECT_FALSE(IsWatchedName(".DS_Store"));
    EXPECT_FALSE(IsWatchedName(".assetignore.swp"));
}

// --- Windows backslash paths ---

TEST_F(FileWatcherExclusionTest, ExcludesWithBackslashSeparators)
{
#ifdef _WIN32
    // ReadDirectoryChangesW reports native separators. Passed whole rather
    // than through IsExcluded(), which would join them onto the watch root.
    EXPECT_TRUE(IsExcludedVerbatim("C:\\project\\.git\\index"));
    EXPECT_TRUE(IsExcludedVerbatim("C:\\project\\.git"));
#else
    // A backslash is a legal filename character on POSIX, not a separator, so
    // "a\\b" is one component and this scenario cannot arise.
    GTEST_SKIP() << "Backslash separators are Windows-specific.";
#endif
}

// --- Demo/Resources exception ---

TEST_F(FileWatcherExclusionTest, AllowsDemoResourcesEvenInExcludedParent)
{
    // The special exception for Demo/Resources should take precedence.
    EXPECT_FALSE(IsExcluded("build/Demo/Resources/test.txt"));
}

// --- Nested excluded dirs ---

TEST_F(FileWatcherExclusionTest, ExcludesNestedGitDir)
{
    // A .git directory nested inside a submodule path.
    EXPECT_TRUE(IsExcluded("submodule/.git/HEAD"));
    EXPECT_TRUE(IsExcluded("submodule/.git"));
}

// --- Stop latency ---

// StopWatching ends the watch loop's wait at once and joins the loop well inside
// the poll interval on every backend, and never abandons a thread
// that still uses the watcher. Hot-reload rebinds stop and restart watchers on the main thread.
TEST(FileWatcherStop, StopReturnsWellInsideThePollInterval)
{
    namespace fs = std::filesystem;
    const fs::path dir = TestUtils::MakeUniqueTempDirectory("ge_fw_stop");

    constexpr uint32 kPollIntervalMs = 20000;
    // Half the poll interval: a stop that waits for the poll fails it, and
    // scheduling delay on a loaded machine stays far below it.
    constexpr auto kAllowed = std::chrono::milliseconds(kPollIntervalMs / 2);

    FileWatcher watcher;
    watcher.SetPollingInterval(kPollIntervalMs);
    ASSERT_TRUE(watcher.StartWatching(dir, /*recursive=*/true));

    // Let the initial scan finish so the stop lands in the loop's wait.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    const auto start = std::chrono::steady_clock::now();
    watcher.StopWatching();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    std::error_code ec;
    fs::remove_all(dir, ec);

    EXPECT_FALSE(watcher.IsWatching());
    EXPECT_LT(elapsed, kAllowed)
        << "StopWatching took "
        << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
        << " ms with a " << kPollIntervalMs << " ms poll interval";
}

// Records what a watch thread reports, so a test can wait for one event. Names are UTF-8.
class HeardEvents
{
  public:
    void OnChange(const FileChangeEvent& event)
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Heard.emplace_back(event.Type, PathToUtf8(event.Path.filename()));
        m_Changed.notify_all();
    }

    bool WaitFor(FileChangeType type, const std::string& name, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        return m_Changed.wait_for(lock, timeout, [&] {
            return std::find(m_Heard.begin(), m_Heard.end(), std::make_pair(type, name)) != m_Heard.end();
        });
    }

    bool WaitForAnyChangeOf(const std::string& name, std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        return m_Changed.wait_for(lock, timeout, [&] {
            return std::any_of(m_Heard.begin(), m_Heard.end(), [&](const auto& heard) { return heard.second == name; });
        });
    }

    // Rewrites `file` until the watcher reports it. A report shows that the first snapshot is done, so a later write
    // is a change to it. Only the hang guard ends the wait.
    bool WaitUntilArmed(const std::filesystem::path& file)
    {
        const auto deadline = std::chrono::steady_clock::now() + GameEngine::Tests::kHangGuard;
        const std::string name = PathToUtf8(file.filename());
        bool heard = false;
        while (!heard && std::chrono::steady_clock::now() < deadline)
        {
            std::ofstream(file, std::ios::app) << "ready";
            heard = WaitForAnyChangeOf(name, std::chrono::milliseconds(100));
        }
        return heard;
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    std::vector<std::pair<FileChangeType, std::string>> m_Heard;
};

// --- Idle wakes ---

#if GE_DEBUG_INSTRUMENTATION
// A watch thread sleeps until something is due: a change signal, a debounce or
// held-delete deadline, the next poll or stop. It does not wake to find nothing to do.
class FileWatcherIdleTest : public ::testing::Test
{
  protected:
    static uint32 WaitsStarted(const FileWatcher& watcher) { return watcher.m_WaitsStarted.load(); }
    static uint32 WakesWithNothingDue(const FileWatcher& watcher) { return watcher.m_WakesWithNothingDue.load(); }
    static std::chrono::milliseconds DeletedEventHold() { return FileWatcher::kDeletedEventHold; }
    static void DebounceEvent(FileWatcher& watcher, const std::filesystem::path& path,
                              std::chrono::steady_clock::time_point deadline)
    {
        watcher.m_PendingEvents[path] = deadline;
    }
    static void WaitForNextPoll(FileWatcher& watcher) { watcher.WaitForNextPoll(); }

    // The counts hold only once the watch thread is in its wait.
    static void WaitUntilTheThreadWaits(const FileWatcher& watcher)
    {
        const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (WaitsStarted(watcher) == 0 && std::chrono::steady_clock::now() < giveUp)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
};

TEST_F(FileWatcherIdleTest, AnIdleWatcherDoesNotWakeWithNothingDue)
{
    namespace fs = std::filesystem;
    using Milliseconds = std::chrono::milliseconds;
    const fs::path dir = TestUtils::MakeUniqueTempDirectory("ge_fw_idle");

    // An hour: no poll falls due during the test.
    constexpr uint32 kPollIntervalMs = 60 * 60 * 1000;
    // Long enough that a loop with a fixed wait slice shorter than this wakes with nothing due.
    constexpr Milliseconds kIdle{200};

    FileWatcher watcher;
    watcher.SetPollingInterval(kPollIntervalMs);
    ASSERT_TRUE(watcher.StartWatching(dir, /*recursive=*/true));
    WaitUntilTheThreadWaits(watcher);
    std::this_thread::sleep_for(kIdle);

    watcher.StopWatching();
    std::error_code ec;
    fs::remove_all(dir, ec);

    ASSERT_GT(WaitsStarted(watcher), 0u) << "the watch thread never reached its wait";
    EXPECT_EQ(WakesWithNothingDue(watcher), 0u)
        << "of " << WaitsStarted(watcher) << " waits in " << kIdle.count() << " ms of idle";
}

// The timed walk's wait (Linux, a macOS tree with no stream, a Windows root that is gone) fires a
// debounced event at its deadline and ends at the next poll. No wake between finds nothing due.
TEST_F(FileWatcherIdleTest, TheTimedWaitFiresADebouncedEventAtItsDeadlineAndEndsAtThePoll)
{
    using Milliseconds = std::chrono::milliseconds;
    // The poll is due 900 ms after the deadline: a fire that waits for the poll is late, and
    // scheduling delay on a loaded machine stays far inside the bound.
    constexpr uint32 kPollIntervalMs = 1000;
    constexpr Milliseconds kDebouncedFor{100};

    FileWatcher watcher;
    watcher.SetPollingInterval(kPollIntervalMs);
    std::chrono::steady_clock::time_point fired{};
    watcher.SetCallback([&fired](const FileChangeEvent&) { fired = std::chrono::steady_clock::now(); });
    const auto start = std::chrono::steady_clock::now();
    DebounceEvent(watcher, "debounced.txt", start + kDebouncedFor);
    WaitForNextPoll(watcher);
    const auto elapsed = std::chrono::duration_cast<Milliseconds>(std::chrono::steady_clock::now() - start);

    ASSERT_NE(fired, std::chrono::steady_clock::time_point{}) << "the debounced event did not fire";
    const auto firedAfter = std::chrono::duration_cast<Milliseconds>(fired - start);
    EXPECT_GE(firedAfter.count(), kDebouncedFor.count()) << "the event fired before its deadline";
    EXPECT_LT(firedAfter.count(), static_cast<long long>(kPollIntervalMs))
        << "the event fired at the poll, not at its deadline";
    EXPECT_GE(elapsed.count(), static_cast<long long>(kPollIntervalMs)) << "the wait ended before the poll";
    EXPECT_EQ(WakesWithNothingDue(watcher), 0u)
        << "of " << WaitsStarted(watcher) << " waits in " << elapsed.count() << " ms";
}

#if defined(PLATFORM_MACOS) || defined(PLATFORM_WINDOWS)
// A held delete wakes the watch thread at its deadline: the event fires on time, and no wake
// before it finds nothing due. Linux reads no notices, so there a poll finds the delete.
TEST_F(FileWatcherIdleTest, AHeldDeleteWakesTheWatcherOnlyWhenItIsDue)
{
    namespace fs = std::filesystem;
    using Milliseconds = std::chrono::milliseconds;
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_fw_held")};
    std::ofstream(root.Path() / "held.txt") << "held";

    // An hour: no poll or owed walk falls due during the test, so a wait that misses the deadline never fires
    // the delete.
    constexpr uint32 kPollIntervalMs = 60 * 60 * 1000;
    constexpr auto kTimeout = std::chrono::duration_cast<Milliseconds>(GameEngine::Tests::kHangGuard);

    HeardEvents heard;
    FileWatcher watcher;
    watcher.SetPollingInterval(kPollIntervalMs);
    watcher.SetCallback([&heard](const FileChangeEvent& event) { heard.OnChange(event); });
    ASSERT_TRUE(watcher.StartWatching(root.Path(), /*recursive=*/true));
    WaitUntilTheThreadWaits(watcher);

    const auto deleted = std::chrono::steady_clock::now();
    fs::remove(root.Path() / "held.txt");
    const bool fired = heard.WaitFor(FileChangeType::Deleted, "held.txt", kTimeout);
    const auto elapsed = std::chrono::duration_cast<Milliseconds>(std::chrono::steady_clock::now() - deleted);
    watcher.StopWatching();

    ASSERT_TRUE(fired) << "the held delete did not fire within " << kTimeout.count() << " ms";
    EXPECT_GE(elapsed.count(), DeletedEventHold().count()) << "the delete fired before its hold ended";
    EXPECT_EQ(WakesWithNothingDue(watcher), 0u)
        << "of " << WaitsStarted(watcher) << " waits; the delete fired after " << elapsed.count() << " ms";
}
#endif
#endif // GE_DEBUG_INSTRUMENTATION

// --- Names the code page cannot hold ---

// A directory name with a letter that no Windows single-byte code page holds, spelled by its code point.
constexpr std::u8string_view kNameTheCodePageCannotHold = u8"folder_\u0D05";

// On Windows, path::string() converts through the active code page and throws for such a name. The
// watch thread reads every name under its root, so the watcher must read names without that conversion.
TEST(FileWatcherNames, ANameTheCodePageCannotHoldKeepsTheWatcherRunning)
{
    namespace fs = std::filesystem;
    using Milliseconds = std::chrono::milliseconds;
    constexpr auto kTimeout = std::chrono::duration_cast<Milliseconds>(GameEngine::Tests::kHangGuard);

    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_fw_codepage")};
    const fs::path named = root.Path() / fs::path(kNameTheCodePageCannotHold);
    const std::string namedFile = PathToUtf8(fs::path(kNameTheCodePageCannotHold)) + ".txt";
    ASSERT_TRUE(fs::create_directory(named));
    std::ofstream(named / PathFromUtf8(namedFile)) << "before";

    HeardEvents heard;
    FileWatcher watcher;
    watcher.SetCallback([&heard](const FileChangeEvent& event) { heard.OnChange(event); });
    ASSERT_TRUE(watcher.StartWatching(root.Path(), /*recursive=*/true));
    ASSERT_TRUE(heard.WaitUntilArmed(root.Path() / "ready.txt")) << "the watcher reported no write";

    std::ofstream(root.Path() / "sibling.txt") << "sibling";
    const bool heardSibling = heard.WaitFor(FileChangeType::Created, "sibling.txt", kTimeout);
    // The timestamp moves a second on, so a scan sees the change whatever the timestamp resolution.
    const fs::path inside = named / PathFromUtf8(namedFile);
    const auto before = fs::last_write_time(inside);
    std::ofstream(inside, std::ios::trunc) << "after";
    fs::last_write_time(inside, before + std::chrono::seconds(1));
    const bool heardInside = heard.WaitForAnyChangeOf(namedFile, kTimeout);
    const bool running = watcher.IsThreadRunning();
    watcher.StopWatching();

    EXPECT_TRUE(running) << "the watch thread ended";
    EXPECT_TRUE(heardSibling) << "the watcher did not report a file beside the directory";
    EXPECT_TRUE(heardInside) << "the watcher did not report a change in the directory";
}

// --- Detection latency ---

#ifdef PLATFORM_MACOS
// On macOS an FSEvents notice drives the read, so a write is noticed in FSEvents
// time rather than in poll time. Worth pinning because the poll interval is what
// a shader hot-reload's edit-to-pixels latency was mostly made of.
TEST(FileWatcherLatency, AnAddAChangeAndADeleteAreEachDetectedWellInsideThePollInterval)
{
    namespace fs = std::filesystem;
    using Milliseconds = std::chrono::milliseconds;
    const fs::path dir = TestUtils::MakeUniqueTempDirectory("ge_fw_latency");
    const fs::path probe = dir / "probe.txt";

    // Above the hang guard: a change heard before the guard was reported by the change signal, not by a poll.
    // The latencies are recorded, not judged: a busy machine can delay any of them.
    constexpr auto kTimeout = std::chrono::duration_cast<Milliseconds>(GameEngine::Tests::kHangGuard);
    constexpr auto kPollIntervalMs = static_cast<uint32>(2 * kTimeout.count());

    HeardEvents heard;
    FileWatcher watcher;
    watcher.SetPollingInterval(kPollIntervalMs);
    watcher.SetCallback([&heard](const FileChangeEvent& event) { heard.OnChange(event); });
    ASSERT_TRUE(watcher.StartWatching(dir, /*recursive=*/true));

    ASSERT_TRUE(heard.WaitUntilArmed(dir / "ready.txt")) << "the watcher reported no write";

    auto start = std::chrono::steady_clock::now();
    std::ofstream(probe) << "hello";
    const bool added = heard.WaitFor(FileChangeType::Created, "probe.txt", kTimeout);
    const auto addLatency = std::chrono::duration_cast<Milliseconds>(std::chrono::steady_clock::now() - start);

    // The timestamp moves a second on, so the scan sees the change whatever the timestamp resolution.
    start = std::chrono::steady_clock::now();
    const auto before = fs::last_write_time(probe);
    std::ofstream(probe, std::ios::trunc) << "changed";
    fs::last_write_time(probe, before + std::chrono::seconds(1));
    const bool changed = heard.WaitFor(FileChangeType::Modified, "probe.txt", kTimeout);
    const auto changeLatency = std::chrono::duration_cast<Milliseconds>(std::chrono::steady_clock::now() - start);

    start = std::chrono::steady_clock::now();
    fs::remove(probe);
    const bool deleted = heard.WaitFor(FileChangeType::Deleted, "probe.txt", kTimeout);
    const auto deleteLatency = std::chrono::duration_cast<Milliseconds>(std::chrono::steady_clock::now() - start);

    watcher.StopWatching();
    std::error_code ec;
    fs::remove_all(dir, ec);
    RecordProperty("addMs", static_cast<int>(addLatency.count()));
    RecordProperty("changeMs", static_cast<int>(changeLatency.count()));
    RecordProperty("deleteMs", static_cast<int>(deleteLatency.count()));

    EXPECT_TRUE(added && changed && deleted)
        << "heard the add " << added << ", the change " << changed << ", the delete " << deleted << ": "
        << GameEngine::Tests::ResultOfGuardedWait(false).message();
}
#endif // PLATFORM_MACOS

// An asset mount can be deleted and staged again as a unit. The watcher keeps watching its root: a
// file written under the root made again is reported. A watcher that stopped never reports it.
TEST(FileWatcherRoot, AWriteUnderARootDeletedAndMadeAgainIsReported)
{
    namespace fs = std::filesystem;
    using Milliseconds = std::chrono::milliseconds;
    const fs::path dir = TestUtils::MakeUniqueTempDirectory("ge_fw_root_back");
    std::ofstream(dir / "before.txt") << "before";

    constexpr uint32 kPollIntervalMs = 100;
    constexpr auto kTimeout = std::chrono::duration_cast<Milliseconds>(GameEngine::Tests::kHangGuard);

    HeardEvents heard;
    FileWatcher watcher;
    watcher.SetPollingInterval(kPollIntervalMs);
    watcher.SetCallback([&heard](const FileChangeEvent& event) { heard.OnChange(event); });
    ASSERT_TRUE(watcher.StartWatching(dir, /*recursive=*/true));
    ASSERT_TRUE(heard.WaitUntilArmed(dir / "ready.txt")) << "the watcher reported no write";

    std::error_code removeError;
    fs::remove_all(dir, removeError);
    ASSERT_FALSE(removeError) << "the root could not be deleted: " << removeError.message();
    // Windows refuses the new folder while a handle to the old one is open: try again until the bound.
    bool remade = false;
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (!remade && std::chrono::steady_clock::now() < deadline)
    {
        std::error_code createError;
        fs::create_directory(dir, createError);
        remade = !createError;
        if (!remade)
            std::this_thread::sleep_for(Milliseconds(20));
    }
    ASSERT_TRUE(remade) << "the root could not be made again within " << kTimeout.count() << " ms";
    {
        std::ofstream after(dir / "after.txt");
        after << "after";
        ASSERT_TRUE(after.good()) << "the file under the root made again could not be written";
    }

    const bool reported = heard.WaitForAnyChangeOf("after.txt", kTimeout);
    const bool threadRunning = watcher.IsThreadRunning();
    watcher.StopWatching();
    std::error_code ec;
    fs::remove_all(dir, ec);
    EXPECT_TRUE(reported) << "a write under the root made again was not reported within " << kTimeout.count()
                          << " ms; the watch thread is " << (threadRunning ? "running" : "gone");
}

// A network drive, an external disk or a cloud folder can go for a moment. Its files stay.
TEST(FileWatcherRoot, ARootThatGoesForAMomentDeletesNoFile)
{
    namespace fs = std::filesystem;
    using Milliseconds = std::chrono::milliseconds;
    const fs::path dir = TestUtils::MakeUniqueTempDirectory("ge_fw_root_moment");
    const fs::path away = dir.parent_path() / (dir.filename().string() + "_away");
    constexpr int kFiles = 50;
    for (int index = 0; index < kFiles; ++index)
        std::ofstream(dir / (std::to_string(index) + ".txt")) << index;
    std::ofstream(dir / "removed.txt") << "removed";

    HeardEvents heard;
    FileWatcher watcher;
    watcher.SetPollingInterval(100);
    watcher.SetCallback([&heard](const FileChangeEvent& event) { heard.OnChange(event); });
    ASSERT_TRUE(watcher.StartWatching(dir, /*recursive=*/true));
    ASSERT_TRUE(heard.WaitUntilArmed(dir / "ready.txt")) << "the watcher reported no write";

    std::error_code ec;
    fs::rename(dir, away, ec);
    if (ec)
    {
        watcher.StopWatching();
        fs::remove_all(dir, ec);
        GTEST_SKIP() << "this platform does not move a folder that is watched";
    }
    std::this_thread::sleep_for(Milliseconds(1000));
    fs::rename(away, dir);
    fs::remove(dir / "removed.txt");
    EXPECT_TRUE(heard.WaitFor(FileChangeType::Deleted, "removed.txt",
                              std::chrono::duration_cast<Milliseconds>(GameEngine::Tests::kHangGuard)));
    watcher.StopWatching();
    for (int index = 0; index < kFiles; ++index)
        EXPECT_FALSE(heard.WaitFor(FileChangeType::Deleted, std::to_string(index) + ".txt", Milliseconds(0))) << index;
    fs::remove_all(dir, ec);
}

#ifdef PLATFORM_WINDOWS
// A file can stand at the root's path before the folder comes back. The watcher waits for the folder.
TEST(FileWatcherRoot, ARootThatComesBackAsAFileIsWatchedWhenItIsAFolderAgain)
{
    namespace fs = std::filesystem;
    using Milliseconds = std::chrono::milliseconds;
    const fs::path dir = TestUtils::MakeUniqueTempDirectory("ge_fw_root_file");
    std::ofstream(dir / "before.txt") << "before";
    constexpr auto kTimeout = Milliseconds(5000);
    HeardEvents heard;
    FileWatcher watcher;
    watcher.SetPollingInterval(100);
    watcher.SetCallback([&heard](const FileChangeEvent& event) { heard.OnChange(event); });
    ASSERT_TRUE(watcher.StartWatching(dir, /*recursive=*/true));
    std::this_thread::sleep_for(Milliseconds(300));
    std::error_code ec;
    fs::remove_all(dir, ec);
    ASSERT_FALSE(ec) << ec.message();
    bool madeFile = false;
    auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (!madeFile && std::chrono::steady_clock::now() < deadline)
    {
        std::ofstream file(dir);
        file << "x";
        madeFile = file.good();
        if (!madeFile)
            std::this_thread::sleep_for(Milliseconds(20));
    }
    ASSERT_TRUE(madeFile);
    std::this_thread::sleep_for(Milliseconds(600));
    const bool runningWhileFile = watcher.IsThreadRunning();
    fs::remove(dir, ec);
    ASSERT_FALSE(ec) << ec.message();
    bool remade = false;
    deadline = std::chrono::steady_clock::now() + kTimeout;
    while (!remade && std::chrono::steady_clock::now() < deadline)
    {
        std::error_code createError;
        fs::create_directory(dir, createError);
        remade = !createError;
        if (!remade)
            std::this_thread::sleep_for(Milliseconds(20));
    }
    ASSERT_TRUE(remade);
    {
        std::ofstream after(dir / "after.txt");
        after << "after";
    }
    const bool reported = heard.WaitForAnyChangeOf("after.txt", kTimeout);
    const bool threadRunning = watcher.IsThreadRunning();
    watcher.StopWatching();
    fs::remove_all(dir, ec);
    EXPECT_TRUE(runningWhileFile) << "the watch thread ended while a file stood at the root's path";
    EXPECT_TRUE(reported) << "not reported; the watch thread is " << (threadRunning ? "running" : "gone");
}
#endif // PLATFORM_WINDOWS

#ifdef PLATFORM_MACOS
// An Editor opens and closes watchers as projects and folders come and go. The platform signal of
// each new watcher must report a write, however soon the watcher starts after the last one stopped.
// The poll interval is above the hang guard, so only the signal can report the write before the guard.
TEST(FileWatcherTurnover, EachOfManyWatchersStartedRightAfterTheLastStoppedHearsAWrite)
{
    namespace fs = std::filesystem;
    using Milliseconds = std::chrono::milliseconds;
    constexpr int kTurns = 300;
    constexpr auto kPollIntervalMs =
        static_cast<uint32>(2 * std::chrono::duration_cast<Milliseconds>(GameEngine::Tests::kHangGuard).count());
    // A write that lands before the watcher's first walk is part of its baseline, not a change,
    // so the probe is rewritten until it is heard.
    constexpr auto kRewriteEvery = Milliseconds(50);

    std::string deafTurn;
    Milliseconds slowestTurn{0};
    for (int turn = 0; turn < kTurns && deafTurn.empty(); ++turn)
    {
        const fs::path dir = TestUtils::MakeUniqueTempDirectory("ge_fw_turnover");
        const fs::path probe = dir / "probe.bin";
        HeardEvents heard;
        FileWatcher watcher;
        watcher.SetPollingInterval(kPollIntervalMs);
        watcher.SetCallback([&heard](const FileChangeEvent& event) { heard.OnChange(event); });
        ASSERT_TRUE(watcher.StartWatching(dir, /*recursive=*/true));

        const auto turnStart = std::chrono::steady_clock::now();
        const auto turnDeadline = turnStart + GameEngine::Tests::kHangGuard;
        bool heardTheProbe = false;
        for (int write = 0; !heardTheProbe && std::chrono::steady_clock::now() < turnDeadline; ++write)
        {
            std::ofstream(probe, std::ios::binary | std::ios::trunc) << "write " << write;
            heardTheProbe = heard.WaitForAnyChangeOf("probe.bin", kRewriteEvery);
        }
        slowestTurn = std::max(slowestTurn,
                               std::chrono::duration_cast<Milliseconds>(std::chrono::steady_clock::now() - turnStart));

        watcher.StopWatching();
        std::error_code ec;
        fs::remove_all(dir, ec);
        if (!heardTheProbe)
            deafTurn = std::to_string(turn) + " (" + dir.string() + ")";
    }
    RecordProperty("slowestTurnMs", static_cast<int>(slowestTurn.count()));

    EXPECT_TRUE(deafTurn.empty()) << "the watcher of turn " << deafTurn << " heard nothing: "
                                  << GameEngine::Tests::ResultOfGuardedWait(false).message();
}
#endif // PLATFORM_MACOS

// --- Lost events ---

TEST_F(FileWatcherLostEventsTest, LostChangesAreReportedAsOrdinaryEventsByTheRescan)
{
    Write("kept.glsl", "kept");
    Write("edited.glsl", "before");
    Write("removed.glsl", "removed");
    Write("old_name.glsl", "renamed");
    Write("sub/nested.glsl", "before");
    Snapshot();

    // Changes whose events the platform lost.
    Rewrite("edited.glsl", "after");
    Write("added.glsl", "added");
    Remove("removed.glsl");
    Rename("old_name.glsl", "new_name.glsl");
    Rewrite("sub/nested.glsl", "after");

    LoseEvents();
    FireHeldEvents();

    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created added.glsl", "Deleted removed.glsl",
                                                 "Modified edited.glsl", "Modified sub/nested.glsl",
                                                 "Renamed old_name.glsl -> new_name.glsl"}));

    // The snapshot took each change, so the next rescan reports none of them again.
    m_Events.clear();
    LoseEvents();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{}));
}

TEST_F(FileWatcherLostEventsTest, AChangeAlreadyReportedIsNotReportedAgainByTheRescan)
{
    Write("reported.glsl", "before");
    Write("reported_gone.glsl", "gone");
    Write("reported_old.glsl", "renamed");
    Write("lost.glsl", "before");
    Snapshot();

    // Changes the platform reported.
    Rewrite("reported.glsl", "after");
    Report(FileChangeType::Modified, "reported.glsl");
    Write("reported_new.glsl", "new");
    Report(FileChangeType::Created, "reported_new.glsl");
    Remove("reported_gone.glsl");
    Report(FileChangeType::Deleted, "reported_gone.glsl");
    Rename("reported_old.glsl", "reported_renamed.glsl");
    Report(FileChangeType::Renamed, "reported_renamed.glsl", "reported_old.glsl");
    FireHeldEvents();
    m_Events.clear();

    // One change whose event the platform lost.
    Rewrite("lost.glsl", "after");

    LoseEvents();
    FireHeldEvents();

    EXPECT_EQ(Heard(), (std::vector<std::string>{"Modified lost.glsl"}));
}

// A file can be gone again by the time its event is handled. Subscribers heard
// it exists, so if the event of its deletion is lost, the rescan reports it.
TEST_F(FileWatcherLostEventsTest, AReportedFileThatIsGoneAgainIsReportedDeletedByTheRescan)
{
    Snapshot();
    Report(FileChangeType::Created, "brief.glsl");
    m_Events.clear();

    LoseEvents();
    FireHeldEvents();

    EXPECT_EQ(Heard(), (std::vector<std::string>{"Deleted brief.glsl"}));
}

// The platform reports a directory renamed or deleted as one event for the
// directory. The files under it move or go with it, so a later rescan does not
// report them again, and still reports a lost change to one under its new name.
TEST_F(FileWatcherLostEventsTest, AReportedDirectoryRenameOrDeletionIsNotReportedAgainByTheRescan)
{
    std::filesystem::create_directories(m_Root / "sub" / "deep");
    std::filesystem::create_directories(m_Root / "doomed");
    std::filesystem::create_directories(m_Root / "subway");
    Write("sub/a.glsl", "a");
    Write("sub/b.glsl", "b");
    Write("sub/deep/c.glsl", "c");
    Write("doomed/d.glsl", "d");
    Write("subway/e.glsl", "e");
    Snapshot();

    // Changes the platform reported, one event per directory.
    Rename("sub", "moved");
    Report(FileChangeType::Renamed, "moved", "sub");
    std::filesystem::remove_all(m_Root / "doomed");
    Report(FileChangeType::Deleted, "doomed");
    FireHeldEvents();
    m_Events.clear();

    // One change whose event the platform lost.
    Rewrite("moved/a.glsl", "after");

    LoseEvents();
    FireHeldEvents();

    EXPECT_EQ(Heard(), (std::vector<std::string>{"Modified moved/a.glsl"}));
}

// A file that goes to another folder is a removal and an addition for the platform (Windows). The file keeps
// its identity, so the two are one rename. A later rescan has nothing to report.
TEST_F(FileWatcherLostEventsTest, AReportedRemovalAndAdditionOfOneFileAreARename)
{
    Write("moved.glsl", "moved");
    Snapshot();

    Rename("moved.glsl", "sub/moved.glsl");
    Report(FileChangeType::Deleted, "moved.glsl");
    Report(FileChangeType::Created, "sub/moved.glsl");
    LoseEvents();
    FireHeldEvents();

    EXPECT_EQ(Heard(), (std::vector<std::string>{"Renamed moved.glsl -> sub/moved.glsl"}));
}

// A file that goes and returns to its path is no rename.
TEST_F(FileWatcherLostEventsTest, AReportedRemovalAndReturnOfOneFileIsACreation)
{
    Write("kept.glsl", "kept");
    Snapshot();

    Report(FileChangeType::Deleted, "kept.glsl");
    Report(FileChangeType::Created, "kept.glsl");
    FireHeldEvents();

    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created kept.glsl"}));
}

// A save moves the old file to another folder and writes a new one at its path. The path keeps its asset.
TEST_F(FileWatcherLostEventsTest, AReportedRemovalOfAPathThatHasANewFileIsNoRename)
{
    Write("kept.glsl", "v1");
    Snapshot();

    Rename("kept.glsl", "sub/backup.glsl");
    Write("kept.glsl", "v2");
    Report(FileChangeType::Deleted, "kept.glsl");
    Report(FileChangeType::Created, "sub/backup.glsl");
    Report(FileChangeType::Created, "kept.glsl");
    FireHeldEvents();

    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created kept.glsl", "Created sub/backup.glsl"}));
}

// A new file is no rename of a file that went a moment before: it has an identity of its own.
TEST_F(FileWatcherLostEventsTest, AReportedRemovalAndAnotherFileAreADeletionAndACreation)
{
    Write("gone.glsl", "text");
    Snapshot();

    // The new file exists before the old one goes, so no filesystem gives it the same identity.
    Write("sub/new.glsl", "text");
    std::filesystem::last_write_time(m_Root / "sub/new.glsl", std::filesystem::last_write_time(m_Root / "gone.glsl"));
    Remove("gone.glsl");
    Report(FileChangeType::Deleted, "gone.glsl");
    Report(FileChangeType::Created, "sub/new.glsl");
    FireHeldEvents();

    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created sub/new.glsl", "Deleted gone.glsl"}));
}

// A rescan's walk fails when a directory vanishes or cannot be read under it,
// which is likely while the burst that overflowed the platform's buffer is
// still landing. The rescan is then owed, and the watch loop walks again when a
// quiet span with no change record ends, once per poll interval, until a walk
// succeeds.
TEST_F(FileWatcherLostEventsTest, ARescanWhoseWalkFailsIsRetriedAfterQuietSpansUntilAWalkSucceeds)
{
    Write("kept.glsl", "before");
    Write("sub/nested.glsl", "before");
    Snapshot();

    // Changes whose events the platform lost.
    Write("added.glsl", "added");
    Rewrite("kept.glsl", "after");

    SetReadable("sub", false);
    if (CanList("sub"))
    {
        SetReadable("sub", true);
        GTEST_SKIP() << "permissions cannot make a directory unreadable here: Windows sets only the "
                        "read-only attribute, and a root user reads any directory";
    }
    LoseEvents();
    QuietSpanEnds();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{})) << "a walk that fails must report nothing";
    m_Events.clear();

    SetReadable("sub", true);
    QuietSpanEndsAPollIntervalLater();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created added.glsl", "Modified kept.glsl"}));
    m_Events.clear();

    // Once a walk succeeds nothing is owed, so a quiet span walks no more: a
    // change the platform has not reported stays unreported by the watcher.
    Rewrite("sub/nested.glsl", "after");
    QuietSpanEnds();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{}));
}

// A watch that starts again takes a new snapshot, so a deletion from before the stop says nothing about it.
TEST_F(FileWatcherLostEventsTest, AHeldDeletionEndsWithTheWatch)
{
    Write("removed.glsl", "removed");
    Snapshot();
    Remove("removed.glsl");
    Poll();

    m_Watcher.StopWatching();
    EXPECT_FALSE(HasPendingDeadline());
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{}));
}

// A link that points to nothing has no file, but something is at its path, so the watcher does not know. It looks
// again in one more rescan, because a platform that reports each change makes no other scan.
TEST_F(FileWatcherLostEventsTest, AReportedDeletionThatCannotBeCheckedIsLookedAtAgain)
{
    Write("target.glsl", "target");
    std::error_code ec;
    std::filesystem::create_symlink(m_Root / "target.glsl", m_Root / "link.glsl", ec);
    if (ec)
        GTEST_SKIP() << "this user cannot make a symbolic link here: " << ec.message();
    Snapshot();
    Remove("target.glsl");
    Report(FileChangeType::Deleted, "target.glsl");
    Report(FileChangeType::Deleted, "link.glsl");
    FireHeldEvents();
    ASSERT_EQ(Heard(), (std::vector<std::string>{"Deleted target.glsl"}));
    EXPECT_TRUE(RescanOwed());
    QuietSpanEndsAPollIntervalLater();
    EXPECT_FALSE(RescanOwed()) << "one rescan is enough while the link stays";
    EXPECT_FALSE(HasPendingDeadline());

    Report(FileChangeType::Deleted, "link.glsl");
    FireHeldEvents();
    Remove("link.glsl");
    QuietSpanEndsAPollIntervalLater();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Deleted link.glsl", "Deleted target.glsl"}));
    EXPECT_FALSE(RescanOwed()) << "a certain deletion needs no other rescan";
}

#ifndef PLATFORM_WINDOWS
// A deletion fires after a read of the whole tree, because the file can have a new path in a folder that the
// watcher did not read yet. While a folder cannot be read, the deletion waits for the owed rescan: it does not
// fire, and its passed deadline does not wake the watcher again and again.
TEST_F(FileWatcherLostEventsTest, ADeletionWaitsUntilTheWholeTreeCanBeRead)
{
    Write("removed.glsl", "removed");
    Write("sub/nested.glsl", "nested");
    Snapshot();
    Remove("removed.glsl");
    Poll();

    SetReadable("sub", false);
    if (CanList("sub"))
    {
        SetReadable("sub", true);
        GTEST_SKIP() << "permissions cannot make a directory unreadable here: a root user reads any directory";
    }
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{})) << "the deletion fired with a folder unread";
    EXPECT_TRUE(RescanOwed());
    EXPECT_FALSE(HasPendingDeadline()) << "a deadline that passed is due at once, for as long as the folder is unreadable";

    SetReadable("sub", true);
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{})) << "the deletion walked again inside the poll interval";
    QuietSpanEndsAPollIntervalLater();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Deleted removed.glsl"}));
}

// A folder can stay unreadable for the whole session. A deletion then waits for a few rescans, not for ever.
TEST_F(FileWatcherLostEventsTest, ADeletionFiresWhenAFolderStaysUnreadable)
{
    Write("removed.glsl", "removed");
    Write("returned.glsl", "returned");
    Write("sub/nested.glsl", "nested");
    Snapshot();
    Remove("removed.glsl");
    Remove("returned.glsl");
    Poll();
    Write("returned.glsl", "returned");

    SetReadable("sub", false);
    if (CanList("sub"))
    {
        SetReadable("sub", true);
        GTEST_SKIP() << "permissions cannot make a directory unreadable here: a root user reads any directory";
    }
    FireHeldEvents();
    constexpr int kEnoughRescans = 10;
    for (int rescan = 0; rescan < kEnoughRescans && !HasPendingDeadline(); ++rescan)
        QuietSpanEndsAPollIntervalLater();
    EXPECT_TRUE(HasPendingDeadline()) << "nothing wakes the watcher for the deletion";
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Deleted removed.glsl"}));
    EXPECT_TRUE(RescanOwed());
    SetReadable("sub", true);
}

// Under a root that is gone no file is certainly deleted. The deletion is reported after the root is back.
TEST_F(FileWatcherLostEventsTest, AHeldDeletionWaitsForARootThatIsGone)
{
    Write("removed.glsl", "removed");
    Write("kept.glsl", "kept");
    Snapshot();
    Remove("removed.glsl");
    Poll();
    // The platform can report a folder too. A folder has no place in the snapshot.
    Report(FileChangeType::Deleted, "sub");

    const std::filesystem::path away = m_Root.parent_path() / (m_Root.filename().string() + "_away");
    std::filesystem::rename(m_Root, away);
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{}));
    EXPECT_FALSE(HasPendingDeadline()) << "the watcher wakes for a deletion that it cannot check";

    std::filesystem::rename(away, m_Root);
    Poll();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Deleted removed.glsl"}));
}

// The folder of a volume that is not mounted stays, and it is empty. Its files are not deleted.
TEST_F(FileWatcherLostEventsTest, TheEmptyFolderOfAVolumeThatIsNotMountedDeletesNothing)
{
    Write("kept.glsl", "kept");
    Write("sub/nested.glsl", "nested");
    Snapshot();

    const std::filesystem::path volume = m_Root.parent_path() / (m_Root.filename().string() + "_volume");
    std::filesystem::rename(m_Root, volume);
    std::filesystem::create_directory(m_Root);
    PutTheSnapshotOnAnotherVolume();
    Poll();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{}));
    EXPECT_FALSE(RescanOwed()) << "each rescan of the empty folder holds and gives back every file";

    std::filesystem::remove(m_Root);
    std::filesystem::rename(volume, m_Root);
    Remove("kept.glsl");
    Poll();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Deleted kept.glsl"}));
}

// On the same volume an empty root is a root whose files were deleted.
TEST_F(FileWatcherLostEventsTest, AnEmptyRootOnItsVolumeDeletesItsFiles)
{
    Write("removed.glsl", "removed");
    Snapshot();

    std::filesystem::remove_all(m_Root);
    std::filesystem::create_directory(m_Root);
    Poll();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Deleted removed.glsl"}));
}
#endif

// A walk of a large tree takes hundreds of milliseconds. While a directory
// stays unreadable, an owed rescan walks again once per poll interval, not on
// every quiet span.
TEST_F(FileWatcherLostEventsTest, AnOwedRescanWalksAtMostOncePerPollInterval)
{
    Write("kept.glsl", "kept");
    Snapshot();
    Write("added.glsl", "added");

    OweARescanThatJustWalked();
    QuietSpanEnds();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{})) << "an owed rescan walked again inside the poll interval";

    QuietSpanEndsAPollIntervalLater();
    FireHeldEvents();
    EXPECT_EQ(Heard(), (std::vector<std::string>{"Created added.glsl"}));
}

#ifdef PLATFORM_MACOS
// While a rescan is owed, the wait for the next notice ends when the rescan is due again, one
// poll interval after its failed walk. The lost change is then reported with no notice.
TEST_F(FileWatcherLostEventsTest, AnOwedRescanReportsTheLostChangeWhenDueBeforeAnyNotice)
{
    using Milliseconds = std::chrono::milliseconds;
    constexpr uint32 kPollIntervalMs = 300;
    // A notice comes this long after the wait starts if nothing is reported first. The rescan is
    // due 300 ms in, far inside the bound on a loaded machine.
    constexpr Milliseconds kNoticeAfter{5000};

    m_Watcher.SetPollingInterval(kPollIntervalMs);
    Write("sub/nested.glsl", "nested");
    Snapshot();
    // A change whose event the platform lost.
    Write("added.glsl", "added");

    SetReadable("sub", false);
    if (CanList("sub"))
    {
        SetReadable("sub", true);
        GTEST_SKIP() << "permissions cannot make a directory unreadable here: a root user reads any directory";
    }
    LoseEvents();
    SetReadable("sub", true);
    ASSERT_TRUE(RescanOwed()) << "the rescan's walk did not fail";

    HeardEvents heard;
    m_Watcher.SetCallback([&heard](const FileChangeEvent& event) { heard.OnChange(event); });
    bool reportedBeforeTheNotice = false;
    std::thread notifier([&] {
        reportedBeforeTheNotice = heard.WaitFor(FileChangeType::Created, "added.glsl", kNoticeAfter);
        Notice("added.glsl");
    });
    const bool woken = WaitForNotice();
    notifier.join();

    EXPECT_TRUE(woken) << "the wait ended on a stop, not on the notice";
    EXPECT_TRUE(reportedBeforeTheNotice) << "the lost change was not reported before the notice, "
                                         << kNoticeAfter.count() << " ms after the wait started";
    EXPECT_FALSE(RescanOwed());
}
#endif

// The polling backend walks every watched root once per poll interval while
// the editor is idle. A poll of a tree that did not change must not allocate
// after the first polls.
TEST_F(FileWatcherLostEventsTest, AWarmPollOfAnUnchangedTreeAllocatesNothing)
{
#ifdef _WIN32
    GTEST_SKIP() << "the Windows backend reports changes from the platform and walks only after lost events";
#else
    // Names longer than the small-string buffer, so a path copy cannot hide in it.
    const std::string longName = "a_file_name_longer_than_the_small_string_buffer_";
    const std::string deep = "sub/a_directory_with_a_long_name/another_directory_with_a_long_name/";
    std::filesystem::create_directories(m_Root / deep);
    std::filesystem::create_directories(m_Root / "build");
    constexpr int kFilesPerDirectory = 8;
    for (const std::string& directory : {std::string(), std::string("sub/"), deep})
    {
        for (int i = 0; i < kFilesPerDirectory; ++i)
            Write((directory + longName + std::to_string(i) + ".glsl").c_str(), "x");
    }
    // Files the filters skip: an excluded directory, a build extension in upper case, a dot file.
    Write("build/excluded_by_its_directory.glsl", "x");
    Write("sub/stale_safe_save_intermediate.TMP", "x");
    Write("sub/.hidden_dot_file", "x");
    // A link to a file is watched as that file. The walk does not follow a link to a directory.
    std::filesystem::create_symlink(m_Root / "sub" / (longName + "0.glsl"), m_Root / "link_to_a_file.glsl");
    std::filesystem::create_directory_symlink(m_Root / "sub", m_Root / "link_to_a_directory");

    Snapshot();
    Poll();
    Poll();
    ASSERT_EQ(SnapshotFileCount(), 3u * kFilesPerDirectory + 1);

    const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
    Poll();
    const uint64 allocations = probe.Count();

    EXPECT_EQ(allocations, 0u) << "a poll of " << SnapshotFileCount() << " unchanged files allocated "
                               << allocations << " times";
    EXPECT_EQ(Heard(), (std::vector<std::string>{}));
#endif
}

// A walk of a large tree takes hundreds of milliseconds, and StopWatching
// joins the thread that walks. The walk checks for a stop at every entry, so
// a stop ends the walk at its next entry instead of after the whole tree.
TEST_F(FileWatcherLostEventsTest, AStopEndsTheSnapshotWalkAtItsNextEntry)
{
    Write("first.glsl", "walked");
    Write("second.glsl", "walked");
    Write("sub/nested.glsl", "walked");

    int visits = 0;
    EXPECT_FALSE(WalkThatStopsAtItsFirstVisit(visits)) << "the walk reported a whole tree after the stop";
    EXPECT_EQ(visits, 1) << "the walk went on after the stop";
}

#ifdef _WIN32
// A subscriber whose first callback holds the watch thread until it is
// released, so the changes made meanwhile pile up in the platform's buffer.
class HoldingSubscriber
{
  public:
    void OnChange(const FileChangeEvent& event)
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        if (event.Type == FileChangeType::Created || event.Type == FileChangeType::Modified)
            m_Heard.insert(event.Path.filename().string());
        m_Changed.notify_all();
        m_Changed.wait(lock, [this] { return m_Released; });
    }

    bool WaitUntilHeard(size_t count, std::chrono::seconds timeout)
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        return m_Changed.wait_for(lock, timeout, [this, count] { return m_Heard.size() >= count; });
    }

    void Release()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Released = true;
        m_Changed.notify_all();
    }

    size_t HeardCount()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        return m_Heard.size();
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    std::set<std::string> m_Heard;
    bool m_Released = false;
};

// The real platform path: a burst of files made while the watch thread is busy
// overflows the 64 KB notification buffer, Windows discards the buffered
// records, and the watcher's rescan reports every file of the burst.
TEST(FileWatcherWindowsLostEvents, ABurstThatOverflowsTheBufferIsReportedByTheRescan)
{
    namespace fs = std::filesystem;
    const fs::path dir = TestUtils::MakeUniqueTempDirectory("ge_fw_overflow");

    // Each record carries the file's name: this many long names fill the
    // buffer several times over.
    constexpr size_t kBurstFileCount = 2000;
    constexpr auto kHeardTimeout = std::chrono::seconds(30);
    const std::string longStem(100, 'x');

    HoldingSubscriber subscriber;
    FileWatcher watcher;
    watcher.SetCallback([&subscriber](const FileChangeEvent& event) { subscriber.OnChange(event); });
    ASSERT_TRUE(watcher.StartWatching(dir, /*recursive=*/true));
    // Let the initial snapshot finish, so the files below are changes.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    std::ofstream(dir / "first.txt") << "first";
    ASSERT_TRUE(subscriber.WaitUntilHeard(1, kHeardTimeout)) << "the watcher never reported the first file";
    for (size_t i = 0; i < kBurstFileCount; ++i)
        std::ofstream(dir / (longStem + std::to_string(i) + ".txt")) << "burst";
    subscriber.Release();

    const bool heardAll = subscriber.WaitUntilHeard(kBurstFileCount + 1, kHeardTimeout);
    const size_t heard = subscriber.HeardCount();
    watcher.StopWatching();
    std::error_code ec;
    fs::remove_all(dir, ec);
    EXPECT_TRUE(heardAll) << "heard " << heard << " of " << kBurstFileCount + 1 << " files";
}
#endif // _WIN32

// --- Reads that notices cause ---

// A watcher reads the disk only where the platform says something changed: an idle
// tree is never walked, a notice for one file reads that file's folder, and only a
// notice of lost changes walks the whole tree.
class FileWatcherNoticeTest : public ::testing::Test
{
  protected:
#ifndef PLATFORM_WINDOWS
    // Friendship is not inherited, so a TEST_F body names the scope through this alias.
    using NoticeScope = FileWatcher::NoticeScope;
#endif

    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("ge_fw_notice");
        for (const char* folder : {"sub/deep", "other", ".Cache"})
            ASSERT_TRUE(std::filesystem::create_directories(m_Root / folder));
        for (const char* file : {"a.txt", "sub/b.txt", "sub/deep/c.txt", "other/d.txt", ".Cache/x.txt"})
            Write(file, "v1");
    }

    void TearDown() override
    {
        m_Watcher.StopWatching();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    void Write(const char* name, const char* text)
    {
        std::ofstream(m_Root / name, std::ios::binary | std::ios::trunc) << text;
    }

    // The timestamp moves a second on, so a scan sees the change whatever the timestamp resolution.
    void Rewrite(const char* name)
    {
        const std::filesystem::path path = m_Root / name;
        const auto before = std::filesystem::last_write_time(path);
        Write(name, "v2");
        std::filesystem::last_write_time(path, before + std::chrono::seconds(1));
    }

    uint64 DirectoriesOpened() const { return m_Watcher.m_DirectoriesOpened.load(); }

    // Waits until the first snapshot has read the tree's four folders and no folder is read for `quietSpan`.
    // On macOS, notices of what SetUp wrote can come after the snapshot. Only the hang guard ends the wait.
    testing::AssertionResult WaitUntilTheFirstSnapshotIsQuiet(uint64& afterSnapshot, std::chrono::milliseconds quietSpan)
    {
        return GameEngine::Tests::HoldsBeforeHangGuard(
            [this, &afterSnapshot, quietSpan]
            {
                afterSnapshot = DirectoriesOpened();
                std::this_thread::sleep_for(quietSpan);
                return afterSnapshot >= 4u && DirectoriesOpened() == afterSnapshot;
            });
    }

    // Writes new files into sub, one after another, and gives the fewest folders that the watcher read for one of them.
    // One write alone proves nothing: a notice of an earlier change can come beside its own, and when the system lost
    // changes it asks for the whole tree, four folders.
    testing::AssertionResult CountFoldersReadForAWrite(HeardEvents& heard, uint64& fewest)
    {
        fewest = std::numeric_limits<uint64>::max();
        uint64 before = DirectoriesOpened();
        // A write can arrive as two notices, each of which reads sub.
        for (int index = 0; index < 10 && fewest > 2; ++index)
        {
            const std::string name = "new" + std::to_string(index) + ".txt";
            Write(("sub/" + name).c_str(), "new");
            if (!heard.WaitFor(FileChangeType::Created, name, GameEngine::Tests::kHangGuard))
                return testing::AssertionFailure() << name << " was never heard";
            const uint64 after = DirectoriesOpened();
            fewest = std::min(fewest, after - before);
            before = after;
        }
        return testing::AssertionSuccess();
    }

    // Set what StartWatching sets, without a watch thread, and take the first snapshot.
    void SnapshotWithoutThread()
    {
        m_Watcher.m_WatchDirectory = m_Root;
        m_Watcher.m_NormalizedWatchBase = m_Root.lexically_normal();
        m_Watcher.m_Recursive = true;
        m_Watcher.SetCallback([this](const FileChangeEvent& event) { m_Events.push_back(event); });
        m_Watcher.SnapshotWatchedFiles();
    }

#ifndef PLATFORM_WINDOWS
    void Notice(FileWatcher::NoticeScope scope, const char* name)
    {
        m_Watcher.QueueChangeNotice(FileWatcher::ChangeNotice{m_Root / name, scope});
    }

    void LoseChanges() { m_Watcher.QueueLostChanges(); }

#ifdef PLATFORM_MACOS
    // Queue one FSEvents report as the stream callback does.
    void QueueSignal(const char* name, FSEventStreamEventFlags flags)
    {
        const std::string path = (m_Root / name).string();
        const char* const paths[] = {path.c_str()};
        m_Watcher.QueueChangeSignal(1, paths, &flags);
    }

    // Queue one FSEvents report. Return and clear what it queued.
    std::pair<bool, std::vector<FileWatcher::ChangeNotice>> Signal(const char* name, FSEventStreamEventFlags flags)
    {
        QueueSignal(name, flags);
        std::pair<bool, std::vector<FileWatcher::ChangeNotice>> queued{m_Watcher.m_QueuedLostChanges,
                                                                        std::move(m_Watcher.m_QueuedNotices)};
        m_Watcher.m_QueuedNotices.clear();
        m_Watcher.m_QueuedLostChanges = false;
        return queued;
    }
#endif

    // Read one folder. The first file that the read visits removes the other files of the folder.
    std::vector<std::string> ReadFolderRemovingTheOthers(const char* folder)
    {
        std::vector<std::string> visited;
        m_Watcher.ForEachWatchedFileUnder(folder, /*wholeSubtree=*/false,
                                          [&visited](const std::filesystem::path& path, std::filesystem::file_time_type)
                                          {
                                              if (visited.empty())
                                                  RemoveOtherFiles(path);
                                              visited.push_back(path.filename().string());
                                          });
        return visited;
    }

    static void RemoveOtherFiles(const std::filesystem::path& kept)
    {
        for (const auto& entry : std::filesystem::directory_iterator(kept.parent_path()))
        {
            if (entry.path() != kept)
                std::filesystem::remove(entry.path());
        }
    }
    // Create links to one file. The snapshot has no order, and their number makes it probable that one of them comes
    // before the file in it.
    std::vector<std::string> LinkTo(const char* file)
    {
        std::filesystem::create_directory(m_Root / "links");
        std::vector<std::string> links;
        for (int index = 0; index < 8; ++index)
        {
            links.push_back("links/" + std::to_string(index) + ".txt");
            std::filesystem::create_symlink(m_Root / file, m_Root / links.back());
        }
        return links;
    }

    // Read the folder of one file, as the watch loop does after a notice for that file alone.
    void ReadFolderOf(const char* name)
    {
        Notice(NoticeScope::FileFolder, name);
        m_Watcher.ScanNoticedChanges();
    }

    // One wake of the watch loop, on the calling thread. Deletions fire after their hold.
    void Scan()
    {
        m_Watcher.ScanNoticedChanges();
        std::this_thread::sleep_for(FileWatcher::kDeletedEventHold + std::chrono::milliseconds(50));
        m_Watcher.ProcessReadyDebouncedEvents();
    }
#endif

    std::vector<std::string> TakeHeard()
    {
        std::vector<std::string> heard = DescribeEvents(m_Events, m_Root);
        m_Events.clear();
        return heard;
    }

    std::vector<std::pair<FileChangeType, std::string>> TakeEvents()
    {
        std::vector<std::pair<FileChangeType, std::string>> taken;
        for (const FileChangeEvent& event : m_Events)
            taken.emplace_back(event.Type, event.Path.lexically_relative(m_Root).generic_string());
        m_Events.clear();
        std::sort(taken.begin(), taken.end());
        return taken;
    }

    std::filesystem::path m_Root;
    FileWatcher m_Watcher;
    std::vector<FileChangeEvent> m_Events;
};

TEST_F(FileWatcherNoticeTest, AnIdleWatcherReadsNoFolderAndAWriteReadsOnlyItsFolder)
{
#if !defined(PLATFORM_WINDOWS) && !defined(PLATFORM_MACOS)
    GTEST_SKIP() << "this platform has no change notices in the watcher: it walks the tree on a timer";
#endif
    constexpr uint32 kPollIntervalMs = 100;
    HeardEvents heard;
    m_Watcher.SetPollingInterval(kPollIntervalMs);
    m_Watcher.SetCallback([&heard](const FileChangeEvent& event) { heard.OnChange(event); });
    ASSERT_TRUE(m_Watcher.StartWatching(m_Root, /*recursive=*/true));
    uint64 afterSnapshot = 0;
    ASSERT_TRUE(WaitUntilTheFirstSnapshotIsQuiet(afterSnapshot, std::chrono::milliseconds(kPollIntervalMs * 10)))
        << "an idle watcher walked its tree";
    uint64 opened = 0;
    ASSERT_TRUE(CountFoldersReadForAWrite(heard, opened));
    EXPECT_LE(opened, 2u) << "every write to one file read more than its folder";
}

#ifdef PLATFORM_MACOS
// FSEvents names the resolved path of a root reached through a symbolic link. The watcher places that
// path under the root's own spelling, reads only the written folder and reports the root's spelling.
TEST_F(FileWatcherNoticeTest, ARootReachedThroughASymbolicLinkReadsOnlyTheWrittenFolder)
{
    const std::filesystem::path link = m_Root.parent_path() / (m_Root.filename().string() + "_link");
    std::filesystem::create_directory_symlink(m_Root, link);
    HeardEvents heard;
    std::mutex pathsMutex;
    std::vector<std::filesystem::path> paths;
    m_Watcher.SetCallback(
        [&](const FileChangeEvent& event)
        {
            {
                std::lock_guard<std::mutex> lock(pathsMutex);
                paths.push_back(event.Path);
            }
            heard.OnChange(event);
        });
    ASSERT_TRUE(m_Watcher.StartWatching(link, /*recursive=*/true));
    uint64 afterSnapshot = 0;
    ASSERT_TRUE(WaitUntilTheFirstSnapshotIsQuiet(afterSnapshot, std::chrono::seconds(1)));
    uint64 opened = 0;
    const testing::AssertionResult counted = CountFoldersReadForAWrite(heard, opened);
    m_Watcher.StopWatching();
    std::error_code ec;
    std::filesystem::remove(link, ec);

    ASSERT_TRUE(counted);
    // A notice path that is not placed under the root reads the whole tree every time.
    EXPECT_LE(opened, 2u) << "every write under a linked root walked the whole tree";
    for (const std::filesystem::path& path : paths)
        EXPECT_EQ(path.parent_path(), link / "sub") << path;
}
#endif

#ifndef PLATFORM_WINDOWS
TEST_F(FileWatcherNoticeTest, ANoticeForOneFileReadsItsFolderOnly)
{
    SnapshotWithoutThread();
    Rewrite("sub/b.txt");
    Rewrite("other/d.txt");

    const uint64 before = DirectoriesOpened();
    Notice(NoticeScope::FileFolder, "sub/b.txt");
    Scan();
    EXPECT_EQ(DirectoriesOpened() - before, 1u);
    // other/d.txt changed with no notice: that folder was not read.
    const std::vector<std::pair<FileChangeType, std::string>> expected{{FileChangeType::Modified, "sub/b.txt"}};
    EXPECT_EQ(TakeEvents(), expected);

    // A notice in an excluded folder reads nothing.
    Rewrite(".Cache/x.txt");
    Notice(NoticeScope::FileFolder, ".Cache/x.txt");
    Scan();
    EXPECT_EQ(DirectoriesOpened() - before, 1u);
    EXPECT_TRUE(TakeEvents().empty());
}

TEST_F(FileWatcherNoticeTest, ANoticeOfLostChangesWalksTheWholeTreeOnce)
{
    SnapshotWithoutThread();
    Rewrite("other/d.txt");

    const uint64 before = DirectoriesOpened();
    LoseChanges();
    Notice(NoticeScope::FileFolder, "sub/b.txt");
    Scan();
    // The root, sub, sub/deep and other; .Cache is excluded.
    EXPECT_EQ(DirectoriesOpened() - before, 4u);
    const std::vector<std::pair<FileChangeType, std::string>> expected{{FileChangeType::Modified, "other/d.txt"}};
    EXPECT_EQ(TakeEvents(), expected);
}

// A save through a temporary file removes a listed file before its time is read. That file is
// gone, not an error that makes the watcher walk the whole tree.
TEST_F(FileWatcherNoticeTest, AFileRemovedAfterItsFolderIsListedIsSkipped)
{
    SnapshotWithoutThread();
    ASSERT_TRUE(std::filesystem::create_directories(m_Root / "many"));
    for (const char* file : {"many/1.txt", "many/2.txt", "many/3.txt"})
        Write(file, "v1");

    std::vector<std::string> visited;
    EXPECT_NO_THROW(visited = ReadFolderRemovingTheOthers("many"));
    EXPECT_EQ(visited.size(), 1u);
}

// A move goes from one folder and comes in another. The watcher reads the folders one after the other, so it can
// read the old folder before the move and the new one after it, or the new one before and the old one after. Each
// is one rename, and nothing is reported later. The last case has no notice for the new folder at all.
TEST_F(FileWatcherNoticeTest, AMoveThatTwoReadsSeeApartIsOneRename)
{
    struct Case
    {
        const char* Name;
        std::vector<const char*> Reads;
    };
    const Case cases[] = {{"the new folder first", {"other/b.txt", "sub/b.txt"}},
                          {"the old folder first", {"sub/b.txt", "other/b.txt"}},
                          {"the old folder only", {"sub/b.txt"}}};
    SnapshotWithoutThread();
    for (const Case& reads : cases)
    {
        SCOPED_TRACE(reads.Name);
        std::filesystem::rename(m_Root / "sub/b.txt", m_Root / "other/b.txt");
        for (const char* file : reads.Reads)
            ReadFolderOf(file);
        Scan();
        EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Renamed sub/b.txt -> other/b.txt"}));

        std::filesystem::rename(m_Root / "other/b.txt", m_Root / "sub/b.txt");
        LoseChanges();
        Scan();
        EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Renamed other/b.txt -> sub/b.txt"}));
    }
}

// Two names of one file are a hard link, not a move: the old name keeps its file.
TEST_F(FileWatcherNoticeTest, ASecondNameOfAFileIsReportedCreated)
{
    SnapshotWithoutThread();
    std::filesystem::create_hard_link(m_Root / "sub/b.txt", m_Root / "other/link.txt");

    ReadFolderOf("other/link.txt");
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Created other/link.txt"}));
}

// A link to a file is watched as that file, so both have one identity. A new link moves nothing.
TEST_F(FileWatcherNoticeTest, ANewLinkToAFileIsReportedCreated)
{
    SnapshotWithoutThread();
    std::filesystem::create_symlink(m_Root / "sub/b.txt", m_Root / "other/link.txt");

    ReadFolderOf("other/link.txt");
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Created other/link.txt"}));
}

// When a file moves, the links to it point to nothing. The move is of the file, never of a link. A link stays an asset
// until the link itself goes.
TEST_F(FileWatcherNoticeTest, ALinkDoesNotTakeTheMoveOfItsFile)
{
    const std::vector<std::string> links = LinkTo("sub/b.txt");
    SnapshotWithoutThread();
    std::filesystem::rename(m_Root / "sub/b.txt", m_Root / "other/b.txt");

    ReadFolderOf("sub/b.txt");
    ReadFolderOf("other/b.txt");
    LoseChanges();
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Renamed sub/b.txt -> other/b.txt"}));

    std::filesystem::rename(m_Root / "other/b.txt", m_Root / "sub/b.txt");
    ReadFolderOf("other/b.txt");
    ReadFolderOf("sub/b.txt");
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Renamed other/b.txt -> sub/b.txt"}));

    std::filesystem::remove(m_Root / links.front());
    LoseChanges();
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Deleted " + links.front()}));
}

// A read of one folder finds a watched file that a read of the whole tree does not reach, because an excluded folder is
// above it. The file is there, so a deletion elsewhere does not delete it.
TEST_F(FileWatcherNoticeTest, AFileThatOnlyItsFolderReadFindsIsNotDeleted)
{
    const char* const kStyle = "build/Demo/Resources/style.css";
    SnapshotWithoutThread();
    std::filesystem::create_directories((m_Root / kStyle).parent_path());
    Write(kStyle, "style");
    ReadFolderOf(kStyle);
    ASSERT_EQ(TakeHeard(), (std::vector<std::string>{std::string("Created ") + kStyle}));

    std::filesystem::remove(m_Root / "sub/b.txt");
    ReadFolderOf("sub/b.txt");
    Scan();
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Deleted sub/b.txt"}));
}

// A folder can get the path of a file that moved away.
TEST_F(FileWatcherNoticeTest, AFileMovesWhenAFolderTakesItsPath)
{
    SnapshotWithoutThread();
    std::filesystem::rename(m_Root / "sub/b.txt", m_Root / "other/b.txt");
    std::filesystem::create_directory(m_Root / "sub/b.txt");

    LoseChanges();
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Renamed sub/b.txt -> other/b.txt"}));
}

// On a filesystem that ignores case, the old spelling still finds the file after a change of capitals, and a link to
// the old spelling still works. The rename is of the file, not of a link.
TEST_F(FileWatcherNoticeTest, AFolderThatChangesItsCapitalsRenamesItsFiles)
{
    LinkTo("other/d.txt");
    SnapshotWithoutThread();
    std::filesystem::rename(m_Root / "other", m_Root / "Other");

    ReadFolderOf("Other/d.txt");
    LoseChanges();
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Renamed other/d.txt -> Other/d.txt"}));
}

// A file that is written after the change of capitals has another time, so it does not pair as a rename. On a
// filesystem that ignores case it is still at the old spelling, so no deletion fires, also not after a later deletion.
TEST_F(FileWatcherNoticeTest, AFileWrittenAfterAChangeOfCapitalsIsNotDeleted)
{
    SnapshotWithoutThread();
    std::filesystem::rename(m_Root / "other", m_Root / "Other");
    Rewrite("Other/d.txt");
    ReadFolderOf("Other/d.txt");
    std::vector<std::string> expected{"Created Other/d.txt", "Deleted sub/b.txt"};
    const bool isAtOldSpelling = std::filesystem::exists(m_Root / "other/d.txt");
    if (!isAtOldSpelling)
        expected.push_back("Deleted other/d.txt");

    std::filesystem::remove(m_Root / "sub/b.txt");
    ReadFolderOf("sub/b.txt");
    // The scan of the whole tree misses the old spelling. When that path has its file, the watcher holds no deletion
    // for it and does not read the tree again. Without the file it reads the tree once more, to find a new name.
    Scan();
    const uint64 opened = DirectoriesOpened();
    Scan();
    if (isAtOldSpelling)
        EXPECT_EQ(DirectoriesOpened(), opened);
    std::vector<std::string> heard = TakeHeard();
    std::sort(heard.begin(), heard.end());
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(heard, expected);
}

// A deletion elsewhere reads the whole tree. A folder whose capitals changed before keeps its files.
TEST_F(FileWatcherNoticeTest, ALaterDeletionDoesNotDeleteTheFilesOfAFolderThatChangedItsCapitals)
{
    SnapshotWithoutThread();
    std::filesystem::rename(m_Root / "other", m_Root / "Other");
    ReadFolderOf("other/d.txt");
    ReadFolderOf("Other/d.txt");
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Renamed other/d.txt -> Other/d.txt"}));

    std::filesystem::remove(m_Root / "sub/b.txt");
    ReadFolderOf("sub/b.txt");
    Scan();
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Deleted sub/b.txt"}));
}

// A filesystem can give the inode of a deleted file to the next new file. The new file has a time of its own, so it
// is no rename. The hard link makes the same inode here.
TEST_F(FileWatcherNoticeTest, AFileWithTheInodeOfADeletedFileAndAnotherTimeIsNoRename)
{
    SnapshotWithoutThread();
    std::filesystem::create_hard_link(m_Root / "sub/b.txt", m_Root / "other/new.txt");
    std::filesystem::last_write_time(m_Root / "other/new.txt",
                                     std::filesystem::last_write_time(m_Root / "sub/b.txt") + std::chrono::seconds(1));
    std::filesystem::remove(m_Root / "sub/b.txt");

    ReadFolderOf("sub/b.txt");
    ReadFolderOf("other/new.txt");
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Created other/new.txt", "Deleted sub/b.txt"}));
}

// A save can move the old file away and write a new one at its path. The path is back before its deletion fires, so
// it is the same asset with new content, and the file that was moved away is a new one.
TEST_F(FileWatcherNoticeTest, APathThatIsBackKeepsItsFileWhenTheOldOneWasMovedAway)
{
    SnapshotWithoutThread();
    std::filesystem::rename(m_Root / "sub/b.txt", m_Root / "other/backup.txt");
    ReadFolderOf("sub/b.txt");
    Write("sub/b.txt", "v2");

    Notice(NoticeScope::FileFolder, "sub/b.txt");
    ReadFolderOf("other/backup.txt");
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Created other/backup.txt", "Created sub/b.txt"}));
}

// The same save, when the folder of the moved file is read first: the old path has a file that no read has seen.
TEST_F(FileWatcherNoticeTest, APathWithANewFileKeepsItBeforeItsFolderIsRead)
{
    SnapshotWithoutThread();
    std::filesystem::rename(m_Root / "sub/b.txt", m_Root / "other/backup.txt");
    Write("sub/b.txt", "v1");
    Rewrite("sub/b.txt");

    ReadFolderOf("other/backup.txt");
    ReadFolderOf("sub/b.txt");
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Created other/backup.txt", "Modified sub/b.txt"}));
}

// The file that comes back is the one that went, so its own path has its identity. That is no rename.
TEST_F(FileWatcherNoticeTest, AFileThatGoesAndComesBackIsReportedCreated)
{
    SnapshotWithoutThread();
    std::filesystem::rename(m_Root / "sub/b.txt", m_Root / ".Cache/b.txt");
    ReadFolderOf("sub/b.txt");
    std::filesystem::rename(m_Root / ".Cache/b.txt", m_Root / "sub/b.txt");

    ReadFolderOf("sub/b.txt");
    Scan();
    EXPECT_EQ(TakeHeard(), (std::vector<std::string>{"Created sub/b.txt"}));
}

TEST_F(FileWatcherNoticeTest, AFolderRenameReportsItsFilesRenamedAndNothingOutsideIt)
{
    SnapshotWithoutThread();
    std::filesystem::rename(m_Root / "sub", m_Root / "moved");

    Notice(NoticeScope::Subtree, "sub");
    Notice(NoticeScope::Subtree, "moved");
    Scan();
    const std::vector<std::pair<FileChangeType, std::string>> expected{
        {FileChangeType::Renamed, "moved/b.txt"}, {FileChangeType::Renamed, "moved/deep/c.txt"}};
    EXPECT_EQ(TakeEvents(), expected);
}

#ifdef PLATFORM_MACOS
// Each flag that says FSEvents lost changes walks the whole tree. The other reports name the folder to read.
TEST_F(FileWatcherNoticeTest, AnFSEventsReportOfLostChangesWalksTheWholeTreeAndOtherReportsNameAFolder)
{
    for (const FSEventStreamEventFlags lost :
         {kFSEventStreamEventFlagUserDropped, kFSEventStreamEventFlagKernelDropped, kFSEventStreamEventFlagRootChanged,
          kFSEventStreamEventFlagMount, kFSEventStreamEventFlagUnmount})
    {
        const auto [lostChanges, notices] = Signal("sub", lost | kFSEventStreamEventFlagMustScanSubDirs);
        EXPECT_TRUE(lostChanges) << "flags " << lost;
        EXPECT_TRUE(notices.empty()) << "flags " << lost;
    }
    const auto expectScope = [this](FSEventStreamEventFlags flags, NoticeScope scope)
    {
        const auto [lostChanges, notices] = Signal("sub", flags);
        EXPECT_FALSE(lostChanges) << "flags " << flags;
        ASSERT_EQ(notices.size(), 1u) << "flags " << flags;
        EXPECT_TRUE(notices[0].Scope == scope) << "flags " << flags;
    };
    expectScope(kFSEventStreamEventFlagMustScanSubDirs, NoticeScope::Subtree);
    expectScope(kFSEventStreamEventFlagItemIsDir | kFSEventStreamEventFlagItemRenamed, NoticeScope::Subtree);
    expectScope(kFSEventStreamEventFlagItemIsFile | kFSEventStreamEventFlagItemModified, NoticeScope::FileFolder);
    const auto [lostChanges, notices] =
        Signal("sub", kFSEventStreamEventFlagItemIsDir | kFSEventStreamEventFlagItemXattrMod);
    EXPECT_FALSE(lostChanges);
    EXPECT_TRUE(notices.empty()) << "a change of a folder's own attributes changes no file in it";
}

// A report with no item type can name a file or a folder. The scan finds the change in each case.
TEST_F(FileWatcherNoticeTest, AnFSEventsReportWithNoItemTypeFindsTheChangeOfAFileOrAFolder)
{
    SnapshotWithoutThread();
    Rewrite("sub/b.txt");
    QueueSignal("sub/b.txt", kFSEventStreamEventFlagItemModified);
    Scan();
    const std::vector<std::pair<FileChangeType, std::string>> fileChange{{FileChangeType::Modified, "sub/b.txt"}};
    EXPECT_EQ(TakeEvents(), fileChange) << "a report at a file path with no item type was missed";

    Rewrite("sub/deep/c.txt");
    QueueSignal("sub/deep", kFSEventStreamEventFlagNone);
    Scan();
    const std::vector<std::pair<FileChangeType, std::string>> folderChange{
        {FileChangeType::Modified, "sub/deep/c.txt"}};
    EXPECT_EQ(TakeEvents(), folderChange) << "a report at a folder path with no item type was missed";
}
#endif
#endif // PLATFORM_WINDOWS

} // namespace GameEngine
