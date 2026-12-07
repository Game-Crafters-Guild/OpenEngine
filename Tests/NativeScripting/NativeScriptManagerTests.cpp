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
#include "StampedBinary.h"

#include "EngineLogCapture.h"
#include "InFlightModuleBuild.h"
#include "../TestEnvVar.h"
#include "../TestTempDir.h"
#include "../WatchedFileEvents.h"

#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Entity.h" // full ECS::World definition (ECS.h only forward-declares it)

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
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

void WriteFileBytes(const fs::path& path, const char* bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}

// WriteFileBytes for fixtures that lay out a whole tree at once.
void WriteFileInTree(const fs::path& path, const char* bytes)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    WriteFileBytes(path, bytes);
}

// The source digest of a module rooted at `sourceRoot` in the package `packageRoot`
// (empty for a project's own scripts), with no include folder.
std::uint64_t HashModuleSources(const fs::path& sourceRoot, const fs::path& packageRoot)
{
    ns::NativeBuildConfig config;
    config.SourceDir = sourceRoot;
    config.PackageRootDir = packageRoot;
    return ns::NativeSourceTree(config).Hash(0);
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
        cache << "digest\n" << recorded.generic_string() << "\nabidigest\n";
    }
    WriteFileBytes(config.ActiveDir / "UserScripts.stamp", (stamped.generic_string() + "\n").c_str());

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
    const std::uint64_t runtimeBase = ns::NativeSourceTree(package.Runtime).Hash(0);
    const std::uint64_t editorBase = ns::NativeSourceTree(package.Editor).Hash(0);

    WriteFileInTree(package.Root / "Native" / "Options.h", "#pragma once\nstruct Options { int Depth; int Seed; };\n");
    const std::uint64_t runtimeAfterHeader = ns::NativeSourceTree(package.Runtime).Hash(0);
    const std::uint64_t editorAfterHeader = ns::NativeSourceTree(package.Editor).Hash(0);
    EXPECT_NE(runtimeAfterHeader, runtimeBase);
    EXPECT_NE(editorAfterHeader, editorBase) << "the editor half compiles against the edited header";

    WriteFileInTree(package.Root / "Native" / "Tree.cpp", "int Tree() { return 2 + 0; }\n");
    EXPECT_NE(ns::NativeSourceTree(package.Runtime).Hash(0), runtimeAfterHeader);
    EXPECT_EQ(ns::NativeSourceTree(package.Editor).Hash(0), editorAfterHeader)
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
    const std::uint64_t base = ns::NativeSourceTree(editor).Hash(0);

    std::error_code ec;
    fs::rename(scratch.Path() / "Native" / "Shared.h", editor.SourceDir / "Shared.h", ec);
    ASSERT_FALSE(ec) << ec.message();
    EXPECT_NE(ns::NativeSourceTree(editor).Hash(0), base);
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
    const std::uint64_t base = ns::NativeSourceTree(project).Hash(0);

    project.Dependencies[0].IncludeDirs = {packageRoot / "Native"};
    EXPECT_NE(ns::NativeSourceTree(project).Hash(0), base);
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
    const std::uint64_t base = tree.Hash(0);

    const fs::path testHeader = packageRoot / "Tests" / "QueueFixture.h";
    WriteFileInTree(testHeader, "#pragma once\n");
    EXPECT_EQ(tree.Hash(0), base) << "a header of the package's Tests folder changed the dependent's digest";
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
    const std::uint64_t base = tree.Hash(0);

    for (const SkippedFile& skipped : kFilesThatAreNoSource)
    {
        const fs::path file = config.SourceDir / skipped.RelativePath;
        WriteFileInTree(file, "#error not a source of the module\n");
        EXPECT_EQ(tree.Hash(0), base) << skipped.Rule;
        EXPECT_FALSE(tree.Contains(file)) << skipped.Rule;
    }

    const fs::path nested = config.SourceDir / "Scripts" / "Source" / "main.cpp";
    WriteFileInTree(nested, "int NestedMain() { return 1; }\n");
    EXPECT_NE(tree.Hash(0), base) << "the template rule holds only directly under the root";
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
    const std::uint64_t base = tree.Hash(0);

    const fs::path header = config.SourceDir / fs::path(u8"プロジェクト.h");
    WriteFileInTree(header, "#pragma once\n");
    EXPECT_NE(tree.Hash(0), base);
    EXPECT_TRUE(tree.Contains(header));
}

namespace
{
constexpr std::chrono::seconds kWatchEventTimeout{10};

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

// Writes `file` under `watchedFolder` and returns whether `manager` took the write as a change of
// a module source. The witness runs after the manager's subscriptions (priority 0), so once it saw
// the write the manager has seen it too: false means the manager dropped it.
bool ManagerTakesTheWrite(const ns::NativeScriptManager& manager, const fs::path& watchedFolder, const fs::path& file)
{
    // The witness subscribes before the arming, so the folder keeps its watcher until the write.
    TestUtils::FileEventWitness witness(watchedFolder, file.lexically_normal(), /*priority=*/-1);
    if (!TestUtils::WaitUntilWatchingIsArmed(watchedFolder))
    {
        ADD_FAILURE() << "no watcher delivers events under " << GameEngine::PathToUtf8(watchedFolder);
        return false;
    }
    WriteFileInTree(file, "// an edit\n");
    const auto deadline = std::chrono::steady_clock::now() + kWatchEventTimeout;
    while (witness.Count() == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_GT(witness.Count(), 0) << "the watcher never reported " << GameEngine::PathToUtf8(file);
    return manager.AreShippedModuleBuildsPending();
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
// C2: build-cache record + engine-ABI digest plumbing. The record format is the
// contract between the editor's build cache, the packaged-game staging step, and
// the Player's prebuilt loader; the digest is the engine identity all three
// compare. LoadPrebuiltUserModule's marker enforcement is covered here through
// its observable refusals and end-to-end (real DLL) in UserModuleBuildLoadTest.
// ---------------------------------------------------------------------------
TEST(BuildCacheRecord, RoundTripsAllFourLines)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_roundtrip";
    std::error_code ec;
    fs::remove_all(dir, ec);

    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        dir, ns::BuildCacheRecord{"full", "some/dir/UserScripts.dll", "abi", "enginebuild"}));
    const auto record = ns::ReadBuildCacheRecord(dir);
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ(record->Digest, "full");
    EXPECT_EQ(record->DllPath, "some/dir/UserScripts.dll");
    EXPECT_EQ(record->AbiDigest, "abi");
    EXPECT_EQ(record->EngineBuildId, "enginebuild");

