// Ship-safety C1: StageNativeUserScriptsForPackage stages the editor-built native
// user module into a packaged Windows/Linux game — DLL (+PDB) under NativeScripts/,
// and a RELATIVE record — and fails the BUILD (never silently skips) when the
// project has a native module that cannot be packaged correctly. Pure filesystem logic, tested against a fake project + staging dir;
// the Player-side consumption of this exact layout is covered by
// UserModuleBuildLoadTest's packaged-game section.

#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/NativeScriptStaging.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/EngineBuildIdentity.h"
#include "Types/PathUtils.h"

#include "../ScopedUnreadableFile.h"
#include "FakeModule.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
namespace ns = GameEngine::NativeScripting;
namespace nst = GameEngine::NativeScripting::Testing;
using GameEngine::NativeScriptStageOutcome;
using GameEngine::ShippedModuleNeeds;
using GameEngine::StageNativeUserScriptsForPackage;

namespace
{
// An export that ships this engine, with `packageDefinitions` for the module.
ShippedModuleNeeds NeedsOfThisEngine(std::vector<std::string> packageDefinitions = {})
{
    return ShippedModuleNeeds{ns::HostModuleMark(/*editorInterface=*/0u), std::move(packageDefinitions)};
}

void WriteBytes(const fs::path& path, std::string_view bytes)
{
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
}

std::string ReadBytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A configuration of the engine other than the one that runs this test.
std::string_view OtherConfiguration()
{
    return ns::EngineBuildConfiguration() == "Release" ? "DebugFast" : "Release";
}

// A project whose editor build loaded a module copy from a folder of its own, with its PDB
// beside it, recorded in the build cache.
struct StagingFixture
{
    fs::path Root;
    fs::path ContentRoot;
    std::vector<std::string> Errors;

    explicit StagingFixture(const char* name)
    {
        Root = fs::temp_directory_path() / name;
        std::error_code ec;
        fs::remove_all(Root, ec);
        ContentRoot = Root / "staged-game";
        fs::create_directories(ContentRoot, ec);
    }

    ~StagingFixture()
    {
        std::error_code ec;
        fs::remove_all(Root, ec);
    }

    // The module that the editor of `configuration` built, recorded in the cache of that configuration.
    fs::path WriteModuleOf(std::string_view configuration, std::string_view moduleBytes, bool withPdb = true)
    {
        const fs::path cache = ns::NativeModuleCacheDir(Root / ".Cache", configuration);
        const fs::path dll = cache / "active" / "1a2b3c4d" / "UserScripts_1a2b3c4d.dll";
        WriteBytes(dll, moduleBytes);
        if (withPdb)
            WriteBytes(dll.parent_path() / "UserScripts.pdb", "fake pdb bytes");
        EXPECT_TRUE(ns::WriteBuildCacheRecord(
            cache / "build", ns::BuildCacheRecord{"fulldigest", GameEngine::PathToUtf8(dll)}));
        return dll;
    }

    fs::path WriteModule(const GE_ModuleMark& mark = nst::MarkForThisEngine(), bool withPdb = true)
    {
        return WriteModuleOf(ns::EngineBuildConfiguration(), nst::FakeModule(mark), withPdb);
    }
};
} // namespace

// Two configurations of the engine build into one project in turn. The export of the configuration
// that runs stages the module of that configuration, not the module of the configuration that built last.
TEST(NativeScriptStaging, AnExportFindsTheBuildOfItsConfigurationAfterAnotherConfigurationBuilt)
{
    StagingFixture fx("ge_nss_two_configurations");
    const std::string ofThis = nst::FakeModule(nst::MarkForThisEngine(), "module of this configuration");
    fx.WriteModuleOf(ns::EngineBuildConfiguration(), ofThis);
    fx.WriteModuleOf(OtherConfiguration(), nst::FakeModule(nst::MarkForThisEngine(), "module of the other configuration"));

    ASSERT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, NeedsOfThisEngine(), fx.Errors, false),
              NativeScriptStageOutcome::Staged)
        << (fx.Errors.empty() ? "" : fx.Errors.front());
    EXPECT_EQ(ReadBytes(fx.ContentRoot / "NativeScripts" / "UserScripts.dll"), ofThis);
}

