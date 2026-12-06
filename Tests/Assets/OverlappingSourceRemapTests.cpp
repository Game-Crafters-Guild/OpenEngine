// S9-E5: overlapping-source policy.
//
// 1. RejectOverlappingRoots: package mounts refuse to register when their
//    root nests with an existing source root (either direction).
// 2. GuidRemapped propagation: when an allowed overlap (project/editor
//    legacy) remaps a path's GUID in place — RegisterAsset(path, alias) with
//    a derived-identity source over an already-registered project path — the
//    AssetManager atomically re-keys its loaded-asset and in-flight maps, so
//    a load started under the old GUID is still reachable under the new one.
//    This is the shape of the historical "overlapping-source load flake".
// 3. Alias retirement: once a remapped-away GUID is claimed again by a new
//    file at the old path, loads of that GUID land under it — never under
//    the migrated asset's key. The registry is the single owner of the
//    session alias, and a registration retires it.
//
// The remap hammer loops register-while-loading enough times to have caught
// the pre-fix behavior deterministically (the old code lost the loaded map
// entry on every iteration; one iteration suffices to fail, N adds margin).

#include "AssetDatabase/AssetDatabasePaths.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ParserRegistry.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{

namespace fs = std::filesystem;

void WriteTextFile(const fs::path& p, const std::string& contents)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << contents;
}

// A parser failure keeps this test about completion bookkeeping: no loaded-map
// registration can obscure which in-flight generation the completion releases.
// A decode on the thread that holds a gate cannot be released by that thread: it fails after this deadline.
constexpr auto kHeldDecodeTimeout = std::chrono::seconds(20);
constexpr const char* kHeldDecodeNotReleased =
    "A held decode was not released in 20 s: it ran on the thread that holds it, not on a worker of the manager's "
    "job system";

class HeldRemapParser : public AssetParser
{
public:
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".bin"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "HeldRemapParser"; }
    AssetParseResult Parse(const AssetMetadata&, AssetManager&) override
    {
        const unsigned index = Next.fetch_add(1);
        if (index >= Entered.size())
            return {false, "Unexpected extra decode"};
        Entered[index].set_value();
        if (Gates[index].wait_for(kHeldDecodeTimeout) != std::future_status::ready)
            ADD_FAILURE() << kHeldDecodeNotReleased;
        return {false, "Intentional held decode failure"};
    }
    std::array<std::promise<void>, 2> Entered;
    std::array<std::shared_future<void>, 2> Gates;
    std::atomic<unsigned> Next{0};
};

class HeldAsset final : public Asset
{
public:
    HeldAsset(const GUID& guid, const fs::path& path) : Asset(guid, AssetType::Unknown, path) {}
    bool Load() override
    {
        SetState(AssetState::Loaded);
        return true;
    }
    bool LoadFromData(std::span<const uint8>) override { return Load(); }
    void Unload() override { SetState(AssetState::Unloaded); }
};

// Holds one decode until the gate opens, then returns an asset, so remaps can
// finish while the load waits before its store.
class HeldAssetParser : public AssetParser
{
public:
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".held"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "HeldAssetParser"; }
    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager&) override
    {
        Entered.set_value();
        if (Gate.wait_for(kHeldDecodeTimeout) != std::future_status::ready)
            ADD_FAILURE() << kHeldDecodeNotReleased;
        return AssetParseResult(std::make_shared<HeldAsset>(metadata.Guid, metadata.Path));
    }
    std::promise<void> Entered;
    std::shared_future<void> Gate;
};

// One file in a folder that three derived-identity sources share. The project
// source has the highest priority, so a register under another source remaps the path.
struct ThreeSourcesOverOneFolder
{
    ThreeSourcesOverOneFolder(const char* folderName, const char* fileName)
        : Temporary(TestUtils::MakeUniqueTempDirectory(folderName)), File(Temporary.Path() / "shared" / fileName)
    {
    }