    fs::remove_all(dir, ec);
}

TEST(BuildCacheRecord, ShorterLegacyCachesReadWithTheTrailingFieldsEmpty)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_legacy";
    std::error_code ec;

    // 2-line: pre-dates the ABI digest.
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    {
        std::ofstream out(dir / ns::kBuildCacheFileName, std::ios::trunc);
        out << "full\nsome/dir/UserScripts.dll\n";
    }
    auto record = ns::ReadBuildCacheRecord(dir);
    ASSERT_TRUE(record.has_value());
    EXPECT_TRUE(record->AbiDigest.empty());
    EXPECT_TRUE(record->EngineBuildId.empty());

    // 3-line: pre-dates the engine build id. This is the shape every record
    // already sitting in the machine-global PackageCache has.
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    {
        std::ofstream out(dir / ns::kBuildCacheFileName, std::ios::trunc);
        out << "full\nsome/dir/UserScripts.dll\nabi\n";
    }
    record = ns::ReadBuildCacheRecord(dir);
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ(record->AbiDigest, "abi");
    EXPECT_TRUE(record->EngineBuildId.empty());

    fs::remove_all(dir, ec);
}

TEST(BuildCacheRecord, AbsentFileOrEmptyDllPathReadsAsNoRecord)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_absent";
    std::error_code ec;
    fs::remove_all(dir, ec);
    EXPECT_FALSE(ns::ReadBuildCacheRecord(dir).has_value());

    ASSERT_TRUE(ns::WriteBuildCacheRecord(dir, ns::BuildCacheRecord{"full", "", "abi"}));
    EXPECT_FALSE(ns::ReadBuildCacheRecord(dir).has_value()) << "a record naming no DLL is no record";

    fs::remove_all(dir, ec);
}

TEST(BuildCacheRecord, EngineAbiMarkerRoundTripsAndReadsEmptyWhenAbsent)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_marker";
    std::error_code ec;
    fs::remove_all(dir, ec);

    EXPECT_TRUE(ns::ReadEngineAbiMarker(dir).empty());
    ASSERT_TRUE(ns::WriteEngineAbiMarker(dir, "0123456789abcdef"));
    EXPECT_EQ(ns::ReadEngineAbiMarker(dir), "0123456789abcdef");

    fs::remove_all(dir, ec);
}

TEST(BuildCacheRecord, EngineAbiDigestDiscriminatesConfigAndDefsAndEngineBinary)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_digest";
    std::error_code ec;
    fs::remove_all(dir, ec);
    nst::WriteStampedBinary(dir / "EngineA.bin", 0);
    nst::WriteStampedBinary(dir / "EngineB.bin", 1);

    ns::NativeBuildConfig base;
    base.Config = "Release";
    base.EngineBinary = dir / "EngineA.bin";
    base.CompileDefinitions = {"GE_ENABLE_SCRIPTING=1"};

    ASSERT_FALSE(ns::ComputeEngineAbiDigest(base).empty());
    EXPECT_EQ(ns::ComputeEngineAbiDigest(base), ns::ComputeEngineAbiDigest(base)) << "digest must be stable";

    ns::NativeBuildConfig otherConfig = base;
    otherConfig.Config = "Debug";
    EXPECT_NE(ns::ComputeEngineAbiDigest(base), ns::ComputeEngineAbiDigest(otherConfig));

    ns::NativeBuildConfig otherDefs = base;
    otherDefs.CompileDefinitions.push_back("GE_EXTRA=1");
    EXPECT_NE(ns::ComputeEngineAbiDigest(base), ns::ComputeEngineAbiDigest(otherDefs));

    ns::NativeBuildConfig otherEngine = base;
    otherEngine.EngineBinary = dir / "EngineB.bin";
    EXPECT_NE(ns::ComputeEngineAbiDigest(base), ns::ComputeEngineAbiDigest(otherEngine));

    fs::remove_all(dir, ec);
}

