#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "AssetDatabase/AssetDatabasePaths.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/BinaryAsset.h"
#include "Assets/ParserRegistry.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "TestTempDir.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace
{

using namespace GameEngine;
namespace fs = std::filesystem;

constexpr auto kHeldDecodeTimeout = std::chrono::seconds(20);

::testing::AssertionResult PathsEquivalent(const fs::path& actual, const fs::path& expected)
{
    std::error_code ec;
    if (fs::equivalent(actual, expected, ec) && !ec)
        return ::testing::AssertionSuccess();
    return ::testing::AssertionFailure()
           << "actual=" << actual.string() << " expected=" << expected.string()
           << (ec ? (" (" + ec.message() + ")") : "");
}

void WriteBinaryFile(const fs::path& path, std::string_view bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(stream.is_open()) << "failed to open " << path;
    stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    ASSERT_TRUE(stream.good()) << "failed to write " << path;
}

std::string ReadBinaryBytes(const SharedPtr<Asset>& asset)
{
    const auto* binary = dynamic_cast<const BinaryAsset*>(asset.get());
    if (!binary || !binary->GetData())
        return {};
    return std::string(reinterpret_cast<const char*>(binary->GetData()), binary->GetDataSize());
}

class HeldSyncAsset final : public Asset
{
  public:
    HeldSyncAsset(const GUID& guid, const fs::path& path) : Asset(guid, AssetType::Unknown, path) {}

    bool Load() override
    {
        SetState(AssetState::Loaded);
        return true;
    }

    bool LoadFromData(std::span<const uint8>) override { return Load(); }
    void Unload() override { SetState(AssetState::Unloaded); }
};

// Holds one decode until the gate opens, so renames can run while the load is in m_InFlight.
class HeldSyncAssetParser final : public AssetParser
{
  public:
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".held"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "HeldSyncAssetParser"; }

    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager&) override
    {
        Entered.set_value();
        if (Gate.wait_for(kHeldDecodeTimeout) != std::future_status::ready)
            ADD_FAILURE() << "held decode gate timed out";
        return AssetParseResult(std::make_shared<HeldSyncAsset>(metadata.Guid, metadata.Path));
    }

    std::promise<void> Entered;
    std::shared_future<void> Gate;
};

struct PromiseGuard
{
    std::promise<void> Promise;
    bool Signaled = false;

    void Release()
    {
        if (!Signaled)
        {
            Signaled = true;
            Promise.set_value();
        }
    }

    ~PromiseGuard() { Release(); }
};

bool RenameOnPoolWorker(JobSystem::WorkStealingThreadPool& pool, AssetManager& manager, const fs::path& oldPath,
                        const fs::path& newPath)
{
    const std::thread::id ownerThread = std::this_thread::get_id();
    std::atomic<bool> ranOffOwner{false};
    std::atomic<bool> renamed{false};

    JobSystem::TaskHandle task = pool.Submit(
        [&manager, oldPath, newPath, ownerThread, &ranOffOwner, &renamed]()
        {
            ranOffOwner.store(std::this_thread::get_id() != ownerThread, std::memory_order_release);
            renamed.store(manager.RenameAssetPath(oldPath, newPath), std::memory_order_release);
        });
    task.Wait();
    EXPECT_TRUE(ranOffOwner.load(std::memory_order_acquire)) << "worker task ran on the owner thread";
    return renamed.load(std::memory_order_acquire);
}

bool RenameAndWriteOnPoolWorker(JobSystem::WorkStealingThreadPool& pool, AssetManager& manager,
                                const fs::path& oldPath, const fs::path& newPath, std::string_view newBytes)
{
    const std::thread::id ownerThread = std::this_thread::get_id();
    std::atomic<bool> ranOffOwner{false};
    std::atomic<bool> renamed{false};
    const std::string payload(newBytes);

    JobSystem::TaskHandle task = pool.Submit(
        [&manager, oldPath, newPath, payload, ownerThread, &ranOffOwner, &renamed]()
        {
            ranOffOwner.store(std::this_thread::get_id() != ownerThread, std::memory_order_release);
            renamed.store(manager.RenameAssetPath(oldPath, newPath), std::memory_order_release);
            ExpectedAssetWrite write = manager.ExpectWrite(newPath);
            WriteBinaryFile(newPath, payload);
            write.Report(newPath);
        });
    task.Wait();
    EXPECT_TRUE(ranOffOwner.load(std::memory_order_acquire)) << "worker task ran on the owner thread";
    return renamed.load(std::memory_order_acquire);
}

class AssetRenameOwnerThreadTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_TempDir = std::make_unique<TestUtils::ScopedTempDir>(
            TestUtils::MakeUniqueTempDirectory("ge_asset_rename_owner"));
        m_Root = m_TempDir->Path() / "Assets";
        fs::create_directories(m_Root);

        m_Pool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        m_ReadQueue = std::make_unique<FileSystem::FileReadQueue>(*m_Pool);
        m_Manager = std::make_unique<AssetManager>();
        ASSERT_TRUE(m_Manager->Initialize(m_ReadQueue.get()));

        AssetSourceDesc project{};
        project.Alias = "project";
        project.Root = m_Root;
        project.DerivedIdentity = true;
        project.RequiresScan = false;
        project.RegisterFileWatcher = false;
        project.Priority = 100;
        ASSERT_TRUE(m_Manager->RegisterSource(project));
    }

    void TearDown() override
    {
        if (m_Manager)
            m_Manager->Shutdown();
        m_Manager.reset();
        m_ReadQueue.reset();
        if (m_Pool)
            m_Pool->Shutdown();
        m_Pool.reset();
        m_TempDir.reset();
    }

    GUID RegisterAndCreateFile(const fs::path& relativePath, std::string_view bytes = "payload")
    {
        const fs::path fullPath = m_Root / relativePath;
        WriteBinaryFile(fullPath, bytes);
        EXPECT_TRUE(m_Manager->GetRegistry().RegisterAsset(fullPath));
        return m_Manager->GetRegistry().GetAssetGUID(fullPath);
    }

    SharedPtr<Asset> LoadAssetBlocking(const GUID& guid)
    {
        AssetFuture future = m_Manager->LoadAssetAsync(guid, AssetLoadPriority::High);
        return future.get();
    }

    bool RenameOnWorkerThread(const fs::path& oldPath, const fs::path& newPath)
    {
        return RenameOnPoolWorker(*m_Pool, *m_Manager, oldPath, newPath);
    }

    std::unique_ptr<TestUtils::ScopedTempDir> m_TempDir;
    fs::path m_Root;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_Pool;
    std::unique_ptr<FileSystem::FileReadQueue> m_ReadQueue;
    std::unique_ptr<AssetManager> m_Manager;
};

} // namespace

TEST_F(AssetRenameOwnerThreadTests, WorkerThreadRenameDefersAssetPathAndNameUntilOwnerUpdate)
{
    const GUID guid = RegisterAndCreateFile("BeforeCase.bin", "v1");
    ASSERT_FALSE(guid.IsNull());
    const SharedPtr<Asset> asset = LoadAssetBlocking(guid);
    ASSERT_NE(asset, nullptr);
    const AssetPath initialPath = asset->GetPath();
    ASSERT_EQ(asset->GetName(), "BeforeCase");

    const fs::path oldPath = m_Root / "BeforeCase.bin";
    const fs::path newPath = m_Root / "AfterCase.bin";
    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();

    ASSERT_TRUE(RenameOnWorkerThread(oldPath, newPath));

    // Before Update(): the registry already moved, while the resident asset stays untouched off-thread.
    EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(newPath), guid);
    EXPECT_TRUE(m_Manager->GetRegistry().GetAssetGUID(oldPath).IsNull());
    EXPECT_EQ(asset->GetPath(), initialPath) << "worker thread mutated Asset::m_Path off the owner thread";
    EXPECT_EQ(asset->GetName(), "BeforeCase") << "worker thread mutated Asset::m_Name off the owner thread";

    // After Update() on the owner thread: the resident asset reflects the new path and spelling.
    m_Manager->Update();
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), newPath)) << "asset path was not synced in Update()";
    EXPECT_EQ(asset->GetName(), "AfterCase");
    EXPECT_EQ(m_Manager->ReloadAssetNow(guid), ReloadOutcome::Reloaded);
}

TEST_F(AssetRenameOwnerThreadTests, RapidWorkerRenamesCoalesceToLatestPathAndNameOnUpdate)
{
    const GUID guid = RegisterAndCreateFile("Alpha.bin", "v1");
    ASSERT_FALSE(guid.IsNull());
    const SharedPtr<Asset> asset = LoadAssetBlocking(guid);
    ASSERT_NE(asset, nullptr);
    const AssetPath initialPath = asset->GetPath();
    ASSERT_EQ(asset->GetName(), "Alpha");

    const fs::path pathA = m_Root / "Alpha.bin";
    const fs::path pathB = m_Root / "Beta.bin";
    const fs::path pathC = m_Root / "GammaCase.bin";
    std::error_code ec;
    fs::rename(pathA, pathB, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnWorkerThread(pathA, pathB));

    fs::rename(pathB, pathC, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnWorkerThread(pathB, pathC));

    EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(pathC), guid);
    EXPECT_TRUE(m_Manager->GetRegistry().GetAssetGUID(pathA).IsNull());
    EXPECT_TRUE(m_Manager->GetRegistry().GetAssetGUID(pathB).IsNull());
    EXPECT_EQ(asset->GetPath(), initialPath);
    EXPECT_EQ(asset->GetName(), "Alpha");

    m_Manager->Update();
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), pathC));
    EXPECT_EQ(asset->GetName(), "GammaCase");
}

