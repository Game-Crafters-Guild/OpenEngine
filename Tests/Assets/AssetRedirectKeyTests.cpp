// An asset that a redirect names is found as loaded by every id that leads to
// it, so each id decodes the file once. In the editor, a rename keeps the
// asset's record under its old GUID for the session and adds a redirect from
// the old GUID to the GUID of the new path.

#include "AssetDatabase/AssetDatabasePaths.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BinaryAsset.h"
#include "Assets/ExpectedAssetWrite.h"
#include "Assets/ParserRegistry.h"
#include "FileSystem/FileReadQueue.h"
#include "HangGuard.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "TestTempDir.h"
#include "WatchedFileEvents.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

// The longest wait for one load. A load that does not end in this time fails the test.
constexpr auto kLoadTimeout = GameEngine::Tests::kHangGuard;

// A file watch subscription at this priority runs after the AssetManager's (priority 0) has handled a notice.
constexpr int kAfterTheAssetManager = -1;

// Counts every decode of a .bin file. A file whose name starts with "fail" does not decode.
class CountingBinaryParser final : public AssetParser
{
  public:
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".bin"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "CountingBinaryParser"; }

    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager& assetManager) override
    {
        Decodes.fetch_add(1, std::memory_order_acq_rel);
        if (metadata.Path.OnDisk().filename().string().rfind("fail", 0) == 0)
            return AssetParseResult(false, "the test's file does not decode");
        return m_Inner.Parse(metadata, assetManager);
    }

    std::atomic<int> Decodes{0};

  private:
    BinaryAssetParser m_Inner;
};

void WriteFile(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << text;
}

// The editor's project shape: a derived-identity source with its own store.
class AssetRedirectKeyTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Tmp = GameEngine::TestUtils::MakeUniqueTempDirectory("ge_redirect_key");
        m_Root = m_Tmp / "project";
        fs::create_directories(m_Root);
        for (const std::string& name : m_ScannedFiles)
            WriteFile(m_Root / name, "payload");
        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        m_ReadQueue = std::make_unique<FileSystem::FileReadQueue>(*m_Pool);
        m_Manager = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Manager->Initialize(m_ReadQueue.get()));

        const AssetDatabase::AssetDatabasePaths dbPaths = AssetDatabase::GetDefaultPathsForAssetRoot(m_Root, {}, {});
        AssetSourceDesc project{};
        project.Alias = "project";
        project.Root = m_Root;
        project.DerivedIdentity = true;
        project.AuthoritativeDbFile = dbPaths.authoritativeFile;
        project.CacheRoot = dbPaths.cacheRoot;
        project.Priority = 100;
        // Without a watcher the test makes each registration itself, so no watcher event can
        // change the registry under it.
        project.RegisterFileWatcher = m_WatchFiles;
        ASSERT_TRUE(m_Manager->RegisterSource(project));
        // The startup scan reconciles the project on the pool. Wait for it, so that it does not
        // change the registry under the test.
        Registry().WaitForStartupScan();

        m_Parser = std::make_shared<CountingBinaryParser>();
        ASSERT_TRUE(m_Manager->GetParserRegistry().RegisterParser(m_Parser, m_Parser->GetPriority()));
    }

    void TearDown() override
    {
        if (m_LoadTimedOut)
        {
            // AssetManager::Shutdown waits for each in-flight load with no bound, and that load
            // does not end. Do not destroy the manager, the queue or the pool, so that the failed test ends.
            static_cast<void>(m_Manager.release());
            static_cast<void>(m_ReadQueue.release());
            static_cast<void>(m_Pool.release());
            return;
        }
        m_Manager->Shutdown();
        m_Manager.reset();
        m_ReadQueue.reset();
        m_Pool->Shutdown();
        m_Pool.reset();
        std::error_code ec;
        fs::remove_all(m_Tmp, ec);
    }

    AssetRegistry& Registry() { return m_Manager->GetRegistry(); }

    GUID RegisterFile(const char* name)
    {
        const fs::path path = m_Root / name;
        WriteFile(path, "payload");
        EXPECT_TRUE(Registry().RegisterAsset(path));
        return Registry().GetAssetGUID(path);
    }

    // The editor's rename (RenameAssetCommand): the move is announced, so the watcher's notice of it
    // is dropped. The file moves, the record keeps its GUID, and the report sends the change notice.
    void Rename(const char* from, const char* to)
    {
        ExpectedAssetWrite move = m_Manager->ExpectWritesUnder(m_Root / to);
        std::error_code ec;
        fs::rename(m_Root / from, m_Root / to, ec);
        ASSERT_FALSE(ec) << ec.message();
        ASSERT_TRUE(m_Manager->RenameAssetPath(m_Root / from, m_Root / to));
        move.Report(m_Root / to);
    }

    SharedPtr<Asset> Load(const GUID& guid)
    {
        AssetFuture future = m_Manager->LoadAssetAsync(guid, AssetLoadPriority::High);
        return WaitForLoad(future);
    }

    // A load whose completion is lost makes the test fail. Without the bound the suite never ends.
    template <typename Future>
    SharedPtr<Asset> WaitForLoad(Future& future)
    {
        if (future.wait_for(kLoadTimeout) != std::future_status::ready)
        {
            m_LoadTimedOut = true;
            ADD_FAILURE() << "the load did not end within " << kLoadTimeout.count() << " s";
            return {};
        }
        return future.get();
    }

    int Decodes() const { return m_Parser->Decodes.load(std::memory_order_acquire); }

    // The files that the startup scan registers, and whether the source has a watcher.
    std::vector<std::string> m_ScannedFiles;
    bool m_WatchFiles = false;

    fs::path m_Tmp;
    fs::path m_Root;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    std::unique_ptr<FileSystem::FileReadQueue> m_ReadQueue;
    std::unique_ptr<AssetManager> m_Manager;
    std::shared_ptr<CountingBinaryParser> m_Parser;
    bool m_LoadTimedOut = false;
};