// The engine_abi marker is written against the build tree's staged SDK and checked against
// whichever copy of the Editor tree runs (an extracted release zip, an isolated editor copy),
// so the digest reads the binaries' link stamps, never their paths or timestamps.
TEST(BuildCacheRecord, EngineAbiDigestIgnoresBinaryLocationAndMtime)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_digest_relocated";
    std::error_code ec;
    fs::remove_all(dir, ec);
    nst::WriteStampedBinary(dir / "build" / "Engine.bin", 0);
    nst::WriteStampedBinary(dir / "build" / "EditorSDK.bin", 2);
    fs::create_directories(dir / "copy", ec);
    for (const char* binary : {"Engine.bin", "EditorSDK.bin"})
    {
        fs::copy_file(dir / "build" / binary, dir / "copy" / binary, ec);
        fs::last_write_time(dir / "copy" / binary,
                            fs::last_write_time(dir / "build" / binary) - std::chrono::hours(48), ec);
    }

    ns::NativeBuildConfig built;
    built.Config = "Release";
    built.EngineImportLib = dir / "build" / "Engine.lib";
    built.EngineBinary = dir / "build" / "Engine.bin";
    built.EditorImportLib = dir / "build" / "EditorSDK.lib";
    built.EditorBinary = dir / "build" / "EditorSDK.bin";
    built.CompileDefinitions = {"GE_ENABLE_SCRIPTING=1"};

    ns::NativeBuildConfig relocated = built;
    relocated.EngineImportLib = dir / "copy" / "Engine.lib";
    relocated.EngineBinary = dir / "copy" / "Engine.bin";
    relocated.EditorImportLib = dir / "copy" / "EditorSDK.lib";
    relocated.EditorBinary = dir / "copy" / "EditorSDK.bin";

    ASSERT_FALSE(ns::ComputeEngineAbiDigest(built).empty());
    EXPECT_EQ(ns::ComputeEngineAbiDigest(built), ns::ComputeEngineAbiDigest(relocated));

    fs::remove_all(dir, ec);
}

// A relink that changes only struct layouts keeps every export, and MSVC then leaves the
// import library byte-identical and untouched; only the binaries' link stamps change. Two
// such engines must digest apart even though their import libraries are the same file.
TEST(BuildCacheRecord, EngineAbiDigestFollowsBinaryLinkStampNotImportLib)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_digest_stamp";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    WriteFileBytes(dir / "Engine.lib", "engine-import-library");
    WriteFileBytes(dir / "EditorSDK.lib", "editor-sdk-import-library");
    nst::WriteStampedBinary(dir / "Engine.bin", 0);
    nst::WriteStampedBinary(dir / "EngineRelinked.bin", 1);
    nst::WriteStampedBinary(dir / "EditorSDK.bin", 2);
    nst::WriteStampedBinary(dir / "EditorSDKRelinked.bin", 3);

    ns::NativeBuildConfig editor;
    editor.Config = "Release";
    editor.EngineImportLib = dir / "Engine.lib";
    editor.EngineBinary = dir / "Engine.bin";
    editor.EditorImportLib = dir / "EditorSDK.lib";
    editor.EditorBinary = dir / "EditorSDK.bin";
    editor.CompileDefinitions = {"GE_ENABLE_SCRIPTING=1"};
    const std::string original = ns::ComputeEngineAbiDigest(editor);
    ASSERT_FALSE(original.empty());

    ns::NativeBuildConfig engineRelinked = editor;
    engineRelinked.EngineBinary = dir / "EngineRelinked.bin";
    EXPECT_NE(original, ns::ComputeEngineAbiDigest(engineRelinked));

    ns::NativeBuildConfig editorRelinked = editor;
    editorRelinked.EditorBinary = dir / "EditorSDKRelinked.bin";
    EXPECT_NE(original, ns::ComputeEngineAbiDigest(editorRelinked));

    fs::remove_all(dir, ec);
}

// An engine whose binary carries no readable link stamp cannot be identified: the digest
// is empty rather than a value every such SDK would share, and nothing is matched against it.
TEST(BuildCacheRecord, EngineAbiDigestIsEmptyWithoutAReadableLinkStamp)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_digest_unreadable";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    WriteFileBytes(dir / "NotABinary.bin", "no link stamp in here");
    nst::WriteStampedBinary(dir / "Engine.bin", 0);

    ns::NativeBuildConfig missing;
    missing.Config = "Release";
    missing.EngineBinary = dir / "Absent.bin";
    EXPECT_TRUE(ns::ComputeEngineAbiDigest(missing).empty());

    ns::NativeBuildConfig unstamped = missing;
    unstamped.EngineBinary = dir / "NotABinary.bin";
    EXPECT_TRUE(ns::ComputeEngineAbiDigest(unstamped).empty());

    ns::NativeBuildConfig editorMissing = missing;
    editorMissing.EngineBinary = dir / "Engine.bin";
    editorMissing.EditorImportLib = dir / "EditorSDK.lib";
    editorMissing.EditorBinary = dir / "AbsentEditor.bin";
    EXPECT_TRUE(ns::ComputeEngineAbiDigest(editorMissing).empty());

    fs::remove_all(dir, ec);
}

// EditorSDK phase 1: an Editor-kind module's digest folds the EditorSDK
// binary's link stamp — a relinked editor surface must invalidate its cached
// DLLs — while Runtime configs (EditorImportLib empty) hash no editor input.
TEST(BuildCacheRecord, EngineAbiDigestFoldsEditorSdkBinaryOnlyWhenSet)
{
    const fs::path dir = fs::temp_directory_path() / "ge_bcr_editor_digest";
    std::error_code ec;
    fs::remove_all(dir, ec);
    nst::WriteStampedBinary(dir / "Engine.bin", 0);
    nst::WriteStampedBinary(dir / "EditorSDK.bin", 2);
    nst::WriteStampedBinary(dir / "EditorSDKRelinked.bin", 3);

    ns::NativeBuildConfig runtime;
    runtime.Config = "Release";
    runtime.EngineBinary = dir / "Engine.bin";
    runtime.CompileDefinitions = {"GE_ENABLE_SCRIPTING=1"};

    ns::NativeBuildConfig editor = runtime;
    editor.EditorImportLib = dir / "EditorSDK.lib";
    editor.EditorBinary = dir / "EditorSDK.bin";

    const std::string runtimeDigest = ns::ComputeEngineAbiDigest(runtime);
    const std::string editorDigest = ns::ComputeEngineAbiDigest(editor);
    EXPECT_NE(runtimeDigest, editorDigest)
        << "editor modules must be invalidated by an EditorSDK relink";
    EXPECT_EQ(editorDigest, ns::ComputeEngineAbiDigest(editor)) << "digest must be stable";

    // An EditorSDK relink changes the editor digest but never the runtime one.
    ns::NativeBuildConfig relinked = editor;
    relinked.EditorBinary = dir / "EditorSDKRelinked.bin";
    EXPECT_NE(editorDigest, ns::ComputeEngineAbiDigest(relinked));
    ns::NativeBuildConfig runtimeAfterRelink = runtime;
    runtimeAfterRelink.EditorBinary = dir / "EditorSDKRelinked.bin";
    EXPECT_EQ(runtimeDigest, ns::ComputeEngineAbiDigest(runtimeAfterRelink));

    fs::remove_all(dir, ec);
}

