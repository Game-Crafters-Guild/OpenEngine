// NativeScriptManager tests: extension classification, the Initialize/Shutdown lifecycle, play-mode
// reload deferral, the source digest, and which watcher events the manager takes as a source change.

#include "Core/ApplicationPaths.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/MacBundleAssembler.h"
#include "Engine/Build/NativeScriptStaging.h"
#include "FileSystem/ScopedFileLock.h"
#include "FileSystem/SharedFileRead.h" // ReadFileTextShared
#include "Memory/FrameMemory.h"
#include "Memory/Testing/SimulatedFrame.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/CMakeInvoker.h"
#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/ModuleMark.h"
#include "NativeScripting/NativeBuildConfig.h"
#include "NativeScripting/NativeScriptManager.h"
#include "NativeScripting/NativeSourceTree.h"
#include "NativeSourceTree.h" // private: NativeSourceTree, the extension lists
#include "NativeScripting/PrebuiltModuleBinaries.h"
#include "NativeScripting/SdkManifest.h"
#include "NativeScripting/ToolchainFingerprint.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "Platform/Process.h" // EnvironmentEdit
#include "Types/PathUtils.h"
#include "Types/StringUtils.h" // Split

#include "EngineLogCapture.h"
#include "FakeCMakeBuilds.h"
#include "FakeModule.h"
#include "FakeToolchainSearch.h"
#include "InFlightModuleBuild.h"
#include "SourceWriteProbe.h"
#include "TestUserSystem.h"
#include "UserSystem/UserSystemTypes.h" // private: RegisteredUserSystemTypes
#include "../ScopedReadOnlyFile.h"
#include "../ScopedUnreadableFile.h"
#include "../TestEnvVar.h"
#include "../TestTempDir.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Entity.h" // full ECS::World definition (ECS.h only forward-declares it)

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace ns = GameEngine::NativeScripting;
namespace nst = GameEngine::NativeScripting::Testing;

TEST(NativeSourceTree, WatchedExtensionsAreCaseInsensitive)
{
    EXPECT_TRUE(ns::IsWatchedNativeSourceExtension("Enemy.cpp"));
    EXPECT_TRUE(ns::IsWatchedNativeSourceExtension("Enemy.h"));
    EXPECT_TRUE(ns::IsWatchedNativeSourceExtension("Enemy.hpp"));
    EXPECT_TRUE(ns::IsWatchedNativeSourceExtension("Enemy.hxx"));      // scanner reflects .hxx
    EXPECT_TRUE(ns::IsWatchedNativeSourceExtension("Enemy.hh"));       // and .hh headers
    EXPECT_TRUE(ns::IsWatchedNativeSourceExtension("Foo.HPP"));        // case-insensitive
    EXPECT_TRUE(ns::IsWatchedNativeSourceExtension("a/b/Component.CPP"));

    EXPECT_FALSE(ns::IsWatchedNativeSourceExtension("Script.cs"));     // C# is not native
    EXPECT_FALSE(ns::IsWatchedNativeSourceExtension("data.txt"));
    EXPECT_FALSE(ns::IsWatchedNativeSourceExtension("README"));        // no extension
    EXPECT_FALSE(ns::IsWatchedNativeSourceExtension("shader.hlsl"));
}

TEST(NativeScriptManager, InitializeShutdownIsIdempotent)
{
    ns::NativeScriptManager mgr;
    EXPECT_FALSE(mgr.IsInitialized());

    EXPECT_TRUE(mgr.Initialize(nullptr));
    EXPECT_TRUE(mgr.IsInitialized());
    EXPECT_TRUE(mgr.Initialize(nullptr)); // second Initialize is a no-op success

    mgr.Shutdown();
    EXPECT_FALSE(mgr.IsInitialized());
    mgr.Shutdown(); // second Shutdown is safe
    EXPECT_FALSE(mgr.IsInitialized());
}

// Where native modules cannot load, nothing is waited for: configured package modules leave no
// module pending and the first package pass counts as complete.
TEST(NativeScriptManager, NothingIsPendingWhereModulesCannotLoad)
{
    ns::NativeScriptManager mgr;
    mgr.SetModuleLoadingSupported(false);
    ASSERT_TRUE(mgr.Initialize(nullptr));
    ns::NativeBuildConfig package{};
    package.ModuleName = "SomePackage";
    mgr.SetPackageModuleConfigs({package});
    EXPECT_FALSE(mgr.AreModulesPending()) << "a module that can never load is waited for";
    EXPECT_TRUE(mgr.InitialPackageModulePassComplete());

    ns::NativeScriptManager loading;
    ASSERT_TRUE(loading.Initialize(nullptr));
    loading.SetPackageModuleConfigs({package});
    EXPECT_TRUE(loading.AreModulesPending()) << "where modules load, a configured package is waited for";
    mgr.Shutdown();
    loading.Shutdown();
}

TEST(NativeScriptManager, HotReloadDeferralFlagTogglesAndNothingPendingByDefault)
{
    ns::NativeScriptManager mgr;
    mgr.Initialize(nullptr);

    EXPECT_FALSE(mgr.IsHotReloadDeferred());
    EXPECT_FALSE(mgr.HasDeferredHotReloadPending());

    mgr.SetHotReloadDeferred(true);
    EXPECT_TRUE(mgr.IsHotReloadDeferred());

    mgr.SetHotReloadDeferred(false);
    EXPECT_FALSE(mgr.IsHotReloadDeferred());

    // No source change occurred, so there is nothing to flush.
    EXPECT_FALSE(mgr.TriggerDeferredHotReloadIfPending());

    mgr.Shutdown();
}

TEST(NativeScriptManager, InitialPackagePassSignalTracksConfigSetAndFirstKick)
{
    ns::NativeScriptManager mgr;
    mgr.Initialize(nullptr);

    // Trivially complete with no package modules configured — the editor's
    // VCS first-detect gate must open immediately for package-less projects.
    EXPECT_TRUE(mgr.InitialPackageModulePassComplete());

    // A non-empty config set arms the signal until the first KickBuild pass.
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / "ge_nsm_initial_pass_test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "src");
    {
        std::ofstream src(root / "src" / "module.cpp");
        src << "int GeInitialPassProbe() { return 1; }\n";
    }
    ns::NativeBuildConfig config;
    config.SourceDir = root / "src";
    config.BuildDir = root / "build";
    config.ModuleName = "InitialPassProbe";
    std::vector<ns::NativeBuildConfig> configs;
    configs.push_back(config);
    mgr.SetPackageModuleConfigs(configs);
    EXPECT_FALSE(mgr.InitialPackageModulePassComplete())
        << "armed until the first pass gives the module a terminal outcome";

    // First kick: the module is stale (no cache, no prebuilt) and there is no
    // JobSystem to build it — a terminal outcome for the initial pass (the
    // signal must not wedge the editor's VCS gate).
    mgr.RequestRebuild();
    mgr.Tick();
    EXPECT_TRUE(mgr.InitialPackageModulePassComplete());

    // Replacing with an empty set is trivially complete again.
    mgr.SetPackageModuleConfigs({});
    EXPECT_TRUE(mgr.InitialPackageModulePassComplete());

    mgr.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(NativeScriptManager, TickBeforeInitializeIsSafe)
{
    ns::NativeScriptManager mgr;
    mgr.Tick(); // no-op before Initialize; must not crash
    SUCCEED();
}

// ---------------------------------------------------------------------------
// Project open prunes the builds in active/ that neither the build record nor the
// stamp names: each build is a folder (the copy and its debug data), which would
// otherwise accrue one per link forever.
// ---------------------------------------------------------------------------
namespace
{
namespace fs = std::filesystem;
using nst::ArgumentAfter;
using nst::FakeCMakeBuilds;
using nst::MakeFakeBuildModule;
using nst::RebuildUntilResults;
using nst::WriteFileInTree;

void WriteFileBytes(const fs::path& path, const char* bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}

// The source digest of a module rooted at `sourceRoot` in the package `packageRoot`
// (empty for a project's own scripts), with no include folder.
std::uint64_t HashModuleSources(const fs::path& sourceRoot, const fs::path& packageRoot)
{
    ns::NativeBuildConfig config;
    config.SourceDir = sourceRoot;
    config.PackageRootDir = packageRoot;
    return ns::NativeSourceTree(config).HashFolders(0);
}

// A project-shaped cache layout: build/ + active/ with four builds, each a folder that holds the
// copy and its debug data, and a loose file that no build is.
ns::NativeBuildConfig MakePruneFixture(const fs::path& root)
{
    std::error_code ec;
    fs::remove_all(root, ec);
    ns::NativeBuildConfig config;
    config.SourceDir = root / "Assets";
    config.BuildDir = root / "build";
    config.ActiveDir = root / "active";
    fs::create_directories(config.BuildDir, ec);
    for (const char* hash : {"aaaaaaaa", "bbbbbbbb", "cccccccc", "dddddddd"})
    {
        WriteFileInTree(config.ActiveDir / hash / ("UserScripts_" + std::string(hash) + ".dll"), hash);
        WriteFileInTree(config.ActiveDir / hash / "UserScripts.pdb", hash);
    }
    WriteFileBytes(config.ActiveDir / "UserScripts_eeeeeeee.dll", "loose");
    return config;
}

// An image copy of an ended process in `folder`, and what is no copy there but has a similar name. No system gives the
// process id 2147483647.
struct EndedCopyFixture
{
    explicit EndedCopyFixture(const fs::path& folder)
        : Copy(folder / ns::PrebuiltModuleFileName("2147483647-2")),
          OtherFiles{folder / "2147483647-3.txt", folder / "2147483647-3",
                     folder / ns::PrebuiltModuleFileName("2147483647-03"), // not as the engine writes a number
                     folder / ns::PrebuiltModuleFileName("2147483647-3b"),
                     folder / ns::PrebuiltModuleFileName("6442450943-3")}, // more than a process id holds
          Folder(folder / ns::PrebuiltModuleFileName("2147483647-4")),
          Link(folder / ns::PrebuiltModuleFileName("2147483647-5"))
    {
        WriteFileBytes(Copy, "copy");
        for (const fs::path& other : OtherFiles)
            WriteFileBytes(other, "other");
        std::error_code ec;
        fs::create_directory(Folder, ec);
#if !defined(_WIN32) // a link to a file needs a privilege on Windows
        fs::create_symlink(OtherFiles.front(), Link, ec);
#endif
    }

    void ExpectOnlyTheCopyIsDeleted() const
    {
        std::error_code ec;
        EXPECT_FALSE(fs::exists(Copy, ec)) << Copy.filename();
        for (const fs::path& other : OtherFiles)
            EXPECT_TRUE(fs::exists(other, ec)) << other.filename();
        EXPECT_TRUE(fs::is_directory(Folder, ec)) << Folder.filename();
#if !defined(_WIN32)
        EXPECT_TRUE(fs::is_symlink(Link, ec)) << Link.filename();
#endif
    }

    fs::path Copy;
    std::vector<fs::path> OtherFiles;
    fs::path Folder;
    fs::path Link;
};

// The log of a load of the shipped binaries in `prebuiltDir`, which hold no real image of the module ClosedPack.
std::vector<std::string> LogOfAShippedLoad(const fs::path& prebuiltDir)
{
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines);
        ns::NativeScriptManager manager;
        EXPECT_TRUE(manager.Initialize(nullptr));
        EXPECT_FALSE(manager.LoadPrebuiltUserModule({}, "ClosedPack", prebuiltDir));
        manager.Shutdown();
        Logger::Log::Flush();
    }
    return lines;
}
} // namespace

// The build that the record names and the build that the stamp names (the newest link, which can be a
// build of another process) stay with their debug data; every other build goes.
TEST(NativeScriptManager, ProjectOpenPrunesTheBuildsThatNeitherTheRecordNorTheStampNames)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_prune";
    ns::NativeBuildConfig config = MakePruneFixture(root);
    const fs::path recorded = config.ActiveDir / "bbbbbbbb" / "UserScripts_bbbbbbbb.dll";
    const fs::path stamped = config.ActiveDir / "dddddddd" / "UserScripts_dddddddd.dll";
    {
        std::ofstream cache(config.BuildDir / "last_build.txt", std::ios::trunc);
        cache << "digest\n" << GameEngine::PathToUtf8(recorded) << "\nabidigest\n";
    }
    WriteFileBytes(config.ActiveDir / "UserScripts.stamp", (GameEngine::PathToUtf8(stamped) + "\n").c_str());

    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    mgr.SetBuildConfig(config); // the project-open prune point

    std::error_code ec;
    EXPECT_TRUE(fs::exists(recorded, ec)) << "the recorded build must stay";
    EXPECT_TRUE(fs::exists(config.ActiveDir / "bbbbbbbb" / "UserScripts.pdb", ec)) << "its debug data must stay";
    EXPECT_TRUE(fs::exists(stamped, ec)) << "the stamped build must stay";
    EXPECT_TRUE(fs::exists(config.ActiveDir / "UserScripts.stamp", ec));
    EXPECT_FALSE(fs::exists(config.ActiveDir / "aaaaaaaa", ec));
    EXPECT_FALSE(fs::exists(config.ActiveDir / "cccccccc", ec));
    EXPECT_FALSE(fs::exists(config.ActiveDir / "UserScripts_eeeeeeee.dll", ec));

    mgr.Shutdown();
    fs::remove_all(root, ec);
}

// Each load of a build that is already in the process makes a copy beside its image. The last build of a module stays,
// so its folder would keep the copies of every session.
TEST(NativeScriptManager, ProjectOpenPrunesTheImageCopiesOfEndedProcessesInTheKeptBuild)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_prune_copies";
    ns::NativeBuildConfig config = MakePruneFixture(root);
    const fs::path build = config.ActiveDir / "bbbbbbbb";
    const fs::path image = build / "UserScripts_bbbbbbbb.dll";
#if defined(_WIN32)
    constexpr const char* kCopyOfAnotherProcess = "4-2"; // the System process, which always runs
#else
    constexpr const char* kCopyOfAnotherProcess = "1-2"; // the first process, which always runs
#endif
    const fs::path runningCopies[] = {
        build / ns::PrebuiltModuleFileName(std::to_string(GameEngine::Platform::GetCurrentProcessId()) + "-2"),
        build / ns::PrebuiltModuleFileName(kCopyOfAnotherProcess)};
    WriteFileBytes(config.ActiveDir / "UserScripts.stamp", (GameEngine::PathToUtf8(image) + "\n").c_str());
    for (const fs::path& copy : runningCopies)
        WriteFileBytes(copy, "copy");
    const EndedCopyFixture files(build);

    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    mgr.SetBuildConfig(config);

    files.ExpectOnlyTheCopyIsDeleted();
    std::error_code ec;
    for (const fs::path& copy : runningCopies)
        EXPECT_TRUE(fs::exists(copy, ec)) << copy.filename() << ": a running process can load its copy at any time";
    EXPECT_TRUE(fs::exists(image, ec));
    EXPECT_TRUE(fs::exists(build / "UserScripts.pdb", ec));
    mgr.Shutdown();
    fs::remove_all(root, ec);
}

// A package that ships its binaries gets the copies in the folder that it ships. The other files are of its author.
TEST(NativeScriptManager, ALoadOfShippedBinariesDeletesTheImageCopiesOfEndedProcesses)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_shipped"));
    const fs::path shipped = scratch.Path() / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint());
    const fs::path image = shipped / ns::PrebuiltModuleFileName("ClosedPack");
    WriteFileInTree(image, nst::FakeModule());
    const EndedCopyFixture files(shipped);

    const std::vector<std::string> lines = LogOfAShippedLoad(scratch.Path());
    files.ExpectOnlyTheCopyIsDeleted();
    std::error_code ec;
    EXPECT_TRUE(fs::exists(image, ec));
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "deleted 1 image copies of ended processes from " +
                                                                   GameEngine::PathToUtf8(shipped)),
              1u);
}

TEST(NativeScriptManager, AnImageCopyThatCannotBeDeletedIsNamedInTheLog)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_shipped_ro"));
    const fs::path shipped = scratch.Path() / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint());
    const fs::path copy = shipped / ns::PrebuiltModuleFileName("2147483647-2");
    WriteFileInTree(shipped / ns::PrebuiltModuleFileName("ClosedPack"), nst::FakeModule());
    WriteFileInTree(copy, "copy");

    std::vector<std::string> lines;
    {
#if defined(_WIN32)
        const std::ifstream held(copy, std::ios::binary); // the CRT opens it without delete sharing
#else
        const GameEngine::TestUtils::ScopedReadOnlyFile folder(shipped); // a delete writes to the folder
#endif
        lines = LogOfAShippedLoad(scratch.Path());
    }
    std::error_code ec;
    EXPECT_TRUE(fs::exists(copy, ec));
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "cannot delete '" + GameEngine::PathToUtf8(copy) + "'"),
              1u);
}

TEST(NativeScriptManager, ProjectOpenWithoutBuildCachePrunesAllCopies)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_prune_nocache";
    ns::NativeBuildConfig config = MakePruneFixture(root); // no last_build.txt and no stamp written

    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    mgr.SetBuildConfig(config);

    std::error_code ec;
    // Only the build lock stays, which the prune held while it deleted.
    std::vector<fs::path> left;
    for (const fs::directory_entry& entry : fs::directory_iterator(config.ActiveDir, ec))
        left.push_back(entry.path().filename());
    EXPECT_EQ(left, std::vector<fs::path>{ns::kNativeBuildLockFileName}) << "every unreferenced build is dead";

    mgr.Shutdown();
    fs::remove_all(root, ec);
}

// Another build (an IDE's) that holds the build lock can be copying its build into the active folder:
// the prune then deletes nothing.
TEST(NativeScriptManager, ThePruneDeletesNothingWhileAnotherBuildHoldsTheLock)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_prune_locked";
    ns::NativeBuildConfig config = MakePruneFixture(root);
    std::vector<fs::path> before;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(config.ActiveDir, ec))
        before.push_back(entry.path().filename());
    const GameEngine::FileSystem::ScopedFileLock otherBuild(config.ActiveDir / ns::kNativeBuildLockFileName);
    ASSERT_TRUE(otherBuild.IsLocked()) << otherBuild.FailureReason();

    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    mgr.SetBuildConfig(config); // no record and no stamp: every build would go

    std::vector<fs::path> after;
    for (const fs::directory_entry& entry : fs::directory_iterator(config.ActiveDir, ec))
        if (entry.path().filename() != ns::kNativeBuildLockFileName)
            after.push_back(entry.path().filename());
    EXPECT_EQ(after, before) << "the prune deleted a build while another build held the lock";
    mgr.Shutdown();
}

// A build whose image a process still holds (an image that stays mapped after a reload, a Player, a
// second editor) stays whole: the image goes first, and when it cannot, the debug data stays with it.
TEST(NativeScriptManager, ABuildWhoseImageIsHeldKeepsItsDebugData)
{
#if !defined(_WIN32)
    GTEST_SKIP() << "macOS and Linux delete a file that a process holds open, so no build can stay for that reason";
#else
    const fs::path root = fs::temp_directory_path() / "ge_nsm_prune_held";
    ns::NativeBuildConfig config = MakePruneFixture(root);
    const fs::path heldImage = config.ActiveDir / "aaaaaaaa" / "UserScripts_aaaaaaaa.dll";
    std::error_code ec;
    {
        std::ifstream held(heldImage, std::ios::binary); // the CRT opens it without delete sharing
        ASSERT_TRUE(held.is_open());

        ns::NativeScriptManager mgr;
        ASSERT_TRUE(mgr.Initialize(nullptr));
        mgr.SetBuildConfig(config); // no record and no stamp: every build that can go, goes
        mgr.Shutdown();

        EXPECT_TRUE(fs::exists(heldImage, ec));
        EXPECT_TRUE(fs::exists(config.ActiveDir / "aaaaaaaa" / "UserScripts.pdb", ec))
            << "the build lost its debug data while its image was held";
        EXPECT_FALSE(fs::exists(config.ActiveDir / "cccccccc", ec)) << "a build that nothing holds stayed";
    }
    fs::remove_all(root, ec);
#endif
}