// The editor's project with its watcher on: the startup scan registers the files, and the
// watching service reports each change as it does in the editor.
class AssetRedirectKeyWatchedTest : public AssetRedirectKeyTest
{
  protected:
    AssetRedirectKeyWatchedTest()
    {
        m_ScannedFiles = {"edited.bin", "renamed.bin"};
        m_WatchFiles = true;
    }

    void TearDown() override
    {
        FileWatchingService::GetInstance().StopWatching();
        AssetRedirectKeyTest::TearDown();
    }

    // StartWatching is false when a watched folder of an earlier test is gone; the arming proves this one.
    void StartWatching()
    {
        m_Manager->SetHotReloadEnabled(true);
        (void)FileWatchingService::GetInstance().StartWatching();
        ASSERT_TRUE(::TestUtils::WaitUntilWatchingIsArmed(m_Root)) << "no watcher reports the project";
    }

    // The bytes of the loaded asset that the GUID names, or empty when none is loaded.
    std::string LoadedBytes(const GUID& guid) const
    {
        const SharedPtr<Asset> asset = m_Manager->GetAsset(guid);
        const auto* binary = dynamic_cast<const BinaryAsset*>(asset.get());
        if (!binary || !binary->GetData())
            return {};
        return std::string(reinterpret_cast<const char*>(binary->GetData()), binary->GetDataSize());
    }

    // Updates the manager, as the editor's frame does, until the asset that the GUID names
    // holds the text. False after kLoadTimeout.
    bool UpdateUntilLoadedBytes(const GUID& guid, const std::string& text)
    {
        const auto deadline = std::chrono::steady_clock::now() + kLoadTimeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            m_Manager->Update();
            if (LoadedBytes(guid) == text)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }
};

} // namespace

// The record is under the old GUID and the redirect leads from it to the new path's GUID.
TEST_F(AssetRedirectKeyTest, AnAssetAskedForAfterItsRenameLoadsOnce)
{
    const GUID oldGuid = RegisterFile("count_a.bin");
    Rename("count_a.bin", "count_renamed.bin");
    const GUID newGuid = Registry().ResolveGuid(oldGuid);
    ASSERT_NE(newGuid, oldGuid) << "the rename added no redirect";
    ASSERT_EQ(Registry().GetAssetGUID(m_Root / "count_renamed.bin"), oldGuid) << "the record left the old GUID";

    const SharedPtr<Asset> first = Load(oldGuid);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(Load(oldGuid), first);
    EXPECT_EQ(Load(newGuid), first);
    EXPECT_EQ(Decodes(), 1) << "an ask after the load ended decoded the file again";
    EXPECT_EQ(m_Manager->GetAsset(oldGuid), first);
    EXPECT_EQ(m_Manager->GetAsset(newGuid), first);
    EXPECT_TRUE(m_Manager->IsAssetLoaded(oldGuid));
}