// C2 gate parity: given the same staged SDK manifest (one that carries an
// EditorSDK interface, as the editor's always does), the digest the packaged
// build recomputes (BuildPipeline: ComputeRuntimeEngineAbiDigest) must equal the
// digest the editor wiring stamps into runtime build records (clear the editor
// interface, then ComputeEngineAbiDigest). If they diverge, every packaged
// native-script build is refused as "stale" against a perfectly fresh record.
TEST(BuildCacheRecord, PackagedRecomputeMatchesEditorStampedRuntimeDigest)
{
    const fs::path sdkRoot = fs::temp_directory_path() / "ge_bcr_sdk_parity";
    std::error_code ec;
    fs::remove_all(sdkRoot, ec);
    fs::create_directories(sdkRoot / "nativescripting", ec);
    fs::create_directories(sdkRoot / "include", ec);
    fs::create_directories(sdkRoot / "editor-include", ec);
    WriteFileBytes(sdkRoot / "Engine.lib", "engine-bytes");
    WriteFileBytes(sdkRoot / "EditorSDK.lib", "editor-sdk-bytes");
    nst::WriteStampedBinary(sdkRoot / "Engine.bin", 0);
    nst::WriteStampedBinary(sdkRoot / "EditorSDK.bin", 2);
    WriteFileBytes(sdkRoot / "nativescripting" / "manifest.txt",
                   "includedir=include\n"
                   "importlib=Engine.lib\n"
                   "enginebinary=Engine.bin\n"
                   "defs=GE_ENABLE_SCRIPTING=1\n"
                   "config=Debug\n"
                   "editorimportlib=EditorSDK.lib\n"
                   "editorbinary=EditorSDK.bin\n"
                   "editorincludes=editor-include\n");

    ns::NativeBuildConfig fromManifest;
    std::string manifestErr;
    ASSERT_TRUE(ns::LoadSdkManifest(sdkRoot, fromManifest, manifestErr)) << manifestErr;
    ASSERT_FALSE(fromManifest.EditorImportLib.empty())
        << "fixture must model the editor's staged SDK (EditorSDK interface present)";

    const std::vector<std::string> packageDefines = {"OCEAN_PACK", "EZTREE_PACK"};

    // Editor wiring path (WireNativeScriptingForProject): runtime/project module
    // configs get the editor interface cleared before the manager stamps records.
    ns::NativeBuildConfig editorStamped = fromManifest;
    editorStamped.EditorImportLib.clear();
    editorStamped.EditorBinary.clear();
    editorStamped.EditorIncludeDirs.clear();
    ns::AppendPackageDefines(editorStamped, packageDefines);
    const std::string recordDigest = ns::ComputeEngineAbiDigest(editorStamped);

    // Packaged-build path (BuildPipeline::ComputeCurrentEngineAbiDigest).
    ns::NativeBuildConfig recompute = fromManifest;
    ns::AppendPackageDefines(recompute, packageDefines);
    const std::string packageDigest = ns::ComputeRuntimeEngineAbiDigest(recompute);

    ASSERT_FALSE(recordDigest.empty());
    EXPECT_EQ(recordDigest, packageDigest)
        << "packaged recompute must hash the same runtime-only inputs the editor stamped";

    // The manifest's EditorSDK identity must be load-bearing in this fixture:
    // hashing the manifest config directly (the regression) yields a different
    // digest, which is exactly the false 'stale scripts' C2 refusal.
    EXPECT_NE(packageDigest, ns::ComputeEngineAbiDigest(recompute))
        << "fixture lost its teeth: digest no longer folds the EditorSDK binary when set";

    fs::remove_all(sdkRoot, ec);
}

