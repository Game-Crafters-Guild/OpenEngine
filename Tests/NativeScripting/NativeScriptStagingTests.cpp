// Ship-safety C1: StageNativeUserScriptsForPackage stages the editor-built native
// user module into a packaged Windows/Linux game — DLL (+PDB) under NativeScripts/,
// a RELATIVE record, and the engine_abi marker — and fails the BUILD (never
// silently skips) when the project has a native module that cannot be packaged
// correctly. Pure filesystem logic, tested against a fake project + staging dir;
// the Player-side consumption of this exact layout is covered by
// UserModuleBuildLoadTest's packaged-game section.

#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/NativeScriptStaging.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/EngineBuildIdentity.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
namespace ns = GameEngine::NativeScripting;
using GameEngine::EngineAbiDigestSet;
using GameEngine::NativeScriptStageOutcome;
using GameEngine::StageNativeUserScriptsForPackage;

namespace
{
constexpr const char* kEngineAbi = "1111222233334444";

// The single-digest shape most tests exercise (no package defines in play).
EngineAbiDigestSet Digests(const char* current)
{
    return EngineAbiDigestSet{current, current, ""};
}

void WriteBytes(const fs::path& path, const char* bytes)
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
    fs::path WriteModuleOf(std::string_view configuration, const char* abiDigest, const char* moduleBytes,
                           bool withPdb = true)
    {
        const fs::path cache = ns::NativeModuleCacheDir(Root / ".Cache", configuration);
        const fs::path dll = cache / "active" / "1a2b3c4d" / "UserScripts_1a2b3c4d.dll";
        WriteBytes(dll, moduleBytes);
        if (withPdb)
            WriteBytes(dll.parent_path() / "UserScripts.pdb", "fake pdb bytes");
        EXPECT_TRUE(ns::WriteBuildCacheRecord(
            cache / "build", ns::BuildCacheRecord{"fulldigest", dll.generic_string(), abiDigest}));
        return dll;
    }

    fs::path WriteModule(const char* abiDigest, bool withPdb = true)
    {
        return WriteModuleOf(ns::EngineBuildConfiguration(), abiDigest, "fake module bytes", withPdb);
    }
};
} // namespace

// Two configurations of the engine build into one project in turn. The export of the configuration
// that runs stages the module of that configuration, not the module of the configuration that built last.
TEST(NativeScriptStaging, AnExportFindsTheBuildOfItsConfigurationAfterAnotherConfigurationBuilt)
{
    StagingFixture fx("ge_nss_two_configurations");
    fx.WriteModuleOf(ns::EngineBuildConfiguration(), kEngineAbi, "module of this configuration");
    fx.WriteModuleOf(OtherConfiguration(), "5555666677778888", "module of the other configuration");

    ASSERT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(kEngineAbi), fx.Errors, false),
              NativeScriptStageOutcome::Staged)
        << (fx.Errors.empty() ? "" : fx.Errors.front());
    EXPECT_EQ(ReadBytes(fx.ContentRoot / "NativeScripts" / "UserScripts.dll"), "module of this configuration");
}

// The export names the project's native scripts among the modules it stages when the cache of the
// running configuration has their record, and only then: a build of another configuration is no
// module of this export.
TEST(NativeScriptStaging, TheExportNamesTheProjectScriptsByTheRecordOfTheRunningConfiguration)
{
    constexpr std::string_view kProjectScripts = "the project's native C++ user scripts";
    StagingFixture fx("ge_nss_describe");
    fx.WriteModuleOf(OtherConfiguration(), kEngineAbi, "module of the other configuration");
    EXPECT_EQ(GameEngine::BuildPipeline::DescribeStagedNativeModules(fx.Root, {}), "")
        << "a build of another configuration counts as a module of this export";

    fx.WriteModule(kEngineAbi);
    EXPECT_EQ(GameEngine::BuildPipeline::DescribeStagedNativeModules(fx.Root, {}), kProjectScripts);
}

TEST(NativeScriptStaging, ProjectWithoutNativeScriptsStagesNothing)
{
    StagingFixture fx("ge_nss_none");

    const auto outcome = StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(kEngineAbi), fx.Errors, false);

    EXPECT_EQ(outcome, NativeScriptStageOutcome::NoScripts);
    EXPECT_TRUE(fx.Errors.empty());
    std::error_code ec;
    EXPECT_FALSE(fs::exists(fx.ContentRoot / "NativeScripts", ec)) << "nothing may be staged";
}

TEST(NativeScriptStaging, StagesDllPdbRelativeRecordAndEngineAbiMarker)
{
    StagingFixture fx("ge_nss_happy");
    fx.WriteModule(kEngineAbi);

    const auto outcome = StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(kEngineAbi), fx.Errors, true);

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
    EXPECT_EQ(record->AbiDigest, kEngineAbi);
    EXPECT_EQ(ns::ReadEngineAbiMarker(dest), kEngineAbi);
}

// A later link wrote a PDB of its own, and its copy is not the one the record names: the export ships
// the PDB of the module that it ships.
TEST(NativeScriptStaging, TheExportTakesTheDebugDataOfTheModuleItShips)
{
    StagingFixture fx("ge_nss_own_pdb");
    const fs::path shipped = fx.WriteModule(kEngineAbi);
    WriteBytes(shipped.parent_path() / "UserScripts.pdb", "pdb of the shipped build");
    const fs::path cache = ns::NativeModuleCacheDir(fx.Root / ".Cache", ns::EngineBuildConfiguration());
    WriteBytes(cache / "build" / "ninja" / "out" / "UserScripts.pdb", "pdb of a later link");
    WriteBytes(cache / "active" / "5e5e5e5e" / "UserScripts.pdb", "pdb of a later link");

    ASSERT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(kEngineAbi), fx.Errors, true),
              NativeScriptStageOutcome::Staged)
        << (fx.Errors.empty() ? "" : fx.Errors.front());
    EXPECT_EQ(ReadBytes(fx.ContentRoot / "NativeScripts" / "UserScripts.pdb"), "pdb of the shipped build");
}