TEST_F(AssetRedirectKeyTest, AnAssetLoadedBeforeItsRenameIsFoundAfterIt)
{
    const GUID oldGuid = RegisterFile("count_b.bin");
    const SharedPtr<Asset> loaded = Load(oldGuid);
    ASSERT_NE(loaded, nullptr);

    Rename("count_b.bin", "count_b_renamed.bin");
    const GUID newGuid = Registry().ResolveGuid(oldGuid);
    ASSERT_NE(newGuid, oldGuid) << "the rename added no redirect";

    EXPECT_EQ(m_Manager->GetAsset(oldGuid), loaded);
    EXPECT_EQ(m_Manager->GetAsset(newGuid), loaded);
    EXPECT_EQ(Load(oldGuid), loaded);
    EXPECT_EQ(Decodes(), 1) << "an ask after the rename decoded the file again";
}

// The record is under the redirect's target: the shape of the next session after a rename.
TEST_F(AssetRedirectKeyTest, AnAssetAskedByAnIdThatRedirectsToItsRecordLoadsOnce)
{
    const GUID recordGuid = RegisterFile("count_c.bin");
    const GUID oldGuid = GUID::Generate();
    ASSERT_TRUE(Registry().AddRedirect(oldGuid, recordGuid));

    const SharedPtr<Asset> first = Load(oldGuid);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(Load(oldGuid), first);
    EXPECT_EQ(Load(recordGuid), first);
    EXPECT_EQ(Decodes(), 1);
    EXPECT_EQ(m_Manager->GetAsset(oldGuid), first);
    EXPECT_EQ(m_Manager->GetAsset(recordGuid), first);
}

TEST_F(AssetRedirectKeyTest, AnAssetAskedWithACallbackByAnIdThatRedirectsToItsRecordLoadsOnce)
{
    const GUID recordGuid = RegisterFile("count_g.bin");
    const GUID oldGuid = GUID::Generate();
    ASSERT_TRUE(Registry().AddRedirect(oldGuid, recordGuid));
    const auto loadWithCallback = [this](const GUID& guid) {
        AssetLoadHandle handle = m_Manager->LoadAsset(guid, [](Result<SharedPtr<Asset>, AssetError>) {});
        return handle.Future ? WaitForLoad(*handle.Future) : SharedPtr<Asset>{};
    };

    const SharedPtr<Asset> first = loadWithCallback(oldGuid);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(loadWithCallback(oldGuid), first);
    EXPECT_EQ(loadWithCallback(recordGuid), first);
    EXPECT_EQ(Decodes(), 1) << "an ask after the load ended decoded the file again";
}

// The watcher registers the new path after the rename: the record moves to the new path's
// GUID, and the old GUID has both the redirect and a session alias to it.
TEST_F(AssetRedirectKeyTest, AnAssetAskedForAfterItsRenameIsRegisteredLoadsOnce)
{
    const GUID oldGuid = RegisterFile("count_d.bin");
    Rename("count_d.bin", "count_d_renamed.bin");
    ASSERT_TRUE(Registry().RegisterAsset(m_Root / "count_d_renamed.bin", "project"));
    const GUID newGuid = Registry().GetAssetGUID(m_Root / "count_d_renamed.bin");
    ASSERT_NE(newGuid, oldGuid) << "the registration did not move the record";
    ASSERT_EQ(Registry().ResolveGuid(oldGuid), newGuid);
    ASSERT_EQ(Registry().ResolveSessionAlias(oldGuid), newGuid);

    const SharedPtr<Asset> first = Load(oldGuid);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(Load(oldGuid), first);
    EXPECT_EQ(Load(newGuid), first);
    EXPECT_EQ(Decodes(), 1);
    EXPECT_EQ(m_Manager->GetAsset(oldGuid), first);
    EXPECT_EQ(m_Manager->GetAsset(newGuid), first);
}