TEST_F(AssetRenameOwnerThreadTests, WorkerThreadFolderRenameDefersNestedAssetSyncUntilUpdate)
{
    const GUID topGuid = RegisterAndCreateFile(fs::path("Props") / "Crate.bin", "crate");
    const GUID nestedGuid = RegisterAndCreateFile(fs::path("Props") / "Rocks" / "Boulder.bin", "boulder");
    ASSERT_FALSE(topGuid.IsNull());
    ASSERT_FALSE(nestedGuid.IsNull());

    const SharedPtr<Asset> topAsset = LoadAssetBlocking(topGuid);
    const SharedPtr<Asset> nestedAsset = LoadAssetBlocking(nestedGuid);
    ASSERT_NE(topAsset, nullptr);
    ASSERT_NE(nestedAsset, nullptr);
    const AssetPath initialTopPath = topAsset->GetPath();
    const AssetPath initialNestedPath = nestedAsset->GetPath();

    const fs::path oldFolder = m_Root / "Props";
    const fs::path newFolder = m_Root / "Scenery";
    std::error_code ec;
    fs::rename(oldFolder, newFolder, ec);
    ASSERT_FALSE(ec) << ec.message();

    ASSERT_TRUE(RenameOnWorkerThread(oldFolder, newFolder));

    EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(newFolder / "Crate.bin"), topGuid);
    EXPECT_EQ(m_Manager->GetRegistry().GetAssetGUID(newFolder / "Rocks" / "Boulder.bin"), nestedGuid);
    EXPECT_EQ(topAsset->GetPath(), initialTopPath);
    EXPECT_EQ(nestedAsset->GetPath(), initialNestedPath);

    m_Manager->Update();
    EXPECT_TRUE(PathsEquivalent(topAsset->GetPath(), newFolder / "Crate.bin"));
    EXPECT_TRUE(PathsEquivalent(nestedAsset->GetPath(), newFolder / "Rocks" / "Boulder.bin"));
}

TEST_F(AssetRenameOwnerThreadTests, OwnerThreadRenameUpdatesAssetSynchronouslyBeforeUpdate)
{
    const GUID guid = RegisterAndCreateFile("SyncOld.bin", "v1");
    ASSERT_FALSE(guid.IsNull());
    const SharedPtr<Asset> asset = LoadAssetBlocking(guid);
    ASSERT_NE(asset, nullptr);

    const fs::path oldPath = m_Root / "SyncOld.bin";
    const fs::path newPath = m_Root / "SyncNew.bin";
    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();

    ASSERT_TRUE(m_Manager->RenameAssetPath(oldPath, newPath));
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), newPath));
    EXPECT_EQ(asset->GetName(), "SyncNew");

    // Warm Update() so the zero-allocation check below detects any un-erased queued sync.
    m_Manager->Update();
    m_Manager->Update();

    // A later owner-thread rename supersedes and erases a queued worker rename before Update().
    const fs::path midPath = m_Root / "QueuedMid.bin";
    const fs::path finalPath = m_Root / "FinalCase.bin";
    fs::rename(newPath, midPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnWorkerThread(newPath, midPath));
    EXPECT_EQ(asset->GetName(), "SyncNew");

    fs::rename(midPath, finalPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(m_Manager->RenameAssetPath(midPath, finalPath));
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), finalPath));
    EXPECT_EQ(asset->GetName(), "FinalCase");

    if (Memory::Testing::kEngineAllocationsCounted)
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        m_Manager->Update();
        EXPECT_EQ(probe.Count(), 0u) << "owner-thread rename left a stale pending path sync";
    }
    else
    {
        m_Manager->Update();
    }
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), finalPath));
    EXPECT_EQ(asset->GetName(), "FinalCase");
}

