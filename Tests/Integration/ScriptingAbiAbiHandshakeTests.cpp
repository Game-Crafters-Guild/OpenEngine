#include "ManagedFixturePaths.h"
#include <gtest/gtest.h>
#include <filesystem>
#include <string>
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Scripting/CoreCLRHost.h"
#include "Scripting/ECSABI.h"
#include "Scripting/PathResolver.h"
#include "Scripting/ScriptingABI.h"

using namespace std;
namespace fs = std::filesystem;

static fs::path FindFirstExisting(std::initializer_list<fs::path> candidates)
{
    for (const auto& candidate : candidates) {
        if (fs::exists(candidate)) return candidate;
    }
    return {};
}

TEST(ScriptingAbi_Abi, AbiVersion_CurrentMatchesHeader)
{
    uint32_t v = GE_ScriptingGetAbiVersion();
    EXPECT_EQ(v, GE_ABI_VERSION_CURRENT);
}

TEST(ScriptingAbi_Abi, GetInterface_FailsOnMajorMismatch)
{
    const uint32_t bad = GE_ABI_VERSION_ENCODE(GE_ABI_VERSION_MAJOR(GE_ABI_VERSION_CURRENT) + 1u, 0u);
    const void* table = nullptr;
    uint32_t size = 0;
    GE_Result r = GE_GetInterface(bad, &table, &size);
    EXPECT_EQ(r, GE_Result_Fail);
    EXPECT_EQ(table, nullptr);
    EXPECT_EQ(size, 0u);
}

// A managed side of ECS ABI major 2 reads GE_ECS_Transform as 16 floats: the engine refuses its table.
TEST(ScriptingAbi_Abi, EcsGetInterface_RefusesAManagedSideOfMajor2)
{
    const void* table = nullptr;
    uint32_t size = 0;
    EXPECT_EQ(GE_ECS_GetInterface(GE_ECS_ABI_VERSION_ENCODE(2u, 5u), &table, &size), GE_Result_NotFound);
    EXPECT_EQ(table, nullptr);
    EXPECT_EQ(size, 0u);
}

// A managed side of ECS ABI major 3 holds the 64-bit entity or the double-position transform, never both:
// the engine refuses its table.
TEST(ScriptingAbi_Abi, EcsGetInterface_RefusesAManagedSideOfMajor3)
{
    const void* table = nullptr;
    uint32_t size = 0;
    EXPECT_EQ(GE_ECS_GetInterface(GE_ECS_ABI_VERSION_ENCODE(3u, 0u), &table, &size), GE_Result_NotFound);
    EXPECT_EQ(table, nullptr);
    EXPECT_EQ(size, 0u);
}

// WorldHandle.SetName and GetName through the table: GetName reports the full length, and a short buffer
// takes the first outCap - 1 bytes and a terminating zero.
TEST(ScriptingAbi_Abi, EcsTable_GetNameReturnsTheNameSetNameWrote)
{
    const void* table = nullptr;
    uint32_t size = 0;
    ASSERT_EQ(GE_ECS_GetInterface(GE_ECS_ABI_VERSION_CURRENT, &table, &size), GE_Result_Ok);
    const auto& ecs = *static_cast<const GE_ECS_Interface_v4*>(table);
    GameEngine::ECS::World world;
    const auto handle = static_cast<GE_Handle>(reinterpret_cast<uintptr_t>(&world));
    const GE_ECS_Entity entity = world.CreateEntity().Bits();
    const std::string name = "Lookout Tower";
    ASSERT_EQ(ecs.SetName(handle, entity, name.data(), static_cast<uint32_t>(name.size())), GE_Result_Ok);

    char full[64] = {};
    uint32_t length = 0;
    ASSERT_EQ(ecs.GetName(handle, entity, full, sizeof(full), &length), GE_Result_Ok);
    EXPECT_EQ(length, name.size());
    EXPECT_EQ(std::string(full), name);

    char shortBuffer[8] = {'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x'};
    ASSERT_EQ(ecs.GetName(handle, entity, shortBuffer, sizeof(shortBuffer), &length), GE_Result_Ok);
    EXPECT_EQ(length, name.size());
    EXPECT_EQ(std::string(shortBuffer), name.substr(0, sizeof(shortBuffer) - 1));
}

TEST(ScriptingAbi_Abi, EcsGetInterface_RefusesAnAssemblyOfThe32BitEntity)
{
    // ECS interface 2.5 is the last one that carries an entity as 32 bits.
    const uint32_t entity32 = GE_ECS_ABI_VERSION_ENCODE(2u, 5u);
    const void* table = nullptr;
    uint32_t size = 0;
    EXPECT_EQ(GE_ECS_GetInterface(entity32, &table, &size), GE_Result_NotFound);
    EXPECT_EQ(table, nullptr);
    EXPECT_EQ(size, 0u);
}

TEST(ScriptingAbi_Abi, CoreBridgeInitialize_ReportsManagedAbiMismatch)
{
    // CoreBridge.Initialize runs once per CoreCLRHost (InitializeCoreBridge is idempotent) and the
    // engine's host has run it by the time this test executes whenever a scripts assembly exists,
    // so the handshake is driven on a host of its own, sharing the process-wide runtime.
    using GameEngine::Tests::ScriptAssembliesDir;
    using GameEngine::Tests::StagedBinDir;
    fs::path coreBridge = FindFirstExisting({
        GameEngine::TestPaths::ExecutableDirectory() / "GameEngine.CoreBridge.dll",
        StagedBinDir() / "GameEngine.CoreBridge.dll",
        ScriptAssembliesDir() / "GameEngine.CoreBridge.dll"
    });
    if (coreBridge.empty()) {
        GTEST_SKIP() << "CoreBridge.dll not found; skipping managed ABI mismatch test";
    }

    fs::path runtimeConfig = GameEngine::ScriptingPaths::ResolveScriptsRuntimeConfig();
    if (runtimeConfig.empty()) {
        runtimeConfig = FindFirstExisting({
            GameEngine::TestPaths::ExecutableDirectory() / "GameEngine.CoreBridge.runtimeconfig.json",
            StagedBinDir() / "GameEngine.CoreBridge.runtimeconfig.json",
            ScriptAssembliesDir() / "GameEngine.CoreBridge.runtimeconfig.json"
        });
    }
    if (runtimeConfig.empty()) {
        GTEST_SKIP() << "No runtimeconfig.json staged; skipping managed ABI mismatch test";
    }

    GameEngine::CoreCLRHost host;
    ASSERT_TRUE(host.Initialize(runtimeConfig));
    host.SetHostSwitches(GE_HostSwitch_ForceAbiMismatch);

    // The managed handshake reports -3; the host records it and refuses to treat the bridge as initialized.
    EXPECT_FALSE(host.InitializeCoreBridge(coreBridge));
    EXPECT_EQ(host.GetLastCoreBridgeInitResult(), -3);

    host.SetHostSwitches(0);
    host.Shutdown();
}
