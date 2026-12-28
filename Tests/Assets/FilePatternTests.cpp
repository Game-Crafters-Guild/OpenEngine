#include <gtest/gtest.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "Assets/FileWatchingService.h"
#include "HangGuard.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

using namespace GameEngine;

namespace
{
// Only ends a wait for a result that never comes.
constexpr auto kEventDeadline = GameEngine::Tests::kHangGuard;
// Lets the test thread enter a blocking call before another thread releases it.
constexpr auto kGateDelay = std::chrono::milliseconds(200);
// A directory name with a letter that no Windows single-byte code page holds, spelled by its code point.
constexpr std::u8string_view kNameTheCodePageCannotHold = u8"folder_\u0D05";

/// Rewrites @p file until @p done holds or kEventDeadline passes. One write can
/// be lost to the watcher's arming window, so a single write would decide by luck.
bool RewriteUntil(const std::filesystem::path& file, const std::function<bool()>& done)
{
    const auto deadline = std::chrono::steady_clock::now() + kEventDeadline;
    for (int revision = 0; !done() && std::chrono::steady_clock::now() < deadline; ++revision)
    {
        {
            std::ofstream out(file, std::ios::trunc);
            out << "revision " << revision;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    return done();
}

/// A wait that never ends leaves a watcher thread blocked for good, and the
/// teardown join would then hang the whole binary. Fail by name and stop here.
[[noreturn]] void AbortOnDeadlock(const char* what)
{
    ADD_FAILURE() << what;
    std::fflush(stdout);
    std::abort();
}
} // namespace

TEST(FilePattern, RecursiveAndExtensions)
{
    namespace fs = std::filesystem;
    fs::path base = fs::current_path() / "FilePatternTestRoot";

    FilePattern pat(base, ".*", {".dll", ".txt"}, true);

    EXPECT_TRUE(pat.Matches(base / "a.txt"));
    EXPECT_TRUE(pat.Matches(base / "sub" / "b.dll"));
    EXPECT_FALSE(pat.Matches(base / "sub" / "c.exe"));
    EXPECT_FALSE(pat.Matches(base.parent_path() / "outside.txt"));
}

TEST(FilePattern, NonRecursiveBlocksSubdirs)
{
    namespace fs = std::filesystem;
    fs::path base = fs::current_path() / "FilePatternTestRoot";

    FilePattern pat(base, ".*", {".dll"}, false);

    EXPECT_TRUE(pat.Matches(base / "m.dll"));
    EXPECT_FALSE(pat.Matches(base / "sub" / "n.dll")); // subdir blocked
}

TEST(FilePattern, RegexFilter)
{
    namespace fs = std::filesystem;
    fs::path base = fs::current_path() / "FilePatternTestRoot";

    FilePattern pat(base, R"([A-Za-z_]+\.dll)", {}, true);

    EXPECT_TRUE(pat.Matches(base / "Foo.dll"));
    EXPECT_FALSE(pat.Matches(base / "123.dll"));
    EXPECT_FALSE(pat.Matches(base / "Bar.pdb"));
}

// On Windows, path::string() converts through the active code page and throws for a name that the
// code page cannot hold. A pattern reads names as UTF-8, so it matches a path under such a name.
TEST(FilePattern, MatchesAPathUnderANameTheCodePageCannotHold)
{
    namespace fs = std::filesystem;
    const fs::path base = fs::current_path() / "FilePatternTestRoot";
    const fs::path named = base / fs::path(kNameTheCodePageCannotHold);

    FilePattern pat(base, ".*", {".txt"}, true);

    EXPECT_TRUE(pat.Matches(named / "a.txt"));
    EXPECT_TRUE(pat.Matches(base / (fs::path(kNameTheCodePageCannotHold) += ".txt")));
    EXPECT_FALSE(pat.Matches(named / "a.exe"));
}

// A name that starts with two dots is a name, not a step up to the parent, so the file is inside.
TEST(FilePattern, MatchesAFileWhoseNameStartsWithTwoDots)
{
    namespace fs = std::filesystem;
    const fs::path base = fs::current_path() / "FilePatternTestRoot";

    FilePattern pat(base, ".*", {".txt"}, true);

    EXPECT_TRUE(pat.Matches(base / "..probe.txt"));
    EXPECT_FALSE(pat.Matches(base / ".." / "probe.txt"));
}

// The reason an empty directory is refused at Subscribe: relative-path
// containment against an empty root can never succeed, so such a pattern is
// dead on arrival however it is watched.
TEST(FilePattern, EmptyDirectoryMatchesNothing)
{
    namespace fs = std::filesystem;

    FilePattern pat(fs::path(), ".*", {}, true);

    EXPECT_FALSE(pat.Matches(fs::current_path() / "a.txt"));
    EXPECT_FALSE(pat.Matches(fs::current_path() / "sub" / "b.navgrid"));
    EXPECT_FALSE(pat.Matches(fs::current_path().parent_path() / "c.txt"));
}

// An empty directory is a caller bug, not a watch. Registering it anyway costs
// a permanently dead subscription plus a DirectoryWatcher that fails to start
// on every attempt — and a failed watcher makes StartWatching() report failure
// for the whole service. Refuse it at the boundary instead.
TEST(FileWatchingService, EmptyDirectorySubscriptionIsRefused)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();

    {
        auto sub = service.Subscribe(FilePattern(fs::path(), ".*", {".navgrid"}, true),
                                     [](const FileChangeEvent&) {});

        EXPECT_FALSE(sub.IsValid()) << "a refused subscription must come back inert";
        EXPECT_EQ(sub.GetId(), FileWatchSubscription::kInvalidSubscriptionId);

        const auto mid = service.GetStats();
        EXPECT_EQ(mid.TotalSubscriptions, before.TotalSubscriptions)
            << "refused subscription was registered anyway";
        EXPECT_EQ(mid.TotalDirectories, before.TotalDirectories)
            << "empty directory created a watcher that can never start";
    }

    // Destroying an inert handle must not disturb the service's bookkeeping.
    const auto after = service.GetStats();
    EXPECT_EQ(after.TotalSubscriptions, before.TotalSubscriptions);
    EXPECT_EQ(after.TotalDirectories, before.TotalDirectories);

    // Positive control: the counters read above do move for a real directory,
    // so the equalities are a refusal rather than a dead instrument.
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_empty_refusal_control");
    std::error_code ec;
    fs::create_directories(root, ec);
    {
        auto control = service.Subscribe(FilePattern(root, ".*", {}, true),
                                         [](const FileChangeEvent&) {});
        EXPECT_TRUE(control.IsValid());

        const auto withControl = service.GetStats();
        EXPECT_EQ(withControl.TotalSubscriptions, before.TotalSubscriptions + 1);
        EXPECT_EQ(withControl.TotalDirectories, before.TotalDirectories + 1);
    }
    fs::remove_all(root, ec);
}

// A directory that cannot be watched is a local failure, not a global one.
// Asset source roots are created best-effort (AssetRegistry ignores
// create_directories' error code and mounts the source anyway), so a single
// unwatchable root reaching the service is realistic — and it used to leave
// m_Watching false, silently disabling hot-reload for every other subscriber.
TEST(FileWatchingService, OneUnwatchableDirectoryDoesNotDisableTheRest)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const fs::path good = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_partial_good");
    const fs::path missing = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_partial_missing");
    std::error_code ec;
    fs::create_directories(good, ec);
    fs::remove_all(missing, ec);
    ASSERT_FALSE(fs::exists(missing));

