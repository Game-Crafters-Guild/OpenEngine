// S2 of the derived-identity reconcile: offline move/rename/delete
// discrimination. Under derived (path-hash) identity a rename changes the
// GUID by construction, so healing is redirect emission, never rebinding:
// the startup scan's tail matches absentees against the unpaired files (the
// files that a scan registered without a store row) and, on a match,
// journals a redirect old→new, migrates the record's kv per-key
// copy-if-absent, and removes the ghost record —
// references heal at resolve time (AssetRegistry::ResolveGuid chases store
// redirects). Deletes stay tombstoned (no match → no redirect). Copies,
// case-only renames, safe-save replaces, and path swaps are identity-neutral
// and must emit nothing. The editor-open halves of the same matrix route
// through TryRenameAssetPath (live redirect) and TryUnregisterAssetByPath
// (tombstone); both are pinned here too.

#include <gtest/gtest.h>

#include "AssetCore/AssetIgnoreRules.h"
#include "AssetCore/SubassetDeriveKeys.h"
#include "AssetDatabase/AssetDatabasePaths.h"
#include "AssetDatabase/AssetDbCache_Sqlite.h"
#include "AssetDatabase/AssetStoreReconciler.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "AssetDatabase/IAssetDbCache.h"
#include "AssetDatabase/IAssetStore.h"
#include "AssetDatabase/RedirectChain.h"
#include "Assets/AssetRegistry.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "EarlierProjectSession.h"
#include "TestTempDir.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::AssetDatabase;

namespace
{

void WriteTextFile(const std::filesystem::path& p, const std::string& text)
{
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << p.string();
    out << text;
}

AssetSourceDesc MakeDerivedProjectDesc(const std::filesystem::path& root)
{
    const AssetDatabasePaths dbPaths = GetDefaultPathsForAssetRoot(root, {}, {});
    AssetSourceDesc desc{};
    desc.Alias = "project";
    desc.Root = root;
    desc.DerivedIdentity = true;
    desc.AuthoritativeDbFile = dbPaths.authoritativeFile;
    desc.CacheRoot = dbPaths.cacheRoot;
    desc.Priority = 100;
    return desc;
}

// One editor session over a derived mount: mount, drain the startup scan
// (whose tail runs the derived reconcile), then hand control to `body`.
// Shutdown flushes the store and writes the warm-start snapshot when a
// cache is open.
template <typename Body>
void RunDerivedSession(const std::filesystem::path& root, Body&& body)
{
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry reg;
    ASSERT_TRUE(reg.Initialize(&pool));
    ASSERT_TRUE(reg.RegisterSource(MakeDerivedProjectDesc(root)));
    reg.WaitForStartupScan();
    body(reg);
    reg.Shutdown();
}

GUID FindGuidByStorePath(const AssetRegistry::SourceEntry& entry, const std::string& canonicalRel)
{
    for (const auto& rec : entry.Store->EnumerateAssets())
    {
        if (rec.path == canonicalRel)
            return rec.guid;
    }
    return GUID::Null();
}

// The session before the one under test: it opens the SQLite cache, populates
// fingerprints, and writes the journal and the warm-start snapshot at Shutdown.
// Offline mutations then happen between it and the session under test.
void PrimeDerivedMount(const std::filesystem::path& root)
{
    TestUtils::LeaveDatabaseOfEarlierSession(MakeDerivedProjectDesc(root).AuthoritativeDbFile);
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache) << "with an existing .assetdb the SQLite cache must open";
    });
}

constexpr std::chrono::seconds kHoldTimeout{10};

// One editor session that is closed while its startup scan registers its first batch: the batch waits until Shutdown
// has stopped the scan, then writes its rows, and the scan ends without the reconcile.
void RunSessionClosedDuringItsScan(const std::filesystem::path& root)
{
    std::promise<void> batchReached;
    std::once_flag batchReachedOnce;
    std::promise<void> closing;
    const std::shared_future<void> closes = closing.get_future().share();
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry reg;
    ASSERT_TRUE(reg.Initialize(&pool));
    reg.SetBeforeBatchStoreWritesForTest([&] {
        std::call_once(batchReachedOnce, [&] { batchReached.set_value(); });
        if (closes.wait_for(kHoldTimeout) != std::future_status::ready)
            return;
        // Shutdown stops the scans before it takes their futures.
        const auto deadline = std::chrono::steady_clock::now() + kHoldTimeout;
        while (reg.IsStartupScanRunning(kAssetSourceAliasProject) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
    });
    EXPECT_TRUE(reg.RegisterSource(MakeDerivedProjectDesc(root)));
    EXPECT_EQ(batchReached.get_future().wait_for(kHoldTimeout), std::future_status::ready)
        << "the startup scan registered no file";
    EXPECT_TRUE(reg.ProjectSourcePinned()->StartupScanIncomplete.load()) << "a scan that runs counts as complete";
    closing.set_value();
    reg.Shutdown();
}

// One editor session whose startup scan fails before it registers a file. A change of the session makes its close write
// a new snapshot. `takeResult` runs between the end of the scan and the close.
void RunSessionWhoseScanFails(const std::filesystem::path& root, const std::function<void(AssetRegistry&)>& takeResult)
{
    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry reg;
    ASSERT_TRUE(reg.Initialize(&pool));
    reg.SetBeforeBatchStoreWritesForTest([] { throw std::runtime_error("the test stops the scan with an error"); });
    ASSERT_TRUE(reg.RegisterSource(MakeDerivedProjectDesc(root)));
    const auto deadline = std::chrono::steady_clock::now() + kHoldTimeout;
    while (reg.IsStartupScanRunning(kAssetSourceAliasProject) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_FALSE(reg.IsStartupScanRunning(kAssetSourceAliasProject)) << "the close would stop the scan";
    reg.ProjectSourcePinned()->StoreDirty.store(true);
    takeResult(reg);
    reg.Shutdown();
}

// What a stopped start must leave for the tests to show anything: a row for the new path, and no redirect yet.
void ExpectStoppedStartWroteTheRow(const std::filesystem::path& root, const std::string& newRel, const GUID& oldGuid)
{
    AssetStore_TextJsonl store(nullptr);
    ASSERT_TRUE(store.LoadFromFile(root / "AssetDatabase.assetdb", nullptr));
    EXPECT_TRUE(store.LookupGuidByPath(newRel).has_value()) << "the stopped start wrote no row for the new path";
    EXPECT_FALSE(store.ResolveRedirect(oldGuid).has_value()) << "the scan was not stopped before its reconcile";
}

// The GUID that the saved database has for `rel`; null when it has no row.
GUID GuidInSavedStore(const std::filesystem::path& root, const std::string& rel)
{
    AssetStore_TextJsonl store(nullptr);
    EXPECT_TRUE(store.LoadFromFile(root / "AssetDatabase.assetdb", nullptr));
    return store.LookupGuidByPath(rel).value_or(GUID::Null());
}

} // namespace

// ---------------------------------------------------------------------------
// Editor-closed matrix (offline mutation between sessions)
// ---------------------------------------------------------------------------

// The user-facing acceptance case: a referenced asset file is moved while
// nothing runs; the next startup emits a journaled redirect old->new,
// migrates the record's kv, removes the ghost record, and resolves
// references to the new identity — including after yet another restart
// (the redirect is journaled, not session state).
TEST(AssetDbDerivedRedirect, OfflineRenameHealsWithRedirectAndRemovesGhost)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_rename");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    WriteTextFile(root / "sub" / "keep.txt", "keeper content");

    GUID oldGuid = GUID::Null();
    GUID keepGuid = GUID::Null();

    // Session 1: persist the journal and author kv on a's record.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        oldGuid = FindGuidByStorePath(*pinned, "sub/a.txt");
        keepGuid = FindGuidByStorePath(*pinned, "sub/keep.txt");
        ASSERT_FALSE(oldGuid.IsNull());
        ASSERT_FALSE(keepGuid.IsNull());
        ASSERT_TRUE(pinned->Store->SetKeyValue(oldGuid, "importer_setting", "custom", nullptr));
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    // Session 2: cache + fingerprints + snapshot.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    // Offline move: cross-directory rename (fs::rename keeps the OS file id,
    // so the tier-1 matcher must bind it).
    fs::create_directories(root / "other", ec);
    fs::rename(root / "sub" / "a.txt", root / "other" / "a_moved.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    GUID newGuid = GUID::Null();

    // Session 3: the scan tail heals.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);

        newGuid = FindGuidByStorePath(*pinned, "other/a_moved.txt");
        ASSERT_FALSE(newGuid.IsNull()) << "moved file was not registered under its new path";
        ASSERT_NE(newGuid, oldGuid) << "derived identity must change with the path";

        // Redirect landed and the resolve seam chases it.
        const auto target = pinned->Store->ResolveRedirect(oldGuid);
        ASSERT_TRUE(target.has_value()) << "no redirect was emitted for the offline rename";
        EXPECT_EQ(*target, newGuid);
        EXPECT_EQ(reg.ResolveGuid(oldGuid), newGuid)
            << "a reference holding the old GUID does not resolve to the new identity";

        // kv migrated onto the new record.
        std::string v;
        EXPECT_TRUE(pinned->Store->TryGetKeyValue(newGuid, "importer_setting", v));
        EXPECT_EQ(v, "custom");

        // Ghost record removed from the journal; the stale resident entry
        // dropped from the raw in-memory maps...
        AssetRecord ghost{};
        EXPECT_FALSE(pinned->Store->TryGetAsset(oldGuid, ghost))
            << "healed ghost record still present in the store";
        EXPECT_FALSE(reg.IsAssetRegistered(oldGuid))
            << "healed ghost still resident in the in-memory registry";
        // ...while the redirect-aware metadata seam resolves the OLD guid to
        // the NEW identity (Unreal-style: references keep working).
        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(oldGuid, md))
            << "old-GUID metadata lookup does not resolve through the redirect";
        EXPECT_EQ(md.Guid, newGuid);
        EXPECT_TRUE(reg.TryGetAssetMetadata(newGuid, md));

        // The heal is identity movement: it must dirty the store so the
        // journal persists it.
        EXPECT_TRUE(pinned->StoreDirty.load(std::memory_order_relaxed))
            << "heal did not mark the store dirty — the redirect would never flush";

        // Control: the untouched sibling is unaffected.
        AssetRecord keepRec{};
        ASSERT_TRUE(pinned->Cache->TryGetAsset(keepGuid, keepRec));
        EXPECT_FALSE(keepRec.missing);
        EXPECT_TRUE(pinned->Store->ResolveRedirect(keepGuid) == std::nullopt);
    });

    // Session 4: the heal survives a restart — journaled, not session state.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        const auto target = pinned->Store->ResolveRedirect(oldGuid);
        ASSERT_TRUE(target.has_value()) << "redirect did not persist across sessions";
        EXPECT_EQ(*target, newGuid);
        EXPECT_EQ(reg.ResolveGuid(oldGuid), newGuid);
        AssetRecord ghost{};
        EXPECT_FALSE(pinned->Store->TryGetAsset(oldGuid, ghost));
    });

    fs::remove_all(root, ec);
}

// The start after the rename is closed before its scan ends. Its scan has already written the row of the new path,
// so no later scan reports that path as new; the next start must pair it all the same.
TEST(AssetDbDerivedRedirect, AnOfflineRenameSurvivesAStartClosedDuringItsScan)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_rename_stopped");
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    WriteTextFile(root / "sub" / "keep.txt", "keeper content");
    PrimeDerivedMount(root);
    GUID oldGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        oldGuid = FindGuidByStorePath(*reg.ProjectSourcePinned(), "sub/a.txt");
        ASSERT_FALSE(oldGuid.IsNull());
    });

    fs::create_directories(root / "other", ec);
    fs::rename(root / "sub" / "a.txt", root / "other" / "a_moved.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    RunSessionClosedDuringItsScan(root);
    ExpectStoppedStartWroteTheRow(root, "other/a_moved.txt", oldGuid);

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const auto pinned = reg.ProjectSourcePinned();
        const GUID newGuid = FindGuidByStorePath(*pinned, "other/a_moved.txt");
        ASSERT_FALSE(newGuid.IsNull());
        EXPECT_EQ(reg.ResolveGuid(oldGuid), newGuid) << "a reference to the renamed file is lost for good";
        EXPECT_TRUE(pinned->Cache->EnumerateUnpairedFiles().empty()) << "the next start compares the file again";
    });

    fs::remove_all(root, ec);
}

// The scan of the start after the rename fails. Each file left in the old folder has a row, so a list of folder times
// would hide from the next start that one is gone. A wait or the tick can take the result before the close does.
TEST(AssetDbDerivedRedirect, AnOfflineRenameSurvivesAStartWhoseScanFails)
{
    namespace fs = std::filesystem;
    const std::array<std::pair<const char*, std::function<void(AssetRegistry&)>>, 3> takers{{
        {"the close", [](AssetRegistry&) {}},
        {"a wait", [](AssetRegistry& reg) { reg.WaitForStartupScan(); }},
        {"the tick", [](AssetRegistry& reg) { reg.TickPersistence(); }},
    }};
    for (const auto& [taker, takeResult] : takers)
    {
        SCOPED_TRACE(std::string("the result is taken by ") + taker);
        const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_rename_failed");
        std::error_code ec;
        fs::remove_all(root, ec);
        WriteTextFile(root / "sub" / "a.txt", "alpha content");
        WriteTextFile(root / "sub" / "keep.txt", "keeper content");
        PrimeDerivedMount(root);
        GUID oldGuid = GUID::Null();
        RunDerivedSession(root, [&](AssetRegistry& reg) {
            oldGuid = FindGuidByStorePath(*reg.ProjectSourcePinned(), "sub/a.txt");
            ASSERT_FALSE(oldGuid.IsNull());
        });

        fs::create_directories(root / "other", ec);
        fs::rename(root / "sub" / "a.txt", root / "other" / "a_moved.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        // The close takes a folder time as proof only when it is older than the step of the file clock.
        fs::last_write_time(root / "sub", fs::last_write_time(root / "sub") - std::chrono::minutes(1));
        RunSessionWhoseScanFails(root, takeResult);

        RunDerivedSession(root, [&](AssetRegistry& reg) {
            const auto pinned = reg.ProjectSourcePinned();
            EXPECT_TRUE(pinned->SnapshotDirMtimeByPath.empty()) << "the close of the failed start proved folders";
            const GUID newGuid = FindGuidByStorePath(*pinned, "other/a_moved.txt");
            ASSERT_FALSE(newGuid.IsNull());
            EXPECT_EQ(reg.ResolveGuid(oldGuid), newGuid) << "a reference to the renamed file is lost for good";
        });

        fs::remove_all(root, ec);
    }
}

// The file is renamed again before the next start. Its first new path has a row and no file, with the same
// fingerprint as the row of the old path: the reconcile must pair the three in their order, not find two absentees.
TEST(AssetDbDerivedRedirect, TwoOfflineRenamesSurviveAStartClosedBetweenThem)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_two_renames_stopped");
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    WriteTextFile(root / "sub" / "keep.txt", "keeper content");
    PrimeDerivedMount(root);
    GUID oldGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        oldGuid = FindGuidByStorePath(*reg.ProjectSourcePinned(), "sub/a.txt");
        ASSERT_FALSE(oldGuid.IsNull());
    });

    fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    RunSessionClosedDuringItsScan(root);
    ExpectStoppedStartWroteTheRow(root, "sub/b.txt", oldGuid);
    fs::rename(root / "sub" / "b.txt", root / "sub" / "c.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const auto pinned = reg.ProjectSourcePinned();
        const GUID newGuid = FindGuidByStorePath(*pinned, "sub/c.txt");
        ASSERT_FALSE(newGuid.IsNull());
        EXPECT_EQ(reg.ResolveGuid(oldGuid), newGuid) << "a reference to the first path is lost for good";
        EXPECT_TRUE(FindGuidByStorePath(*pinned, "sub/b.txt").IsNull()) << "the path between the two is still an asset";
    });

    fs::remove_all(root, ec);
}

// Each stopped start leaves a row for a path that the next rename takes away. The files of three starts have one
// fingerprint, and each old path leads to the last one.
TEST(AssetDbDerivedRedirect, ThreeOfflineRenamesSurviveTwoStartsClosedBetweenThem)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_three_renames_stopped");
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    PrimeDerivedMount(root);
    fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    RunSessionClosedDuringItsScan(root);
    fs::rename(root / "sub" / "b.txt", root / "sub" / "c.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    RunSessionClosedDuringItsScan(root);
    const std::array<GUID, 3> old{GuidInSavedStore(root, "sub/a.txt"), GuidInSavedStore(root, "sub/b.txt"),
                                  GuidInSavedStore(root, "sub/c.txt")};
    ASSERT_EQ(std::ranges::count(old, GUID::Null()), 0) << "a stopped start wrote no row for its path";
    fs::rename(root / "sub" / "c.txt", root / "sub" / "d.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const GUID last = FindGuidByStorePath(*reg.ProjectSourcePinned(), "sub/d.txt");
        ASSERT_FALSE(last.IsNull());
        for (const GUID& guid : old)
            EXPECT_EQ(reg.ResolveGuid(guid), last) << "a reference to an earlier path is lost for good";
    });

    fs::remove_all(root, ec);
}

// The row of the second stopped start is younger than the row of the path that the file has again.
TEST(AssetDbDerivedRedirect, AFileThatGetsBackThePathOfAStoppedStartKeepsItsReferences)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_path_again_stopped");
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    PrimeDerivedMount(root);
    fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    RunSessionClosedDuringItsScan(root);
    fs::rename(root / "sub" / "b.txt", root / "sub" / "c.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    RunSessionClosedDuringItsScan(root);
    const GUID a = GuidInSavedStore(root, "sub/a.txt");
    const GUID b = GuidInSavedStore(root, "sub/b.txt");
    const GUID c = GuidInSavedStore(root, "sub/c.txt");
    ASSERT_FALSE(a.IsNull() || b.IsNull() || c.IsNull()) << "a stopped start wrote no row for its path";
    fs::rename(root / "sub" / "c.txt", root / "sub" / "b.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        EXPECT_EQ(reg.ResolveGuid(a), b) << "a reference to the first path is lost for good";
        EXPECT_EQ(reg.ResolveGuid(c), b);
        EXPECT_EQ(reg.ResolveGuid(b), b);
    });

    fs::remove_all(root, ec);
}

// The content of the two files is the same, so only the file id tells which one is which after the rename of their
// folder. The rows of the stopped start are gone files too, and must not take each other.
TEST(AssetDbDerivedRedirect, TwoEqualFilesOfAStoppedStartKeepTheirOwnNames)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_twins_stopped");
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteTextFile(root / "sub" / "keep.txt", "keeper content");
    PrimeDerivedMount(root);
    WriteTextFile(root / "pack" / "a.txt", "one content");
    WriteTextFile(root / "pack" / "b.txt", "one content");
    RunSessionClosedDuringItsScan(root);
    const GUID a = GuidInSavedStore(root, "pack/a.txt");
    const GUID b = GuidInSavedStore(root, "pack/b.txt");
    ASSERT_FALSE(a.IsNull() || b.IsNull()) << "the stopped start wrote no row for the new files";
    fs::rename(root / "pack", root / "set", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const auto pinned = reg.ProjectSourcePinned();
        EXPECT_EQ(reg.ResolveGuid(a), FindGuidByStorePath(*pinned, "set/a.txt"));
        EXPECT_EQ(reg.ResolveGuid(b), FindGuidByStorePath(*pinned, "set/b.txt"));
    });

    fs::remove_all(root, ec);
}

// Two files that one scan registered were there together, so neither is a rename of the other.
TEST(AssetDbDerivedRedirect, TwoDeletedTwinsOfAStoppedStartStayApart)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_deleted_twins_stopped");
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteTextFile(root / "sub" / "keep.txt", "keeper content");
    PrimeDerivedMount(root);
    WriteTextFile(root / "pack" / "a.txt", "one content");
    WriteTextFile(root / "pack" / "b.txt", "one content");
    RunSessionClosedDuringItsScan(root);
    const GUID a = GuidInSavedStore(root, "pack/a.txt");
    const GUID b = GuidInSavedStore(root, "pack/b.txt");
    ASSERT_FALSE(a.IsNull() || b.IsNull()) << "the stopped start wrote no row for the new files";
    fs::remove_all(root / "pack", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        EXPECT_EQ(reg.ResolveGuid(a), a);
        EXPECT_EQ(reg.ResolveGuid(b), b);
    });

    fs::remove_all(root, ec);
}

