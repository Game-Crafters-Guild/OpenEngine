#include "Assets/ShaderProgramAsset.h"
#include "Core/Engine.h"
#include "NewerAssetTable.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/ShaderCache/ShaderStageRecord.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
namespace fs = std::filesystem;
namespace
{
std::vector<uint8_t> HostLoader([[maybe_unused]] const char* name) { return {1, 2, 3, 4}; }
fs::path HostResolver(const fs::path& name) { return fs::path("host-shaders") / name; }
std::string HostRebuild(const std::string& name) { return "host rebuild " + name; }

struct HookSnapshot
{
    Rendering::Utils::ShaderFileLoaderFunc Loader = Rendering::Utils::GetShaderFileLoader();
    Rendering::Utils::ShaderPathResolverFunc Resolver = Rendering::Utils::GetShaderPathResolver();
    Rendering::ShaderPackageRebuildActionFunc Rebuild = Rendering::GetShaderPackageRebuildAction();
    ShaderCacheRoots Cache = ShaderProgramAsset::GetShaderCacheRoots();

    void ExpectCurrent() const
    {
        EXPECT_EQ(Rendering::Utils::GetShaderFileLoader(), Loader);
        EXPECT_EQ(Rendering::Utils::GetShaderPathResolver(), Resolver);
        EXPECT_EQ(Rendering::GetShaderPackageRebuildAction(), Rebuild);
        EXPECT_EQ(ShaderProgramAsset::GetShaderCacheRoots(), Cache);
    }
    void Restore() const
    {
        Rendering::Utils::SetShaderFileLoader(Loader);
        Rendering::Utils::SetShaderPathResolver(Resolver);
        Rendering::SetShaderPackageRebuildAction(Rebuild);
        ShaderProgramAsset::SetShaderCacheRoots(Cache);
    }
};

class EngineShaderHookLifetimeTest : public testing::Test
{
protected:
    void SetUp() override
    {
        fs::create_directories(Temporary.Path() / "Assets");
        Config.WorkspaceDirectory = Temporary.Path().string();
        Config.AssetDirectory = (Temporary.Path() / "Assets").string();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        Engine.SetScriptsConfig(scripts);
        Rendering::Utils::SetShaderFileLoader(&HostLoader);
        Rendering::Utils::SetShaderPathResolver(&HostResolver);
        Rendering::SetShaderPackageRebuildAction(&HostRebuild);
        ShaderProgramAsset::SetShaderCacheRoots({{Temporary.Path() / "HostBundle"}, Temporary.Path() / "HostCache"});
    }
    void TearDown() override
    {
        Engine.Shutdown();
        Previous.Restore(); // This fixture owns the host callbacks it installed.
        fs::current_path(PreviousDirectory);
    }
    HookSnapshot Previous;
    fs::path PreviousDirectory = fs::current_path();
    TestUtils::ScopedTempDir Temporary{TestUtils::MakeUniqueTempDirectory("shader-hook-lifetime")};
    EngineCore Engine;
    ApplicationConfig Config;
};
}

TEST_F(EngineShaderHookLifetimeTest, ShutdownRestoresAllFourHostValues)
{
    const HookSnapshot host;
    ASSERT_TRUE(Engine.Initialize(Config));
    EXPECT_NE(Rendering::Utils::GetShaderFileLoader(), host.Loader);
    EXPECT_NE(Rendering::Utils::GetShaderPathResolver(), host.Resolver);
    EXPECT_NE(Rendering::GetShaderPackageRebuildAction(), host.Rebuild);
    EXPECT_NE(ShaderProgramAsset::GetShaderCacheRoots(), host.Cache);
    Engine.Shutdown();
    host.ExpectCurrent();
}

TEST_F(EngineShaderHookLifetimeTest, RepeatedInitializeAndShutdownPreserveTheCapturedHost)
{
    const HookSnapshot host;
    ASSERT_TRUE(Engine.Initialize(Config));
    ASSERT_TRUE(Engine.Initialize(Config));
    Engine.Shutdown();
    host.ExpectCurrent();
    ShaderProgramAsset::SetShaderCacheRoots({{}, Temporary.Path() / "NextHostCache"});
    const HookSnapshot afterShutdown;
    Engine.Shutdown();
    afterShutdown.ExpectCurrent();
}