    std::atomic<bool> goodDelivered{false};
    auto badSub = service.Subscribe(FilePattern(missing, ".*", {}, true),
                                    [](const FileChangeEvent&) {});
    auto goodSub = service.Subscribe(FilePattern(good, ".*", {".txt"}, true),
                                     [&goodDelivered](const FileChangeEvent&) {
                                         goodDelivered.store(true);
                                     });

    EXPECT_FALSE(service.StartWatching())
        << "the unwatchable directory must still be reported through the return value";
    EXPECT_TRUE(service.IsWatching())
        << "one unwatchable directory disabled watching for every other subscriber";

    // ...and the healthy directory actually delivers.
    EXPECT_TRUE(RewriteUntil(good / "probe.txt", [&] { return goodDelivered.load(); }))
        << "the watchable directory delivered no events while a sibling was unwatchable";

    service.StopWatching();
    fs::remove_all(good, ec);
}

// The watcher keys fold letter case where the platform's default volume ignores it (Windows and macOS), so two
// spellings of one folder share one watcher there.
TEST(FileWatchingService, CaseVariantSubscriptionsShareSingleWatcherWhereTheDefaultVolumeIgnoresCase)
{
    if (kDefaultVolumeLetterCase == PathLetterCase::Kept)
        GTEST_SKIP() << "the platform's default volume tells letter cases apart, so the watcher keys keep them";
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();

    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_case_dedupe");
    std::error_code ec;
    fs::create_directories(root, ec);

    std::string lower = root.string();
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c)
                   { return static_cast<char>(std::tolower(c)); });
    const fs::path lowerPath(lower);

    {
        auto subA = service.Subscribe(FilePattern(root, ".*", {}, true), [](const FileChangeEvent&) {});
        auto subB = service.Subscribe(FilePattern(lowerPath, ".*", {}, true), [](const FileChangeEvent&) {});

        const auto mid = service.GetStats();
        EXPECT_EQ(mid.TotalSubscriptions, before.TotalSubscriptions + 2);
        EXPECT_EQ(mid.TotalDirectories, before.TotalDirectories + 1)
            << "Same physical directory with different path case should dedupe into one watcher";
    }

    const auto after = service.GetStats();
    EXPECT_EQ(after.TotalSubscriptions, before.TotalSubscriptions);
    EXPECT_EQ(after.TotalDirectories, before.TotalDirectories);

    fs::remove_all(root, ec);
}

// The service matches each change on the watch thread, and it keys a subscription and finds the watcher of
// its ancestor by their paths. A name that the code page cannot hold must not stop these or end the process.
TEST(FileWatchingService, AChangeUnderANameTheCodePageCannotHoldReachesItsSubscribers)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_filewatcher_codepage")};
    const fs::path named = root.Path() / fs::path(kNameTheCodePageCannotHold);
    ASSERT_TRUE(fs::create_directory(named));

    std::atomic<int> rootCalls{0};
    std::atomic<int> namedCalls{0};
    {
        const FileWatchSubscription rootSub = service.Subscribe(
            FilePattern(root.Path(), ".*", {".txt"}, true), [&rootCalls](const FileChangeEvent&) { rootCalls.fetch_add(1); });
        EXPECT_TRUE(service.StartWatching());
        EXPECT_TRUE(RewriteUntil(named / "probe.txt", [&rootCalls] { return rootCalls.load() > 0; }))
            << "the root's subscription heard no change in the named directory";

        // The named directory is under the root, so its subscription uses the root's watcher.
        const FileWatchSubscription namedSub = service.Subscribe(
            FilePattern(named, ".*", {".txt"}, true), [&namedCalls](const FileChangeEvent&) { namedCalls.fetch_add(1); });
        EXPECT_TRUE(RewriteUntil(named / "probe.txt", [&namedCalls] { return namedCalls.load() > 0; }))
            << "the named directory's subscription heard no change";
        service.StopWatching();
    }
}

