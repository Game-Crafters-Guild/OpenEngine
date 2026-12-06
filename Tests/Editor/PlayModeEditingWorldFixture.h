// The fixture of the play-mode tests on a scene open for editing. A suite saves a scene with one entity that has a
// Transform and the suite's component, in a temporary folder that can also hold one asset of an asset source. Each
// test opens a copy of that scene in the editing world of a play-mode manager in Edit, with a new rendering loop.

#pragma once

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "EditorChangeNotifications.h"
#include "PlayMode/PlayModeManager.h"
#include "Scene/SceneDocumentManager.h"
#include "TestTempDir.h"
#include "UndoRedo/UndoRedoService.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

namespace GameEngine::Editor::PlayModeEditingWorldTesting
{

constexpr float32 kFrameSeconds = 1.0f;
constexpr auto kLoadWatchdog = std::chrono::seconds(10);
constexpr auto kPollInterval = std::chrono::milliseconds(10);

// The system manager of the engine's rendering loop, which the play-mode manager switches.
inline ECS::SystemManager& FrameSystems()
{
    return *EngineCore::GetInstance().GetRenderingLoop()->GetSystemManager();
}

// True when the frame's system pass runs the engine's frame system `system` now (SystemManager::RunsNow at the slot
// of its schedule name): it is enabled, and a system that runs only in Play runs only while the manager runs them.
inline bool RunsNow(const ECS::ISystem& system)
{
    const ECS::SystemManager& systems = FrameSystems();
    for (size_t slot = 0; slot < systems.GetSequentialSystemCount(); ++slot)
    {
        const char* name = systems.GetSequentialSystemName(slot);
        if (name && std::string_view(name) == system.GetName())
            return systems.RunsNow(slot);
    }
    return false;
}

// Runs the engine's frame system `system` once when the frame's system pass would run it.
inline void RunOneFrame(ECS::ISystem& system, ECS::World& world)
{
    if (RunsNow(system))
        system.Update(world, kFrameSeconds);
}

// The x position of the entity with the suite's component, or no value when the world has no such entity. A lookup
// each time, because the restore at Stop can give the entity a new handle.
template <typename TComponent>
std::optional<float64> EntityXWith(ECS::World& world)
{
    std::optional<float64> x;
    world.Query<ECS::Read<TComponent>, ECS::Read<Components::Transform>>().Each(
        [&x](const TComponent&, const Components::Transform& transform)
        {
            x = transform.GetPosition().X;
        });
    return x;
}

// The first line of a scene file that starts with the property name, or empty when the file has none.
inline std::string PropertyLine(const std::filesystem::path& scenePath, std::string_view property)
{
    std::ifstream in(scenePath);
    std::string line;
    while (std::getline(in, line))
    {
        if (line.rfind(property, 0) == 0)
            return line;
    }
    return {};
}

class PlayModeEditingWorldFixture : public ::testing::Test
{
  protected:
    // Starts the engine once and makes the suite's new temporary folder. The suite has no asset until it calls
    // AddSuiteAsset.
    static void StartEngine(std::string_view folderPrefix)
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        s_SourceAlias.clear();
        s_AssetGuid = GUID::Null();
        s_Asset = nullptr;
        s_Root = TestUtils::MakeUniqueTempDirectory(folderPrefix);
    }

