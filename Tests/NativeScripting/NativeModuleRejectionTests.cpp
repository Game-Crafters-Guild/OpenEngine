#include "Core/EngineLoggerBridge.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "EngineLogCapture.h"
#include "Events/Event.h"
#include "Logger/CallbackSink.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/NativeScriptManager.h"
#include "NativeScripting/NativeScriptingABI.h"
#include "NativeScripting/PrebuiltModuleBinaries.h"
#include "NativeScripting/ToolchainFingerprint.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>
#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
namespace ns = GameEngine::NativeScripting;
namespace fs = std::filesystem;

// The refusals before the load are in NativeScriptManagerTests, on each system. These are the ones after it.
TEST(NativeModuleRejection, AFailedRegistrationReportsBeforeCleanupAndNotifiesAfterDetach)
{
    constexpr std::string_view kError = "GE_UserModule_Register_v1 returned 17";
    wchar_t exePath[MAX_PATH]{};
    ASSERT_NE(::GetModuleFileNameW(nullptr, exePath, MAX_PATH), 0u);
    const auto dll = fs::path(exePath).parent_path() / "RejectedModuleProbe.dll";
    ASSERT_TRUE(fs::exists(dll));
    const auto root = fs::temp_directory_path() /
        ("ge_rejection_" + std::to_string(::GetCurrentProcessId()));
    ASSERT_TRUE(ns::WriteBuildCacheRecord(ns::NativeModuleCacheDir(root, ns::EngineBuildConfiguration()) / "build",
        ns::BuildCacheRecord{"test", GameEngine::PathToUtf8(dll)}));

    Logger::Log::RedirectToSharedState(GameEngine::GetEngineLoggerState());
    Logger::Log::Initialize({});
    auto messages = std::make_shared<std::vector<std::string>>();
    auto sink = std::make_unique<Logger::CallbackSink>();
    sink->RegisterCallback([messages](const Logger::LogMessage& msg) {
        messages->push_back(msg.Message);
    });
    Logger::Log::AddSink(std::move(sink));

    int detachCount = 0;
    int purgeCount = 0;
    int unmappingCount = 0;
    int unmappedCount = 0;
    HMODULE mapped = nullptr;
    ns::NativeScriptManager manager;
    ns::NativeScriptManager::ModuleImageObserver observer;
    observer.ImageMapEnd = [&](std::uint64_t base, std::uint64_t) {
        mapped = reinterpret_cast<HMODULE>(base);
        ASSERT_NE(mapped, nullptr);
        const auto configure = reinterpret_cast<void (*)(int*)>(
            ::GetProcAddress(mapped, "GE_RejectionProbe_Configure"));
        ASSERT_NE(configure, nullptr);
        configure(&detachCount);
    };
    const GameEngine::EventSubscription purgeSubscription = manager.AddModuleRegistrationPurgeHandler(
        [&](std::string_view moduleId, std::uint64_t generation) {
        ++purgeCount;
        EXPECT_EQ(moduleId, "RejectionProbe");
        EXPECT_EQ(generation, 1u);
        EXPECT_EQ(detachCount, 0);
        // Drain while still mapped. This proves the rejection was enqueued
        // before the first externally supplied cleanup callback was invoked.
        Logger::Log::Flush();
        EXPECT_TRUE(std::any_of(messages->begin(), messages->end(), [&](const auto& message) {
            return message.find(kError) != std::string::npos;
        }));
        const auto calls = reinterpret_cast<int (*)()>(
            ::GetProcAddress(mapped, "GE_RejectionProbe_RegisterCalls"));
        ASSERT_NE(calls, nullptr);
        EXPECT_EQ(calls(), 1);
    });
    observer.ImageUnmapping = [&](std::uint64_t base, std::uint64_t) {
        ++unmappingCount;
        EXPECT_EQ(reinterpret_cast<HMODULE>(base), mapped);
        EXPECT_EQ(purgeCount, 1);
        EXPECT_EQ(detachCount, 0);
    };
    observer.ImageUnmapped = [&](std::uint64_t base) {
        ++unmappedCount;
        EXPECT_EQ(unmappingCount, 1);
        EXPECT_EQ(detachCount, 1) << "the notification preceded DLL static destruction";
        HMODULE owner = nullptr;
        EXPECT_FALSE(::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                         reinterpret_cast<LPCWSTR>(base), &owner));
    };
    manager.SetModuleImageObserver(std::move(observer));

    EXPECT_FALSE(manager.LoadPrebuiltUserModule(root, "RejectionProbe"));
    EXPECT_EQ(manager.LoadedModuleImageCount(), 0u);
    EXPECT_EQ(purgeCount, 1);
    EXPECT_EQ(unmappingCount, 1);
    EXPECT_EQ(unmappedCount, 1);
    EXPECT_EQ(detachCount, 1);
    Logger::Log::Flush();
    Logger::Log::ClearSinks();
    std::error_code ec;
    fs::remove_all(root, ec);
}

// What the engine did with a module of the folder of this program whose start code registers `component` and then fails.
struct FailedStart
{
    int PurgeCount = 0;
    std::vector<std::string> Errors;
};

fs::path ProbeFile(const char* name)
{
    wchar_t exePath[MAX_PATH]{};
    ::GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    return fs::path(exePath).parent_path() / name;
}