TEST(NativeScriptStaging, MissingPdbStillStagesTheModule)
{
    StagingFixture fx("ge_nss_nopdb");
    fx.WriteModule(kEngineAbi, /*withPdb=*/false);

    const auto outcome = StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(kEngineAbi), fx.Errors, false);

    EXPECT_EQ(outcome, NativeScriptStageOutcome::Staged);
    std::error_code ec;
    EXPECT_TRUE(fs::exists(fx.ContentRoot / "NativeScripts" / "UserScripts.dll", ec));
    EXPECT_FALSE(fs::exists(fx.ContentRoot / "NativeScripts" / "UserScripts.pdb", ec));
}

TEST(NativeScriptStaging, RecordedButMissingDllFailsTheBuild)
{
    StagingFixture fx("ge_nss_missingdll");
    const fs::path dll = fx.WriteModule(kEngineAbi);
    std::error_code ec;
    fs::remove(dll, ec);

    EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(kEngineAbi), fx.Errors, false),
              NativeScriptStageOutcome::Failed);
    ASSERT_FALSE(fx.Errors.empty());
    EXPECT_NE(fx.Errors.front().find("missing on disk"), std::string::npos);
}

TEST(NativeScriptStaging, StaleEngineAbiFailsTheBuild)
{
    StagingFixture fx("ge_nss_stale");
    fx.WriteModule("aaaabbbbccccdddd"); // built against some other engine

    EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(kEngineAbi), fx.Errors, false),
              NativeScriptStageOutcome::Failed);
    ASSERT_FALSE(fx.Errors.empty());
    EXPECT_NE(fx.Errors.front().find("stale"), std::string::npos);
    std::error_code ec;
    EXPECT_FALSE(fs::exists(fx.ContentRoot / "NativeScripts", ec)) << "a stale module must not be staged";
}

TEST(NativeScriptStaging, RecordWithoutAbiDigestFailsTheBuild)
{
    StagingFixture fx("ge_nss_noabi");
    fx.WriteModule("");

    EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(kEngineAbi), fx.Errors, false),
              NativeScriptStageOutcome::Failed);
    ASSERT_FALSE(fx.Errors.empty());
}

TEST(NativeScriptStaging, UnknownCurrentEngineAbiFailsTheBuildWhenScriptsExist)
{
    StagingFixture fx("ge_nss_unknownengine");
    fx.WriteModule(kEngineAbi);

    EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(""), fx.Errors, false),
              NativeScriptStageOutcome::Failed);
    ASSERT_FALSE(fx.Errors.empty());
}

TEST(NativeScriptStaging, RecordMatchingDisabledPackageDefinesAttributesThePackageSet)
{
    // The record was stamped while a now-disabled package's defines were active:
    // the CURRENT digest (defines dropped) mismatches, but the enabled+disabled
    // variant matches — the gate must say "package set changed", not "stale".
    StagingFixture fx("ge_nss_defines_disabled");
    fx.WriteModule("digest-with-pkg-defines");

    const EngineAbiDigestSet digests{kEngineAbi, kEngineAbi, "digest-with-pkg-defines"};
    EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, digests, fx.Errors, false),
              NativeScriptStageOutcome::Failed);
    ASSERT_FALSE(fx.Errors.empty());
    EXPECT_NE(fx.Errors.front().find("now-DISABLED package"), std::string::npos);
    EXPECT_EQ(fx.Errors.front().find("stale relative to this engine"), std::string::npos);
}

TEST(NativeScriptStaging, RecordMatchingNoDefinesDigestAttributesTheNewPackageDefines)
{
    // The record predates the current package defines (a package was enabled
    // since the build): CURRENT (with defines) mismatches, the no-defines
    // variant matches — attributed to the package set, not the engine.
    StagingFixture fx("ge_nss_defines_added");
    fx.WriteModule("digest-no-defines");

    const EngineAbiDigestSet digests{"digest-with-new-defines", "digest-no-defines", ""};
    EXPECT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, digests, fx.Errors, false),
              NativeScriptStageOutcome::Failed);
    ASSERT_FALSE(fx.Errors.empty());
    EXPECT_NE(fx.Errors.front().find("before the current package defines"), std::string::npos);
    EXPECT_EQ(fx.Errors.front().find("stale relative to this engine"), std::string::npos);
}

TEST(NativeScriptStaging, OmitsDebugSymbolsUnlessRequested)
{
    StagingFixture fx("ge_nss_no_symbols");
    fx.WriteModule(kEngineAbi);
    ASSERT_EQ(StageNativeUserScriptsForPackage(fx.Root, fx.ContentRoot, Digests(kEngineAbi), fx.Errors, false),
              NativeScriptStageOutcome::Staged);
    EXPECT_TRUE(fs::exists(fx.ContentRoot / "NativeScripts/UserScripts.dll"));
    EXPECT_FALSE(fs::exists(fx.ContentRoot / "NativeScripts/UserScripts.pdb"));
}
