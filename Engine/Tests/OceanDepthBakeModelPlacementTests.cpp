// The ocean depth bake of models that ModelEntityFactory spawns: a mesh bakes where its entity draws it.
// The entity's world transform already holds the mesh's node, so the bake applies no node of its own.
// Device-gated: the factory registers GPU meshes through RenderServices.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/OceanDepthCacheBaker.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Matrix4x4.h"
#include "Rendering/Core/Device.h"

#include "SharedHeadlessDevice.h"
#include "TestTempDir.h"

#include <filesystem>
#include <memory>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr float kSeaLevel = 1.0f;

// A 2 m square at y = -3 over x, z in [0, 2] of model space.
Mesh LowSquare()
{
    Mesh mesh;
    mesh.Name = "Square";
    mesh.Vertices.resize(4);
    const float corners[4][2] = {{0, 0}, {2, 0}, {2, 2}, {0, 2}};
    for (uint32 i = 0; i < 4; ++i)
    {
        mesh.Vertices[i].Position[0] = corners[i][0];
        mesh.Vertices[i].Position[1] = -3.0f;
        mesh.Vertices[i].Position[2] = corners[i][1];
    }
    mesh.Indices = {0, 1, 2, 0, 2, 3};
    return mesh;
}

// A column-major translation, the layout of a mesh's node matrices.
void SetTranslation(float (&matrix)[16], float x, float y, float z)
{
    matrix[12] = x;
    matrix[13] = y;
    matrix[14] = z;
}

Components::Transform TranslationTransform(float x, float y, float z)
{
    float matrix[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    SetTranslation(matrix, x, y, z);
    return Components::Transform::FromMatrix4x4(Mathematics::Matrix4x4::FromColumnMajor(matrix));
}

class OceanDepthBakeModelPlacement : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_PreviousDirectory = std::filesystem::current_path();
        m_Workspace = TestUtils::MakeUniqueTempDirectory("ge-ocean-depth-bake-placement");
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
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_World.Clear();
        m_Device->WaitForIdle();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        m_Device->Shutdown();
        m_Device.reset();
        EngineCore::GetInstance().Shutdown();
        // The engine made the workspace the process's working directory.
        std::error_code error;
        std::filesystem::current_path(m_PreviousDirectory, error);
        std::filesystem::remove_all(m_Workspace, error);
    }

    // Spawns the model as a game does and returns its root entity.
    ECS::EntityHandle Spawn(const char* path, Vector<Mesh> meshes)
    {
        auto model = MakeShared<ModelAsset>(GUID::Generate(), path);
        model->SetMeshesForTest(std::move(meshes));
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(model->GetGUID(), model);
        const auto result = Engine::Renderer::ModelEntityFactory::CreateFromModel(
            *m_Services, m_World, *model, model->GetGUID(), "Model");
        return result.rootEntity;
    }

    // The hierarchy's world poses, as TransformHierarchySystem gives them, then the bake.
    Ocean::OceanDepthCacheAsset Bake(const Ocean::OceanDepthCacheBakeDesc& desc, uint32 expectedSources)
    {
        std::vector<ECS::EntityHandle> renderers;
        m_World.Query<ECS::Read<Components::MeshRenderer>>().Each(
            [&](ECS::EntityHandle entity, const Components::MeshRenderer&) { renderers.push_back(entity); });
        for (const ECS::EntityHandle entity : renderers)
            m_World.AddComponentImmediate(entity, Components::ComputeWorldPose(m_World, entity));

        Engine::Renderer::OceanSceneDepthBakeOptions options{};
        options.IncludeSkinnedMeshes = true;
        Engine::Renderer::OceanSceneDepthBakeStats stats;
        Ocean::OceanDepthCacheAsset cache;
        std::string error;
        EXPECT_TRUE(Engine::Renderer::BakeOceanDepthCacheFromSceneMeshes(m_World, desc, options, cache, &stats, &error))
            << error;
        EXPECT_EQ(stats.MeshSources, expectedSources);
        EXPECT_EQ(stats.SkippedSkinned, 0u);
        return cache;
    }

    std::unique_ptr<Rendering::IDevice> m_Device;
    std::unique_ptr<Engine::Renderer::RenderServices> m_Services;
    std::filesystem::path m_PreviousDirectory;
    std::filesystem::path m_Workspace;
    ECS::World m_World;
};

} // namespace