#ifdef _WIN32
// The watch thread matches each change by its text, and a name that is not valid UTF-16 reaches that match.
// The thread keeps running, and the subscriber gets the event under the name's native path.
TEST(FileWatchingService, AChangeUnderANameThatIsNotValidUtf16ReachesItsSubscriber)
{
    namespace fs = std::filesystem;
    constexpr wchar_t kHighSurrogate = 0xD83D;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_filewatcher_utf16")};
    std::wstring name = L"folder_";
    name += kHighSurrogate;
    const fs::path named = root.Path() / name;
    ASSERT_TRUE(fs::create_directory(named));

    std::atomic<bool> heardNamed{false};
    {
        const FileWatchSubscription rootSub = service.Subscribe(
            FilePattern(root.Path(), ".*", {".txt"}, true), [&heardNamed, &named](const FileChangeEvent& event) {
                if (event.Path.parent_path().filename() == named.filename())
                    heardNamed.store(true);
            });
        EXPECT_TRUE(service.StartWatching());
        EXPECT_TRUE(RewriteUntil(named / "probe.txt", [&heardNamed] { return heardNamed.load(); }))
            << "the root's subscription heard no change in the folder under its native name";
        service.StopWatching();
    }
}

// Sibling folders that differ only in unpaired UTF-16 units (or U+FFFD) get distinct watcher keys,
// do not cross-match each other's events, and do not falsely match as ancestors.
TEST(FileWatchingService, SiblingFoldersDifferingOnlyInUnpairedUtf16UnitsGetSeparateWatchers)
{
    namespace fs = std::filesystem;
    constexpr wchar_t kFirstHighSurrogate = 0xD800;
    constexpr wchar_t kSecondHighSurrogate = 0xD801;
    constexpr wchar_t kReplacementCharacter = 0xFFFD;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();
    const auto before = service.GetStats();

    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_filewatcher_utf16_siblings")};
    std::wstring firstName = L"folder_";
    firstName += kFirstHighSurrogate;
    std::wstring firstUpperName = L"FOLDER_";
    firstUpperName += kFirstHighSurrogate;
    std::wstring secondName = L"folder_";
    secondName += kSecondHighSurrogate;
    std::wstring replacementName = L"folder_";
    replacementName += kReplacementCharacter;

    const fs::path firstDir = root.Path() / firstName;
    const fs::path firstDirUpper = root.Path() / firstUpperName;
    const fs::path secondDir = root.Path() / secondName;
    const fs::path secondSubDir = secondDir / L"sub";
    const fs::path replacementDir = root.Path() / replacementName;
    ASSERT_TRUE(fs::create_directory(firstDir));
    ASSERT_TRUE(fs::create_directories(secondSubDir));
    ASSERT_TRUE(fs::create_directory(replacementDir));

    // Pattern matching must keep each sibling isolated.
    const FilePattern firstPattern(firstDir, ".*", {".txt"}, true);
    const FilePattern secondPattern(secondDir, ".*", {".txt"}, true);
    const FilePattern replacementPattern(replacementDir, ".*", {".txt"}, true);
    EXPECT_TRUE(firstPattern.Matches(firstDir / "only_first.txt"));
    EXPECT_FALSE(firstPattern.Matches(secondDir / "only_second.txt"));
    EXPECT_FALSE(firstPattern.Matches(replacementDir / "only_replacement.txt"));
    EXPECT_TRUE(secondPattern.Matches(secondDir / "only_second.txt"));
    EXPECT_FALSE(secondPattern.Matches(firstDir / "only_first.txt"));
    EXPECT_TRUE(replacementPattern.Matches(replacementDir / "only_replacement.txt"));
    EXPECT_FALSE(replacementPattern.Matches(firstDir / "only_first.txt"));

    // Ancestor reuse must not mistake a child of the second sibling for a child of the first,
    // while case-variant spellings of the first sibling still share one watcher.
    {
        const FileWatchSubscription firstSub =
            service.Subscribe(firstPattern, [](const FileChangeEvent&) {});
        const FileWatchSubscription firstUpperSub =
            service.Subscribe(FilePattern(firstDirUpper, ".*", {".txt"}, true), [](const FileChangeEvent&) {});
        EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 1)
            << "case variants of the same unpaired-surrogate folder must still share one watcher";

        const FileWatchSubscription secondSubChild =
            service.Subscribe(FilePattern(secondSubDir, ".*", {".txt"}, true), [](const FileChangeEvent&) {});
        EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 2)
            << "a subfolder of the second sibling must not reuse the first sibling's recursive watcher";
    }
    EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories);

    // Live watching: each sibling gets its own watcher and receives only its own file changes.
    std::atomic<bool> heardFirst{false};
    std::atomic<bool> heardSecond{false};
    std::atomic<bool> heardReplacement{false};
    std::atomic<bool> wrongFirst{false};
    std::atomic<bool> wrongSecond{false};
    std::atomic<bool> wrongReplacement{false};
    {
        const FileWatchSubscription firstSub = service.Subscribe(
            firstPattern,
            [&heardFirst, &wrongFirst](const FileChangeEvent& event) {
                if (event.Path.filename() == L"only_first.txt")
                    heardFirst.store(true);
                else
                    wrongFirst.store(true);
            });
        const FileWatchSubscription secondSub = service.Subscribe(
            secondPattern,
            [&heardSecond, &wrongSecond](const FileChangeEvent& event) {
                if (event.Path.filename() == L"only_second.txt")
                    heardSecond.store(true);
                else
                    wrongSecond.store(true);
            });
        const FileWatchSubscription replacementSub = service.Subscribe(
            replacementPattern,
            [&heardReplacement, &wrongReplacement](const FileChangeEvent& event) {
                if (event.Path.filename() == L"only_replacement.txt")
                    heardReplacement.store(true);
                else
                    wrongReplacement.store(true);
            });

        const auto mid = service.GetStats();
        EXPECT_EQ(mid.TotalSubscriptions, before.TotalSubscriptions + 3);
        EXPECT_EQ(mid.TotalDirectories, before.TotalDirectories + 3)
            << "each sibling folder must get its own directory watcher";

        ASSERT_TRUE(service.StartWatching());
        EXPECT_TRUE(RewriteUntil(secondDir / "only_second.txt", [&heardSecond] { return heardSecond.load(); }))
            << "the second sibling's subscriber heard no change";
        EXPECT_TRUE(RewriteUntil(firstDir / "only_first.txt", [&heardFirst] { return heardFirst.load(); }))
            << "the first sibling's subscriber heard no change";
        EXPECT_TRUE(RewriteUntil(replacementDir / "only_replacement.txt",
                                 [&heardReplacement] { return heardReplacement.load(); }))
            << "the replacement-character sibling's subscriber heard no change";

        // Recursive consolidation under root merges all three watchers without breaking isolation.
        const FileWatchSubscription rootSub =
            service.Subscribe(FilePattern(root.Path(), ".*", {".txt"}, true), [](const FileChangeEvent&) {});
        EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 1);

        heardFirst.store(false);
        heardSecond.store(false);
        EXPECT_TRUE(RewriteUntil(firstDir / "only_first.txt", [&heardFirst] { return heardFirst.load(); }))
            << "the first sibling stopped receiving changes after root consolidation";
        EXPECT_TRUE(RewriteUntil(secondDir / "only_second.txt", [&heardSecond] { return heardSecond.load(); }))
            << "the second sibling stopped receiving changes after root consolidation";

        service.StopWatching();
    }

    EXPECT_FALSE(wrongFirst.load()) << "the first sibling's subscriber received another folder's event";
    EXPECT_FALSE(wrongSecond.load()) << "the second sibling's subscriber received another folder's event";
    EXPECT_FALSE(wrongReplacement.load()) << "the replacement-character subscriber received another folder's event";
    EXPECT_EQ(service.GetStats().TotalSubscriptions, before.TotalSubscriptions);
    EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories);
}
#else
// Native paths whose names differ only in non-UTF-8 bytes (or U+FFFD) get distinct watcher keys,
// keep pattern matching and ancestor checks isolated, and consolidate cleanly under their parent.
TEST(FileWatchingService, SiblingFoldersWithDistinctNonUtf8NativeBytesGetSeparateWatchers)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();
    const auto before = service.GetStats();

    const fs::path root = fs::current_path() / "ge_filewatcher_nonutf8_siblings";
    const fs::path firstDir = root / std::string("folder_\x80");
    const fs::path firstSubDir = firstDir / "sub";
    const fs::path secondDir = root / std::string("folder_\x81");
    const fs::path secondSubDir = secondDir / "sub";
    const fs::path replacementDir = root / std::string("folder_\xEF\xBF\xBD");

    const FilePattern firstPattern(firstDir, ".*", {".txt"}, true);
    const FilePattern secondPattern(secondDir, ".*", {".txt"}, true);
    const FilePattern replacementPattern(replacementDir, ".*", {".txt"}, true);
    EXPECT_TRUE(firstPattern.Matches(firstDir / "probe.txt"));
    EXPECT_FALSE(firstPattern.Matches(secondDir / "probe.txt"));
    EXPECT_FALSE(firstPattern.Matches(replacementDir / "probe.txt"));
    EXPECT_TRUE(secondPattern.Matches(secondDir / "probe.txt"));
    EXPECT_FALSE(secondPattern.Matches(firstDir / "probe.txt"));
    EXPECT_TRUE(replacementPattern.Matches(replacementDir / "probe.txt"));
    EXPECT_FALSE(replacementPattern.Matches(firstDir / "probe.txt"));

    {
        const FileWatchSubscription firstSub = service.Subscribe(firstPattern, [](const FileChangeEvent&) {});
        const FileWatchSubscription firstChildSub =
            service.Subscribe(FilePattern(firstSubDir, ".*", {".txt"}, true), [](const FileChangeEvent&) {});
        EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 1)
            << "a subfolder of the first sibling should reuse the first sibling's recursive watcher";

        const FileWatchSubscription secondChildSub =
            service.Subscribe(FilePattern(secondSubDir, ".*", {".txt"}, true), [](const FileChangeEvent&) {});
        EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 2)
            << "a subfolder of the second sibling must not reuse the first sibling's recursive watcher";
    }
    EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories);

    {
        const FileWatchSubscription firstSub = service.Subscribe(firstPattern, [](const FileChangeEvent&) {});
        const FileWatchSubscription secondSub = service.Subscribe(secondPattern, [](const FileChangeEvent&) {});
        const FileWatchSubscription replacementSub =
            service.Subscribe(replacementPattern, [](const FileChangeEvent&) {});

        const auto mid = service.GetStats();
        EXPECT_EQ(mid.TotalSubscriptions, before.TotalSubscriptions + 3);
        EXPECT_EQ(mid.TotalDirectories, before.TotalDirectories + 3)
            << "each sibling folder must get its own directory watcher";

        const FileWatchSubscription rootSub =
            service.Subscribe(FilePattern(root, ".*", {".txt"}, true), [](const FileChangeEvent&) {});
        EXPECT_EQ(service.GetStats().TotalSubscriptions, before.TotalSubscriptions + 4);
        EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 1)
            << "a recursive parent subscription should consolidate all three sibling watchers";
    }

    const auto after = service.GetStats();
    EXPECT_EQ(after.TotalSubscriptions, before.TotalSubscriptions);
    EXPECT_EQ(after.TotalDirectories, before.TotalDirectories);
}
#endif