namespace
{
// A directory link at `link` to `target`: a junction on Windows, which needs no privilege; a symbolic
// link elsewhere. False when the link cannot be made.
bool MakeDirectoryLink(const fs::path& link, const fs::path& target)
{
#if defined(_WIN32)
    const GameEngine::ShellProcessResult made = GameEngine::RunProcessCaptured(
        "cmd.exe", {"/c", "mklink", "/J", link.string(), target.string()});
    std::error_code ec;
    return made.exitCode == 0 && fs::exists(link, ec);
#else
    std::error_code ec;
    fs::create_directory_symlink(target, link, ec);
    return !ec;
#endif
}
} // namespace

// The prune never follows a link: a directory link among the builds of the active folder is removed as one
// entry, and nothing in the folder that it points to, outside the build cache, is deleted.
TEST(NativeScriptManager, ThePruneNeverFollowsALinkOutOfTheActiveFolder)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_prune_link";
    ns::NativeBuildConfig config = MakePruneFixture(root);
    const fs::path outside = root / "outside";
    WriteFileInTree(outside / "UserScripts_ffffffff.dll", "outside image");
    WriteFileInTree(outside / "UserScripts.pdb", "outside debug data");
    ASSERT_TRUE(MakeDirectoryLink(config.ActiveDir / "ffffffff", outside)) << "the test could not make a directory link";

    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    mgr.SetBuildConfig(config); // no record and no stamp: every build would go
    mgr.Shutdown();

    std::error_code ec;
    EXPECT_TRUE(fs::exists(outside / "UserScripts_ffffffff.dll", ec)) << "the prune followed the link and deleted an image";
    EXPECT_TRUE(fs::exists(outside / "UserScripts.pdb", ec)) << "the prune followed the link and deleted debug data";
    EXPECT_FALSE(fs::exists(config.ActiveDir / "ffffffff", ec)) << "the link itself stayed";
    fs::remove_all(root, ec);
}

// A directory link deeper inside a build folder is removed with the folder, and nothing in the folder
// that it points to is deleted.
TEST(NativeScriptManager, ThePruneNeverFollowsALinkInsideABuildFolder)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_prune_inner_link";
    ns::NativeBuildConfig config = MakePruneFixture(root);
    const fs::path outside = root / "outside";
    WriteFileInTree(outside / "UserScripts_ffffffff.dll", "outside image");
    WriteFileInTree(outside / "UserScripts.pdb", "outside debug data");
    ASSERT_TRUE(MakeDirectoryLink(config.ActiveDir / "aaaaaaaa" / "inner", outside))
        << "the test could not make a directory link";

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    manager.SetBuildConfig(config); // no record and no stamp: every build would go
    manager.Shutdown();

    std::error_code ec;
    EXPECT_TRUE(fs::exists(outside / "UserScripts_ffffffff.dll", ec)) << "the prune followed the inner link";
    EXPECT_TRUE(fs::exists(outside / "UserScripts.pdb", ec)) << "the prune followed the inner link";
    EXPECT_FALSE(fs::exists(config.ActiveDir / "aaaaaaaa", ec)) << "the build folder stayed";
    fs::remove_all(root, ec);
}

// A link to a file among the builds is removed as one entry, and the file that it points to stays.
TEST(NativeScriptManager, ThePruneRemovesALinkToAFileAndKeepsTheFile)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_prune_file_link";
    ns::NativeBuildConfig config = MakePruneFixture(root);
    const fs::path outsideFile = root / "outside" / "UserScripts_ffffffff.dll";
    WriteFileInTree(outsideFile, "outside image");
    std::error_code ec;
    fs::create_symlink(outsideFile, config.ActiveDir / "UserScripts_ffffffff.dll", ec);
    if (ec)
        GTEST_SKIP() << "this account cannot make a symbolic link to a file (on Windows it needs Developer Mode): "
                     << ec.message();

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    manager.SetBuildConfig(config); // no record and no stamp: every build would go
    manager.Shutdown();

    EXPECT_TRUE(fs::exists(outsideFile, ec)) << "the prune deleted the file that a link points to";
    EXPECT_FALSE(fs::exists(fs::symlink_status(config.ActiveDir / "UserScripts_ffffffff.dll", ec)))
        << "the link itself stayed";
    fs::remove_all(root, ec);
}

// ---------------------------------------------------------------------------
// The source walk behind the staleness digest and the empty-project gate. A
// package whose sources sit at its root builds into a .Cache inside that root,
// so a walk that counted what the build writes would leave the module stale
// against its own output and swap a fresh generation on every editor launch.
// ---------------------------------------------------------------------------

TEST(NativeSourceTree, BuildOutputInsideTheSourceRootLeavesTheDigestAlone)
{
    const fs::path root = fs::temp_directory_path() / "ge_nst_embedded_build";
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteFileInTree(root / "Source" / "Widen.cpp", "void Widen() {}\n");
    WriteFileInTree(root / "Include" / "Widen.h", "#pragma once\n");

    const std::uint64_t base = HashModuleSources(root, {});

    // What a build of this very module writes inside its own root.
    const fs::path buildDir = root / ".Cache" / "NativeScripts" / "build";
    WriteFileInTree(buildDir / "Widen.gen.cpp", "// scanner-generated registrations\n");
    WriteFileInTree(buildDir / "CMakeFiles" / "4.0.0" / "CompilerIdCXX" / "CMakeCXXCompilerId.cpp",
                    "int main(int argc, char* argv[]) { return 0; }\n");
    WriteFileInTree(buildDir / "ShowIncludes" / "probe.h", "#pragma once\n");
    EXPECT_EQ(HashModuleSources(root, {}), base)
        << "the module's own build output is not one of its sources";

    // A real edit still invalidates.
    WriteFileInTree(root / "Source" / "More.cpp", "void More() {}\n");
    EXPECT_NE(HashModuleSources(root, {}), base)
        << "a source added under the module's own tree must change the digest";

    fs::remove_all(root, ec);
}

TEST(NativeSourceTree, APackagesTestsFolderLeavesItsModuleDigestAlone)
{
    // The generated project of a module rooted at the package root skips the
    // package's Tests folder, so an edit there must not invalidate the module.
    const fs::path root = fs::temp_directory_path() / "ge_nst_package_tests";
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteFileInTree(root / "Source" / "Widen.cpp", "void Widen() {}\n");

    const std::uint64_t base = HashModuleSources(root, root);
    WriteFileInTree(root / "Tests" / "WidenTests.cpp", "void WidenTests() {}\n");
    EXPECT_EQ(HashModuleSources(root, root), base);
    EXPECT_NE(HashModuleSources(root, {}), base) << "a project's own Tests folder is hashed";

    fs::remove_all(root, ec);
}

TEST(NativeSourceTree, BuildOutputInsideTheSourceRootDoesNotOpenTheEmptyProjectGate)
{
    const fs::path root = fs::temp_directory_path() / "ge_nst_embedded_build_gate";
    std::error_code ec;
    fs::remove_all(root, ec);
    WriteFileInTree(root / ".Cache" / "NativeScripts" / "build" / "UserScripts.gen.cpp",
                    "// scanner-generated registrations\n");
    EXPECT_FALSE(ns::HasWatchedNativeSource(root)) << "a leftover build tree is not user code";

    WriteFileInTree(root / "Source" / "Widen.cpp", "void Widen() {}\n");
    EXPECT_TRUE(ns::HasWatchedNativeSource(root));

    fs::remove_all(root, ec);
}

namespace
{
// A package with two halves, configured the way the collector configures them: the runtime half
// rooted at Native/, the editor half rooted at Editor/ with a dependency on the whole runtime half.
struct TwoHalfPackage
{
    fs::path Root;
    ns::NativeBuildConfig Runtime;
    ns::NativeBuildConfig Editor;
};

TwoHalfPackage MakeTwoHalfPackage(const fs::path& root)
{
    TwoHalfPackage package{root, {}, {}};
    package.Runtime.SourceDir = root / "Native";
    package.Runtime.PackageRootDir = root;
    package.Runtime.BuildDir = root / ".Cache" / "NativeScripts" / "build";
    package.Runtime.ActiveDir = root / ".Cache" / "NativeScripts" / "active";
    package.Runtime.ModuleName = "Toolkit";
    package.Editor = package.Runtime;
    package.Editor.SourceDir = root / "Editor";
    package.Editor.Dependencies = {ns::NativeModuleDependency{"Toolkit", "toolkit", root / "Native", root, {root / "Native"}}};
    package.Editor.BuildDir = root / ".Cache" / "NativeScripts" / "build-editor";
    package.Editor.ActiveDir = root / ".Cache" / "NativeScripts" / "active-editor";
    package.Editor.ModuleName = "Toolkit.Editor";
    WriteFileInTree(root / "Native" / "Options.h", "#pragma once\nstruct Options { int Depth; };\n");
    WriteFileInTree(root / "Native" / "Tree.cpp", "int Tree() { return 1; }\n");
    WriteFileInTree(root / "Editor" / "Plugin.cpp", "#include \"Options.h\"\n");
    return package;
}
} // namespace

// An editor half compiles against its runtime half's headers, so an edit of one of them changes
// both modules. A runtime source edit changes the runtime module only.
TEST(NativeSourceTree, AHeaderOfAnIncludedFolderIsASourceOfEveryModuleThatIncludesIt)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_included"));
    const TwoHalfPackage package = MakeTwoHalfPackage(scratch.Path() / "toolkit");
    const std::uint64_t runtimeBase = ns::NativeSourceTree(package.Runtime).HashFolders(0);
    const std::uint64_t editorBase = ns::NativeSourceTree(package.Editor).HashFolders(0);

    WriteFileInTree(package.Root / "Native" / "Options.h", "#pragma once\nstruct Options { int Depth; int Seed; };\n");
    const std::uint64_t runtimeAfterHeader = ns::NativeSourceTree(package.Runtime).HashFolders(0);
    const std::uint64_t editorAfterHeader = ns::NativeSourceTree(package.Editor).HashFolders(0);
    EXPECT_NE(runtimeAfterHeader, runtimeBase);
    EXPECT_NE(editorAfterHeader, editorBase) << "the editor half compiles against the edited header";

    WriteFileInTree(package.Root / "Native" / "Tree.cpp", "int Tree() { return 2 + 0; }\n");
    EXPECT_NE(ns::NativeSourceTree(package.Runtime).HashFolders(0), runtimeAfterHeader);
    EXPECT_EQ(ns::NativeSourceTree(package.Editor).HashFolders(0), editorAfterHeader)
        << "the editor half compiles no source of its runtime half";
}

// A header that moves from the include folder to the source root, with its name, time and size,
// changes the digest: the module compiles it from another folder now.
TEST(NativeSourceTree, AHeaderThatMovesBetweenFoldersChangesTheDigest)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_moved"));
    ns::NativeBuildConfig editor;
    editor.SourceDir = scratch.Path() / "Editor";
    editor.Dependencies = {ns::NativeModuleDependency{"Shared", "shared", scratch.Path() / "Native", scratch.Path(),
                                                      {scratch.Path() / "Native"}}};
    // Sorted, the entries read the same with the header in either folder; only the folder tells them apart.
    WriteFileInTree(editor.SourceDir / "Plugin.cpp", "void Plugin() {}\n");
    WriteFileInTree(scratch.Path() / "Native" / "Shared.h", "#pragma once\n");
    const std::uint64_t base = ns::NativeSourceTree(editor).HashFolders(0);

    std::error_code ec;
    fs::rename(scratch.Path() / "Native" / "Shared.h", editor.SourceDir / "Shared.h", ec);
    ASSERT_FALSE(ec) << ec.message();
    EXPECT_NE(ns::NativeSourceTree(editor).HashFolders(0), base);
}

// A change of a dependency's public folders alone, with no file moved, changes the digest: the
// cached build of the dependent used the old include path.
TEST(NativeSourceTree, AChangeOfTheIncludeFoldersOfADependencyChangesTheDigest)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_include_dirs"));
    const fs::path packageRoot = scratch.Path() / "sim-core";
    ns::NativeBuildConfig project;
    project.SourceDir = scratch.Path() / "Assets";
    project.Dependencies = {ns::NativeModuleDependency{"SimCore", "sim-core", packageRoot / "Native", packageRoot,
                                                       {packageRoot / "Native" / "Include"}}};
    WriteFileInTree(project.SourceDir / "Game.cpp", "void Game() {}\n");
    WriteFileInTree(packageRoot / "Native" / "Include" / "Sim" / "Queue.h", "#pragma once\n");
    const std::uint64_t base = ns::NativeSourceTree(project).HashFolders(0);

    project.Dependencies[0].IncludeDirs = {packageRoot / "Native"};
    EXPECT_NE(ns::NativeSourceTree(project).HashFolders(0), base);
}

// A module that includes another package's module skips that package's Tests folder, as the
// package's own module does: a test header there is no source of the dependent.
TEST(NativeSourceTree, AnIncludeFolderOfAnotherPackageSkipsThatPackagesTestsFolder)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_dep_tests"));
    const fs::path packageRoot = scratch.Path() / "Packages" / "sim-core";
    ns::NativeBuildConfig project;
    project.SourceDir = scratch.Path() / "Assets";
    project.Dependencies = {ns::NativeModuleDependency{"SimCore", "sim-core", packageRoot, packageRoot,
                                                       {packageRoot / "Include"}}};
    WriteFileInTree(project.SourceDir / "Game.cpp", "void Game() {}\n");
    WriteFileInTree(packageRoot / "Include" / "Sim" / "Queue.h", "#pragma once\n");
    WriteFileInTree(packageRoot / "Source" / "Queue.cpp", "void Queue() {}\n");
    const ns::NativeSourceTree tree(project);
    const std::uint64_t base = tree.HashFolders(0);

    const fs::path testHeader = packageRoot / "Tests" / "QueueFixture.h";
    WriteFileInTree(testHeader, "#pragma once\n");
    EXPECT_EQ(tree.HashFolders(0), base) << "a header of the package's Tests folder changed the dependent's digest";
    EXPECT_FALSE(tree.Contains(testHeader));
}

// The watcher's test takes what the digest hashes: every source extension under the source root,
// headers only under an include folder, nothing the ignore rules skip, and nothing outside the
// module's folders. An SDK include folder holds no source of the module.
TEST(NativeSourceTree, ContainsTheSourcesTheDigestHashesAndNothingElse)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_contains"));
    TwoHalfPackage package = MakeTwoHalfPackage(scratch.Path() / "toolkit");
    package.Editor.IncludeDirs = {scratch.Path() / "SDK" / "include"};
    const ns::NativeSourceTree tree(package.Editor);

    for (const std::string_view extension : ns::kNativeTranslationUnitExtensions)
        EXPECT_TRUE(tree.Contains(package.Root / "Editor" / "Panels" / ("Panel" + std::string(extension)))) << extension;
    for (const std::string_view extension : ns::kNativeHeaderExtensions)
        EXPECT_TRUE(tree.Contains(package.Root / "Native" / "Panels" / ("Options" + std::string(extension)))) << extension;
    EXPECT_TRUE(tree.Contains(package.Root / "Editor" / "Panel.CPP")) << "extensions compare without case";

    EXPECT_FALSE(tree.Contains(package.Root / "Native" / "Tree.cpp")) << "an include folder gives headers only";
    EXPECT_FALSE(tree.Contains(package.Root / "Editor" / "cmake-build-debug" / "Plugin.gen.cpp"))
        << "a build tree inside the root is skipped as the walk skips it";
    WriteFileInTree(package.Root / "Editor" / "Tools" / "build" / "CMakeCache.txt", "");
    EXPECT_FALSE(tree.Contains(package.Root / "Editor" / "Tools" / "build" / "Probe.cpp"))
        << "a folder with a tool output name and its marker file is skipped as the walk skips it";
    EXPECT_FALSE(tree.Contains(package.Root / "Editor" / ".vscode" / "Probe.cpp")) << "a dot folder is skipped";
    EXPECT_FALSE(tree.Contains(package.Root / "Editor" / "Notes.txt"));
    EXPECT_FALSE(tree.Contains(package.Root / "EditorTools" / "Tool.cpp")) << "a sibling that shares a name prefix";
    EXPECT_FALSE(tree.Contains(scratch.Path() / "SDK" / "include" / "Engine.h"));
}

namespace
{
// A file of each rule by which the generated project compiles no file the glob found, with the
// rule; UserModuleBuildLoadTest builds the same files (TheBuildCompilesNoFileThatIsNoSource).
struct SkippedFile
{
    const char* RelativePath;
    const char* Rule;
};
constexpr SkippedFile kFilesThatAreNoSource[] = {
    {".hidden/InDotFolder.cpp", "a folder whose name starts with a dot"},
    {"Scripts/.DotFile.cpp", "a file whose name starts with a dot"},
    {"Scripts/Skipped.cc", "an extension that the root's .assetignore names"},
    {"Source/main.cpp", "a Player template source"},
    {"source/PLAYERAPPLICATION.cpp", "a Player template source, in another case"},
};
} // namespace

// The digest and the watcher skip each file that the generated project does not compile, so an
// edit of it starts no rebuild. A file named like a template source below the root is a source.
TEST(NativeSourceTree, AFileTheBuildDoesNotCompileIsNoSource)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_skipped"));
    ns::NativeBuildConfig config;
    config.SourceDir = scratch.Path() / "Assets";
    WriteFileInTree(config.SourceDir / "Scripts" / "Keep.cpp", "void Keep() {}\n");
    WriteFileInTree(config.SourceDir / ".assetignore", "*.cc\n");
    const ns::NativeSourceTree tree(config);
    const std::uint64_t base = tree.HashFolders(0);

    for (const SkippedFile& skipped : kFilesThatAreNoSource)
    {
        const fs::path file = config.SourceDir / skipped.RelativePath;
        WriteFileInTree(file, "#error not a source of the module\n");
        EXPECT_EQ(tree.HashFolders(0), base) << skipped.Rule;
        EXPECT_FALSE(tree.Contains(file)) << skipped.Rule;
    }

    const fs::path nested = config.SourceDir / "Scripts" / "Source" / "main.cpp";
    WriteFileInTree(nested, "int NestedMain() { return 1; }\n");
    EXPECT_NE(tree.HashFolders(0), base) << "the template rule holds only directly under the root";
    EXPECT_TRUE(tree.Contains(nested));
}

// A source whose name the Windows code page cannot hold is hashed and recognized like any other.
TEST(NativeSourceTree, ASourceWhoseNameTheCodePageCannotHoldIsASource)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nst_utf8"));
    ns::NativeBuildConfig config;
    config.SourceDir = scratch.Path() / "Assets";
    WriteFileInTree(config.SourceDir / "Widen.cpp", "void Widen() {}\n");
    const ns::NativeSourceTree tree(config);
    const std::uint64_t base = tree.HashFolders(0);

    const fs::path header = config.SourceDir / fs::path(u8"プロジェクト.h");
    WriteFileInTree(header, "#pragma once\n");
    EXPECT_NE(tree.HashFolders(0), base);
    EXPECT_TRUE(tree.Contains(header));
}