// An asset with no record, such as a scene's embedded asset, is kept under the end of its id's redirect chain.
TEST_F(AssetRedirectKeyTest, AnAssetWithNoRecordIsFoundByAnIdThatRedirectsToIt)
{
    const SharedPtr<Asset> asset = Load(RegisterFile("count_h.bin"));
    ASSERT_NE(asset, nullptr);
    const GUID embedGuid = GUID::Generate();
    const GUID oldGuid = GUID::Generate();
    ASSERT_TRUE(Registry().AddRedirect(oldGuid, embedGuid));
    m_Manager->RegisterLoadedAsset(embedGuid, asset);

    EXPECT_EQ(m_Manager->GetAsset(oldGuid), asset);
    EXPECT_EQ(m_Manager->GetAsset(embedGuid), asset);
}

TEST_F(AssetRedirectKeyTest, AFailedLoadOfARenamedAssetIsNotTriedAgain)
{
    const GUID oldGuid = RegisterFile("fail_e.bin");
    Rename("fail_e.bin", "fail_e_renamed.bin");
    const GUID newGuid = Registry().ResolveGuid(oldGuid);
    ASSERT_NE(newGuid, oldGuid) << "the rename added no redirect";

    EXPECT_EQ(Load(oldGuid), nullptr);
    EXPECT_EQ(Load(oldGuid), nullptr);
    EXPECT_EQ(Load(newGuid), nullptr);
    EXPECT_EQ(Decodes(), 1) << "a failed load was tried again on the next ask";
}

// The record's redirect chain reaches the asked id in two hops.
TEST_F(AssetRedirectKeyTest, AnAssetAskedByTheEndOfATwoHopRedirectChainLoadsOnce)
{
    const GUID recordGuid = RegisterFile("count_i.bin");
    const GUID middleGuid = GUID::Generate();
    const GUID endGuid = GUID::Generate();
    ASSERT_TRUE(Registry().AddRedirect(recordGuid, middleGuid));
    ASSERT_TRUE(Registry().AddRedirect(middleGuid, endGuid));

    const SharedPtr<Asset> first = Load(endGuid);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(Load(recordGuid), first);
    EXPECT_EQ(m_Manager->GetAsset(endGuid), first);
    EXPECT_EQ(Decodes(), 1);
}

TEST_F(AssetRedirectKeyTest, AReloadAskedByTheNewIdOfARenamedAssetStarts)
{
    const GUID oldGuid = RegisterFile("count_k.bin");
    ASSERT_NE(Load(oldGuid), nullptr);
    Rename("count_k.bin", "count_k_renamed.bin");
    const GUID newGuid = Registry().ResolveGuid(oldGuid);
    ASSERT_NE(newGuid, oldGuid) << "the rename added no redirect";

    EXPECT_TRUE(m_Manager->RequestAsyncReload(newGuid)) << "the reload found no loaded asset";
}

// A rename in one session and a second rename in the next give a chain that passes through the record.
TEST_F(AssetRedirectKeyTest, AnAssetAskedByAnIdWhoseChainPassesItsRecordLoadsOnce)
{
    const GUID recordGuid = RegisterFile("count_j.bin");
    const GUID headGuid = GUID::Generate();
    const GUID endGuid = GUID::Generate();
    ASSERT_TRUE(Registry().AddRedirect(headGuid, recordGuid));
    ASSERT_TRUE(Registry().AddRedirect(recordGuid, endGuid));

    const SharedPtr<Asset> first = Load(headGuid);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(Load(headGuid), first);
    EXPECT_EQ(m_Manager->GetAsset(headGuid), first);
    EXPECT_EQ(Decodes(), 1);
}

