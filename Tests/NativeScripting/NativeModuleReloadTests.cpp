// What an engine object keeps of a user module when a reload replaces the module: the range of the image, the questions
// that the manager asks about it, and the callables and job results that point into it. ReloadedModuleProbe.cpp stands
// in for the module. Each load gets its own copy of the file, as each build of the editor does.
#include "Components/Name.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "NativeScripting/BuildCacheRecord.h"
#include "NativeScripting/EngineBuildIdentity.h"
#include "NativeScripting/NativeScriptManager.h"
#include "NativeScripting/UserModuleHandle.h"
#include "Scene/SceneIO.h"
#include "Scripting/ScriptsConfig.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Button.h"
#include "UI/UIEvents.h"

#include "../TestTempDir.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <dlfcn.h>
#endif

namespace
{
namespace fs = std::filesystem;
namespace ns = GameEngine::NativeScripting;
using namespace GameEngine;

constexpr const char* kModuleId = "ReloadedModuleProbe";

struct ImageRange
{
    std::uint64_t Base = 0;
    std::uint64_t Size = 0;

    bool Contains(const void* address) const
    {
        const auto value = reinterpret_cast<std::uint64_t>(address);
        return value >= Base && value < Base + Size;
    }
    bool operator==(const ImageRange&) const = default;
};

int s_HostStatic = 0;

// Copies the probe to `root`/`build` and loads the copy as the next generation of kModuleId.
bool LoadBuild(ns::NativeScriptManager& manager, const fs::path& root, const char* probe, const char* build)
{
    const fs::path copy = root / build / fs::path(probe).filename();
    std::error_code error;
    fs::create_directories(copy.parent_path(), error);
    fs::copy_file(probe, copy, fs::copy_options::overwrite_existing, error);
    return !error &&
           ns::WriteBuildCacheRecord(ns::NativeModuleCacheDir(root, ns::EngineBuildConfiguration()) / "build",
                                     ns::BuildCacheRecord{build, PathToUtf8(copy)}) &&
           manager.LoadPrebuiltUserModule(root, kModuleId);
}

void PressMouse(Button& button)
{
    UIEvent event{};
    event.Id = kEventMouseDown;
    event.Target = &button;
    event.CurrentTarget = &button;
    button.DispatchEvent(event);
}

void RequireInChild(bool condition, const char* message)
{
    if (condition)
        return;
    std::fprintf(stderr, "%s\n", message);
    std::fflush(stderr);
    std::_Exit(1);
}

// EngineCore with the module observer that the editor and the Player use, without C# and without rendering.
ns::NativeScriptManager& StartEngine(const fs::path& root)
{
    const fs::path workspace = root / "Workspace";
    std::error_code error;
    fs::create_directories(workspace, error);
    ApplicationConfig config{};
    config.WorkspaceDirectory = PathToUtf8(workspace);
    config.AssetDirectory = "Assets";
    ScriptsConfig scripts{};
    scripts.disableClr = true;
    scripts.enableHotReload = false;
    scripts.enableAutoProjectGeneration = false;
    EngineCore& engine = EngineCore::GetInstance();
    engine.SetScriptsConfig(scripts);
    RequireInChild(engine.Initialize(config), "EngineCore did not initialize");
    return *engine.GetNativeScriptManager();
}

template <class Function>
Function ExportOf(const fs::path& root, const char* probe, const char* build, const char* name)
{
    // The module is mapped, so this handle only adds a reference to it.
    const ns::UserModuleHandle handle(root / build / fs::path(probe).filename());
    const auto function = handle.GetFunction<Function>(name);
    RequireInChild(function != nullptr, name);
    return function;
}

// A button of the engine keeps the handler of the first build. The user edits the module, the second build loads, and
// the button gets a press.
void PressAButtonOfTheReplacedModule(const fs::path& root, const char* probe)
{
    ns::NativeScriptManager& manager = StartEngine(root);
    RequireInChild(LoadBuild(manager, root, probe, "first"), "the first build did not load");
    int clicks = 0;
    {
        Button button;
        ExportOf<void (*)(Button*, int*)>(root, probe, "first", "GE_ReloadProbe_HandleMouseDown")(&button, &clicks);
        PressMouse(button);
        RequireInChild(clicks == 1, "the handler of the first build did not run");
        RequireInChild(LoadBuild(manager, root, probe, "second"), "the second build did not load");
        RequireInChild(manager.LoadedModuleImageCount() == 1u, "the first build stayed loaded");
        PressMouse(button);
        RequireInChild(clicks == 1, "the handler of the replaced build ran");
    }
    EngineCore::GetInstance().Shutdown();
    std::_Exit(0);
}

// The job pool of the engine keeps a result of the first build. The user edits the module, the second build loads, and
// the user quits.
void QuitAfterAJobOfTheReplacedModule(const fs::path& root, const char* probe)
{
    ns::NativeScriptManager& manager = StartEngine(root);
    RequireInChild(LoadBuild(manager, root, probe, "first"), "the first build did not load");
    JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
    using LeaveJobResult = void (*)(JobSystem::WorkStealingThreadPool*);
    ExportOf<LeaveJobResult>(root, probe, "first", "GE_ReloadProbe_LeaveJobResult")(&pool);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (pool.GetPendingTasksApprox() != 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    RequireInChild(LoadBuild(manager, root, probe, "second"), "the second build did not load");
    RequireInChild(manager.LoadedModuleImageCount() == 1u, "the first build stayed loaded");
    EngineCore::GetInstance().Shutdown();
    std::_Exit(0);
}

class NativeModuleReload : public testing::Test
{
  protected:
    TestUtils::ScopedTempDir m_Scratch{TestUtils::MakeUniqueTempDirectory("ge_module_reload")};
};
using NativeModuleReloadDeathTest = NativeModuleReload;
} // namespace

TEST_F(NativeModuleReload, TheRangeOfAModuleHoldsItsCodeAndItsData)
{
    for (const char* probe : {GE_RELOADED_MODULE_PROBE, GE_RELOADED_MODULE_THREAD_LOCAL_PROBE})
    {
        SCOPED_TRACE(probe);
        const ns::UserModuleHandle handle(probe);
        ASSERT_TRUE(handle.IsValid()) << handle.LastError();
        const ImageRange range{handle.ImageBase(), handle.ImageSize()};
        const auto staticOf = handle.GetFunction<const int* (*)()>("GE_ReloadProbe_Static");
        ASSERT_NE(staticOf, nullptr);
        EXPECT_TRUE(range.Contains(reinterpret_cast<const void*>(staticOf)));
        EXPECT_TRUE(range.Contains(staticOf()));
        EXPECT_FALSE(range.Contains(&s_HostStatic));
#if !defined(_WIN32)
        // The system loader finds the same image at the last byte of the range, and not after it.
        Dl_info info{};
        ASSERT_NE(::dladdr(reinterpret_cast<const void*>(range.Base + range.Size - 1u), &info), 0);
        EXPECT_EQ(reinterpret_cast<std::uint64_t>(info.dli_fbase), range.Base);
        EXPECT_TRUE(::dladdr(reinterpret_cast<const void*>(range.Base + range.Size), &info) == 0 ||
                    reinterpret_cast<std::uint64_t>(info.dli_fbase) != range.Base);
#endif
    }
    EXPECT_EQ(ns::UserModuleHandle().ImageSize(), 0u);
}

TEST_F(NativeModuleReload, TheObserverGetsTheRangeOfTheReplacedImage)
{
    std::vector<ImageRange> mapped;
    std::vector<ImageRange> unmapping;
    std::vector<ImageRange> asked;
    std::vector<std::uint64_t> unmapped;
    std::string pins = "1 pin of the test";
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    manager.SetModuleQuiesceCheck([](std::string_view, std::uint64_t) { return std::string(); });
    ns::NativeScriptManager::ModuleImageObserver observer;
    observer.ImageMapEnd = [&](std::uint64_t base, std::uint64_t size) { mapped.push_back({base, size}); };
    observer.ImageUnmapping = [&](std::uint64_t base, std::uint64_t size) { unmapping.push_back({base, size}); };
    observer.DescribeImagePins = [&](std::uint64_t base, std::uint64_t size)
    {
        asked.push_back({base, size});
        return pins;
    };
    observer.ImageUnmapped = [&](std::uint64_t base) { unmapped.push_back(base); };
    manager.SetModuleImageObserver(std::move(observer));

    ASSERT_TRUE(LoadBuild(manager, m_Scratch.Path(), GE_RELOADED_MODULE_PROBE, "first"));
    ASSERT_TRUE(LoadBuild(manager, m_Scratch.Path(), GE_RELOADED_MODULE_PROBE, "second"));
    ASSERT_EQ(mapped.size(), 2u);
    EXPECT_NE(mapped[0].Size, 0u);
    EXPECT_EQ(unmapping, std::vector{mapped[0]});
    EXPECT_EQ(asked, std::vector{mapped[0]});
    EXPECT_TRUE(unmapped.empty()) << "a pinned image was unloaded";
    EXPECT_EQ(manager.LoadedModuleImageCount(), 2u);

    pins.clear();
    ASSERT_TRUE(LoadBuild(manager, m_Scratch.Path(), GE_RELOADED_MODULE_PROBE, "third"));
    EXPECT_EQ(unmapped, (std::vector{mapped[0].Base, mapped[1].Base}));
    EXPECT_EQ(manager.LoadedModuleImageCount(), 1u);
    manager.Shutdown();
}

TEST_F(NativeModuleReload, AModuleWithoutARangeIsNamedInTheLog)
{
    std::vector<std::string> warnings;
    TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    ASSERT_TRUE(LoadBuild(manager, m_Scratch.Path(), GE_RELOADED_MODULE_PROBE, "with-range"));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "address range"), 0u);

