// A model that the asset manager loads by its path, as a web page loads a file it fetched, feeds the DDGI
// software lane: every submesh row that the model registers resolves its CPU geometry in the scene sweep. A row
// that does not resolve is reported once with its key and the reason.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "Engine/Build/PackagedGameLayout.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/RenderServices.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"

#include "EngineLogCapture.h"
#include "StagedTestPaths.h"
#include "TestDeviceHelper.h"
#include "TestTempDir.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace GameEngine;
namespace fs = std::filesystem;

// Seconds of service time per tick: longer than the structural idle gate, so one tick sweeps and rebuilds.
constexpr float kSettledTickSeconds = 1.0f;
// Seconds of one frame at 60 Hz: shorter than the structural idle gate, so a structural change waits at the gate.
constexpr float kFrameTickSeconds = 1.0f / 60.0f;

class DDGISceneServiceModelLoadTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Workspace = TestUtils::MakeUniqueTempDirectory("ge-ddgi-model-load");
        fs::create_directories(m_Workspace / "Assets");
        m_PreviousDirectory = fs::current_path();
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        m_Device->Shutdown();
        m_Device.reset();
        EngineCore::GetInstance().Shutdown();
        if (!m_PreviousDirectory.empty())
            fs::current_path(m_PreviousDirectory);
        std::error_code error;
        fs::remove_all(m_Workspace, error);
    }

    // Starts the engine on the workspace and mounts the sources as the web module does (WebLibraryApplication::Start).
    void StartEngine()
    {
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = m_Workspace.string();
        config.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(config));
        m_Services = std::make_unique<Engine::Renderer::RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
        if (const auto editorSource =
                BuildPlayerEditorSourceDesc(engine.GetResolvedAssetRoot(), engine.GetResolvedAssetRoot()))
            ASSERT_TRUE(engine.GetAssetManager().RegisterSource(*editorSource));
    }

    // Stores Fox.glb under the asset root and loads it by its relative path, as UrlAssetLoads does with a fetched
    // file; creates the model with the handle's GUID, adds one instance per mesh row and sweeps the DDGI scene.
    void ExpectEveryMeshRowTraced()
    {
        ECS::World world;
        GUID guid;
        std::shared_ptr<ModelAsset> model;
        LoadFoxIntoScene(world, guid, model);
        ASSERT_NE(model, nullptr);
        Engine::Renderer::DDGISceneService service(m_Device.get(), &m_Services->GetMeshGPURegistry(),
                                                   m_Services->GetGPUScene(), &m_Services->Materials(), nullptr);
        service.Tick(kSettledTickSeconds);
        EXPECT_EQ(service.GetParticipatingInstanceCount(), model->GetMeshCount());
    }

    // Loads Fox.glb as ExpectEveryMeshRowTraced says and adds one scene instance per mesh row. `loaded` stays null
    // on a failure.
    void LoadFoxIntoScene(ECS::World& world, GUID& guid, std::shared_ptr<ModelAsset>& loaded)
    {
        auto& engine = EngineCore::GetInstance();
        const fs::path relative = fs::path("Url") / "Fox.glb";
        fs::create_directories((engine.GetResolvedAssetRoot() / relative).parent_path());
        fs::copy_file(TestPaths::StagedRoot() / "Engine/Tests/Fixtures/HandleFrameBench/Assets/Models/Fox/Fox.glb",
                      engine.GetResolvedAssetRoot() / relative, fs::copy_options::overwrite_existing);
        const AssetLoadHandle load = engine.GetAssetManager().LoadAsset(relative, nullptr);
        ASSERT_FALSE(load.AssetGuid.IsNull());
        ASSERT_TRUE(load.Future.has_value());
        const auto model = std::dynamic_pointer_cast<ModelAsset>(load.Future->get());
        ASSERT_NE(model, nullptr);
        ASSERT_GT(model->GetMeshCount(), 0u);
        EXPECT_EQ(engine.GetAssetManager().GetAsset(load.AssetGuid), model);

        const Engine::Renderer::ModelEntityResult created =
            Engine::Renderer::ModelEntityFactory::CreateFromModel(*m_Services, world, *model, load.AssetGuid, "Fox");
        ASSERT_TRUE(created.IsValid());

        Rendering::MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
        Rendering::GPUScene* scene = m_Services->GetGPUScene();
        ASSERT_NE(scene, nullptr);
        for (uint32_t submesh = 0; submesh < model->GetMeshCount(); ++submesh)
        {
            const Rendering::MeshGPUEntry* entry = registry.Find(registry.FindHandle({load.AssetGuid, submesh}));
            ASSERT_NE(entry, nullptr) << "submesh " << submesh;
            Rendering::GPUInstance instance{};
            instance.meshIndex = entry->gpuMeshIndex;
            instance.boundingRadius = 1.0f;
            Rendering::PackSector(0, 0, 0, instance.sectorPacked[0], instance.sectorPacked[1]);
            ASSERT_NE(scene->AddInstance(instance), Rendering::GPUScene::kInvalidInstanceIndex)
                << "submesh " << submesh;
        }
        guid = load.AssetGuid;
        loaded = model;
    }

    std::unique_ptr<Rendering::IDevice> m_Device;
    std::unique_ptr<Engine::Renderer::RenderServices> m_Services;
    fs::path m_Workspace;
    fs::path m_PreviousDirectory;
};

} // namespace

TEST_F(DDGISceneServiceModelLoadTest, EveryMeshRowOfAModelLoadedByPathResolvesForTheProbeTrace)
{
    StartEngine();
    ExpectEveryMeshRowTraced();
}