// GetAsset runs every frame; the texture service asks by the new id of a renamed asset.
TEST_F(AssetRedirectKeyTest, AResidentRenamedAssetIsFoundByEachIdWithNoHeapRequest)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const GUID oldGuid = RegisterFile("count_n.bin");
    const SharedPtr<Asset> loaded = Load(oldGuid);
    ASSERT_NE(loaded, nullptr);
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        const SharedPtr<Asset> found = m_Manager->GetAsset(oldGuid);
        const std::uint64_t heapRequests = scope.Count();
        EXPECT_EQ(found, loaded);
        EXPECT_EQ(heapRequests, 0u) << "GetAsset in a project with no redirects";
    }
    Rename("count_n.bin", "count_n_renamed.bin");
    const GUID newGuid = Registry().ResolveGuid(oldGuid);
    ASSERT_NE(newGuid, oldGuid) << "the rename added no redirect";
    // The first ask after a redirect change builds the store's reverse index.
    ASSERT_EQ(m_Manager->GetAsset(oldGuid), loaded);
    ASSERT_EQ(m_Manager->GetAsset(newGuid), loaded);
    {
        const Memory::AllocationCountScope known(Memory::CountWindow::ThisThread);
        EXPECT_FALSE(Registry().FindRedirectsTo(newGuid).empty());
        EXPECT_GE(known.Count(), 1u) << "the counter does not see the engine's heap requests";
    }

    for (const GUID& guid : {oldGuid, newGuid})
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        const SharedPtr<Asset> found = m_Manager->GetAsset(guid);
        const std::uint64_t heapRequests = scope.Count();
        EXPECT_EQ(found, loaded);
        EXPECT_EQ(heapRequests, 0u) << "GetAsset by " << (guid == oldGuid ? "the old id" : "the new id");
    }
}

// The texture service keys its slots by ResolveGuid, which gives the new id of a renamed asset.
TEST_F(AssetRedirectKeyTest, AReloadOfARenamedAssetNamesItsNewId)
{
    const GUID oldGuid = RegisterFile("count_l.bin");
    ASSERT_NE(Load(oldGuid), nullptr);
    Rename("count_l.bin", "count_l_renamed.bin");
    const GUID newGuid = Registry().ResolveGuid(oldGuid);
    ASSERT_NE(newGuid, oldGuid) << "the rename added no redirect";

    std::vector<GUID> named;
    bool reloaded = false;
    const uint32 handle = m_Manager->GetEventDispatcher().AddCallback(
        [&](const AssetEvent& event)
        {
            if (event.EventType != AssetEventType::AssetReloaded)
                return;
            reloaded = true;
            named.push_back(event.AssetGuid);
            named.insert(named.end(), event.RedirectSources.begin(), event.RedirectSources.end());
        });
    m_Manager->SetHotReloadEnabled(true);
    WriteFile(m_Root / "count_l_renamed.bin", "changed payload");
    ASSERT_TRUE(m_Manager->RequestAsyncReload(oldGuid));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!reloaded && std::chrono::steady_clock::now() < deadline)
    {
        m_Manager->Update();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    m_Manager->GetEventDispatcher().RemoveCallback(handle);

    ASSERT_TRUE(reloaded) << "the reload raised no event";
    EXPECT_NE(std::find(named.begin(), named.end(), newGuid), named.end())
        << "a cache that holds the asset under its new id gets no change notice";
    EXPECT_NE(std::find(named.begin(), named.end(), oldGuid), named.end());
}