// A directory whose name starts with two dots is inside its parent, so its subscription reuses the
// watcher of a recursive subscription on the parent.
TEST(FileWatchingService, ADirectoryWhoseNameStartsWithTwoDotsReusesItsParentsWatcher)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();

    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_filewatcher_two_dots")};
    const fs::path child = root.Path() / "..nested";
    ASSERT_TRUE(fs::create_directory(child));

    {
        const FileWatchSubscription parentSub =
            service.Subscribe(FilePattern(root.Path(), ".*", {}, true), [](const FileChangeEvent&) {});
        const FileWatchSubscription childSub =
            service.Subscribe(FilePattern(child, ".*", {}, true), [](const FileChangeEvent&) {});

        EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 1)
            << "the subscription on the child made a watcher of its own";
    }
}

// A subscription that covers only the old path of a rename hears that the file went away. One that covers both
// paths, or only the new one, hears the rename. The rename comes first: the owner of both must move the file before the
// file goes away.
TEST(FileWatchingService, AFileThatLeavesAPatternIsDeletedForItsSubscription)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_filewatcher_leaves")};
    const fs::path inside = root.Path() / "scripts";
    const fs::path outside = root.Path() / "attic";
    ASSERT_TRUE(fs::create_directory(inside));
    ASSERT_TRUE(fs::create_directory(outside));
    std::ofstream(inside / "Door.cs") << "door";

    std::mutex heardMutex;
    std::vector<FileChangeEvent> heardInside;
    std::vector<FileChangeEvent> heardEverywhere;
    std::vector<FileChangeType> order;
    const auto record = [&heardMutex, &order](std::vector<FileChangeEvent>& heard) {
        return [&heardMutex, &order, &heard](const FileChangeEvent& event) {
            std::lock_guard<std::mutex> lock(heardMutex);
            if (event.Path.filename() != "Door.cs")
                return;
            heard.push_back(event);
            order.push_back(event.Type);
        };
    };
    std::atomic<int> probeCalls{0};
    const FileWatchSubscription everywhere =
        service.Subscribe(FilePattern(root.Path(), ".*", {".cs"}, true), record(heardEverywhere));
    const FileWatchSubscription scripts = service.Subscribe(FilePattern(inside, ".*", {".cs"}, true), record(heardInside));
    const FileWatchSubscription probe = service.Subscribe(FilePattern(root.Path(), ".*", {".txt"}, true),
                                                          [&probeCalls](const FileChangeEvent&) { ++probeCalls; });
    ASSERT_TRUE(service.StartWatching());
    ASSERT_TRUE(RewriteUntil(root.Path() / "probe.txt", [&probeCalls] { return probeCalls.load() > 0; }));

    const auto waitFor = [&heardMutex](const std::vector<FileChangeEvent>& heard, size_t count) {
        const auto deadline = std::chrono::steady_clock::now() + kEventDeadline;
        while (std::chrono::steady_clock::now() < deadline)
        {
            {
                std::lock_guard<std::mutex> lock(heardMutex);
                if (heard.size() >= count)
                    return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    fs::rename(inside / "Door.cs", outside / "Door.cs");
    ASSERT_TRUE(waitFor(heardEverywhere, 1)) << "the rename was not reported";
    EXPECT_TRUE(waitFor(heardInside, 1)) << "the subscription on the old folder heard nothing";
    fs::rename(outside / "Door.cs", inside / "Door.cs");
    ASSERT_TRUE(waitFor(heardEverywhere, 2)) << "the rename back was not reported";
    ASSERT_TRUE(waitFor(heardInside, 2)) << "the subscription on the new folder heard nothing";
    service.StopWatching();

    ASSERT_EQ(heardEverywhere.size(), 2u);
    EXPECT_EQ(heardEverywhere[0].Type, FileChangeType::Renamed);
    EXPECT_EQ(heardEverywhere[1].Type, FileChangeType::Renamed);
    ASSERT_EQ(heardInside.size(), 2u);
    EXPECT_EQ(heardInside[0].Type, FileChangeType::Deleted);
    EXPECT_EQ(heardInside[0].Path.parent_path().filename(), "scripts");
    EXPECT_TRUE(heardInside[0].OldPath.empty());
    EXPECT_EQ(heardInside[1].Type, FileChangeType::Renamed);
    EXPECT_EQ(heardInside[1].OldPath.parent_path().filename(), "attic");
    EXPECT_EQ(order, (std::vector<FileChangeType>{FileChangeType::Renamed, FileChangeType::Deleted,
                                                  FileChangeType::Renamed, FileChangeType::Renamed}));
}

TEST(FileWatchingService, SubscribingUnderRecursiveAncestorReusesWatcher)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();

    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_subset_ancestor");
    const fs::path child = root / "nested";
    std::error_code ec;
    fs::create_directories(child, ec);

    {
        // Recursive watcher on the parent — covers 'nested' transitively.
        auto subParent = service.Subscribe(FilePattern(root, ".*", {}, true), [](const FileChangeEvent&) {});
        // Subscribing on the nested dir should ride the parent's watcher, not create a second one.
        auto subChild = service.Subscribe(FilePattern(child, ".*", {}, true), [](const FileChangeEvent&) {});

        const auto mid = service.GetStats();
        EXPECT_EQ(mid.TotalSubscriptions, before.TotalSubscriptions + 2);
        EXPECT_EQ(mid.TotalDirectories, before.TotalDirectories + 1)
            << "Child subscription under a recursive ancestor should reuse the ancestor's watcher";
    }

    const auto after = service.GetStats();
    EXPECT_EQ(after.TotalSubscriptions, before.TotalSubscriptions);
    EXPECT_EQ(after.TotalDirectories, before.TotalDirectories);

    fs::remove_all(root, ec);
}

TEST(FileWatchingService, ARootWithATrailingSeparatorSharesTheWatcherOfTheSameRoot)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_trailing_separator");
    {
        // Each watcher of a folder delivers every event, so two would report each change twice.
        auto plain = service.Subscribe(FilePattern(root, ".*", {}, true), [](const FileChangeEvent&) {});
        auto withSeparator =
            service.Subscribe(FilePattern(root / "", ".*", {}, true), [](const FileChangeEvent&) {});

        const auto mid = service.GetStats();
        EXPECT_EQ(mid.TotalSubscriptions, before.TotalSubscriptions + 2);
        EXPECT_EQ(mid.TotalDirectories, before.TotalDirectories + 1)
            << "the root with a trailing separator got a second watcher";
    }

    std::error_code ec;
    fs::remove_all(root, ec);
}