#if defined(GE_NATIVE_HIDDEN_MARK_PROBE)
    // Off Windows the base comes from the exported mark. This probe has its mark in the file and does not export it.
    EXPECT_FALSE(LoadBuild(manager, m_Scratch.Path(), GE_NATIVE_HIDDEN_MARK_PROBE, "without-range"));
    Logger::Log::Flush();
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "module 'ReloadedModuleProbe': the address range"), 1u);
#endif
    manager.Shutdown();
}

// The names of the components in a scene come from the entry of each registered component. Nothing removes the entries
// of the refused module here, as EngineCore does, so one is left when the image is gone.
TEST_F(NativeModuleReload, ASceneIsSavedAndLoadedAfterAModuleIsUnloaded)
{
    ns::NativeScriptManager manager;
    ASSERT_TRUE(manager.Initialize(nullptr));
    ASSERT_FALSE(LoadBuild(manager, m_Scratch.Path(), GE_NATIVE_ABORT_PROBE, "refused"));
    ASSERT_EQ(manager.LoadedModuleImageCount(), 0u);

    const fs::path scene = m_Scratch.Path() / "AfterUnload.scene";
    ECS::World world;
    world.AddComponentImmediate(world.CreateEntity(), Components::Name("Crate"));
    const auto written = Scene::WriteSceneFile(world, scene);
    ASSERT_TRUE(written) << written.Error->message;
    ECS::World loaded;
    const auto read = Scene::ReadSceneInto(loaded, scene);
    ASSERT_TRUE(read) << read.Error->message;
    std::vector<std::string> names;
    loaded.Query<ECS::Read<Components::Name>>().Each([&names](ECS::EntityHandle, const Components::Name& name)
                                                     { names.emplace_back(name.View()); });
    EXPECT_EQ(names, std::vector<std::string>{"Crate"});
    manager.Shutdown();
}

TEST_F(NativeModuleReloadDeathTest, AButtonDoesNotCallTheReplacedModule)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    for (const char* probe : {GE_RELOADED_MODULE_PROBE, GE_RELOADED_MODULE_THREAD_LOCAL_PROBE})
    {
        SCOPED_TRACE(probe);
        EXPECT_EXIT(PressAButtonOfTheReplacedModule(m_Scratch.Path(), probe), testing::ExitedWithCode(0), "");
    }
}

TEST_F(NativeModuleReloadDeathTest, TheEngineShutsDownAfterAJobOfTheReplacedModule)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(QuitAfterAJobOfTheReplacedModule(m_Scratch.Path(), GE_RELOADED_MODULE_PROBE),
                testing::ExitedWithCode(0), "");
}