// The copy is gone and has the content of the old row. The renamed file was edited, so only its file id finds that row.
TEST(AssetDbDerivedRedirect, ADeletedCopyOfAStoppedStartTakesNoRenamedFile)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_copy_stopped");
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    PrimeDerivedMount(root);
    WriteTextFile(root / "pack" / "copy.txt", "alpha content");
    RunSessionClosedDuringItsScan(root);
    ASSERT_FALSE(GuidInSavedStore(root, "pack/copy.txt").IsNull()) << "the stopped start wrote no row for the copy";
    const GUID oldGuid = GuidInSavedStore(root, "sub/a.txt");
    ASSERT_FALSE(oldGuid.IsNull());
    ASSERT_TRUE(fs::remove(root / "pack" / "copy.txt", ec)) << ec.message();
    fs::rename(root / "sub" / "a.txt", root / "sub" / "new_name.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    WriteTextFile(root / "sub" / "new_name.txt", "alpha content, edited after the rename");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const GUID newGuid = FindGuidByStorePath(*reg.ProjectSourcePinned(), "sub/new_name.txt");
        ASSERT_FALSE(newGuid.IsNull());
        EXPECT_EQ(reg.ResolveGuid(oldGuid), newGuid) << "the deleted copy took the row of the renamed file";
    });

    fs::remove_all(root, ec);
}

// A reconcile compares a new file once. A file that a complete start knows beside its twin is not a rename of that
// twin, so the later delete of the twin gives no redirect.
TEST(AssetDbDerivedRedirect, AFileThatWasComparedOnceTakesNoLaterAbsentee)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_compared_once");
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    PrimeDerivedMount(root);

    WriteTextFile(root / "sub" / "twin.txt", "alpha content");
    GUID deleted = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        deleted = FindGuidByStorePath(*reg.ProjectSourcePinned(), "sub/a.txt");
        ASSERT_FALSE(deleted.IsNull());
    });

    ASSERT_TRUE(fs::remove(root / "sub" / "a.txt", ec)) << ec.message();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        EXPECT_FALSE(reg.ProjectSourcePinned()->Store->ResolveRedirect(deleted).has_value())
            << "a deleted file became a rename of its twin";
    });

    fs::remove_all(root, ec);
}

// Offline delete: no rename target exists, so the record stays a tombstone —
// cache-flagged missing, journal record intact, no redirect. Pins that the
// matcher never invents a redirect for a genuine delete.
TEST(AssetDbDerivedRedirect, OfflineDeleteStaysTombstonedWithoutRedirect)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_delete");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    WriteTextFile(root / "sub" / "keep.txt", "keeper content");

    PrimeDerivedMount(root);

    fs::remove(root / "sub" / "a.txt", ec);

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);

        const GUID ghostGuid = FindGuidByStorePath(*pinned, "sub/a.txt");
        ASSERT_FALSE(ghostGuid.IsNull()) << "tombstone record vanished from the store";

        // Tombstoned: cache-flagged missing, journal record intact.
        AssetRecord cacheRec{};
        ASSERT_TRUE(pinned->Cache->TryGetAsset(ghostGuid, cacheRec));
        EXPECT_TRUE(cacheRec.missing);

        // No redirect; the GUID resolves to itself (the tombstone), never
        // silently to another identity.
        EXPECT_TRUE(pinned->Store->ResolveRedirect(ghostGuid) == std::nullopt)
            << "a delete must not emit a redirect";
        EXPECT_EQ(reg.ResolveGuid(ghostGuid), ghostGuid);

        // The tombstone's identity + metadata remain resolvable in-memory
        // this session (loaded at mount; the resting missing flag is in the
        // cache), and GetMissingAssets reads BOTH residences, so a derived
        // ghost surfaces from the cache exactly as a stored one surfaces from
        // the journal. Supersedes the S1-era assertion that pinned the
        // opposite as a known gap.
        AssetMetadata md{};
        EXPECT_TRUE(reg.TryGetAssetMetadata(ghostGuid, md));
        const auto missingList = reg.GetMissingAssets();
        const bool surfaced =
            std::any_of(missingList.begin(), missingList.end(),
                        [&](const auto& mi) { return mi.guid == ghostGuid; });
        EXPECT_TRUE(surfaced)
            << "derived ghost not surfaced by GetMissingAssets — the cache residence is unread";

        // Positive control: the surviving file must NOT surface, so the
        // assertion above cannot pass by listing everything.
        const GUID keepGuid = FindGuidByStorePath(*pinned, "sub/keep.txt");
        ASSERT_FALSE(keepGuid.IsNull());
        EXPECT_FALSE(std::any_of(missingList.begin(), missingList.end(),
                                 [&](const auto& mi) { return mi.guid == keepGuid; }))
            << "a present file surfaced as missing";
    });

    fs::remove_all(root, ec);
}

// Rename + edit within the same folder: the OS file id is destroyed
// (delete + fresh write, as a git pull does) and the content hash no longer
// matches the cached fingerprint, so the per-(dir, ext) 1:1 uniqueness tier is
// the only one that fires — and co-location is not evidence.
//
// The pairing is recorded as an advisory cache suggestion and NOTHING else
// happens: no redirect, no kv migration, no ghost removal. The absentee's
// outcome is byte-for-byte the no-match outcome — it stays a tombstone.
TEST(AssetDbDerivedRedirect, OfflineRenameWithEditSuggestsAndLeavesTombstone)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_renameedit");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    WriteTextFile(root / "sub" / "keep.png", "not a real png");

    GUID oldGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        oldGuid = FindGuidByStorePath(*pinned, "sub/a.txt");
        ASSERT_FALSE(oldGuid.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    // Offline: new name, edited content, old file gone. Same dir, same ext,
    // exactly one missing and one new .txt in sub/.
    WriteTextFile(root / "sub" / "a_renamed.txt", "alpha content EDITED with extra bytes");
    fs::remove(root / "sub" / "a.txt", ec);

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);

        const GUID newGuid = FindGuidByStorePath(*pinned, "sub/a_renamed.txt");
        ASSERT_FALSE(newGuid.IsNull());

        // No identity movement on dir+ext evidence.
        EXPECT_FALSE(pinned->Store->ResolveRedirect(oldGuid).has_value())
            << "dir-ext uniqueness must not emit a redirect";
        EXPECT_EQ(reg.ResolveGuid(oldGuid), oldGuid);

        // The tombstone survives, at its own path, missing-marked in the cache.
        AssetRecord ghost{};
        ASSERT_TRUE(pinned->Store->TryGetAsset(oldGuid, ghost))
            << "the ghost record must survive — no heal, no removal";
        EXPECT_EQ(ghost.path, "sub/a.txt");
        AssetRecord cachedGhost{};
        ASSERT_TRUE(pinned->Cache->TryGetAsset(oldGuid, cachedGhost));
        EXPECT_TRUE(cachedGhost.missing);

        // The guess is durable, and it names both sides plus its evidence tier.
        const auto suggestions = pinned->Cache->EnumerateRenameSuggestions();
        ASSERT_EQ(suggestions.size(), 1u);
        EXPECT_EQ(suggestions[0].MissingGuid, oldGuid);
        EXPECT_EQ(suggestions[0].MissingPath, "sub/a.txt");
        EXPECT_EQ(suggestions[0].CandidateGuid, newGuid);
        EXPECT_EQ(suggestions[0].CandidatePath, "sub/a_renamed.txt");
        EXPECT_EQ(suggestions[0].EvidenceTier, kRenameEvidenceTierDirExt);
    });

    fs::remove_all(root, ec);
}

// The suggestion is cache-resident by design. It survives reopening the cache,
// and losing the cache degrades to the no-match outcome — never to a heal.
//
// Cache loss does NOT resurrect the pairing: every tier, this one included,
// indexes an absentee only when the cache still holds its fingerprint (see the
// matcher's `TryGetFileFingerprint` guard), and an absentee's file is gone, so
// nothing can re-fingerprint it. That is a property of the whole matcher, not
// of the demotion, and it fails safe: the record stays a tombstone.
TEST(AssetDbDerivedRedirect, RenameSuggestionSurvivesReopenAndCacheLossFailsSafe)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_suggestroundtrip");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");

    GUID oldGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        oldGuid = FindGuidByStorePath(*pinned, "sub/a.txt");
        ASSERT_FALSE(oldGuid.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        ASSERT_TRUE(reg.ProjectSourcePinned()->Cache);
    });

    WriteTextFile(root / "sub" / "a_renamed.txt", "alpha content EDITED with extra bytes");
    fs::remove(root / "sub" / "a.txt", ec);

    // Session that detects the pairing.
    IAssetDbCache::RenameSuggestion recorded{};
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const auto suggestions = reg.ProjectSourcePinned()->Cache->EnumerateRenameSuggestions();
        ASSERT_EQ(suggestions.size(), 1u);
        recorded = suggestions[0];
        EXPECT_EQ(recorded.MissingGuid, oldGuid);
    });

    // Reopen: the row is on disk, not session state. Nothing new is detected
    // this session (the absentee already carries its suggestion), so what
    // comes back is the persisted row.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const auto suggestions = reg.ProjectSourcePinned()->Cache->EnumerateRenameSuggestions();
        ASSERT_EQ(suggestions.size(), 1u);
        EXPECT_EQ(suggestions[0].MissingGuid, recorded.MissingGuid);
        EXPECT_EQ(suggestions[0].MissingPath, recorded.MissingPath);
        EXPECT_EQ(suggestions[0].CandidateGuid, recorded.CandidateGuid);
        EXPECT_EQ(suggestions[0].CandidatePath, recorded.CandidatePath);
        EXPECT_EQ(suggestions[0].EvidenceTier, recorded.EvidenceTier);
    });

    // Delete the cache — the "always safe to delete" contract.
    const AssetDatabasePaths dbPaths = GetDefaultPathsForAssetRoot(root, {}, {});
    ASSERT_TRUE(fs::exists(dbPaths.sqliteCacheFile)) << dbPaths.sqliteCacheFile.string();
    fs::remove(dbPaths.sqliteCacheFile, ec);
    ASSERT_FALSE(fs::exists(dbPaths.sqliteCacheFile));

    // What the absentee must NOT do after the loss is heal. Two mounts, so the
    // second one sees a cache that has had a full session to repopulate.
    RunDerivedSession(root, [](AssetRegistry&) {});
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);
        EXPECT_FALSE(pinned->Store->ResolveRedirect(oldGuid).has_value())
            << "cache loss must never upgrade a suggestion into a heal";
        AssetRecord ghost{};
        EXPECT_TRUE(pinned->Store->TryGetAsset(oldGuid, ghost));
        EXPECT_TRUE(pinned->Cache->EnumerateRenameSuggestions().empty())
            << "an absentee the cache never fingerprinted is invisible to every tier";
        // The mechanism behind that, pinned so the claim above can be
        // falsified: the absentee's file is gone, so nothing re-fingerprints
        // it, and the matcher indexes only fingerprinted absentees.
        IAssetDbCache::FileFingerprint fp{};
        EXPECT_FALSE(pinned->Cache->TryGetFileFingerprint(oldGuid, fp));
    });

    fs::remove_all(root, ec);
}

// A copy is NOT a move: the original is still present, no record goes
// missing, and no redirect may be emitted for either identity.
TEST(AssetDbDerivedRedirect, OfflineCopyDoesNotRedirect)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_copy");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");

    GUID origGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        origGuid = FindGuidByStorePath(*pinned, "sub/a.txt");
        ASSERT_FALSE(origGuid.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    fs::copy_file(root / "sub" / "a.txt", root / "sub" / "a_copy.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);

        // Both files registered under distinct identities; nothing missing,
        // nothing redirected.
        const GUID copyGuid = FindGuidByStorePath(*pinned, "sub/a_copy.txt");
        ASSERT_FALSE(copyGuid.IsNull());
        EXPECT_NE(copyGuid, origGuid);
        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/a.txt"), origGuid);

        EXPECT_TRUE(pinned->Store->EnumerateRedirects().empty())
            << "a duplicate-content copy emitted a redirect";
        AssetRecord rec{};
        ASSERT_TRUE(pinned->Cache->TryGetAsset(origGuid, rec));
        EXPECT_FALSE(rec.missing);
        EXPECT_EQ(reg.ResolveGuid(origGuid), origGuid);
        EXPECT_EQ(reg.ResolveGuid(copyGuid), copyGuid);
    });

    fs::remove_all(root, ec);
}

#ifdef _WIN32
// Case-only rename on a case-insensitive filesystem: the derive key
// casefolds, so the GUID is unchanged — identity-neutral, no ghost, no
// redirect.
TEST(AssetDbDerivedRedirect, OfflineCaseOnlyRenameKeepsIdentity)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_caseonly");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "asset.txt", "alpha content");

    GUID guid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        guid = FindGuidByStorePath(*pinned, "sub/asset.txt");
        ASSERT_FALSE(guid.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    fs::rename(root / "sub" / "asset.txt", root / "sub" / "ASSET.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);

        // The GUID comes from the path without its letters' case, so the row keeps it. The row was the bare key, so it
        // takes the new letters.
        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/ASSET.txt"), guid)
            << "case-only rename minted a new identity or dropped the record";
        EXPECT_EQ(reg.GetAssetGUID(root / "sub" / "ASSET.txt"), guid)
            << "new-cased path does not resolve to the original identity";
        EXPECT_TRUE(pinned->Store->EnumerateRedirects().empty())
            << "case-only rename emitted a redirect";
        AssetRecord rec{};
        ASSERT_TRUE(pinned->Cache->TryGetAsset(guid, rec));
        EXPECT_FALSE(rec.missing) << "case-only rename ghost-marked the record";
        AssetMetadata md{};
        EXPECT_TRUE(reg.TryGetAssetMetadata(guid, md));
    });

    fs::remove_all(root, ec);
}
#endif // _WIN32

// Replace-style safe-save performed offline (write temp, rename over the
// target): the destination path keeps its identity — content replacement,
// not identity movement.
TEST(AssetDbDerivedRedirect, OfflineSafeSaveReplaceKeepsDestinationIdentity)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_safesave");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content v1");

    GUID guid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        guid = FindGuidByStorePath(*pinned, "sub/a.txt");
        ASSERT_FALSE(guid.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    // Offline safe-save: temp file renamed over the destination.
    WriteTextFile(root / "sub" / "a.txt.saving", "alpha content v2 - replaced bytes");
    fs::rename(root / "sub" / "a.txt.saving", root / "sub" / "a.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);

        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/a.txt"), guid)
            << "safe-save replace changed the destination's identity";
        EXPECT_TRUE(pinned->Store->EnumerateRedirects().empty())
            << "safe-save replace emitted a redirect";
        AssetRecord rec{};
        ASSERT_TRUE(pinned->Cache->TryGetAsset(guid, rec));
        EXPECT_FALSE(rec.missing);
    });

    fs::remove_all(root, ec);
}

// Swapping two paths offline: under derived identity the path IS the
// identity, so a swap is a content edit of both paths — no records go
// missing, no redirects are emitted, both GUIDs stay bound to their paths.
// This matches the editor-open behaviour (replace-style renames keep the
// destination's identity).
TEST(AssetDbDerivedRedirect, OfflineSwapKeepsPathIdentities)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_swap");
    const fs::path hidden = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_swap_tmp");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::remove_all(hidden, ec);
    fs::create_directories(root, ec);
    fs::create_directories(hidden, ec);
    WriteTextFile(root / "sub" / "f1.txt", "content of file one");
    WriteTextFile(root / "sub" / "f2.txt", "content of file TWO (different length)");

    GUID guid1 = GUID::Null();
    GUID guid2 = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        guid1 = FindGuidByStorePath(*pinned, "sub/f1.txt");
        guid2 = FindGuidByStorePath(*pinned, "sub/f2.txt");
        ASSERT_FALSE(guid1.IsNull());
        ASSERT_FALSE(guid2.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    // Offline swap via a temp outside the mount.
    fs::rename(root / "sub" / "f1.txt", hidden / "swap.tmp", ec);
    ASSERT_FALSE(ec) << ec.message();
    fs::rename(root / "sub" / "f2.txt", root / "sub" / "f1.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    fs::rename(hidden / "swap.tmp", root / "sub" / "f2.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);

        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/f1.txt"), guid1);
        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/f2.txt"), guid2);
        EXPECT_TRUE(pinned->Store->EnumerateRedirects().empty())
            << "a path swap emitted redirects";
        AssetRecord rec{};
        ASSERT_TRUE(pinned->Cache->TryGetAsset(guid1, rec));
        EXPECT_FALSE(rec.missing);
        ASSERT_TRUE(pinned->Cache->TryGetAsset(guid2, rec));
        EXPECT_FALSE(rec.missing);
    });

    fs::remove_all(root, ec);
    fs::remove_all(hidden, ec);
}

// Interrupted heal: the redirect committed but the ghost record's removal was
// lost (the heal's last step). The next startup's completion sweep must
// finish the removal — and must not require the rename target to reappear as
// a scan candidate (it has been a registered record since the heal).
TEST(AssetDbDerivedRedirect, InterruptedHealIsCompletedNextSession)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_interrupted");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "c.txt", "charlie content");

    GUID oldGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        oldGuid = FindGuidByStorePath(*pinned, "sub/c.txt");
        ASSERT_FALSE(oldGuid.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    fs::rename(root / "sub" / "c.txt", root / "sub" / "c_moved.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    GUID newGuid = GUID::Null();

    // Session 3: normal heal, then reconstruct the interrupted state —
    // redirect present, ghost record present, file absent — exactly what a
    // crash between the redirect flush and the removal flush leaves behind.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        newGuid = FindGuidByStorePath(*pinned, "sub/c_moved.txt");
        ASSERT_FALSE(newGuid.IsNull());
        const auto target = pinned->Store->ResolveRedirect(oldGuid);
        ASSERT_TRUE(target.has_value());
        ASSERT_EQ(*target, newGuid);

        AssetRecord ghost{};
        ghost.guid = oldGuid;
        ghost.path = "sub/c.txt";
        ghost.type = AssetType::Unknown;
        ASSERT_TRUE(pinned->Store->UpsertAsset(ghost, nullptr));
        ASSERT_TRUE(reg.SaveToFile({}));
    });

    // A crash never writes the shutdown snapshot; drop it so the dir-mtime
    // gate cannot vouch for the manufactured ghost's directory.
    const AssetDatabasePaths dbPaths = GetDefaultPathsForAssetRoot(root, {}, {});
    fs::remove(dbPaths.cacheRoot / "watcher.snapshot.bin", ec);

    // Session 4: the completion sweep finishes the removal.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);

        AssetRecord ghost{};
        EXPECT_FALSE(pinned->Store->TryGetAsset(oldGuid, ghost))
            << "completion sweep did not remove the interrupted heal's ghost record";
        const auto target = pinned->Store->ResolveRedirect(oldGuid);
        ASSERT_TRUE(target.has_value()) << "completion sweep dropped the redirect";
        EXPECT_EQ(*target, newGuid);
        EXPECT_EQ(reg.ResolveGuid(oldGuid), newGuid);
        EXPECT_FALSE(reg.IsAssetRegistered(oldGuid))
            << "completed ghost still resident in the in-memory registry";
        // The redirect-aware metadata seam resolves the old GUID forward.
        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(oldGuid, md))
            << "old-GUID metadata lookup does not resolve through the redirect";
        EXPECT_EQ(md.Guid, newGuid);
    });

    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// Editor-open matrix (watcher-routed live paths)
// ---------------------------------------------------------------------------

// The watcher routes rename events through TryRenameAssetPath
// (AssetManager::HandleFileChange). For a derived mount that call must
// append the old->new-derived redirect live, and the next session must
// converge on {new record + redirect} once the file re-registers.
TEST(AssetDbDerivedRedirect, WatcherRenameEmitsRedirectAndConverges)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_liverename");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");

    GUID oldGuid = GUID::Null();
    GUID redirectTarget = GUID::Null();

    // Live session: rename on disk, then the watcher's registry route.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        oldGuid = reg.GetAssetGUID(root / "sub" / "a.txt");
        ASSERT_FALSE(oldGuid.IsNull());

        fs::rename(root / "sub" / "a.txt", root / "sub" / "renamed.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "a.txt", root / "sub" / "renamed.txt"));

        // The live redirect landed in the store and the resolve seam chases
        // it, while the in-memory registry keeps the old GUID attached to
        // the new path for this session (no consumer churn).
        const auto target = pinned->Store->ResolveRedirect(oldGuid);
        ASSERT_TRUE(target.has_value())
            << "TryRenameAssetPath did not append a redirect for the derived mount";
        redirectTarget = *target;
        EXPECT_NE(redirectTarget, oldGuid);
        EXPECT_EQ(reg.ResolveGuid(oldGuid), redirectTarget);
        EXPECT_EQ(reg.GetAssetGUID(root / "sub" / "renamed.txt"), oldGuid);
        ASSERT_TRUE(reg.SaveToFile({}));
    });

    // Offline edit so the next scan re-registers the file (a byte appended
    // breaks snapshot-currency) — that re-registration is what displaces the
    // live-rename's {old GUID, new path} store row.
    WriteTextFile(root / "sub" / "renamed.txt", "alpha content plus an edit");

    // Next session: the new path re-derives its own GUID, which must equal
    // the redirect's target; the old record is displaced by the store's
    // path-conflict override; references still heal.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);

        const GUID newGuid = reg.GetAssetGUID(root / "sub" / "renamed.txt");
        EXPECT_EQ(newGuid, redirectTarget)
            << "re-derived GUID does not match the live redirect's target";
        EXPECT_EQ(reg.ResolveGuid(oldGuid), redirectTarget);
        AssetRecord ghost{};
        EXPECT_FALSE(pinned->Store->TryGetAsset(oldGuid, ghost))
            << "the live-rename's old-GUID row survived re-registration";
        EXPECT_TRUE(pinned->Store->EnumerateRedirects().size() == 1)
            << "expected exactly the one live redirect";
    });

    fs::remove_all(root, ec);
}