// Where the platform's default volume ignores letter case (Windows and macOS), a folder spelled with its ancestor in
// another case is under that ancestor, so it reuses the ancestor's recursive watcher.
TEST(FileWatchingService, MixedCaseAncestorReusesWatcherWhereTheDefaultVolumeIgnoresCase)
{
    if (kDefaultVolumeLetterCase == PathLetterCase::Kept)
        GTEST_SKIP() << "the platform's default volume tells letter cases apart, so the ancestor is another folder";
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();

    const fs::path rootUpper = TestUtils::MakeUniqueTempDirectory("GE_FileWatcher_MixedCase");
    const fs::path rootLowerChild =
        fs::path(std::string([&] {
            std::string s = rootUpper.string();
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }())) / "Nested";
    std::error_code ec;
    fs::create_directories(rootLowerChild, ec);

    {
        // Recursive parent subscription with ORIGINAL case.
        auto subParent = service.Subscribe(FilePattern(rootUpper, ".*", {}, true),
                                           [](const FileChangeEvent&) {});
        // Child subscription with LOWERCASED ancestor portion.
        // The default volume treats these as the same tree; IsStrictAncestor must agree.
        auto subChild = service.Subscribe(FilePattern(rootLowerChild, ".*", {}, true),
                                          [](const FileChangeEvent&) {});

        const auto mid = service.GetStats();
        EXPECT_EQ(mid.TotalDirectories, before.TotalDirectories + 1)
            << "Case-insensitive ancestor should still be recognized";
    }

    fs::remove_all(rootUpper, ec);
}