TEST_F(DDGISceneServiceModelLoadTest, ARowWithNoLoadedAssetUnderItsKeyIsReportedOnceAcrossSweeps)
{
    StartEngine();
    Rendering::MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    Rendering::GPUScene* scene = m_Services->GetGPUScene();
    ASSERT_NE(scene, nullptr);
    // A row with no CPU copy whose key names no loaded asset.
    const GUID keyGuid = GUID::Derive(GUID{}, "ddgi-model-load-test/never-loaded");
    Mesh triangle;
    triangle.Vertices.resize(3);
    triangle.Vertices[1].Position[0] = 1.0f;
    triangle.Vertices[2].Position[1] = 1.0f;
    triangle.Indices = {0u, 1u, 2u};
    const Rendering::MeshGPUEntry* entry = registry.Find(registry.RegisterSubmesh({keyGuid, 0}, triangle));
    ASSERT_NE(entry, nullptr);
    Rendering::GPUInstance instance{};
    instance.meshIndex = entry->gpuMeshIndex;
    instance.boundingRadius = 1.0f;
    Rendering::PackSector(0, 0, 0, instance.sectorPacked[0], instance.sectorPacked[1]);

    constexpr std::string_view kSinkLiveLine = "ddgi-model-load-test: capture live";
    const std::string expected = std::format("DDGI: mesh row {} (key {} submesh 0) adds no bounce light: no model is "
                                             "loaded under this key. Nothing to do while the model loads; else load the "
                                             "model or register the mesh with its CPU copy.",
                                             entry->gpuMeshIndex, keyGuid.ToString());
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("{}", kSinkLiveLine);
        Engine::Renderer::DDGISceneService service(m_Device.get(), &registry, scene, &m_Services->Materials(),
                                                   nullptr);
        // Each added instance moves the scene epoch, so every tick sweeps again.
        for (int sweep = 0; sweep < 3; ++sweep)
        {
            ASSERT_NE(scene->AddInstance(instance), Rendering::GPUScene::kInvalidInstanceIndex);
            service.Tick(kSettledTickSeconds);
        }
        Logger::Log::Flush();
    }
    const auto linesContaining = [&lines](std::string_view text)
    { return std::ranges::count_if(lines, [text](const std::string& line) { return line.find(text) != std::string::npos; }); };
    ASSERT_EQ(linesContaining(kSinkLiveLine), 1) << "the capture was not live";
    EXPECT_EQ(linesContaining(expected), 1);
}

TEST_F(DDGISceneServiceModelLoadTest, TheProbeTraceKeepsNoModelInMemoryWhileItWaitsOrAfterItBuilds)
{
    StartEngine();
    ECS::World world;
    GUID guid;
    std::shared_ptr<ModelAsset> model;
    LoadFoxIntoScene(world, guid, model);
    ASSERT_NE(model, nullptr);
    const long holdersBefore = model.use_count();
    Engine::Renderer::DDGISceneService service(m_Device.get(), &m_Services->GetMeshGPURegistry(),
                                               m_Services->GetGPUScene(), &m_Services->Materials(), nullptr);

    service.Tick(kFrameTickSeconds);
    ASSERT_FALSE(service.GetSceneBuffers().IsValid()) << "the plan does not wait at the structural idle gate";
    EXPECT_EQ(model.use_count(), holdersBefore);

    service.Tick(kSettledTickSeconds);
    ASSERT_TRUE(service.GetSceneBuffers().IsValid());
    EXPECT_EQ(model.use_count(), holdersBefore);
}

TEST_F(DDGISceneServiceModelLoadTest, AModelThatLeavesMemoryWhileThePlanWaitsSitsOutOfTheRebuild)
{
    StartEngine();
    Rendering::MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
    Rendering::GPUScene* scene = m_Services->GetGPUScene();
    ASSERT_NE(scene, nullptr);
    // A triangle with a CPU copy: the scene that stays when the model goes.
    Mesh triangle;
    triangle.Vertices.resize(3);
    triangle.Vertices[1].Position[0] = 1.0f;
    triangle.Vertices[2].Position[1] = 1.0f;
    triangle.Indices = {0u, 1u, 2u};
    const Rendering::MeshGPUEntry* entry = registry.Find(registry.RegisterSubmesh(
        {GUID::Derive(GUID{}, "ddgi-model-load-test/triangle"), 0}, triangle, /*retainCpuMesh=*/true));
    ASSERT_NE(entry, nullptr);
    Rendering::GPUInstance instance{};
    instance.meshIndex = entry->gpuMeshIndex;
    instance.boundingRadius = 1.0f;
    Rendering::PackSector(0, 0, 0, instance.sectorPacked[0], instance.sectorPacked[1]);
    ASSERT_NE(scene->AddInstance(instance), Rendering::GPUScene::kInvalidInstanceIndex);
    Engine::Renderer::DDGISceneService service(m_Device.get(), &registry, scene, &m_Services->Materials(), nullptr);
    service.Tick(kSettledTickSeconds);
    ASSERT_EQ(service.GetParticipatingInstanceCount(), 1u);

    // The model's instances change the structure, so the plan waits at the gate.
    ECS::World world;
    GUID guid;
    std::shared_ptr<ModelAsset> model;
    LoadFoxIntoScene(world, guid, model);
    ASSERT_NE(model, nullptr);
    EXPECT_FALSE(service.Tick(kFrameTickSeconds));

    // The model leaves memory and no signal moves.
    const std::weak_ptr<ModelAsset> watched = model;
    model.reset();
    EngineCore::GetInstance().GetAssetManager().UnloadAsset(guid);
    ASSERT_TRUE(watched.expired()) << "something other than the asset manager keeps the model";

    EXPECT_TRUE(service.Tick(kSettledTickSeconds));
    EXPECT_TRUE(service.GetSceneBuffers().IsValid());
    EXPECT_EQ(service.GetParticipatingInstanceCount(), 1u);
}