// `load` loads the module `dll` through the manager that it gets.
template <class Load>
FailedStart LoadAModuleThatFails(const fs::path& dll, const char* component, Load&& load)
{
    namespace ge = GameEngine::ECS;
    FailedStart outcome;
    ns::NativeScriptManager manager;
    const GameEngine::EventSubscription purge = manager.AddModuleRegistrationPurgeHandler(
        [&](std::string_view moduleId, std::uint64_t generation) {
            ++outcome.PurgeCount;
            EXPECT_NE(::GetModuleHandleW(dll.c_str()), nullptr) << "the code of the module is gone";
            EXPECT_NE(ge::ComponentFieldRegistry::FindByName(component), 0u);
            ge::ComponentRegistry::PurgeModuleComponents(moduleId, generation);
            ge::ComponentFieldRegistry::PurgeModuleFieldTables(moduleId, generation);
            ge::ComponentFactory::PurgeModuleTypes(moduleId, generation);
        });
    GameEngine::TestLog::ScopedEngineLogCapture capture(&outcome.Errors, Logger::LogLevel::Error);
    load(manager);
    Logger::Log::Flush();
    EXPECT_EQ(manager.LoadedModuleImageCount(), 0u);
    std::thread([] {}).join(); // Windows tells the module of the new thread
    return outcome;
}

// Loads `dll` as an exported game loads the module of the project.
FailedStart LoadAsAGameDoes(const fs::path& dll, const char* moduleName, const char* component)
{
    const GameEngine::TestUtils::ScopedTempDir root(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_failed_start"));
    EXPECT_TRUE(ns::WriteBuildCacheRecord(
        ns::NativeModuleCacheDir(root.Path(), ns::EngineBuildConfiguration()) / "build",
        ns::BuildCacheRecord{"test", GameEngine::PathToUtf8(dll)}));
    return LoadAModuleThatFails(dll, component, [&](ns::NativeScriptManager& manager) {
        EXPECT_FALSE(manager.LoadPrebuiltUserModule(root.Path(), moduleName));
    });
}

constexpr const char* kPointersIntoTheModule =
    "the registries still point into the module, so the checks below can end the process";

// The start code of the module registers a component and then writes through a null pointer. The engine takes the
// component back while the code of the module is still in the process, and says what the user repairs.
TEST(NativeModuleRejection, AModuleWhoseStartFailsLeavesNoComponentBehind)
{
    const FailedStart start =
        LoadAsAGameDoes(ProbeFile("FailedStartModuleProbe.dll"), "FailedStartProbe", "FailedStartFirst");
    ASSERT_EQ(start.PurgeCount, 1) << kPointersIntoTheModule;
    for (const char* component : {"FailedStartFirst", "FailedStartSecond"})
        EXPECT_EQ(GameEngine::ECS::ComponentFieldRegistry::FindByName(component), 0u) << component;
    const auto isTheReason = [](const std::string& line) {
        return line.find("the native module 'FailedStartProbe' does not load: its start code failed with an access "
                         "violation, such as a use of a null pointer (0xc0000005)") != std::string::npos &&
               line.ends_with("Repair that code in the project, then export the game again.");
    };
    EXPECT_EQ(std::ranges::count_if(start.Errors, isTheReason), 1);
}

// The module has a DllMain of its own, which the entry point of the SDK still calls.
TEST(NativeModuleRejection, AModuleWhoseDllMainRefusesTheLoadLeavesNoComponentBehind)
{
    const FailedStart start =
        LoadAsAGameDoes(ProbeFile("RefusedStartModuleProbe.dll"), "RefusedStartProbe", "RefusedStartFirst");
    ASSERT_EQ(start.PurgeCount, 1) << kPointersIntoTheModule;
    EXPECT_EQ(GameEngine::ECS::ComponentFieldRegistry::FindByName("RefusedStartFirst"), 0u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                  start.Errors, "the native module 'RefusedStartProbe' does not load: its DllMain refused the load. "
                                "Repair that code in the project, then export the game again."),
              1u);
}

// A package ships the module without its sources, so the user repairs nothing in it.
TEST(NativeModuleRejection, AFinishedModuleWhoseStartFailsSaysThatThePackageHasNoSources)
{
    const GameEngine::TestUtils::ScopedTempDir root(GameEngine::TestUtils::MakeUniqueTempDirectory("ge_failed_pack"));
    ns::NativeBuildConfig config;
    config.ModuleName = "FailedPack";
    config.PackageName = "failed-pack";
    config.PrebuiltDir = root.Path() / "Binaries";
    const fs::path dll = config.PrebuiltDir / ns::PrebuiltPlatformDirName(ns::HostToolchainFingerprint()) /
                         ns::PrebuiltModuleFileName(config.ModuleName);
    fs::create_directories(dll.parent_path());
    fs::copy_file(ProbeFile("FailedStartModuleProbe.dll"), dll);

    std::string error;
    const FailedStart start = LoadAModuleThatFails(dll, "FailedStartFirst", [&](ns::NativeScriptManager& manager) {
        manager.SetPackageModuleConfigs({config});
        error = manager.BuildAndLoad(config).Error;
    });
    ::FreeLibrary(::GetModuleHandleW(dll.c_str())); // the engine leaves it in the process, which holds the file
    ASSERT_EQ(start.PurgeCount, 1) << kPointersIntoTheModule;
    EXPECT_TRUE(error.ends_with("Start code is each constructor of a component or of a global object. The package has no "
                                "sources. Get a new version of it, or ask its author to build it again with this "
                                "engine."))
        << error;
}
}