namespace
{
using nst::ManagerTakesTheWrite;

// A project module rooted at <root>/Project/Assets, its build folders beside it.
ns::NativeBuildConfig MakeProjectModuleConfig(const fs::path& root)
{
    ns::NativeBuildConfig config;
    config.SourceDir = root / "Project" / "Assets";
    config.BuildDir = root / "Project" / ".Cache" / "NativeScripts" / "build";
    config.ActiveDir = root / "Project" / ".Cache" / "NativeScripts" / "active";
    std::error_code ec;
    fs::create_directories(config.SourceDir, ec);
    return config;
}
} // namespace

// The build compiles every translation-unit extension, so an edit of a file of each is a change.
TEST(NativeScriptManager, AnEditOfEachTranslationUnitExtensionIsAChange)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_watch_tu"));
    const ns::NativeBuildConfig project = MakeProjectModuleConfig(scratch.Path());
    for (const std::string_view extension : ns::kNativeTranslationUnitExtensions)
    {
        ns::NativeScriptManager manager;
        ASSERT_TRUE(manager.Initialize(nullptr));
        manager.SetBuildConfig(project);
        manager.WatchSources();
        const fs::path file = project.SourceDir / "Scripts" / ("Enemy" + std::string(extension));
        EXPECT_TRUE(ManagerTakesTheWrite(manager, project.SourceDir, file)) << extension;
        manager.Shutdown();
    }
}

// A package module's sources, and the runtime half that an editor half includes, are watched like
// the project's own scripts.
TEST(NativeScriptManager, AnEditUnderAPackageModuleIsAChange)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_watch_pkg"));
    const ns::NativeBuildConfig project = MakeProjectModuleConfig(scratch.Path());
    const TwoHalfPackage package = MakeTwoHalfPackage(scratch.Path() / "Packages" / "toolkit");

    {
        ns::NativeScriptManager manager;
        ASSERT_TRUE(manager.Initialize(nullptr));
        manager.SetPackageModuleConfigs({package.Runtime});
        manager.SetBuildConfig(project);
        manager.WatchSources();
        EXPECT_TRUE(ManagerTakesTheWrite(manager, package.Runtime.SourceDir, package.Root / "Native" / "Grow.h"));
        manager.Shutdown();
    }
    {
        ns::NativeScriptManager manager;
        ASSERT_TRUE(manager.Initialize(nullptr));
        manager.SetPackageModuleConfigs({package.Editor});
        manager.SetBuildConfig(project);
        manager.WatchSources();
        EXPECT_TRUE(ManagerTakesTheWrite(manager, package.Root / "Native", package.Root / "Native" / "Options.h"))
            << "the editor half's include folder is watched";
        manager.Shutdown();
    }
}

// A package builds into folders that may lie inside a module root; a write there, or into an SDK
// include folder, is no change of a module, so a build does not start another one.
TEST(NativeScriptManager, BuildOutputInAModuleRootAndSdkHeadersAreNotAChange)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_watch_skip"));
    const fs::path packageRoot = scratch.Path() / "Packages" / "widen";
    const fs::path sdkInclude = scratch.Path() / "SDK" / "include";
    ns::NativeBuildConfig module;
    module.SourceDir = packageRoot;
    module.PackageRootDir = packageRoot;
    module.BuildDir = packageRoot / ".Cache" / "NativeScripts" / "build";
    module.ActiveDir = packageRoot / ".Cache" / "NativeScripts" / "active";
    module.IncludeDirs = {sdkInclude};
    module.ModuleName = "Widen";
    WriteFileInTree(packageRoot / "Source" / "Widen.cpp", "void Widen() {}\n");
    std::error_code ec;
    fs::create_directories(sdkInclude, ec);

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    manager.SetPackageModuleConfigs({module});
    manager.WatchSources();
    EXPECT_FALSE(ManagerTakesTheWrite(manager, packageRoot, packageRoot / "cmake-build-debug" / "Widen.gen.cpp"));
    EXPECT_FALSE(ManagerTakesTheWrite(manager, sdkInclude, sdkInclude / "Engine.h"));
    EXPECT_TRUE(ManagerTakesTheWrite(manager, packageRoot, packageRoot / "Source" / "Widen.cpp"))
        << "the manager watches the module, so the two writes above were seen and dropped";
    manager.Shutdown();
}

// ---------------------------------------------------------------------------
// The build record: the contract between the editor's build cache, the packaged-game staging step, and
// the Player's prebuilt loader. Which engine a module fits stands in the module (ModuleMarkTests.cpp).
// ---------------------------------------------------------------------------
TEST(BuildCacheRecord, RoundTripsBothLines)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_roundtrip";
    std::error_code ec;
    fs::remove_all(dir, ec);

    ASSERT_TRUE(ns::WriteBuildCacheRecord(dir, ns::BuildCacheRecord{"full", "some/dir/UserScripts.dll"}));
    const auto record = ns::ReadBuildCacheRecord(dir);
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ(record->Digest, "full");
    EXPECT_EQ(record->DllPath, "some/dir/UserScripts.dll");

    fs::remove_all(dir, ec);
}

TEST(BuildCacheRecord, AbsentFileOrEmptyDllPathReadsAsNoRecord)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_absent";
    std::error_code ec;
    fs::remove_all(dir, ec);
    EXPECT_FALSE(ns::ReadBuildCacheRecord(dir).has_value());

    ASSERT_TRUE(ns::WriteBuildCacheRecord(dir, ns::BuildCacheRecord{"full", ""}));
    EXPECT_FALSE(ns::ReadBuildCacheRecord(dir).has_value()) << "a record naming no DLL is no record";

    fs::remove_all(dir, ec);
}

// The code of a module runs while the system loads its file. A module of another engine version, one without
// a mark, one of an editor and one of another toolchain are refused before that, in a packaged game too.
TEST(NativeScriptManager, AModuleThatDoesNotFitThisEngineIsRefusedBeforeItsFileLoads)
{
    GE_ModuleMark ofAnEditor = nst::MarkForThisEngine();
    ofAnEditor.EditorInterface = 1u;
    GE_ModuleMark otherToolchain = nst::MarkForThisEngine();
    ++otherToolchain.Toolchain.StdLibAbiTag;
    GE_ModuleMark otherInstrumentation = nst::MarkForThisEngine();
    otherInstrumentation.DebugInstrumentation ^= 1u;
    const struct
    {
        const char* Name;
        std::string Bytes;
        const char* Reason; // null: the file loads
    } cases[] = {
        {"this engine", nst::FakeModule(), nullptr},
        {"another engine", nst::FakeModule(nst::MarkForAnotherEngine()), "another engine version"},
        {"no mark", "not-a-real-dll", "does not say for which engine version"},
        {"an editor", nst::FakeModule(ofAnEditor), "another editor version"},
        {"another toolchain", nst::FakeModule(otherToolchain), "StdLibAbiTag"},
        {"the other instrumentation", nst::FakeModule(otherInstrumentation), "GE_DEBUG_INSTRUMENTATION"},
    };
    for (const auto& test : cases)
        for (const bool isPackagedGame : {true, false})
        {
            SCOPED_TRACE(std::string(test.Name) + (isPackagedGame ? ", packaged game" : ", project"));
            const GameEngine::TestUtils::ScopedTempDir root(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_mark"));
            const fs::path recordDir =
                isPackagedGame ? root.Path() / "NativeScripts"
                               : ns::NativeModuleCacheDir(root.Path() / ".Cache", ns::EngineBuildConfiguration()) / "build";
            const fs::path module = recordDir / "UserScripts.dll";
            WriteFileInTree(module, test.Bytes);
            ASSERT_TRUE(ns::WriteBuildCacheRecord(
                recordDir, ns::BuildCacheRecord{"digest", isPackagedGame ? "NativeScripts/UserScripts.dll"
                                                                         : GameEngine::PathToUtf8(module)}));
            int mapBegins = 0;
            std::vector<std::string> lines;
            {
                GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
                ns::NativeScriptManager manager;
                ASSERT_TRUE(manager.Initialize(nullptr));
                ns::NativeScriptManager::ModuleImageObserver observer;
                observer.ImageMapBegin = [&mapBegins] { ++mapBegins; };
                observer.ImageMapEnd = [](std::uint64_t, std::uint64_t) {};
                manager.SetModuleImageObserver(std::move(observer));
                EXPECT_FALSE(manager.LoadPrebuiltUserModule(root.Path()));
                manager.Shutdown();
            }
            EXPECT_EQ(mapBegins, test.Reason ? 0 : 1);
            if (test.Reason)
            {
                const std::string line = GameEngine::TestLog::FirstLineContaining(lines, test.Reason);
                EXPECT_NE(line.find("Export an exported game again"), std::string::npos) << "no line says why and what to do";
            }
        }
}

// Nothing says that the module fits while another program holds its file, so it does not load. Its engine version is
// not the reason: a new export would change nothing.
TEST(NativeScriptManager, AModuleThatAnotherProgramHoldsIsRefusedWithThatReason)
{
    const GameEngine::TestUtils::ScopedTempDir root(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_held"));
    const fs::path module = root.Path() / "NativeScripts" / "UserScripts.dll";
    WriteFileInTree(module, nst::FakeModule());
    ASSERT_TRUE(ns::WriteBuildCacheRecord(module.parent_path(),
                                          ns::BuildCacheRecord{"digest", "NativeScripts/UserScripts.dll"}));
    const GameEngine::TestUtils::ScopedUnreadableFile held(module);
    if (!held.Holds())
        GTEST_SKIP() << "this user reads each file";
    int mapBegins = 0;
    std::vector<std::string> errors;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
        ns::NativeScriptManager manager;
        ASSERT_TRUE(manager.Initialize(nullptr));
        ns::NativeScriptManager::ModuleImageObserver observer;
        observer.ImageMapBegin = [&mapBegins] { ++mapBegins; };
        observer.ImageMapEnd = [](std::uint64_t, std::uint64_t) {};
        manager.SetModuleImageObserver(std::move(observer));
        EXPECT_FALSE(manager.LoadPrebuiltUserModule(root.Path()));
        manager.Shutdown();
    }
    EXPECT_EQ(mapBegins, 0);
    const std::string line = GameEngine::TestLog::FirstLineContaining(errors, "another program has its file open");
    EXPECT_NE(line.find(", then start the game again."), std::string::npos) << "no line says why and what to do";
}

#if defined(__APPLE__)
namespace {
// Loads the packaged module from the content root the Player passes for an executable in
// `contents`/MacOS, and counts ImageMapBegin: the manager fires it right before the load,
// after it found the record and the dylib that record names on disk.
int PackagedModuleMapBeginsFromThePlayerContentRoot(const fs::path& contents)
{
    int mapBegins = 0;
    ns::NativeScriptManager mgr;
    if (!mgr.Initialize(nullptr))
        return -1;
    ns::NativeScriptManager::ModuleImageObserver observer;
    observer.ImageMapBegin = [&mapBegins] { ++mapBegins; };
    observer.ImageMapEnd = [](std::uint64_t, std::uint64_t) {};
    mgr.SetModuleImageObserver(std::move(observer));
    // The fixture dylibs export no user-module entry points, so the load itself fails.
    EXPECT_FALSE(mgr.LoadPrebuiltUserModule(GameEngine::ApplicationPaths::InstallContentRootFor(contents / "MacOS")));
    mgr.Shutdown();
    return mapBegins;
}
} // namespace

// A packaged macOS game: the exporter stages the record in Contents/Resources/NativeScripts
// (MacBundleAssembler::MoveNativeModulesIntoFrameworks) with the dylib in Contents/Frameworks, recorded
// relative to Contents/Resources. The Player passes InstallContentRootFor(Contents/MacOS). The
// record is written at the exporter's literal path, not one derived from the function under test,
// so a content root other than Contents/Resources finds no record. (Contents/MacOS and
// Contents/Resources both sit beside Frameworks, so the record's "../Frameworks" alone cannot tell
// them apart.)
TEST(NativeScriptManager, PackagedMacBundleRecordInResourcesReachesTheFrameworksDylib)
{
    const fs::path contents = fs::temp_directory_path() / "ge_nsm_mac_bundle" / "Game.app" / "Contents";
    std::error_code ec;
    fs::remove_all(contents.parent_path().parent_path(), ec);
    fs::create_directories(contents / "MacOS", ec);
    WriteFileInTree(contents / "Frameworks" / "UserScripts.dylib", nst::FakeModule());
    const fs::path recordDir = contents / "Resources" / "NativeScripts";
    fs::create_directories(recordDir, ec);
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        recordDir, ns::BuildCacheRecord{"packaged", "../Frameworks/UserScripts.dylib"}));

    EXPECT_EQ(PackagedModuleMapBeginsFromThePlayerContentRoot(contents), 1)
        << "the Player's content root did not reach the record in " << recordDir << " or the dylib it names";
    fs::remove_all(contents.parent_path().parent_path(), ec);
}

// The exporter's write and the Player's read, joined: the export stages a project's native module
// into the bundle's content root (StageNativeUserScriptsForPackage, as on every target) and
// MacBundleAssembler::MoveNativeModulesIntoFrameworks moves it into Contents/Frameworks; the
// Player's load from its content root reaches it. The move runs install_name_tool on the dylib,
// so the fixture is a real (dependency-free) Mach-O dylib built beside this test.
TEST(NativeScriptManager, MacExportNativeModuleIsWhereThePlayerLoadsIt)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_mac_export";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path projectRoot = root / "Project";
    const fs::path editorBuildDir =
        ns::NativeModuleCacheDir(projectRoot / ".Cache", ns::EngineBuildConfiguration()) / "build";
    fs::create_directories(editorBuildDir, ec);
    const fs::path editorDylib = editorBuildDir / "UserScripts.dylib";
    fs::copy_file(GE_MAC_BUNDLE_FIXTURE_DYLIB, editorDylib, ec);
    ASSERT_FALSE(ec) << "copy the fixture dylib " << GE_MAC_BUNDLE_FIXTURE_DYLIB << ": " << ec.message();
    ASSERT_TRUE(ns::WriteBuildCacheRecord(editorBuildDir,
                                          ns::BuildCacheRecord{"digest", GameEngine::PathToUtf8(editorDylib)}));

    const fs::path bundle = root / "Game.app";
    const fs::path contentRoot = GameEngine::ApplicationPaths::InstallContentRootFor(bundle / "Contents" / "MacOS");
    std::vector<std::string> errors;
    ASSERT_EQ(GameEngine::StageNativeUserScriptsForPackage(projectRoot, contentRoot, {ns::HostModuleMark(0u), {}}, errors, false),
              GameEngine::NativeScriptStageOutcome::Staged);
    ASSERT_TRUE(GameEngine::MacBundleAssembler::MoveNativeModulesIntoFrameworks(bundle, errors));
    for (const std::string& error : errors)
        ADD_FAILURE() << error;
    ASSERT_TRUE(fs::exists(bundle / "Contents" / "Frameworks" / "UserScripts.dylib"));

    EXPECT_EQ(PackagedModuleMapBeginsFromThePlayerContentRoot(bundle / "Contents"), 1)
        << "the record the export wrote is not where the Player's content root looks for it";
    fs::remove_all(root, ec);
}
#endif

namespace
{
constexpr std::string_view kLiveCaptureLine = "the capture of this test is live";
constexpr std::string_view kBuildConfigurationHint = "Open the project in a ";

// The warnings that a prebuilt load of `root` logs, which finds no module. One warning of the test's
// own proves that the capture is live, so an empty result means that the load logged none.
std::vector<std::string> WarningsOfAFailedPrebuiltLoad(const fs::path& root)
{
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("{}", kLiveCaptureLine);
        ns::NativeScriptManager manager;
        EXPECT_TRUE(manager.Initialize(nullptr));
        EXPECT_FALSE(manager.LoadPrebuiltUserModule(root));
        manager.Shutdown();
        Logger::Log::Flush();
    }
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, kLiveCaptureLine), 1u) << "the log capture saw nothing";
    return lines;
}
} // namespace

// The cache holds a build of another configuration only. The loader of the running configuration
// says which build is missing and how to make it, not that the project has no native scripts.
TEST(NativeScriptManager, AMissingBuildOfTheRunningConfigurationNamesTheConfigurationToBuild)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_other_config"));
    const std::string configuration(ns::EngineBuildConfiguration());
    const std::string otherConfiguration = configuration + "Other";
    const fs::path otherBuildDir = ns::NativeModuleCacheDir(scratch.Path() / ".Cache", otherConfiguration) / "build";
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        otherBuildDir,
        ns::BuildCacheRecord{"dev", GameEngine::PathToUtf8(otherBuildDir / "UserScripts.dll")}));

    const std::vector<std::string> lines = WarningsOfAFailedPrebuiltLoad(scratch.Path());
    const std::string warning = GameEngine::TestLog::FirstLineContaining(
        lines, std::string(kBuildConfigurationHint) + configuration + " editor");
    EXPECT_NE(warning.find(otherConfiguration), std::string::npos)
        << "no warning names the missing build and the build that the cache holds";
    EXPECT_NE(warning.find("native module 'UserScripts'"), std::string::npos) << "the warning does not name the module";
}

// A project with no native scripts, and a record of another configuration that names no DLL, are no
// build of another configuration: the loader logs no warning about a configuration to build.
TEST(NativeScriptManager, NoBuildOfAnotherConfigurationLogsNoConfigurationToBuild)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_no_config"));
    const fs::path emptyProject = scratch.Path() / "Empty";
    std::error_code ec;
    fs::create_directories(emptyProject, ec);
    const fs::path recordWithoutDll = scratch.Path() / "NoDll";
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        ns::NativeModuleCacheDir(recordWithoutDll / ".Cache", std::string(ns::EngineBuildConfiguration()) + "Other") /
            "build",
        ns::BuildCacheRecord{"dev", ""}));

    for (const fs::path& root : {emptyProject, recordWithoutDll})
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(WarningsOfAFailedPrebuiltLoad(root), kBuildConfigurationHint),
                  0u)
            << GameEngine::PathToUtf8(root);
}

// A module can call a function that this engine does not have, although its mark fits: the header still declares it. The
// system then refuses the file, so the load error itself must name the fix.
TEST(NativeScriptManager, AModuleThatTheSystemCannotMapIsToldTheFix)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_no_map"));
#if defined(GE_NATIVE_MISSING_SYMBOL_PROBE)
    const fs::path module = GameEngine::PathFromUtf8(GE_NATIVE_MISSING_SYMBOL_PROBE);
    static constexpr std::string_view kSystemText = "GE_FunctionOfAnotherEngineVersion";
#else
    const fs::path module = scratch.Path() / "NoLibrary.dll";
    WriteFileInTree(module, nst::FakeModule());
    static constexpr std::string_view kSystemText = "cannot load the module: ";
#endif
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        ns::NativeModuleCacheDir(scratch.Path(), ns::EngineBuildConfiguration()) / "build",
        ns::BuildCacheRecord{"dev", GameEngine::PathToUtf8(module)}));

    std::vector<std::string> refusals = WarningsOfAFailedPrebuiltLoad(scratch.Path());
    std::erase_if(refusals, [](const std::string& line) { return line.find(kSystemText) == std::string::npos; });
    ASSERT_FALSE(refusals.empty()) << "the log keeps the text of the system";
    for (const std::string& line : refusals)
        EXPECT_NE(line.find("the module calls a function that this engine does not have. Change the call"), std::string::npos) << line;
}

