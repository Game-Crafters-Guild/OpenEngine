// Mesh placements in ModelEntityFactory: a mesh that several nodes draw spawns
// one entity per node, at that node's transform, all on the one GPU mesh; a
// placement whose node is an imported scene entity sits below that entity with
// its local transform. A node matrix with a shear keeps it on both paths.
// Device-gated: the factory registers GPU meshes through RenderServices.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/Device.h"

#include "SharedHeadlessDevice.h"

#include <cstring>
#include <string>
#include <unordered_map>

namespace
{

// One triangle drawn by node 0 and node 1, each at the given x in model space
// (SourceNodeTransform) and relative to its node (SourceNodeLocalTransform).
GameEngine::Mesh SharedTriangle(float firstWorldX, float firstLocalX, float secondWorldX, float secondLocalX)
{
    GameEngine::Mesh mesh;
    mesh.Name = "Triangle";
    mesh.Vertices.resize(3);
    mesh.Indices = {0u, 1u, 2u};
    mesh.SourceNodeIndex = 0;
    mesh.SourceNodeTransform[12] = firstWorldX;
    mesh.SourceNodeLocalTransform[12] = firstLocalX;
    GameEngine::MeshPlacement second;
    second.SourceNodeIndex = 1;
    second.SourceNodeTransform[12] = secondWorldX;
    second.SourceNodeLocalTransform[12] = secondLocalX;
    mesh.ExtraPlacements.push_back(second);
    return mesh;
}

GameEngine::Vector<GameEngine::Mesh> OneMesh(GameEngine::Mesh mesh)
{
    GameEngine::Vector<GameEngine::Mesh> meshes;
    meshes.push_back(std::move(mesh));
    return meshes;
}

constexpr float kShapeTolerance = 1e-5f;
constexpr GameEngine::Mathematics::Vector3 kBoxCorner{1.0f, 1.0f, 1.0f};

// A file's nodes: node 0 scales by (2, 1, 1). Its children, node 1 and node 2, turn 45 degrees about +Z
// (+X toward +Y) at their own offsets. Each child's model-space matrix, node 0 times the child, holds a shear.
struct ShearedNodes
{
    GameEngine::Mathematics::Matrix4x4 ParentLocal;
    GameEngine::Mathematics::Matrix4x4 ChildLocal[2];
    GameEngine::Mathematics::Matrix4x4 ChildModel[2];
};

ShearedNodes MakeShearedNodes()
{
    using namespace GameEngine::Mathematics;
    const Quaternion turn = Quaternion::FromAxisAngle(Vector3{0.0f, 0.0f, 1.0f}, ToRadians(45.0f));
    const Vector3 offsets[2] = {Vector3{0.5f, 1.0f, 0.0f}, Vector3{-1.0f, 2.0f, 3.0f}};
    ShearedNodes nodes;
    nodes.ParentLocal =
        GameEngine::Components::Transform::FromTRS({}, Quaternion{}, Vector3{2.0f, 1.0f, 1.0f}).ToMatrix4x4(Vector3{});
    for (size_t index = 0; index < 2; ++index)
    {
        nodes.ChildLocal[index] =
            GameEngine::Components::Transform::FromTRS({}, turn, Vector3{1.0f, 1.0f, 1.0f}).ToMatrix4x4(offsets[index]);
        nodes.ChildModel[index] = nodes.ParentLocal * nodes.ChildLocal[index];
    }
    return nodes;
}

// A box corner drawn by node 1, with node 2 as its extra placement. The node-relative transforms stay at
// identity, as the glTF and FBX importers write them for a mesh on its own node.
GameEngine::Mesh ShearedBoxCorner(const ShearedNodes& nodes)
{
    GameEngine::Mesh mesh;
    mesh.Name = "Box";
    mesh.Vertices.resize(3);
    mesh.Vertices[0].Position[0] = kBoxCorner.x;
    mesh.Vertices[0].Position[1] = kBoxCorner.y;
    mesh.Vertices[0].Position[2] = kBoxCorner.z;
    mesh.Indices = {0u, 1u, 2u};
    mesh.SourceNodeIndex = 1;
    std::memcpy(mesh.SourceNodeTransform, nodes.ChildModel[0].Data(), sizeof(mesh.SourceNodeTransform));
    GameEngine::MeshPlacement second;
    second.SourceNodeIndex = 2;
    std::memcpy(second.SourceNodeTransform, nodes.ChildModel[1].Data(), sizeof(second.SourceNodeTransform));
    mesh.ExtraPlacements.push_back(second);
    return mesh;
}

// The file's matrix holds a shear: no rotation times a scale gives its basis.
void ExpectShear(const GameEngine::Mathematics::Matrix4x4& fileMatrix)
{
    EXPECT_FALSE(GameEngine::Mathematics::IsRotationTimesScale(
        GameEngine::Components::Transform::FromMatrix4x4(fileMatrix).Basis))
        << "the test model holds no shear";
}

// The file's nodes as an FBX imports them: node 0 ("Scaled") and its children "Turned" and "TurnedAgain", each with
// its model-space and its local matrix.
GameEngine::Vector<GameEngine::ImportedSceneNodeData> ImportedShearedNodes(const ShearedNodes& nodes)
{
    GameEngine::Vector<GameEngine::ImportedSceneNodeData> imported(3);
    imported[0].Name = "Scaled";
    imported[0].SourceNodeIndex = 0;
    std::memcpy(imported[0].Transform, nodes.ParentLocal.Data(), sizeof(imported[0].Transform));
    std::memcpy(imported[0].LocalTransform, nodes.ParentLocal.Data(), sizeof(imported[0].LocalTransform));
    const char* childNames[2] = {"Turned", "TurnedAgain"};
    for (size_t index = 0; index < 2; ++index)
    {
        GameEngine::ImportedSceneNodeData& child = imported[index + 1];
        child.Name = childNames[index];
        child.SourceNodeIndex = static_cast<int32_t>(index + 1);
        child.ParentSourceNodeIndex = 0;
        std::memcpy(child.Transform, nodes.ChildModel[index].Data(), sizeof(child.Transform));
        std::memcpy(child.LocalTransform, nodes.ChildLocal[index].Data(), sizeof(child.LocalTransform));
    }
    return imported;
}

// The entity's world matrix, composed up its Parent chain as the transform hierarchy composes it, equals the
// file's matrix, and the mesh's box corner lands where the file's matrix puts it.
void ExpectDrawnAsTheFileGives(GameEngine::ECS::World& world,
                               GameEngine::ECS::EntityHandle entity,
                               const GameEngine::Mathematics::Matrix4x4& fileMatrix)
{
    const GameEngine::Components::WorldTransform pose = GameEngine::Components::ComputeWorldPose(world, entity);
    const GameEngine::Mathematics::Matrix4x4 drawn =
        pose.ToMatrix4x4(pose.Position - GameEngine::Mathematics::WorldPosition{});
    for (int element = 0; element < 16; ++element)
        EXPECT_NEAR(drawn.Data()[element], fileMatrix.Data()[element], kShapeTolerance)
            << "world matrix element " << element;

    const GameEngine::Mathematics::Vector3 drawnCorner = drawn.TransformPoint(kBoxCorner);
    const GameEngine::Mathematics::Vector3 fileCorner = fileMatrix.TransformPoint(kBoxCorner);
    EXPECT_NEAR(drawnCorner.x, fileCorner.x, kShapeTolerance);
    EXPECT_NEAR(drawnCorner.y, fileCorner.y, kShapeTolerance);
    EXPECT_NEAR(drawnCorner.z, fileCorner.z, kShapeTolerance);
}

} // namespace