// Rename-kept identity heal: a live rename keeps the renamed asset's session
// GUID attached to its NEW path, so the first registration of the OLD path —
// the next `Create > Material` minting the same default stem — derives that
// same GUID and used to be refused as a derive collision, leaving the new
// asset identity-dead. The registrar must instead migrate the renamed asset
// onto its own path-derived GUID and register the new file normally: both
// assets healthy, distinct GUIDs, the rename redirect retired (the old GUID
// speaks for itself again).
TEST(AssetDbDerivedRedirect, RegisteringTheOldPathAfterALiveRenameHealsTheKeptIdentity)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_rename_heal");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        const GUID pathDerived = reg.GetAssetGUID(root / "sub" / "a.txt");
        ASSERT_FALSE(pathDerived.IsNull());

        fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "a.txt", root / "sub" / "b.txt"));

        // A remap through the E5 seam must reach the manager's callback.
        GUID remapOld = GUID::Null();
        GUID remapNew = GUID::Null();
        reg.SetGuidRemapCallback(
            [&](const GUID& oldGuid, const GUID& newGuid, const std::filesystem::path&) {
                remapOld = oldGuid;
                remapNew = newGuid;
            });

        // A new file takes the old path.
        WriteTextFile(root / "sub" / "a.txt", "a fresh, unrelated asset");
        ASSERT_TRUE(reg.RegisterAsset(root / "sub" / "a.txt"))
            << "derive-collision refusal: the rename-kept identity was not released";

        // The registrant owns the identity its path derives; the renamed
        // asset owns its own path-derived GUID. Distinct, both resolvable.
        const GUID registrantGuid = reg.GetAssetGUID(root / "sub" / "a.txt");
        const GUID renamedGuid = reg.GetAssetGUID(root / "sub" / "b.txt");
        EXPECT_EQ(registrantGuid, pathDerived);
        ASSERT_FALSE(renamedGuid.IsNull());
        EXPECT_NE(renamedGuid, registrantGuid);

        AssetMetadata registrantMd{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(registrantGuid, registrantMd));
        EXPECT_EQ(registrantMd.Path.OnDisk().filename(), fs::path("a.txt"));
        AssetMetadata renamedMd{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(renamedGuid, renamedMd));
        EXPECT_EQ(renamedMd.Path.OnDisk().filename(), fs::path("b.txt"));

        // The manager was told to re-key its maps.
        EXPECT_EQ(remapOld, pathDerived);
        EXPECT_EQ(remapNew, renamedGuid);

        // Store rows follow: each GUID's record names its own path, and the
        // rename redirect is retired — the re-registered GUID would otherwise
        // be permanently shadowed by it.
        AssetRecord row{};
        ASSERT_TRUE(pinned->Store->TryGetAsset(registrantGuid, row));
        EXPECT_EQ(row.path, "sub/a.txt");
        ASSERT_TRUE(pinned->Store->TryGetAsset(renamedGuid, row));
        EXPECT_EQ(row.path, "sub/b.txt");
        EXPECT_FALSE(pinned->Store->ResolveRedirect(pathDerived).has_value())
            << "the rename redirect must retire when its source GUID re-registers";
    });

    fs::remove_all(root, ec);
}

// The live editor's version of the heal scenario: after the rename, the
// WATCHER re-registers the renamed path WITH its source alias, and that
// overload's reassign already migrates the renamed asset onto its
// path-derived GUID — recording the S10c session alias
// {old-derived → new-derived}. The old path's re-registration then finds its
// derived GUID reachable only through that alias, which a real registration
// shadows by design: the derive-collision guard must read primary occupancy
// and register normally. (Alias-chased occupancy refused this exact shape in
// the editor — every watcher retry re-logged the corruption error and the
// created asset stayed identity-dead — while the alias-free variant above
// stayed green.)
TEST(AssetDbDerivedRedirect, RegisteringTheOldPathAfterTheWatcherReassignedTheRenamedPath)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_rename_reassign");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const GUID pathDerived = reg.GetAssetGUID(root / "sub" / "a.txt");
        ASSERT_FALSE(pathDerived.IsNull());

        fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "a.txt", root / "sub" / "b.txt"));

        // Watcher leg: the aliased re-registration of the NEW path reassigns
        // the renamed asset onto its own path-derived GUID and leaves the
        // session alias behind.
        ASSERT_TRUE(reg.RegisterAsset(root / "sub" / "b.txt", "project"));
        const GUID renamedGuid = reg.GetAssetGUID(root / "sub" / "b.txt");
        ASSERT_FALSE(renamedGuid.IsNull());
        EXPECT_NE(renamedGuid, pathDerived);

        // A new file takes the old path: its derived GUID is alias-only now,
        // so registration must shadow the alias, not refuse.
        WriteTextFile(root / "sub" / "a.txt", "a fresh, unrelated asset");
        ASSERT_TRUE(reg.RegisterAsset(root / "sub" / "a.txt"))
            << "an alias-only GUID was mistaken for an occupied one";
        EXPECT_EQ(reg.GetAssetGUID(root / "sub" / "a.txt"), pathDerived);
        EXPECT_EQ(reg.GetAssetGUID(root / "sub" / "b.txt"), renamedGuid);

        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(pathDerived, md));
        EXPECT_EQ(md.Path.OnDisk().filename(), fs::path("a.txt"));
        ASSERT_TRUE(reg.TryGetAssetMetadata(renamedGuid, md));
        EXPECT_EQ(md.Path.OnDisk().filename(), fs::path("b.txt"));
    });

    fs::remove_all(root, ec);
}

TEST(AssetDbDerivedRedirect, AClaimOfARenamedAssetKeepsItsImportSettings)
{
    namespace fs = std::filesystem;
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_derived_claim_settings"));
    WriteTextFile(root.Path() / "a.txt", "alpha content");
    const fs::path renamed = root.Path() / "b.txt";
    const auto tagsOf = [&renamed](const AssetRegistry& reg)
    {
        std::string tags;
        return reg.TryGetMetaValue(renamed, "tags", tags) ? tags : std::string("none");
    };

    GUID firstGuid;
    RunDerivedSession(root.Path(), [&](AssetRegistry& reg) {
        firstGuid = reg.GetAssetGUID(root.Path() / "a.txt");
        ASSERT_TRUE(reg.SetMetaValue(root.Path() / "a.txt", "tags", "stone"));
        fs::rename(root.Path() / "a.txt", renamed);
        ASSERT_TRUE(reg.TryRenameAssetPath(root.Path() / "a.txt", renamed));
        ASSERT_TRUE(reg.RegisterAsset(renamed, "project"));
        ASSERT_NE(reg.GetAssetGUID(renamed), firstGuid) << "the claim did not move the record";
        EXPECT_EQ(tagsOf(reg), "stone");
    });
    RunDerivedSession(root.Path(), [&](AssetRegistry& reg) {
        EXPECT_EQ(tagsOf(reg), "stone") << "the settings are not in the asset database";
        EXPECT_EQ(reg.ResolveGuid(firstGuid), reg.GetAssetGUID(renamed));
    });
}

// The references of the material are read before the claims, and its file names the old GUID until the fix-up.
TEST(AssetDbDerivedRedirect, AClaimKeepsTheReferencesToAnAssetAndFromIt)
{
    namespace fs = std::filesystem;
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_derived_claim_referrer"));
    const fs::path original = root.Path() / "a.txt";
    const fs::path material = root.Path() / "user.material";
    WriteTextFile(original, "alpha content");
    PrimeDerivedMount(root.Path());
    RunDerivedSession(root.Path(), [&](AssetRegistry& reg) {
        const auto renameAndClaim = [&reg](const fs::path& from, const fs::path& to)
        {
            fs::rename(from, to);
            EXPECT_TRUE(reg.TryRenameAssetPath(from, to));
            EXPECT_TRUE(reg.RegisterAsset(to, "project"));
            return reg.GetAssetGUID(to);
        };
        const GUID texture = reg.GetAssetGUID(original);
        WriteTextFile(material, "{\"tex\":\"" + texture.ToString() + "\"}");
        ASSERT_TRUE(reg.RegisterAsset(material));
        const GUID user = reg.GetAssetGUID(material);
        ASSERT_EQ(reg.RefreshDependencies(user).size(), 1u);

        const GUID claimedTexture = renameAndClaim(original, root.Path() / "b.txt");
        ASSERT_NE(claimedTexture, texture) << "the claim did not move the record";
        EXPECT_EQ(reg.ResolveGuid(texture), claimedTexture);
        EXPECT_EQ(reg.GetDependencies(user), std::vector<GUID>{texture})
            << "an export leaves the texture of the material out";

        const fs::path renamedMaterial = root.Path() / "other.material";
        const GUID claimedUser = renameAndClaim(material, renamedMaterial);
        ASSERT_NE(claimedUser, user) << "the claim did not move the record";
        EXPECT_EQ(reg.GetDependents(texture), std::vector<GUID>{claimedUser});
        EXPECT_EQ(reg.GetDependencies(claimedUser), std::vector<GUID>{texture});

        EXPECT_EQ(reg.FixUpRedirects(), 1u);
        std::ifstream in(renamedMaterial, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        EXPECT_NE(text.find(claimedTexture.ToString()), std::string::npos)
            << "the redirect is gone, and the material still names the old GUID: " << text;
    });
}

// A scene names a material by the GUID that it had before a rename. An export asks with that GUID.
TEST(AssetDbDerivedRedirect, TheOldGuidOfAnAssetGivesWhatTheAssetNames)
{
    namespace fs = std::filesystem;
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_derived_old_guid_edges"));
    const fs::path texture = root.Path() / "a.txt";
    const fs::path material = root.Path() / "user.material";
    const fs::path renamed = root.Path() / "other.material";
    WriteTextFile(texture, "alpha content");
    PrimeDerivedMount(root.Path());
    GUID oldGuid;
    std::vector<GUID> named;
    RunDerivedSession(root.Path(), [&](AssetRegistry& reg) {
        named = {reg.GetAssetGUID(texture)};
        WriteTextFile(material, "{\"tex\":\"" + named.front().ToString() + "\"}");
        ASSERT_TRUE(reg.RegisterAsset(material));
        oldGuid = reg.GetAssetGUID(material);
        ASSERT_EQ(reg.RefreshDependencies(oldGuid), named);
        fs::rename(material, renamed);
        ASSERT_TRUE(reg.TryRenameAssetPath(material, renamed));
        ASSERT_TRUE(reg.RegisterAsset(renamed, "project"));
        ASSERT_NE(reg.GetAssetGUID(renamed), oldGuid) << "the claim did not move the record";
        EXPECT_EQ(reg.GetDependencies(oldGuid), named);
    });
    RunDerivedSession(root.Path(), [&](AssetRegistry& reg) {
        EXPECT_EQ(reg.RefreshDependencies(oldGuid), named) << "after a restart";
        EXPECT_EQ(reg.GetDependencies(oldGuid), named) << "after a restart";
    });
}

// The session alias an aliased re-registration leaves behind is consulted
// only after a primary probe misses, so the new file at the old path shadows
// it. Shadowed is not retired: once that file is gone the alias would answer
// old-GUID lookups with the renamed asset — a deleted NewSurface.material
// resolving to Rock.material. A registration retires the alias for good.
TEST(AssetDbDerivedRedirect, RegisteringAnAliasedGuidRetiresTheAliasForGood)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_alias_retire");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const GUID pathDerived = reg.GetAssetGUID(root / "sub" / "a.txt");
        ASSERT_FALSE(pathDerived.IsNull());

        fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "a.txt", root / "sub" / "b.txt"));
        ASSERT_TRUE(reg.RegisterAsset(root / "sub" / "b.txt", "project"));
        const GUID renamedGuid = reg.GetAssetGUID(root / "sub" / "b.txt");
        ASSERT_NE(renamedGuid, pathDerived);
        EXPECT_EQ(reg.ResolveSessionAlias(pathDerived), renamedGuid)
            << "until the old path is claimed again, the old GUID follows the renamed asset";

        WriteTextFile(root / "sub" / "a.txt", "a fresh, unrelated asset");
        ASSERT_TRUE(reg.RegisterAsset(root / "sub" / "a.txt"));
        EXPECT_EQ(reg.ResolveSessionAlias(pathDerived), pathDerived);

        ASSERT_TRUE(reg.TryUnregisterAssetByPath(root / "sub" / "a.txt"));
        EXPECT_EQ(reg.ResolveSessionAlias(pathDerived), pathDerived);
        AssetMetadata md{};
        EXPECT_FALSE(reg.TryGetAssetMetadata(pathDerived, md))
            << "a retired alias must not resurface as " << md.Path.OnDisk().string();
        ASSERT_TRUE(reg.TryGetAssetMetadata(renamedGuid, md));
        EXPECT_EQ(md.Path.OnDisk().filename(), fs::path("b.txt"));
    });

    fs::remove_all(root, ec);
}

#ifdef _WIN32
// Case-only rename through the live path: the new path derives the SAME
// GUID (the derive key casefolds), so no redirect may be recorded.
TEST(AssetDbDerivedRedirect, WatcherCaseOnlyRenameEmitsNoRedirect)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_livecase");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "asset.txt", "alpha content");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        const GUID guid = reg.GetAssetGUID(root / "sub" / "asset.txt");
        ASSERT_FALSE(guid.IsNull());

        fs::rename(root / "sub" / "asset.txt", root / "sub" / "ASSET.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "asset.txt", root / "sub" / "ASSET.txt"));

        EXPECT_EQ(reg.GetAssetGUID(root / "sub" / "ASSET.txt"), guid);
        EXPECT_TRUE(pinned->Store->EnumerateRedirects().empty())
            << "case-only live rename recorded a redirect";
    });

    fs::remove_all(root, ec);
}
#endif // _WIN32

// A file registered one at a time (an editor action that writes it) and a file
// renamed through the live path are named as the caller's path spells them, as
// the scan names a file from its scanned path; the case-folded form is the map
// key only.
TEST(AssetDbDerivedRedirect, RegisteredAndRenamedAssetsKeepTheirFileNameCase)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_name_case");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        WriteTextFile(root / "sub" / "Particle Stack.txt", "alpha content");
        ASSERT_TRUE(reg.RegisterAsset(root / "sub" / "Particle Stack.txt"));
        AssetMetadata registered{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(reg.GetAssetGUID(root / "sub" / "Particle Stack.txt"), registered));
        EXPECT_EQ(registered.Name, "Particle Stack");

        fs::rename(root / "sub" / "Particle Stack.txt", root / "sub" / "Smoke Stack.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "Particle Stack.txt", root / "sub" / "Smoke Stack.txt"));
        AssetMetadata renamed{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(reg.GetAssetGUID(root / "sub" / "Smoke Stack.txt"), renamed));
        EXPECT_EQ(renamed.Name, "Smoke Stack");
    });

    fs::remove_all(root, ec);
}

// After a rename and a restart the row of a file still has the GUID from before the rename, and so has the material
// that names it. The deletion of the material leaves the file its row.
TEST(AssetDbDerivedRedirect, ADeletedMaterialLeavesARenamedFileItsImportSettings)
{
    namespace fs = std::filesystem;
    const TestUtils::ScopedTempDir root(TestUtils::MakeUniqueTempDirectory("ge_derived_deleted_user"));
    const fs::path texture = root.Path() / "a.txt";
    const fs::path renamed = root.Path() / "b.txt";
    const fs::path material = root.Path() / "user.material";
    WriteTextFile(texture, "alpha content");
    PrimeDerivedMount(root.Path());
    RunDerivedSession(root.Path(), [&](AssetRegistry& reg) {
        ASSERT_TRUE(reg.SetMetaValue(texture, "tags", "stone"));
        WriteTextFile(material, "{\"tex\":\"" + reg.GetAssetGUID(texture).ToString() + "\"}");
        ASSERT_TRUE(reg.RegisterAsset(material));
        fs::rename(texture, renamed);
        ASSERT_TRUE(reg.TryRenameAssetPath(texture, renamed));
    });
    RunDerivedSession(root.Path(), [&](AssetRegistry& reg) {
        ASSERT_EQ(reg.RefreshDependencies(reg.GetAssetGUID(material)).size(), 1u);
        fs::remove(material);
        ASSERT_TRUE(reg.TryUnregisterAssetByPath(material));
        std::string setting;
        EXPECT_TRUE(reg.TryGetMetaValue(renamed, "tags", setting) && setting == "stone") << setting;
    });
    RunDerivedSession(root.Path(), [&](AssetRegistry& reg) {
        std::string setting;
        EXPECT_TRUE(reg.TryGetMetaValue(renamed, "tags", setting) && setting == "stone") << "after a restart";
    });
}

// The spelling survives restarts: the store record keeps it (the folded form is
// derived at comparison, never stored), and a warm start, whose scan skips
// files that match the snapshot, names the asset from the stored record.
TEST(AssetDbDerivedRedirect, RegisteredAssetKeepsItsNameCaseAcrossWarmStarts)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_name_case_restart");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    const fs::path file = root / "sub" / "Particle Stack.txt";

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        WriteTextFile(file, "alpha content");
        ASSERT_TRUE(reg.RegisterAsset(file));
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    for (int session = 2; session <= 3; ++session)
    {
        RunDerivedSession(root, [&](AssetRegistry& reg) {
            AssetMetadata md{};
            ASSERT_TRUE(reg.TryGetAssetMetadata(reg.GetAssetGUID(file), md)) << "session " << session;
            EXPECT_EQ(md.Name, "Particle Stack") << "session " << session;
            auto pinned = reg.ProjectSourcePinned();
            ASSERT_TRUE(pinned && pinned->Store);
            AssetRecord row{};
            ASSERT_TRUE(pinned->Store->TryGetAsset(md.Guid, row));
            EXPECT_EQ(row.path, "sub/Particle Stack.txt") << "session " << session;
            ASSERT_TRUE(reg.SaveToFile({}));
        });
    }

    fs::remove_all(root, ec);
}

// The watcher routes delete events through TryUnregisterAssetByPath. A
// referenced asset must tombstone (record kept, flag set) so references
// resolve to a known identity, never silently to nothing; an unreferenced
// asset is removed outright (AggressiveTombstoneCleanup) — nothing
// referenced it, so nothing dangles.
//
// WHERE the flag rests follows the mount's identity scheme, per the design's
// §5-A residence rule: "the journal holds identity and user-authored metadata
// only — guid, path, type, kv. Per-machine observations about disk —
// existence/missing, fingerprints, missing-since — live in the derived SQLite
// cache." A live delete is such an observation, so on a derived mount the
// journaled record stays missing=false and the .assetdb bytes do not move;
// the tombstone lands in the cache, exactly where the offline reconcile pass
// puts it. Supersedes this test's pre-unification assertion that the delete
// journaled the flag.
TEST(AssetDbDerivedRedirect, WatcherDeleteTombstonesReferencedAsset)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_livedelete");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "target.txt", "referenced content");
    WriteTextFile(root / "sub" / "referrer.txt", "refers to target");
    WriteTextFile(root / "sub" / "orphan.txt", "nobody references this");

    PrimeDerivedMount(root);

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);

        const GUID targetGuid = FindGuidByStorePath(*pinned, "sub/target.txt");
        const GUID referrerGuid = FindGuidByStorePath(*pinned, "sub/referrer.txt");
        const GUID orphanGuid = FindGuidByStorePath(*pinned, "sub/orphan.txt");
        ASSERT_FALSE(targetGuid.IsNull());
        ASSERT_FALSE(referrerGuid.IsNull());
        ASSERT_FALSE(orphanGuid.IsNull());

        // A live dependent forces the tombstone branch.
        ASSERT_TRUE(pinned->Cache->ReplaceDependencies(
            referrerGuid, std::vector<GUID>{targetGuid}, nullptr));

        // Referenced delete: tombstone.
        fs::remove(root / "sub" / "target.txt", ec);
        ASSERT_TRUE(reg.TryUnregisterAssetByPath(root / "sub" / "target.txt"));

        AssetRecord rec{};
        ASSERT_TRUE(pinned->Store->TryGetAsset(targetGuid, rec))
            << "referenced delete removed the record instead of tombstoning";
        EXPECT_FALSE(rec.missing)
            << "live delete wrote a per-machine disk observation into the git-shared journal";
        AssetRecord cacheRec{};
        ASSERT_TRUE(pinned->Cache->TryGetAsset(targetGuid, cacheRec))
            << "live delete left no cache row for the tombstone";
        EXPECT_TRUE(cacheRec.missing) << "tombstone is not flagged missing in the derived cache";
        EXPECT_EQ(reg.ResolveGuid(targetGuid), targetGuid) << "a delete must not redirect";
        AssetMetadata md{};
        EXPECT_FALSE(reg.TryGetAssetMetadata(targetGuid, md))
            << "deleted asset still resident in the in-memory registry";
        const auto missingList = reg.GetMissingAssets();
        EXPECT_TRUE(std::any_of(missingList.begin(), missingList.end(),
                                [&](const auto& mi) { return mi.guid == targetGuid; }))
            << "live tombstone not surfaced by GetMissingAssets";

        // Unreferenced delete: removed outright.
        fs::remove(root / "sub" / "orphan.txt", ec);
        ASSERT_TRUE(reg.TryUnregisterAssetByPath(root / "sub" / "orphan.txt"));
        EXPECT_FALSE(pinned->Store->TryGetAsset(orphanGuid, rec))
            << "unreferenced delete kept a record (AggressiveTombstoneCleanup expected removal)";
    });

    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// Live-rename residue vs the completion sweep