// A project with native script sources and no build of its module is told so, with the fix: the
// loader does not say that the project has no native scripts. A project without sources still does.
TEST(NativeScriptManager, AProjectWithScriptSourcesAndNoBuiltModuleIsToldSo)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_unbuilt"));
    const fs::path withSources = scratch.Path() / "WithSources";
    WriteFileInTree(withSources / "Assets" / "Scripts" / "Broken.cpp", "int Broken( { return 1; }\n");
    const fs::path withoutSources = scratch.Path() / "WithoutSources";
    WriteFileInTree(withoutSources / "Assets" / "Scenes" / "Main.scene", "{}\n");

    for (const fs::path& root : {withSources, withoutSources})
    {
        std::vector<std::string> lines;
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Info);
            Logger::Log::Warning("{}", kLiveCaptureLine);
            ns::NativeScriptManager manager;
            EXPECT_TRUE(manager.Initialize(nullptr));
            EXPECT_FALSE(manager.LoadPrebuiltUserModule(root));
            manager.Shutdown();
            Logger::Log::Flush();
        }
        ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(lines, kLiveCaptureLine), 1u) << "the capture saw nothing";
        const bool hasSources = root == withSources;
        const std::string told = GameEngine::TestLog::FirstLineContaining(lines, "has native script sources and no built module");
        EXPECT_EQ(!told.empty(), hasSources) << GameEngine::PathToUtf8(root);
        if (hasSources)
            EXPECT_NE(told.find("Open the project in a " + std::string(ns::EngineBuildConfiguration()) + " editor"),
                      std::string::npos)
                << "the line does not say how to build the scripts: " << told;
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(lines, "(no native scripts)"), hasSources ? 0u : 1u)
            << GameEngine::PathToUtf8(root);
    }
}

// The cache holds a build of another configuration only: the project's scripts are not built for the
// running configuration, and the warning names that configuration. The next load of a project without
// scripts clears the fact.
TEST(NativeScriptManager, AProjectBuiltInAnotherConfigurationOnlyHasUnbuiltScripts)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_unbuilt_config"));
    const std::string configuration(ns::EngineBuildConfiguration());
    const fs::path builtElsewhere = scratch.Path() / "BuiltElsewhere";
    const fs::path otherBuildDir =
        ns::NativeModuleCacheDir(builtElsewhere / ".Cache", configuration + "Other") / "build";
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        otherBuildDir,
        ns::BuildCacheRecord{"dev", GameEngine::PathToUtf8(otherBuildDir / "UserScripts.dll")}));
    const fs::path withoutScripts = scratch.Path() / "WithoutScripts";
    WriteFileInTree(withoutScripts / "Assets" / "Scenes" / "Main.scene", "{}\n");

    std::vector<std::string> lines;
    GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    EXPECT_FALSE(manager.LoadPrebuiltUserModule(builtElsewhere));
    EXPECT_TRUE(manager.ProjectHasUnbuiltScripts()) << "a build of another configuration only is no loaded module";
    Logger::Log::Flush();
    const std::string warning =
        GameEngine::TestLog::FirstLineContaining(lines, std::string(kBuildConfigurationHint) + configuration + " editor");
    EXPECT_FALSE(warning.empty()) << "no warning names the running configuration " << configuration
                                  << " as the one to build in";

    EXPECT_FALSE(manager.LoadPrebuiltUserModule(withoutScripts));
    EXPECT_FALSE(manager.ProjectHasUnbuiltScripts()) << "a project without scripts kept the fact of the last project";
    manager.Shutdown();
}

// ---------------------------------------------------------------------------
// C3: the toolchain in the mark of a module. LoadModule refuses a user DLL whose toolchain differs
// from the host's in ANY field, with a diagnostic naming the field. The comparison is pure logic —
// tested here directly; the accept path is proven end-to-end by UserModuleBuildLoadTest.
// ---------------------------------------------------------------------------
TEST(ToolchainFingerprint, HostFingerprintIsPopulated)
{
    const GE_ToolchainFingerprint host = ns::HostToolchainFingerprint();
    EXPECT_NE(host.CompilerVendor, GE_COMPILER_UNKNOWN);
    EXPECT_NE(host.CompilerVersionMajor, 0u);
    EXPECT_NE(host.StdLibAbiTag, 0u) << "STL identity must be captured (see <version> include in the ABI header)";
}

TEST(ToolchainFingerprint, CaptureIsConsistentAcrossTranslationUnits)
{
    // This test TU and the engine's ToolchainFingerprint.cpp are different TUs of
    // the same build; the capture helper must produce identical values in both
    // (guards the "STL macros only exist after an STL include" pitfall).
    constexpr GE_ToolchainFingerprint local = GE_ThisToolchainFingerprint();
    EXPECT_EQ(ns::DescribeToolchainFingerprintMismatch(ns::HostToolchainFingerprint(), local), "");
}

TEST(ToolchainFingerprint, MatchingFingerprintsProduceNoDiagnostic)
{
    const GE_ToolchainFingerprint host = ns::HostToolchainFingerprint();
    EXPECT_EQ(ns::DescribeToolchainFingerprintMismatch(host, host), "");
}

TEST(ToolchainFingerprint, EachMismatchingFieldIsNamedInTheDiagnostic)
{
    const GE_ToolchainFingerprint host = ns::HostToolchainFingerprint();
    const struct
    {
        const char* Name;
        uint32_t GE_ToolchainFingerprint::*Field;
    } kFields[] = {
        {"CompilerVendor", &GE_ToolchainFingerprint::CompilerVendor},
        {"CompilerVersionMajor", &GE_ToolchainFingerprint::CompilerVersionMajor},
        {"CompilerVersionMinor", &GE_ToolchainFingerprint::CompilerVersionMinor},
        {"CrtId", &GE_ToolchainFingerprint::CrtId},
        {"IteratorDebugLevel", &GE_ToolchainFingerprint::IteratorDebugLevel},
        {"ZcFlags", &GE_ToolchainFingerprint::ZcFlags},
        {"StdLibAbiTag", &GE_ToolchainFingerprint::StdLibAbiTag},
    };
    for (const auto& field : kFields)
    {
        GE_ToolchainFingerprint doctored = host;
        doctored.*(field.Field) += 1u;
        const std::string diag = ns::DescribeToolchainFingerprintMismatch(host, doctored);
        EXPECT_NE(diag.find(field.Name), std::string::npos)
            << "diagnostic must name the mismatching field '" << field.Name << "', got: " << diag;
    }
}

TEST(ToolchainFingerprint, PaddingIsNotCompared)
{
    GE_ToolchainFingerprint doctored = ns::HostToolchainFingerprint();
    doctored._Padding += 1u;
    EXPECT_EQ(ns::DescribeToolchainFingerprintMismatch(ns::HostToolchainFingerprint(), doctored), "");
}

TEST(ToolchainFingerprint, ZeroedLegacyModuleFingerprintIsRefused)
{
    // A DLL built by a pre-C3 SDK exports all zeroes; that must read as a mismatch
    // (rebuild with the current SDK fixes it), never as "compatible".
    const GE_ToolchainFingerprint zeroed{};
    EXPECT_NE(ns::DescribeToolchainFingerprintMismatch(ns::HostToolchainFingerprint(), zeroed), "");
}

// ---------------------------------------------------------------------------
// Crash isolation (D3): a hot-reloaded user system that hard-faults in a hook is
// caught by the SEH guard, logged, and disabled until the next start — the host
// survives and later systems still run. The faulting path is Windows-only (SEH);
// off Windows the guard is a passthrough and the fault would kill the process, so
// that scenario is gated out.
// ---------------------------------------------------------------------------
namespace
{
// Minimal user systems for the registry tests. They ignore the World (the registry
// just forwards lifecycle calls); a counter proves the hook actually ran.
struct CountingUserSystem : ns::IUserSystem
{
    int updates = 0;
    void OnStart(GameEngine::ECS::World&) override {}
    void OnUpdate(GameEngine::ECS::World&, float) override { ++updates; }
    void OnDestroy(GameEngine::ECS::World&) override {}
};
constexpr ns::UserSystemType kCountingType{.Name = "CountingUserSystem"};

#ifdef _WIN32
// Read through a volatile so the deliberate null write is neither constant-folded nor
// flagged as an obvious null deref by the compiler.
volatile std::uintptr_t g_faultAddress = 0;

struct FaultingUserSystem : ns::IUserSystem
{
    int attempts = 0;
    void OnStart(GameEngine::ECS::World&) override {}
    void OnUpdate(GameEngine::ECS::World&, float) override
    {
        ++attempts; // observed AFTER the fault (we live in the test's frame, not OnUpdate's)
        *reinterpret_cast<volatile int*>(g_faultAddress) = 0x0BADC0DE; // access violation
    }
    void OnDestroy(GameEngine::ECS::World&) override {}
};
#endif
} // namespace

#ifdef _WIN32
TEST(NativeScriptCrashIsolation, HardFaultDisablesSystemAndHostSurvives)
{
    ns::ClearUserSystems();

    FaultingUserSystem faulty;
    CountingUserSystem healthy;
    // The faulty system runs first, and the healthy one must still run after its fault.
    const ns::ScopedUserSystem ofFaulty(faulty, {.Name = "FaultingUserSystem", .Order = -1});
    const ns::ScopedUserSystem ofHealthy(healthy, kCountingType);

    GameEngine::ECS::World world;
    ns::StartUserSystems(world);

    ns::TickUserSystems(world, 0.016f); // faulty hard-faults -> caught + disabled; healthy runs

    EXPECT_EQ(faulty.attempts, 1);
    EXPECT_EQ(healthy.updates, 1) << "a system after a faulting one must still tick";

    ns::TickUserSystems(world, 0.016f); // faulty now skipped; healthy ticks again

    EXPECT_EQ(faulty.attempts, 1) << "disabled system must not be invoked again";
    EXPECT_EQ(healthy.updates, 2);
    ns::StopUserSystems(world);
}
#endif

// All platforms: a healthy system ticks normally through the guard (no-fault path on
// Windows, plain passthrough elsewhere) across the full lifecycle.
TEST(NativeScriptCrashIsolation, HealthySystemTicksThroughGuard)
{
    ns::ClearUserSystems();

    CountingUserSystem healthy;
    const ns::ScopedUserSystem registration(healthy, kCountingType);

    GameEngine::ECS::World world;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 0.016f);
    ns::TickUserSystems(world, 0.016f);
    ns::StopUserSystems(world);

    EXPECT_EQ(healthy.updates, 2);
}

// ---------------------------------------------------------------------------
// Per-module registration (P1 packages): registrations carry the module id the
// host set while the module's registrars ran, and the per-module clear drops
// ONLY that module's systems — reloading one package can't wipe the project
// module (or another package).
// ---------------------------------------------------------------------------
TEST(UserSystemRegistry, PerModuleClearDropsOnlyThatModulesSystems)
{
    const auto modulesInOrder = []
    {
        std::vector<std::string> modules;
        for (const ns::RegisteredUserSystemType& registered : ns::RegisteredUserSystemTypes())
            modules.push_back(registered.Module.ModuleId);
        return modules;
    };
    ns::ClearUserSystems();

    CountingUserSystem projectSystem, packageSystem, packageSystemV2;
    const ns::ScopedUserSystem ofTheProject(projectSystem, kCountingType, "UserScripts");
    const ns::ScopedUserSystem ofThePackage(packageSystem, kCountingType, "OceanPack");
    // Equal order and name: the module id decides.
    EXPECT_EQ(modulesInOrder(), (std::vector<std::string>{"OceanPack", "UserScripts"}));

    // Package reload: clear + re-register the package module only.
    ns::ClearUserSystems("OceanPack");
    EXPECT_EQ(modulesInOrder(), std::vector<std::string>{"UserScripts"}) << "project module systems must survive";
    const ns::ScopedUserSystem ofTheNewPackage(packageSystemV2, kCountingType, "OceanPack");

    GameEngine::ECS::World world;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 0.016f);
    ns::StopUserSystems(world);
    EXPECT_EQ(projectSystem.updates, 1);
    EXPECT_EQ(packageSystemV2.updates, 1);
    EXPECT_EQ(packageSystem.updates, 0) << "the cleared registration must not tick";

    // And the symmetric direction: project reload leaves the package alone.
    ns::ClearUserSystems("UserScripts");
    EXPECT_EQ(modulesInOrder(), std::vector<std::string>{"OceanPack"});
}

// Registrations made while no module loads land on the empty module id and are cleared by the empty-id
// per-module clear.
TEST(UserSystemRegistry, UnbracketedRegistrationsLandOnEmptyModuleId)
{
    ns::ClearUserSystems();

    ASSERT_TRUE(ns::RegisterUserSystemType({.Name = "Loose",
                                            .Create = []() -> ns::IUserSystem* { return new CountingUserSystem(); },
                                            .Destroy = [](ns::IUserSystem* system) { delete system; }}));
    ASSERT_EQ(ns::RegisteredUserSystemTypes().size(), 1u);
    EXPECT_TRUE(ns::RegisteredUserSystemTypes()[0].Module.ModuleId.empty());

    ns::ClearUserSystems("");
    EXPECT_TRUE(ns::RegisteredUserSystemTypes().empty());
}

// ---------------------------------------------------------------------------
// P3 prebuilt package binaries: fingerprint-keyed platform dirs + lookup.
// ---------------------------------------------------------------------------

namespace
{
std::filesystem::path MakePrebuiltTempDir()
{
    const auto dir = std::filesystem::temp_directory_path() /
                     ("ns_prebuilt_" + std::to_string(std::random_device{}()));
    std::filesystem::create_directories(dir);
    return dir;
}

void WriteFileAt(const std::filesystem::path& p, const std::string& contents)
{
    std::filesystem::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << contents;
}
} // namespace

TEST(PrebuiltModuleBinaries, ShortHashIsStableAndFingerprintSensitive)
{
    const GE_ToolchainFingerprint host = ns::HostToolchainFingerprint();
    const std::string hash = ns::ToolchainFingerprintShortHash(host);
    EXPECT_EQ(hash.size(), 8u);
    EXPECT_EQ(hash, ns::ToolchainFingerprintShortHash(host)); // deterministic

    GE_ToolchainFingerprint other = host;
    other.CrtId ^= 0x1u; // debug<->release CRT flip must change the dir name
    EXPECT_NE(ns::ToolchainFingerprintShortHash(other), hash);

    GE_ToolchainFingerprint padded = host;
    padded._Padding = 0xFFFFFFFFu; // padding is never part of the identity
    EXPECT_EQ(ns::ToolchainFingerprintShortHash(padded), hash);
}

TEST(PrebuiltModuleBinaries, PlatformDirNameCarriesPlatformArchAndHash)
{
    const GE_ToolchainFingerprint host = ns::HostToolchainFingerprint();
    const std::string dir = ns::PrebuiltPlatformDirName(host);
#if defined(_WIN32)
    EXPECT_EQ(dir.rfind("windows-", 0), 0u) << dir;
#endif
    EXPECT_NE(dir.find(ns::ToolchainFingerprintShortHash(host)), std::string::npos) << dir;
}

TEST(PrebuiltModuleBinaries, ModuleFileNameIsTheModuleNameWithTheHostExtensionAndNoPrefix)
{
#if defined(_WIN32)
    EXPECT_EQ(ns::PrebuiltModuleFileName("Eztree.Editor"), "Eztree.Editor.dll");
#elif defined(__APPLE__)
    EXPECT_EQ(ns::PrebuiltModuleFileName("Eztree.Editor"), "Eztree.Editor.dylib");
#else
    EXPECT_EQ(ns::PrebuiltModuleFileName("Eztree.Editor"), "Eztree.Editor.so");
#endif
}