// The export names the project's native scripts among the modules it stages when the cache of the
// running configuration has their record, and only then: a build of another configuration is no
// module of this export.
TEST(NativeScriptStaging, TheExportNamesTheProjectScriptsByTheRecordOfTheRunningConfiguration)
{
    constexpr std::string_view kProjectScripts = "the project's native C++ user scripts";
    StagingFixture fx("ge_nss_describe");
    fx.WriteModuleOf(OtherConfiguration(), nst::FakeModule());
    EXPECT_EQ(GameEngine::BuildPipeline::DescribeStagedNativeModules(fx.Root, {}), "")
        << "a build of another configuration counts as a module of this export";

    fx.WriteModule();
    EXPECT_EQ(GameEngine::BuildPipeline::DescribeStagedNativeModules(fx.Root, {}), kProjectScripts);
}

TEST(NativeScriptStaging, ProjectWithoutNativeScriptsStagesNothing)
{
    StagingFixture fx("ge_nss_none");

    const auto outcome = StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, NeedsOfThisEngine(), fx.Errors, false);

    EXPECT_EQ(outcome, NativeScriptStageOutcome::NoScripts);
    EXPECT_TRUE(fx.Errors.empty());
    std::error_code ec;
    EXPECT_FALSE(fs::exists(fx.ContentRoot / "NativeScripts", ec)) << "nothing may be staged";
}

TEST(NativeScriptStaging, StagesDllPdbAndRelativeRecord)
{
    StagingFixture fx("ge_nss_happy");
    fx.WriteModule();

    const auto outcome = StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, NeedsOfThisEngine(), fx.Errors, true);

    ASSERT_EQ(outcome, NativeScriptStageOutcome::Staged) << (fx.Errors.empty() ? "" : fx.Errors.front());
    const fs::path dest = fx.ContentRoot / "NativeScripts";
    std::error_code ec;
    // The copy's hash suffix is stripped so the module ships under its plain
    // name — which is also the PDB name its debug directory embeds.
    EXPECT_TRUE(fs::exists(dest / "UserScripts.dll", ec));
    EXPECT_TRUE(fs::exists(dest / "UserScripts.pdb", ec));

    const auto record = ns::ReadBuildCacheRecord(dest);
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ(record->DllPath, "NativeScripts/UserScripts.dll") << "record must be game-root-relative";
}

// A later link wrote a PDB of its own, and its copy is not the one the record names: the export ships
// the PDB of the module that it ships.
TEST(NativeScriptStaging, TheExportTakesTheDebugDataOfTheModuleItShips)
{
    StagingFixture fx("ge_nss_own_pdb");
    const fs::path shipped = fx.WriteModule();
    WriteBytes(shipped.parent_path() / "UserScripts.pdb", "pdb of the shipped build");
    const fs::path cache = ns::NativeModuleCacheDir(fx.Root / ".Cache", ns::EngineBuildConfiguration());
    WriteBytes(cache / "build" / "ninja" / "out" / "UserScripts.pdb", "pdb of a later link");
    WriteBytes(cache / "active" / "5e5e5e5e" / "UserScripts.pdb", "pdb of a later link");

    ASSERT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, NeedsOfThisEngine(), fx.Errors, true),
              NativeScriptStageOutcome::Staged)
        << (fx.Errors.empty() ? "" : fx.Errors.front());
    EXPECT_EQ(ReadBytes(fx.ContentRoot / "NativeScripts" / "UserScripts.pdb"), "pdb of the shipped build");
}