TEST_F(AssetRenameOwnerThreadTests, WorkerRenameSyncsPathBeforeHotReloadReadsFileInUpdate)
{
    m_Manager->SetHotReloadEnabled(true);
    const GUID guid = RegisterAndCreateFile("HotOld.bin", "old-bytes");
    ASSERT_FALSE(guid.IsNull());
    const SharedPtr<Asset> asset = LoadAssetBlocking(guid);
    ASSERT_NE(asset, nullptr);
    ASSERT_EQ(ReadBinaryBytes(asset), "old-bytes");
    const AssetPath initialPath = asset->GetPath();

    const fs::path oldPath = m_Root / "HotOld.bin";
    const fs::path newPath = m_Root / "HotNew.bin";
    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();

    ASSERT_TRUE(RenameAndWriteOnPoolWorker(*m_Pool, *m_Manager, oldPath, newPath, "new-bytes"));

    EXPECT_EQ(asset->GetPath(), initialPath);
    EXPECT_EQ(asset->GetName(), "HotOld");
    EXPECT_EQ(ReadBinaryBytes(asset), "old-bytes");

    fs::path reloadedEventPath;
    const uint32 handle = m_Manager->GetEventDispatcher().AddCallback(
        [guid, &reloadedEventPath](const AssetEvent& event)
        {
            if (event.EventType == AssetEventType::AssetReloaded && event.AssetGuid == guid)
                reloadedEventPath = event.AssetPath;
        });
    m_Manager->Update();
    m_Manager->GetEventDispatcher().RemoveCallback(handle);

    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), newPath));
    EXPECT_EQ(asset->GetName(), "HotNew");
    EXPECT_EQ(ReadBinaryBytes(asset), "new-bytes");
    ASSERT_FALSE(reloadedEventPath.empty());
    EXPECT_TRUE(PathsEquivalent(reloadedEventPath, newPath));
}

// A worker rename + reload mark arriving after top-of-Update DrainPendingPathSyncs()
// (simulated inside DrainPendingEjects()) must still sync before FilesChanged and Reload().
TEST_F(AssetRenameOwnerThreadTests, CheckForReloadsSyncsPathQueuedAfterTopOfUpdateBeforeReloading)
{
    m_Manager->SetHotReloadEnabled(true);
    const GUID targetGuid = RegisterAndCreateFile("ToctouOld.bin", "old-bytes");
    ASSERT_FALSE(targetGuid.IsNull());
    const SharedPtr<Asset> targetAsset = LoadAssetBlocking(targetGuid);
    ASSERT_NE(targetAsset, nullptr);
    ASSERT_EQ(ReadBinaryBytes(targetAsset), "old-bytes");

    const fs::path hookRoot = m_TempDir->Path() / "HookSrc";
    fs::create_directories(hookRoot);
    AssetSourceDesc hookSource{};
    hookSource.Alias = "hook";
    hookSource.Root = hookRoot;
    hookSource.DerivedIdentity = true;
    hookSource.RequiresScan = false;
    hookSource.RegisterFileWatcher = false;
    hookSource.Priority = 50;
    ASSERT_TRUE(m_Manager->RegisterSource(hookSource));

    PromiseGuard gate;
    auto parser = std::make_shared<HeldSyncAssetParser>();
    parser->Gate = gate.Promise.get_future().share();
    std::future<void> entered = parser->Entered.get_future();
    ASSERT_TRUE(m_Manager->GetParserRegistry().RegisterParser(parser, parser->GetPriority()));

    const fs::path hookFile = hookRoot / "gate.held";
    WriteBinaryFile(hookFile, "hook");
    ASSERT_TRUE(m_Manager->GetRegistry().RegisterAsset(hookFile, "hook"));
    const GUID hookGuid = m_Manager->GetRegistry().GetAssetGUID(hookFile);
    ASSERT_FALSE(hookGuid.IsNull());

    AssetFuture hookLoad = m_Manager->LoadAssetAsync(hookGuid, AssetLoadPriority::High);
    ASSERT_EQ(entered.wait_for(kHeldDecodeTimeout), std::future_status::ready);

    const fs::path oldPath = m_Root / "ToctouOld.bin";
    const fs::path newPath = m_Root / "ToctouNew.bin";
    bool hookRan = false;
    bool hookRenamed = false;
    ASSERT_TRUE(m_Manager->BeginUnregisterSource(
        "hook",
        [this, oldPath, newPath, &hookRan, &hookRenamed](bool ok)
        {
            hookRan = ok;
            std::error_code renameEc;
            fs::rename(oldPath, newPath, renameEc);
            EXPECT_FALSE(renameEc) << renameEc.message();
            hookRenamed = RenameAndWriteOnPoolWorker(*m_Pool, *m_Manager, oldPath, newPath, "new-bytes");
        }));
    ASSERT_FALSE(hookRan) << "eject finished before Update()";

    gate.Release();
    EXPECT_EQ(hookLoad.get(), nullptr);

    fs::path pathAtFilesChanged;
    String nameAtFilesChanged;
    const EventSubscription filesChanged = m_Manager->FilesChanged.Subscribe(
        [targetGuid, &targetAsset, &pathAtFilesChanged, &nameAtFilesChanged](std::span<const GUID> changed)
        {
            if (std::find(changed.begin(), changed.end(), targetGuid) != changed.end())
            {
                pathAtFilesChanged = targetAsset->GetPath();
                nameAtFilesChanged = targetAsset->GetName();
            }
        });

    m_Manager->Update();

    ASSERT_TRUE(hookRan);
    ASSERT_TRUE(hookRenamed);
    ASSERT_FALSE(pathAtFilesChanged.empty()) << "FilesChanged did not observe the renamed asset";
    EXPECT_TRUE(PathsEquivalent(pathAtFilesChanged, newPath));
    EXPECT_EQ(nameAtFilesChanged, "ToctouNew");
    EXPECT_TRUE(PathsEquivalent(targetAsset->GetPath(), newPath));
    EXPECT_EQ(targetAsset->GetName(), "ToctouNew");
    EXPECT_EQ(ReadBinaryBytes(targetAsset), "new-bytes");
}