TEST(FileWatchingService, RecursiveParentConsolidatesExistingDescendantWatchers)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();

    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_subset_consolidate");
    const fs::path childA = root / "a";
    const fs::path childB = root / "b";
    std::error_code ec;
    fs::create_directories(childA, ec);
    fs::create_directories(childB, ec);

    {
        // Two narrow watchers first — two OS handles.
        auto subA = service.Subscribe(FilePattern(childA, ".*", {}, true), [](const FileChangeEvent&) {});
        auto subB = service.Subscribe(FilePattern(childB, ".*", {}, true), [](const FileChangeEvent&) {});

        const auto afterNarrow = service.GetStats();
        EXPECT_EQ(afterNarrow.TotalDirectories, before.TotalDirectories + 2);

        // Wide recursive watcher on the shared ancestor — should absorb both.
        auto subWide = service.Subscribe(FilePattern(root, ".*", {}, true), [](const FileChangeEvent&) {});

        const auto afterWide = service.GetStats();
        EXPECT_EQ(afterWide.TotalSubscriptions, before.TotalSubscriptions + 3);
        EXPECT_EQ(afterWide.TotalDirectories, before.TotalDirectories + 1)
            << "Recursive parent subscription should consolidate existing descendant watchers";
    }

    // All three subs out of scope — both the original narrow watchers
    // (consolidated away) and the new wide one should be gone.
    const auto after = service.GetStats();
    EXPECT_EQ(after.TotalSubscriptions, before.TotalSubscriptions);
    EXPECT_EQ(after.TotalDirectories, before.TotalDirectories);

    fs::remove_all(root, ec);
}