//
// TryRenameAssetPath leaves {record old-guid @ new-path} + redirect
// old->new-derived until the next re-registration displaces the record. The
// completion sweep must not mistake that residue for an interrupted heal:
// the redirect's target has no record, whereas a genuine interrupted heal's
// target record always precedes its redirect into any flushed journal state.
// ---------------------------------------------------------------------------

namespace
{

// Runs the shared residue choreography: prime the mount, live-rename
// sub/a.txt -> sub/b.txt inside a session, and return the original GUID with
// the live redirect's target. On return the journal holds the residue state
// {record oldGuid @ sub/b.txt} + redirect oldGuid->outLiveTarget.
void MakeLiveRenameResidue(const std::filesystem::path& root, GUID& outOldGuid, GUID& outLiveTarget)
{
    namespace fs = std::filesystem;
    WriteTextFile(root / "sub" / "a.txt", "alpha content");
    PrimeDerivedMount(root);

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        outOldGuid = reg.GetAssetGUID(root / "sub" / "a.txt");
        ASSERT_FALSE(outOldGuid.IsNull());

        std::error_code ec;
        fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "a.txt", root / "sub" / "b.txt"));

        const auto target = pinned->Store->ResolveRedirect(outOldGuid);
        ASSERT_TRUE(target.has_value());
        outLiveTarget = *target;

        // Residue precondition: the redirect's target has no record.
        AssetRecord rec{};
        ASSERT_FALSE(pinned->Store->TryGetAsset(outLiveTarget, rec))
            << "live-rename residue no longer recordless — the sweep discriminator "
               "and these tests need re-deriving";
        ASSERT_TRUE(reg.SaveToFile({}));
    });
}

} // namespace

// Residue + offline delete of the renamed file: the sweep must NOT treat the
// residue redirect as an interrupted heal — destroying the record would make
// references to the old GUID resolve to nothing. The record survives as the
// tombstone.
TEST(AssetDbDerivedRedirect, LiveRenameResidueThenOfflineDeleteKeepsTombstone)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_residue_del");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    GUID oldGuid = GUID::Null();
    GUID liveTarget = GUID::Null();
    MakeLiveRenameResidue(root, oldGuid, liveTarget);

    // Offline delete of the renamed file while the residue is still in the
    // journal.
    fs::remove(root / "sub" / "b.txt", ec);

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store && pinned->Cache);

        // The tombstone record survives the sweep.
        AssetRecord rec{};
        ASSERT_TRUE(pinned->Store->TryGetAsset(oldGuid, rec))
            << "completion sweep destroyed a tombstone whose redirect target has no record";
        AssetRecord cacheRec{};
        ASSERT_TRUE(pinned->Cache->TryGetAsset(oldGuid, cacheRec));
        EXPECT_TRUE(cacheRec.missing) << "ghost not cache-marked missing";

        // The residue redirect itself is deliberately kept: stale-redirect
        // clearing (#965) fires only when the chased target has a live
        // record, and this redirect's target is recordless — it is the only
        // forward path for old-GUID references once the file re-registers.
        const auto target = pinned->Store->ResolveRedirect(oldGuid);
        ASSERT_TRUE(target.has_value());
        EXPECT_EQ(*target, liveTarget);
        AssetRecord targetRec{};
        EXPECT_FALSE(pinned->Store->TryGetAsset(liveTarget, targetRec));
    });

    fs::remove_all(root, ec);
}

// Residue + offline re-rename of the renamed file: the sweep must leave the
// absentee for the tier matcher, which heals it to the file's real new
// identity — the redirect is overwritten old->final and the ghost record is
// removed by the heal itself.
TEST(AssetDbDerivedRedirect, LiveRenameResidueThenOfflineRenameHealsThroughResidue)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_s2_residue_ren");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    GUID oldGuid = GUID::Null();
    GUID liveTarget = GUID::Null();
    MakeLiveRenameResidue(root, oldGuid, liveTarget);

    // Offline rename of the already-live-renamed file (fs::rename keeps the
    // OS file id, so tier 1 must bind the ghost to the final path).
    fs::rename(root / "sub" / "b.txt", root / "sub" / "c.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);

        const GUID finalGuid = FindGuidByStorePath(*pinned, "sub/c.txt");
        ASSERT_FALSE(finalGuid.IsNull());
        ASSERT_NE(finalGuid, liveTarget);

        // Healed through the residue: the redirect now points at the real
        // final identity, and the ghost record is gone.
        const auto target = pinned->Store->ResolveRedirect(oldGuid);
        ASSERT_TRUE(target.has_value())
            << "heal dropped the redirect instead of overwriting it";
        EXPECT_EQ(*target, finalGuid)
            << "sweep consumed the absentee before the matcher could heal it";
        EXPECT_EQ(reg.ResolveGuid(oldGuid), finalGuid);
        AssetRecord ghost{};
        EXPECT_FALSE(pinned->Store->TryGetAsset(oldGuid, ghost));
    });

    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// Stale-redirect clearing on re-registration (#965)
//
// A file recreated at a redirected-from path re-registers the redirect's
// source GUID; the redirect-aware lookups prefer the chased target whenever
// the target record is live, so without clearing, the recreated file is
// permanently shadowed. Clearing fires in two places: at registration commit
// (registry helper — covers scan batch, watcher, and sync registration) and
// in the derived reconcile's startup sweep (covers residue journals whose
// files are snapshot-current and never re-upsert). Both use the same
// discriminator as the completion sweep: remove only when the chain-final
// target has a live record; recordless-target redirects (live-rename
// residue, derived→stable identity) are load-bearing and kept.
// ---------------------------------------------------------------------------

// (a) The core defect: rename a→b heals to redirect A→B; a.txt is later
// recreated offline. Its registration must clear A→B — the old GUID resolves
// to the LIVE recreated file, not the rename target — and the clearing is
// journaled (persists across a reload).
TEST(AssetDbDerivedRedirect, RecreateAtRenamedAwayPathClearsRedirect)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_965_recreate");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");

    GUID oldGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        oldGuid = FindGuidByStorePath(*pinned, "sub/a.txt");
        ASSERT_FALSE(oldGuid.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    GUID newGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        newGuid = FindGuidByStorePath(*pinned, "sub/b.txt");
        ASSERT_FALSE(newGuid.IsNull());
        const auto target = pinned->Store->ResolveRedirect(oldGuid);
        ASSERT_TRUE(target.has_value()) << "precondition: the offline rename must heal";
        ASSERT_EQ(*target, newGuid);
    });

    // The path speaks for itself again.
    WriteTextFile(root / "sub" / "a.txt", "alpha content reborn");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);

        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/a.txt"), oldGuid)
            << "recreated file did not re-register under its derived GUID";
        EXPECT_TRUE(pinned->Store->ResolveRedirect(oldGuid) == std::nullopt)
            << "stale redirect survived the source GUID's re-registration";
        EXPECT_EQ(reg.ResolveGuid(oldGuid), oldGuid);

        // The recreated file is NOT shadowed by the rename target.
        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(oldGuid, md));
        EXPECT_EQ(md.Guid, oldGuid)
            << "recreated file is shadowed by the rename target's record";
        EXPECT_EQ(md.Path.OnDisk().filename().string(), "a.txt");

        // The rename target itself is untouched.
        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/b.txt"), newGuid);
        ASSERT_TRUE(reg.TryGetAssetMetadata(newGuid, md));
        EXPECT_EQ(md.Guid, newGuid);

        // The removal is identity movement and must reach the journal.
        EXPECT_TRUE(pinned->StoreDirty.load(std::memory_order_relaxed))
            << "redirect removal did not mark the store dirty";
    });

    // Journaled, not session state.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        EXPECT_TRUE(pinned->Store->ResolveRedirect(oldGuid) == std::nullopt)
            << "stale-redirect removal did not persist across a reload";
        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/a.txt"), oldGuid);
        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/b.txt"), newGuid);
        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(oldGuid, md));
        EXPECT_EQ(md.Guid, oldGuid);
    });

    fs::remove_all(root, ec);
}

// (b) Chain semantics: c→a→b leaves C→A and A→B. Recreating a.txt removes
// A's outgoing hop and RETARGETS the incoming one — C→A becomes C→B — so the
// reborn file at a.txt never inherits references that were following a rename.
//
// A rename keeps its direction: with C renamed to A and A renamed to B, the
// references to C and to A resolve to B. A new file at A's path takes back the
// references to A only; those to C stay on B.
TEST(AssetDbDerivedRedirect, RedirectChainRetargetsPastResurrectedSource)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_965_chain");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "c.txt", "gamma content");

    GUID guidC = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        guidC = FindGuidByStorePath(*pinned, "sub/c.txt");
        ASSERT_FALSE(guidC.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    // Hop 1: c.txt -> a.txt heals C→A.
    fs::rename(root / "sub" / "c.txt", root / "sub" / "a.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    GUID guidA = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        guidA = FindGuidByStorePath(*pinned, "sub/a.txt");
        ASSERT_FALSE(guidA.IsNull());
        const auto target = pinned->Store->ResolveRedirect(guidC);
        ASSERT_TRUE(target.has_value()) << "precondition: hop 1 must heal";
        ASSERT_EQ(*target, guidA);
    });

    // Hop 2: a.txt -> b.txt heals A→B; C now resolves transitively to B.
    fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
    ASSERT_FALSE(ec) << ec.message();
    GUID guidB = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        guidB = FindGuidByStorePath(*pinned, "sub/b.txt");
        ASSERT_FALSE(guidB.IsNull());
        const auto target = pinned->Store->ResolveRedirect(guidA);
        ASSERT_TRUE(target.has_value()) << "precondition: hop 2 must heal";
        ASSERT_EQ(*target, guidB);
        EXPECT_EQ(reg.ResolveGuid(guidC), guidB);
    });

    // Resurrect a.txt: A→B goes, C→A is retargeted to C→B.
    WriteTextFile(root / "sub" / "a.txt", "alpha reborn in the chain");
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);

        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/a.txt"), guidA);
        EXPECT_TRUE(pinned->Store->ResolveRedirect(guidA) == std::nullopt)
            << "A's stale outgoing hop survived its re-registration";
        const auto cTarget = pinned->Store->ResolveRedirect(guidC);
        ASSERT_TRUE(cTarget.has_value())
            << "removing A's hop must not remove C's incoming hop";
        EXPECT_EQ(*cTarget, guidB)
            << "C's hop was not retargeted; the reborn a.txt captured C's references";

        EXPECT_EQ(reg.ResolveGuid(guidC), guidB)
            << "the rename direction did not survive A's rebirth";
        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(guidC, md))
            << "old-GUID metadata lookup broke when the chain target came alive";
        EXPECT_EQ(md.Guid, guidB);
        EXPECT_EQ(md.Path.OnDisk().filename().string(), "b.txt");

        // The reborn file speaks for itself — it just does not speak for C.
        EXPECT_EQ(reg.ResolveGuid(guidA), guidA);
        ASSERT_TRUE(reg.TryGetAssetMetadata(guidA, md));
        EXPECT_EQ(md.Guid, guidA);
        EXPECT_EQ(md.Path.OnDisk().filename().string(), "a.txt");

        // b.txt keeps its own identity and record.
        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/b.txt"), guidB);
        ASSERT_TRUE(reg.TryGetAssetMetadata(guidB, md));
        EXPECT_EQ(md.Guid, guidB);
    });

    // The retarget is journaled, not session state.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        const auto cTarget = pinned->Store->ResolveRedirect(guidC);
        ASSERT_TRUE(cTarget.has_value()) << "C's hop vanished across a reload";
        EXPECT_EQ(*cTarget, guidB) << "the retarget did not persist across a reload";
        EXPECT_EQ(reg.ResolveGuid(guidC), guidB);
    });

    fs::remove_all(root, ec);
}

// (c) The live watcher variant: the recreation happens mid-session (the
// watcher's Created funnel is RegisterAsset), after the startup sweep already
// ran — the registration-commit helper must clear the redirect immediately.
TEST(AssetDbDerivedRedirect, LiveRecreateViaWatcherPathClearsRedirectImmediately)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_965_live");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "alpha content");

    GUID oldGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        oldGuid = FindGuidByStorePath(*pinned, "sub/a.txt");
        ASSERT_FALSE(oldGuid.IsNull());
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    fs::rename(root / "sub" / "a.txt", root / "sub" / "b.txt", ec);
    ASSERT_FALSE(ec) << ec.message();

    GUID newGuid = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        newGuid = FindGuidByStorePath(*pinned, "sub/b.txt");
        ASSERT_FALSE(newGuid.IsNull());
        ASSERT_TRUE(pinned->Store->ResolveRedirect(oldGuid).has_value())
            << "precondition: the offline rename must heal";
    });

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        ASSERT_TRUE(pinned->Store->ResolveRedirect(oldGuid).has_value())
            << "precondition: redirect must still be present at session start";

        // Mid-session recreation through the watcher's registration funnel.
        WriteTextFile(root / "sub" / "a.txt", "alpha content live reborn");
        ASSERT_TRUE(reg.RegisterAsset(root / "sub" / "a.txt"));

        EXPECT_EQ(reg.GetAssetGUID(root / "sub" / "a.txt"), oldGuid);
        EXPECT_TRUE(pinned->Store->ResolveRedirect(oldGuid) == std::nullopt)
            << "live re-registration did not clear the stale redirect";
        EXPECT_EQ(reg.ResolveGuid(oldGuid), oldGuid);
        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(oldGuid, md));
        EXPECT_EQ(md.Guid, oldGuid)
            << "recreated file is shadowed until the next restart";
        EXPECT_EQ(md.Path.OnDisk().filename().string(), "a.txt");
        ASSERT_TRUE(reg.SaveToFile({}));
    });

    // Persisted.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        EXPECT_TRUE(pinned->Store->ResolveRedirect(oldGuid) == std::nullopt);
        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/a.txt"), oldGuid);
        EXPECT_EQ(FindGuidByStorePath(*pinned, "sub/b.txt"), newGuid);
    });

    fs::remove_all(root, ec);
}

// A derived→stable identity redirect has a LIVE source and a recordless
// target by construction (the stable GUID lands in scenes; only the redirect
// knows it). Re-registering the source file must NOT clear it — the
// target-record-exists discriminator is what protects this class.
TEST(AssetDbDerivedRedirect, StableIdentityRedirectSurvivesSourceReregistration)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_965_stable");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "zone.txt", "payload v1");

    const GUID stable = GUID::Generate();
    GUID derived = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        derived = FindGuidByStorePath(*pinned, "sub/zone.txt");
        ASSERT_FALSE(derived.IsNull());
        ASSERT_TRUE(reg.AddRedirect(derived, stable));
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned);
        ASSERT_TRUE(pinned->Cache);
    });

    // Offline edit forces a genuine re-registration of the source GUID next
    // session (snapshot-currency broken).
    WriteTextFile(root / "sub" / "zone.txt", "payload v2 — edited offline");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);

        const auto target = pinned->Store->ResolveRedirect(derived);
        ASSERT_TRUE(target.has_value())
            << "re-registration cleared a derived→stable identity redirect "
               "(recordless target must be kept)";
        EXPECT_EQ(*target, stable);

        // The stable GUID still resolves through the reverse-redirect
        // fallback, and the source record resolves directly.
        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(stable, md))
            << "stable identity lookup broke";
        EXPECT_EQ(md.Guid, derived);
        ASSERT_TRUE(reg.TryGetAssetMetadata(derived, md));
        EXPECT_EQ(md.Guid, derived);
    });

    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// Module-level heal semantics (direct reconciler calls over a bare
// store + cache — no registry, no scan)
// ---------------------------------------------------------------------------

namespace
{

struct DirectHarness
{
    std::filesystem::path Root;
    AssetStore_TextJsonl Store{nullptr};
    AssetDbCache_Sqlite Cache;

    explicit DirectHarness(const std::string& tag)
    {
        namespace fs = std::filesystem;
        Root = TestUtils::MakeUniqueTempDirectory(tag);
        std::error_code ec;
        fs::remove_all(Root, ec);
        fs::create_directories(Root, ec);
        EXPECT_TRUE(Cache.Open(Root / "AssetDbCache.sqlite"));
        EXPECT_TRUE(Cache.EnsureSchema());
    }

    ~DirectHarness()
    {
        Cache.Close();
        std::error_code ec;
        std::filesystem::remove_all(Root, ec);
    }

    bool Reconcile(const std::vector<IAssetDbCache::UnpairedFile>* unpairedFiles,
                   ReconcileStats& outStats,
                   std::vector<ReconcileHeal>* outHeals,
                   const ReconcileGhostRetention& retention = {},
                   std::vector<GUID>* outCollected = nullptr,
                   bool hasGaps = false)
    {
        const AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
        return StartupReconcileAssetDatabase(Root, rules, Store, &Cache,
                                             ReconcileIdentityScheme::Derived,
                                             nullptr, nullptr, unpairedFiles, hasGaps, retention, outStats,
                                             outHeals, outCollected);
    }
};

void WriteDirectFile(const std::filesystem::path& p, const std::string& text)
{
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << p.string();
    out << text;
}

} // namespace

// kv migration is per-key copy-if-absent: keys already on the new record
// win, absent keys copy over, and re-running the heal inputs is a no-op —
// the exact re-entrancy contract of design §4-S2.
TEST(AssetDbDerivedRedirect, DirectHealMigratesKvCopyIfAbsentAndIsReentrant)
{
    DirectHarness h("ge_derived_s2_direct_kv");

    const GUID oldGuid("aaaaaaaa-1111-2222-3333-444444444444");
    const GUID newGuid("bbbbbbbb-1111-2222-3333-444444444444");

    // Old record: ghost (no file on disk). New record: real file.
    AssetRecord oldRec{};
    oldRec.guid = oldGuid;
    oldRec.path = "sub/old.txt";
    oldRec.kv = {{"shared_key", "old_value"}, {"only_old", "keepme"}};
    ASSERT_TRUE(h.Store.UpsertAsset(oldRec, nullptr));

    AssetRecord newRec{};
    newRec.guid = newGuid;
    newRec.path = "sub/new.txt";
    newRec.kv = {{"shared_key", "new_value"}};
    ASSERT_TRUE(h.Store.UpsertAsset(newRec, nullptr));
    WriteDirectFile(h.Root / "sub" / "new.txt", "content");

    // Absentee fingerprint matches the candidate on file id (tier 1).
    ASSERT_TRUE(h.Cache.UpdateFileFingerprint(oldGuid, 111, 7, "HASH", "FILEID"));
    // Provenance row that must follow the identity.
    const GUID producedGuid("cccccccc-1111-2222-3333-444444444444");
    ASSERT_TRUE(h.Cache.RegisterProvenance(producedGuid, oldGuid, "importer"));
    // A file that names the old GUID, and a file that the asset names, read before the heal.
    const GUID referrer("dddddddd-1111-2222-3333-444444444444");
    const GUID named("eeeeeeee-1111-2222-3333-444444444444");
    ASSERT_TRUE(h.Cache.ReplaceDependencies(referrer, std::vector<GUID>{oldGuid}));
    ASSERT_TRUE(h.Cache.ReplaceDependencies(oldGuid, std::vector<GUID>{named}));

    IAssetDbCache::UnpairedFile candidate{};
    candidate.Guid = newGuid;
    candidate.CanonicalRel = "sub/new.txt";
    candidate.Size = 7;
    candidate.Mtime = 111;
    candidate.FileId = "FILEID";
    candidate.ContentHash = "HASH";
    const std::vector<IAssetDbCache::UnpairedFile> candidates{candidate};

    ReconcileStats stats;
    std::vector<ReconcileHeal> heals;
    EXPECT_TRUE(h.Reconcile(&candidates, stats, &heals));

    EXPECT_EQ(stats.Redirected, 1u);
    ASSERT_EQ(heals.size(), 1u);
    EXPECT_EQ(heals[0].From, oldGuid);
    EXPECT_EQ(heals[0].To, newGuid);

    // Redirect landed; ghost removed.
    const auto target = h.Store.ResolveRedirect(oldGuid);
    ASSERT_TRUE(target.has_value());
    EXPECT_EQ(*target, newGuid);
    AssetRecord ghost{};
    EXPECT_FALSE(h.Store.TryGetAsset(oldGuid, ghost));

    // kv: existing key wins, absent key copies.
    std::string v;
    ASSERT_TRUE(h.Store.TryGetKeyValue(newGuid, "shared_key", v));
    EXPECT_EQ(v, "new_value") << "kv migration clobbered a key the new record already owned";
    ASSERT_TRUE(h.Store.TryGetKeyValue(newGuid, "only_old", v));
    EXPECT_EQ(v, "keepme") << "kv migration dropped a key only the old record had";

    // Provenance followed the identity.
    EXPECT_EQ(h.Cache.GetProducer(producedGuid), newGuid);
    EXPECT_EQ(h.Cache.CountDependents(oldGuid), 1u) << "the file still names the old GUID";
    EXPECT_EQ(h.Cache.GetDependencies(newGuid), std::vector<GUID>{named}) << "the edges of the asset did not follow it";

    // Re-running with the same inputs is a no-op: the absentee is gone.
    ReconcileStats stats2;
    std::vector<ReconcileHeal> heals2;
    (void)h.Reconcile(&candidates, stats2, &heals2);
    EXPECT_EQ(stats2.Redirected, 0u);
    EXPECT_EQ(stats2.HealsCompleted, 0u);
    EXPECT_TRUE(heals2.empty());
    ASSERT_TRUE(h.Store.TryGetKeyValue(newGuid, "shared_key", v));
    EXPECT_EQ(v, "new_value");
}