// A packaged game whose record and engine_abi marker disagree must refuse the
// module BEFORE any load attempt — the DLL here is garbage that would fail
// LoadLibrary, but the refusal happens first (the record digest gate), which is
// also why the packaged probe path (<root>/NativeScripts) is exercised.
TEST(NativeScriptManager, PrebuiltLoadRefusesPackagedModuleOnEngineAbiMismatch)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_abi_mismatch";
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path pkgDir = root / "NativeScripts";
    fs::create_directories(pkgDir, ec);
    WriteFileBytes(pkgDir / "UserScripts.dll", "not-a-real-dll");
    ASSERT_TRUE(ns::WriteBuildCacheRecord(pkgDir,
        ns::BuildCacheRecord{"packaged", "NativeScripts/UserScripts.dll", "aaaa"}));
    ASSERT_TRUE(ns::WriteEngineAbiMarker(pkgDir, "bbbb"));

    ns::NativeScriptManager mgr;
    ASSERT_TRUE(mgr.Initialize(nullptr));
    EXPECT_FALSE(mgr.LoadPrebuiltUserModule(root));

    // A record with no abi digest at all (legacy build) is equally unverifiable -> refused.
    ASSERT_TRUE(ns::WriteBuildCacheRecord(pkgDir,
        ns::BuildCacheRecord{"packaged", "NativeScripts/UserScripts.dll", ""}));
    EXPECT_FALSE(mgr.LoadPrebuiltUserModule(root));

    mgr.Shutdown();
    fs::remove_all(root, ec);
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
    WriteFileInTree(contents / "Frameworks" / "UserScripts.dylib", "not-a-real-dylib");
    const fs::path recordDir = contents / "Resources" / "NativeScripts";
    fs::create_directories(recordDir, ec);
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        recordDir, ns::BuildCacheRecord{"packaged", "../Frameworks/UserScripts.dylib", "abi"}));
    ASSERT_TRUE(ns::WriteEngineAbiMarker(recordDir, "abi"));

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
                                          ns::BuildCacheRecord{"digest", editorDylib.string(), "abi"}));

    const fs::path bundle = root / "Game.app";
    const fs::path contentRoot = GameEngine::ApplicationPaths::InstallContentRootFor(bundle / "Contents" / "MacOS");
    std::vector<std::string> errors;
    ASSERT_EQ(GameEngine::StageNativeUserScriptsForPackage(projectRoot, contentRoot, {"abi", {}, {}}, errors, false),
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

// ---------------------------------------------------------------------------
// Dev-cache engine-identity gate. A package module's build cache lives in the
// MACHINE-GLOBAL PackageCache, so the record a Player finds there may have been
// written by a different engine build entirely (another worktree). Loading such a
// DLL runs its static initializers against the wrong Engine.dll — a heap fault
// inside DLL_PROCESS_ATTACH, before any exported handshake can refuse it. So the
// gate has to run BEFORE the map, and that is what these tests assert.
//
// The return value alone cannot prove it: the DLL on disk is garbage, so a load
// ATTEMPT also returns false. The instrument is ImageMapBegin, which the manager
// fires immediately before LoadLibrary and nowhere else — zero begins means the
// image was never mapped. LoadModule has no earlier bail-out for a bad file, so a
// reached map always registers (the matching-identity case below is that positive
// control; without it a permanently-broken gate would look like a pass).
// ---------------------------------------------------------------------------
namespace
{
struct DevCacheProbe
{
    bool Loaded = false;
    int MapBegins = 0;
};

// Writes a dev-cache record (no engine_abi marker) naming a garbage DLL, then
// asks the manager to load it. `dllStem` keeps each case on its own path so the
// manager's already-mapped early-return can never mask a result.
DevCacheProbe ProbeDevCacheLoad(const fs::path& root, const std::string& dllStem,
                                const std::string& recordEngineBuildId)
{
    std::error_code ec;
    // Package-module dev layout.
    const fs::path buildDir = ns::NativeModuleCacheDir(root, ns::EngineBuildConfiguration()) / "build";
    fs::create_directories(buildDir, ec);
    const fs::path dll = buildDir / (dllStem + ".dll");
    WriteFileBytes(dll, "not-a-real-dll");
    // The editor's live cache records an ABSOLUTE path; mirror that exactly.
    EXPECT_TRUE(ns::WriteBuildCacheRecord(
        buildDir, ns::BuildCacheRecord{"dev", dll.generic_string(), "abi", recordEngineBuildId}));
    EXPECT_TRUE(ns::ReadEngineAbiMarker(buildDir).empty()) << "fixture must exercise the DEV branch";

    DevCacheProbe probe;
    ns::NativeScriptManager mgr;
    EXPECT_TRUE(mgr.Initialize(nullptr));
    ns::NativeScriptManager::ModuleImageObserver observer;
    observer.ImageMapBegin = [&probe] { ++probe.MapBegins; };
    observer.ImageMapEnd = [](std::uint64_t, std::uint64_t) {};
    mgr.SetModuleImageObserver(std::move(observer));
    probe.Loaded = mgr.LoadPrebuiltUserModule(root, dllStem);
    mgr.Shutdown();
    return probe;
}
} // namespace

TEST(NativeScriptManager, DevCacheRecordFromAnotherEngineBuildIsSkippedBeforeTheImageIsMapped)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_devcache_foreign";
    std::error_code ec;
    fs::remove_all(root, ec);

    const DevCacheProbe probe = ProbeDevCacheLoad(root, "ForeignEngine", "not-this-engines-build-id");
    EXPECT_FALSE(probe.Loaded);
    EXPECT_EQ(probe.MapBegins, 0) << "the stale DLL was mapped anyway — the crash this gate exists to stop";

    fs::remove_all(root, ec);
}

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
        ns::BuildCacheRecord{"dev", (otherBuildDir / "UserScripts.dll").generic_string(), "abi", "another-engine"}));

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
        ns::BuildCacheRecord{"dev", "", "abi", "another-engine"}));

    for (const fs::path& root : {emptyProject, recordWithoutDll})
        EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(WarningsOfAFailedPrebuiltLoad(root), kBuildConfigurationHint),
                  0u)
            << GameEngine::PathToUtf8(root);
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
        {
            EXPECT_NE(told.find("Open the project in a " + std::string(ns::EngineBuildConfiguration()) + " editor"),
                      std::string::npos)
                << "the line does not say how to build the scripts: " << told;
        }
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
        ns::BuildCacheRecord{"dev", (otherBuildDir / "UserScripts.dll").generic_string(), "abi", "another-engine"}));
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