    // Writes the file, starts the manager and registers the three sources.
    void Start()
    {
        WriteTextFile(File, "remapped");
        ASSERT_TRUE(Manager.Initialize(&ReadQueue));
        for (const char* alias : {"project", "editorish", "thirdish"})
        {
            AssetSourceDesc source{};
            source.Alias = alias;
            source.Root = File.parent_path();
            source.DerivedIdentity = true;
            source.RequiresScan = false; // The test owns every registration.
            source.Priority = std::string_view(alias) == "project" ? 100 : 50;
            ASSERT_TRUE(Manager.RegisterSource(source));
        }
    }

    TestUtils::ScopedTempDir Temporary;
    fs::path File;
    JobSystem::WorkStealingThreadPool Pool{2};
    FileSystem::FileReadQueue ReadQueue{Pool};
    AssetManager Manager;
};

// Loads a file under its project GUID and holds the decode while the path is
// registered under each of `remapAliases` in turn. The store runs after every
// remap has finished and must leave one entry, under the newest GUID.
void ExpectHeldLoadStoredOnceUnderNewestGuid(const std::vector<std::string>& remapAliases)
{
    ThreeSourcesOverOneFolder sources("ge_remap_held_store", "remapped.held");
    ASSERT_NO_FATAL_FAILURE(sources.Start());
    AssetManager& manager = sources.Manager;
    const fs::path& file = sources.File;

    // A broken promise opens the gate too, so an early assertion exit cannot
    // strand the held worker at teardown.
    std::promise<void> release;
    auto parser = std::make_shared<HeldAssetParser>();
    parser->Gate = release.get_future().share();
    auto entered = parser->Entered.get_future();
    ASSERT_TRUE(manager.GetParserRegistry().RegisterParser(parser, parser->GetPriority()));

    AssetRegistry& registry = manager.GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(file, "project"));
    GUID newestGuid = registry.GetAssetGUID(file);
    ASSERT_FALSE(newestGuid.IsNull());
    auto load = manager.LoadAssetAsync(newestGuid, AssetLoadPriority::High);
    ASSERT_EQ(entered.wait_for(std::chrono::seconds(10)), std::future_status::ready);

    for (const std::string& alias : remapAliases)
    {
        ASSERT_TRUE(registry.RegisterAsset(file, alias));
        const GUID remapped = registry.GetAssetGUID(file);
        ASSERT_NE(remapped, newestGuid) << "registering under '" << alias << "' must remap the path";
        newestGuid = remapped;
    }

    release.set_value();
    ASSERT_EQ(load.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const SharedPtr<Asset> loaded = load.get();
    ASSERT_TRUE(loaded);
    EXPECT_EQ(manager.GetAsset(newestGuid).get(), loaded.get());
    EXPECT_EQ(manager.RecalculateMemoryStats().LoadedAssetCount, 1u);
    manager.Shutdown();
}

// Runs the armed step once, inside the first parser lookup after it is armed.
// A register that classifies the file is then past its "not registered" check
// and has not committed yet.
class ClassifyStepParser : public AssetParser
{
public:
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".parked"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "ClassifyStepParser"; }
    bool CanParse(const fs::path&) const override
    {
        if (const std::function<void()> step = std::exchange(Step, {}))
            step();
        return true;
    }
    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager&) override
    {
        return AssetParseResult(std::make_shared<HeldAsset>(metadata.Guid, metadata.Path));
    }
    mutable std::function<void()> Step;
};

struct RemapsDuringRegister
{
    GUID ProjectGuid;
    GUID NewestGuid;
    SharedPtr<Asset> Loaded;
};