TEST_F(AssetRenameOwnerThreadTests, WorkerRenameDuringInFlightLoadSyncsOnceLoadCompletes)
{
    PromiseGuard gate;
    auto parser = std::make_shared<HeldSyncAssetParser>();
    parser->Gate = gate.Promise.get_future().share();
    std::future<void> entered = parser->Entered.get_future();
    ASSERT_TRUE(m_Manager->GetParserRegistry().RegisterParser(parser, parser->GetPriority()));

    const GUID guid = RegisterAndCreateFile("InFlightOld.held", "v1");
    ASSERT_FALSE(guid.IsNull());

    AssetFuture load = m_Manager->LoadAssetAsync(guid, AssetLoadPriority::High);
    ASSERT_EQ(entered.wait_for(kHeldDecodeTimeout), std::future_status::ready);

    const fs::path oldPath = m_Root / "InFlightOld.held";
    const fs::path newPath = m_Root / "InFlightNew.held";
    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnWorkerThread(oldPath, newPath));

    // Update() while still in flight must retain the pending path sync instead of dropping it.
    m_Manager->Update();

    gate.Release();
    const SharedPtr<Asset> asset = load.get();
    ASSERT_NE(asset, nullptr);
    EXPECT_EQ(asset->GetName(), "InFlightOld");

    m_Manager->Update();
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), newPath));
    EXPECT_EQ(asset->GetName(), "InFlightNew");
}

TEST_F(AssetRenameOwnerThreadTests, OwnerRenameDuringInFlightLoadSyncsOnceLoadCompletes)
{
    PromiseGuard gate;
    auto parser = std::make_shared<HeldSyncAssetParser>();
    parser->Gate = gate.Promise.get_future().share();
    std::future<void> entered = parser->Entered.get_future();
    ASSERT_TRUE(m_Manager->GetParserRegistry().RegisterParser(parser, parser->GetPriority()));

    const GUID guid = RegisterAndCreateFile("OwnerFlightOld.held", "v1");
    ASSERT_FALSE(guid.IsNull());

    AssetFuture load = m_Manager->LoadAssetAsync(guid, AssetLoadPriority::High);
    ASSERT_EQ(entered.wait_for(kHeldDecodeTimeout), std::future_status::ready);

    const fs::path oldPath = m_Root / "OwnerFlightOld.held";
    const fs::path newPath = m_Root / "OwnerFlightNew.held";
    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(m_Manager->RenameAssetPath(oldPath, newPath));

    m_Manager->Update();

    gate.Release();
    const SharedPtr<Asset> asset = load.get();
    ASSERT_NE(asset, nullptr);
    EXPECT_EQ(asset->GetName(), "OwnerFlightOld");

    m_Manager->Update();
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), newPath));
    EXPECT_EQ(asset->GetName(), "OwnerFlightNew");
}

TEST_F(AssetRenameOwnerThreadTests, PendingPathSyncFollowsGuidRemapEvenAfterOldPathReclaimed)
{
    const GUID oldGuid = RegisterAndCreateFile("RemapOld.bin", "v1");
    ASSERT_FALSE(oldGuid.IsNull());
    const SharedPtr<Asset> asset = LoadAssetBlocking(oldGuid);
    ASSERT_NE(asset, nullptr);
    const AssetPath initialPath = asset->GetPath();

    const fs::path oldPath = m_Root / "RemapOld.bin";
    const fs::path newPath = m_Root / "RemapNew.bin";
    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();

    ASSERT_TRUE(RenameOnWorkerThread(oldPath, newPath));
    ASSERT_TRUE(m_Manager->GetRegistry().RegisterAsset(newPath, "project"));
    const GUID remappedGuid = m_Manager->GetRegistry().GetAssetGUID(newPath);
    ASSERT_NE(remappedGuid, oldGuid);

    // Reclaim oldPath so the stale session alias for oldGuid retires before Update().
    WriteBinaryFile(oldPath, "fresh-replacement");
    ASSERT_TRUE(m_Manager->GetRegistry().RegisterAsset(oldPath));
    ASSERT_EQ(m_Manager->GetRegistry().GetAssetGUID(oldPath), oldGuid);
    ASSERT_EQ(m_Manager->GetRegistry().ResolveSessionAlias(oldGuid), oldGuid);

    EXPECT_EQ(asset->GetPath(), initialPath);
    EXPECT_EQ(asset->GetName(), "RemapOld");

    m_Manager->Update();
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), newPath));
    EXPECT_EQ(asset->GetName(), "RemapNew");
}