    // Starts the engine, registers an asset source over the suite's new temporary folder, and writes and loads the
    // suite's asset there, so the first frame meets a loaded asset.
    static void AddSuiteAsset(std::string_view sourceAlias, std::string_view folderPrefix,
                              const std::filesystem::path& fileName, std::string_view text)
    {
        StartEngine(folderPrefix);
        if (HasFatalFailure())
            return;
        EngineCore& engine = EngineCore::GetInstance();
        s_SourceAlias = sourceAlias;
        AssetSourceDesc source{};
        source.Alias = s_SourceAlias;
        source.Root = s_Root;
        source.RequiresScan = false;
        source.RegisterFileWatcher = false;
        AssetManager& assets = engine.GetAssetManager();
        ASSERT_TRUE(assets.RegisterSource(source));

        const std::filesystem::path assetPath = s_Root / fileName;
        std::ofstream(assetPath, std::ios::binary) << text;
        ASSERT_TRUE(assets.GetRegistry().RegisterAsset(assetPath));
        s_AssetGuid = assets.GetRegistry().GetAssetGUID(assetPath);
        ASSERT_FALSE(s_AssetGuid.IsNull());
        AssetFuture load = assets.LoadAssetAsync(s_AssetGuid, AssetLoadPriority::High);
        const auto deadline = std::chrono::steady_clock::now() + kLoadWatchdog;
        while (load.wait_for(kPollInterval) != std::future_status::ready &&
               std::chrono::steady_clock::now() < deadline)
            assets.Update();
        ASSERT_EQ(load.wait_for(std::chrono::milliseconds(0)), std::future_status::ready)
            << "the asset did not load: " << fileName;
        s_Asset = load.get();
        ASSERT_NE(s_Asset, nullptr);
    }

    // Saves the authored scene: one entity with the Transform, at the origin by default, and the suite's component.
    template <typename TComponent>
    static void SaveAuthoredScene(const TComponent& component, const Components::Transform& transform = {})
    {
        ECS::World authored;
        const ECS::EntityHandle entity = authored.CreateEntity();
        authored.AddComponentImmediate(entity, transform);
        authored.AddComponentImmediate(entity, component);
        authored.ProcessCommands();
        SceneDocumentManager writer;
        writer.SetWorld(&authored);
        s_AuthoredScene = s_Root / "Authored.scene";
        ASSERT_TRUE(writer.SaveAs(s_AuthoredScene));
    }

    static void TearDownTestSuite()
    {
        s_Asset = nullptr;
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        auto removed = MakeShared<bool>(false);
        if (assets.BeginUnregisterSource(s_SourceAlias, [removed](bool) { *removed = true; }))
        {
            const auto deadline = std::chrono::steady_clock::now() + kLoadWatchdog;
            while (!*removed && std::chrono::steady_clock::now() < deadline)
            {
                assets.Update();
                std::this_thread::sleep_for(kPollInterval);
            }
        }
        std::error_code error;
        std::filesystem::remove_all(s_Root, error);
    }

    // Opens a copy of the authored scene for this test, starts a new rendering loop, and applies the edit-mode
    // switches of the play-mode manager.
    void SetUp() override
    {
        const std::string name = ::testing::UnitTest::GetInstance()->current_test_info()->name();
        m_Scene = s_Root / (name + ".scene");
        std::filesystem::copy_file(s_AuthoredScene, m_Scene, std::filesystem::copy_options::overwrite_existing);
        m_Document.SetWorld(&m_World);
        ASSERT_TRUE(m_Document.OpenSceneReplace(m_Scene));

        ASSERT_TRUE(EngineCore::GetInstance().EnableRenderingLoop(nullptr));
        m_PlayMode.SetUndoRedo(&m_History);
        m_PlayMode.SetChangeNotifications(&m_Notifications);
        m_PlayMode.SetWorld(&m_World);
        m_PlayMode.ApplyEditModeSystemGating();
        ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    }

    // Runs after a failed ASSERT too, so the next test gets a new rendering loop.
    void TearDown() override { EngineCore::GetInstance().DisableRenderingLoop(); }

    // The suites share these values. One suite runs at a time, and its SetUpTestSuite sets them.
    inline static std::string s_SourceAlias;
    inline static std::filesystem::path s_Root;
    inline static GUID s_AssetGuid;
    // Keeps the suite's asset loaded until the suite ends.
    inline static SharedPtr<Asset> s_Asset;
    inline static std::filesystem::path s_AuthoredScene;

    std::filesystem::path m_Scene;
    ECS::World m_World;
    SceneDocumentManager m_Document;
    EditorChangeNotifications m_Notifications;
    UndoRedoService m_History;
    PlayModeManager m_PlayMode;
};

} // namespace GameEngine::Editor::PlayModeEditingWorldTesting