// Only a module whose mark fits is used. A caller that does not know the package definitions does not compare them.
TEST(PrebuiltModuleBinaries, LookupFindsTheModuleWhoseMarkFits)
{
    const GE_ModuleMark host = ns::HostModuleMark(0u);
    const std::vector<std::string> packages = {"GE_PACKAGE_WATER"};
    const auto root = MakePrebuiltTempDir();
    const auto prebuilt = root / "Binaries";
    const auto platformDir = prebuilt / ns::PrebuiltPlatformDirName(host.Toolchain);

#if defined(_WIN32)
    const char* dllName = "WaterPack.dll";
#elif defined(__APPLE__)
    const char* dllName = "WaterPack.dylib";
#else
    const char* dllName = "WaterPack.so";
#endif

    // Missing prebuilt root.
    auto lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", &packages);
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("does not exist"), std::string::npos) << lookup.Reason;

    // Root exists but only a foreign toolchain dir: reason names what ships.
    WriteFileAt(prebuilt / "windows-x64-00000000" / "placeholder.txt", "");
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", &packages);
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("windows-x64-00000000"), std::string::npos) << lookup.Reason;

    // Matching platform dir but no module DLL: CMake's own MODULE library name
    // (lib-prefixed .so on macOS and Linux) is not the probed name.
    WriteFileAt(platformDir / "unrelated.txt", "");
    WriteFileAt(platformDir / "libWaterPack.so", "");
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", &packages);
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("'" + std::string(dllName) + "' missing"), std::string::npos)
        << lookup.Reason;

    // The module fits.
    WriteFileAt(platformDir / dllName, nst::FakeModule(nst::MarkForThisEngine(packages)));
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", &packages);
    EXPECT_EQ(lookup.Dll, platformDir / dllName);
    EXPECT_TRUE(lookup.Reason.empty()) << lookup.Reason;

    const std::vector<std::string> otherPackages = {"GE_PACKAGE_WATER", "GE_PACKAGE_WIND"};
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", &otherPackages);
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("other packages"), std::string::npos) << lookup.Reason;
    EXPECT_FALSE(ns::FindPrebuiltModule(prebuilt, host, "WaterPack", nullptr).Dll.empty());

    WriteFileAt(platformDir / dllName, nst::FakeModule(nst::MarkForAnotherEngine()));
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", &packages);
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("another engine version"), std::string::npos) << lookup.Reason;

    // A module from before the mark, or from a build that leaves it out.
    WriteFileAt(platformDir / dllName, "fake-dll-bytes");
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", &packages);
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("does not say for which engine version"), std::string::npos) << lookup.Reason;

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// Play mode waits on builds of modules that ship with the game (PlayModeEntryGate), not on a batch
// of editor-only modules; a shipped module whose build failed is named, with its first error line.
TEST(NativeScriptManager, PlayWaitsOnShippedModuleBuildsAndReadsTheirFailure)
{
    const std::filesystem::path root = std::filesystem::temp_directory_path() /
        ("ge_nsm_shipped_pending_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    // Each block gets its own bound, which only stops a build that never completes.
    constexpr auto kBuildDeadline = std::chrono::seconds(240);
    auto deadline = std::chrono::steady_clock::now() + kBuildDeadline;
    {
        ns::Testing::InFlightModuleBuild editorOnly(root / "editor" / "src", root / "editor" / "cache",
                                                    root / "editor" / "scratch", "Probe.Editor",
                                                    ns::Testing::ModuleKind::EditorOnly, nullptr);
        EXPECT_FALSE(editorOnly.Manager().AreShippedModuleBuildsPending())
            << "an editor-only batch held play mode";
        editorOnly.TickUntilCompleted(deadline);
        ASSERT_EQ(editorOnly.Completions(), 1)
            << "the editor-only build did not complete in " << kBuildDeadline.count() << " s";
        EXPECT_TRUE(editorOnly.Manager().FailedShippedModules().empty());
    }
    deadline = std::chrono::steady_clock::now() + kBuildDeadline;
    {
        ns::Testing::InFlightModuleBuild shipped(root / "shipped" / "src", root / "shipped" / "cache",
                                                 root / "shipped" / "scratch", "Probe", ns::Testing::ModuleKind::Shipped,
                                                 nullptr);
        EXPECT_TRUE(shipped.Manager().AreShippedModuleBuildsPending());
        shipped.TickUntilCompleted(deadline);
        ASSERT_EQ(shipped.Completions(), 1)
            << "the shipped build did not complete in " << kBuildDeadline.count() << " s";
        EXPECT_FALSE(shipped.Manager().AreShippedModuleBuildsPending());
        EXPECT_EQ(shipped.Manager().FailedShippedModules(), std::vector<std::string>{"Probe"});
        EXPECT_FALSE(shipped.Manager().FirstBuildErrorLine("Probe").empty());
    }
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

#if GE_DEBUG_INSTRUMENTATION && !defined(NDEBUG)
// A build worker posts the completion task, so Debug refuses it frame memory inside a frame too.
// The child dies before it cleans up, so the directory name is fixed and the parent removes it.
TEST(NativeScriptManagerDeathTest, AMainThreadTaskCannotUseFrameMemory)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "ge_nsm_main_thread_task_frame_memory";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    EXPECT_DEATH(
        {
            ns::Testing::InFlightModuleBuild build(root / "src", root / "cache", root / "scratch", "Probe",
                                                   ns::Testing::ModuleKind::Shipped,
                                                   [] { GameEngine::Memory::FrameMemory::Allocate(16); });
            GameEngine::Memory::Testing::SimulatedFrame frame;
            build.TickUntilCompleted(std::chrono::steady_clock::now() + std::chrono::seconds(240));
            EXPECT_EQ(build.Completions(), 1) << "the build did not complete before the deadline";
        },
        "frame memory is only for the frame thread and the forks it joins");
    std::filesystem::remove_all(root, ec);
}
#endif

// Play mode loads the project module and the runtime package modules, never an editor-only
// package module. A pass with all three kinds stale builds the first two as one batch and holds
// the editor-only module for a second: the play gate waits for the first batch alone (counting only
// its modules), while the module-pending signal and the first package pass wait for both.
TEST(NativeScriptManager, EditorOnlyModulesBuildAfterTheModulesPlayModeLoads)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("ge_nsm_build_priority_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "scratch");
    std::ofstream(root / "scratch" / "not-a-directory") << "blocks every generated project directory";

    // Each build fails fast at project generation: its project directory sits under a file.
    auto makeConfig = [&root](const std::string& name) {
        fs::create_directories(root / name / "src");
        std::ofstream(root / name / "src" / (name + ".cpp")) << "int GeBuildPriorityProbe() { return 1; }\n";
        ns::NativeBuildConfig config;
        config.SourceDir = root / name / "src";
        config.ProjectDir = root / "scratch" / "not-a-directory" / name;
        config.BuildDir = root / name / "cache" / "build";
        config.ActiveDir = root / name / "cache" / "active";
        config.ModuleName = name;
        return config;
    };
    ns::NativeBuildConfig runtimePackage = makeConfig("RuntimePackage");
    ns::NativeBuildConfig editorPackage = makeConfig("ToolsPackage.Editor");
    editorPackage.EditorImportLib = root / "EditorSDK.lib"; // absent file: only the kind matters
    ns::NativeBuildConfig project = makeConfig("UserScripts");

    const nst::FakeToolchainSearch search;
    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<std::string> completedModules;
    manager.SetBuildCompletedCallback([&completedModules](const ns::NativeBuildResult& result) {
        EXPECT_FALSE(result.Success());
        completedModules.push_back(result.ModuleId);
    });
    manager.SetPackageModuleConfigs({runtimePackage, editorPackage});
    manager.SetBuildConfig(project);
    manager.RequestRebuild();
    manager.Tick(); // dispatches the first batch

    EXPECT_TRUE(manager.AreShippedModuleBuildsPending());
    // Stops a build that never completes; a miss fails on its own, not as a wrong order.
    constexpr auto kFailFastBuildsDeadline = std::chrono::seconds(60);
    const auto deadline = std::chrono::steady_clock::now() + kFailFastBuildsDeadline;
    while (completedModules.size() < 2 && std::chrono::steady_clock::now() < deadline)
    {
        manager.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_GE(completedModules.size(), 2u) << "the first batch did not complete in " << kFailFastBuildsDeadline.count()
                                           << " s: " << completedModules.size() << " of 2 modules completed";
    // The first batch is the two modules play mode loads, applied in load order (packages first).
    ASSERT_EQ(completedModules.size(), 2u) << "the editor-only module was built in the same batch";
    EXPECT_EQ(completedModules, (std::vector<std::string>{"RuntimePackage", "UserScripts"}));
    EXPECT_EQ(manager.FailedShippedModules(), (std::vector<std::string>{"RuntimePackage", "UserScripts"}));
    EXPECT_FALSE(manager.AreShippedModuleBuildsPending()) << "play waited for an editor-only module";
    EXPECT_TRUE(manager.AreModulesPending()) << "the editor-only module was dropped";
    EXPECT_FALSE(manager.InitialPackageModulePassComplete());

    while (completedModules.size() < 3 && std::chrono::steady_clock::now() < deadline)
    {
        manager.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_GE(completedModules.size(), 3u) << "the editor-only batch did not complete in " << kFailFastBuildsDeadline.count()
                                           << " s: " << completedModules.size() << " of 3 modules completed";
    EXPECT_EQ(completedModules, (std::vector<std::string>{"RuntimePackage", "UserScripts", "ToolsPackage.Editor"}));
    EXPECT_FALSE(manager.AreModulesPending());
    EXPECT_TRUE(manager.InitialPackageModulePassComplete());

    manager.Shutdown();
    std::error_code ec;
    fs::remove_all(root, ec);
}

// A rebuild requested while the modules play mode loads are building (a source edit) goes ahead of
// the held editor-only batch: otherwise the play gate, which counts the request, would wait out
// every editor-only compile.
TEST(NativeScriptManager, ARebuildRequestedDuringTheFirstBatchGoesAheadOfEditorOnlyModules)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
        ("ge_nsm_rebuild_priority_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "scratch");
    std::ofstream(root / "scratch" / "not-a-directory") << "blocks every generated project directory";

    // Each build fails fast at project generation, so the shipped modules stay stale and rebuild.
    auto makeConfig = [&root](const std::string& name) {
        fs::create_directories(root / name / "src");
        std::ofstream(root / name / "src" / (name + ".cpp")) << "int GeRebuildPriorityProbe() { return 1; }\n";
        ns::NativeBuildConfig config;
        config.SourceDir = root / name / "src";
        config.ProjectDir = root / "scratch" / "not-a-directory" / name;
        config.BuildDir = root / name / "cache" / "build";
        config.ActiveDir = root / name / "cache" / "active";
        config.ModuleName = name;
        return config;
    };
    ns::NativeBuildConfig editorPackage = makeConfig("ToolsPackage.Editor");
    editorPackage.EditorImportLib = root / "EditorSDK.lib"; // absent file: only the kind matters

    const nst::FakeToolchainSearch search;
    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    int completions = 0;
    manager.SetBuildCompletedCallback([&completions](const ns::NativeBuildResult&) { ++completions; });
    manager.SetPackageModuleConfigs({makeConfig("RuntimePackage"), editorPackage});
    manager.SetBuildConfig(makeConfig("UserScripts"));
    manager.RequestRebuild();
    manager.Tick();           // dispatches the first batch: UserScripts and RuntimePackage
    manager.RequestRebuild(); // a source edit while it builds

    // Completion counts as each batch is applied: 2 (first batch), then the rebuilt pair (4), and
    // only then the editor-only module (5). A 3 means the editor-only module went first.
    std::vector<int> appliedCounts;
    // Stops a build that never completes; a miss fails on its own, not as a wrong order.
    constexpr auto kFailFastBuildsDeadline = std::chrono::seconds(60);
    const auto deadline = std::chrono::steady_clock::now() + kFailFastBuildsDeadline;
    while (completions < 5 && std::chrono::steady_clock::now() < deadline)
    {
        const int before = completions;
        manager.Tick();
        if (completions != before)
            appliedCounts.push_back(completions);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_GE(completions, 5) << "the builds did not complete in " << kFailFastBuildsDeadline.count() << " s: " << completions
                              << " of 5 completions applied";
    EXPECT_EQ(appliedCounts, (std::vector<int>{2, 4, 5})) << "the editor-only module built before the rebuild";

    manager.Shutdown();
    std::error_code ec;
    fs::remove_all(root, ec);
}

namespace
{
// A dependency on the module `config` through its Include folder, as package 'sim-core' gives it.
ns::NativeModuleDependency FakeDependencyOn(const ns::NativeBuildConfig& config)
{
    return ns::NativeModuleDependency{config.ModuleName, "sim-core", config.SourceDir, config.PackageRootDir,
                                      {config.SourceDir / "Include"}};
}

} // namespace

// A Ninja build of a native module goes on past a unit that fails, so its output holds every failing unit.
TEST(NativeScriptManager, ANinjaScriptBuildGoesOnPastAFailedUnit)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_keep_going"));
    ns::NativeBuildConfig config;
    config.SourceDir = scratch.Path() / "Assets";
    config.BuildDir = scratch.Path() / "build";
    config.ActiveDir = scratch.Path() / "active";
    config.CMakeExe = "cmake";
    config.NinjaExe = scratch.Path() / "ninja";
    std::error_code ec;
    fs::create_directories(config.ActiveDir, ec);
    std::vector<std::string> configureArguments;
    std::vector<std::string> buildArguments;
    ns::CMakeInvoker::SetProcessRunnerForTests(
        [&configureArguments, &buildArguments](const GameEngine::ProcessLaunch& launch, std::string&) {
            if (ArgumentAfter(launch.Arguments, "--build").empty())
            {
                configureArguments = launch.Arguments;
                return 0;
            }
            buildArguments = launch.Arguments;
            return 1;
        });
    std::string output;
    std::string error;
    const fs::path copy = ns::CMakeInvoker::ConfigureAndBuild(config, /*forceConfigure=*/true, output, error);
    ns::CMakeInvoker::SetProcessRunnerForTests({});

    EXPECT_TRUE(copy.empty());
    EXPECT_EQ(ArgumentAfter(configureArguments, "-G"), "Ninja") << "the configure does not ask for the Ninja generator";
    ASSERT_FALSE(buildArguments.empty()) << "no build ran: " << error;
    const std::vector<std::string> keepGoing{"--", "-k", "0"};
    EXPECT_TRUE(buildArguments.size() >= keepGoing.size() &&
                std::equal(keepGoing.begin(), keepGoing.end(), buildArguments.end() - keepGoing.size()))
        << "the build stops at its first failed unit";
}

// The tests in this block start a stand-in cmake that is a POSIX shell script. The double-quote folder cannot
// exist on Windows, and the stand-in of the stderr-order test must write to stderr between two stdout lines.
#if !defined(_WIN32)
namespace
{
// The arguments that the stand-in cmake recorded, one list for each start, in start order.
std::vector<std::vector<std::string>> ReadStandInStarts(const fs::path& record)
{
    std::vector<std::vector<std::string>> starts;
    std::string text;
    if (!GameEngine::ReadFileTextShared(record, text))
        return starts;
    // Each line ends with a line feed, so the field after the last one is empty and not a line.
    std::string_view lines = text;
    if (lines.ends_with('\n'))
        lines.remove_suffix(1);
    for (const std::string_view line : GameEngine::Split(lines, '\n'))
    {
        if (line == "---")
            starts.emplace_back();
        else if (!starts.empty())
            starts.back().emplace_back(line);
    }
    return starts;
}

// Writes a stand-in cmake at `path` that runs `body` as a POSIX shell script.
void WriteStandInCMake(const fs::path& path, const char* body)
{
    WriteFileInTree(path, body);
    fs::permissions(path, fs::perms::owner_all, fs::perm_options::add);
}

// A configure and a build of a project in the folder `folderName`, with a stand-in cmake that records its
// arguments: the folder reaches cmake as written, and no part of its name runs as a command.
void ExpectCMakeGetsTheProjectFolderAsWritten(const std::string& folderName)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_cmake_argv"));
    const fs::path mark = scratch.Path() / "mark";
    const fs::path record = scratch.Path() / "args.txt";
    GameEngine::Testing::ScopedEnvVar markVariable("GE_NATIVE_MARK", GameEngine::PathToUtf8(mark));
    GameEngine::Testing::ScopedEnvVar recordVariable("GE_NATIVE_ARGS", GameEngine::PathToUtf8(record));
    const fs::path standIn = scratch.Path() / "fake-cmake";
    WriteStandInCMake(standIn, "#!/bin/sh\n"
                               "printf '%s\\n' '---' >> \"$GE_NATIVE_ARGS\"\n"
                               "for a in \"$@\"; do printf '%s\\n' \"$a\"; done >> \"$GE_NATIVE_ARGS\"\n"
                               "printf 'lock=%s\\n' \"$GE_NATIVE_BUILD_LOCK\" >> \"$GE_NATIVE_ARGS\"\n"
                               "exit 0\n");

    const fs::path project = scratch.Path() / folderName;
    ns::NativeBuildConfig config;
    config.SourceDir = project / "Assets";
    config.ProjectDir = project;
    config.BuildDir = project / ".Cache" / "build";
    config.ActiveDir = project / ".Cache" / "active";
    config.CMakeExe = standIn;
    std::string output;
    std::string error;
    ns::CMakeInvoker::ConfigureAndBuild(config, /*forceConfigure=*/true, output, error);

    EXPECT_FALSE(fs::exists(mark)) << "a shell ran a part of the project folder's name";
    const std::vector<std::vector<std::string>> starts = ReadStandInStarts(record);
    ASSERT_EQ(starts.size(), 2u) << "the stand-in did not record a configure and a build: " << output << error;
    EXPECT_EQ(ArgumentAfter(starts[0], "-S"), GameEngine::PathToUtf8(project));
    EXPECT_NE(std::find(starts[0].begin(), starts[0].end(), "-DCMAKE_BUILD_TYPE=" + config.Config), starts[0].end())
        << "the configure does not set the build type";
    EXPECT_EQ(starts[0].back(), "lock=" + GameEngine::PathToUtf8(config.ActiveDir / ns::kNativeBuildLockFileName))
        << "the configure does not get the build lock's path as written";
    EXPECT_EQ(ArgumentAfter(starts[1], "--build"), GameEngine::PathToUtf8(config.BuildDir));
    EXPECT_EQ(ArgumentAfter(starts[1], "--config"), config.Config) << "the build of a multi-config tree names no config";
}
} // namespace

TEST(CMakeInvoker, StartsCMakeWithTheProjectFolderAsWritten)
{
    ExpectCMakeGetsTheProjectFolderAsWritten("Tower $5 'a' $(touch ${GE_NATIVE_MARK}) `touch ${GE_NATIVE_MARK}` x");
}

TEST(CMakeInvoker, StartsCMakeWithAProjectFolderThatHoldsDoubleQuotesAsWritten)
{
    ExpectCMakeGetsTheProjectFolderAsWritten("Tower \"a\" $(touch ${GE_NATIVE_MARK}) x");
}

// A line that a failed cmake writes to stderr reaches the build's output, in the order cmake wrote it.
TEST(CMakeInvoker, AFailedConfiguresErrorLineReachesTheOutputInOrder)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_cmake_stderr"));
    const fs::path standIn = scratch.Path() / "fake-cmake";
    WriteStandInCMake(standIn, "#!/bin/sh\n"
                               "echo 'configure starts'\n"
                               "echo 'CMake Error: the stand-in cannot configure' >&2\n"
                               "echo 'configure ends'\n"
                               "exit 1\n");
    ns::NativeBuildConfig config;
    config.SourceDir = scratch.Path() / "Assets";
    config.BuildDir = scratch.Path() / "build";
    config.ActiveDir = scratch.Path() / "active";
    config.CMakeExe = standIn;
    std::string output;
    std::string error;
    ns::CMakeInvoker::ConfigureAndBuild(config, /*forceConfigure=*/true, output, error);

    EXPECT_EQ(error, "cmake configure failed (exit 1)");
    EXPECT_EQ(output, "configure starts\nCMake Error: the stand-in cannot configure\nconfigure ends\n");
}

#endif

namespace
{
#if defined(_WIN32)
// The `set` of cmd.exe prints PATH as "Path".
constexpr const char* kPathVariable = "Path";
constexpr char kPathListSeparator = ';';
#else
constexpr const char* kPathVariable = "PATH";
constexpr char kPathListSeparator = ':';
#endif

// A build config of a project in `folder` whose cmake is `cmake`.
ns::NativeBuildConfig ProjectBuildConfig(const fs::path& folder, const fs::path& cmake)
{
    ns::NativeBuildConfig config;
    config.SourceDir = folder / "Assets";
    config.ProjectDir = folder;
    config.BuildDir = folder / "build";
    config.ActiveDir = folder / "active";
    config.CMakeExe = cmake;
    return config;
}

// The launches of a configure and a build with `config`. The test runner takes them, so no process starts.
std::vector<GameEngine::ProcessLaunch> LaunchesOfConfigureAndBuild(const ns::NativeBuildConfig& config,
                                                                   std::string& error, bool forceConfigure = true)
{
    std::vector<GameEngine::ProcessLaunch> launches;
    ns::CMakeInvoker::SetProcessRunnerForTests([&launches](const GameEngine::ProcessLaunch& launch, std::string&) {
        launches.push_back(launch);
        return 0;
    });
    std::string output;
    ns::CMakeInvoker::ConfigureAndBuild(config, forceConfigure, output, error);
    ns::CMakeInvoker::SetProcessRunnerForTests({});
    return launches;
}

// The value of the edit named `name` in `environment`; no value when no edit has that name.
std::optional<std::string> EditValue(const std::vector<GameEngine::Platform::EnvironmentEdit>& environment,
                                     std::string_view name)
{
    const auto edit = std::find_if(environment.begin(), environment.end(),
                                   [name](const GameEngine::Platform::EnvironmentEdit& each) { return each.Name == name; });
    return edit == environment.end() ? std::nullopt : edit->Value;
}
} // namespace

// A first configure that finds no compiler, or that a quit ends, can leave a cache with the active folder and no
// build.ninja. The next pass configures again, because Ninja cannot build such a tree.
TEST(CMakeInvoker, ATreeWithoutItsNinjaFileIsConfiguredAgain)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_cmake_unfinished"));
    ns::NativeBuildConfig config = ProjectBuildConfig(scratch.Path(), "cmake");
    config.NinjaExe = scratch.Path() / "ninja";
    const fs::path tree = ns::CMakeInvoker::BuildTreeDir(config);
    const std::string cache =
        std::string(ns::kActiveDirCacheVariable) + ":PATH=" + GameEngine::PathToUtf8(config.ActiveDir) + "\n";
    WriteFileInTree(tree / "CMakeCache.txt", cache.c_str());
    std::string error;

    const std::vector<GameEngine::ProcessLaunch> unfinished = LaunchesOfConfigureAndBuild(config, error, false);
    WriteFileInTree(tree / "build.ninja", "");
    const std::vector<GameEngine::ProcessLaunch> finished = LaunchesOfConfigureAndBuild(config, error, false);

    ASSERT_EQ(unfinished.size(), 2u) << "no configure before the build: " << error;
    EXPECT_EQ(unfinished[0].Arguments.at(0), "-S");
    ASSERT_EQ(finished.size(), 1u) << "a configured tree is configured again: " << error;
    EXPECT_EQ(finished[0].Arguments.at(0), "--build");
}