TEST(NativeScriptManager, DevCacheRecordWithoutAnEngineIdentityIsSkippedBeforeTheImageIsMapped)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_devcache_unstamped";
    std::error_code ec;
    fs::remove_all(root, ec);

    // A record written before the identity line existed. Unknown is NOT trusted:
    // the slot is machine-global, so "unknown" is far likelier to be another
    // engine's build than this one's.
    const DevCacheProbe probe = ProbeDevCacheLoad(root, "UnstampedEngine", "");
    EXPECT_FALSE(probe.Loaded);
    EXPECT_EQ(probe.MapBegins, 0);

    fs::remove_all(root, ec);
}

TEST(NativeScriptManager, DevCacheRecordFromThisEngineBuildStillReachesTheLoad)
{
    const fs::path root = fs::temp_directory_path() / "ge_nsm_devcache_matching";
    std::error_code ec;
    fs::remove_all(root, ec);

    ASSERT_FALSE(ns::EngineBuildIdentity().empty())
        << "this platform must be able to identify its own engine image, or the gate is inert here";

    const DevCacheProbe probe = ProbeDevCacheLoad(root, "MatchingEngine", ns::EngineBuildIdentity());
    EXPECT_EQ(probe.MapBegins, 1) << "a module built by THIS engine must still be loaded";
    EXPECT_FALSE(probe.Loaded) << "the map is reached; it fails only because the fixture DLL is garbage";

    fs::remove_all(root, ec);
}

TEST(EngineBuildIdentity, IsStableWithinTheProcess)
{
    // Read off the running image, so every call must agree — the value is compared
    // against records written by earlier runs of the same binary.
    EXPECT_EQ(ns::EngineBuildIdentity(), ns::EngineBuildIdentity());
    EXPECT_FALSE(ns::EngineBuildIdentity().empty()) << "Windows always has the PE fallback inputs";
}

// ---------------------------------------------------------------------------
// C3: toolchain fingerprint handshake. LoadModule refuses a user DLL whose
// exported fingerprint differs from the host's in ANY field, with a diagnostic
// naming the field. The comparison is pure logic — tested here directly; the
// accept path is proven end-to-end by UserModuleBuildLoadTest (a really-built
// DLL exporting real values loads against this host).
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
    GE_ToolchainFingerprint local{};
    GE_FillToolchainFingerprint(&local);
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
// caught by the SEH guard, logged, and disabled for the session — the host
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
    const char* Name() const override { return "CountingUserSystem"; }
};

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
    const char* Name() const override { return "FaultingUserSystem"; }
    int Order() const override { return -1; } // runs before the healthy system
};
#endif
} // namespace

#ifdef _WIN32
TEST(NativeScriptCrashIsolation, HardFaultDisablesSystemAndHostSurvives)
{
    ns::ClearUserSystems();

    FaultingUserSystem faulty;
    CountingUserSystem healthy;
    ns::RegisterUserSystem(&faulty);  // index 0 — faults in OnUpdate
    ns::RegisterUserSystem(&healthy); // index 1 — must still run despite the fault before it

    GameEngine::ECS::World world;

    ns::TickUserSystems(world, 0.016f); // faulty hard-faults -> caught + disabled; healthy runs

    EXPECT_EQ(faulty.attempts, 1);
    EXPECT_EQ(healthy.updates, 1) << "a system after a faulting one must still tick";
    ASSERT_EQ(ns::GetUserSystems().size(), 2u);
    EXPECT_EQ(ns::GetUserSystems()[0].System, nullptr) << "faulting system must be disabled (slot nulled)";
    EXPECT_EQ(ns::GetUserSystems()[1].System, &healthy);

    ns::TickUserSystems(world, 0.016f); // faulty now skipped; healthy ticks again

    EXPECT_EQ(faulty.attempts, 1) << "disabled system must not be invoked again";
    EXPECT_EQ(healthy.updates, 2);

    ns::ClearUserSystems();
}
#endif

// All platforms: a healthy system ticks normally through the guard (no-fault path on
// Windows, plain passthrough elsewhere) across the full lifecycle.
TEST(NativeScriptCrashIsolation, HealthySystemTicksThroughGuard)
{
    ns::ClearUserSystems();

    CountingUserSystem healthy;
    ns::RegisterUserSystem(&healthy);

    GameEngine::ECS::World world;
    ns::StartUserSystems(world);
    ns::TickUserSystems(world, 0.016f);
    ns::TickUserSystems(world, 0.016f);
    ns::StopUserSystems(world);

    EXPECT_EQ(healthy.updates, 2);

    ns::ClearUserSystems();
}