// A candidate whose fingerprint matches more than one absentee is ambiguous:
// no redirect may be emitted and both ghosts stay tombstoned.
TEST(AssetDbDerivedRedirect, DirectAmbiguousMatchEmitsNothing)
{
    DirectHarness h("ge_derived_s2_direct_ambig");

    const GUID ghostA("aaaaaaaa-1111-2222-3333-444444444444");
    const GUID ghostB("bbbbbbbb-1111-2222-3333-444444444444");
    const GUID candGuid("cccccccc-1111-2222-3333-444444444444");

    AssetRecord recA{};
    recA.guid = ghostA;
    recA.path = "sub/x1.bin";
    ASSERT_TRUE(h.Store.UpsertAsset(recA, nullptr));
    AssetRecord recB{};
    recB.guid = ghostB;
    recB.path = "sub/x2.bin";
    ASSERT_TRUE(h.Store.UpsertAsset(recB, nullptr));

    AssetRecord recC{};
    recC.guid = candGuid;
    recC.path = "sub/y.bin";
    ASSERT_TRUE(h.Store.UpsertAsset(recC, nullptr));
    WriteDirectFile(h.Root / "sub" / "y.bin", "payload");

    // Identical content fingerprints, no file ids: the hash tier sees two
    // equally good absentees.
    ASSERT_TRUE(h.Cache.UpdateFileFingerprint(ghostA, 100, 7, "SAMEHASH", ""));
    ASSERT_TRUE(h.Cache.UpdateFileFingerprint(ghostB, 100, 7, "SAMEHASH", ""));

    IAssetDbCache::UnpairedFile candidate{};
    candidate.Guid = candGuid;
    candidate.CanonicalRel = "sub/y.bin";
    candidate.Size = 7;
    candidate.Mtime = 200;
    candidate.ContentHash = "SAMEHASH";
    const std::vector<IAssetDbCache::UnpairedFile> candidates{candidate};

    ReconcileStats stats;
    std::vector<ReconcileHeal> heals;
    (void)h.Reconcile(&candidates, stats, &heals);

    EXPECT_EQ(stats.Ambiguous, 1u);
    EXPECT_EQ(stats.Redirected, 0u);
    EXPECT_TRUE(heals.empty());
    EXPECT_TRUE(h.Store.EnumerateRedirects().empty())
        << "an ambiguous match emitted a redirect";
    AssetRecord rec{};
    EXPECT_TRUE(h.Store.TryGetAsset(ghostA, rec));
    EXPECT_TRUE(h.Store.TryGetAsset(ghostB, rec));
}

namespace
{

// A row of the store and the cache with its fingerprint. Without a file on disk it is an absentee.
GUID AddDirectRecord(DirectHarness& h, const std::string& rel, const std::string& hash, bool unpaired)
{
    IAssetDbCache::AssetUpsertBatchEntry entry{};
    entry.Record.guid = GUID::Generate();
    entry.Record.path = rel;
    entry.HasFingerprint = true;
    entry.Mtime = 100;
    entry.Size = 7;
    entry.ContentHash = hash;
    entry.FileId = "id-" + rel;
    entry.Unpaired = unpaired;
    EXPECT_TRUE(h.Store.UpsertAsset(entry.Record, nullptr));
    EXPECT_TRUE(h.Cache.UpsertAssetBatch({entry}));
    return entry.Record.guid;
}

// The cache counts a session for each open.
void StartNextSession(DirectHarness& h)
{
    h.Cache.Close();
    ASSERT_TRUE(h.Cache.Open(h.Root / "AssetDbCache.sqlite"));
    ASSERT_TRUE(h.Cache.EnsureSchema());
}

} // namespace

// The mark of an unpaired file outlives the process with the facts that the reconcile compares, and ends with the
// reconcile or with its row.
TEST(AssetDbDerivedRedirect, DirectUnpairedMarkOutlivesTheSessionUntilItsReconcile)
{
    DirectHarness h("ge_derived_unpaired_mark");
    (void)AddDirectRecord(h, "sub/known.txt", "HASH0", false);
    const GUID first = AddDirectRecord(h, "sub/first.txt", "HASH1", true);
    const GUID second = AddDirectRecord(h, "sub/second.txt", "HASH2", true);
    const int64_t session = h.Cache.GetSessionCounter();
    ASSERT_NO_FATAL_FAILURE(StartNextSession(h));

    // A later write of the row, as a scan of the edited file does, keeps the mark.
    IAssetDbCache::AssetUpsertBatchEntry edited{};
    edited.Record.guid = first;
    edited.Record.path = "sub/first.txt";
    edited.HasFingerprint = true;
    edited.Mtime = 200;
    edited.Size = 9;
    edited.ContentHash = "EDITED";
    edited.FileId = "id-edited";
    ASSERT_TRUE(h.Cache.UpsertAssetBatch({edited}));

    ASSERT_TRUE(h.Cache.RemoveAsset(second));
    const std::vector<IAssetDbCache::UnpairedFile> files = h.Cache.EnumerateUnpairedFiles();
    ASSERT_EQ(files.size(), 1u);
    EXPECT_EQ(files[0].Guid, first);
    EXPECT_EQ(files[0].CanonicalRel, "sub/first.txt");
    EXPECT_EQ(files[0].Mtime, 200);
    EXPECT_EQ(files[0].Size, 9);
    EXPECT_EQ(files[0].ContentHash, "EDITED");
    EXPECT_EQ(files[0].FileId, "id-edited");
    EXPECT_EQ(files[0].UnpairedSinceSession, session) << "a later write gave the mark another session";

    const GUID meanwhile = AddDirectRecord(h, "sub/meanwhile.txt", "HASH3", true);
    ASSERT_TRUE(h.Cache.MarkFilesPaired(files));
    const std::vector<IAssetDbCache::UnpairedFile> left = h.Cache.EnumerateUnpairedFiles();
    ASSERT_EQ(left.size(), 1u);
    EXPECT_EQ(left[0].Guid, meanwhile) << "a file that a scan marked during the reconcile lost its mark";
}

// An unpaired file that is gone again gets no suggestion, and takes none from the file that is there.
TEST(AssetDbDerivedRedirect, DirectAGoneUnpairedFileIsNoCandidateOfASuggestion)
{
    DirectHarness h("ge_derived_gone_unpaired");
    const GUID absentee = AddDirectRecord(h, "sub/a.txt", "SAME", false);
    const GUID gone = AddDirectRecord(h, "sub/b.txt", "SAME", true);
    (void)AddDirectRecord(h, "other/x.txt", "OTHER", false);
    (void)AddDirectRecord(h, "other/y.txt", "GONE", true);
    ASSERT_NO_FATAL_FAILURE(StartNextSession(h));
    const GUID present = AddDirectRecord(h, "sub/c.txt", "EDITED", true);
    WriteDirectFile(h.Root / "sub" / "c.txt", "content");
    (void)AddDirectRecord(h, "other/z.txt", "NEW", true);
    WriteDirectFile(h.Root / "other" / "z.txt", "content");

    const std::vector<IAssetDbCache::UnpairedFile> files = h.Cache.EnumerateUnpairedFiles();
    ASSERT_EQ(files.size(), 4u);
    ReconcileStats stats;
    std::vector<ReconcileHeal> heals;
    EXPECT_TRUE(h.Reconcile(&files, stats, &heals));

    ASSERT_EQ(heals.size(), 1u) << "the gone file takes the absentee with its content";
    EXPECT_EQ(heals[0].From, absentee);
    EXPECT_EQ(heals[0].To, gone);
    const std::vector<IAssetDbCache::RenameSuggestion> suggestions = h.Cache.EnumerateRenameSuggestions();
    ASSERT_EQ(suggestions.size(), 1u) << "only the file at sub/c.txt has one absentee to suggest";
    EXPECT_EQ(suggestions[0].MissingGuid, gone);
    EXPECT_EQ(suggestions[0].CandidateGuid, present);
}

// The cache gives the unpaired files in no order that means something. Each gone one takes the path before its own.
TEST(AssetDbDerivedRedirect, DirectGoneFilesAreComparedInTheOrderOfTheirScans)
{
    DirectHarness h("ge_derived_gone_order");
    std::vector<GUID> chain{AddDirectRecord(h, "sub/a.txt", "SAME", false)};
    for (const char* rel : {"sub/b.txt", "sub/c.txt", "sub/d.txt"})
    {
        ASSERT_NO_FATAL_FAILURE(StartNextSession(h));
        chain.push_back(AddDirectRecord(h, rel, "SAME", true));
    }
    WriteDirectFile(h.Root / "sub" / "d.txt", "content");
    std::vector<IAssetDbCache::UnpairedFile> files = h.Cache.EnumerateUnpairedFiles();
    ASSERT_EQ(files.size(), 3u);
    std::ranges::sort(files, std::greater{}, &IAssetDbCache::UnpairedFile::UnpairedSinceSession);

    ReconcileStats stats;
    std::vector<ReconcileHeal> heals;
    EXPECT_TRUE(h.Reconcile(&files, stats, &heals));
    ASSERT_EQ(heals.size(), 3u);
    for (size_t i = 0; i < heals.size(); ++i)
    {
        EXPECT_EQ(heals[i].From, chain[i]);
        EXPECT_EQ(heals[i].To, chain[i + 1]);
    }
}

// The first rename is told by the content only, the second one by the file id. With a gap the second one heals, and the
// file keeps its mark for the first one.
TEST(AssetDbDerivedRedirect, DirectAGapHoldsTheFileOfAHeldEarlierPath)
{
    DirectHarness h("ge_derived_gap_chain");
    const GUID first = AddDirectRecord(h, "sub/a.txt", "SAME", false);
    const GUID second = AddDirectRecord(h, "sub/b.txt", "SAME", true);
    ASSERT_NO_FATAL_FAILURE(StartNextSession(h));
    IAssetDbCache::AssetUpsertBatchEntry moved{};
    moved.Record.guid = GUID::Generate();
    moved.Record.path = "sub/c.txt";
    moved.HasFingerprint = true;
    moved.Mtime = 100;
    moved.Size = 7;
    moved.ContentHash = "SAME";
    moved.FileId = "id-sub/b.txt";
    moved.Unpaired = true;
    ASSERT_TRUE(h.Store.UpsertAsset(moved.Record, nullptr));
    ASSERT_TRUE(h.Cache.UpsertAssetBatch({moved}));
    WriteDirectFile(h.Root / "sub" / "c.txt", "content");

    const std::vector<IAssetDbCache::UnpairedFile> files = h.Cache.EnumerateUnpairedFiles();
    ASSERT_EQ(files.size(), 2u);
    ReconcileStats stats;
    std::vector<ReconcileHeal> heals;
    EXPECT_TRUE(h.Reconcile(&files, stats, &heals, {}, nullptr, /*hasGaps=*/true));
    ASSERT_EQ(heals.size(), 1u);
    EXPECT_EQ(heals[0].From, second);
    EXPECT_EQ(heals[0].To, moved.Record.guid);
    EXPECT_EQ(stats.HeldFiles, (std::unordered_set<GUID>{second, moved.Record.guid}));

    const std::vector<IAssetDbCache::UnpairedFile> held = h.Cache.EnumerateUnpairedFiles();
    ASSERT_EQ(held.size(), 1u);
    heals.clear();
    ReconcileStats whole;
    EXPECT_TRUE(h.Reconcile(&held, whole, &heals));
    ASSERT_EQ(heals.size(), 1u);
    EXPECT_EQ(heals[0].From, first);
    EXPECT_EQ(heals[0].To, moved.Record.guid);
    EXPECT_TRUE(whole.HeldFiles.empty());
}

// A heal-carrying journal flush appends {new record, redirect old->new, old
// record delete} as one buffer whose section order is a crash-prefix
// invariant: a torn append persists a PREFIX, so redirect upserts must
// serialize before asset deletes — the recoverable interruption is
// {record + redirect} (the completion sweep's input), never
// {delete without redirect} (permanent identity loss). This test pins the
// serialized order, then simulates the torn write by truncating the delete
// line and proves the prefix reloads as the sweep-completable shape.
TEST(AssetDbDerivedRedirect, DirectTornHealAppendKeepsRedirectBeforeDelete)
{
    namespace fs = std::filesystem;
    DirectHarness h("ge_derived_s2_torn");
    const fs::path dbPath = h.Root / "TornAppend.assetdb";

    const GUID baseGuid("dddddddd-1111-2222-3333-444444444444");
    const GUID oldGuid("aaaaaaaa-1111-2222-3333-444444444444");
    const GUID newGuid("bbbbbbbb-1111-2222-3333-444444444444");

    // Baseline journal (compaction write, v2): a bystander and the record
    // that will become the ghost.
    AssetRecord baseRec{};
    baseRec.guid = baseGuid;
    baseRec.path = "sub/base.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(baseRec, nullptr));
    AssetRecord oldRec{};
    oldRec.guid = oldGuid;
    oldRec.path = "sub/old.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(oldRec, nullptr));
    ASSERT_TRUE(h.Store.SaveToFile(dbPath, nullptr));

    // One heal-shaped delta batch, flushed as a single append buffer.
    AssetRecord newRec{};
    newRec.guid = newGuid;
    newRec.path = "sub/new.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(newRec, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(oldGuid, newGuid, nullptr));
    ASSERT_TRUE(h.Store.RemoveAsset(oldGuid, nullptr));
    ASSERT_TRUE(h.Store.SaveToFile(dbPath, nullptr));

    // Read the appended tail and pin the section order.
    std::vector<std::string> lines;
    {
        std::ifstream in(dbPath, std::ios::binary);
        ASSERT_TRUE(in.is_open());
        std::string line;
        while (std::getline(in, line))
        {
            if (!line.empty())
                lines.push_back(line);
        }
    }
    ASSERT_GE(lines.size(), 3u);
    const std::string& upsertLine = lines[lines.size() - 3];
    const std::string& redirectLine = lines[lines.size() - 2];
    const std::string& deleteLine = lines[lines.size() - 1];
    EXPECT_NE(upsertLine.find("sub/new.txt"), std::string::npos)
        << "appended tail does not start with the new record's upsert: " << upsertLine;
    EXPECT_NE(redirectLine.find("redirect_from"), std::string::npos)
        << "redirect upsert does not precede the asset delete: " << redirectLine;
    EXPECT_NE(deleteLine.find("\"deleted\":true"), std::string::npos)
        << "asset delete is not the final heal line: " << deleteLine;

    // Torn write: the crash prefix ends after the redirect line — drop the
    // delete line and rewrite.
    {
        std::string prefix;
        for (size_t i = 0; i + 1 < lines.size(); ++i)
        {
            prefix += lines[i];
            prefix += '\n';
        }
        std::ofstream out(dbPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open());
        out << prefix;
    }

    // The prefix reloads as the interrupted-heal shape: redirect present,
    // ghost record still present (its delete was in the lost suffix).
    AssetStore_TextJsonl reloaded(nullptr);
    std::string err;
    ASSERT_TRUE(reloaded.LoadFromFile(dbPath, &err)) << err;
    const auto target = reloaded.ResolveRedirect(oldGuid);
    ASSERT_TRUE(target.has_value())
        << "torn heal flush lost the redirect — old GUID resolves to nothing, permanently";
    EXPECT_EQ(*target, newGuid);
    AssetRecord rec{};
    EXPECT_TRUE(reloaded.TryGetAsset(oldGuid, rec));
    EXPECT_TRUE(reloaded.TryGetAsset(newGuid, rec));

    // And the completion sweep finishes the removal on the next reconcile.
    WriteDirectFile(h.Root / "sub" / "new.txt", "content");
    const GUID referrer("dddddddd-1111-2222-3333-444444444444");
    const GUID named("eeeeeeee-1111-2222-3333-444444444444");
    ASSERT_TRUE(h.Cache.ReplaceDependencies(referrer, std::vector<GUID>{oldGuid}));
    ASSERT_TRUE(h.Cache.ReplaceDependencies(oldGuid, std::vector<GUID>{named}));
    const AssetIgnoreRules rules = AssetIgnoreRules::CreateDefault();
    ReconcileStats stats;
    std::vector<ReconcileHeal> heals;
    (void)StartupReconcileAssetDatabase(h.Root, rules, reloaded, &h.Cache,
                                        ReconcileIdentityScheme::Derived,
                                        nullptr, nullptr, nullptr, /*hasGaps*/ false, ReconcileGhostRetention{}, stats,
                                        &heals, nullptr);
    EXPECT_EQ(stats.HealsCompleted, 1u);
    ASSERT_EQ(heals.size(), 1u);
    EXPECT_EQ(heals[0].From, oldGuid);
    EXPECT_EQ(heals[0].To, newGuid);
    EXPECT_FALSE(reloaded.TryGetAsset(oldGuid, rec))
        << "completion sweep did not finish the torn heal's removal";
    EXPECT_TRUE(reloaded.ResolveRedirect(oldGuid).has_value());
    EXPECT_EQ(h.Cache.CountDependents(oldGuid), 1u) << "the file still names the old GUID";
    EXPECT_EQ(h.Cache.GetDependencies(newGuid), std::vector<GUID>{named}) << "the edges of the asset did not follow it";
}

// ---------------------------------------------------------------------------
// Stale-redirect sweep, module level (#965): the startup half of the
// clearing — residue journals whose files are snapshot-current never
// re-upsert, so the reconcile removes shadowing redirects itself.
// ---------------------------------------------------------------------------

// Both records live and file-backed with a redirect between them: the
// pre-#965 permanent-shadow residue. The sweep removes the redirect and
// touches neither record.
TEST(AssetDbDerivedRedirect, DirectSweepRemovesShadowingRedirect)
{
    const GUID guidA("aaaaaaaa-1111-2222-3333-444444444444");
    const GUID guidB("bbbbbbbb-1111-2222-3333-444444444444");

    DirectHarness h("ge_derived_965_sweep");
    AssetRecord recA{};
    recA.guid = guidA;
    recA.path = "sub/a.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recA, nullptr));
    AssetRecord recB{};
    recB.guid = guidB;
    recB.path = "sub/b.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recB, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidA, guidB, nullptr));
    WriteDirectFile(h.Root / "sub" / "a.txt", "alpha");
    WriteDirectFile(h.Root / "sub" / "b.txt", "beta");

    ReconcileStats stats;
    EXPECT_TRUE(h.Reconcile(nullptr, stats, nullptr))
        << "redirect removal must report the store dirty";
    EXPECT_EQ(stats.StaleRedirectsRemoved, 1u);
    EXPECT_TRUE(h.Store.ResolveRedirect(guidA) == std::nullopt);
    AssetRecord rec{};
    EXPECT_TRUE(h.Store.TryGetAsset(guidA, rec));
    EXPECT_TRUE(h.Store.TryGetAsset(guidB, rec));

    // Idempotent: a second run finds nothing to remove.
    ReconcileStats stats2;
    (void)h.Reconcile(nullptr, stats2, nullptr);
    EXPECT_EQ(stats2.StaleRedirectsRemoved, 0u);
}

// Chained residue A→B→C with A and C live, B recordless: only A's own hop is
// stale (its chain-final target C has a record). B→C stays — it is the
// forward path for references to B.
TEST(AssetDbDerivedRedirect, DirectSweepRemovesOnlyTheShadowingHopOfAChain)
{
    const GUID guidA("aaaaaaaa-1111-2222-3333-444444444444");
    const GUID guidB("bbbbbbbb-1111-2222-3333-444444444444");
    const GUID guidC("cccccccc-1111-2222-3333-444444444444");

    DirectHarness h("ge_derived_965_sweepchain");
    AssetRecord recA{};
    recA.guid = guidA;
    recA.path = "sub/a.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recA, nullptr));
    AssetRecord recC{};
    recC.guid = guidC;
    recC.path = "sub/c.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recC, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidA, guidB, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidB, guidC, nullptr));
    WriteDirectFile(h.Root / "sub" / "a.txt", "alpha");
    WriteDirectFile(h.Root / "sub" / "c.txt", "gamma");

    ReconcileStats stats;
    (void)h.Reconcile(nullptr, stats, nullptr);
    EXPECT_EQ(stats.StaleRedirectsRemoved, 1u);
    EXPECT_TRUE(h.Store.ResolveRedirect(guidA) == std::nullopt)
        << "the chain-final target has a live record — A's hop shadows";
    const auto bTarget = h.Store.ResolveRedirect(guidB);
    ASSERT_TRUE(bTarget.has_value())
        << "B's hop is not stale (B has no record) and must be kept";
    EXPECT_EQ(*bTarget, guidC);
}