// Two nodes draw one triangle: the model spawns two entities under its root, at
// x = 1 and x = 4, rendering the same GPU mesh.
TEST(ModelEntityFactoryPlacements, EveryPlacementSpawnsAnEntityAtItsTransform)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    GameEngine::Engine::Renderer::RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    GameEngine::ECS::World world;

    GameEngine::ModelAsset model(GameEngine::GUID::Generate(), "shared.gltf");
    model.SetMeshesForTest(OneMesh(SharedTriangle(1.0f, 0.0f, 4.0f, 0.0f)));

    const auto result = GameEngine::Engine::Renderer::ModelEntityFactory::CreateFromModel(
        rs, world, model, GameEngine::GUID::Generate(), "Shared");
    ASSERT_TRUE(result.rootEntity.IsValid());
    ASSERT_EQ(result.submeshEntities.size(), 2u);

    const float expectedX[2] = {1.0f, 4.0f};
    for (size_t index = 0; index < 2; ++index)
    {
        const auto entity = result.submeshEntities[index];
        EXPECT_NE(entity, result.rootEntity);
        const auto* parent = world.GetComponent<GameEngine::Components::Parent>(entity);
        ASSERT_NE(parent, nullptr);
        EXPECT_EQ(parent->Entity, result.rootEntity);
        const auto* xf = world.GetComponent<GameEngine::Components::Transform>(entity);
        ASSERT_NE(xf, nullptr);
        EXPECT_FLOAT_EQ((xf->GetPosition() - GameEngine::Mathematics::WorldPosition{}).x, expectedX[index]);
    }
    const auto* first = world.GetComponent<GameEngine::Components::MeshRenderer>(result.submeshEntities[0]);
    const auto* second = world.GetComponent<GameEngine::Components::MeshRenderer>(result.submeshEntities[1]);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(first->meshGpuHandleId, second->meshGpuHandleId);

    device->Shutdown();
}