// A rename in a mounted source: the redirect is in the mount's store, and the project's store has none.
TEST_F(AssetRedirectKeyTest, AnAssetAskedByAnIdRedirectedInAMountedStoreLoadsOnce)
{
    const fs::path mountRoot = m_Tmp / "mount";
    const GUID recordGuid = GUID::Generate();
    const GUID newGuid = GUID::Generate();
    WriteFile(mountRoot / "count_m.bin", "payload");
    const AssetDatabase::AssetDatabasePaths dbPaths = AssetDatabase::GetDefaultPathsForAssetRoot(mountRoot, {}, {});
    WriteFile(dbPaths.authoritativeFile,
              "{\"format\":\"assetdb\",\"version\":2}\n"
              "{\"guid\":\"" + recordGuid.ToString() + "\",\"path\":\"count_m.bin\",\"type\":\"Unknown\",\"missing\":false}\n"
              "{\"redirect_from\":\"" + recordGuid.ToString() + "\",\"redirect_to\":\"" + newGuid.ToString() + "\"}\n");
    AssetSourceDesc mount{};
    mount.Alias = "mount";
    mount.Root = mountRoot;
    mount.DerivedIdentity = false;
    mount.AuthoritativeDbFile = dbPaths.authoritativeFile;
    mount.CacheRoot = dbPaths.cacheRoot;
    mount.Priority = 25;
    mount.RegisterFileWatcher = false;
    ASSERT_TRUE(m_Manager->RegisterSource(mount));
    Registry().WaitForStartupScan("mount");
    ASSERT_TRUE(Registry().RegisterAsset(mountRoot / "count_m.bin", "mount"));
    ASSERT_EQ(Registry().GetAssetGUID(mountRoot / "count_m.bin"), recordGuid) << "the mount took another GUID";
    ASSERT_EQ(Registry().ResolveGuid(recordGuid), newGuid) << "the redirect of the mount is not followed";

    const SharedPtr<Asset> first = Load(newGuid);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(Load(newGuid), first);
    EXPECT_EQ(Decodes(), 1);
    EXPECT_EQ(m_Manager->GetAsset(newGuid), first);
    EXPECT_EQ(m_Manager->GetAsset(recordGuid), first);
}

// A project with no redirects: a registration under an overlapping source gives the path a new GUID for
// the session only. An ask by the GUID from before that finds the loaded asset and decodes nothing.
TEST_F(AssetRedirectKeyTest, AnAssetAskedByItsIdFromBeforeASessionRemapLoadsOnce)
{
    AssetSourceDesc overlap{};
    overlap.Alias = "overlap";
    overlap.Root = m_Root;
    overlap.DerivedIdentity = true;
    overlap.Priority = 50;
    overlap.RegisterFileWatcher = false;
    ASSERT_TRUE(m_Manager->RegisterSource(overlap));
    Registry().WaitForStartupScan("overlap");

    const GUID oldGuid = RegisterFile("count_remap.bin");
    const SharedPtr<Asset> first = Load(oldGuid);
    ASSERT_NE(first, nullptr);
    ASSERT_TRUE(Registry().RegisterAsset(m_Root / "count_remap.bin", "overlap"));
    const GUID newGuid = Registry().GetAssetGUID(m_Root / "count_remap.bin");
    ASSERT_NE(newGuid, oldGuid) << "the overlapping registration did not give the path a new GUID";
    ASSERT_TRUE(Registry().FindRedirectsTo(newGuid).empty()) << "the project store holds a redirect";

    EXPECT_EQ(m_Manager->GetAsset(oldGuid), first);
    EXPECT_TRUE(m_Manager->IsAssetLoaded(oldGuid));
    EXPECT_EQ(Load(oldGuid), first);
    EXPECT_EQ(Decodes(), 1) << "the ask by the GUID from before the remap decoded the file again";
}

// A file that the scan registered keeps its GUID when the watcher reports an edit of it.
TEST_F(AssetRedirectKeyWatchedTest, AnEditOfAScannedAssetKeepsItsId)
{
    const fs::path path = m_Root / "edited.bin";
    const GUID guid = Registry().GetAssetGUID(path);
    ASSERT_FALSE(guid.IsNull()) << "the scan did not register the file";
    ASSERT_NE(Load(guid), nullptr);
    ASSERT_NO_FATAL_FAILURE(StartWatching());

    WriteFile(path, "edited payload");
    ASSERT_TRUE(UpdateUntilLoadedBytes(guid, "edited payload")) << "the edit did not reach the loaded asset";
    EXPECT_EQ(Registry().GetAssetGUID(path), guid);
}