// The keep case: a live, file-backed source whose chased target has NO
// record (live-rename residue / derived→stable identity shape). The sweep
// must not touch it.
TEST(AssetDbDerivedRedirect, DirectSweepKeepsRecordlessTargetRedirect)
{
    const GUID guidA("aaaaaaaa-1111-2222-3333-444444444444");
    const GUID guidX("eeeeeeee-1111-2222-3333-444444444444");

    DirectHarness h("ge_derived_965_sweepkeep");
    AssetRecord recA{};
    recA.guid = guidA;
    recA.path = "sub/b.txt"; // live-rename residue shape: old GUID at new path
    ASSERT_TRUE(h.Store.UpsertAsset(recA, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidA, guidX, nullptr));
    WriteDirectFile(h.Root / "sub" / "b.txt", "beta");

    ReconcileStats stats;
    (void)h.Reconcile(nullptr, stats, nullptr);
    EXPECT_EQ(stats.StaleRedirectsRemoved, 0u);
    const auto target = h.Store.ResolveRedirect(guidA);
    ASSERT_TRUE(target.has_value())
        << "sweep removed a recordless-target redirect — live-rename residue "
           "and derived→stable identity redirects just lost their forward path";
    EXPECT_EQ(*target, guidX);
}

// Journal round-trip of the removal: remove-then-readd across flushes must
// replay cleanly (v2 is last-write-wins; the delete line erases the mapping
// before the re-add lands) — no load conflicts, latest target wins.
TEST(AssetDbDerivedRedirect, RemoveThenReaddRedirectReloadsWithoutConflict)
{
    namespace fs = std::filesystem;
    DirectHarness h("ge_derived_965_journal");
    const fs::path dbPath = h.Root / "RemoveReadd.assetdb";

    const GUID guidA("aaaaaaaa-1111-2222-3333-444444444444");
    const GUID guidB("bbbbbbbb-1111-2222-3333-444444444444");
    const GUID guidC("cccccccc-1111-2222-3333-444444444444");

    ASSERT_TRUE(h.Store.AddRedirect(guidA, guidB, nullptr));
    ASSERT_TRUE(h.Store.SaveToFile(dbPath, nullptr));
    ASSERT_TRUE(h.Store.RemoveRedirect(guidA, nullptr));
    ASSERT_TRUE(h.Store.SaveToFile(dbPath, nullptr)); // appends the delete line
    ASSERT_TRUE(h.Store.AddRedirect(guidA, guidC, nullptr));
    ASSERT_TRUE(h.Store.SaveToFile(dbPath, nullptr)); // appends the re-add

    AssetStore_TextJsonl reloaded(nullptr);
    std::string err;
    ASSERT_TRUE(reloaded.LoadFromFile(dbPath, &err)) << err;
    EXPECT_TRUE(reloaded.GetLoadConflicts().empty())
        << "remove-then-readd across sessions produced a load conflict";
    const auto target = reloaded.ResolveRedirect(guidA);
    ASSERT_TRUE(target.has_value());
    EXPECT_EQ(*target, guidC);
}

// ---------------------------------------------------------------------------
// Retarget on rebirth, and the shared chase seam
// ---------------------------------------------------------------------------

// The multi-hop shape: D->C->A->B, and A is reborn at its old
// path. A's outgoing hop goes; C's hop inherits A's chain-final target, so both
// D and C still reach B. D's own hop is untouched — it points at C, which is
// not a rebirth, and chasing it lands on B all the same.
TEST(AssetDbDerivedRedirect, SweepRetargetsMultiHopChainPastRebornSource)
{
    DirectHarness h("ge_966_direct_multihop");

    const GUID guidA("aaaaaaaa-9966-2222-3333-444444444444");
    const GUID guidB("bbbbbbbb-9966-2222-3333-444444444444");
    const GUID guidC("cccccccc-9966-2222-3333-444444444444");
    const GUID guidD("dddddddd-9966-2222-3333-444444444444");

    // A is reborn (record + file on disk); B is the rename target it points at.
    // C and D are older identities whose records died with their renames.
    AssetRecord recA{};
    recA.guid = guidA;
    recA.path = "sub/a.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recA, nullptr));
    WriteDirectFile(h.Root / "sub" / "a.txt", "alpha reborn");

    AssetRecord recB{};
    recB.guid = guidB;
    recB.path = "sub/b.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recB, nullptr));
    WriteDirectFile(h.Root / "sub" / "b.txt", "beta");

    ASSERT_TRUE(h.Store.AddRedirect(guidD, guidC, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidC, guidA, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidA, guidB, nullptr));

    // The reconciler returns whether it dirtied the store.
    ReconcileStats stats;
    EXPECT_TRUE(h.Reconcile(nullptr, stats, nullptr))
        << "the sweep changed redirects without marking the store dirty";
    EXPECT_EQ(stats.StaleRedirectsRemoved, 1u);

    EXPECT_TRUE(h.Store.ResolveRedirect(guidA) == std::nullopt)
        << "the reborn source kept its outgoing hop";
    const auto cTarget = h.Store.ResolveRedirect(guidC);
    ASSERT_TRUE(cTarget.has_value()) << "C's incoming hop was removed instead of retargeted";
    EXPECT_EQ(*cTarget, guidB) << "C was captured by the reborn file at A's path";
    const auto dTarget = h.Store.ResolveRedirect(guidD);
    ASSERT_TRUE(dTarget.has_value());
    EXPECT_EQ(*dTarget, guidC) << "a hop that points at a non-victim must not move";

    EXPECT_EQ(ChaseRedirectChain(h.Store, guidD, RedirectTargetCheck::None, {}).Final, guidB);
    EXPECT_EQ(ChaseRedirectChain(h.Store, guidC, RedirectTargetCheck::None, {}).Final, guidB);
    EXPECT_EQ(ChaseRedirectChain(h.Store, guidA, RedirectTargetCheck::None, {}).Final, guidA);
}

// Cascade redirects are ordinary redirects: the subasset chain retargets in
// lockstep with its container, so Derive(C, key) still reaches Derive(B, key).
TEST(AssetDbDerivedRedirect, SweepRetargetsSubassetCascadeInLockstepWithContainer)
{
    DirectHarness h("ge_966_direct_cascade");

    const GUID guidA("aaaaaaaa-9967-2222-3333-444444444444");
    const GUID guidB("bbbbbbbb-9967-2222-3333-444444444444");
    const GUID guidC("cccccccc-9967-2222-3333-444444444444");
    const std::string key = "mesh_0";

    AssetRecord recA{};
    recA.guid = guidA;
    recA.path = "sub/model.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recA, nullptr));
    WriteDirectFile(h.Root / "sub" / "model.txt", "container reborn");

    // The heal migrated the container's derive keys onto the rename target.
    AssetRecord recB{};
    recB.guid = guidB;
    recB.path = "sub/model_renamed.txt";
    recB.kv = {{kSubassetDeriveKeysKvKey, key}};
    ASSERT_TRUE(h.Store.UpsertAsset(recB, nullptr));
    WriteDirectFile(h.Root / "sub" / "model_renamed.txt", "container");

    ASSERT_TRUE(h.Store.AddRedirect(guidC, guidA, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidA, guidB, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(GUID::Derive(guidC, key), GUID::Derive(guidA, key), nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(GUID::Derive(guidA, key), GUID::Derive(guidB, key), nullptr));

    ReconcileStats stats;
    EXPECT_TRUE(h.Reconcile(nullptr, stats, nullptr))
        << "the sweep changed redirects without marking the store dirty";
    EXPECT_EQ(stats.StaleRedirectsRemoved, 1u);
    EXPECT_EQ(stats.SubassetRedirectsRemoved, 1u);

    EXPECT_TRUE(h.Store.ResolveRedirect(guidA) == std::nullopt);
    EXPECT_TRUE(h.Store.ResolveRedirect(GUID::Derive(guidA, key)) == std::nullopt)
        << "the reborn container's own subasset identity is still shadowed";

    const auto cTarget = h.Store.ResolveRedirect(guidC);
    ASSERT_TRUE(cTarget.has_value());
    EXPECT_EQ(*cTarget, guidB);
    const auto cascadeTarget = h.Store.ResolveRedirect(GUID::Derive(guidC, key));
    ASSERT_TRUE(cascadeTarget.has_value())
        << "the cascade's incoming hop was removed instead of retargeted";
    EXPECT_EQ(*cascadeTarget, GUID::Derive(guidB, key))
        << "the subasset chain diverged from its container";
}

// A recordless chain-final target still keeps the source's hop, and with no
// removal there is nothing to retarget — the load-bearing shape is untouched.
TEST(AssetDbDerivedRedirect, RecordlessTargetLeavesIncomingHopsAlone)
{
    DirectHarness h("ge_966_direct_recordless");

    const GUID guidA("aaaaaaaa-9968-2222-3333-444444444444");
    const GUID guidX("eeeeeeee-9968-2222-3333-444444444444");
    const GUID guidC("cccccccc-9968-2222-3333-444444444444");

    AssetRecord recA{};
    recA.guid = guidA;
    recA.path = "sub/a.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recA, nullptr));
    WriteDirectFile(h.Root / "sub" / "a.txt", "alpha");

    ASSERT_TRUE(h.Store.AddRedirect(guidC, guidA, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidA, guidX, nullptr)); // X has no record

    ReconcileStats stats;
    EXPECT_FALSE(h.Reconcile(nullptr, stats, nullptr))
        << "the sweep dirtied the store on a run that had nothing to remove";
    EXPECT_EQ(stats.StaleRedirectsRemoved, 0u);

    const auto aTarget = h.Store.ResolveRedirect(guidA);
    ASSERT_TRUE(aTarget.has_value());
    EXPECT_EQ(*aTarget, guidX);
    const auto cTarget = h.Store.ResolveRedirect(guidC);
    ASSERT_TRUE(cTarget.has_value());
    EXPECT_EQ(*cTarget, guidA) << "an incoming hop moved without a removal to justify it";
}

// A cycle resolves to the queried GUID rather than to whichever member the
// depth cap happened to land on, and reports itself as a cycle. Two-member
// cycles already resolved this way by even-parity accident; longer ones did
// not.
TEST(AssetDbDerivedRedirect, ChaseReportsCycleAndResolvesToQueriedGuid)
{
    DirectHarness h("ge_966_direct_cycle");

    const GUID guidA("aaaaaaaa-9969-2222-3333-444444444444");
    const GUID guidB("bbbbbbbb-9969-2222-3333-444444444444");
    const GUID guidC("cccccccc-9969-2222-3333-444444444444");

    ASSERT_TRUE(h.Store.AddRedirect(guidA, guidB, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidB, guidA, nullptr));

    const RedirectChain two = ChaseRedirectChain(h.Store, guidA, RedirectTargetCheck::None, {});
    EXPECT_TRUE(two.CycleDetected);
    EXPECT_FALSE(two.Redirected);
    EXPECT_FALSE(two.TargetAccepted);
    EXPECT_EQ(two.Final, guidA);

    // Retarget is a no-op over a cycle: nothing can be inherited.
    const GUID twoSources[] = {guidA};
    EXPECT_EQ(RetargetIncomingRedirects(h.Store, twoSources), 0u);

    ASSERT_TRUE(h.Store.AddRedirect(guidB, guidC, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidC, guidA, nullptr));

    const RedirectChain three = ChaseRedirectChain(h.Store, guidA, RedirectTargetCheck::None, {});
    EXPECT_TRUE(three.CycleDetected);
    EXPECT_EQ(three.Final, guidA);
    const RedirectChain fromB = ChaseRedirectChain(h.Store, guidB, RedirectTargetCheck::None, {});
    EXPECT_TRUE(fromB.CycleDetected);
    EXPECT_EQ(fromB.Final, guidB) << "a cycle must resolve to the GUID that was queried";

    const GUID threeSources[] = {guidA};
    EXPECT_EQ(RetargetIncomingRedirects(h.Store, threeSources), 0u);
}

// The depth cap is a truncation, not a cycle: a chain longer than the cap
// resolves to the deepest GUID reached and reports no cycle.
TEST(AssetDbDerivedRedirect, ChaseTruncatesOverlongChainWithoutReportingACycle)
{
    DirectHarness h("ge_966_direct_depthcap");

    std::vector<GUID> links;
    for (int i = 0; i <= kMaxRedirectChainDepth + 1; ++i)
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%08d-9970-2222-3333-444444444444", i);
        links.emplace_back(std::string(buf));
    }
    for (size_t i = 0; i + 1 < links.size(); ++i)
        ASSERT_TRUE(h.Store.AddRedirect(links[i], links[i + 1], nullptr));

    const RedirectChain chain =
        ChaseRedirectChain(h.Store, links.front(), RedirectTargetCheck::None, {});
    EXPECT_FALSE(chain.CycleDetected);
    EXPECT_TRUE(chain.Redirected);
    EXPECT_EQ(chain.Final, links[kMaxRedirectChainDepth]);
}

// Journal round-trip of a retarget: the same source gains a new target with no
// intervening delete line. v2 replay is last-write-wins by design, so this must
// reload as the new target with no load conflict reported.
TEST(AssetDbDerivedRedirect, RetargetAppendReloadsWithoutConflict)
{
    namespace fs = std::filesystem;
    DirectHarness h("ge_966_direct_retarget_journal");
    const fs::path dbPath = h.Root / "Retarget.assetdb";

    const GUID guidA("aaaaaaaa-9971-2222-3333-444444444444");
    const GUID guidB("bbbbbbbb-9971-2222-3333-444444444444");
    const GUID guidC("cccccccc-9971-2222-3333-444444444444");

    ASSERT_TRUE(h.Store.AddRedirect(guidC, guidA, nullptr));
    ASSERT_TRUE(h.Store.SaveToFile(dbPath, nullptr));
    ASSERT_TRUE(h.Store.AddRedirect(guidC, guidB, nullptr)); // the retarget
    ASSERT_TRUE(h.Store.SaveToFile(dbPath, nullptr));

    AssetStore_TextJsonl reloaded(nullptr);
    std::string err;
    ASSERT_TRUE(reloaded.LoadFromFile(dbPath, &err)) << err;
    EXPECT_TRUE(reloaded.GetLoadConflicts().empty())
        << "a retarget append was reported as a redirect conflict";
    const auto target = reloaded.ResolveRedirect(guidC);
    ASSERT_TRUE(target.has_value());
    EXPECT_EQ(*target, guidB);
}

// X's row at c.txt gave way to the GUID that c.txt derives, and X's old GUID
// already has a row of its own at a.txt. The drain copies X's keys to the row
// at c.txt but gives the old GUID no redirect: it names the file at a.txt.
TEST(AssetDbDerivedRedirect, TheDrainGivesNoRedirectToADisplacedGuidWithARowOfItsOwn)
{
    DirectHarness h("ge_derived_drain_live_guid");
    const GUID guidA("aaaaaaaa-9982-2222-3333-444444444444");
    const GUID guidC("cccccccc-9982-2222-3333-444444444444");

    AssetRecord recA{};
    recA.guid = guidA;
    recA.path = "sub/a.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recA, nullptr));
    AssetRecord recC{};
    recC.guid = guidC;
    recC.path = "sub/c.txt";
    ASSERT_TRUE(h.Store.UpsertAsset(recC, nullptr));

    AssetRecord displaced{};
    displaced.guid = guidA;
    displaced.path = "sub/c.txt";
    displaced.kv.emplace("importer.setting", "x");

    size_t redirected = 0;
    size_t subassetRedirects = 0;
    (void)MergeDisplacedStoreRecords({displaced}, h.Store, nullptr, redirected, subassetRedirects);

    EXPECT_EQ(redirected, 0u);
    EXPECT_FALSE(h.Store.ResolveRedirect(guidA).has_value())
        << "the drain sent a live GUID on to another asset";
    std::string value;
    EXPECT_TRUE(h.Store.TryGetKeyValue(guidC, "importer.setting", value));
    EXPECT_EQ(value, "x");
}

namespace
{

// Checks the two lookups of a saved reference: the asset loader's (the GUID itself) and the scene
// reader's (ResolveGuid first, then the record of the resolved GUID).
void ExpectGuidFindsFile(const AssetRegistry& reg, const GUID& guid, const char* fileName)
{
    AssetMetadata md{};
    ASSERT_TRUE(reg.TryGetAssetMetadata(guid, md)) << guid.ToString();
    EXPECT_EQ(md.Path.OnDisk().filename(), std::filesystem::path(fileName)) << guid.ToString();
    AssetMetadata sceneMd{};
    ASSERT_TRUE(reg.TryGetAssetMetadata(reg.ResolveGuid(guid), sceneMd)) << guid.ToString();
    EXPECT_EQ(sceneMd.Path.OnDisk().filename(), std::filesystem::path(fileName)) << "scene lookup " << guid.ToString();
}

} // namespace

// X moves a.txt to c.txt and a restart gives X the GUID of c.txt; the redirect
// from a.txt's GUID to X stays. Then Y moves b.txt to a.txt in the next session.
// The redirect stays, so a.txt's GUID finds X in that session, and Y's own GUID
// finds Y. A later start that registers a.txt gives a.txt's GUID to Y.
TEST(AssetDbDerivedRedirect, ARenameOntoANameThatAnotherAssetLeftKeepsTheOldGuidOnThatAsset)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_rename_takes_left_name");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "x content");
    WriteTextFile(root / "sub" / "b.txt", "y content");

    GUID guidA = GUID::Null();
    GUID guidB = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        guidA = reg.GetAssetGUID(root / "sub" / "a.txt");
        guidB = reg.GetAssetGUID(root / "sub" / "b.txt");
        ASSERT_FALSE(guidA.IsNull());
        ASSERT_FALSE(guidB.IsNull());
        fs::rename(root / "sub" / "a.txt", root / "sub" / "c.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "a.txt", root / "sub" / "c.txt"));
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    // An edit makes the next scan register c.txt again, under the GUID its path derives.
    WriteTextFile(root / "sub" / "c.txt", "x content, edited");

    GUID guidC = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        guidC = reg.GetAssetGUID(root / "sub" / "c.txt");
        ASSERT_FALSE(guidC.IsNull());
        ASSERT_NE(guidC, guidA) << "precondition: the restart gives X the GUID of its path";
        ASSERT_TRUE(pinned->Store->ResolveRedirect(guidA) == std::optional<GUID>(guidC))
            << "precondition: the redirect from the left name to X stays";

        fs::rename(root / "sub" / "b.txt", root / "sub" / "a.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "b.txt", root / "sub" / "a.txt"));

        ExpectGuidFindsFile(reg, guidB, "a.txt");
        ExpectGuidFindsFile(reg, guidA, "c.txt");
        ExpectGuidFindsFile(reg, guidC, "c.txt");
        EXPECT_TRUE(pinned->Store->ResolveRedirect(guidA) == std::optional<GUID>(guidC))
            << "the rename onto a.txt must keep the redirect of a.txt's GUID";
        EXPECT_TRUE(pinned->Store->ResolveRedirect(guidB) == std::optional<GUID>(guidA));
    });
    WriteTextFile(root / "sub" / "a.txt", "y content, edited");
    // An edit does not change the time of the folder, and a start skips a folder that has the time of the last close.
    fs::last_write_time(root / "sub", fs::file_time_type::clock::now() + std::chrono::seconds(1));

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        EXPECT_EQ(reg.GetAssetGUID(root / "sub" / "a.txt"), guidA);
        EXPECT_EQ(reg.GetAssetGUID(root / "sub" / "c.txt"), guidC);
        ExpectGuidFindsFile(reg, guidB, "a.txt");
        ExpectGuidFindsFile(reg, guidC, "c.txt");
    });

    fs::remove_all(root, ec);
}

// X moves a.txt to c.txt, a restart gives X the GUID of c.txt, and X moves back
// to a.txt. The rename back retires the redirect of a.txt's GUID before it adds
// c.txt's GUID to a.txt's GUID, so the store holds no cycle.
TEST(AssetDbDerivedRedirect, ARenameBackToTheFirstNameAfterARestartLeavesNoCycle)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_rename_back");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "x content");

    GUID guidA = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        guidA = reg.GetAssetGUID(root / "sub" / "a.txt");
        ASSERT_FALSE(guidA.IsNull());
        fs::rename(root / "sub" / "a.txt", root / "sub" / "c.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "a.txt", root / "sub" / "c.txt"));
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    WriteTextFile(root / "sub" / "c.txt", "x content, edited");

    GUID guidC = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        guidC = reg.GetAssetGUID(root / "sub" / "c.txt");
        ASSERT_TRUE(pinned->Store->ResolveRedirect(guidA) == std::optional<GUID>(guidC))
            << "precondition: the restart gives X the GUID of c.txt and keeps the redirect";

        fs::rename(root / "sub" / "c.txt", root / "sub" / "a.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "c.txt", root / "sub" / "a.txt"));

        EXPECT_FALSE(pinned->Store->ResolveRedirect(guidA).has_value())
            << "the redirect of a.txt's GUID and the rename's own redirect make a cycle";
        EXPECT_TRUE(pinned->Store->ResolveRedirect(guidC) == std::optional<GUID>(guidA));
    });
    WriteTextFile(root / "sub" / "a.txt", "x content, edited again");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        EXPECT_EQ(reg.GetAssetGUID(root / "sub" / "a.txt"), guidA);
        EXPECT_EQ(pinned->Store->EnumerateRedirects().size(), 1u);
        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(guidC, md));
        EXPECT_EQ(md.Path.OnDisk().filename(), fs::path("a.txt"));
    });

    fs::remove_all(root, ec);
}