TEST_F(AssetRenameOwnerThreadTests, FinishEjectRemovesQueuedPendingPathSyncs)
{
    const fs::path ejectRoot = m_TempDir->Path() / "EjectSrc";
    fs::create_directories(ejectRoot);
    AssetSourceDesc ejectSource{};
    ejectSource.Alias = "eject_src";
    ejectSource.Root = ejectRoot;
    ejectSource.DerivedIdentity = true;
    ejectSource.RequiresScan = false;
    ejectSource.RegisterFileWatcher = false;
    ejectSource.Priority = 50;
    ASSERT_TRUE(m_Manager->RegisterSource(ejectSource));

    const fs::path oldPath = ejectRoot / "EjectOld.bin";
    const fs::path newPath = ejectRoot / "EjectNew.bin";
    WriteBinaryFile(oldPath, "v1");
    ASSERT_TRUE(m_Manager->GetRegistry().RegisterAsset(oldPath, "eject_src"));
    const GUID guid = m_Manager->GetRegistry().GetAssetGUID(oldPath);
    ASSERT_FALSE(guid.IsNull());

    const SharedPtr<Asset> asset = LoadAssetBlocking(guid);
    ASSERT_NE(asset, nullptr);
    const AssetPath initialPath = asset->GetPath();

    m_Manager->Update();
    m_Manager->Update();

    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnWorkerThread(oldPath, newPath));

    bool unregistered = false;
    ASSERT_TRUE(m_Manager->BeginUnregisterSource("eject_src", [&unregistered](bool ok) { unregistered = ok; }));
    ASSERT_TRUE(unregistered);

    if (Memory::Testing::kEngineAllocationsCounted)
    {
        const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
        m_Manager->Update();
        EXPECT_EQ(probe.Count(), 0u) << "FinishEject left a stale pending path sync";
    }
    else
    {
        m_Manager->Update();
    }
    EXPECT_EQ(asset->GetPath(), initialPath);
    EXPECT_EQ(asset->GetName(), "EjectOld");
}

TEST_F(AssetRenameOwnerThreadTests, InitializeUpdatesOwnerThreadFromConstructingThread)
{
    const std::thread::id testThread = std::this_thread::get_id();
    std::atomic<bool> constructedOffTestThread{false};
    std::unique_ptr<AssetManager> manager;

    JobSystem::TaskHandle ctorTask = m_Pool->Submit(
        [&manager, testThread, &constructedOffTestThread]()
        {
            constructedOffTestThread.store(std::this_thread::get_id() != testThread, std::memory_order_release);
            manager = std::make_unique<AssetManager>();
        });
    ctorTask.Wait();
    ASSERT_TRUE(constructedOffTestThread.load(std::memory_order_acquire));
    ASSERT_NE(manager, nullptr);

    ASSERT_TRUE(manager->Initialize(m_ReadQueue.get()));
    const fs::path initRoot = m_TempDir->Path() / "InitOwner";
    fs::create_directories(initRoot);
    AssetSourceDesc source{};
    source.Alias = "project";
    source.Root = initRoot;
    source.DerivedIdentity = true;
    source.RequiresScan = false;
    source.RegisterFileWatcher = false;
    source.Priority = 100;
    ASSERT_TRUE(manager->RegisterSource(source));

    const fs::path oldPath = initRoot / "InitOld.bin";
    const fs::path inlinePath = initRoot / "InitInline.bin";
    const fs::path workerPath = initRoot / "InitWorker.bin";
    WriteBinaryFile(oldPath, "v1");
    ASSERT_TRUE(manager->GetRegistry().RegisterAsset(oldPath));
    const GUID guid = manager->GetRegistry().GetAssetGUID(oldPath);
    ASSERT_FALSE(guid.IsNull());

    const SharedPtr<Asset> asset = manager->LoadAssetAsync(guid, AssetLoadPriority::High).get();
    ASSERT_NE(asset, nullptr);

    // Initialize() moved ownership to the test thread, so its rename updates synchronously.
    std::error_code ec;
    fs::rename(oldPath, inlinePath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(manager->RenameAssetPath(oldPath, inlinePath));
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), inlinePath));
    EXPECT_EQ(asset->GetName(), "InitInline");

    // A pool worker is not the Initialize() thread, so its rename defers until Update().
    fs::rename(inlinePath, workerPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnPoolWorker(*m_Pool, *manager, inlinePath, workerPath));
    EXPECT_EQ(asset->GetName(), "InitInline");

    manager->Update();
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), workerPath));
    EXPECT_EQ(asset->GetName(), "InitWorker");
    manager->Shutdown();
}