TEST_F(EngineShaderHookLifetimeTest, EachLifetimeCapturesItsOwnHostIncludingNullCallbacks)
{
    const HookSnapshot first;
    ASSERT_TRUE(Engine.Initialize(Config));
    Engine.Shutdown();
    first.ExpectCurrent();
    Rendering::Utils::SetShaderFileLoader(nullptr);
    Rendering::Utils::SetShaderPathResolver(nullptr);
    Rendering::SetShaderPackageRebuildAction(nullptr);
    ShaderProgramAsset::SetShaderCacheRoots({});
    const HookSnapshot second;
    ASSERT_TRUE(Engine.Initialize(Config));
    Engine.Shutdown();
    second.ExpectCurrent();
}

namespace
{
// The stage record of a run on the project at @p workspaceRoot. Only a Mac exports to Mac, so only a Mac records.
fs::path StageRecordOnThisHost([[maybe_unused]] const fs::path& workspaceRoot)
{
#if defined(__APPLE__)
    return Rendering::ShaderStageRecordFile(workspaceRoot);
#else
    return {};
#endif
}
} // namespace

// An editor that opens another project records the stage inputs in the new workspace, where an
// export of that project reads them.
TEST_F(EngineShaderHookLifetimeTest, WorkspaceSwitchMovesTheStageRecord)
{
    ASSERT_TRUE(Engine.Initialize(Config));
    const fs::path first = Engine.GetWorkspaceRoot();
    EXPECT_EQ(Rendering::GetPrecompiledShaderFiles().StageRecord, StageRecordOnThisHost(first));
    fs::create_directories(Temporary.Path() / "Other" / "Assets");
    Engine.SetWorkspaceRoot(Temporary.Path() / "Other");
    ASSERT_NE(Engine.GetWorkspaceRoot(), first);
    EXPECT_EQ(Rendering::GetPrecompiledShaderFiles().StageRecord, StageRecordOnThisHost(Engine.GetWorkspaceRoot()));
}

// No export reads the stages of a run without a project: the editor's staging workspace, or a test
// in the executable's folder (the build output).
TEST_F(EngineShaderHookLifetimeTest, ARunWithoutAProjectRecordsNoStages)
{
    Config.WorkspaceDirectoryIsFallback = true;
    ASSERT_TRUE(Engine.Initialize(Config));
    EXPECT_TRUE(Rendering::GetPrecompiledShaderFiles().StageRecord.empty()) << "staging workspace";
    Engine.Shutdown();

    Config.WorkspaceDirectoryIsFallback = false;
    Config.WorkspaceDirectory = ".";
    ASSERT_TRUE(Engine.Initialize(Config));
    EXPECT_TRUE(Rendering::GetPrecompiledShaderFiles().StageRecord.empty()) << "the executable's folder";
}

// Each editor of a computer starts in the staging workspace. An asset table there that a newer editor wrote does not
// stop an older one and stays as it is. In a project, such a table stops the start.
TEST_F(EngineShaderHookLifetimeTest, ATableOfANewerEngineStopsTheStartOfAProjectOnly)
{
    const fs::path table = Temporary.Path() / kDefaultAssetDatabaseFile;
    const std::string text =
        TestUtils::AssetTableFormatLine(AssetDatabase::AssetStore_TextJsonl::kFormatVersion + 1) + "\n";
    std::ofstream(table, std::ios::binary) << text;
    std::ofstream(Temporary.Path() / "Assets" / "Rock.png") << "rock";
    const auto readTable = [&table]
    {
        std::ifstream in(table, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };

    Config.WorkspaceDirectoryIsFallback = true;
    ASSERT_TRUE(Engine.Initialize(Config));
    Engine.Shutdown();
    EXPECT_EQ(readTable(), text);

    Config.WorkspaceDirectoryIsFallback = false;
    EXPECT_FALSE(Engine.Initialize(Config));
    EXPECT_EQ(readTable(), text);
}