TEST(NativeScriptStaging, MissingPdbStillStagesTheModule)
{
    StagingFixture fx("ge_nss_nopdb");
    fx.WriteModule(nst::MarkForThisEngine(), /*withPdb=*/false);

    const auto outcome = StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, NeedsOfThisEngine(), fx.Errors, false);

    EXPECT_EQ(outcome, NativeScriptStageOutcome::Staged);
    std::error_code ec;
    EXPECT_TRUE(fs::exists(fx.ContentRoot / "NativeScripts" / "UserScripts.dll", ec));
    EXPECT_FALSE(fs::exists(fx.ContentRoot / "NativeScripts" / "UserScripts.pdb", ec));
}

TEST(NativeScriptStaging, RecordedButMissingDllFailsTheBuild)
{
    StagingFixture fx("ge_nss_missingdll");
    const fs::path dll = fx.WriteModule();
    std::error_code ec;
    fs::remove(dll, ec);

    EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, NeedsOfThisEngine(), fx.Errors, false),
              NativeScriptStageOutcome::Failed);
    ASSERT_FALSE(fx.Errors.empty());
    EXPECT_NE(fx.Errors.front().find("missing on disk"), std::string::npos);
}

// The game would not load the module, so the export fails and says why.
TEST(NativeScriptStaging, AModuleThatDoesNotFitTheShippedEngineFailsTheBuild)
{
    const std::vector<std::string> packages = {"GE_PACKAGE_OCEAN_PACK"};
    ShippedModuleNeeds unknownEngine = NeedsOfThisEngine();
    unknownEngine.Engine.reset();
    const struct
    {
        const char* Name;
        std::string Module;
        ShippedModuleNeeds Needs;
        const char* Error;
    } cases[] = {
        {"another engine", nst::FakeModule(nst::MarkForAnotherEngine()), NeedsOfThisEngine(), "another engine version"},
        {"no mark", "fake module bytes", NeedsOfThisEngine(), "does not say for which engine version"},
        {"a package more", nst::FakeModule(), NeedsOfThisEngine(packages), "other packages were enabled"},
        {"a package less", nst::FakeModule(nst::MarkForThisEngine(packages)), NeedsOfThisEngine(), "other packages were enabled"},
        {"an SDK without its version", nst::FakeModule(), unknownEngine, "The SDK does not say its engine version"},
    };
    for (const auto& test : cases)
    {
        SCOPED_TRACE(test.Name);
        StagingFixture fx("ge_nss_does_not_fit");
        fx.WriteModuleOf(ns::EngineBuildConfiguration(), test.Module);
        EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, test.Needs, fx.Errors, false),
                  NativeScriptStageOutcome::Failed);
        ASSERT_FALSE(fx.Errors.empty());
        EXPECT_NE(fx.Errors.front().find(test.Error), std::string::npos) << fx.Errors.front();
        std::error_code ec;
        EXPECT_FALSE(fs::exists(fx.ContentRoot / "NativeScripts", ec)) << "the module is in the game";
    }
}

// The module can fit the game, so the export does not send the user to the editor for a new build.
TEST(NativeScriptStaging, AModuleThatAnotherProgramHoldsFailsTheBuildWithThatReason)
{
    StagingFixture fx("ge_nss_held");
    const GameEngine::TestUtils::ScopedUnreadableFile held(fx.WriteModule());
    if (!held.Holds())
        GTEST_SKIP() << "this user reads each file";
    EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, NeedsOfThisEngine(), fx.Errors, false),
              NativeScriptStageOutcome::Failed);
    ASSERT_EQ(fx.Errors.size(), 1u);
    EXPECT_NE(fx.Errors.front().find("cannot be read: another program has its file open"), std::string::npos)
        << fx.Errors.front();
    EXPECT_TRUE(fx.Errors.front().ends_with(", then package again")) << fx.Errors.front();
}

TEST(NativeScriptStaging, AModuleWithItsPackageDefinitionsIsStaged)
{
    const std::vector<std::string> packages = {"GE_PACKAGE_OCEAN_PACK", "GE_PACKAGE_WATER_CORE"};
    StagingFixture fx("ge_nss_packages");
    fx.WriteModule(nst::MarkForThisEngine(packages));
    EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, NeedsOfThisEngine(packages), fx.Errors, false),
              NativeScriptStageOutcome::Staged)
        << (fx.Errors.empty() ? "" : fx.Errors.front());
}