// A rigid mesh under a node 2 m down, its model placed at (10, 0, 20): the square draws at y = -5, so the water
// above it is 6 m deep.
TEST_F(OceanDepthBakeModelPlacement, ARigidMeshUnderAMovedNodeBakesWhereItIsDrawn)
{
    Mesh square = LowSquare();
    square.SourceNodeIndex = 0;
    SetTranslation(square.SourceNodeTransform, 0, -2, 0);
    SetTranslation(square.SourceNodeLocalTransform, 0, -2, 0);
    Vector<Mesh> meshes;
    meshes.push_back(std::move(square));
    const ECS::EntityHandle root = Spawn("rigid.gltf", std::move(meshes));
    ASSERT_TRUE(root.IsValid());
    m_World.AddComponentImmediate(root, TranslationTransform(10, 0, 20));

    const Ocean::OceanDepthCacheBakeDesc desc{2, 2, 10, 20, 2, 2, kSeaLevel, 60000};
    const Ocean::OceanDepthCacheAsset cache = Bake(desc, 1);
    for (const float depth : cache.GetDepths())
        EXPECT_NEAR(depth, 6, 1e-4f);
}

// One mesh that two nodes draw: the first node 2 m down, the second 2 m along x and 4 m down. Each placement bakes
// where its entity draws it: 6 m of water over the first, 8 m over the second.
TEST_F(OceanDepthBakeModelPlacement, EachPlacementOfAMeshBakesWhereItIsDrawn)
{
    Mesh square = LowSquare();
    square.SourceNodeIndex = 0;
    SetTranslation(square.SourceNodeTransform, 0, -2, 0);
    SetTranslation(square.SourceNodeLocalTransform, 0, -2, 0);
    MeshPlacement second;
    second.SourceNodeIndex = 1;
    SetTranslation(second.SourceNodeTransform, 2, -4, 0);
    SetTranslation(second.SourceNodeLocalTransform, 2, -4, 0);
    square.ExtraPlacements.push_back(second);
    Vector<Mesh> meshes;
    meshes.push_back(std::move(square));
    const ECS::EntityHandle root = Spawn("placements.gltf", std::move(meshes));
    ASSERT_TRUE(root.IsValid());
    m_World.AddComponentImmediate(root, TranslationTransform(10, 0, 20));

    const Ocean::OceanDepthCacheBakeDesc desc{4, 2, 10, 20, 4, 2, kSeaLevel, 60000};
    const Ocean::OceanDepthCacheAsset cache = Bake(desc, 2);
    const auto& depths = cache.GetDepths();
    ASSERT_EQ(depths.size(), 8u);
    for (size_t texel = 0; texel < depths.size(); ++texel)
        EXPECT_NEAR(depths[texel], texel % 4 < 2 ? 6 : 8, 1e-4f) << "texel " << texel;
}

// A skinned glTF mesh whose node is 5 m down: its entity takes the model's place and no node, as its joints draw
// it. Placed at (10, -2, 20), the square draws at y = -5: 6 m of water.
TEST_F(OceanDepthBakeModelPlacement, ASkinnedGltfMeshBakesWhereItIsDrawn)
{
    Mesh square = LowSquare();
    square.Skinned = true;
    square.Joints0.resize(square.Vertices.size() * 4);
    square.Weights0.resize(square.Vertices.size() * 4);
    square.SourceNodeIndex = 0;
    SetTranslation(square.SourceNodeTransform, 0, -5, 0);
    ASSERT_TRUE(square.IsSkinned());
    Vector<Mesh> meshes;
    meshes.push_back(std::move(square));
    const ECS::EntityHandle root = Spawn("skinned.gltf", std::move(meshes));
    ASSERT_TRUE(root.IsValid());
    m_World.AddComponentImmediate(root, TranslationTransform(10, -2, 20));

    const Ocean::OceanDepthCacheBakeDesc desc{2, 2, 10, 20, 2, 2, kSeaLevel, 60000};
    const Ocean::OceanDepthCacheAsset cache = Bake(desc, 1);
    for (const float depth : cache.GetDepths())
        EXPECT_NEAR(depth, 6, 1e-4f);
}