// Destroying the handle is what lets a subscriber free what its callback uses,
// so unsubscribing must not return while that callback runs on the watcher
// thread, and nothing may call it afterwards. The second subscription shares
// the watcher, so its events show the watcher still delivers afterwards.
TEST(FileWatchingService, UnsubscribeWaitsForTheRunningCallback)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_unsubscribe_waits");
    std::error_code ec;
    fs::create_directories(root, ec);

    std::promise<void> entered;
    std::future<void> enteredFuture = entered.get_future();
    std::promise<void> gate;
    const std::shared_future<void> gateOpen = gate.get_future().share();
    std::atomic<int> blockedCalls{0};
    std::atomic<bool> unsubscribeReturned{false};
    std::atomic<bool> calledAfterUnsubscribe{false};
    std::atomic<int> sharedCalls{0};

    auto shared = service.Subscribe(FilePattern(root, ".*", {".txt"}, true),
                                    [&sharedCalls](const FileChangeEvent&) { sharedCalls.fetch_add(1); });
    std::optional<FileWatchSubscription> blocked;
    blocked.emplace(service.Subscribe(
        FilePattern(root, ".*", {".txt"}, true),
        [&](const FileChangeEvent&) {
            if (blockedCalls.fetch_add(1) == 0)
            {
                entered.set_value();
                gateOpen.wait();
            }
            if (unsubscribeReturned.load())
                calledAfterUnsubscribe.store(true);
        }));

    ASSERT_TRUE(service.StartWatching());
    if (!RewriteUntil(root / "probe.txt", [&enteredFuture] {
            return enteredFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        }))
    {
        // A call that arrives late must not block the teardown's unsubscribe.
        gate.set_value();
        FAIL() << "no event reached the subscription, so there was no running callback to wait for";
    }

    std::promise<void> unsubscribed;
    std::future<void> unsubscribedFuture = unsubscribed.get_future();
    std::thread unsubscriber([&] {
        blocked.reset();
        unsubscribeReturned.store(true);
        unsubscribed.set_value();
    });

    EXPECT_EQ(unsubscribedFuture.wait_for(std::chrono::milliseconds(500)), std::future_status::timeout)
        << "Unsubscribe returned while the subscription's callback was still running";

    gate.set_value();
    if (unsubscribedFuture.wait_for(kEventDeadline) != std::future_status::ready)
        AbortOnDeadlock("Unsubscribe did not return after the running callback returned");
    unsubscriber.join();

    // Events keep reaching the shared watcher, and only the live subscription.
    const int blockedCallsAtUnsubscribe = blockedCalls.load();
    const int sharedCallsAtUnsubscribe = sharedCalls.load();
    EXPECT_TRUE(RewriteUntil(root / "probe.txt", [&] { return sharedCalls.load() > sharedCallsAtUnsubscribe; }))
        << "positive control: the shared watcher delivered nothing after the unsubscribe";
    EXPECT_EQ(blockedCalls.load(), blockedCallsAtUnsubscribe);
    EXPECT_FALSE(calledAfterUnsubscribe.load())
        << "the callback ran after Unsubscribe returned";

    service.StopWatching();
    fs::remove_all(root, ec);
}

// A callback may drop its own subscription. It must not wait for its own call,
// which is further up the same stack, and later events must not reach it. The
// second subscription shares the watcher, so its events show the watcher still
// delivers.
TEST(FileWatchingService, CallbackCanUnsubscribeItself)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_self_unsubscribe");
    std::error_code ec;
    fs::create_directories(root, ec);

    std::promise<void> unsubscribed;
    std::future<void> unsubscribedFuture = unsubscribed.get_future();
    std::atomic<int> selfCalls{0};
    std::atomic<int> sharedCalls{0};

    auto shared = service.Subscribe(FilePattern(root, ".*", {".txt"}, true),
                                    [&sharedCalls](const FileChangeEvent&) { sharedCalls.fetch_add(1); });
    std::optional<FileWatchSubscription> self;
    self.emplace(service.Subscribe(
        FilePattern(root, ".*", {".txt"}, true),
        [&](const FileChangeEvent&) {
            if (selfCalls.fetch_add(1) != 0)
                return;
            self.reset();
            unsubscribed.set_value();
        }));

    ASSERT_TRUE(service.StartWatching());
    RewriteUntil(root / "probe.txt", [&selfCalls] { return selfCalls.load() > 0; });
    ASSERT_GT(selfCalls.load(), 0) << "no event reached the subscription";
    if (unsubscribedFuture.wait_for(kEventDeadline) != std::future_status::ready)
        AbortOnDeadlock("a callback that unsubscribed itself never returned from Unsubscribe");

    const int sharedCallsAtUnsubscribe = sharedCalls.load();
    EXPECT_TRUE(RewriteUntil(root / "probe.txt", [&] { return sharedCalls.load() > sharedCallsAtUnsubscribe; }))
        << "positive control: the shared watcher delivered nothing after the unsubscribe";
    EXPECT_EQ(selfCalls.load(), 1) << "the callback ran after it unsubscribed itself";

    service.StopWatching();
    fs::remove_all(root, ec);
}

// Removing the last subscription on a watcher stops that watcher. From inside
// the watcher's own callback its thread cannot join itself, so the stop must
// be handed to another thread instead of terminating the process.
TEST(FileWatchingService, CallbackCanRemoveTheLastSubscriptionOnItsWatcher)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();

    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_self_remove_last");
    std::error_code ec;
    fs::create_directories(root, ec);

    std::promise<void> unsubscribed;
    std::future<void> unsubscribedFuture = unsubscribed.get_future();
    std::atomic<int> calls{0};

    std::optional<FileWatchSubscription> only;
    only.emplace(service.Subscribe(
        FilePattern(root, ".*", {".txt"}, true),
        [&](const FileChangeEvent&) {
            if (calls.fetch_add(1) != 0)
                return;
            only.reset();
            unsubscribed.set_value();
        }));
    ASSERT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 1)
        << "the subscription must be the only one on its watcher";

    ASSERT_TRUE(service.StartWatching());
    RewriteUntil(root / "probe.txt", [&calls] { return calls.load() > 0; });
    ASSERT_GT(calls.load(), 0) << "no event reached the subscription";
    if (unsubscribedFuture.wait_for(kEventDeadline) != std::future_status::ready)
        AbortOnDeadlock("a callback that removed its watcher's last subscription never returned");

    EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories)
        << "the emptied watcher is still registered";

    // Joins the watcher the callback handed off.
    service.StopWatching();
    EXPECT_EQ(calls.load(), 1);

    fs::remove_all(root, ec);
}