// A bare cmake stays bare, and both launches carry the PATH that the MSVC environment sets: the process start
// searches that PATH, so Visual Studio's own CMake starts.
TEST(CMakeInvoker, ABareCMakeStartsWithTheCompilerEnvironmentsPath)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_cmake_bare"));
    const std::string toolFolder = GameEngine::PathToUtf8(scratch.Path() / "Visual Studio" / "CMake" / "bin");
    const fs::path envBatch = scratch.Path() / "msvc-env.bat";
    WriteFileInTree(envBatch, (std::string("set \"") + kPathVariable + "=" + toolFolder + "\"\n").c_str());
    ns::NativeBuildConfig config = ProjectBuildConfig(scratch.Path(), "cmake");
    config.MsvcEnvBatch = envBatch;
    std::string error;
    const std::vector<GameEngine::ProcessLaunch> launches = LaunchesOfConfigureAndBuild(config, error);

    ASSERT_EQ(launches.size(), 2u) << error;
    for (const GameEngine::ProcessLaunch& launch : launches)
    {
        EXPECT_EQ(launch.Executable, "cmake");
        EXPECT_EQ(EditValue(launch.Environment, kPathVariable), std::optional<std::string>(toolFolder))
            << "the launch does not get the MSVC environment's PATH";
    }
}

// A batch with CRLF line ends: no value keeps the carriage return, the PATH with two folders included.
TEST(CMakeInvoker, ABatchWithCrlfLineEndsGivesValuesWithoutTheCarriageReturn)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_cmake_crlf"));
    const std::string path = GameEngine::PathToUtf8(scratch.Path() / "first") + kPathListSeparator +
                             GameEngine::PathToUtf8(scratch.Path() / "second");
    const fs::path envBatch = scratch.Path() / "msvc-env.bat";
    WriteFileInTree(envBatch, (std::string("set \"") + kPathVariable + "=" + path + "\"\r\nset \"GE_X=1\"\r\n").c_str());
    ns::NativeBuildConfig config = ProjectBuildConfig(scratch.Path(), "cmake");
    config.MsvcEnvBatch = envBatch;
    std::string error;
    const std::vector<GameEngine::ProcessLaunch> launches = LaunchesOfConfigureAndBuild(config, error);

    ASSERT_EQ(launches.size(), 2u) << error;
    EXPECT_EQ(EditValue(launches[0].Environment, kPathVariable), std::optional<std::string>(path));
    EXPECT_EQ(EditValue(launches[0].Environment, "GE_X"), std::optional<std::string>("1"));
}

// A cmake that cannot start gets one error that names it and says what to do.
TEST(CMakeInvoker, ACMakeThatCannotStartIsNamedInTheError)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_cmake_missing"));
    const fs::path missing = scratch.Path() / "missing-cmake";
    const ns::NativeBuildConfig config = ProjectBuildConfig(scratch.Path(), missing);
    std::string output;
    std::string error;
    ns::CMakeInvoker::ConfigureAndBuild(config, /*forceConfigure=*/true, output, error);

    EXPECT_EQ(error, "cmake configure: the editor cannot start " + GameEngine::PathToUtf8(missing) +
                         ". Install CMake, or add the folder that holds it to PATH.");
}

// A project folder whose name holds the variable and command signs of cmd.exe and of a POSIX shell reaches cmake
// as written. ArgvEcho stands in for cmake and prints each argument in brackets.
TEST(CMakeInvoker, StartsCMakeWithAProjectFolderOfShellSignsAsWritten)
{
#if !defined(GE_TEST_ARGV_ECHO)
    GTEST_SKIP() << "ArgvEcho, which stands in for cmake, is not a target of this configuration";
#else
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_cmake_signs"));
    const fs::path project = scratch.Path() / "Tower %OS% & $HOME x";
    const ns::NativeBuildConfig config = ProjectBuildConfig(project, GE_TEST_ARGV_ECHO);
    std::string output;
    std::string error;
    ns::CMakeInvoker::ConfigureAndBuild(config, /*forceConfigure=*/true, output, error);

    std::erase(output, '\r');
    EXPECT_NE(output.find("[-S]\n[" + GameEngine::PathToUtf8(project) + "]\n"), std::string::npos) << output << error;
#endif
}

namespace
{
// The summary of a failed build of the module "UserScripts" whose build prints `failure`.
std::string SummaryOfFailedBuild(const std::string& failure)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_build_break"));
    ns::NativeBuildConfig project = MakeFakeBuildModule(scratch.Path(), "UserScripts");
    project.PackageRootDir.clear();
    const nst::FakeToolchainSearch search;
    FakeCMakeBuilds cmake({project}, "UserScripts", failure);

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    EXPECT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetBuildConfig(project);
    RebuildUntilResults(manager, results, 1);
    manager.Shutdown();
    EXPECT_EQ(results.size(), 1u) << "the build did not complete";
    return results.empty() ? std::string{} : results[0].Error;
}
} // namespace

// A failed build's summary counts the failing units and the errors of the whole output, not only the
// lines the log shows. A unit that stopped at the compiler's error limit makes the count a floor.
TEST(NativeScriptManager, AFailedScriptBuildCountsItsFailingUnitsAndErrors)
{
    const std::string clang = SummaryOfFailedBuild("FAILED: CMakeFiles/UserScripts.dir/A.cpp.o\n"
                                                   "/p/A.cpp:3:5: error: unknown type name 'Foo'\n"
                                                   "/p/A.cpp:4:5: error: use of undeclared identifier 'x'\n"
                                                   "2 errors generated.\n"
                                                   "FAILED: CMakeFiles/UserScripts.dir/B.cpp.o\n"
                                                   "/p/B.cpp:7:1: error: expected ';' after class\n"
                                                   "fatal error: too many errors emitted, stopping now [-ferror-limit=]\n"
                                                   "ninja: build stopped: subcommand failed.\n");
    EXPECT_NE(clang.find("2 units failed, with at least 3 errors (a unit stopped at the compiler's error limit)"),
              std::string::npos)
        << clang;

    // The text of MSVC's limit line (C1003) is from the compiler's documentation.
    const std::string msvc = SummaryOfFailedBuild("FAILED: CMakeFiles/UserScripts.dir/A.cpp.obj\n"
                                                  "C:\\p\\A.cpp(3): error C2065: 'Foo': undeclared identifier\n"
                                                  "C:\\p\\A.cpp(4): error C2065: 'x': undeclared identifier\n"
                                                  "FAILED: CMakeFiles/UserScripts.dir/B.cpp.obj\n"
                                                  "C:\\p\\B.cpp(7): error C2143: syntax error: missing ';' before '}'\n"
                                                  "C:\\p\\B.cpp(9): fatal error C1003: error count exceeds 100; "
                                                  "stopping compilation\n"
                                                  "ninja: build stopped: subcommand failed.\n");
    EXPECT_NE(msvc.find("2 units failed, with at least 3 errors (a unit stopped at the compiler's error limit)"),
              std::string::npos)
        << msvc;
}

// A module built against new headers of a module it includes does not load while that module failed
// its build: the two would run with two layouts of the shared types. Its build record stays unwritten.
TEST(NativeScriptManager, AModuleDoesNotLoadWhileAModuleItIncludesFailsItsBuild)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_joint_load"));
    const ns::NativeBuildConfig simCore = MakeFakeBuildModule(scratch.Path(), "SimCore");
    ns::NativeBuildConfig project = MakeFakeBuildModule(scratch.Path(), "UserScripts");
    project.PackageRootDir.clear();
    project.Dependencies = {FakeDependencyOn(simCore)};
    const nst::FakeToolchainSearch search;
    FakeCMakeBuilds cmake({simCore, project}, "SimCore", "Queue.cpp(3): error C2065: 'Depth': undeclared identifier\n");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetPackageModuleConfigs({simCore});
    manager.SetBuildConfig(project);
    RebuildUntilResults(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the batch did not complete";

    EXPECT_EQ(results[0].ModuleId, "SimCore");
    EXPECT_FALSE(results[0].Success());
    EXPECT_EQ(results[1].ModuleId, "UserScripts");
    EXPECT_EQ(results[1].Error, "Native module 'UserScripts' did not load its new build: module 'SimCore' of package "
                                "'sim-core', which it includes, failed to build. Fix the errors of 'SimCore' in the "
                                "Log; both modules load together.");
    EXPECT_EQ(manager.ModuleLoadGeneration("UserScripts"), 0u) << "the new image of the project module was mapped";
    EXPECT_FALSE(ns::ReadBuildCacheRecord(project.BuildDir).has_value());
    EXPECT_EQ(manager.FailedShippedModules(), (std::vector<std::string>{"SimCore", "UserScripts"}));
    manager.Shutdown();
}

// A module that builds but whose load is refused holds back a module that includes it in the same
// batch, and the message says that it did not load, not that it failed to build. The fake build
// writes an image that the loader refuses.
TEST(NativeScriptManager, AModuleDoesNotLoadWhileTheLoadOfAModuleItIncludesIsRefused)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_refused_load"));
    const ns::NativeBuildConfig simCore = MakeFakeBuildModule(scratch.Path(), "SimCore");
    ns::NativeBuildConfig project = MakeFakeBuildModule(scratch.Path(), "UserScripts");
    project.PackageRootDir.clear();
    project.Dependencies = {FakeDependencyOn(simCore)};
    const nst::FakeToolchainSearch search;
    FakeCMakeBuilds cmake({simCore, project}, "NoModuleFails", "");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetPackageModuleConfigs({simCore});
    manager.SetBuildConfig(project);
    RebuildUntilResults(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the batch did not complete";

    EXPECT_EQ(results[0].ModuleId, "SimCore");
    EXPECT_FALSE(results[0].Registered) << "the loader took an image that is no module";
    EXPECT_EQ(results[1].Error, "Native module 'UserScripts' did not load its new build: module 'SimCore' of package "
                                "'sim-core', which it includes, did not load its new build. Fix the errors of "
                                "'SimCore' in the Log; both modules load together.");
    EXPECT_EQ(manager.ModuleLoadGeneration("UserScripts"), 0u) << "the load of the project module was tried";
    EXPECT_FALSE(ns::ReadBuildCacheRecord(project.BuildDir).has_value());
    manager.Shutdown();
}

namespace
{
struct SdkDuringABuild
{
    const char* Name;
    std::string Before; // the text of the SDK's EngineInterface.h; empty: the SDK has none
    std::string After;
    bool IsInstalled;
    bool Compiles;     // the module compiles when its build starts
    int Builds;
    const char* Error; // a part of the error; null: the module fits, and its load is tried
};

// Builds a module of an editor that opened its project with an SDK of this engine, while the SDK changes as `sdk` says.
void BuildAModuleWhile(const SdkDuringABuild& sdk)
{
    const GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_sdk"));
    ns::NativeBuildConfig config = MakeFakeBuildModule(scratch.Path(), "SimCore");
    config.InstalledSdk = sdk.IsInstalled;
    config.EngineInterfaceHeader = scratch.Path() / "EngineInterface.h";
    const auto writeSdk = [&config](const std::string& text) {
        std::error_code ec;
        if (text.empty())
            fs::remove(config.EngineInterfaceHeader, ec);
        else
            WriteFileInTree(config.EngineInterfaceHeader, text);
    };
    writeSdk(nst::EngineInterfaceText());
    config.Interface = ns::ReadSdkInterface(config.EngineInterfaceHeader).value();
    writeSdk(sdk.Before);
    const nst::FakeToolchainSearch search;
    FakeCMakeBuilds cmake({config}, sdk.Compiles ? "NoModuleFails" : "SimCore", "fatal error: no EngineInterface.h\n");
    fs::path object; // in the build tree, as the objects of a compiler
    cmake.DuringBuild = [&] {
        object = GameEngine::PathFromUtf8(cmake.BuildTrees().back()) / "SimCore.o";
        WriteFileInTree(object, "compiled with the header of that time");
        writeSdk(sdk.After);
    };

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    int loads = 0;
    ns::NativeScriptManager::ModuleImageObserver observer;
    observer.ImageMapBegin = [&loads] { ++loads; };
    observer.ImageMapEnd = [](std::uint64_t, std::uint64_t) {};
    manager.SetModuleImageObserver(std::move(observer));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetPackageModuleConfigs({config});
    RebuildUntilResults(manager, results, 1);
    manager.Shutdown();
    ASSERT_EQ(results.size(), 1u) << "the build did not complete";
    EXPECT_EQ(cmake.BuildCalls(), sdk.Builds);
    EXPECT_EQ(loads, sdk.Error ? 0 : 1);
    std::error_code ec;
    EXPECT_EQ(!object.empty() && fs::exists(object, ec), sdk.Error == nullptr)
        << "an object with an old header stays for the next build";
    if (sdk.Error)
        EXPECT_NE(results[0].Error.find(sdk.Error), std::string::npos) << results[0].Error;
}
} // namespace

// An engine build that runs while a module compiles changes headers under the compiler. The module then has two layouts
// of one class behind the number that it read, so it does not load, and a compile error in it says nothing. An SDK of
// another version than the running engine builds no module.
TEST(NativeScriptManager, AModuleBuildsOnlyWithTheHeadersOfTheRunningEngine)
{
    const std::string ofThis = nst::EngineInterfaceText();
    const std::string ofAnother = std::string(ofThis).replace(ofThis.find("0x"), 18, "0x2");
    const std::string ofAnotherEditor = std::string(ofThis).replace(ofThis.find("0x1ull"), 6, "0x2ull");
    constexpr const char* kBuiltAgain = "The engine was built again. Build the Editor to its end, and start it again.";
    constexpr const char* kUpdated = "The engine was updated while the editor runs. Start the editor again.";
    constexpr const char* kIncomplete = "are not complete";
    const SdkDuringABuild cases[] = {
        {"no engine build", ofThis, ofThis, false, true, 1, nullptr},
        {"it wrote another version", ofThis, ofAnother, false, true, 1, kBuiltAgain},
        {"it wrote another editor version", ofThis, ofAnotherEditor, false, true, 1, kBuiltAgain},
        {"it runs still", ofThis, "", false, true, 1, kIncomplete},
        {"it runs still and the compile failed", ofThis, "", false, false, 1, kIncomplete},
        {"it ran before the module build", ofAnother, ofAnother, false, true, 0, kBuiltAgain},
        {"it stopped before its end", "", "", false, true, 0, "Build the Editor to its end, and start it again."},
        {"an installed engine was updated", ofAnother, ofAnother, true, true, 0, kUpdated},
        {"an installed engine is not whole", "", "", true, true, 0, "Install the engine again."},
    };
    for (const SdkDuringABuild& sdk : cases)
    {
        SCOPED_TRACE(sdk.Name);
        BuildAModuleWhile(sdk);
    }
}

// The build of a module whose mark does not fit although its SDK does: somebody put another file in its place.
TEST(NativeScriptManager, TheRefusalOfAModuleOfAnotherEngineSaysWhatToDo)
{
    const GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_repair"));
    const fs::path image = scratch.Path() / "probe.bin";
    WriteFileInTree(image, nst::FakeModule(nst::MarkForAnotherEngine()));
    const ns::NativeBuildConfig config = MakeFakeBuildModule(scratch.Path(), "SimCore");
    const nst::FakeToolchainSearch search;
    FakeCMakeBuilds cmake({config}, "NoModuleFails", "", image);
    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetPackageModuleConfigs({config});
    RebuildUntilResults(manager, results, 1);
    manager.Shutdown();
    ASSERT_EQ(results.size(), 1u) << "the build did not complete";
    EXPECT_NE(results[0].Error.find("it was built for another engine version"), std::string::npos) << results[0].Error;
    EXPECT_NE(results[0].Error.find("Save a source of the module"), std::string::npos) << results[0].Error;
}

// A package can ship a finished module without its sources. When that one does not fit, nothing can build it, and the
// text names the package and says so. With sources, the module builds from them.
TEST(NativeScriptManager, AFinishedModuleOfAnotherEngineBuildsFromItsSourcesOrSaysWhatToDo)
{
    for (const bool hasSources : {false, true})
    {
        SCOPED_TRACE(hasSources ? "with sources" : "without sources");
        const GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_closed"));
        ns::NativeBuildConfig config = MakeFakeBuildModule(scratch.Path(), "ClosedPack");
        config.PackageName = "closed-pack";
        config.PrebuiltDir = scratch.Path() / "Binaries";
        if (!hasSources)
            config.SourceDir.clear();
        WriteFileInTree(config.PrebuiltDir / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint()) /
                            ns::PrebuiltModuleFileName("ClosedPack"),
                        nst::FakeModule(nst::MarkForAnotherEngine()));
        const nst::FakeToolchainSearch search;
        FakeCMakeBuilds cmake({config}, "NoModuleFails", "");
        JobSystem::WorkStealingThreadPool pool(2);
        ns::NativeScriptManager manager;
        ASSERT_TRUE(manager.Initialize(&pool));
        std::vector<ns::NativeBuildResult> results;
        manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
        manager.SetPackageModuleConfigs({config});
        RebuildUntilResults(manager, results, 1);
        ASSERT_EQ(results.size(), 1u) << "the module has no result";
        EXPECT_EQ(cmake.BuildCalls(), hasSources ? 1 : 0);
        EXPECT_FALSE(manager.AreShippedModuleBuildsPending());
        if (!hasSources)
        {
            const std::string& error = results[0].Error;
            EXPECT_EQ(results[0].ModuleId, "ClosedPack");
            EXPECT_TRUE(error.starts_with("package 'closed-pack': its finished module 'ClosedPack' does not load: it was "
                                          "built for another engine version"))
                << error;
            EXPECT_TRUE(error.ends_with("The package has no sources. Get a new version of it, or ask its author to build "
                                        "it again with this engine."))
                << error;
            EXPECT_EQ(manager.FailedShippedModules(), std::vector<std::string>{"ClosedPack"});
            EXPECT_EQ(manager.FirstBuildErrorLine("ClosedPack"), error);
        }
        manager.Shutdown();
    }
}

// A held module holds back a module that includes it, also when that module does not list the module
// whose build failed: C fails, B (which lists C) is held, and A (which lists B only) is held too.
TEST(NativeScriptManager, AModuleDoesNotLoadWhileAModuleItIncludesIsHeld)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_held_chain"));
    const ns::NativeBuildConfig core = MakeFakeBuildModule(scratch.Path(), "SimCore");
    ns::NativeBuildConfig middle = MakeFakeBuildModule(scratch.Path(), "SimMiddle");
    middle.Dependencies = {FakeDependencyOn(core)};
    ns::NativeBuildConfig project = MakeFakeBuildModule(scratch.Path(), "UserScripts");
    project.PackageRootDir.clear();
    project.Dependencies = {FakeDependencyOn(middle)};
    const nst::FakeToolchainSearch search;
    FakeCMakeBuilds cmake({core, middle, project}, "SimCore", "Queue.cpp(3): error C2065: 'Depth': undeclared identifier\n");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetPackageModuleConfigs({core, middle});
    manager.SetBuildConfig(project);
    RebuildUntilResults(manager, results, 3);
    ASSERT_EQ(results.size(), 3u) << "the batch did not complete";

    EXPECT_EQ(results[1].ModuleId, "SimMiddle");
    EXPECT_NE(results[1].Error.find("module 'SimCore' of package 'sim-core', which it includes, failed to build"),
              std::string::npos)
        << results[1].Error;
    EXPECT_EQ(results[2].ModuleId, "UserScripts");
    EXPECT_EQ(results[2].Error, "Native module 'UserScripts' did not load its new build: module 'SimMiddle' of package "
                                "'sim-core', which it includes, did not load its new build. Fix the errors of "
                                "'SimMiddle' in the Log; both modules load together.");
    EXPECT_EQ(manager.ModuleLoadGeneration("UserScripts"), 0u) << "the load of the project module was tried";
    manager.Shutdown();
}