TEST_F(AssetRenameOwnerThreadTests, WorkerReplaceStyleRenameRestoresAndSyncsTargetIdentityAcrossUpdate)
{
    const fs::path storeRoot = m_TempDir->Path() / "StoreProject";
    fs::create_directories(storeRoot);
    const AssetDatabase::AssetDatabasePaths dbPaths = AssetDatabase::GetDefaultPathsForAssetRoot(storeRoot, {}, {});

    AssetManager manager;
    ASSERT_TRUE(manager.Initialize(m_ReadQueue.get()));
    AssetSourceDesc project{};
    project.Alias = "project";
    project.Root = storeRoot;
    project.DerivedIdentity = true;
    project.AuthoritativeDbFile = dbPaths.authoritativeFile;
    project.CacheRoot = dbPaths.cacheRoot;
    project.RequiresScan = false;
    project.RegisterFileWatcher = false;
    project.Priority = 100;
    ASSERT_TRUE(manager.RegisterSource(project));

    auto& registry = manager.GetRegistry();
    const fs::path targetPath = storeRoot / "target.bin";
    const fs::path tempPath = storeRoot / "temp.bin";
    const fs::path targetUpperPath = storeRoot / "TARGET.bin";
    WriteBinaryFile(targetPath, "v1");
    ASSERT_TRUE(registry.RegisterAsset(targetPath));
    const GUID targetGuid = registry.GetAssetGUID(targetPath);
    ASSERT_FALSE(targetGuid.IsNull());

    const SharedPtr<Asset> targetAsset = manager.LoadAssetAsync(targetGuid, AssetLoadPriority::High).get();
    ASSERT_NE(targetAsset, nullptr);
    ASSERT_EQ(targetAsset->GetName(), "target");

    WriteBinaryFile(tempPath, "v2");
    ASSERT_TRUE(registry.RegisterAsset(tempPath));
    const GUID tempGuid = registry.GetAssetGUID(tempPath);
    ASSERT_FALSE(tempGuid.IsNull());
    ASSERT_NE(tempGuid, targetGuid);

    // Simulate a lingering safe-save temp replacing a target whose live registration was dropped.
    std::error_code ec;
    fs::remove(targetPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(registry.TryUnregisterAssetByPath(targetPath));
    fs::rename(tempPath, targetUpperPath, ec);
    ASSERT_FALSE(ec) << ec.message();

    ASSERT_TRUE(RenameOnPoolWorker(*m_Pool, manager, tempPath, targetUpperPath));
    EXPECT_EQ(registry.GetAssetGUID(targetUpperPath), targetGuid);
    EXPECT_TRUE(registry.GetAssetGUID(tempPath).IsNull());
    EXPECT_EQ(targetAsset->GetName(), "target") << "worker thread mutated restored target off the owner thread";

    manager.Update();
    EXPECT_TRUE(PathsEquivalent(targetAsset->GetPath(), targetUpperPath));
    EXPECT_EQ(targetAsset->GetName(), "TARGET");
    EXPECT_EQ(manager.ReloadAssetNow(targetGuid), ReloadOutcome::Reloaded);
    EXPECT_EQ(ReadBinaryBytes(targetAsset), "v2");
    manager.Shutdown();
}

TEST_F(AssetRenameOwnerThreadTests, SteadyStateUpdateAfterPathSyncDoesNotAllocate)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    const GUID guid = RegisterAndCreateFile("SteadyOld.bin", "v1");
    ASSERT_FALSE(guid.IsNull());
    const SharedPtr<Asset> asset = LoadAssetBlocking(guid);
    ASSERT_NE(asset, nullptr);

    const fs::path oldPath = m_Root / "SteadyOld.bin";
    const fs::path newPath = m_Root / "SteadyNew.bin";
    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();

    ASSERT_TRUE(RenameOnWorkerThread(oldPath, newPath));
    m_Manager->Update();
    m_Manager->Update();

    const Memory::AllocationCountScope probe(Memory::CountWindow::ThisThread);
    m_Manager->Update();
    EXPECT_EQ(probe.Count(), 0u);
}