// ---------------------------------------------------------------------------
// Per-module registration (P1 packages): registrations carry the module id the
// host set while the module's registrars ran, and the per-module clear drops
// ONLY that module's systems — reloading one package can't wipe the project
// module (or another package).
// ---------------------------------------------------------------------------
TEST(UserSystemRegistry, PerModuleClearDropsOnlyThatModulesSystems)
{
    ns::ClearUserSystems();

    CountingUserSystem projectSystem;
    CountingUserSystem packageSystem;

    ns::SetActiveRegistrationModule("UserScripts");
    ns::RegisterUserSystem(&projectSystem);
    ns::SetActiveRegistrationModule("OceanPack");
    ns::RegisterUserSystem(&packageSystem);
    ns::SetActiveRegistrationModule({});

    // Equal order and name: the module id decides.
    ASSERT_EQ(ns::GetUserSystems().size(), 2u);
    EXPECT_EQ(ns::GetUserSystems()[0].ModuleId, "OceanPack");
    EXPECT_EQ(ns::GetUserSystems()[1].ModuleId, "UserScripts");

    // Package reload: clear + re-register the package module only.
    ns::ClearUserSystems("OceanPack");
    ASSERT_EQ(ns::GetUserSystems().size(), 1u);
    EXPECT_EQ(ns::GetUserSystems()[0].System, &projectSystem) << "project module systems must survive";

    CountingUserSystem packageSystemV2;
    ns::SetActiveRegistrationModule("OceanPack");
    ns::RegisterUserSystem(&packageSystemV2);
    ns::SetActiveRegistrationModule({});

    GameEngine::ECS::World world;
    ns::TickUserSystems(world, 0.016f);
    EXPECT_EQ(projectSystem.updates, 1);
    EXPECT_EQ(packageSystemV2.updates, 1);
    EXPECT_EQ(packageSystem.updates, 0) << "the cleared registration must not tick";

    // And the symmetric direction: project reload leaves the package alone.
    ns::ClearUserSystems("UserScripts");
    ASSERT_EQ(ns::GetUserSystems().size(), 1u);
    EXPECT_EQ(ns::GetUserSystems()[0].System, &packageSystemV2);

    ns::ClearUserSystems();
}

// Registrations made without a bracket (no active module) land on the empty
// module id and are cleared by the empty-id per-module clear.
TEST(UserSystemRegistry, UnbracketedRegistrationsLandOnEmptyModuleId)
{
    ns::ClearUserSystems();

    CountingUserSystem loose;
    ns::RegisterUserSystem(&loose);
    ASSERT_EQ(ns::GetUserSystems().size(), 1u);
    EXPECT_TRUE(ns::GetUserSystems()[0].ModuleId.empty());

    ns::ClearUserSystems("");
    EXPECT_TRUE(ns::GetUserSystems().empty());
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

// A host with no engine-ABI digest (a dev Player probes with a config that carries none)
// still loads a marker-less prebuilt, whose own exported handshake is the gate, but cannot
// verify a marker and refuses the prebuilt that ships one.
TEST(PrebuiltModuleBinaries, LookupWithoutHostDigestRefusesOnlyMarkedPrebuilts)
{
    const GE_ToolchainFingerprint host = ns::HostToolchainFingerprint();
    const auto root = MakePrebuiltTempDir();
    const auto prebuilt = root / "Binaries";
    const auto platformDir = prebuilt / ns::PrebuiltPlatformDirName(host);
    const std::string dllName = ns::PrebuiltModuleFileName("WaterPack");
    WriteFileAt(platformDir / dllName, "fake-dll-bytes");

    auto lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", "");
    EXPECT_EQ(lookup.Dll, platformDir / dllName) << lookup.Reason;

    ASSERT_TRUE(ns::WriteEngineAbiMarker(platformDir, "abi123"));
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", "");
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("unavailable"), std::string::npos) << lookup.Reason;

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(PrebuiltModuleBinaries, LookupFindsMatchingDllAndHonorsMarker)
{
    const GE_ToolchainFingerprint host = ns::HostToolchainFingerprint();
    const auto root = MakePrebuiltTempDir();
    const auto prebuilt = root / "Binaries";
    const auto platformDir = prebuilt / ns::PrebuiltPlatformDirName(host);

#if defined(_WIN32)
    const char* dllName = "WaterPack.dll";
#elif defined(__APPLE__)
    const char* dllName = "WaterPack.dylib";
#else
    const char* dllName = "WaterPack.so";
#endif

    // Missing prebuilt root.
    auto lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", "abi123");
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("does not exist"), std::string::npos) << lookup.Reason;

    // Root exists but only a foreign toolchain dir: reason names what ships.
    WriteFileAt(prebuilt / "windows-x64-00000000" / "placeholder.txt", "");
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", "abi123");
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("windows-x64-00000000"), std::string::npos) << lookup.Reason;

    // Matching platform dir but no module DLL: CMake's own MODULE library name
    // (lib-prefixed .so on macOS and Linux) is not the probed name.
    WriteFileAt(platformDir / "unrelated.txt", "");
    WriteFileAt(platformDir / "libWaterPack.so", "");
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", "abi123");
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("'" + std::string(dllName) + "' missing"), std::string::npos)
        << lookup.Reason;

    // DLL present, no marker: usable (the DLL's own handshake is the final gate).
    WriteFileAt(platformDir / dllName, "fake-dll-bytes");
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", "abi123");
    EXPECT_EQ(lookup.Dll, platformDir / dllName);
    EXPECT_TRUE(lookup.Reason.empty()) << lookup.Reason;

    // Marker mismatch: refused with both digests named.
    ASSERT_TRUE(ns::WriteEngineAbiMarker(platformDir, "abi-other"));
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", "abi123");
    EXPECT_TRUE(lookup.Dll.empty());
    EXPECT_NE(lookup.Reason.find("abi-other"), std::string::npos) << lookup.Reason;
    EXPECT_NE(lookup.Reason.find("abi123"), std::string::npos) << lookup.Reason;

    // Marker match: usable.
    ASSERT_TRUE(ns::WriteEngineAbiMarker(platformDir, "abi123"));
    lookup = ns::FindPrebuiltModule(prebuilt, host, "WaterPack", "abi123");
    EXPECT_EQ(lookup.Dll, platformDir / dllName);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