// A Name holds 63 bytes and ends at the end of a character: for the root, a placement and an unnamed camera.
TEST(ModelEntityFactoryPlacements, ALongModelNameIsCutBetweenCharacters)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    GameEngine::Engine::Renderer::RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    GameEngine::ECS::World world;

    GameEngine::ModelAsset model(GameEngine::GUID::Generate(), "shared.gltf");
    model.SetMeshesForTest(OneMesh(SharedTriangle(1.0f, 0.0f, 4.0f, 0.0f)));
    model.SetImportedCamerasForTest({GameEngine::ImportedCameraData{}});

    const std::string longest(62, 'm');
    const auto result = GameEngine::Engine::Renderer::ModelEntityFactory::CreateFromModel(
        rs, world, model, GameEngine::GUID::Generate(), longest + "\xC3\xA9");
    ASSERT_TRUE(result.rootEntity.IsValid());
    int names = 0;
    world.Query<GameEngine::ECS::Read<GameEngine::Components::Name>>().Each(
        [&](const GameEngine::Components::Name& name)
        {
            ++names;
            EXPECT_EQ(name.View(), longest);
        });
    EXPECT_EQ(names, 4) << "the root, two placements and the camera";

    device->Shutdown();
}

// The placements' nodes are imported scene entities (an FBX's helper nodes): each
// mesh entity sits below its node's entity with the node-relative transform.
TEST(ModelEntityFactoryPlacements, APlacementBelowAnImportedNodeTakesItsLocalTransform)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    GameEngine::Engine::Renderer::RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    GameEngine::ECS::World world;

    GameEngine::ModelAsset model(GameEngine::GUID::Generate(), "shared.fbx");
    model.SetMeshesForTest(OneMesh(SharedTriangle(1.0f, 0.25f, 4.0f, 0.75f)));
    model.SetSceneNodesForTest([] {
        GameEngine::Vector<GameEngine::ImportedSceneNodeData> nodes;
        for (const int32_t index : {0, 1})
        {
            GameEngine::ImportedSceneNodeData node;
            node.Name = "Node" + std::to_string(index);
            node.SourceNodeIndex = index;
            nodes.push_back(node);
        }
        return nodes;
    }());

    const auto result = GameEngine::Engine::Renderer::ModelEntityFactory::CreateFromModel(
        rs, world, model, GameEngine::GUID::Generate(), "Shared");
    ASSERT_TRUE(result.rootEntity.IsValid());
    ASSERT_EQ(result.submeshEntities.size(), 2u);

    std::unordered_map<std::string, GameEngine::ECS::EntityHandle> byName;
    world.Query<GameEngine::ECS::Read<GameEngine::Components::Name>>().Each(
        [&](GameEngine::ECS::EntityHandle entity, const GameEngine::Components::Name& name) {
            byName.emplace(std::string(name.View()), entity);
        });
    ASSERT_TRUE(byName.count("Node0"));
    ASSERT_TRUE(byName.count("Node1"));

    const GameEngine::ECS::EntityHandle expectedParent[2] = {byName.at("Node0"), byName.at("Node1")};
    const float expectedLocalX[2] = {0.25f, 0.75f};
    for (size_t index = 0; index < 2; ++index)
    {
        const auto entity = result.submeshEntities[index];
        const auto* parent = world.GetComponent<GameEngine::Components::Parent>(entity);
        ASSERT_NE(parent, nullptr);
        EXPECT_EQ(parent->Entity, expectedParent[index]);
        const auto* xf = world.GetComponent<GameEngine::Components::Transform>(entity);
        ASSERT_NE(xf, nullptr);
        EXPECT_FLOAT_EQ((xf->GetPosition() - GameEngine::Mathematics::WorldPosition{}).x, expectedLocalX[index]);
    }

    device->Shutdown();
}