// X moves a.txt to c.txt and Y moves b.txt to a.txt in one session. After a
// restart and one more start, Y's old GUID still finds Y at a.txt. It must not
// lead on to X at c.txt through the older redirect of a.txt's GUID.
TEST(AssetDbDerivedRedirect, AFileMovedOntoANameAnotherFileLeftInOneSessionKeepsItsOldGuid)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_rename_swap_one_session");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "x content");
    WriteTextFile(root / "sub" / "b.txt", "y content");

    GUID guidA = GUID::Null();
    GUID guidB = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        guidA = reg.GetAssetGUID(root / "sub" / "a.txt");
        guidB = reg.GetAssetGUID(root / "sub" / "b.txt");
        ASSERT_FALSE(guidA.IsNull());
        ASSERT_FALSE(guidB.IsNull());
        fs::rename(root / "sub" / "a.txt", root / "sub" / "c.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "a.txt", root / "sub" / "c.txt"));
        fs::rename(root / "sub" / "b.txt", root / "sub" / "a.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "b.txt", root / "sub" / "a.txt"));
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    // Edits make the restart register both files again, under the GUIDs their paths derive.
    WriteTextFile(root / "sub" / "a.txt", "y content, edited");
    WriteTextFile(root / "sub" / "c.txt", "x content, edited");

    GUID guidC = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        guidC = reg.GetAssetGUID(root / "sub" / "c.txt");
        ASSERT_FALSE(guidC.IsNull());
        ASSERT_NE(guidC, guidA) << "precondition: the restart gives X the GUID of c.txt";
        ASSERT_EQ(reg.GetAssetGUID(root / "sub" / "a.txt"), guidA)
            << "precondition: the restart gives Y the GUID of a.txt";
    });

    // The startup sweep of this start retires the redirect of a.txt's GUID.
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        ExpectGuidFindsFile(reg, guidB, "a.txt");
        ExpectGuidFindsFile(reg, guidC, "c.txt");
    });

    fs::remove_all(root, ec);
}

// X moves a.txt to c.txt and back in one session, then a new file lands at
// c.txt. The move back ends the redirect that the first move made, so a.txt's
// GUID still finds X and not the new file.
TEST(AssetDbDerivedRedirect, AMoveBackInOneSessionEndsTheRedirectOfTheFirstMove)
{
    namespace fs = std::filesystem;
    const fs::path root = TestUtils::MakeUniqueTempDirectory("ge_derived_rename_back_one_session");
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);
    WriteTextFile(root / "sub" / "a.txt", "x content");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        const GUID guidA = reg.GetAssetGUID(root / "sub" / "a.txt");
        ASSERT_FALSE(guidA.IsNull());
        fs::rename(root / "sub" / "a.txt", root / "sub" / "c.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "a.txt", root / "sub" / "c.txt"));
        ASSERT_TRUE(pinned->Store->ResolveRedirect(guidA).has_value())
            << "precondition: the first move adds a redirect";

        fs::rename(root / "sub" / "c.txt", root / "sub" / "a.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "sub" / "c.txt", root / "sub" / "a.txt"));
        EXPECT_FALSE(pinned->Store->ResolveRedirect(guidA).has_value())
            << "the move back left the redirect of the first move";

        WriteTextFile(root / "sub" / "c.txt", "w content");
        ASSERT_TRUE(reg.RegisterAsset(root / "sub" / "c.txt"));
        const GUID guidC = reg.GetAssetGUID(root / "sub" / "c.txt");
        ASSERT_FALSE(guidC.IsNull());
        ASSERT_NE(guidC, guidA);
        ExpectGuidFindsFile(reg, guidA, "a.txt");
        ExpectGuidFindsFile(reg, guidC, "c.txt");
    });

    fs::remove_all(root, ec);
}

namespace
{

void MoveAssetFile(AssetRegistry& reg, const std::filesystem::path& from, const std::filesystem::path& to)
{
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(reg.TryRenameAssetPath(from, to));
}

std::filesystem::path MakeEmptyRoot(const char* name)
{
    const std::filesystem::path root = TestUtils::MakeUniqueTempDirectory(name);
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    return root;
}

} // namespace

// Crate.txt moves to OldCrate.txt, then NewCrate.txt moves to Crate.txt. A reference to NewCrate finds
// NewCrate in that session and after each start. A reference to Crate finds Crate in that session.
TEST(AssetDbDerivedRedirect, AFileThatTakesALeftNameKeepsItsOwnReferences)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_take_left_name_refs");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "crate.txt", "gray box");
    WriteTextFile(dir / "newcrate.txt", "red box");

    GUID gray = GUID::Null();
    GUID red = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        gray = reg.GetAssetGUID(dir / "crate.txt");
        red = reg.GetAssetGUID(dir / "newcrate.txt");
        ASSERT_FALSE(gray.IsNull());
        ASSERT_FALSE(red.IsNull());
        MoveAssetFile(reg, dir / "crate.txt", dir / "oldcrate.txt");
        MoveAssetFile(reg, dir / "newcrate.txt", dir / "crate.txt");
        ExpectGuidFindsFile(reg, gray, "oldcrate.txt");
        ExpectGuidFindsFile(reg, red, "crate.txt");
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    for (int start = 1; start <= 2; ++start)
    {
        SCOPED_TRACE(start);
        RunDerivedSession(root, [&](AssetRegistry& reg) { ExpectGuidFindsFile(reg, red, "crate.txt"); });
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

namespace
{

// `left` moves to `third`, and `taker` moves to the name that `left` had. The project has its cache, so a start does
// not register the files again. The own GUID of `taker` and the GUID that a scene saves find `taker` after each start.
void ExpectTakerOfALeftNameIsFoundAfterEachStart(const char* left, const char* taker, const char* third,
                                                 bool filesAreNew)
{
    namespace fs = std::filesystem;
    SCOPED_TRACE(std::string(left) + " to " + third + ", " + taker + " to " + left);
    const fs::path root = MakeEmptyRoot("ge_derived_taker_after_a_start");
    const fs::path dir = root / "sub";
    if (filesAreNew)
        PrimeDerivedMount(root);
    WriteTextFile(dir / left, "gray box");
    WriteTextFile(dir / taker, "red box");
    if (!filesAreNew)
        PrimeDerivedMount(root);

    GUID own = GUID::Null();
    GUID saved = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        own = reg.GetAssetGUID(dir / taker);
        MoveAssetFile(reg, dir / left, dir / third);
        MoveAssetFile(reg, dir / taker, dir / left);
        saved = reg.ResolveGuid(own);
        ExpectGuidFindsFile(reg, own, left);
        ExpectGuidFindsFile(reg, saved, left);
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    for (int start = 1; start <= 2; ++start)
    {
        SCOPED_TRACE(start);
        RunDerivedSession(root, [&](AssetRegistry& reg) {
            ExpectGuidFindsFile(reg, own, left);
            ExpectGuidFindsFile(reg, saved, left);
        });
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

} // namespace

// The order of the names decides the order in which a start meets the files.
TEST(AssetDbDerivedRedirect, AFileThatTookALeftNameIsFoundAfterEachStart)
{
    std::array names = {"a.txt", "b.txt", "c.txt"};
    do
    {
        ExpectTakerOfALeftNameIsFoundAfterEachStart(names[0], names[1], names[2], false);
        ExpectTakerOfALeftNameIsFoundAfterEachStart(names[0], names[1], names[2], true);
    } while (std::next_permutation(names.begin(), names.end(), std::less<std::string_view>()));
}

// plank.txt moves to barrel.txt, and a scene that is not saved keeps the first GUID. After a start crate.txt moves to
// box.txt, and barrel.txt moves to crate.txt. The first GUID finds the plank, in that session and after each start.
TEST(AssetDbDerivedRedirect, AReferenceFromBeforeAStartFindsAFileThatThenTookALeftName)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_first_guid_of_a_taker");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "plank.txt", "plank");
    WriteTextFile(dir / "crate.txt", "crate");
    PrimeDerivedMount(root);

    GUID plank = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        plank = reg.GetAssetGUID(dir / "plank.txt");
        MoveAssetFile(reg, dir / "plank.txt", dir / "barrel.txt");
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        MoveAssetFile(reg, dir / "crate.txt", dir / "box.txt");
        MoveAssetFile(reg, dir / "barrel.txt", dir / "crate.txt");
        ExpectGuidFindsFile(reg, plank, "crate.txt");
    });
    for (int start = 1; start <= 2; ++start)
    {
        SCOPED_TRACE(start);
        RunDerivedSession(root, [&](AssetRegistry& reg) { ExpectGuidFindsFile(reg, plank, "crate.txt"); });
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

// x.txt moves to y.txt, and after a start to z.txt. The table still has a row at y.txt, where no file is, so the next
// start makes a record for it. The GUIDs of x.txt and y.txt go past that record and find z.txt.
TEST(AssetDbDerivedRedirect, ARecordWithoutAFileDoesNotEndTheWayToAMovedFile)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_record_without_a_file");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "x.txt", "x");
    PrimeDerivedMount(root);

    GUID first = GUID::Null();
    GUID second = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        first = reg.GetAssetGUID(dir / "x.txt");
        MoveAssetFile(reg, dir / "x.txt", dir / "y.txt");
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        second = reg.GetAssetGUID(dir / "y.txt");
        MoveAssetFile(reg, dir / "y.txt", dir / "z.txt");
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        ExpectGuidFindsFile(reg, first, "z.txt");
        ExpectGuidFindsFile(reg, second, "z.txt");
    });
    std::error_code ec;
    fs::remove_all(root, ec);
}

// Crate.txt and NewCrate.txt trade names over Third.txt. In that session each reference finds its file.
// After a start no redirect forms a cycle.
TEST(AssetDbDerivedRedirect, ASwapOverAThirdNameLeavesNoCycle)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_swap_over_third");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "crate.txt", "gray box");
    WriteTextFile(dir / "newcrate.txt", "red box");

    GUID gray = GUID::Null();
    GUID red = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        gray = reg.GetAssetGUID(dir / "crate.txt");
        red = reg.GetAssetGUID(dir / "newcrate.txt");
        MoveAssetFile(reg, dir / "crate.txt", dir / "third.txt");
        MoveAssetFile(reg, dir / "newcrate.txt", dir / "crate.txt");
        MoveAssetFile(reg, dir / "third.txt", dir / "newcrate.txt");
        ExpectGuidFindsFile(reg, gray, "newcrate.txt");
        ExpectGuidFindsFile(reg, red, "crate.txt");
        EXPECT_FALSE(pinned->Store->ResolveRedirect(red).has_value())
            << "the redirect that leads back to the moved file must go";
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        for (const RedirectRecord& record : pinned->Store->EnumerateRedirects())
        {
            EXPECT_FALSE(
                ChaseRedirectChain(*pinned->Store, record.from, RedirectTargetCheck::None, {}).CycleDetected)
                << record.from.ToString();
        }
    });
    std::error_code ec;
    fs::remove_all(root, ec);
}

// X moves a.txt to c.txt, a start gives X the GUID of c.txt, Y moves b.txt to a.txt, and an undo moves Y
// back. A reference to X finds X, and one to Y finds Y, in that session and after a start.
TEST(AssetDbDerivedRedirect, AnUndoOfAMoveOntoALeftNameKeepsBothReferences)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_undo_left_name");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "a.txt", "x content");
    WriteTextFile(dir / "b.txt", "y content");

    GUID guidA = GUID::Null();
    GUID guidB = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        guidA = reg.GetAssetGUID(dir / "a.txt");
        guidB = reg.GetAssetGUID(dir / "b.txt");
        MoveAssetFile(reg, dir / "a.txt", dir / "c.txt");
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        MoveAssetFile(reg, dir / "b.txt", dir / "a.txt");
        MoveAssetFile(reg, dir / "a.txt", dir / "b.txt");
        ExpectGuidFindsFile(reg, guidA, "c.txt");
        ExpectGuidFindsFile(reg, guidB, "b.txt");
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        ExpectGuidFindsFile(reg, guidA, "c.txt");
        ExpectGuidFindsFile(reg, guidB, "b.txt");
    });
    std::error_code ec;
    fs::remove_all(root, ec);
}

namespace
{

// X moves first to third, Y moves second to first, and Z moves fourth to second, in one session. Then two
// starts register every file again.
void ExpectChainOfThreeKeepsEachLaterReference(const char* rootName, const char* first, const char* second,
                                               const char* third, const char* fourth)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot(rootName);
    const fs::path dir = root / "sub";
    WriteTextFile(dir / first, "x content");
    WriteTextFile(dir / second, "y content");
    WriteTextFile(dir / fourth, "z content");

    GUID guidX = GUID::Null();
    GUID guidY = GUID::Null();
    GUID guidZ = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        guidX = reg.GetAssetGUID(dir / first);
        guidY = reg.GetAssetGUID(dir / second);
        guidZ = reg.GetAssetGUID(dir / fourth);
        MoveAssetFile(reg, dir / first, dir / third);
        MoveAssetFile(reg, dir / second, dir / first);
        MoveAssetFile(reg, dir / fourth, dir / second);
        ExpectGuidFindsFile(reg, guidX, third);
        ExpectGuidFindsFile(reg, guidY, first);
        ExpectGuidFindsFile(reg, guidZ, second);
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    for (int start = 1; start <= 2; ++start)
    {
        SCOPED_TRACE(start);
        WriteTextFile(dir / first, start == 1 ? "y content, edited" : "y content, edited again");
        WriteTextFile(dir / second, start == 1 ? "z content, edited" : "z content, edited again");
        WriteTextFile(dir / third, start == 1 ? "x content, edited" : "x content, edited again");
        RunDerivedSession(root, [&](AssetRegistry& reg) {
            // Each start registers every path again. Z's own GUID names no path, so it still finds Z.
            ExpectGuidFindsFile(reg, guidZ, second);
        });
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}

} // namespace

TEST(AssetDbDerivedRedirect, AChainOfThreeKeepsTheLastFilesReferenceInBothNameOrders)
{
    ExpectChainOfThreeKeepsEachLaterReference("ge_derived_chain_three_ab", "a.txt", "b.txt", "c.txt", "d.txt");
    ExpectChainOfThreeKeepsEachLaterReference("ge_derived_chain_three_dc", "d.txt", "c.txt", "a.txt", "b.txt");
}

// X moves a.txt to c.txt and keeps a.txt's GUID for the session. A new file at a.txt takes that GUID, and X
// moves to the GUID of c.txt. The file that X made follows X.
TEST(AssetDbDerivedRedirect, AFileThatARenamedAssetMadeFollowsItWhenANewFileTakesItsGuid)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_provenance_follows");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "a.txt", "x content");
    WriteTextFile(dir / "made.txt", "made by x");
    PrimeDerivedMount(root);

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const GUID guidA = reg.GetAssetGUID(dir / "a.txt");
        const GUID made = reg.GetAssetGUID(dir / "made.txt");
        ASSERT_TRUE(reg.RegisterProvenance(made, guidA, "Test"));
        MoveAssetFile(reg, dir / "a.txt", dir / "c.txt");
        WriteTextFile(dir / "a.txt", "new content");
        ASSERT_TRUE(reg.RegisterAsset(dir / "a.txt"));
        ASSERT_EQ(reg.GetAssetGUID(dir / "a.txt"), guidA) << "precondition: the new file takes a.txt's GUID";
        const GUID guidC = reg.GetAssetGUID(dir / "c.txt");
        ASSERT_NE(guidC, guidA) << "precondition: X moves to the GUID of c.txt";
        EXPECT_EQ(reg.GetProducer(made), guidC);
    });
    std::error_code ec;
    fs::remove_all(root, ec);
}

// crate.txt is deleted, then barrel.txt moves to crate.txt. The barrel takes crate.txt's GUID, and a
// reference to the barrel by its own GUID still finds it, in that session and after a start.
TEST(AssetDbDerivedRedirect, AFileMovedOntoTheNameOfADeletedFileKeepsItsOwnReferences)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_move_onto_deleted_name");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "crate.txt", "crate");
    WriteTextFile(dir / "barrel.txt", "barrel");

    GUID barrel = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        barrel = reg.GetAssetGUID(dir / "barrel.txt");
        ASSERT_FALSE(barrel.IsNull());
        std::error_code ec;
        fs::remove(dir / "crate.txt", ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(reg.TryUnregisterAssetByPath(dir / "crate.txt"));
        MoveAssetFile(reg, dir / "barrel.txt", dir / "crate.txt");
        ExpectGuidFindsFile(reg, barrel, "crate.txt");
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) { ExpectGuidFindsFile(reg, barrel, "crate.txt"); });
    std::error_code ec;
    fs::remove_all(root, ec);
}

// X moves a.txt to c.txt and then to C.txt, a change of letter case only; Y moves b.txt to a.txt. Each
// reference finds its file in that session, and Y's after a start.
TEST(AssetDbDerivedRedirect, AMoveThatChangesOnlyLetterCaseKeepsBothReferences)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_letter_case_move");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "a.txt", "x content");
    WriteTextFile(dir / "b.txt", "y content");

    GUID guidX = GUID::Null();
    GUID guidY = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        guidX = reg.GetAssetGUID(dir / "a.txt");
        guidY = reg.GetAssetGUID(dir / "b.txt");
        MoveAssetFile(reg, dir / "a.txt", dir / "c.txt");
        MoveAssetFile(reg, dir / "c.txt", dir / "C.txt");
        MoveAssetFile(reg, dir / "b.txt", dir / "a.txt");
        AssetMetadata md{};
        ASSERT_TRUE(reg.TryGetAssetMetadata(guidX, md));
        EXPECT_EQ(md.Path.OnDisk().filename(), "C.txt");
        ASSERT_TRUE(reg.TryGetAssetMetadata(reg.ResolveGuid(guidX), md));
        EXPECT_EQ(md.Path.OnDisk().filename(), "C.txt");
        ExpectGuidFindsFile(reg, guidY, "a.txt");
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) { ExpectGuidFindsFile(reg, guidY, "a.txt"); });
    std::error_code ec;
    fs::remove_all(root, ec);
}

// a.txt moves to c.txt and c.txt is deleted; a new a.txt takes a.txt's GUID, and its old redirect to
// c.txt's GUID stays. When b.txt moves to c.txt, c.txt's GUID finds b's file there.
TEST(AssetDbDerivedRedirect, ANameThatTwoFilesMovedToFindsTheFileThatIsThereNow)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_two_moves_to_one_name");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "a.txt", "first a");
    WriteTextFile(dir / "b.txt", "b");

    GUID ids[3] = {GUID::Null(), GUID::Null(), GUID::Null()};
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        const GUID guidA = reg.GetAssetGUID(dir / "a.txt");
        const GUID guidB = reg.GetAssetGUID(dir / "b.txt");
        MoveAssetFile(reg, dir / "a.txt", dir / "c.txt");
        const std::optional<GUID> guidC = pinned->Store->ResolveRedirect(guidA);
        ASSERT_TRUE(guidC.has_value());
        std::error_code ec;
        fs::remove(dir / "c.txt", ec);
        ASSERT_TRUE(reg.TryUnregisterAssetByPath(dir / "c.txt"));
        WriteTextFile(dir / "a.txt", "second a");
        ASSERT_TRUE(reg.RegisterAsset(dir / "a.txt"));
        ASSERT_EQ(reg.GetAssetGUID(dir / "a.txt"), guidA);
        ASSERT_TRUE(pinned->Store->ResolveRedirect(guidA) == guidC);

        MoveAssetFile(reg, dir / "b.txt", dir / "c.txt");
        ASSERT_TRUE(pinned->Store->ResolveRedirect(guidB) == guidC);
        ExpectGuidFindsFile(reg, *guidC, "c.txt");
        ExpectGuidFindsFile(reg, guidA, "a.txt");
        ExpectGuidFindsFile(reg, guidB, "c.txt");
        ASSERT_TRUE(reg.SaveToFile({}));
        ids[0] = guidA;
        ids[1] = guidB;
        ids[2] = *guidC;
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        ExpectGuidFindsFile(reg, ids[0], "a.txt");
        ExpectGuidFindsFile(reg, ids[1], "c.txt");
        ExpectGuidFindsFile(reg, ids[2], "c.txt");
    });
    std::error_code ec;
    fs::remove_all(root, ec);
}