// Play mode waits on builds of modules that ship with the game (PlayModeEntryGate), not on a batch
// of editor-only modules; a shipped module whose build failed is named, with its first error line.
TEST(NativeScriptManager, PlayWaitsOnShippedModuleBuildsAndReadsTheirFailure)
{
    const std::filesystem::path root = std::filesystem::temp_directory_path() /
        ("ge_nsm_shipped_pending_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    // Each block runs a real cmake configure and a failing build after up to 20 s of toolchain
    // detection; the two together took 143 s on a loaded machine. Each gets its own bound well
    // above that, which only stops a build that never completes.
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
// The argument after `flag` in `arguments`, or empty when `flag` is absent or last.
std::string ArgumentAfter(const std::vector<std::string>& arguments, std::string_view flag)
{
    const auto it = std::find(arguments.begin(), arguments.end(), flag);
    return it == arguments.end() || it + 1 == arguments.end() ? std::string{} : *(it + 1);
}

// Stands in for cmake while it lives. A configure succeeds. The build of `failingModule` fails with
// `failureOutput`; the build of another module of `modules` writes a file with the module's file
// name into a folder of the active folder and names it in the stamp, as the step after a link does.
class FakeCMakeBuilds
{
public:
    FakeCMakeBuilds(std::vector<ns::NativeBuildConfig> modules, std::string failingModule, std::string failureOutput)
        : m_Modules(std::move(modules)), m_FailingModule(std::move(failingModule)),
          m_FailureOutput(std::move(failureOutput))
    {
        ns::CMakeInvoker::SetProcessRunnerForTests(
            [this](const GameEngine::ProcessLaunch& launch, std::string& outOutput) { return Run(launch, outOutput); });
    }
    ~FakeCMakeBuilds() { ns::CMakeInvoker::SetProcessRunnerForTests({}); }
    FakeCMakeBuilds(const FakeCMakeBuilds&) = delete;
    FakeCMakeBuilds& operator=(const FakeCMakeBuilds&) = delete;

private:
    int Run(const GameEngine::ProcessLaunch& launch, std::string& outOutput) const
    {
        const std::string buildDir = ArgumentAfter(launch.Arguments, "--build");
        if (buildDir.empty())
            return 0; // the configure
        for (const ns::NativeBuildConfig& module : m_Modules)
        {
            if (!buildDir.starts_with(GameEngine::PathToUtf8(module.BuildDir)))
                continue;
            if (module.ModuleName == m_FailingModule)
            {
                outOutput += m_FailureOutput;
                return 1;
            }
            const fs::path copy = module.ActiveDir / "1a2b3c4d" / ns::PrebuiltModuleFileName(module.ModuleName);
            WriteFileInTree(copy, "a module image the test never maps");
            WriteFileInTree(module.ActiveDir / (module.ModuleName + ns::kModuleStampExtension),
                            (GameEngine::PathToUtf8(copy) + "\n").c_str());
            return 0;
        }
        ADD_FAILURE() << "a build of no module of the test: " << buildDir;
        return 1;
    }

    std::vector<ns::NativeBuildConfig> m_Modules;
    std::string m_FailingModule;
    std::string m_FailureOutput;
};

// A module named `name` with one source file under `root`/`name`, its build folders beside it.
ns::NativeBuildConfig MakeFakeBuildModule(const fs::path& root, const std::string& name)
{
    ns::NativeBuildConfig config;
    config.SourceDir = root / name / "Native";
    config.PackageRootDir = root / name;
    config.ProjectDir = root / name / "project";
    config.BuildDir = root / name / "build";
    config.ActiveDir = root / name / "active";
    config.ModuleName = name;
    WriteFileInTree(config.SourceDir / (name + ".cpp"), "int GeFakeBuildModuleProbe() { return 1; }\n");
    return config;
}

// A dependency on the module `config` through its Include folder, as package 'sim-core' gives it.
ns::NativeModuleDependency FakeDependencyOn(const ns::NativeBuildConfig& config)
{
    return ns::NativeModuleDependency{config.ModuleName, "sim-core", config.SourceDir, config.PackageRootDir,
                                      {config.SourceDir / "Include"}};
}

// Requests a rebuild and ticks `manager` until `results` holds `count` results. The deadline stops a
// batch that never completes; the toolchain detection before a batch can take 20 s.
void RebuildUntilResults(ns::NativeScriptManager& manager, const std::vector<ns::NativeBuildResult>& results,
                         std::size_t count)
{
    manager.RequestRebuild();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (results.size() < count && std::chrono::steady_clock::now() < deadline)
    {
        manager.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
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
                                                                   std::string& error)
{
    std::vector<GameEngine::ProcessLaunch> launches;
    ns::CMakeInvoker::SetProcessRunnerForTests([&launches](const GameEngine::ProcessLaunch& launch, std::string&) {
        launches.push_back(launch);
        return 0;
    });
    std::string output;
    ns::CMakeInvoker::ConfigureAndBuild(config, /*forceConfigure=*/true, output, error);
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
    // Stops a batch that never completes; the toolchain detection before it can take 20 s.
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

// Multiple abort-purge subscribers (EngineCore and EditorApplication) run in registration order
// before a refused module image unmaps, and resetting a subscription removes only that handler.
TEST(NativeScriptManager, MultipleAbortPurgeHandlersRunInOrderAndRespectSubscriptions)
{
    const fs::path probeLibrary(GE_NATIVE_ABORT_PROBE);
    ASSERT_TRUE(fs::exists(probeLibrary)) << probeLibrary.string();

    GameEngine::TestUtils::ScopedTempDir scratch(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_nsm_multi_purge"));
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        ns::NativeModuleCacheDir(scratch.Path(), ns::EngineBuildConfiguration()) / "build",
        ns::BuildCacheRecord{"test", probeLibrary.generic_string(), "", ns::EngineBuildIdentity()}));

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