// A glTF has no imported node entities: each placement's entity sits below the root with its node's
// model-space matrix, which holds the shear of a turned child under a parent of unequal scale.
TEST(ModelEntityFactoryPlacements, AShearedNodeMatrixKeepsItsShapeBelowTheRoot)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    GameEngine::Engine::Renderer::RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    GameEngine::ECS::World world;

    const ShearedNodes nodes = MakeShearedNodes();
    ExpectShear(nodes.ChildModel[0]);
    ExpectShear(nodes.ChildModel[1]);
    GameEngine::ModelAsset model(GameEngine::GUID::Generate(), "sheared.gltf");
    model.SetMeshesForTest(OneMesh(ShearedBoxCorner(nodes)));

    const auto result = GameEngine::Engine::Renderer::ModelEntityFactory::CreateFromModel(
        rs, world, model, GameEngine::GUID::Generate(), "Sheared");
    ASSERT_TRUE(result.rootEntity.IsValid());
    ASSERT_EQ(result.submeshEntities.size(), 2u);

    for (size_t index = 0; index < 2; ++index)
    {
        const auto entity = result.submeshEntities[index];
        const auto* parent = world.GetComponent<GameEngine::Components::Parent>(entity);
        ASSERT_NE(parent, nullptr);
        EXPECT_EQ(parent->Entity, result.rootEntity);
        ExpectDrawnAsTheFileGives(world, entity, nodes.ChildModel[index]);
    }

    device->Shutdown();
}

// An FBX imports its nodes as entities: each placement's entity sits below its node's entity, and the
// node entities hold the file's local matrices, so the chain composes to the file's sheared matrix.
TEST(ModelEntityFactoryPlacements, AShearedNodeMatrixKeepsItsShapeBelowImportedNodes)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    GameEngine::Engine::Renderer::RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    GameEngine::ECS::World world;

    const ShearedNodes nodes = MakeShearedNodes();
    ExpectShear(nodes.ChildModel[0]);
    ExpectShear(nodes.ChildModel[1]);
    GameEngine::ModelAsset model(GameEngine::GUID::Generate(), "sheared.fbx");
    model.SetMeshesForTest(OneMesh(ShearedBoxCorner(nodes)));
    model.SetSceneNodesForTest(ImportedShearedNodes(nodes));

    const auto result = GameEngine::Engine::Renderer::ModelEntityFactory::CreateFromModel(
        rs, world, model, GameEngine::GUID::Generate(), "Sheared");
    ASSERT_TRUE(result.rootEntity.IsValid());
    ASSERT_EQ(result.submeshEntities.size(), 2u);

    std::unordered_map<std::string, GameEngine::ECS::EntityHandle> byName;
    world.Query<GameEngine::ECS::Read<GameEngine::Components::Name>>().Each(
        [&byName](GameEngine::ECS::EntityHandle entity, const GameEngine::Components::Name& name) {
            byName.emplace(std::string(name.View()), entity);
        });
    ASSERT_TRUE(byName.count("Turned"));
    ASSERT_TRUE(byName.count("TurnedAgain"));

    const GameEngine::ECS::EntityHandle expectedParent[2] = {byName.at("Turned"), byName.at("TurnedAgain")};
    for (size_t index = 0; index < 2; ++index)
    {
        const auto entity = result.submeshEntities[index];
        const auto* parent = world.GetComponent<GameEngine::Components::Parent>(entity);
        ASSERT_NE(parent, nullptr);
        EXPECT_EQ(parent->Entity, expectedParent[index]);
        ExpectDrawnAsTheFileGives(world, entity, nodes.ChildModel[index]);
    }

    device->Shutdown();
}