// Registers the file under the project source, loads it, then registers it
// under each of `remapAliases`, which remaps the path each time.
void RegisterLoadAndRemap(AssetManager& manager, const fs::path& file,
                          const std::vector<std::string>& remapAliases, RemapsDuringRegister& remaps)
{
    AssetRegistry& registry = manager.GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(file, "project"));
    remaps.ProjectGuid = registry.GetAssetGUID(file);
    auto load = manager.LoadAssetAsync(remaps.ProjectGuid, AssetLoadPriority::High);
    ASSERT_EQ(load.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    remaps.Loaded = load.get();
    ASSERT_TRUE(remaps.Loaded);
    remaps.NewestGuid = remaps.ProjectGuid;
    for (const std::string& alias : remapAliases)
    {
        ASSERT_TRUE(registry.RegisterAsset(file, alias));
        remaps.NewestGuid = registry.GetAssetGUID(file);
    }
}

// A single-file register resolves the project GUID, and while it classifies,
// the path is registered, loaded and registered under each of `remapAliases`.
// Its commit must keep the newest GUID and the loaded asset under it.
void ExpectRegisterAcrossRemapsKeepsNewestGuid(const std::vector<std::string>& remapAliases)
{
    ThreeSourcesOverOneFolder sources("ge_remap_parked_register", "remapped.parked");
    ASSERT_NO_FATAL_FAILURE(sources.Start());
    AssetManager& manager = sources.Manager;
    const fs::path& file = sources.File;
    auto parser = std::make_shared<ClassifyStepParser>();
    ASSERT_TRUE(manager.GetParserRegistry().RegisterParser(parser, parser->GetPriority()));

    AssetRegistry& registry = manager.GetRegistry();
    RemapsDuringRegister remaps;
    parser->Step = [&manager, &file, &remapAliases, &remaps] {
        RegisterLoadAndRemap(manager, file, remapAliases, remaps);
    };
    ASSERT_TRUE(registry.RegisterAsset(file));
    ASSERT_FALSE(parser->Step) << "the register must classify the file";
    ASSERT_TRUE(remaps.Loaded);
    ASSERT_NE(remaps.NewestGuid, remaps.ProjectGuid);

    EXPECT_EQ(registry.GetAssetGUID(file), remaps.NewestGuid);
    AssetMetadata newest;
    EXPECT_TRUE(registry.TryGetAssetMetadata(remaps.NewestGuid, newest));
    EXPECT_EQ(manager.GetAsset(registry.GetAssetGUID(file)).get(), remaps.Loaded.get());
    manager.Shutdown();
}

// A source's startup scan resolves GUIDs before it commits them. The file is loaded
// under its project GUID with the decode held, the path is registered under each of
// `remapAliases`, then the scan commits the record with the project GUID twice. The
// path must keep the newest GUID, every older GUID must resolve to it, and the held
// load must store under it.
void ExpectStaleScanCommitKeepsNewestGuid(const std::vector<std::string>& remapAliases)
{
    ThreeSourcesOverOneFolder sources("ge_remap_stale_scan", "remapped.held");
    ASSERT_NO_FATAL_FAILURE(sources.Start());
    AssetManager& manager = sources.Manager;
    const fs::path& file = sources.File;

    std::promise<void> release;
    auto parser = std::make_shared<HeldAssetParser>();
    parser->Gate = release.get_future().share();
    auto entered = parser->Entered.get_future();
    ASSERT_TRUE(manager.GetParserRegistry().RegisterParser(parser, parser->GetPriority()));

    AssetRegistry& registry = manager.GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(file, "project"));
    AssetMetadata scanned;
    ASSERT_TRUE(registry.TryGetAssetMetadata(file, scanned));
    auto load = manager.LoadAssetAsync(scanned.Guid, AssetLoadPriority::High);
    ASSERT_EQ(entered.wait_for(std::chrono::seconds(10)), std::future_status::ready);

    std::vector<GUID> guids{scanned.Guid};
    for (const std::string& alias : remapAliases)
    {
        ASSERT_TRUE(registry.RegisterAsset(file, alias));
        guids.push_back(registry.GetAssetGUID(file));
        ASSERT_NE(guids.back(), guids[guids.size() - 2]) << "registering under '" << alias << "' must remap the path";
    }
    const GUID newestGuid = guids.back();
    for (int scan = 0; scan < 2; ++scan)
    {
        ASSERT_TRUE(registry.RegisterAssetMetadata(scanned));
        EXPECT_EQ(registry.GetAssetGUID(file), newestGuid) << "scan commit " << scan;
    }
    for (size_t step = 0; step + 1 < guids.size(); ++step)
        EXPECT_EQ(registry.ResolveSessionAlias(guids[step]), newestGuid) << "GUID " << step << " keeps its remap";

    release.set_value();
    ASSERT_EQ(load.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    const SharedPtr<Asset> loaded = load.get();
    ASSERT_TRUE(loaded);
    EXPECT_EQ(manager.GetAsset(newestGuid).get(), loaded.get());
    EXPECT_EQ(manager.RecalculateMemoryStats().LoadedAssetCount, 1u);
    manager.Shutdown();
}

} // namespace

