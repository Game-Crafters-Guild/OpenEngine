#pragma once

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Core/Engine.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace GameEngine::EditorTesting
{

/// Mounts `root` in the process's engine as the asset source `alias`, with no scan and no file watcher, so that a scene
/// in it is a scene in the assets of a project. UnmountAssetSource ends it.
inline void MountAssetSource(std::string_view alias, const std::filesystem::path& root)
{
    AssetSourceDesc source;
    source.Alias = std::string(alias);
    source.Root = root;
    source.RequiresScan = false;
    source.RegisterFileWatcher = false;
    EXPECT_TRUE(EngineCore::GetInstance().GetAssetManager().RegisterSource(source)) << root;
}

/// Unmounts the asset source `alias` from the process's engine and waits until it is gone, so that no later update
/// writes the source's database again. A suite that mounts a source calls it in TearDownTestSuite, before it removes
/// the source's folder. Does nothing when `alias` is not mounted.
inline void UnmountAssetSource(std::string_view alias)
{
    constexpr std::chrono::seconds kTimeout{20};
    constexpr std::chrono::milliseconds kPollInterval{1};
    EngineCore& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return;
    AssetManager& assets = engine.GetAssetManager();
    // Shared with the completion, which can run after a wait that timed out.
    const auto unmounted = std::make_shared<std::atomic<bool>>(false);
    if (!assets.BeginUnregisterSource(alias, [unmounted](bool) { *unmounted = true; }))
        return;
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (!*unmounted && std::chrono::steady_clock::now() < deadline)
    {
        assets.Update();
        std::this_thread::sleep_for(kPollInterval);
    }
    EXPECT_TRUE(*unmounted) << "the asset source " << alias << " did not unmount in " << kTimeout.count() << " s";
}

/// A suite that runs on the process's one editor engine: SetUpTestSuite starts it when nothing has started it yet,
/// also when the suite runs first in its process. The engine then runs for every later suite, and
/// EngineShutdownEnvironment stops it at exit. A derived SetUpTestSuite calls this one first.
class SharedEditorEngineTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
            return;
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        ASSERT_TRUE(engine.Initialize(config));
    }
};

} // namespace GameEngine::EditorTesting