// Unsubscribe waits only for its own subscription's calls. The other subscription drops
// its handle in its callback and keeps running, so this unsubscribe empties the watcher.
// The service parks the emptied watcher and does not join it; StopWatching joins it.
TEST(FileWatchingService, UnsubscribeDoesNotWaitForAnotherSubscriptionsCallback)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();

    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_unsubscribe_other_running");
    std::error_code ec;
    fs::create_directories(root, ec);

    std::promise<void> entered;
    std::future<void> enteredFuture = entered.get_future();
    std::promise<void> gate;
    const std::shared_future<void> gateOpen = gate.get_future().share();
    std::atomic<int> runningCalls{0};
    std::atomic<bool> callbackReturned{false};

    std::optional<FileWatchSubscription> remaining;
    remaining.emplace(service.Subscribe(FilePattern(root, ".*", {".txt"}, true), [](const FileChangeEvent&) {}));
    std::optional<FileWatchSubscription> running;
    running.emplace(service.Subscribe(
        FilePattern(root, ".*", {".txt"}, true),
        [&](const FileChangeEvent&) {
            if (runningCalls.fetch_add(1) != 0)
                return;
            running.reset();
            entered.set_value();
            gateOpen.wait();
            callbackReturned = true;
        }));
    ASSERT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 1)
        << "both subscriptions must share one watcher";

    ASSERT_TRUE(service.StartWatching());
    if (!RewriteUntil(root / "probe.txt", [&enteredFuture] {
            return enteredFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        }))
    {
        gate.set_value();
        service.StopWatching();
        FAIL() << "no event reached the subscription, so no callback was running";
    }

    std::promise<void> unsubscribed;
    std::future<void> unsubscribedFuture = unsubscribed.get_future();
    std::thread unsubscriber([&] {
        remaining.reset();
        unsubscribed.set_value();
    });

    const bool returnedWhileOtherRuns =
        unsubscribedFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    // The gate opens after StopWatching starts, so StopWatching must wait for the callback.
    std::thread gateOpener([&gate] {
        std::this_thread::sleep_for(kGateDelay);
        gate.set_value();
    });
    if (unsubscribedFuture.wait_for(kEventDeadline) != std::future_status::ready)
        AbortOnDeadlock("Unsubscribe did not return after the other subscription's callback returned");
    unsubscriber.join();

    EXPECT_TRUE(returnedWhileOtherRuns) << "Unsubscribe waited for another subscription's running callback";
    EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories)
        << "the emptied watcher is still registered";

    // Joins the parked watcher.
    service.StopWatching();
    EXPECT_TRUE(callbackReturned.load()) << "StopWatching returned before the parked watcher's thread";
    gateOpener.join();
    EXPECT_EQ(runningCalls.load(), 1);

    fs::remove_all(root, ec);
}


TEST(FileWatchingService, StopWatchingOwnsTheWatchersItJoins)
{
    namespace fs = std::filesystem;

    FileWatchingService& service = FileWatchingService::GetInstance();
    service.StopWatching();

    const auto before = service.GetStats();

    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_filewatcher_stop_owns_join");
    const fs::path runnerDir = root / "runner";
    const fs::path leavingDir = root / "leaving";
    const fs::path spareDir = root / "spare";
    std::error_code ec;
    fs::create_directories(runnerDir, ec);
    fs::create_directories(leavingDir, ec);
    fs::create_directories(spareDir, ec);

    std::promise<void> entered;
    std::future<void> enteredFuture = entered.get_future();
    std::atomic<int> runningCalls{0};
    std::atomic<bool> stopSeen{false};
    std::atomic<bool> callbackReturned{false};

    // The runner subscribes first. With MSVC's map order, StopWatching then joins the
    // runner watcher before the leaving watcher.
    std::optional<FileWatchSubscription> leaving;
    std::optional<FileWatchSubscription> runner;
    runner.emplace(service.Subscribe(
        FilePattern(runnerDir, ".*", {".txt"}, true),
        [&](const FileChangeEvent&) {
            if (runningCalls.fetch_add(1) != 0)
                return;
            entered.set_value();
            const auto deadline = std::chrono::steady_clock::now() + kEventDeadline;
            while (service.IsWatching() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            stopSeen = !service.IsWatching();
            // During StopWatching: park the leaving watcher, let its thread return, then
            // run another unsubscribe that collects parked watchers on this thread.
            leaving.reset();
            std::this_thread::sleep_for(kGateDelay);
            {
                const FileWatchSubscription spare =
                    service.Subscribe(FilePattern(spareDir, ".*", {".txt"}, true), [](const FileChangeEvent&) {});
            }
            callbackReturned = true;
        }));
    leaving.emplace(service.Subscribe(FilePattern(leavingDir, ".*", {".txt"}, true), [](const FileChangeEvent&) {}));
    ASSERT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 2);

    ASSERT_TRUE(service.StartWatching());
    if (!RewriteUntil(runnerDir / "probe.txt", [&enteredFuture] {
            return enteredFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        }))
    {
        service.StopWatching();
        FAIL() << "no event reached the runner subscription, so no callback was running";
    }

    // Joins the runner while its callback removes the leaving watcher.
    service.StopWatching();

    EXPECT_TRUE(stopSeen.load()) << "the callback did not run during StopWatching";
    EXPECT_TRUE(callbackReturned.load()) << "StopWatching returned before the runner's callback";
    EXPECT_EQ(service.GetStats().TotalDirectories, before.TotalDirectories + 1)
        << "only the runner watcher stays registered";
    EXPECT_EQ(runningCalls.load(), 1);

    runner.reset();
    fs::remove_all(root, ec);
}