TEST_F(AssetRenameOwnerThreadTests, PendingPathSyncFlagSurvivesPartialEraseAndRequeue)
{
    const GUID keepGuid = RegisterAndCreateFile("KeepOld.bin", "v1");
    ASSERT_FALSE(keepGuid.IsNull());
    const SharedPtr<Asset> keepAsset = LoadAssetBlocking(keepGuid);
    ASSERT_NE(keepAsset, nullptr);

    // Start from an idle Update() where the pending-sync flag is false.
    m_Manager->Update();

    PromiseGuard gate;
    auto parser = std::make_shared<HeldSyncAssetParser>();
    parser->Gate = gate.Promise.get_future().share();
    std::future<void> entered = parser->Entered.get_future();
    ASSERT_TRUE(m_Manager->GetParserRegistry().RegisterParser(parser, parser->GetPriority()));

    const GUID deferredGuid = RegisterAndCreateFile("DeferredOld.held", "v1");
    ASSERT_FALSE(deferredGuid.IsNull());
    AssetFuture deferredLoad = m_Manager->LoadAssetAsync(deferredGuid, AssetLoadPriority::High);
    ASSERT_EQ(entered.wait_for(kHeldDecodeTimeout), std::future_status::ready);

    const fs::path deferredOld = m_Root / "DeferredOld.held";
    const fs::path deferredNew = m_Root / "DeferredNew.held";
    const fs::path keepOld = m_Root / "KeepOld.bin";
    const fs::path keepMid = m_Root / "KeepMid.bin";
    const fs::path keepFinal = m_Root / "KeepFinal.bin";
    const fs::path keepRearmed = m_Root / "KeepRearmed.bin";

    std::error_code ec;
    fs::rename(deferredOld, deferredNew, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnWorkerThread(deferredOld, deferredNew));

    fs::rename(keepOld, keepMid, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnWorkerThread(keepOld, keepMid));

    // Owner-thread rename erases keepGuid while deferredGuid stays queued; the flag must stay set.
    fs::rename(keepMid, keepFinal, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(m_Manager->RenameAssetPath(keepMid, keepFinal));
    EXPECT_TRUE(PathsEquivalent(keepAsset->GetPath(), keepFinal));
    EXPECT_EQ(keepAsset->GetName(), "KeepFinal");

    // First Update() drains and clears the flag, then ApplyPendingPathSyncs re-queues deferredGuid and must re-arm it.
    m_Manager->Update();

    gate.Release();
    const SharedPtr<Asset> deferredAsset = deferredLoad.get();
    ASSERT_NE(deferredAsset, nullptr);
    EXPECT_EQ(deferredAsset->GetName(), "DeferredOld");

    m_Manager->Update();
    EXPECT_TRUE(PathsEquivalent(deferredAsset->GetPath(), deferredNew));
    EXPECT_EQ(deferredAsset->GetName(), "DeferredNew");

    // After draining to empty, a later worker rename must arm the flag again.
    fs::rename(keepFinal, keepRearmed, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnWorkerThread(keepFinal, keepRearmed));
    EXPECT_EQ(keepAsset->GetName(), "KeepFinal");

    m_Manager->Update();
    EXPECT_TRUE(PathsEquivalent(keepAsset->GetPath(), keepRearmed));
    EXPECT_EQ(keepAsset->GetName(), "KeepRearmed");
}

TEST_F(AssetRenameOwnerThreadTests, FinishEjectKeepsPathSyncsQueuedForOtherSources)
{
    const fs::path ejectRoot = m_TempDir->Path() / "EjectSrc";
    fs::create_directories(ejectRoot);
    AssetSourceDesc ejectSource{};
    ejectSource.Alias = "eject_src";
    ejectSource.Root = ejectRoot;
    ejectSource.DerivedIdentity = true;
    ejectSource.RequiresScan = false;
    ejectSource.RegisterFileWatcher = false;
    ejectSource.Priority = 50;
    ASSERT_TRUE(m_Manager->RegisterSource(ejectSource));

    // An ejected source with no assets never reaches FinishEject.
    const fs::path ejectedPath = ejectRoot / "Ejected.bin";
    WriteBinaryFile(ejectedPath, "v1");
    ASSERT_TRUE(m_Manager->GetRegistry().RegisterAsset(ejectedPath, "eject_src"));

    const GUID guid = RegisterAndCreateFile("StayOld.bin", "v1");
    ASSERT_FALSE(guid.IsNull());
    const SharedPtr<Asset> asset = LoadAssetBlocking(guid);
    ASSERT_NE(asset, nullptr);

    const fs::path oldPath = m_Root / "StayOld.bin";
    const fs::path newPath = m_Root / "StayNew.bin";
    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(RenameOnWorkerThread(oldPath, newPath));

    bool unregistered = false;
    ASSERT_TRUE(m_Manager->BeginUnregisterSource("eject_src", [&unregistered](bool ok) { unregistered = ok; }));
    ASSERT_TRUE(unregistered);

    m_Manager->Update();
    EXPECT_TRUE(PathsEquivalent(asset->GetPath(), newPath));
    EXPECT_EQ(asset->GetName(), "StayNew");
}