// Builds that complete during Play mode load at its exit, in load order. A module whose stashed build
// the flush loads holds back a module that includes it when that load is refused, as a batch does.
TEST(NativeScriptManager, ThePlayExitFlushHoldsAModuleWhileTheLoadOfAModuleItIncludesIsRefused)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_flush_hold"));
    const ns::NativeBuildConfig simCore = MakeFakeBuildModule(scratch.Path(), "SimCore");
    ns::NativeBuildConfig project = MakeFakeBuildModule(scratch.Path(), "UserScripts");
    project.PackageRootDir.clear();
    project.Dependencies = {FakeDependencyOn(simCore)};
    const nst::FakeToolchainSearch search;
    FakeCMakeBuilds cmake({simCore, project}, "NoModuleFails", "");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetPackageModuleConfigs({simCore});
    manager.SetBuildConfig(project);
    manager.SetHotReloadDeferred(true);
    manager.RequestRebuild();
    // Stops a batch that never completes.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (manager.AreShippedModuleBuildsPending() && std::chrono::steady_clock::now() < deadline)
    {
        manager.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_FALSE(manager.AreShippedModuleBuildsPending()) << "the batch did not complete";
    ASSERT_TRUE(results.empty()) << "a build that completed during Play mode was applied";

    manager.SetHotReloadDeferred(false);
    ASSERT_TRUE(manager.TriggerDeferredHotReloadIfPending());
    ASSERT_EQ(results.size(), 2u);
    EXPECT_EQ(results[0].ModuleId, "SimCore");
    EXPECT_FALSE(results[0].Registered) << "the loader took an image that is no module";
    EXPECT_EQ(results[1].Error, "Native module 'UserScripts' did not load its new build: module 'SimCore' of package "
                                "'sim-core', which it includes, did not load its new build. Fix the errors of "
                                "'SimCore' in the Log; both modules load together.");
    EXPECT_EQ(manager.ModuleLoadGeneration("UserScripts"), 0u) << "the load of the project module was tried";
    // The play gate names a failed module by this line, as after a batch.
    EXPECT_EQ(manager.FirstBuildErrorLine("UserScripts"), results[1].Error);
    EXPECT_FALSE(manager.FirstBuildErrorLine("SimCore").empty()) << "the refused load left no first error line";
    manager.Shutdown();
}

// A runtime half that fails its build in the batch of the modules that play mode loads holds back
// its editor half, which builds in the next batch: the editor half does not load and keeps no record.
TEST(NativeScriptManager, AnEditorHalfDoesNotLoadWhileItsRuntimeHalfFailedTheEarlierBatch)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_editor_half"));
    const ns::NativeBuildConfig simCore = MakeFakeBuildModule(scratch.Path(), "SimCore");
    ns::NativeBuildConfig editorHalf = MakeFakeBuildModule(scratch.Path(), "SimCore.Editor");
    editorHalf.EditorImportLib = scratch.Path() / "EditorSDK.lib"; // absent file: only the kind matters
    editorHalf.Dependencies = {FakeDependencyOn(simCore)};
    const nst::FakeToolchainSearch search;
    FakeCMakeBuilds cmake({simCore, editorHalf}, "SimCore", "Queue.cpp(3): error C2065: 'Depth': undeclared identifier\n");

    JobSystem::WorkStealingThreadPool pool(2);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(&pool));
    std::vector<ns::NativeBuildResult> results;
    manager.SetBuildCompletedCallback([&results](const ns::NativeBuildResult& result) { results.push_back(result); });
    manager.SetPackageModuleConfigs({simCore, editorHalf});
    RebuildUntilResults(manager, results, 2);
    ASSERT_EQ(results.size(), 2u) << "the two batches did not complete";

    EXPECT_EQ(results[0].ModuleId, "SimCore");
    EXPECT_FALSE(results[0].Success());
    EXPECT_EQ(results[1].ModuleId, "SimCore.Editor");
    EXPECT_EQ(results[1].Error, "Native module 'SimCore.Editor' did not load its new build: module 'SimCore' of "
                                "package 'sim-core', which it includes, did not load its last build. Fix the errors "
                                "of 'SimCore' in the Log; both modules load together.");
    EXPECT_EQ(manager.ModuleLoadGeneration("SimCore.Editor"), 0u) << "the load of the editor half was tried";
    EXPECT_FALSE(ns::ReadBuildCacheRecord(editorHalf.BuildDir).has_value());
    manager.Shutdown();
}

// An include that the build cannot open, of a header that a module it includes holds outside its
// public folders, adds one line that names the package, its public folders and the fix.
TEST(NativeScriptManager, AnIncludeOfAHeaderThatIsNotPublicNamesThePackageAndTheFix)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_not_public"));
    const ns::NativeBuildConfig simCore = MakeFakeBuildModule(scratch.Path(), "SimCore");
    WriteFileInTree(simCore.SourceDir / "Include" / "Sim" / "Queue.h", "#pragma once\n");
    WriteFileInTree(simCore.SourceDir / "Sim" / "Internal.h", "#pragma once\n");
    WriteFileInTree(simCore.SourceDir / "Detail" / "Pool.h", "#pragma once\n");
    WriteFileInTree(simCore.SourceDir / "Detail" / "Arena.h", "#pragma once\n");
    // A private header that ends with the same path as the public Queue.h: one public match is enough.
    WriteFileInTree(simCore.SourceDir / "Detail" / "Queue.h", "#pragma once\n");
    ns::NativeBuildConfig project = MakeFakeBuildModule(scratch.Path(), "UserScripts");
    project.PackageRootDir.clear();
    project.Dependencies = {ns::NativeModuleDependency{"SimCore", "sim-core", simCore.SourceDir, simCore.PackageRootDir,
                                                       {simCore.SourceDir / "Include"}}};
    // The three compilers' forms, and an include of a public header by a path the folder does not hold.
    FakeCMakeBuilds cmake({project}, "UserScripts",
                          "Game.cpp(1): fatal error C1083: Cannot open include file: 'Sim/Internal.h': No such file or directory\n"
                          "Game.cpp:2:10: fatal error: 'Detail/Pool.h' file not found\n"
                          "Game.cpp:3:10: fatal error: Detail/Arena.h: No such file or directory\n"
                          "Game.cpp(4): fatal error C1083: Cannot open include file: 'Queue.h': No such file or directory\n");

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    const ns::NativeBuildResult result = manager.BuildAndLoad(project);
    ASSERT_FALSE(result.Success());

    const std::string packageJson = GameEngine::PathToUtf8(simCore.PackageRootDir / "package.json");
    for (const char* header : {"Sim/Internal.h", "Detail/Pool.h", "Detail/Arena.h"})
    {
        const std::string line = std::string("'") + header +
                                 "' is in package 'sim-core' but not in a public include folder. Public folders of "
                                 "'sim-core': Native/Include. Move the header there, or add its folder to "
                                 "\"publicInclude\" in " + packageJson + ".";
        EXPECT_NE(result.Output.find(line), std::string::npos) << header << "\n" << result.Output;
    }
    EXPECT_EQ(result.Output.find("'Queue.h' is in package"), std::string::npos)
        << "a public header included by a wrong path is not a private header";
    manager.Shutdown();
}

// A scanner the SDK manifest names but the disk lacks is reported by its path and the fix,
// before the build runs it and the shell answers with its own "not recognized" line.
TEST(NativeScriptManager, AMissingComponentScannerIsNamedWithTheFix)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_missing_scanner"));
    const fs::path root = scratch.Path();
    ns::NativeBuildConfig config;
    config.SourceDir = root / "Assets";
    config.BuildDir = root / "build";
    config.ComponentScannerExe = root / "nativescripting" / "ComponentScanner.exe";

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    const ns::NativeBuildResult result = manager.BuildAndLoad(config);

    EXPECT_NE(std::string::npos, result.Error.find("component scanner is missing at")) << result.Error;
    EXPECT_NE(std::string::npos, result.Error.find("nativescripting/ComponentScanner.exe")) << result.Error;
    manager.Shutdown();
}

// The scan is a step of the build, so its counts come from the build's output: the component scan's
// line, also when the system scan's own summary line follows it. A component that a field of another
// component holds is counted, so the build can say on the console why Add Component does not offer it.
TEST(CMakeInvoker, ScanStatsCountAComponentAnotherComponentHolds)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_held_scan"));
    const fs::path sources = scratch.Path() / "Assets";
    fs::create_directories(sources);
    std::ofstream(sources / "Spawner.h", std::ios::binary)
        << "struct EnemyHealth : ECS::ComponentBase { float Current = 100.0f; };\n"
           "struct Spawner : ECS::ComponentBase { EnemyHealth Template; };\n";
    const GameEngine::ShellProcessResult scan = GameEngine::RunProcessCaptured(
        GE_COMPONENT_SCANNER_EXE, {"--in", GameEngine::PathToUtf8(sources), "--out",
                                   GameEngine::PathToUtf8(scratch.Path() / "UserComponentReflection.gen.cpp"),
                                   "--detect-base", "ComponentBase"});
    ASSERT_EQ(scan.exitCode, 0) << scan.output;

    const ns::ComponentScanStats stats =
        ns::CMakeInvoker::ScanSummaryOf(scan.output + "\nComponentScanner.summary systems=0\n");

    EXPECT_EQ(2, stats.Reflected) << scan.output;
    EXPECT_EQ(1, stats.Elements) << scan.output;
}

// The warnings of both scans come from the build's output, as Ninja prints them (Door.h) and as MSBuild does (Doors.cpp).
// A compiler's warning names its file first and stays out.
TEST(CMakeInvoker, ScanStatsHoldTheWarningsOfBothScans)
{
    const std::string output = "[1/4] Generating UserComponentReflection.gen.cpp\n"
                               "ComponentScanner.summary reflected=1 skipped=0 elements=0\n"
                               "warning: Assets/Door.h:6: unknown marker '@ge-readonyl' has no effect.\n"
                               "CUSTOMBUILD : warning : C:/Game/Assets/Doors.cpp:5: the engine never runs the system 'Doors'. "
                               "[C:\\Game\\.Cache\\NativeScripts\\build\\UserScripts.vcxproj]\r\n"
                               "ComponentScanner.summary systems=0\n"
                               "Assets/Doors.cpp:9:7: warning: unused variable 'x' [-Wunused-variable]\n";

    const ns::ComponentScanStats stats = ns::CMakeInvoker::ScanSummaryOf(output);

    EXPECT_EQ(1, stats.Reflected);
    EXPECT_EQ((std::vector<std::string>{"Assets/Door.h:6: unknown marker '@ge-readonyl' has no effect.",
                                        "C:/Game/Assets/Doors.cpp:5: the engine never runs the system 'Doors'."}),
              stats.Warnings);
}

// The error lines of three compilers for a component with a member that the scanner cannot read. An error comes once for each
// place, and another error gives no line.
TEST(CMakeInvoker, DescribesTheFixForAMemberThatTheScannerCannotRead)
{
    const std::string output =
        "C:\\Game\\Assets\\Door.h(7): error C3448: the number of identifiers must match the number of array elements or members in a "
        "structured binding declaration\r\n"
        "C:\\Game\\Assets\\Door.h(7,12): error C3448: the number of identifiers must match the number of array elements or members in a "
        "structured binding declaration [C:\\Game\\UserScripts.vcxproj]\r\n"
        "Assets/Gate.h:4:152: error: type 'Gate' decomposes into 3 elements, but only 2 names were provided\n"
        "Assets/Gate.h:4:221: note: in instantiation of function template specialization 'Check<Gate>' requested here\n"
        "Assets/Wall.h:5:152: error: only 2 names provided for structured binding\n"
        "Assets/Hall.h:6:152: error: cannot decompose class type 'Hall' because it has an anonymous union member\n"
        "Assets/Doors.cpp:9:7: error: unknown type name 'Dor'\n";

    const std::vector<std::string> lines = ns::CMakeInvoker::DescribeUnreadMembers(output);

    ASSERT_EQ(4u, lines.size());
    const char* places[] = {"C:\\Game\\Assets\\Door.h:7: ", "Assets/Gate.h:4: ", "Assets/Wall.h:5: ", "Assets/Hall.h:6: "};
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        EXPECT_TRUE(lines[i].starts_with(places[i])) << lines[i];
        EXPECT_NE(std::string::npos, lines[i].find("GE_REGISTER_COMPONENT")) << lines[i];
    }
}

// Multiple abort-purge subscribers (EngineCore and EditorApplication) run in registration order
// before a refused module image unmaps, and resetting a subscription removes only that handler.
TEST(NativeScriptManager, MultipleAbortPurgeHandlersRunInOrderAndRespectSubscriptions)
{
    const fs::path probeLibrary(GE_NATIVE_ABORT_PROBE);
    ASSERT_TRUE(fs::exists(probeLibrary)) << probeLibrary.string();

    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_multi_purge"));
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        ns::NativeModuleCacheDir(scratch.Path(), ns::EngineBuildConfiguration()) / "build",
        ns::BuildCacheRecord{"test", GameEngine::PathToUtf8(probeLibrary)}));

    std::vector<std::string> callLog;
    GameEngine::EventSubscription survivingOutlived;
    {
        ns::NativeScriptManager manager;
        ASSERT_TRUE(manager.Initialize(nullptr));

        const GameEngine::EventSubscription enginePurge = manager.AddModuleRegistrationPurgeHandler(
            [&callLog](std::string_view moduleId, std::uint64_t generation)
            {
                GameEngine::ECS::ComponentRegistry::PurgeModuleComponents(moduleId, generation);
                GameEngine::ECS::ComponentFieldRegistry::PurgeModuleFieldTables(moduleId, generation);
                callLog.push_back("engine:" + std::string(moduleId) + ":" + std::to_string(generation));
            });
        GameEngine::EventSubscription editorPurge = manager.AddModuleRegistrationPurgeHandler(
            [&callLog](std::string_view moduleId, std::uint64_t generation)
            { callLog.push_back("editor:" + std::string(moduleId) + ":" + std::to_string(generation)); });
        survivingOutlived = manager.AddModuleRegistrationPurgeHandler(
            [](std::string_view, std::uint64_t) {});

        EXPECT_FALSE(manager.LoadPrebuiltUserModule(scratch.Path(), "RefusedMultiPurge"));
        EXPECT_EQ(callLog, (std::vector<std::string>{"engine:RefusedMultiPurge:1", "editor:RefusedMultiPurge:1"}));

        callLog.clear();
        editorPurge.Reset();
        EXPECT_FALSE(manager.LoadPrebuiltUserModule(scratch.Path(), "RefusedMultiPurge"));
        EXPECT_EQ(callLog, (std::vector<std::string>{"engine:RefusedMultiPurge:2"}));

        manager.Shutdown();
    }
    // Subscription outliving NativeScriptManager resets as a safe no-op.
    survivingOutlived.Reset();
}

namespace
{
// Folder name carrying Greek, Hebrew, and CJK characters, which no single ANSI code page holds.
constexpr std::string_view kMultiScriptFolderUtf8 = "\xCE\xA9\xD7\x90\xE6\xBC\xA2";
// Windows-1252 e-acute byte: invalid UTF-8 on every platform.
constexpr const char* kInvalidUtf8DllPath = "NativeScripts/\xE9/UserScripts.dll";
} // namespace

// BuildCacheRecord::DllPath stores a forward-slash UTF-8 path across non-ASCII folders.
TEST(BuildCacheRecord, RoundTripsNonAsciiUtf8DllPath)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_bcr_utf8"));
    const fs::path dir = scratch.Path() / GameEngine::PathFromUtf8(kMultiScriptFolderUtf8);
    const fs::path dll = dir / "active" / "1a2b3c4d" / "UserScripts_1a2b3c4d.dll";
    const std::string expected = GameEngine::PathToUtf8(dll);

    ASSERT_TRUE(ns::WriteBuildCacheRecord(dir, ns::BuildCacheRecord{"full", expected}));
    const std::optional<ns::BuildCacheRecord> record = ns::ReadBuildCacheRecord(dir);
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ(record->DllPath, expected);
    EXPECT_EQ(record->DllPath.find('\\'), std::string::npos);
    const std::optional<fs::path> parsed = GameEngine::PathFromUtf8IfValid(record->DllPath);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(GameEngine::PathToUtf8(*parsed), expected);
}

// Project open keeps the UTF-8 recorded build in a non-ASCII folder and ignores invalid UTF-8 records.
TEST(NativeScriptManager, ProjectOpenPrunesKeepingRecordedUtf8NonAsciiBuildAndSurvivesInvalidUtf8Record)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_prune_utf8"));
    const fs::path root = scratch.Path() / GameEngine::PathFromUtf8(kMultiScriptFolderUtf8);
    ns::NativeBuildConfig config = MakePruneFixture(root);
    const fs::path recorded = config.ActiveDir / "bbbbbbbb" / "UserScripts_bbbbbbbb.dll";
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        config.BuildDir, ns::BuildCacheRecord{"digest", GameEngine::PathToUtf8(recorded)}));

    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    manager.SetBuildConfig(config);

    std::error_code ec;
    EXPECT_TRUE(fs::exists(recorded, ec));
    EXPECT_TRUE(fs::exists(config.ActiveDir / "bbbbbbbb" / "UserScripts.pdb", ec));
    EXPECT_FALSE(fs::exists(config.ActiveDir / "aaaaaaaa", ec));
    EXPECT_FALSE(fs::exists(config.ActiveDir / "cccccccc", ec));
    EXPECT_FALSE(fs::exists(config.ActiveDir / "dddddddd", ec));

    const fs::path badRoot = scratch.Path() / "bad_utf8_prune";
    ns::NativeBuildConfig badConfig = MakePruneFixture(badRoot);
    ASSERT_TRUE(ns::WriteBuildCacheRecord(badConfig.BuildDir,
                                          ns::BuildCacheRecord{"digest", kInvalidUtf8DllPath}));
    EXPECT_NO_THROW(manager.SetBuildConfig(badConfig));
    manager.Shutdown();
}