// The shape above with e.txt moved to f.txt first and moved back last. The move back erases a redirect,
// which must not change what c.txt's GUID finds.
TEST(AssetDbDerivedRedirect, AnUndoOfAnotherMoveKeepsWhatANameThatTwoFilesMovedToFinds)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_two_moves_to_one_name_undo");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "a.txt", "first a");
    WriteTextFile(dir / "b.txt", "b");
    WriteTextFile(dir / "e.txt", "e");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        const GUID guidA = reg.GetAssetGUID(dir / "a.txt");
        const GUID guidB = reg.GetAssetGUID(dir / "b.txt");
        MoveAssetFile(reg, dir / "e.txt", dir / "f.txt");
        MoveAssetFile(reg, dir / "a.txt", dir / "c.txt");
        std::error_code ec;
        fs::remove(dir / "c.txt", ec);
        ASSERT_TRUE(reg.TryUnregisterAssetByPath(dir / "c.txt"));
        WriteTextFile(dir / "a.txt", "second a");
        ASSERT_TRUE(reg.RegisterAsset(dir / "a.txt"));
        MoveAssetFile(reg, dir / "b.txt", dir / "c.txt");
        const std::optional<GUID> guidC = pinned->Store->ResolveRedirect(guidB);
        ASSERT_TRUE(guidC.has_value());
        ASSERT_TRUE(pinned->Store->ResolveRedirect(guidA) == guidC);
        ExpectGuidFindsFile(reg, *guidC, "c.txt");

        MoveAssetFile(reg, dir / "f.txt", dir / "e.txt");
        ASSERT_TRUE(pinned->Store->ResolveRedirect(guidA) == guidC);
        ASSERT_TRUE(pinned->Store->ResolveRedirect(guidB) == guidC);
        ExpectGuidFindsFile(reg, *guidC, "c.txt");
        ExpectGuidFindsFile(reg, guidA, "a.txt");
        ExpectGuidFindsFile(reg, guidB, "c.txt");
    });
    std::error_code ec;
    fs::remove_all(root, ec);
}

// X moves a.txt to c.txt and Y moves b.txt to a.txt; both moves are undone and done again, twice. Each
// reference finds its file after every step of that session.
TEST(AssetDbDerivedRedirect, AnUndoAndRedoOfTwoDependentMovesKeepsBothReferences)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_undo_redo_two_moves");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "a.txt", "x");
    WriteTextFile(dir / "b.txt", "y");

    RunDerivedSession(root, [&](AssetRegistry& reg) {
        const GUID gx = reg.GetAssetGUID(dir / "a.txt");
        const GUID gy = reg.GetAssetGUID(dir / "b.txt");
        for (int round = 0; round < 2; ++round)
        {
            SCOPED_TRACE(round);
            MoveAssetFile(reg, dir / "a.txt", dir / "c.txt");
            MoveAssetFile(reg, dir / "b.txt", dir / "a.txt");
            ExpectGuidFindsFile(reg, gx, "c.txt");
            ExpectGuidFindsFile(reg, gy, "a.txt");
            MoveAssetFile(reg, dir / "a.txt", dir / "b.txt");
            ExpectGuidFindsFile(reg, gx, "c.txt");
            ExpectGuidFindsFile(reg, gy, "b.txt");
            MoveAssetFile(reg, dir / "c.txt", dir / "a.txt");
            ExpectGuidFindsFile(reg, gx, "a.txt");
            ExpectGuidFindsFile(reg, gy, "b.txt");
        }
    });
    std::error_code ec;
    fs::remove_all(root, ec);
}

// crate.txt moves to box.txt, barrel.txt moves to crate.txt, box.txt is deleted, and a new barrel.txt is made. The
// redirects of both files still lead to the GUID of box.txt, which finds nothing. A scene that is saved now names
// the files that are there. A file that goes away and comes back later is found again.
TEST(AssetDbDerivedRedirect, AFileAtALeftNameIsFoundAfterTheFileThatLeftItIsDeleted)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_left_name_after_a_delete");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "crate.txt", "crate");
    WriteTextFile(dir / "barrel.txt", "barrel");
    PrimeDerivedMount(root);

    GUID crate = GUID::Null();
    GUID barrel = GUID::Null();
    std::error_code ec;
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        MoveAssetFile(reg, dir / "crate.txt", dir / "box.txt");
        MoveAssetFile(reg, dir / "barrel.txt", dir / "crate.txt");
        fs::remove(dir / "box.txt", ec);
        ASSERT_TRUE(reg.TryUnregisterAssetByPath(dir / "box.txt"));
        WriteTextFile(dir / "barrel.txt", "new barrel");
        ASSERT_TRUE(reg.RegisterAsset(dir / "barrel.txt"));

        // What a save of a scene writes.
        crate = reg.ResolveGuid(reg.GetAssetGUID(dir / "crate.txt"));
        barrel = reg.ResolveGuid(reg.GetAssetGUID(dir / "barrel.txt"));
        ASSERT_NE(crate, barrel);
        ExpectGuidFindsFile(reg, crate, "crate.txt");
        ExpectGuidFindsFile(reg, barrel, "barrel.txt");

        // The registry does not know yet that the file is gone, and a scene is saved again.
        fs::remove(dir / "crate.txt", ec);
        EXPECT_EQ(reg.ResolveGuid(crate), crate);
        WriteTextFile(dir / "crate.txt", "crate");
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        ExpectGuidFindsFile(reg, crate, "crate.txt");
        ExpectGuidFindsFile(reg, barrel, "barrel.txt");
    });
    fs::remove_all(root, ec);
}

// x.txt moves to y.txt and then to z.txt in one session. The GUIDs of x.txt and z.txt find z.txt, in
// that session and after a start.
TEST(AssetDbDerivedRedirect, AFileMovedTwiceIsFoundByTheGuidsOfItsFirstAndLastNames)
{
    namespace fs = std::filesystem;
    const fs::path root = MakeEmptyRoot("ge_derived_moved_twice");
    const fs::path dir = root / "sub";
    WriteTextFile(dir / "x.txt", "x");

    GUID first = GUID::Null();
    GUID last = GUID::Null();
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        first = reg.GetAssetGUID(dir / "x.txt");
        MoveAssetFile(reg, dir / "x.txt", dir / "y.txt");
        MoveAssetFile(reg, dir / "y.txt", dir / "z.txt");
        last = reg.ResolveGuid(first);
        ASSERT_NE(last, first);
        ExpectGuidFindsFile(reg, first, "z.txt");
        ExpectGuidFindsFile(reg, last, "z.txt");
        ASSERT_TRUE(reg.SaveToFile({}));
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        ExpectGuidFindsFile(reg, first, "z.txt");
        ExpectGuidFindsFile(reg, last, "z.txt");
    });
    std::error_code ec;
    fs::remove_all(root, ec);
}

// a.txt and d.txt each move to c.txt, c.txt is deleted and a new file takes the old name back; then b.txt
// moves to c.txt. Three live files redirect to c.txt's GUID, which has no record; it finds b's file at c.txt.
// An unrelated move and its undo, at each step, change the order of the redirect table.
TEST(AssetDbDerivedRedirect, ANameThatThreeFilesMovedToFindsTheFileThatIsThereNow)
{
    namespace fs = std::filesystem;
    for (int unrelatedAt = -1; unrelatedAt < 4; ++unrelatedAt)
    {
        SCOPED_TRACE(unrelatedAt);
        const fs::path root = MakeEmptyRoot("ge_derived_three_moves_to_one_name");
        const fs::path dir = root / "sub";
        WriteTextFile(dir / "a.txt", "first a");
        WriteTextFile(dir / "d.txt", "first d");
        WriteTextFile(dir / "b.txt", "b");
        WriteTextFile(dir / "e.txt", "e");

        RunDerivedSession(root, [&](AssetRegistry& reg) {
            auto pinned = reg.ProjectSourcePinned();
            ASSERT_TRUE(pinned && pinned->Store);
            const GUID guidA = reg.GetAssetGUID(dir / "a.txt");
            const GUID guidD = reg.GetAssetGUID(dir / "d.txt");
            const GUID guidB = reg.GetAssetGUID(dir / "b.txt");
            const auto unrelatedMove = [&](int step) {
                if (step == unrelatedAt)
                    MoveAssetFile(reg, dir / "e.txt", dir / "f.txt");
            };
            const auto takeNameBack = [&](const char* name) {
                MoveAssetFile(reg, dir / name, dir / "c.txt");
                std::error_code ec;
                fs::remove(dir / "c.txt", ec);
                ASSERT_TRUE(reg.TryUnregisterAssetByPath(dir / "c.txt"));
                WriteTextFile(dir / name, "second");
                ASSERT_TRUE(reg.RegisterAsset(dir / name));
            };
            unrelatedMove(0);
            takeNameBack("a.txt");
            unrelatedMove(1);
            takeNameBack("d.txt");
            unrelatedMove(2);
            MoveAssetFile(reg, dir / "b.txt", dir / "c.txt");
            unrelatedMove(3);
            if (unrelatedAt >= 0)
                MoveAssetFile(reg, dir / "f.txt", dir / "e.txt");

            const std::optional<GUID> guidC = pinned->Store->ResolveRedirect(guidB);
            ASSERT_TRUE(guidC.has_value());
            ASSERT_TRUE(pinned->Store->ResolveRedirect(guidA) == guidC);
            ASSERT_TRUE(pinned->Store->ResolveRedirect(guidD) == guidC);
            ExpectGuidFindsFile(reg, *guidC, "c.txt");
            ExpectGuidFindsFile(reg, guidA, "a.txt");
            ExpectGuidFindsFile(reg, guidD, "d.txt");
            ExpectGuidFindsFile(reg, guidB, "c.txt");
        });
        std::error_code ec;
        fs::remove_all(root, ec);
    }
}

// y.txt moves to c.txt, c.txt is deleted and a new y.txt takes the name back; then x.txt moves to c.txt. A
// saved table can hold one of the two redirects through a second GUID M: X -> M -> C or Y -> M -> C. Either
// way c.txt's GUID and M find x's file at c.txt, also across an unrelated move and its undo.
TEST(AssetDbDerivedRedirect, ARedirectThroughASecondGuidKeepsWhatANameThatTwoFilesMovedToFinds)
{
    namespace fs = std::filesystem;
    for (int variant = 0; variant < 4; ++variant)
    {
        SCOPED_TRACE(variant);
        const bool throughX = (variant & 1) != 0;
        const bool unrelated = (variant & 2) != 0;
        const fs::path root = MakeEmptyRoot("ge_derived_two_moves_through_second_guid");
        const fs::path dir = root / "sub";
        WriteTextFile(dir / "y.txt", "first y");
        WriteTextFile(dir / "x.txt", "x");
        WriteTextFile(dir / "e.txt", "e");

        RunDerivedSession(root, [&](AssetRegistry& reg) {
            auto pinned = reg.ProjectSourcePinned();
            ASSERT_TRUE(pinned && pinned->Store);
            const GUID guidY = reg.GetAssetGUID(dir / "y.txt");
            const GUID guidX = reg.GetAssetGUID(dir / "x.txt");
            if (unrelated)
                MoveAssetFile(reg, dir / "e.txt", dir / "f.txt");
            MoveAssetFile(reg, dir / "y.txt", dir / "c.txt");
            std::error_code ec;
            fs::remove(dir / "c.txt", ec);
            ASSERT_TRUE(reg.TryUnregisterAssetByPath(dir / "c.txt"));
            WriteTextFile(dir / "y.txt", "second y");
            ASSERT_TRUE(reg.RegisterAsset(dir / "y.txt"));
            MoveAssetFile(reg, dir / "x.txt", dir / "c.txt");
            const std::optional<GUID> guidC = pinned->Store->ResolveRedirect(guidX);
            ASSERT_TRUE(guidC.has_value());
            const GUID middle = GUID::Generate();
            ASSERT_TRUE(pinned->Store->AddRedirect(throughX ? guidX : guidY, middle));
            ASSERT_TRUE(pinned->Store->AddRedirect(middle, *guidC));
            if (unrelated)
                MoveAssetFile(reg, dir / "f.txt", dir / "e.txt");

            ASSERT_TRUE(pinned->Store->ResolveRedirect(throughX ? guidX : guidY) == middle);
            ASSERT_TRUE(pinned->Store->ResolveRedirect(throughX ? guidY : guidX) == guidC);
            ASSERT_TRUE(pinned->Store->ResolveRedirect(middle) == guidC);
            ExpectGuidFindsFile(reg, *guidC, "c.txt");
            ExpectGuidFindsFile(reg, middle, "c.txt");
            ExpectGuidFindsFile(reg, guidX, "c.txt");
            ExpectGuidFindsFile(reg, guidY, "y.txt");
        });
        std::error_code ec;
        fs::remove_all(root, ec);
    }
}

// A file is renamed away, a second one takes its name, and a new file takes the name of the second one.
TEST(AssetDbDerivedRedirect, ANewFileTakesTheNameThatTwoRenamesLeft)
{
    namespace fs = std::filesystem;
    const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("ge_three_names"));
    const fs::path root = temp.Path() / "Assets";
    WriteTextFile(root / "p.txt", "the first file");
    WriteTextFile(root / "q.txt", "the second file");
    WriteTextFile(root / "made.txt", "made by the second file");
    PrimeDerivedMount(root);
    GUID guids[3];
    const char* const names[3] = {"x.txt", "p.txt", "q.txt"};
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        auto pinned = reg.ProjectSourcePinned();
        ASSERT_TRUE(pinned && pinned->Store);
        const GUID first = reg.GetAssetGUID(root / "p.txt");
        const GUID second = reg.GetAssetGUID(root / "q.txt");
        ASSERT_TRUE(pinned->Store->SetKeyValue(first, "setting", "of the first file", nullptr));
        ASSERT_TRUE(pinned->Store->SetKeyValue(second, "setting", "of the second file", nullptr));
        const GUID made = reg.GetAssetGUID(root / "made.txt");
        ASSERT_TRUE(reg.RegisterProvenance(made, second, "Test"));
        fs::rename(root / "p.txt", root / "x.txt");
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "p.txt", root / "x.txt"));
        fs::rename(root / "q.txt", root / "p.txt");
        ASSERT_TRUE(reg.TryRenameAssetPath(root / "q.txt", root / "p.txt"));
        std::vector<std::pair<GUID, std::string>> moved;
        reg.SetGuidRemapCallback([&](const GUID&, const GUID& newGuid, const fs::path& path)
                                 { moved.emplace_back(newGuid, path.filename().string()); });

        WriteTextFile(root / "q.txt", "the new file");
        ASSERT_TRUE(reg.RegisterAsset(root / "q.txt")) << "the GUID of its path is still in use";

        for (int i = 0; i < 3; ++i)
        {
            guids[i] = reg.GetAssetGUID(root / names[i]);
            AssetRecord row{};
            ASSERT_TRUE(pinned->Store->TryGetAsset(guids[i], row)) << names[i];
            EXPECT_EQ(row.path, names[i]);
            const auto setting = row.kv.find("setting");
            EXPECT_EQ(setting != row.kv.end() ? setting->second : "none",
                      i == 0 ? "of the first file" : i == 1 ? "of the second file" : "none");
        }
        EXPECT_EQ(guids[1], first);
        EXPECT_EQ(guids[2], second);
        const std::vector<std::pair<GUID, std::string>> expected{{guids[0], "x.txt"}, {guids[1], "p.txt"}};
        EXPECT_EQ(moved, expected);
        EXPECT_EQ(reg.GetProducer(made), guids[1]);
        reg.ScanDirectory(root, true);
        EXPECT_EQ(reg.GetProducer(made), guids[1]) << "after a scan";
    });
    RunDerivedSession(root, [&](AssetRegistry& reg) {
        for (int i = 0; i < 3; ++i)
            EXPECT_EQ(reg.GetAssetGUID(root / names[i]), guids[i]) << names[i];
    });
}

// A start skips a file that did not change, so its row still has the GUID that the file had before its last rename.
TEST(AssetDbDerivedRedirect, AFileRenamedInTwoSessionsKeepsItsSettings)
{
    namespace fs = std::filesystem;
    for (const bool haveEachOthersNames : {false, true})
    {
        SCOPED_TRACE(haveEachOthersNames ? "the two files have the names of each other" : "one file has a new name");
        const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("ge_two_sessions"));
        const fs::path root = temp.Path() / "Assets";
        const fs::path renamed = root / (haveEachOthersNames ? "b.txt" : "x.txt");
        const fs::path other = root / (haveEachOthersNames ? "a.txt" : "b.txt");
        WriteTextFile(root / "a.txt", "the first file");
        WriteTextFile(root / "b.txt", "the other file");
        WriteTextFile(root / "made.txt", "made by the first file");
        PrimeDerivedMount(root);
        const auto expectSettings = [&](const AssetRegistry& reg, const fs::path& first)
        {
            std::string ofFirst, ofOther;
            EXPECT_TRUE(reg.TryGetMetaValue(first, "setting", ofFirst) && ofFirst == "of the first file") << ofFirst;
            EXPECT_TRUE(reg.TryGetMetaValue(other, "setting", ofOther) && ofOther == "of the other file") << ofOther;
        };
        RunDerivedSession(root, [&](AssetRegistry& reg) {
            ASSERT_TRUE(reg.SetMetaValue(root / "a.txt", "setting", "of the first file"));
            ASSERT_TRUE(reg.SetMetaValue(root / "b.txt", "setting", "of the other file"));
            ASSERT_TRUE(reg.RegisterProvenance(reg.GetAssetGUID(root / "made.txt"), reg.GetAssetGUID(root / "a.txt"),
                                               "Test"));
            MoveAssetFile(reg, root / "a.txt", root / "x.txt");
            if (haveEachOthersNames)
            {
                MoveAssetFile(reg, root / "b.txt", root / "a.txt");
                MoveAssetFile(reg, root / "x.txt", root / "b.txt");
            }
        });
        GUID inScene;
        RunDerivedSession(root, [&](AssetRegistry& reg) {
            expectSettings(reg, renamed);
            inScene = reg.GetAssetGUID(renamed);
            MoveAssetFile(reg, renamed, root / "c.txt");
            expectSettings(reg, root / "c.txt");
            EXPECT_EQ(reg.GetProducer(reg.GetAssetGUID(root / "made.txt")), reg.GetAssetGUID(root / "c.txt"));
        });
        // The row of the file knows the file, so a rename in a closed project is found too.
        fs::rename(root / "c.txt", root / "d.txt");
        for (const char* start : {"the next start", "the start after it"})
        {
            SCOPED_TRACE(start);
            RunDerivedSession(root, [&](AssetRegistry& reg) {
                expectSettings(reg, root / "d.txt");
                ExpectGuidFindsFile(reg, inScene, "d.txt");
            });
        }
    }
}

// A scene that is saved between two renames of a file holds the GUID of the name in the middle. A new file can take the
// first name, and with it the GUID that the renamed file has until the editor closes. A part of the file follows it.
TEST(AssetDbDerivedRedirect, AFileMovedTwiceIsFoundByTheGuidOfItsMiddleName)
{
    namespace fs = std::filesystem;
    const String part = "animation:0";
    for (const bool hasNewFile : {false, true})
    {
        SCOPED_TRACE(hasNewFile ? "a new file has the first name" : "no file has the first name");
        const TestUtils::ScopedTempDir temp(TestUtils::MakeUniqueTempDirectory("ge_middle_name"));
        const fs::path root = temp.Path() / "Assets";
        WriteTextFile(root / "x.txt", "x");
        GUID middle;
        const auto expectFound = [&](const AssetRegistry& reg, const char* fileName)
        {
            ExpectGuidFindsFile(reg, middle, fileName);
            EXPECT_EQ(reg.ResolveGuid(GUID::Derive(middle, part)), GUID::Derive(reg.ResolveGuid(middle), part));
        };
        RunDerivedSession(root, [&](AssetRegistry& reg) {
            const GUID first = reg.GetAssetGUID(root / "x.txt");
            ASSERT_TRUE(reg.RegisterSubassetDeriveKeys(root / "x.txt", {part}));
            MoveAssetFile(reg, root / "x.txt", root / "y.txt");
            middle = reg.ResolveGuid(first);
            ASSERT_NE(middle, first);
            MoveAssetFile(reg, root / "y.txt", root / "z.txt");
            expectFound(reg, "z.txt");
            MoveAssetFile(reg, root / "z.txt", root / "y.txt");
            expectFound(reg, "y.txt");
            MoveAssetFile(reg, root / "y.txt", root / "x.txt");
            expectFound(reg, "x.txt");
            MoveAssetFile(reg, root / "x.txt", root / "z.txt");
            if (hasNewFile)
            {
                WriteTextFile(root / "x.txt", "a new x");
                ASSERT_TRUE(reg.RegisterAsset(root / "x.txt"));
                expectFound(reg, "z.txt");
            }
        });
        for (const char* start : {"the next start", "the start after it"})
        {
            SCOPED_TRACE(start);
            RunDerivedSession(root, [&](AssetRegistry& reg) { expectFound(reg, "z.txt"); });
        }
    }
}