// The editor announces its own rename, so the watcher's notice of it is dropped, also when the
// notice arrives before the call that applies the rename. That call applies it, once.
TEST_F(AssetRedirectKeyWatchedTest, AnAnnouncedRenameIsAppliedOnceByTheCallThatMadeIt)
{
    const fs::path from = m_Root / "renamed.bin";
    const fs::path to = m_Root / "renamed_first.bin";
    const GUID oldGuid = Registry().GetAssetGUID(from);
    ASSERT_FALSE(oldGuid.IsNull()) << "the scan did not register the file";
    ASSERT_NO_FATAL_FAILURE(StartWatching());

    // Shared with the callback, which the watcher's thread can run after an early return.
    const auto changes = std::make_shared<std::atomic<int>>(0);
    const uint32 handle = m_Manager->GetEventDispatcher().AddCallback(
        [changes, oldGuid](const AssetEvent& event)
        {
            if (event.EventType == AssetEventType::AssetModified && event.AssetGuid == oldGuid)
                changes->fetch_add(1, std::memory_order_acq_rel);
        });
    ::TestUtils::FileEventWitness notice(m_Root, to, kAfterTheAssetManager);
    {
        ExpectedAssetWrite move = m_Manager->ExpectWritesUnder(to);
        std::error_code ec;
        fs::rename(from, to, ec);
        ASSERT_FALSE(ec) << ec.message();
        const auto deadline = std::chrono::steady_clock::now() + kLoadTimeout;
        while (notice.Count() == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ASSERT_GT(notice.Count(), 0) << "the watcher did not report the rename";
        EXPECT_EQ(Registry().GetAssetGUID(from), oldGuid) << "the notice of an announced rename moved the binding";
        EXPECT_TRUE(Registry().GetAssetGUID(to).IsNull()) << "the notice of an announced rename registered the file";

        EXPECT_TRUE(m_Manager->RenameAssetPath(from, to));
        move.Report(to);
    }
    m_Manager->GetEventDispatcher().RemoveCallback(handle);

    EXPECT_EQ(Registry().GetAssetGUID(to), oldGuid) << "the rename did not keep the GUID";
    EXPECT_EQ(changes->load(std::memory_order_acquire), 1) << "a holder of the asset got other than one change notice";
}

// In the editor a rename keeps the record under its old GUID for the session. The watcher's
// notices of the rename and of a later edit must not give the file a new GUID, and the edit
// must reach a cache that holds the asset under its old GUID.
TEST_F(AssetRedirectKeyWatchedTest, AnEditOfARenamedAssetKeepsItsIdAndReachesAHolderOfIt)
{
    const fs::path renamed = m_Root / "renamed_now.bin";
    const GUID oldGuid = Registry().GetAssetGUID(m_Root / "renamed.bin");
    ASSERT_FALSE(oldGuid.IsNull()) << "the scan did not register the file";
    ASSERT_NE(Load(oldGuid), nullptr);
    ASSERT_NO_FATAL_FAILURE(StartWatching());

    ::TestUtils::FileEventWitness renameNotice(m_Root, renamed);
    Rename("renamed.bin", "renamed_now.bin");
    ASSERT_NE(Registry().ResolveGuid(oldGuid), oldGuid) << "the rename added no redirect";
    const auto renameDeadline = std::chrono::steady_clock::now() + kLoadTimeout;
    while (renameNotice.Count() == 0 && std::chrono::steady_clock::now() < renameDeadline)
    {
        m_Manager->Update();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_GT(renameNotice.Count(), 0) << "the watcher did not report the rename";
    EXPECT_EQ(Registry().GetAssetGUID(renamed), oldGuid) << "the notice of the rename gave the file a new GUID";

    std::vector<GUID> named;
    const uint32 handle = m_Manager->GetEventDispatcher().AddCallback(
        [&](const AssetEvent& event)
        {
            if (event.EventType != AssetEventType::AssetReloaded)
                return;
            named.push_back(event.AssetGuid);
            named.insert(named.end(), event.RedirectSources.begin(), event.RedirectSources.end());
        });
    WriteFile(renamed, "edited payload");
    const bool reloaded = UpdateUntilLoadedBytes(oldGuid, "edited payload");
    m_Manager->GetEventDispatcher().RemoveCallback(handle);

    ASSERT_TRUE(reloaded) << "the edit did not reach the asset that the old GUID names";
    EXPECT_EQ(Registry().GetAssetGUID(renamed), oldGuid) << "the notice of the edit gave the file a new GUID";
    EXPECT_NE(std::find(named.begin(), named.end(), oldGuid), named.end())
        << "a cache that holds the asset under its old GUID gets no change notice";
}