TEST(NativeScriptStaging, OmitsDebugSymbolsUnlessRequested)
{
    StagingFixture fx("ge_nss_no_symbols");
    fx.WriteModule();
    ASSERT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, NeedsOfThisEngine(), fx.Errors, false),
              NativeScriptStageOutcome::Staged);
    EXPECT_TRUE(fs::exists(fx.ContentRoot / "NativeScripts/UserScripts.dll"));
    EXPECT_FALSE(fs::exists(fx.ContentRoot / "NativeScripts/UserScripts.pdb"));
}

// Staging reads UTF-8 DllPath under a non-ASCII project tree and fails loudly on invalid UTF-8 bytes.
TEST(NativeScriptStaging, StagesModuleUnderNonAsciiUtf8ProjectPathAndRefusesInvalidUtf8Record)
{
    StagingFixture fx("ge_nss_utf8");
    const fs::path nonAsciiSegment = GameEngine::PathFromUtf8("\xCE\xA9\xD7\x90\xE6\xBC\xA2");
    const fs::path projectRoot = fx.Root / nonAsciiSegment / "Project";
    const fs::path contentRoot = fx.Root / nonAsciiSegment / "StagedGame";
    const fs::path cache = ns::NativeModuleCacheDir(projectRoot / ".Cache", ns::EngineBuildConfiguration());
    const std::string moduleStem = "UserScripts_\xCE\xA9";
    const fs::path dll = cache / "active" / "1a2b3c4d" / GameEngine::PathFromUtf8(moduleStem + "_1a2b3c4d.dll");
    const std::string module = nst::FakeModule(nst::MarkForThisEngine(), "utf8 module bytes");
    WriteBytes(dll, module);
    WriteBytes(dll.parent_path() / GameEngine::PathFromUtf8(moduleStem + ".pdb"), "utf8 pdb bytes");
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        cache / "build", ns::BuildCacheRecord{"fulldigest", GameEngine::PathToUtf8(dll)}));

    ASSERT_EQ(StageNativeUserScriptsForPackage(projectRoot, contentRoot, NeedsOfThisEngine(), fx.Errors, true),
              NativeScriptStageOutcome::Staged)
        << (fx.Errors.empty() ? "" : fx.Errors.front());
    EXPECT_EQ(ReadBytes(contentRoot / "NativeScripts" / GameEngine::PathFromUtf8(moduleStem + ".dll")),
              module);
    EXPECT_EQ(ReadBytes(contentRoot / "NativeScripts" / GameEngine::PathFromUtf8(moduleStem + ".pdb")),
              "utf8 pdb bytes");
    const std::optional<ns::BuildCacheRecord> staged = ns::ReadBuildCacheRecord(contentRoot / "NativeScripts");
    ASSERT_TRUE(staged.has_value());
    EXPECT_EQ(staged->DllPath, "NativeScripts/" + moduleStem + ".dll");

    const fs::path badProjectRoot = fx.Root / "BadUtf8Project";
    const fs::path badBuildDir =
        ns::NativeModuleCacheDir(badProjectRoot / ".Cache", ns::EngineBuildConfiguration()) / "build";
    ASSERT_TRUE(ns::WriteBuildCacheRecord(
        badBuildDir, ns::BuildCacheRecord{"fulldigest", "/bad/\xE9/UserScripts.dll"}));
    std::vector<std::string> badErrors;
    EXPECT_EQ(StageNativeUserScriptsForPackage(badProjectRoot, contentRoot, NeedsOfThisEngine(), badErrors, false),
              NativeScriptStageOutcome::Failed);
    ASSERT_FALSE(badErrors.empty());
    EXPECT_NE(badErrors.front().find("invalid UTF-8"), std::string::npos) << badErrors.front();
}