// LoadPrebuiltUserModule decodes UTF-8 DllPath for dev and packaged layouts and refuses invalid UTF-8.
TEST(NativeScriptManager, PrebuiltLoadResolvesNonAsciiUtf8DllPathAndRefusesInvalidUtf8)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_prebuilt_utf8"));
    const fs::path nonAsciiRoot = scratch.Path() / GameEngine::PathFromUtf8(kMultiScriptFolderUtf8);
    const fs::path devRoot = nonAsciiRoot / "DevProject";
    const fs::path devBuildDir = ns::NativeModuleCacheDir(devRoot / ".Cache", ns::EngineBuildConfiguration()) / "build";
    const fs::path devDll = nonAsciiRoot / "Active" / "UserScripts_utf8.dll";
    WriteFileInTree(devDll, nst::FakeModule());
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        devBuildDir, ns::BuildCacheRecord{"dev", GameEngine::PathToUtf8(devDll)}));

    const fs::path pkgRoot = nonAsciiRoot / "PackagedProject";
    const fs::path pkgDir = pkgRoot / "NativeScripts";
    const std::string pkgRelDll = "NativeScripts/UserScripts_" + std::string(kMultiScriptFolderUtf8) + ".dll";
    WriteFileInTree(pkgRoot / GameEngine::PathFromUtf8(pkgRelDll), nst::FakeModule());
    ASSERT_TRUE(ns::WriteBuildCacheRecord(pkgDir, ns::BuildCacheRecord{"packaged", pkgRelDll}));

    const fs::path badRoot = nonAsciiRoot / "InvalidUtf8Project";
    const fs::path badDir = badRoot / "NativeScripts";
    ASSERT_TRUE(ns::WriteBuildCacheRecord(badDir, ns::BuildCacheRecord{"packaged", kInvalidUtf8DllPath}));

    int mapBegins = 0;
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    ns::NativeScriptManager::ModuleImageObserver observer;
    observer.ImageMapBegin = [&mapBegins] { ++mapBegins; };
    observer.ImageMapEnd = [](std::uint64_t, std::uint64_t) {};
    manager.SetModuleImageObserver(std::move(observer));

    EXPECT_FALSE(manager.LoadPrebuiltUserModule(devRoot, "Utf8Dev"));
    EXPECT_EQ(mapBegins, 1) << "dev cache UTF-8 DllPath did not reach LoadModule";

    mapBegins = 0;
    EXPECT_FALSE(manager.LoadPrebuiltUserModule(pkgRoot, "Utf8Pkg"));
    EXPECT_EQ(mapBegins, 1) << "packaged UTF-8 DllPath did not reach LoadModule";

    mapBegins = 0;
    std::vector<std::string> warnings;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        bool loaded = true;
        EXPECT_NO_THROW(loaded = manager.LoadPrebuiltUserModule(badRoot, "Utf8Invalid"));
        EXPECT_FALSE(loaded);
        Logger::Log::Flush();
    }
    EXPECT_EQ(mapBegins, 0) << "invalid UTF-8 DllPath must not reach LoadModule";
    const std::string invalidWarning = GameEngine::TestLog::FirstLineContaining(warnings, "invalid UTF-8");
    EXPECT_FALSE(invalidWarning.empty()) << "expected a warning naming the invalid UTF-8 DllPath";
    EXPECT_NE(invalidWarning.find("Utf8Invalid"), std::string::npos) << invalidWarning;
    EXPECT_NE(invalidWarning.find(GameEngine::PathToUtf8(badDir)), std::string::npos) << invalidWarning;
    EXPECT_NE(invalidWarning.find("Open the project in the editor to rebuild the scripts, or package the game again."),
              std::string::npos)
        << invalidWarning;
    manager.Shutdown();
}

namespace
{
void RequireInChild(bool condition, const std::string& message)
{
    if (!condition)
    {
        std::fprintf(stderr, "%s\n", message.c_str());
        std::fflush(stderr);
        std::_Exit(1);
    }
}

ns::NativeBuildConfig MakeUtf8RecordConfig(const fs::path& projectRoot, const fs::path& activeDir)
{
    const fs::path cacheDir = ns::NativeModuleCacheDir(projectRoot / ".Cache", ns::EngineBuildConfiguration());
    ns::NativeBuildConfig config;
    config.ModuleName = "UserScripts";
    config.Config = std::string(ns::EngineBuildConfiguration());
    config.Interface.Engine = ns::EngineInterface();
    config.SourceDir = projectRoot / "Assets";
    config.ProjectDir = cacheDir / "project";
    config.BuildDir = cacheDir / "build";
    config.ActiveDir = activeDir;
    WriteFileInTree(config.SourceDir / "Game.cpp", "int GeUtf8RecordProbe() { return 1; }\n");
    return config;
}

// The digest that KickBuild computes for `config`.
std::string ExpectedFullDigest(const ns::NativeBuildConfig& config)
{
    const ns::NativeSourceTree tree(config);
    const std::uint64_t folders = tree.HashFolders(ns::HashEngineInputs(config));
    return ns::ToHexDigest(tree.HashIncludedFiles(folders, fs::file_time_type::max()));
}

void VerifyInvalidUtf8KickBuildRebuilds(const fs::path& root, const char* tag, const fs::path& validProbe,
                                        bool matchFullDigest)
{
    const fs::path projectRoot = root / tag;
    const fs::path activeDir = root / GameEngine::PathFromUtf8(kMultiScriptFolderUtf8) / tag;
    const ns::NativeBuildConfig config = MakeUtf8RecordConfig(projectRoot, activeDir);

    RequireInChild(
        ns::WriteBuildCacheRecord(
            config.BuildDir,
            ns::BuildCacheRecord{matchFullDigest ? ExpectedFullDigest(config) : "stale-digest", kInvalidUtf8DllPath}),
        std::string(tag) + ": failed to write invalid-UTF-8 record");

    const nst::FakeToolchainSearch search;
    FakeCMakeBuilds cmake({config}, "NoModuleFails", "", validProbe);
    const fs::path expectedCopy = activeDir / "1a2b3c4d" / ns::PrebuiltModuleFileName("UserScripts");
    const std::string expectedUtf8 = GameEngine::PathToUtf8(expectedCopy);

    std::vector<std::string> warnings;
    int mapBegins = 0;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        JobSystem::WorkStealingThreadPool pool(2);
        ns::NativeScriptManager manager;
        RequireInChild(manager.Initialize(&pool), std::string(tag) + ": manager initialize failed");
        ns::NativeScriptManager::ModuleImageObserver observer;
        observer.ImageMapBegin = [&mapBegins] { ++mapBegins; };
        observer.ImageMapEnd = [](std::uint64_t, std::uint64_t) {};
        manager.SetModuleImageObserver(std::move(observer));
        std::vector<ns::NativeBuildResult> results;
        manager.SetBuildCompletedCallback(
            [&results](const ns::NativeBuildResult& result) { results.push_back(result); });
        manager.SetBuildConfig(config);
        RebuildUntilResults(manager, results, 1);
        RequireInChild(results.size() == 1u && results[0].Registered,
                       std::string(tag) + ": rebuild after invalid UTF-8 record did not register: " +
                           (results.empty() ? std::string("no result") : results[0].Error));
        manager.Shutdown();
        Logger::Log::Flush();
    }
    RequireInChild(mapBegins == 1, std::string(tag) + ": expected exactly one map (rebuilt image only)");
    RequireInChild(cmake.BuildCalls() == 1, std::string(tag) + ": invalid UTF-8 record did not trigger rebuild");
    RequireInChild(
        !GameEngine::TestLog::FirstLineContaining(warnings, "build record has an invalid UTF-8 path; rebuilding").empty(),
        std::string(tag) + ": KickBuild did not warn about invalid UTF-8 cache record");
    const std::optional<ns::BuildCacheRecord> healed = ns::ReadBuildCacheRecord(config.BuildDir);
    RequireInChild(healed.has_value() && healed->DllPath == expectedUtf8,
                   std::string(tag) + ": rebuilt record did not heal to valid UTF-8 path");
}

void RunRecordLoadedBuildAndCachedLoadsRoundTrip(const fs::path& root)
{
    const fs::path validProbe = GameEngine::PathFromUtf8(GE_NATIVE_VALID_ABI_PROBE);
    RequireInChild(fs::exists(validProbe), "missing probe: " + GameEngine::PathToUtf8(validProbe));

    const fs::path projectRoot = root / "Project";
    const fs::path nonAsciiActiveDir = root / GameEngine::PathFromUtf8(kMultiScriptFolderUtf8) / "active";

    const ns::NativeBuildConfig config = MakeUtf8RecordConfig(projectRoot, nonAsciiActiveDir);
    WriteFileInTree(nonAsciiActiveDir / "aaaaaaaa" / ns::PrebuiltModuleFileName("UserScripts"), "stale");

    const fs::path expectedCopy = nonAsciiActiveDir / "1a2b3c4d" / ns::PrebuiltModuleFileName("UserScripts");
    const std::string expectedUtf8 = GameEngine::PathToUtf8(expectedCopy);
    {
        const nst::FakeToolchainSearch search;
        FakeCMakeBuilds cmake({config}, "NoModuleFails", "", validProbe);
        {
            JobSystem::WorkStealingThreadPool pool(2);
            ns::NativeScriptManager manager;
            RequireInChild(manager.Initialize(&pool), "initial manager initialize failed");
            std::vector<ns::NativeBuildResult> results;
            manager.SetBuildCompletedCallback(
                [&results](const ns::NativeBuildResult& result) { results.push_back(result); });
            manager.SetBuildConfig(config);
            WriteFileInTree(nonAsciiActiveDir / "cccccccc" / ns::PrebuiltModuleFileName("UserScripts"), "stale");
            RebuildUntilResults(manager, results, 1);
            RequireInChild(results.size() == 1u && results[0].Registered,
                           "initial build did not register: " +
                               (results.empty() ? std::string("no result") : results[0].Error));
            manager.Shutdown();
        }
        RequireInChild(cmake.BuildCalls() == 1, "expected 1 initial build call");

        const std::optional<ns::BuildCacheRecord> written = ns::ReadBuildCacheRecord(config.BuildDir);
        RequireInChild(written.has_value(), "RecordLoadedBuild wrote no build record");
        RequireInChild(written->DllPath == expectedUtf8, "DllPath mismatch: " + written->DllPath);
        RequireInChild(written->DllPath.find('\\') == std::string::npos, "DllPath must use forward slashes");
        std::error_code ec;
        RequireInChild(fs::exists(expectedCopy, ec), "recorded copy was pruned");
        RequireInChild(!fs::exists(nonAsciiActiveDir / "aaaaaaaa", ec), "stale copy aaaaaaaa survived");
        RequireInChild(!fs::exists(nonAsciiActiveDir / "cccccccc", ec), "stale copy cccccccc survived RecordLoadedBuild");

        // Exact cache hit: KickBuild loads the recorded UTF-8 path without invoking a build.
        {
            ns::NativeScriptManager manager;
            RequireInChild(manager.Initialize(nullptr), "cached-load manager initialize failed");
            std::vector<ns::NativeBuildResult> results;
            manager.SetBuildCompletedCallback(
                [&results](const ns::NativeBuildResult& result) { results.push_back(result); });
            manager.SetBuildConfig(config);
            manager.RequestRebuild();
            manager.Tick();
            RequireInChild(results.size() == 1u && results[0].Registered, "cached load did not register");
            RequireInChild(manager.AppliedBuildCount() > 0, "an export would not see the module of a cached load");
            RequireInChild(GameEngine::PathToUtf8(results[0].LoadedModulePath) == expectedUtf8,
                           "cached load mapped unexpected path");
            manager.Shutdown();
        }
        RequireInChild(cmake.BuildCalls() == 1, "cached load must not start a rebuild");
    }

    // Optimistic load: different byte length guarantees a digest change even within one filesystem tick.
    WriteFileInTree(config.SourceDir / "Game.cpp", "int GeUtf8RecordProbe() { return 200; }\n");
    {
        int mapBegins = 0;
        int afterReloads = 0;
        int buildCompletes = 0;
        ns::NativeScriptManager manager;
        RequireInChild(manager.Initialize(nullptr), "optimistic manager initialize failed");
        ns::NativeScriptManager::ModuleImageObserver observer;
        observer.ImageMapBegin = [&mapBegins] { ++mapBegins; };
        observer.ImageMapEnd = [](std::uint64_t, std::uint64_t) {};
        manager.SetModuleImageObserver(std::move(observer));
        manager.SetReloadHooks({}, [&afterReloads] { ++afterReloads; });
        manager.SetBuildCompletedCallback([&buildCompletes](const ns::NativeBuildResult&) { ++buildCompletes; });
        manager.SetBuildConfig(config);
        manager.RequestRebuild();
        manager.Tick();
        RequireInChild(mapBegins == 1, "optimistic load did not reach LoadModule");
        RequireInChild(manager.AppliedBuildCount() > 0, "an export would not see the module of an optimistic load");
        RequireInChild(afterReloads == 1, "optimistic load did not register the cached UTF-8 module");
        RequireInChild(buildCompletes == 0, "optimistic load must not fire exact-cache completion");
        manager.Shutdown();
    }

    // Prebuilt load reads the record that RecordLoadedBuild wrote.
    {
        ns::NativeScriptManager manager;
        RequireInChild(manager.Initialize(nullptr), "prebuilt manager initialize failed");
        RequireInChild(manager.LoadPrebuiltUserModule(projectRoot), "LoadPrebuiltUserModule failed");
        RequireInChild(manager.AppliedBuildCount() > 0, "an export would not see the module of a prebuilt load");
        manager.Shutdown();
    }

    VerifyInvalidUtf8KickBuildRebuilds(root, "InvalidExact", validProbe, true);
    VerifyInvalidUtf8KickBuildRebuilds(root, "InvalidOptimistic", validProbe, false);
    std::_Exit(0);
}

// Loads `modules` from the package folder "Shared", and again after the builds of "Other" replaced them, which makes a
// copy of each image in "Shared".
void LoadShippedModulesTwice(const fs::path& root, std::initializer_list<const char*> modules)
{
    const fs::path probe = GameEngine::PathFromUtf8(GE_NATIVE_VALID_ABI_PROBE);
    const std::string platform = ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint());
    std::error_code ec;
    ns::NativeScriptManager manager;
    RequireInChild(manager.Initialize(nullptr), "manager initialize failed");
    for (const char* folder : {"Shared", "Other", "Shared"})
    {
        for (const char* module : modules)
        {
            const fs::path image = root / folder / platform / ns::PrebuiltModuleFileName(module);
            fs::create_directories(image.parent_path(), ec);
            if (!fs::exists(image, ec))
                fs::copy_file(probe, image, ec);
            RequireInChild(manager.LoadPrebuiltUserModule({}, module, root / folder),
                           std::string(module) + " did not load from " + folder);
        }
    }
}

void RunTwoModulesOfOneShippedFolder(const fs::path& root)
{
    LoadShippedModulesTwice(root, {"PackRuntime", "PackEditor"});
    const fs::path shipped = root / "Shared" / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint());
    std::error_code ec;
    const auto files = std::distance(fs::directory_iterator(shipped, ec), fs::directory_iterator());
    RequireInChild(files == 4, "expected the two images and a copy of each, found files: " + std::to_string(files));
    std::_Exit(0);
}

// An ended process had the id of this one and left its first copy, which is read-only like the image that it copied.
void RunALoadBesideACopyOfAnEndedProcess(const fs::path& root)
{
    const fs::path shipped = root / "Shared" / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint());
    const std::string process = std::to_string(GameEngine::Platform::GetCurrentProcessId());
    const fs::path left = shipped / ns::PrebuiltModuleFileName(process + "-1");
    WriteFileInTree(left, "copy");
    {
        const GameEngine::TestUtils::ScopedReadOnlyFile readOnly(left);
        LoadShippedModulesTwice(root, {"PackRuntime"});
    }
    std::error_code ec;
    RequireInChild(fs::exists(shipped / ns::PrebuiltModuleFileName(process + "-2"), ec), "found no copy number 2");
    std::_Exit(0);
}
} // namespace

// A copy of one module must not replace the mapped copy of the other one. Runs in a child process for the reason of the
// test below.
TEST(NativeScriptManagerDeathTest, TwoModulesOfOneShippedFolderLoadCopiesOfTheirOwn)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const fs::path root = fs::temp_directory_path() / "ge_nsm_two_modules";
    std::error_code ec;
    fs::remove_all(root, ec);
    EXPECT_EXIT(RunTwoModulesOfOneShippedFolder(root), ::testing::ExitedWithCode(0), "");
    fs::remove_all(root, ec);
}

// Runs in a child process so mapped probes stay isolated from ASan leak checks and release file locks before cleanup.
TEST(NativeScriptManagerDeathTest, RecordLoadedBuildAndCachedLoadsRoundTripNonAsciiUtf8DllPath)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const fs::path root = fs::temp_directory_path() / "ge_nsm_record_utf8";
    std::error_code ec;
    fs::remove_all(root, ec);
    EXPECT_EXIT(RunRecordLoadedBuildAndCachedLoadsRoundTrip(root), ::testing::ExitedWithCode(0), "");
    ec.clear();
    fs::remove_all(root, ec);
    EXPECT_FALSE(ec) << ec.message();
}

// The prune keeps the copies of a running process, and the id of an ended process can be the id of this one.
TEST(NativeScriptManagerDeathTest, ACopyOfAnEndedProcessWithTheIdOfThisOneIsNotInTheWay)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const fs::path root = fs::temp_directory_path() / "ge_nsm_ended_copy";
    std::error_code ec;
    fs::remove_all(root, ec);
    EXPECT_EXIT(RunALoadBesideACopyOfAnEndedProcess(root), ::testing::ExitedWithCode(0), "");
    fs::remove_all(root, ec);
}

#if defined(__APPLE__)
// MacBundleAssembler moves a native module recorded under a non-ASCII UTF-8 relative path and refuses invalid UTF-8.
TEST(NativeScriptManager, MacMoveNativeModulesResolvesNonAsciiUtf8DllPathAndRefusesInvalidUtf8)
{
    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_mac_utf8"));
    const fs::path bundle = scratch.Path() / "Game.app";
    const fs::path resources = bundle / "Contents" / "Resources";
    const fs::path recordDir = resources / "NativeScripts";
    const std::string dylibName = "UserScripts_" + std::string(kMultiScriptFolderUtf8) + ".dylib";
    const fs::path stagedDylib = recordDir / GameEngine::PathFromUtf8(dylibName);
    std::error_code ec;
    fs::create_directories(bundle / "Contents" / "MacOS", ec);
    fs::create_directories(recordDir, ec);
    fs::copy_file(GE_MAC_BUNDLE_FIXTURE_DYLIB, stagedDylib, ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_TRUE(ns::WriteBuildCacheRecord(recordDir, ns::BuildCacheRecord{"packaged", "NativeScripts/" + dylibName}));

    std::vector<std::string> errors;
    ASSERT_TRUE(GameEngine::MacBundleAssembler::MoveNativeModulesIntoFrameworks(bundle, errors))
        << (errors.empty() ? "" : errors.front());
    const std::optional<ns::BuildCacheRecord> moved = ns::ReadBuildCacheRecord(recordDir);
    ASSERT_TRUE(moved.has_value());
    EXPECT_EQ(moved->DllPath, "../Frameworks/" + dylibName);
    EXPECT_EQ(PackagedModuleMapBeginsFromThePlayerContentRoot(bundle / "Contents"), 1);

    const fs::path badBundle = scratch.Path() / "BadUtf8.app";
    const fs::path badRecordDir = badBundle / "Contents" / "Resources" / "NativeScripts";
    ASSERT_TRUE(ns::WriteBuildCacheRecord(badRecordDir, ns::BuildCacheRecord{"packaged", kInvalidUtf8DllPath}));
    std::vector<std::string> badErrors;
    EXPECT_FALSE(GameEngine::MacBundleAssembler::MoveNativeModulesIntoFrameworks(badBundle, badErrors));
    ASSERT_FALSE(badErrors.empty());
    EXPECT_NE(badErrors.front().find("invalid UTF-8"), std::string::npos) << badErrors.front();
}
#endif