TEST(OverlappingSourceRemap, PackageMountRejectsNestedRoots)
{
    const fs::path tmp = TestUtils::MakeUniqueTempDirectory("ge_s9_overlap_reject");
    const fs::path projectRoot = tmp / "project";
    const fs::path nestedRoot = projectRoot / "packages" / "veg";
    WriteTextFile(projectRoot / "a.txt", "a");
    WriteTextFile(nestedRoot / "b.txt", "b");
    WriteTextFile(nestedRoot / ".assetmanifest", "{\"format\":\"assetdb\",\"version\":2}\n");

    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry reg;
    ASSERT_TRUE(reg.Initialize(&pool));

    AssetSourceDesc project{};
    project.Alias = "project";
    project.Root = projectRoot;
    project.DerivedIdentity = true;
    project.Priority = 100;
    ASSERT_TRUE(reg.RegisterSource(project));

    // Package root nested INSIDE an existing source root: rejected.
    EXPECT_FALSE(reg.RegisterSource(MakePackageMount("veg", nestedRoot)));

    // Package root that CONTAINS an existing source root: rejected too.
    WriteTextFile(tmp / ".assetmanifest", "{\"format\":\"assetdb\",\"version\":2}\n");
    EXPECT_FALSE(reg.RegisterSource(MakePackageMount("outer", tmp)));

    // Disjoint package root: accepted.
    const fs::path disjoint = tmp / "disjoint-pkg";
    WriteTextFile(disjoint / ".assetmanifest", "{\"format\":\"assetdb\",\"version\":2}\n");
    EXPECT_TRUE(reg.RegisterSource(MakePackageMount("okpkg", disjoint)));

    reg.Shutdown();
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

TEST(OverlappingSourceRemap, LegacyOverlapStillRegisters)
{
    // The default no---project editor run mounts project and editor over the
    // same root. That legacy overlap must keep working (RejectOverlappingRoots
    // defaults to false for plain sources).
    const fs::path tmp = TestUtils::MakeUniqueTempDirectory("ge_s9_overlap_legacy");
    const fs::path root = tmp / "shared";
    WriteTextFile(root / "style.css", ".a{}");

    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry reg;
    ASSERT_TRUE(reg.Initialize(&pool));

    AssetSourceDesc project{};
    project.Alias = "project";
    project.Root = root;
    project.DerivedIdentity = true;
    project.Priority = 100;
    ASSERT_TRUE(reg.RegisterSource(project));

    AssetSourceDesc editor{};
    editor.Alias = "editor";
    editor.Root = root;
    editor.DerivedIdentity = true;
    editor.Priority = 50;
    EXPECT_TRUE(reg.RegisterSource(editor));

    reg.Shutdown();
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

// The remap erases the project GUID's record and inserts the derived one, so the asset count does not change. The
// meta-value change count must still move: the path's settings now read through another GUID.
TEST(OverlappingSourceRemap, ARemapMovesTheMetaValueChangeCount)
{
    TestUtils::ScopedTempDir temporary(TestUtils::MakeUniqueTempDirectory("ge_remap_change_count"));
    const fs::path root = temporary.Path() / "shared";
    const fs::path file = root / "model.xml";
    WriteTextFile(file, "<UI><Panel/></UI>");

    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry reg;
    ASSERT_TRUE(reg.Initialize(&pool));
    AssetSourceDesc project{};
    project.Alias = "project";
    project.Root = root;
    project.DerivedIdentity = true;
    project.RequiresScan = false;
    project.Priority = 100;
    ASSERT_TRUE(reg.RegisterSource(project));
    AssetSourceDesc editor = project;
    editor.Alias = "editorish";
    editor.Priority = 50;
    ASSERT_TRUE(reg.RegisterSource(editor));

    ASSERT_TRUE(reg.RegisterAsset(file));
    const GUID projectGuid = reg.GetAssetGUID(file);
    const size_t assets = reg.GetAssetCount();
    const uint64 before = reg.GetMetaValueChangeCount();

    ASSERT_TRUE(reg.RegisterAsset(file, "editorish"));
    ASSERT_NE(reg.GetAssetGUID(file), projectGuid) << "the registration must remap for this test to hold";
    ASSERT_EQ(reg.GetAssetCount(), assets);
    EXPECT_NE(reg.GetMetaValueChangeCount(), before);

    reg.Shutdown();
}

TEST(OverlappingSourceRemap, RegisterWhileLoadingRekeysLoadedAndInFlight)
{
    const fs::path tmp = TestUtils::MakeUniqueTempDirectory("ge_s9_remap_hammer");
    const fs::path root = tmp / "shared";

    JobSystem::WorkStealingThreadPool pool(4);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager manager;
    ASSERT_TRUE(manager.Initialize(&readQueue));

    AssetSourceDesc project{};
    project.Alias = "project";
    project.Root = root;
    project.DerivedIdentity = true;
    project.Priority = 100;
    ASSERT_TRUE(manager.RegisterSource(project));

    AssetSourceDesc editor{};
    editor.Alias = "editorish";
    editor.Root = root;
    editor.DerivedIdentity = true;
    editor.Priority = 50;
    ASSERT_TRUE(manager.RegisterSource(editor));

    AssetRegistry& reg = manager.GetRegistry();

    constexpr int kIterations = 50;
    for (int i = 0; i < kIterations; ++i)
    {
        const fs::path file = root / ("hammer" + std::to_string(i) + ".xml");
        WriteTextFile(file, "<UI><Panel/></UI>");

        // Register under the project first (project-namespace GUID)...
        ASSERT_TRUE(reg.RegisterAsset(file));
        const GUID projectGuid = reg.GetAssetGUID(file);
        ASSERT_FALSE(projectGuid.IsNull());

        // ...start a load under that GUID...
        auto future = manager.LoadAssetAsync(projectGuid, AssetLoadPriority::High);

        // ...then remap the path to the overlapping source's derived identity
        // while the load is (potentially) in flight. This is the flake shape.
        ASSERT_TRUE(reg.RegisterAsset(file, "editorish"));
        const GUID remappedGuid = reg.GetAssetGUID(file);
        ASSERT_FALSE(remappedGuid.IsNull());
        ASSERT_NE(remappedGuid, projectGuid) << "remap should assign the derived GUID";

        // The original load must resolve (success or failure, not hang)...
        SharedPtr<Asset> loaded = future.get();

        // ...and when it loaded an asset, that asset must be reachable under
        // the REMAPPED GUID — the manager re-keys m_LoadedAssets atomically
        // on GuidRemapped, so the registry and the loaded-map agree.
        if (loaded)
        {
            EXPECT_TRUE(manager.GetAsset(remappedGuid) != nullptr)
                << "iteration " << i << ": loaded asset lost by remap (old flake)";
            EXPECT_TRUE(manager.IsAssetLoaded(remappedGuid));
        }
    }

    // No in-flight entries may leak: every load resolved and erased itself
    // even if a remap changed the entry's key.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (manager.GetInFlightLoadCount() != 0 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(manager.GetInFlightLoadCount(), 0u) << "in-flight entries leaked across remaps";

    manager.Shutdown();
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

TEST(OverlappingSourceRemap, ReclaimedGuidDoesNotStrandTheRemappedLoadGeneration)
{
    TestUtils::ScopedTempDir temporary(TestUtils::MakeUniqueTempDirectory("ge_remap_generation"));
    const fs::path root = temporary.Path() / "project";
    const fs::path originalPath = root / "original.bin";
    const fs::path renamedPath = root / "renamed.bin";
    WriteTextFile(originalPath, "first generation");

    JobSystem::WorkStealingThreadPool pool(4);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager manager;
    ASSERT_TRUE(manager.Initialize(&readQueue));
    AssetSourceDesc project{};
    project.Alias = "project";
    project.Root = root;
    project.DerivedIdentity = true;
    project.RequiresScan = false; // This test explicitly owns both registrations.
    ASSERT_TRUE(manager.RegisterSource(project));
    auto& registry = manager.GetRegistry();
    ASSERT_TRUE(registry.RegisterAsset(originalPath));
    const GUID originalGuid = registry.GetAssetGUID(originalPath);
    ASSERT_FALSE(originalGuid.IsNull());

    // These promises die before manager on an early assertion exit. A broken
    // promise makes wait() ready too, so a held worker cannot strand teardown.
    std::array<std::promise<void>, 2> release;
    auto parser = std::make_shared<HeldRemapParser>();
    parser->Gates[0] = release[0].get_future().share();
    parser->Gates[1] = release[1].get_future().share();
    auto firstEntered = parser->Entered[0].get_future();
    auto secondEntered = parser->Entered[1].get_future();
    ASSERT_TRUE(manager.GetParserRegistry().RegisterParser(parser, parser->GetPriority()));
    auto first = manager.LoadAssetAsync(originalGuid, AssetLoadPriority::High);
    ASSERT_EQ(firstEntered.wait_for(std::chrono::seconds(10)), std::future_status::ready);

    std::error_code renameError;
    fs::rename(originalPath, renamedPath, renameError);
    ASSERT_FALSE(renameError) << renameError.message();
    ASSERT_TRUE(manager.RenameAssetPath(originalPath, renamedPath));
    ASSERT_TRUE(registry.RegisterAsset(renamedPath, "project"));
    const GUID remappedGuid = registry.GetAssetGUID(renamedPath);
    ASSERT_NE(remappedGuid, originalGuid);
    ASSERT_EQ(registry.ResolveSessionAlias(originalGuid), remappedGuid);
    auto joined = std::make_shared<std::promise<bool>>();
    auto callback = joined->get_future();
    manager.LoadAsset(remappedGuid, [joined](Result<SharedPtr<Asset>, AssetError> result)
    {
        joined->set_value(!result.IsOk());
    }, AssetLoadPriority::High);

    WriteTextFile(originalPath, "replacement generation");
    ASSERT_TRUE(registry.RegisterAsset(originalPath));
    ASSERT_EQ(registry.GetAssetGUID(originalPath), originalGuid);
    ASSERT_EQ(registry.ResolveSessionAlias(originalGuid), originalGuid);
    auto replacement = manager.LoadAssetAsync(originalGuid, AssetLoadPriority::High);
    ASSERT_EQ(secondEntered.wait_for(std::chrono::seconds(10)), std::future_status::ready);

    release[0].set_value();
    ASSERT_EQ(first.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(first.get(), nullptr);
    EXPECT_EQ(manager.GetInFlightLoadCount(), 1u) << "only the held replacement may remain";
    EXPECT_EQ(replacement.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
    const auto callbackStatus = callback.wait_for(std::chrono::seconds(10));
    EXPECT_EQ(callbackStatus, std::future_status::ready) << "the remapped generation lost its callback";
    if (callbackStatus == std::future_status::ready)
    {
        EXPECT_TRUE(callback.get());
    }

    release[1].set_value();
    ASSERT_EQ(replacement.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(replacement.get(), nullptr);
    EXPECT_EQ(manager.GetInFlightLoadCount(), 0u);
    manager.Shutdown();
}

TEST(OverlappingSourceRemap, LoadStoredAfterARemapChainLandsUnderTheNewestGuid)
{
    ExpectHeldLoadStoredOnceUnderNewestGuid({"editorish", "thirdish"});
}

TEST(OverlappingSourceRemap, LoadStoredAfterARemapAndItsReclaimLandsUnderTheReclaimedGuid)
{
    ExpectHeldLoadStoredOnceUnderNewestGuid({"editorish", "project"});
}

TEST(OverlappingSourceRemap, ScanCommitWithThePreRemapGuidKeepsTheRemap)
{
    ExpectStaleScanCommitKeepsNewestGuid({"editorish"});
}

TEST(OverlappingSourceRemap, ScanCommitWithAGuidRemappedTwiceKeepsTheNewestGuid)
{
    ExpectStaleScanCommitKeepsNewestGuid({"editorish", "thirdish"});
}

// Create -> Surface Shader, rename the pair to Rock, Create -> Surface Shader
// again. The rename keeps Rock.material's GUID at its new path; the watcher's
// aliased re-registration migrates it onto Rock.material's own path-derived
// GUID and aliases the old one to it. The new NewSurface.material then claims
// that old GUID as a primary. Each material must load as its own instance:
// resolving the reclaimed GUID through the stale alias stored the fresh
// document under Rock's key, so the inspector showed NewSurface for Rock and
// edits to either file surfaced on the other.
TEST(OverlappingSourceRemap, RecreatingARenamedAwayPathLoadsItsOwnInstance)
{
    const fs::path tmp = TestUtils::MakeUniqueTempDirectory("ge_s9_remap_recreate");
    const fs::path root = tmp / "project";
    const fs::path oldPath = root / "NewSurface.material";
    const fs::path newPath = root / "Rock.material";
    const auto materialText = [](const char* name) {
        return std::string("{\n  \"schemaVersion\": 3,\n  \"materialName\": \"") + name +
               "\",\n  \"properties\": {},\n  \"textures\": {}\n}\n";
    };
    WriteTextFile(oldPath, materialText("NewSurface"));

    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager manager;
    ASSERT_TRUE(manager.Initialize(&readQueue));

    // A store-backed derived mount: the live rename journals its redirect
    // there, and the recreate retires it — the editor's project shape.
    const AssetDatabase::AssetDatabasePaths dbPaths =
        AssetDatabase::GetDefaultPathsForAssetRoot(root, {}, {});
    AssetSourceDesc project{};
    project.Alias = "project";
    project.Root = root;
    project.DerivedIdentity = true;
    project.AuthoritativeDbFile = dbPaths.authoritativeFile;
    project.CacheRoot = dbPaths.cacheRoot;
    project.Priority = 100;
    ASSERT_TRUE(manager.RegisterSource(project));
    AssetRegistry& reg = manager.GetRegistry();

    ASSERT_TRUE(reg.RegisterAsset(oldPath));
    const GUID oldGuid = reg.GetAssetGUID(oldPath);
    ASSERT_FALSE(oldGuid.IsNull());
    SharedPtr<Asset> renamed = manager.LoadAssetAsync(oldGuid, AssetLoadPriority::High).get();
    ASSERT_TRUE(renamed);

    // Inline rename (RenameAssetCommand) then the watcher leg's aliased
    // re-registration of the new path.
    std::error_code ec;
    fs::rename(oldPath, newPath, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(manager.RenameAssetPath(oldPath, newPath));
    ASSERT_TRUE(reg.RegisterAsset(newPath, "project"));
    const GUID renamedGuid = reg.GetAssetGUID(newPath);
    ASSERT_FALSE(renamedGuid.IsNull());
    ASSERT_NE(renamedGuid, oldGuid) << "the aliased re-registration must migrate to the derived GUID";
    EXPECT_EQ(manager.GetAsset(renamedGuid).get(), renamed.get()) << "the remap re-keys the loaded instance";
    EXPECT_EQ(reg.ResolveSessionAlias(oldGuid), renamedGuid);

    // Create -> Surface Shader again: a new file claims the old path, and
    // with it the old GUID.
    WriteTextFile(oldPath, materialText("NewSurface"));
    ASSERT_TRUE(reg.RegisterAsset(oldPath));
    ASSERT_EQ(reg.GetAssetGUID(oldPath), oldGuid);
    EXPECT_EQ(reg.ResolveSessionAlias(oldGuid), oldGuid) << "a registration retires the alias";

    SharedPtr<Asset> fresh = manager.LoadAssetAsync(oldGuid, AssetLoadPriority::High).get();
    ASSERT_TRUE(fresh);
    EXPECT_NE(fresh.get(), renamed.get()) << "the reclaimed GUID must load its own instance";
    EXPECT_EQ(manager.GetAsset(oldGuid).get(), fresh.get());
    EXPECT_EQ(manager.GetAsset(renamedGuid).get(), renamed.get())
        << "the fresh document must not replace the renamed asset's instance";
    // Each instance carries the registry's path for its own GUID (the
    // registry's normalized form, case-folded on case-insensitive filesystems).
    AssetMetadata freshMeta{};
    AssetMetadata renamedMeta{};
    ASSERT_TRUE(reg.TryGetAssetMetadata(oldGuid, freshMeta));
    ASSERT_TRUE(reg.TryGetAssetMetadata(renamedGuid, renamedMeta));
    EXPECT_EQ(fresh->GetPath(), freshMeta.Path);
    EXPECT_EQ(renamed->GetPath(), renamedMeta.Path);
    EXPECT_NE(fresh->GetPath(), renamed->GetPath());

    auto* freshMaterial = dynamic_cast<MaterialAsset*>(fresh.get());
    auto* renamedMaterial = dynamic_cast<MaterialAsset*>(renamed.get());
    ASSERT_TRUE(freshMaterial);
    ASSERT_TRUE(renamedMaterial);
    EXPECT_EQ(freshMaterial->GetDocument().materialName, "NewSurface");
    EXPECT_EQ(renamedMaterial->GetDocument().materialName, "NewSurface")
        << "the renamed asset keeps the document it was loaded with";

    // A disk edit of Rock.material reaches Rock only.
    WriteTextFile(newPath, materialText("Rock"));
    ASSERT_EQ(manager.ReloadAssetNow(renamedGuid), ReloadOutcome::Reloaded);
    EXPECT_EQ(renamedMaterial->GetDocument().materialName, "Rock");
    EXPECT_EQ(freshMaterial->GetDocument().materialName, "NewSurface");

    manager.Shutdown();
    fs::remove_all(tmp, ec);
}

// A register that resolved the project GUID before another source remapped the
// path commits after the remap. The path keeps the remapped GUID.
TEST(OverlappingSourceRemap, RegisterThatResolvedBeforeARemapKeepsTheRemap)
{
    ExpectRegisterAcrossRemapsKeepsNewestGuid({"editorish"});
}

TEST(OverlappingSourceRemap, RegisterThatResolvedBeforeARemapChainKeepsTheNewestGuid)
{
    ExpectRegisterAcrossRemapsKeepsNewestGuid({"editorish", "thirdish"});
}
