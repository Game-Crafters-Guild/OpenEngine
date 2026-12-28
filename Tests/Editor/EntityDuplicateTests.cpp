#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <glm/gtc/matrix_transform.hpp>

#include "Editor/Entities/EntityDuplicate.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/DuplicateEntitiesCommand.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoStepAt.h"

#include "Components/Animation/Animator.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Animation/SwingChain.h"
#include "Components/Animation/SwingShape.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Spline/SplineNetworkOverrides.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "ECSModules/Rendering/Systems/SwingChainSystem.h"
#include "Engine/Rendering/Systems/BoneSocketResolutions.h"
#include "Animation/AnimationEventCollectorStore.h"
#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "Pathfinding/NavigationWorld.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/BoxColliderShape.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/HeightFieldColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/SphereColliderShape.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/CharacterControllerSystem.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"
#include "PhysicsECS/Systems/PhysicsWorldHooks.h"
#include "PhysicsECS/Systems/PhysicsWritebackSystem.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/SceneIO.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineNetwork.h"
#include "SplineECS/SplineService.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/Components/TerrainPageCollider.h"
#include "TerrainECS/Components/TerrainPlanetPageCollider.h"
#include "TerrainECS/Systems/TerrainWorldHooks.h"
#include "TerrainECS/TerrainService.h"
#include "Types/HierarchicalBitSet.h"

#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"

using GameEngine::EditorTesting::SharedEditorEngineTest;

using GameEngine::ECS::Entity;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;

using GameEngine::Components::Animator;
using GameEngine::Components::BoneSocket;
using GameEngine::Components::BoxColliderShape;
using GameEngine::Components::CharacterController;
using GameEngine::Components::MeshGPUData;
using GameEngine::Components::MeshRenderer;
using GameEngine::Components::MorphTargetWeights;
using GameEngine::Components::Name;
using GameEngine::Components::Parent;
using GameEngine::Components::PhysicsBody;
using GameEngine::Components::PhysicsCollider;
using GameEngine::Components::SkeletonRef;
using GameEngine::Components::SphereColliderShape;
using GameEngine::Components::SplineComponent;
using GameEngine::Components::SwingBindState;
using GameEngine::Components::SwingChain;
using GameEngine::Components::SwingChainStatus;
using GameEngine::Components::SwingShape;
using GameEngine::Components::SwingShapeStatus;
using GameEngine::Components::Transform;
using GameEngine::Components::WorldTransform;

using GameEngine::Engine::Renderer::BoneSocketResolutions;
using GameEngine::Engine::Renderer::BoneSocketResolveSystem;
using GameEngine::Engine::Renderer::SkeletonRuntimeKind;
using GameEngine::Engine::Renderer::SkeletonStore;
using GameEngine::Engine::Renderer::SwingChainSystem;

using GameEngine::Editor::DeleteEntitiesCommand;
using GameEngine::Editor::DuplicateEntitiesCommand;
using GameEngine::Editor::NewEntitiesKind;
using GameEngine::Editor::UndoRedoService;

using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;

namespace
{
struct CreatedSplineEntity
{
    GameEngine::ECS::EntityHandle Entity;
    GameEngine::SplineECS::SplineHandle Spline;
};

// A duplicate writes prefab identities on the engine's main thread only, and the engine records that thread
// when it starts. So every suite of this file runs on the shared editor engine.
class EntityDuplicateTests : public SharedEditorEngineTest
{
protected:
    static void SetUpTestSuite()
    {
        SharedEditorEngineTest::SetUpTestSuite();
        if (!GameEngine::SplineECS::SplineService::IsInitialized())
            GameEngine::SplineECS::SplineService::Initialize();
    }

    void SetUp() override
    {
        World* world = GetWorld();
        ASSERT_NE(world, nullptr);
        world->Clear();
    }

    World* GetWorld() const
    {
        static World world;
        return &world;
    }
};

CreatedSplineEntity CreateSplineEntity(World& world, GameEngine::SplineECS::SplineService& splineService)
{
    const auto originalHandle =
        splineService.CreateSpline(GameEngine::Spline::SplineType::CatmullRom, false);
    auto* originalData = splineService.GetSplineData(originalHandle);
    EXPECT_NE(originalData, nullptr);
    if (!originalData)
        return {};
    originalData->AddPoint(Vector3(0.0f, 0.0f, 0.0f), 2.0f);
    originalData->AddPoint(Vector3(5.0f, 0.0f, 0.0f), 3.0f);
    originalData->SetPointRotation(1u, Vector3(0.0f, 45.0f, 0.0f));
    originalData->SetPointTangents(1u, Vector3(-1.0f, 0.0f, 0.0f), Vector3(1.0f, 0.0f, 0.0f));
    splineService.RebuildCache(originalHandle);

    Entity entity = world.Create();
    entity.Set(Transform::FromTRS(
        WorldPosition{10.0, 0.0, 2.0},
        Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
        Vector3(1.0f, 1.0f, 1.0f)));

    Name name{};
    std::strncpy(name.value, "Spline", sizeof(name.value) - 1);
    entity.Set(name);

    SplineComponent spline{};
    spline.SplineDataIndex = originalHandle.Index();
    spline.SplineDataGeneration = originalHandle.Generation();
    spline.DefaultRadius = 7.0f;
    entity.Set(spline);

    return {entity.GetHandle(), originalHandle};
}

std::size_t CountEntities(World& world)
{
    std::size_t count = 0;
    for (auto* archetype : world.GetAllArchetypes())
    {
        if (!archetype)
            continue;
        for (const auto& entity : archetype->CollectEntities())
        {
            if (entity.IsValid() && world.IsValid(entity))
                ++count;
        }
    }
    return count;
}

std::vector<std::uint8_t> CaptureTransformBytes(World& world, EntityHandle entity)
{
    std::vector<std::uint8_t> bytes;
    EXPECT_TRUE(world.CaptureComponentBytes(entity, GameEngine::ECS::GetComponentTypeId<Transform>(), bytes));
    return bytes;
}

EntityHandle CreateNamedTransformEntity(World& world, const char* name, const Vector3& position)
{
    Entity entity = world.Create();
    entity.Set(Transform::FromTRS(WorldPosition::FromVector3(position), Quaternion(1.0f, 0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)));

    Name n{};
    std::strncpy(n.value, name, sizeof(n.value) - 1);
    entity.Set(n);

    return entity.GetHandle();
}

struct DuplicatedSubtree
{
    EntityHandle OriginalRoot;
    EntityHandle OriginalChild;
    EntityHandle CloneRoot;
    std::vector<EntityHandle> Clones;
};

// Parent (Transform+Name) with one child (Transform+Parent), duplicated once.
// Returns the clone set the way the panel call sites build it: NewRoots plus
// their full subtrees via CollectSubtree.
DuplicatedSubtree BuildAndDuplicateParentChild(World& world)
{
    DuplicatedSubtree out{};
    out.OriginalRoot = CreateNamedTransformEntity(world, "Root", Vector3(1.0f, 2.0f, 3.0f));
    out.OriginalChild = CreateNamedTransformEntity(world, "Child", Vector3(-4.0f, 0.5f, 8.0f));
    world.ProcessCommands();
    world.AddComponentImmediate(out.OriginalChild, Parent{out.OriginalRoot});

    const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(world, {out.OriginalRoot});
    EXPECT_EQ(duplicate.NewRoots.size(), 1u);
    if (duplicate.NewRoots.empty())
        return out;

    out.CloneRoot = duplicate.NewRoots.front();
    out.Clones = DeleteEntitiesCommand::CollectSubtree(world, out.CloneRoot);
    EXPECT_EQ(out.Clones.size(), 2u);
    return out;
}

GameEngine::ECS::EntityHandle FindEntityByName(World& world, const char* name)
{
    for (auto* archetype : world.GetAllArchetypes())
    {
        if (!archetype)
            continue;

        for (const auto& entity : archetype->CollectEntities())
        {
            if (!entity.IsValid() || !world.IsValid(entity))
                continue;

            const auto* componentName = world.GetComponent<Name>(entity);
            if (componentName && componentName->View() == name)
                return entity;
        }
    }

    return {};
}

TEST_F(EntityDuplicateTests, DuplicatedNavigationSurfaceCreatesItsOwnMap)
{
    using GameEngine::Components::NavigationSurface;
    using GameEngine::PathfindingECS::NavigationService;
    if (!NavigationService::IsInitialized())
        NavigationService::Initialize();
    World world;
    GameEngine::PathfindingECS::RegisterNavigationWorldHooks(world);
    GameEngine::PathfindingECS::NavigationSurfaceSystem build;

    NavigationSurface surface{};
    surface.Mode = GameEngine::Components::NavigationSurfaceMode::Grid;
    surface.FitBounds = false;
    surface.Extent = {2.0f, 1.0f, 2.0f};
    const EntityHandle original = world.Create(surface, Name{"Surface"}).GetHandle();
    build.Update(world, 0.0f);
    const auto* bound = world.GetComponent<NavigationSurface>(original);
    ASSERT_NE(bound, nullptr);
    const GameEngine::Pathfinding::NavMapHandle originalMap =
        GameEngine::PathfindingECS::ResolveNavigationSurfaceMap(world, *bound);
    ASSERT_TRUE(originalMap.IsValid());

    const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(world, {original});
    ASSERT_EQ(duplicate.NewRoots.size(), 1u);
    const EntityHandle copy = duplicate.NewRoots[0];
    const auto* copied = world.GetComponent<NavigationSurface>(copy);
    ASSERT_NE(copied, nullptr);
    EXPECT_EQ(copied->OwnerWorldId, 0u);
    EXPECT_FLOAT_EQ(copied->Extent.x, 2.0f);

    build.Update(world, 0.0f);
    copied = world.GetComponent<NavigationSurface>(copy);
    const GameEngine::Pathfinding::NavMapHandle copyMap =
        GameEngine::PathfindingECS::ResolveNavigationSurfaceMap(world, *copied);
    ASSERT_TRUE(copyMap.IsValid());
    EXPECT_NE(copyMap, originalMap);

    world.DestroyEntityImmediate(copy);
    EXPECT_NE(NavigationService::Get().GetMap(originalMap), nullptr);
    EXPECT_EQ(NavigationService::Get().GetMap(copyMap), nullptr);
}

TEST_F(EntityDuplicateTests, DuplicatingSplineCreatesIndependentSplineData)
{
    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);

    const auto created = CreateSplineEntity(*world, *splineService);
    ASSERT_TRUE(created.Entity.IsValid());
    const auto originalHandle = created.Spline;

    world->ProcessCommands();

    const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(
        *world, {created.Entity});

    ASSERT_EQ(duplicate.NewRoots.size(), 1u);
    const auto clonedEntity = duplicate.NewRoots.front();
    ASSERT_TRUE(clonedEntity.IsValid());
    ASSERT_TRUE(world->IsValid(clonedEntity));

    const auto* originalSpline = world->GetComponent<SplineComponent>(created.Entity);
    ASSERT_NE(originalSpline, nullptr);
    const auto* clonedSpline = world->GetComponent<SplineComponent>(clonedEntity);
    ASSERT_NE(clonedSpline, nullptr);
    EXPECT_EQ(clonedSpline->DefaultRadius, originalSpline->DefaultRadius);
    EXPECT_EQ(Entity(world, clonedEntity).IsEnabled<SplineComponent>(),
              Entity(world, created.Entity).IsEnabled<SplineComponent>());

    EXPECT_NE(clonedSpline->SplineDataIndex, originalHandle.Index());

    const GameEngine::SplineECS::SplineHandle clonedHandle(
        clonedSpline->SplineDataIndex,
        clonedSpline->SplineDataGeneration);
    auto* originalData = splineService->GetSplineData(originalHandle);
    ASSERT_NE(originalData, nullptr);
    auto* clonedData = splineService->GetSplineData(clonedHandle);
    ASSERT_NE(clonedData, nullptr);

    ASSERT_EQ(clonedData->Points.size(), originalData->Points.size());
    EXPECT_EQ(clonedData->Type, originalData->Type);
    EXPECT_EQ(clonedData->Closed, originalData->Closed);
    EXPECT_NEAR(clonedData->Points[1].Position.x, originalData->Points[1].Position.x, 1.0e-5f);
    EXPECT_NEAR(clonedData->Points[1].Radius, originalData->Points[1].Radius, 1.0e-5f);
    EXPECT_NEAR(clonedData->Points[1].Rotation.y, originalData->Points[1].Rotation.y, 1.0e-5f);
    EXPECT_NEAR(clonedData->Points[1].TangentOut.x, originalData->Points[1].TangentOut.x, 1.0e-5f);

    clonedData->SetPointPosition(1u, Vector3(99.0f, 0.0f, 0.0f));
    splineService->RebuildCache(clonedHandle);

    EXPECT_NEAR(originalData->Points[1].Position.x, 5.0f, 1.0e-5f);
    EXPECT_NEAR(clonedData->Points[1].Position.x, 99.0f, 1.0e-5f);
}

TEST_F(EntityDuplicateTests, DuplicatedSplineStaysIndependentAfterSceneSaveLoad)
{
    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);

    const auto created = CreateSplineEntity(*world, *splineService);
    ASSERT_TRUE(created.Entity.IsValid());

    world->ProcessCommands();

    const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(
        *world, {created.Entity});
    ASSERT_EQ(duplicate.NewRoots.size(), 1u);

    const auto* clonedSpline = world->GetComponent<SplineComponent>(duplicate.NewRoots.front());
    ASSERT_NE(clonedSpline, nullptr);

    const GameEngine::SplineECS::SplineHandle clonedHandle(
        clonedSpline->SplineDataIndex,
        clonedSpline->SplineDataGeneration);
    auto* clonedData = splineService->GetSplineData(clonedHandle);
    ASSERT_NE(clonedData, nullptr);
    clonedData->SetPointPosition(1u, Vector3(99.0f, 0.0f, 0.0f));
    splineService->RebuildCache(clonedHandle);

    const GameEngine::TestUtils::ScopedTempDir sceneDir{
        GameEngine::TestUtils::MakeUniqueTempDirectory("GameEngine_EntityDuplicateTests")};
    const auto scenePath = sceneDir.Path() / "duplicated_spline_roundtrip.scene";

    ASSERT_TRUE(GameEngine::Scene::WriteSceneFile(*world, scenePath, GameEngine::Scene::SceneWriteOptions{}));

    World loadedWorld;
    ASSERT_TRUE(GameEngine::Scene::ReadSceneInto(
        loadedWorld,
        scenePath,
        GameEngine::Scene::SceneReadOptions{}));

    const auto loadedOriginalEntity = FindEntityByName(loadedWorld, "Spline");
    const auto loadedCloneEntity = FindEntityByName(loadedWorld, "Spline (1)");
    ASSERT_TRUE(loadedOriginalEntity.IsValid());
    ASSERT_TRUE(loadedCloneEntity.IsValid());

    const auto* loadedOriginalSpline = loadedWorld.GetComponent<SplineComponent>(loadedOriginalEntity);
    const auto* loadedCloneSpline = loadedWorld.GetComponent<SplineComponent>(loadedCloneEntity);
    ASSERT_NE(loadedOriginalSpline, nullptr);
    ASSERT_NE(loadedCloneSpline, nullptr);
    EXPECT_NE(loadedOriginalSpline->SplineDataIndex, loadedCloneSpline->SplineDataIndex);

    const GameEngine::SplineECS::SplineHandle loadedOriginalHandle(
        loadedOriginalSpline->SplineDataIndex,
        loadedOriginalSpline->SplineDataGeneration);
    const GameEngine::SplineECS::SplineHandle loadedCloneHandle(
        loadedCloneSpline->SplineDataIndex,
        loadedCloneSpline->SplineDataGeneration);

    auto* loadedOriginalData = splineService->GetSplineData(loadedOriginalHandle);
    auto* loadedCloneData = splineService->GetSplineData(loadedCloneHandle);
    ASSERT_NE(loadedOriginalData, nullptr);
    ASSERT_NE(loadedCloneData, nullptr);
    ASSERT_GT(loadedOriginalData->Points.size(), 1u);
    ASSERT_GT(loadedCloneData->Points.size(), 1u);

    EXPECT_NEAR(loadedOriginalData->Points[1].Position.x, 5.0f, 1.0e-5f);
    EXPECT_NEAR(loadedCloneData->Points[1].Position.x, 99.0f, 1.0e-5f);

    loadedCloneData->SetPointPosition(1u, Vector3(42.0f, 0.0f, 0.0f));
    splineService->RebuildCache(loadedCloneHandle);

    EXPECT_NEAR(loadedOriginalData->Points[1].Position.x, 5.0f, 1.0e-5f);
    EXPECT_NEAR(loadedCloneData->Points[1].Position.x, 42.0f, 1.0e-5f);
}

TEST_F(EntityDuplicateTests, DuplicateUndoRemovesClonesAndKeepsOriginalsIntact)
{
    World* world = GetWorld();

    const DuplicatedSubtree dup = BuildAndDuplicateParentChild(*world);
    ASSERT_TRUE(dup.CloneRoot.IsValid());
    EXPECT_EQ(CountEntities(*world), 4u);

    const std::vector<std::uint8_t> rootBytesBefore = CaptureTransformBytes(*world, dup.OriginalRoot);
    const std::vector<std::uint8_t> childBytesBefore = CaptureTransformBytes(*world, dup.OriginalChild);

    UndoRedoService svc;
    svc.CommitAlreadyApplied(std::make_unique<DuplicateEntitiesCommand>(
        "Duplicate Entity", NewEntitiesKind::Duplicated, world, nullptr, dup.Clones,
        std::function<void()>{}, std::function<void()>{}));
    EXPECT_STREQ(NewestUndoStep(svc).GetName(), "Duplicate Entity");
    // Committing an already-applied duplication must not mutate the world.
    EXPECT_EQ(CountEntities(*world), 4u);

    svc.Undo();

    for (const auto& clone : dup.Clones)
        EXPECT_FALSE(world->IsValid(clone));
    EXPECT_EQ(CountEntities(*world), 2u);

    ASSERT_TRUE(world->IsValid(dup.OriginalRoot));
    ASSERT_TRUE(world->IsValid(dup.OriginalChild));
    EXPECT_EQ(CaptureTransformBytes(*world, dup.OriginalRoot), rootBytesBefore);
    EXPECT_EQ(CaptureTransformBytes(*world, dup.OriginalChild), childBytesBefore);
    const auto* childParent = world->GetComponent<Parent>(dup.OriginalChild);
    ASSERT_NE(childParent, nullptr);
    EXPECT_EQ(childParent->Entity, dup.OriginalRoot);
}

TEST_F(EntityDuplicateTests, DuplicateUndoRedoRevivesSameHandlesWithSameBytes)
{
    World* world = GetWorld();

    const DuplicatedSubtree dup = BuildAndDuplicateParentChild(*world);
    ASSERT_TRUE(dup.CloneRoot.IsValid());

    std::vector<std::vector<std::uint8_t>> cloneBytesAfterDuplicate;
    for (const auto& clone : dup.Clones)
        cloneBytesAfterDuplicate.push_back(CaptureTransformBytes(*world, clone));

    UndoRedoService svc;
    svc.CommitAlreadyApplied(std::make_unique<DuplicateEntitiesCommand>(
        "Duplicate Entity", NewEntitiesKind::Duplicated, world, nullptr, dup.Clones,
        std::function<void()>{}, std::function<void()>{}));

    svc.Undo();
    EXPECT_FALSE(world->IsValid(dup.CloneRoot));

    svc.Redo();

    // The exact same handles are alive again — later history entries that
    // reference the clones stay valid.
    for (std::size_t i = 0; i < dup.Clones.size(); ++i)
    {
        ASSERT_TRUE(world->IsValid(dup.Clones[i]));
        EXPECT_EQ(CaptureTransformBytes(*world, dup.Clones[i]), cloneBytesAfterDuplicate[i]);
    }
    EXPECT_EQ(CountEntities(*world), 4u);

    const auto* cloneName = world->GetComponent<Name>(dup.CloneRoot);
    ASSERT_NE(cloneName, nullptr);
    EXPECT_EQ(cloneName->View(), "Root (1)");
}

TEST_F(EntityDuplicateTests, ParentedSubtreeCloneParentLinksSurviveUndoRedo)
{
    World* world = GetWorld();

    const DuplicatedSubtree dup = BuildAndDuplicateParentChild(*world);
    ASSERT_TRUE(dup.CloneRoot.IsValid());

    ASSERT_EQ(dup.Clones.size(), 2u);
    const EntityHandle cloneChild = (dup.Clones[0] == dup.CloneRoot) ? dup.Clones[1] : dup.Clones[0];

    {
        const auto* p = world->GetComponent<Parent>(cloneChild);
        ASSERT_NE(p, nullptr);
        EXPECT_EQ(p->Entity, dup.CloneRoot);
    }

    UndoRedoService svc;
    svc.CommitAlreadyApplied(std::make_unique<DuplicateEntitiesCommand>(
        "Duplicate Entity", NewEntitiesKind::Duplicated, world, nullptr, dup.Clones,
        std::function<void()>{}, std::function<void()>{}));

    svc.Undo();
    svc.Redo();

    ASSERT_TRUE(world->IsValid(cloneChild));
    ASSERT_TRUE(world->IsValid(dup.CloneRoot));
    const auto* p = world->GetComponent<Parent>(cloneChild);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(p->Entity, dup.CloneRoot);
    EXPECT_NE(p->Entity, dup.OriginalRoot);
}

namespace
{
// A placer with two generated children, the shape the spline placement and fence
// controllers build: the recipe entity is the user's, the pieces are output.
struct PlacerWithPieces
{
    EntityHandle Placer{};
    std::vector<EntityHandle> Pieces;
};

PlacerWithPieces BuildPlacerWithGeneratedPieces(World& world)
{
    PlacerWithPieces out;
    Entity placer = world.Create();
    placer.Set(Transform{});
    out.Placer = placer.GetHandle();

    for (int i = 0; i < 2; ++i)
    {
        Entity piece = world.Create();
        piece.Set(Transform{});
        piece.Set(GameEngine::Components::RuntimeOnlyEntity{});
        piece.Set(Parent{out.Placer});
        out.Pieces.push_back(piece.GetHandle());
    }
    world.ProcessCommands();
    return out;
}
} // namespace

// Generated children are regenerated by their controller, never carried by the
// user's delete. Capturing them in the delete snapshot would make Undo revive a
// stale set next to the one the controller rebuilds — doubled geometry that
// nothing owns.
TEST_F(EntityDuplicateTests, DeleteSubtreeSkipsGeneratedChildren)
{
    World* world = GetWorld();
    const PlacerWithPieces built = BuildPlacerWithGeneratedPieces(*world);

    const auto subtree = DeleteEntitiesCommand::CollectSubtree(*world, built.Placer);
    ASSERT_EQ(subtree.size(), 1u);
    EXPECT_EQ(subtree[0], built.Placer);

    // Selecting a generated piece directly still deletes that piece: only the
    // descent past a placer is filtered, never the requested root itself.
    const auto pieceSubtree = DeleteEntitiesCommand::CollectSubtree(*world, built.Pieces[0]);
    ASSERT_EQ(pieceSubtree.size(), 1u);
    EXPECT_EQ(pieceSubtree[0], built.Pieces[0]);
}

// Duplicating a placer must produce a bare placer: its controller regenerates
// the pieces from the recipe the clone carries. Cloning them instead leaves the
// duplicate holding a stale set that its controller then duplicates again.
TEST_F(EntityDuplicateTests, DuplicateSkipsGeneratedChildren)
{
    World* world = GetWorld();
    const PlacerWithPieces built = BuildPlacerWithGeneratedPieces(*world);

    const auto result = GameEngine::Editor::DuplicateEntitySubtreeRoots(
        *world, std::vector<EntityHandle>{built.Placer});
    ASSERT_EQ(result.NewRoots.size(), 1u);
    const EntityHandle clone = result.NewRoots[0];
    ASSERT_TRUE(world->IsValid(clone));
    EXPECT_NE(clone, built.Placer);

    int clonedChildren = 0;
    world->Query<GameEngine::ECS::Read<Parent>>().Each(
        [&](EntityHandle, const Parent& p)
        {
            if (p.Entity == clone)
                ++clonedChildren;
        });
    EXPECT_EQ(clonedChildren, 0);

    // The originals are untouched — the filter drops them from the clone walk,
    // it does not destroy them.
    EXPECT_TRUE(world->IsValid(built.Pieces[0]));
    EXPECT_TRUE(world->IsValid(built.Pieces[1]));
}

// A selection of an entity and its grandchild, without the child between them, copies the entity's subtree once.
TEST_F(EntityDuplicateTests, DuplicateOfAnEntityAndItsGrandchildCopiesTheSubtreeOnce)
{
    World* world = GetWorld();
    const EntityHandle lamp = world->CreateEntity();
    const EntityHandle bulb = world->CreateEntity();
    world->AddComponentImmediate(bulb, Parent{lamp});
    const EntityHandle filament = world->CreateEntity();
    world->AddComponentImmediate(filament, Parent{bulb});

    const auto result = GameEngine::Editor::DuplicateEntitySubtreeRoots(*world, std::vector<EntityHandle>{lamp, filament});
    EXPECT_EQ(result.NewRoots.size(), 1u);
}

// A copy of "Spline (2)" is numbered from its stem "Spline"; "Lamp (Red)" ends in words in brackets and stays whole.
TEST_F(EntityDuplicateTests, ADuplicateOfANumberedCopyIsNumberedFromItsStem)
{
    World* world = GetWorld();
    const EntityHandle spline = world->CreateEntity();
    world->AddComponentImmediate(spline, GameEngine::Components::MakeName("Spline"));
    const EntityHandle copy = world->CreateEntity();
    world->AddComponentImmediate(copy, GameEngine::Components::MakeName("Spline (2)"));
    const EntityHandle lamp = world->CreateEntity();
    world->AddComponentImmediate(lamp, GameEngine::Components::MakeName("Lamp (Red)"));

    const auto copyOfCopy = GameEngine::Editor::DuplicateEntitySubtreeRoots(*world, std::vector<EntityHandle>{copy});
    ASSERT_EQ(copyOfCopy.NewRoots.size(), 1u);
    ASSERT_NE(world->GetComponent<Name>(copyOfCopy.NewRoots.front()), nullptr);
    EXPECT_EQ(world->GetComponent<Name>(copyOfCopy.NewRoots.front())->View(), "Spline (1)");

    const auto copyOfLamp = GameEngine::Editor::DuplicateEntitySubtreeRoots(*world, std::vector<EntityHandle>{lamp});
    ASSERT_EQ(copyOfLamp.NewRoots.size(), 1u);
    ASSERT_NE(world->GetComponent<Name>(copyOfLamp.NewRoots.front()), nullptr);
    EXPECT_EQ(world->GetComponent<Name>(copyOfLamp.NewRoots.front())->View(), "Lamp (Red) (1)");
}

// A subscene has no name, and the Hierarchy shows its id.
TEST_F(EntityDuplicateTests, ADuplicateOfAnObjectWithoutANameHasNoName)
{
    World* world = GetWorld();
    const EntityHandle village = world->CreateEntity();
    const auto copy = GameEngine::Editor::DuplicateEntitySubtreeRoots(*world, std::vector<EntityHandle>{village});
    ASSERT_EQ(copy.NewRoots.size(), 1u);
    EXPECT_FALSE(world->HasComponent<Name>(copy.NewRoots.front()));
}

// A Name holds 63 bytes. The stem gives way to the number, at the start of a character.
TEST_F(EntityDuplicateTests, EachDuplicateOfALongNameHasItsOwnNumber)
{
    World* world = GetWorld();
    std::string stem;
    for (int i = 0; i < 29; ++i)
        stem += "\xC3\xA9"; // e with an acute accent
    const EntityHandle door = world->CreateEntity();
    world->AddComponentImmediate(door, GameEngine::Components::MakeName(stem + "\xC3\xA9\xC3\xA9"));
    for (const char* number : {" (1)", " (2)"})
    {
        const auto copy = GameEngine::Editor::DuplicateEntitySubtreeRoots(*world, std::vector<EntityHandle>{door});
        ASSERT_EQ(copy.NewRoots.size(), 1u);
        EXPECT_EQ(world->GetComponent<Name>(copy.NewRoots.front())->View(), stem + number);
    }
}

// The matching half of the CollectSubtree filter. Generated children are not captured, so
// Undo cannot revive them — but they must still be destroyed with their parent, or they sit
// parented to a dead entity, one hierarchy warning apiece, until the generator's next sweep.
// Undo brings back only the authored entity; the generator rebuilds the rest.
TEST_F(EntityDuplicateTests, DeleteDestroysGeneratedChildrenWithoutRevivingThemOnUndo)
{
    World* world = GetWorld();
    const PlacerWithPieces built = BuildPlacerWithGeneratedPieces(*world);

    const auto subtree = DeleteEntitiesCommand::CollectSubtree(*world, built.Placer);
    ASSERT_EQ(subtree.size(), 1u);

    UndoRedoService svc;
    svc.Execute(std::make_unique<DeleteEntitiesCommand>("Delete Entity", world, nullptr, subtree));

    EXPECT_FALSE(world->IsValid(built.Placer));
    EXPECT_FALSE(world->IsValid(built.Pieces[0])) << "generated child outlived its parent";
    EXPECT_FALSE(world->IsValid(built.Pieces[1])) << "generated child outlived its parent";

    svc.Undo();
    EXPECT_TRUE(world->IsValid(built.Placer));
    EXPECT_FALSE(world->IsValid(built.Pieces[0])) << "undo revived a stale generated child";
    EXPECT_FALSE(world->IsValid(built.Pieces[1])) << "undo revived a stale generated child";

    svc.Redo();
    EXPECT_FALSE(world->IsValid(built.Placer));
    EXPECT_FALSE(world->IsValid(built.Pieces[0]));
}

TEST_F(EntityDuplicateTests, InterleavedDuplicateDeleteUndoRedoSequence)
{
    World* world = GetWorld();

    const DuplicatedSubtree dup = BuildAndDuplicateParentChild(*world);
    ASSERT_TRUE(dup.CloneRoot.IsValid());

    const std::vector<std::uint8_t> rootBytesBefore = CaptureTransformBytes(*world, dup.OriginalRoot);

    UndoRedoService svc;
    svc.CommitAlreadyApplied(std::make_unique<DuplicateEntitiesCommand>(
        "Duplicate Entity", NewEntitiesKind::Duplicated, world, nullptr, dup.Clones,
        std::function<void()>{}, std::function<void()>{}));

    // Delete the clone subtree as a second history entry.
    svc.Execute(std::make_unique<DeleteEntitiesCommand>("Delete Entity", world, nullptr, dup.Clones));
    EXPECT_EQ(CountEntities(*world), 2u);
    EXPECT_FALSE(world->IsValid(dup.CloneRoot));

    // Undo delete: clones revived.
    svc.Undo();
    EXPECT_EQ(CountEntities(*world), 4u);
    for (const auto& clone : dup.Clones)
        EXPECT_TRUE(world->IsValid(clone));

    // Undo duplicate: clones gone, originals untouched.
    svc.Undo();
    EXPECT_EQ(CountEntities(*world), 2u);
    for (const auto& clone : dup.Clones)
        EXPECT_FALSE(world->IsValid(clone));
    ASSERT_TRUE(world->IsValid(dup.OriginalRoot));
    EXPECT_EQ(CaptureTransformBytes(*world, dup.OriginalRoot), rootBytesBefore);

    // Redo duplicate: same handles back.
    svc.Redo();
    EXPECT_EQ(CountEntities(*world), 4u);
    for (const auto& clone : dup.Clones)
        EXPECT_TRUE(world->IsValid(clone));

    // Redo delete: clones gone again.
    svc.Redo();
    EXPECT_EQ(CountEntities(*world), 2u);
    for (const auto& clone : dup.Clones)
        EXPECT_FALSE(world->IsValid(clone));
}

TEST_F(EntityDuplicateTests, SelectionCallbacksFireAfterWorldMutation)
{
    World* world = GetWorld();

    const DuplicatedSubtree dup = BuildAndDuplicateParentChild(*world);
    ASSERT_TRUE(dup.CloneRoot.IsValid());

    int restoredCalls = 0;
    int removedCalls = 0;
    bool removedSawClonesGone = false;
    bool restoredSawClonesAlive = false;
    const EntityHandle cloneRoot = dup.CloneRoot;

    UndoRedoService svc;
    svc.CommitAlreadyApplied(std::make_unique<DuplicateEntitiesCommand>(
        "Duplicate Entity", NewEntitiesKind::Duplicated, world, nullptr, dup.Clones,
        [&]()
        {
            ++restoredCalls;
            restoredSawClonesAlive = world->IsValid(cloneRoot);
        },
        [&]()
        {
            ++removedCalls;
            removedSawClonesGone = !world->IsValid(cloneRoot);
        }));

    // Commit of an already-applied duplication runs neither callback — the call
    // site applies the initial selection itself.
    EXPECT_EQ(restoredCalls, 0);
    EXPECT_EQ(removedCalls, 0);

    svc.Undo();
    EXPECT_EQ(removedCalls, 1);
    EXPECT_EQ(restoredCalls, 0);
    EXPECT_TRUE(removedSawClonesGone);

    svc.Redo();
    EXPECT_EQ(removedCalls, 1);
    EXPECT_EQ(restoredCalls, 1);
    EXPECT_TRUE(restoredSawClonesAlive);
}

// A skinned model instance is several entities — submeshes and imported bone
// nodes — whose SkeletonRefs all name ONE reference-counted SkeletonStore
// runtime (SkeletonStore.h ownership rule). Duplicating the instance must
// produce a SECOND instance: its own runtime, so the two animate
// independently, with the clone's entities sharing that one runtime exactly
// as the original's entities share theirs.
class SkinnedEntityDuplicateTests : public SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        auto& store = SkeletonStore::Instance();
        m_SkelId = store.CreateSkeleton(3);
        auto* skel = store.Get(m_SkelId);
        ASSERT_NE(skel, nullptr);
        skel->SkinJointCount = 3;
        skel->JointNodes = {0, 1, 2};

        // Mirrors the engine's hook (Engine/Source/Engine/Rendering/RenderWorldHooks.cpp): a live
        // SkeletonRef owns one reference, dropped when the component goes.
        m_World.RegisterOnRemove<SkeletonRef>([](SkeletonRef& ref) {
            if (ref.runtimeId != 0)
                SkeletonStore::Instance().ReleaseRuntime(ref.runtimeId);
        });
    }

    // ModelEntityFactory's spawn shape: one runtime, a root and one child
    // naming it, each holding one reference.
    void SpawnSkinnedInstance(SkeletonRuntimeKind kind = SkeletonRuntimeKind::Skin)
    {
        auto& store = SkeletonStore::Instance();
        m_RuntimeId = store.CreateRuntime(m_SkelId, kind);

        m_Root = CreateNamedTransformEntity(m_World, "Skinned", Vector3(1.0f, 2.0f, 3.0f));
        m_Child = CreateNamedTransformEntity(m_World, "SkinnedChild", Vector3(0.0f, 1.0f, 0.0f));
        m_World.ProcessCommands();
        m_World.AddComponentImmediate(m_Child, Parent{m_Root});

        SkeletonRef ref{};
        ref.skeletonId = m_SkelId;
        ref.runtimeId = m_RuntimeId;
        for (EntityHandle e : {m_Root, m_Child})
        {
            m_World.AddComponentImmediate(e, ref);
            store.RetainRuntime(m_RuntimeId);
        }
        store.ReleaseRuntime(m_RuntimeId); // construction reference
    }

    std::vector<EntityHandle> DuplicateInstance()
    {
        const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(m_World, {m_Root});
        EXPECT_EQ(duplicate.NewRoots.size(), 1u);
        if (duplicate.NewRoots.empty())
            return {};
        return DeleteEntitiesCommand::CollectSubtree(m_World, duplicate.NewRoots.front());
    }

    std::uint32_t RuntimeOf(EntityHandle e) const
    {
        const auto* ref = m_World.GetComponent<SkeletonRef>(e);
        return ref ? ref->runtimeId : 0u;
    }

    World m_World;
    std::uint32_t m_SkelId = 0;
    std::uint32_t m_RuntimeId = 0;
    EntityHandle m_Root{};
    EntityHandle m_Child{};
};

TEST_F(SkinnedEntityDuplicateTests, DuplicateGetsItsOwnRuntimeSharedAcrossItsSubtree)
{
    auto& store = SkeletonStore::Instance();

    SpawnSkinnedInstance();
    ASSERT_NE(m_RuntimeId, 0u);
    ASSERT_EQ(store.GetRuntimeRefCount(m_RuntimeId), 2u);

    const auto clones = DuplicateInstance();
    ASSERT_EQ(clones.size(), 2u);

    const std::uint32_t cloneRuntime = RuntimeOf(clones[0]);
    ASSERT_NE(cloneRuntime, 0u) << "the clone lost its skeleton binding entirely";
    EXPECT_NE(cloneRuntime, m_RuntimeId)
        << "the clone shares the original's runtime — one pose for two instances";
    EXPECT_EQ(RuntimeOf(clones[1]), cloneRuntime)
        << "the clone's own entities must share ONE runtime, as the original's do";

    for (EntityHandle e : clones)
    {
        const auto* ref = m_World.GetComponent<SkeletonRef>(e);
        ASSERT_NE(ref, nullptr);
        EXPECT_EQ(ref->skeletonId, m_SkelId) << "the clone must keep the shared skeleton data";
    }

    // Reference accounting: two components on each side, two references each.
    EXPECT_EQ(store.GetRuntimeRefCount(m_RuntimeId), 2u)
        << "duplicating changed the ORIGINAL instance's reference count";
    EXPECT_EQ(store.GetRuntimeRefCount(cloneRuntime), 2u)
        << "the clone's two SkeletonRefs must hold exactly two references";
}

// The user-visible defect: duplicate a skinned model, delete the original, and
// the duplicate must still animate.
TEST_F(SkinnedEntityDuplicateTests, DeletingTheOriginalLeavesTheDuplicateIntact)
{
    auto& store = SkeletonStore::Instance();

    SpawnSkinnedInstance();
    const auto clones = DuplicateInstance();
    ASSERT_EQ(clones.size(), 2u);
    const std::uint32_t cloneRuntime = RuntimeOf(clones[0]);
    ASSERT_NE(cloneRuntime, 0u);

    m_World.DestroyEntityImmediate(m_Child);
    m_World.DestroyEntityImmediate(m_Root);

    EXPECT_EQ(store.GetRuntime(m_RuntimeId), nullptr)
        << "the original's runtime should be freed once its last SkeletonRef goes";
    ASSERT_NE(store.GetRuntime(cloneRuntime), nullptr)
        << "deleting the original freed the runtime the duplicate still names";
    EXPECT_EQ(store.GetRuntimeSkeletonId(cloneRuntime), m_SkelId);
    EXPECT_EQ(store.GetRuntimeRefCount(cloneRuntime), 2u);

    // A spawn after the delete must not be handed the clone's live slot.
    store.ReclaimRetiredRuntimes();
    const std::uint32_t intruder = store.CreateRuntime(m_SkelId);
    EXPECT_NE(intruder, cloneRuntime)
        << "the clone's runtime was on the free list while the clone still named it";
    store.ReleaseRuntime(intruder);
}

// The duplicate appears already posed, rather than snapping to bind pose until
// something re-evaluates the animation.
TEST_F(SkinnedEntityDuplicateTests, DuplicateStartsFromTheOriginalPose)
{
    auto& store = SkeletonStore::Instance();

    SpawnSkinnedInstance();
    auto* originalPose = store.GetRuntime(m_RuntimeId);
    ASSERT_NE(originalPose, nullptr);
    ASSERT_GE(originalPose->CompactSkinMatrices.size(), 14u);
    originalPose->CompactSkinMatrices.Write()[13] = 4.25f;

    const auto clones = DuplicateInstance();
    ASSERT_EQ(clones.size(), 2u);
    const std::uint32_t cloneRuntime = RuntimeOf(clones[0]);
    ASSERT_NE(cloneRuntime, 0u);

    auto* clonePose = store.GetRuntime(cloneRuntime);
    ASSERT_NE(clonePose, nullptr);
    ASSERT_EQ(clonePose->CompactSkinMatrices.size(), originalPose->CompactSkinMatrices.size());
    EXPECT_FLOAT_EQ(clonePose->CompactSkinMatrices[13], 4.25f)
        << "the duplicate did not inherit the pose it was duplicated from";

    // Independent storage, not an alias: posing one must not move the other.
    clonePose->CompactSkinMatrices.Write()[13] = 9.5f;
    EXPECT_FLOAT_EQ(originalPose->CompactSkinMatrices[13], 4.25f);

    // Per-frame atlas bookkeeping is NOT inherited — those offsets name slots
    // the atlas owns for the original this frame.
    EXPECT_FALSE(clonePose->PrevAtlasPaletteValid);
    EXPECT_EQ(clonePose->AtlasPaletteOffsetBones, 0u);
}

// A copy of a model whose runtime holds only a pose gets a runtime of the same kind, with no palette and no watch: the
// resolve pass owns each watch, and a watch that no resolve pass holds is never released.
TEST_F(SkinnedEntityDuplicateTests, ACopiedModelKeepsItsRuntimeKindAndTakesNoWatch)
{
    auto& store = SkeletonStore::Instance();

    SpawnSkinnedInstance(SkeletonRuntimeKind::Pose);
    auto* original = store.GetRuntime(m_RuntimeId);
    ASSERT_NE(original, nullptr);
    original->WatchedBones = {{1u}};
    original->WatchedBoneInMesh = {GameEngine::Mathematics::Matrix4x4::Identity()};
    original->WatchedBoneInMesh[0][3][1] = 2.5f;
    original->WatchedFrame = 7u;
    original->WatchedSkeletonId = m_SkelId;

    const auto clones = DuplicateInstance();
    ASSERT_EQ(clones.size(), 2u);
    const std::uint32_t cloneRuntime = RuntimeOf(clones[0]);
    ASSERT_NE(cloneRuntime, 0u);
    ASSERT_NE(cloneRuntime, m_RuntimeId);

    EXPECT_EQ(store.GetRuntimeKind(cloneRuntime), SkeletonRuntimeKind::Pose);
    const auto* clone = store.GetRuntime(cloneRuntime);
    ASSERT_NE(clone, nullptr);
    EXPECT_TRUE(clone->CompactSkinMatrices.empty()) << "the copy of a Pose runtime holds a palette";
    EXPECT_TRUE(clone->WatchedBones.empty()) << "the copy holds a watch that no resolve pass releases";
    EXPECT_TRUE(clone->WatchedBoneInMesh.empty());
    EXPECT_EQ(clone->WatchedFrame, 0u);
    EXPECT_EQ(clone->WatchedSkeletonId, 0u);
}

// A copy of a model with a socket of its own gets its watch from the resolve pass, as the original did.
TEST_F(SkinnedEntityDuplicateTests, ACopiedModelWithASocketGetsItsWatchFromTheResolvePass)
{
    auto& store = SkeletonStore::Instance();
    auto* skeleton = store.Get(m_SkelId);
    skeleton->Parent = {-1, 0, 1};
    skeleton->RestTranslation = {0, 0, 0, 0, 1, 0, 0, 1, 0};
    skeleton->RestRotation = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    skeleton->RestScale = {1, 1, 1, 1, 1, 1, 1, 1, 1};
    skeleton->BoneNames = {"Root", "Spine", "Hand"};
    skeleton->BuildBoneNameLookup();
    SpawnSkinnedInstance(SkeletonRuntimeKind::Pose);
    const EntityHandle socket = m_World.CreateEntity();
    m_World.AddComponentImmediate(socket, Parent{m_Root});
    BoneSocket hand{};
    hand.SetBoneName("Hand");
    m_World.AddComponentImmediate(socket, hand);
    BoneSocketResolveSystem resolve(std::make_shared<BoneSocketResolutions>());
    resolve.Update(m_World, 0.0f);
    ASSERT_EQ(store.GetRuntime(m_RuntimeId)->WatchedBones.size(), 1u) << "premise: the original watches its socket";

    const auto clones = DuplicateInstance();
    ASSERT_EQ(clones.size(), 3u);
    const std::uint32_t cloneRuntime = RuntimeOf(clones[0]);
    ASSERT_NE(cloneRuntime, 0u);
    ASSERT_NE(cloneRuntime, m_RuntimeId);
    ASSERT_TRUE(store.GetRuntime(cloneRuntime)->WatchedBones.empty()) << "premise: the copy takes no watch";

    resolve.Update(m_World, 0.0f);
    const auto& watched = store.GetRuntime(cloneRuntime)->WatchedBones;
    ASSERT_EQ(watched.size(), 1u) << "the copied socket's bone is not watched on the copy's runtime";
    EXPECT_EQ(watched[0].Bone, 2u);
    EXPECT_EQ(store.GetRuntime(m_RuntimeId)->WatchedBones.size(), 1u) << "the copy took the original's watch";
}

namespace
{

// What a producer writes for a model whose Spine and Hand hang below Root: every palette row and watched frame, with
// Root turned by `turn` radians about Z.
void ProduceHangingPose(std::uint32_t runtimeId, float turn)
{
    auto& store = SkeletonStore::Instance();
    const glm::mat4 root = glm::rotate(glm::mat4(1.0f), turn, glm::vec3(0.0f, 0.0f, 1.0f));
    const glm::mat4 frames[3] = {root, glm::translate(root, glm::vec3(0.0f, -0.1f, 0.0f)),
                                 glm::translate(root, glm::vec3(0.0f, -0.2f, 0.0f))};
    std::vector<float>& rows = *store.WriteRuntimePalette(runtimeId);
    rows.resize(3u * 16u);
    for (std::uint32_t bone = 0; bone < 3u; ++bone)
    {
        const glm::mat4 row = frames[bone] * glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.1f * bone, 0.0f));
        std::copy_n(&row[0][0], 16, rows.data() + bone * 16u);
    }
    auto& runtime = *store.GetRuntime(runtimeId);
    for (size_t watched = 0; watched < runtime.WatchedBones.size(); ++watched)
        runtime.WatchedBoneInMesh[watched] =
            GameEngine::Mathematics::Matrix4x4(frames[runtime.WatchedBones[watched].Bone]);
    ++runtime.WatchedFrame;
}

glm::vec3 WatchedPlaceOf(std::uint32_t runtimeId, std::uint32_t bone)
{
    const auto& runtime = *SkeletonStore::Instance().GetRuntime(runtimeId);
    for (size_t watched = 0; watched < runtime.WatchedBones.size(); ++watched)
        if (runtime.WatchedBones[watched].Bone == bone)
            return glm::vec3(runtime.WatchedBoneInMesh[watched].GetGLM()[3]);
    return glm::vec3(0.0f);
}

// The fields that the test gives the chain and the shape come back; the resolve state is not saved.
void ExpectSwingFieldsAndPendingState(World& world, std::uint32_t chainCount)
{
    std::uint32_t chains = 0;
    world.Query<GameEngine::ECS::Read<SwingChain>, GameEngine::ECS::Read<SwingChainStatus>>().Each(
        [&](const SwingChain& chain, const SwingChainStatus& status) {
            ++chains;
            EXPECT_EQ(chain.RootBoneNameView(), "Spine");
            EXPECT_EQ(chain.LastBoneNameView(), "Hand");
            EXPECT_EQ(chain.Kind, GameEngine::Animation::SwingKind::Tail);
            EXPECT_EQ(chain.Weight, 0.75f);
            EXPECT_EQ(chain.LargestSwingDegrees, 50.0f);
            EXPECT_EQ(chain.SideGroup, 3u);
            EXPECT_EQ(status.State, SwingBindState::Pending) << "the state of the chain was saved";
        });
    EXPECT_EQ(chains, chainCount);
    std::uint32_t shapes = 0;
    world.Query<GameEngine::ECS::Read<SwingShape>, GameEngine::ECS::Read<SwingShapeStatus>>().Each(
        [&](const SwingShape& shape, const SwingShapeStatus& status) {
            ++shapes;
            EXPECT_EQ(shape.BoneNameView(), "Root");
            EXPECT_EQ(shape.Kind, GameEngine::Animation::BodyShapeKind::Sphere);
            EXPECT_EQ(shape.Start.x, 0.5f);
            EXPECT_EQ(shape.RadiusMeters, 0.02f);
            EXPECT_EQ(status.State, SwingBindState::Pending) << "the state of the shape was saved";
        });
    EXPECT_EQ(shapes, chainCount);
}

} // namespace

// A swing chain and its body shape keep their fields through a scene save and load, a copy and a prefab, and their
// resolve state is not saved. The copy gets its own runtime, so each model swings on its own.
TEST_F(SkinnedEntityDuplicateTests, ASwingChainAndItsShapeKeepTheirFieldsAndEachCopySwingsOnItsOwn)
{
    auto& store = SkeletonStore::Instance();
    auto* skeleton = store.Get(m_SkelId);
    skeleton->Parent = {-1, 0, 1};
    skeleton->RestTranslation = {0, 0, 0, 0, -0.1f, 0, 0, -0.1f, 0};
    skeleton->RestRotation = {0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    skeleton->RestScale = {1, 1, 1, 1, 1, 1, 1, 1, 1};
    skeleton->InverseBind.assign(3u * 16u, 0.0f);
    for (std::uint32_t bone = 0; bone < 3u; ++bone)
    {
        const glm::mat4 inverseBind = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.1f * bone, 0.0f));
        std::copy_n(&inverseBind[0][0], 16, skeleton->InverseBind.data() + bone * 16u);
    }
    skeleton->BoneNames = {"Root", "Spine", "Hand"};
    skeleton->BuildBoneNameLookup();
    SpawnSkinnedInstance();
    m_World.AddComponentImmediate(m_Root, WorldTransform{});
    const EntityHandle braid = CreateNamedTransformEntity(m_World, "Braid", Vector3());
    const EntityHandle body = CreateNamedTransformEntity(m_World, "Body", Vector3());
    m_World.ProcessCommands();
    SwingChain chain{};
    chain.SetRootBoneName("Spine");
    chain.SetLastBoneName("Hand");
    chain.Kind = GameEngine::Animation::SwingKind::Tail;
    chain.Weight = 0.75f;
    chain.LargestSwingDegrees = 50.0f;
    chain.SideGroup = 3;
    SwingShape shape{};
    shape.SetBoneName("Root");
    shape.Kind = GameEngine::Animation::BodyShapeKind::Sphere;
    shape.Start = Vector3(0.5f, 0.0f, 0.0f);
    shape.RadiusMeters = 0.02f;
    m_World.AddComponentImmediate(braid, Parent{m_Root});
    m_World.AddComponentImmediate(braid, chain);
    m_World.AddComponentImmediate(body, Parent{m_Root});
    m_World.AddComponentImmediate(body, shape);

    const auto clones = DuplicateInstance();
    ASSERT_EQ(clones.size(), 4u);
    const std::uint32_t cloneRuntime = RuntimeOf(clones[0]);
    ASSERT_NE(cloneRuntime, 0u);
    ASSERT_NE(cloneRuntime, m_RuntimeId);

    // The original's root shakes; the copy's holds still.
    auto resolutions = std::make_shared<BoneSocketResolutions>();
    BoneSocketResolveSystem resolve(resolutions);
    SwingChainSystem swing(resolutions, nullptr);
    for (int frame = 0; frame < 30; ++frame)
    {
        m_World.SwapLifecycleEvents();
        resolve.Update(m_World, 0.0f);
        ProduceHangingPose(m_RuntimeId, 0.8f * std::sin(static_cast<float>(frame) * 0.4f));
        ProduceHangingPose(cloneRuntime, 0.0f);
        swing.Update(m_World, 1.0f / 60.0f);
    }
    std::uint32_t bound = 0;
    m_World.Query<GameEngine::ECS::Read<SwingChainStatus>>().Each(
        [&](const SwingChainStatus& status) { bound += status.State == SwingBindState::Bound ? 1u : 0u; });
    ASSERT_EQ(bound, 2u) << "premise: the chain and its copy are on joints";
    const glm::mat4 shaken = glm::rotate(glm::mat4(1.0f), 0.8f * std::sin(29.0f * 0.4f), glm::vec3(0.0f, 0.0f, 1.0f));
    EXPECT_GT(glm::length(WatchedPlaceOf(m_RuntimeId, 2u) - glm::vec3(shaken * glm::vec4(0.0f, -0.2f, 0.0f, 1.0f))),
              1.0e-3f) << "the original does not swing";
    EXPECT_LT(glm::length(WatchedPlaceOf(cloneRuntime, 2u) - glm::vec3(0.0f, -0.2f, 0.0f)), 1.0e-5f)
        << "the copy swings with the original";

    const GameEngine::TestUtils::ScopedTempDir sceneDir{
        GameEngine::TestUtils::MakeUniqueTempDirectory("GameEngine_SwingChainSave")};
    const auto scenePath = sceneDir.Path() / "swing.scene";
    ASSERT_TRUE(GameEngine::Scene::WriteSceneFile(m_World, scenePath, GameEngine::Scene::SceneWriteOptions{}));
    World loaded;
    ASSERT_TRUE(GameEngine::Scene::ReadSceneInto(loaded, scenePath, GameEngine::Scene::SceneReadOptions{}));
    ExpectSwingFieldsAndPendingState(loaded, 2u);

    const std::filesystem::path folder =
        GameEngine::EngineCore::GetInstance().GetAssetManager().GetAssetRoot() /
        ("ge_swing_prefab_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(folder);
    std::string error;
    const GameEngine::GUID prefab =
        GameEngine::Scene::CreatePrefab(m_World, clones[0], folder / "Knight.prefab", error).Prefab;
    ASSERT_FALSE(prefab.IsNull()) << error;
    World placedWorld;
    ASSERT_TRUE(GameEngine::Scene::PlacePrefab(placedWorld, prefab, Transform{}, EntityHandle{}).IsValid());
    placedWorld.ProcessCommands();
    ExpectSwingFieldsAndPendingState(placedWorld, 1u);
    std::error_code removeError;
    std::filesystem::remove_all(folder, removeError);
}

TEST_F(SkinnedEntityDuplicateTests, DuplicateUndoRedoCyclesKeepTheReferenceCountExact)
{
    auto& store = SkeletonStore::Instance();

    SpawnSkinnedInstance();
    const auto clones = DuplicateInstance();
    ASSERT_EQ(clones.size(), 2u);
    const std::uint32_t cloneRuntime = RuntimeOf(clones[0]);
    ASSERT_NE(cloneRuntime, 0u);

    UndoRedoService svc;
    svc.CommitAlreadyApplied(std::make_unique<DuplicateEntitiesCommand>(
        "Duplicate Entity", NewEntitiesKind::Duplicated, &m_World, nullptr, clones,
        std::function<void()>{}, std::function<void()>{}));

    for (int cycle = 0; cycle < 3; ++cycle)
    {
        svc.Undo();
        EXPECT_EQ(store.GetRuntimeRefCount(cloneRuntime), 2u)
            << "cycle " << cycle << ": the pending redo must hold what the clones held";
        EXPECT_NE(store.GetRuntime(cloneRuntime), nullptr)
            << "cycle " << cycle << ": undoing the duplicate freed a runtime redo will name";

        svc.Redo();
        ASSERT_TRUE(m_World.IsValid(clones[0])) << "cycle " << cycle;
        EXPECT_EQ(RuntimeOf(clones[0]), cloneRuntime) << "cycle " << cycle;
        EXPECT_EQ(store.GetRuntimeRefCount(cloneRuntime), 2u) << "cycle " << cycle;
    }

    // The original is untouched by the whole sequence.
    EXPECT_EQ(store.GetRuntimeRefCount(m_RuntimeId), 2u);

    for (EntityHandle e : clones)
        m_World.DestroyEntityImmediate(e);
    EXPECT_EQ(store.GetRuntime(cloneRuntime), nullptr)
        << "the duplicate's runtime leaked once its entities were gone";

    // Destroying the clones must not have reached the original. Without these,
    // an aliasing duplicate satisfies the assertion above by driving the ONE
    // shared runtime to zero — the original's two live entities are left naming
    // a freed runtime and the test passes because of the defect it pins.
    EXPECT_NE(store.GetRuntime(m_RuntimeId), nullptr)
        << "destroying the duplicate freed the runtime the ORIGINAL still names";
    EXPECT_EQ(store.GetRuntimeRefCount(m_RuntimeId), 2u)
        << "the original's two SkeletonRefs must still hold exactly two references";
}

EntityHandle DuplicateOnce(World& world, EntityHandle root)
{
    const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(world, {root});
    EXPECT_EQ(duplicate.NewRoots.size(), 1u);
    if (duplicate.NewRoots.empty())
        return {};
    return duplicate.NewRoots.front();
}

// ---------------------------------------------------------------------------
// Terrain and physics runtimes are NOT reference counted: one owner, freed on
// release. A byte-copied handle pair therefore still RESOLVES — it names the
// source's live resource — so a copy that keeps it frees the original's terrain
// or Jolt body the moment the copy is released. Two keystrokes reach that:
// Ctrl+D then Ctrl+Z, where the undo is a preserve-handle destroy of the clones
// and every removal hook fires against handles the clone never owned.
//
// The repair zeroes the copy's pairs, which is also the provisioning systems'
// "not provisioned yet" state, so the copy builds its own.
// ---------------------------------------------------------------------------

using GameEngine::Components::Terrain;
using GameEngine::Components::TerrainPageCollider;
using GameEngine::Components::TerrainPlanetPageCollider;
using GameEngine::TerrainECS::TerrainService;

GameEngine::Terrain::TerrainConfig SingleTerrainConfig()
{
    GameEngine::Terrain::TerrainConfig cfg{};
    cfg.HeightmapWidth = 129;
    cfg.HeightmapHeight = 129;
    cfg.WorldSizeX = 256.0f;
    cfg.WorldSizeZ = 256.0f;
    cfg.HeightScale = 64.0f;
    cfg.LODLevels = 4;
    return cfg;
}

GameEngine::TerrainECS::TiledTerrainConfig MakeTiledTerrainConfig()
{
    GameEngine::TerrainECS::TiledTerrainConfig cfg{};
    cfg.WorldSizeX = 4096.0f;
    cfg.WorldSizeZ = 4096.0f;
    cfg.HeightScale = 256.0f;
    cfg.SamplesPerMeter = 2.0f;
    return cfg;
}

// Commit the duplication as the editor does and undo it — the Ctrl+D / Ctrl+Z
// pair, through the real command objects.
void UndoADuplicationOf(World& world, EntityHandle cloneRoot)
{
    UndoRedoService undo;
    undo.CommitAlreadyApplied(std::make_unique<DuplicateEntitiesCommand>(
        "Duplicate Entity", NewEntitiesKind::Duplicated, &world, nullptr,
        DeleteEntitiesCommand::CollectSubtree(world, cloneRoot),
        std::function<void()>{}, std::function<void()>{}));
    undo.Undo();
}

class TerrainEntityDuplicateTests : public SharedEditorEngineTest
{
protected:
    // Shared with TerrainEntityUndoResolutionTests in this binary, which also
    // leaves the service up: shutting it down here would pull it out from under
    // whichever of the two runs second.
    void SetUp() override
    {
        if (!TerrainService::IsInitialized())
            TerrainService::Initialize();
    }

    static EntityHandle CreateTerrainEntity(World& world, GameEngine::TerrainECS::TerrainHandle handle)
    {
        const auto entity = world.CreateEntity();
        Terrain t{};
        t.SizeX = 256.0f;
        t.SizeZ = 256.0f;
        t.HeightScale = 64.0f;
        t.TerrainDataHandle = handle.Index;
        t.TerrainDataGeneration = handle.Generation;
        world.AddComponentImmediate(entity, t);
        return entity;
    }

    static EntityHandle CreateTiledTerrainEntity(World& world,
                                                 GameEngine::TerrainECS::TiledTerrainHandle handle)
    {
        const auto entity = world.CreateEntity();
        Terrain t{};
        t.SizeX = 4096.0f;
        t.SizeZ = 4096.0f;
        t.SamplesPerMeter = 2.0f;
        t.TiledTerrainHandle = handle.Index;
        t.TiledTerrainGeneration = handle.Generation;
        world.AddComponentImmediate(entity, t);
        return entity;
    }

    static EntityHandle DuplicateOne(World& world, EntityHandle source)
    {
        const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(world, {source});
        EXPECT_EQ(duplicate.NewRoots.size(), 1u);
        return duplicate.NewRoots.empty() ? EntityHandle{} : duplicate.NewRoots.front();
    }
};

TEST_F(TerrainEntityDuplicateTests, DuplicateDoesNotInheritTheSourcesTerrainHandles)
{
    auto& svc = TerrainService::Get();
    World world;
    GameEngine::TerrainECS::RegisterTerrainWorldHooks(world);

    const auto handle = svc.CreateTerrain(SingleTerrainConfig());
    const auto original = CreateTerrainEntity(world, handle);

    const auto clone = DuplicateOne(world, original);
    ASSERT_TRUE(clone.IsValid());

    const auto* cloned = world.GetComponent<Terrain>(clone);
    ASSERT_NE(cloned, nullptr);
    EXPECT_EQ(cloned->TerrainDataHandle, 0u)
        << "the copy names the source's TerrainService slot without owning it";
    EXPECT_EQ(cloned->TerrainDataGeneration, 0u);

    // The authoring fields are what the copy re-provisions from, so they must
    // survive the repair.
    EXPECT_FLOAT_EQ(cloned->SizeX, 256.0f);
    EXPECT_FLOAT_EQ(cloned->HeightScale, 64.0f);

    // The source keeps its terrain: repair reads only the copy.
    const auto* survivor = world.GetComponent<Terrain>(original);
    ASSERT_NE(survivor, nullptr);
    EXPECT_EQ(survivor->TerrainDataHandle, handle.Index);
    EXPECT_NE(svc.GetTerrainData(handle), nullptr);
}

// The two-keystroke defect: Ctrl+D, Ctrl+Z.
TEST_F(TerrainEntityDuplicateTests, UndoingADuplicateLeavesTheOriginalsTerrainAlive)
{
    auto& svc = TerrainService::Get();
    World world;
    GameEngine::TerrainECS::RegisterTerrainWorldHooks(world);

    const auto handle = svc.CreateTerrain(SingleTerrainConfig());
    const auto original = CreateTerrainEntity(world, handle);
    ASSERT_NE(svc.GetTerrainData(handle), nullptr);

    const auto clone = DuplicateOne(world, original);
    ASSERT_TRUE(clone.IsValid());

    UndoADuplicationOf(world, clone);

    ASSERT_FALSE(world.IsValid(clone)) << "undo must have destroyed the clone";
    EXPECT_NE(svc.GetTerrainData(handle), nullptr)
        << "undoing the duplicate destroyed the ORIGINAL entity's terrain";
    const auto* survivor = world.GetComponent<Terrain>(original);
    ASSERT_NE(survivor, nullptr);
    EXPECT_EQ(survivor->TerrainDataHandle, handle.Index);
    EXPECT_EQ(survivor->TerrainDataGeneration, handle.Generation);
}

// Deleting the duplicate outright, rather than undoing the duplication.
TEST_F(TerrainEntityDuplicateTests, DeletingTheDuplicateLeavesTheOriginalsTerrainAlive)
{
    auto& svc = TerrainService::Get();
    World world;
    GameEngine::TerrainECS::RegisterTerrainWorldHooks(world);

    const auto handle = svc.CreateTerrain(SingleTerrainConfig());
    const auto original = CreateTerrainEntity(world, handle);

    const auto clone = DuplicateOne(world, original);
    ASSERT_TRUE(clone.IsValid());
    world.DestroyEntityImmediate(clone);

    EXPECT_NE(svc.GetTerrainData(handle), nullptr)
        << "deleting the duplicate destroyed the ORIGINAL entity's terrain";
    const auto* survivor = world.GetComponent<Terrain>(original);
    ASSERT_NE(survivor, nullptr);
    EXPECT_EQ(survivor->TerrainDataHandle, handle.Index);
}

// Extraction zeroes TerrainDataHandle on a tiled terrain and carries only the
// tiled pair, so a repair that clears the single pair alone still aliases.
TEST_F(TerrainEntityDuplicateTests, UndoingADuplicateLeavesTheOriginalsTiledTerrainAlive)
{
    auto& svc = TerrainService::Get();
    World world;
    GameEngine::TerrainECS::RegisterTerrainWorldHooks(world);

    const auto tiled = svc.CreateTiledTerrain(MakeTiledTerrainConfig());
    const auto original = CreateTiledTerrainEntity(world, tiled);
    ASSERT_NE(svc.GetTiledTerrainData(tiled), nullptr);

    const auto clone = DuplicateOne(world, original);
    ASSERT_TRUE(clone.IsValid());
    const auto* cloned = world.GetComponent<Terrain>(clone);
    ASSERT_NE(cloned, nullptr);
    EXPECT_EQ(cloned->TiledTerrainHandle, 0u)
        << "the copy names the source's tiled store without owning it";
    EXPECT_EQ(cloned->TiledTerrainGeneration, 0u);

    UndoADuplicationOf(world, clone);

    EXPECT_NE(svc.GetTiledTerrainData(tiled), nullptr)
        << "undoing the duplicate destroyed the ORIGINAL entity's tiled terrain";
}

// A non-tiled terrain's heightfield collider lives on the terrain entity itself
// (TerrainPhysicsSystem's single-terrain block), so Ctrl+D copies it along with
// the Terrain component — and it carries a SECOND copy of the terrain handle.
// Zeroing only the Terrain pair would send the clone off to build its own
// terrain while its collider still named the source's heightfield.
//
// The editor attaches the shape at terrain-creation time, so this is reachable
// without ever entering Play.
TEST_F(TerrainEntityDuplicateTests, DuplicateDoesNotInheritTheSourcesHeightFieldCollider)
{
    auto& svc = TerrainService::Get();
    World world;
    GameEngine::TerrainECS::RegisterTerrainWorldHooks(world);

    const auto handle = svc.CreateTerrain(SingleTerrainConfig());
    const auto original = CreateTerrainEntity(world, handle);

    // As TerrainEntityProvisioning leaves it: the shape names the same terrain
    // the Terrain component does.
    GameEngine::Components::HeightFieldColliderShape shape{};
    shape.dataHandle = handle.Index;
    shape.dataGeneration = handle.Generation;
    shape.sizeX = 256.0f;
    shape.sizeZ = 256.0f;
    shape.heightScale = 64.0f;
    shape.lastBuiltVersion = 7;
    world.AddComponentImmediate(original, shape);

    const auto clone = DuplicateOne(world, original);
    ASSERT_TRUE(clone.IsValid());

    // Removed, not zeroed: TerrainPhysicsSystem provisions by presence and never
    // re-points an existing shape, so a zeroed one would never be rebuilt and the
    // clone would have no collision at all.
    EXPECT_EQ(world.GetComponent<GameEngine::Components::HeightFieldColliderShape>(clone), nullptr)
        << "the copy kept a heightfield collider naming the SOURCE's terrain data";

    // The source keeps its collider intact; the repair reads only the copy.
    const auto* sourceShape =
        world.GetComponent<GameEngine::Components::HeightFieldColliderShape>(original);
    ASSERT_NE(sourceShape, nullptr) << "the repair reached the ORIGINAL's collider";
    EXPECT_EQ(sourceShape->dataHandle, handle.Index);
    EXPECT_EQ(sourceShape->lastBuiltVersion, 7u);
    EXPECT_NE(svc.GetTerrainData(handle), nullptr);
}

// The per-page and per-face collider entities are runtime provisioning links
// that carry a heightfield physics handle. They are standalone roots rather
// than children of the terrain, so Ctrl+D reaches them only by selecting one
// directly — the hierarchy lists them, so that is a real two-keystroke path.
TEST_F(TerrainEntityDuplicateTests, DuplicateDoesNotInheritColliderPhysicsHandles)
{
    World world;
    GameEngine::TerrainECS::RegisterTerrainWorldHooks(world);

    const auto pageEntity = world.CreateEntity();
    TerrainPageCollider page{};
    page.TiledIndex = 7;
    page.TiledGeneration = 2;
    page.PageX = 3;
    page.PageZ = 4;
    page.PhysicsHandleIndex = 11;
    page.PhysicsHandleGeneration = 5;
    world.AddComponentImmediate(pageEntity, page);

    const auto planetPageEntity = world.CreateEntity();
    TerrainPlanetPageCollider planetPage{};
    planetPage.TerrainEntity = EntityHandle(9, 1);
    planetPage.Face = 4;
    planetPage.PageX = 21;
    planetPage.PageZ = 30;
    planetPage.PhysicsHandleIndex = 13;
    planetPage.PhysicsHandleGeneration = 6;
    world.AddComponentImmediate(planetPageEntity, planetPage);

    const auto pageClone = DuplicateOne(world, pageEntity);
    ASSERT_TRUE(pageClone.IsValid());
    const auto* clonedPage = world.GetComponent<TerrainPageCollider>(pageClone);
    ASSERT_NE(clonedPage, nullptr);
    EXPECT_EQ(clonedPage->PhysicsHandleIndex, 0u)
        << "the copy names the source page's heightfield physics handle";
    EXPECT_EQ(clonedPage->PhysicsHandleGeneration, 0u);
    EXPECT_EQ(clonedPage->PageX, 3u) << "only the runtime handle is cleared";

    const auto planetPageClone = DuplicateOne(world, planetPageEntity);
    ASSERT_TRUE(planetPageClone.IsValid());
    const auto* clonedPlanetPage = world.GetComponent<TerrainPlanetPageCollider>(planetPageClone);
    ASSERT_NE(clonedPlanetPage, nullptr);
    EXPECT_EQ(clonedPlanetPage->PhysicsHandleIndex, 0u)
        << "the copy names the source planet page's heightfield physics handle";
    EXPECT_EQ(clonedPlanetPage->PhysicsHandleGeneration, 0u);
    EXPECT_EQ(clonedPlanetPage->Face, 4u) << "only the runtime handle is cleared";
    EXPECT_EQ(clonedPlanetPage->PageX, 21u);

    // The originals are untouched.
    const auto* sourcePage = world.GetComponent<TerrainPageCollider>(pageEntity);
    ASSERT_NE(sourcePage, nullptr);
    EXPECT_EQ(sourcePage->PhysicsHandleIndex, 11u);
    const auto* sourcePlanetPage = world.GetComponent<TerrainPlanetPageCollider>(planetPageEntity);
    ASSERT_NE(sourcePlanetPage, nullptr);
    EXPECT_EQ(sourcePlanetPage->PhysicsHandleIndex, 13u);
}

// A copied PhysicsBody carries the ORIGINAL's body and shape handles, and those
// handles are valid — the original still owns them. PhysicsInitSystem's
// "already has a valid body" early return therefore provisions nothing for the
// copy, and PhysicsWritebackSystem then poses the copy from a body it does not
// own: the duplicate does not merely lack physics, it MOVES WITH the thing it
// was duplicated from.
//
// Runtime simulation systems are off in Edit mode, so the window is a duplicate
// taken while a body is live — during Play or Paused, which Ctrl+D allows.
class PhysicsEntityDuplicateTests : public SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        using GameEngine::PhysicsECS::PhysicsWorldService;
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();

        GameEngine::Physics::PhysicsWorldSettings settings{};
        settings.gravity = GameEngine::Physics::Vector3(0.0f, -9.81f, 0.0f);
        settings.numThreads = 1;
        settings.maxBodies = 1024;
        settings.maxBodyPairs = 1024;
        settings.maxContactConstraints = 1024;
        settings.tempAllocatorBytes = 16u * 1024u * 1024u;
        PhysicsWorldService::Initialize(settings, nullptr);
    }

    void TearDown() override
    {
        using GameEngine::PhysicsECS::PhysicsWorldService;
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();
    }

    // Authoring components only, exactly what a scene carries: the handles are
    // PhysicsInitSystem's to provision.
    EntityHandle CreatePhysicsEntity(const Vector3& position)
    {
        const EntityHandle e = CreateNamedTransformEntity(m_World, "Body", position);
        m_World.ProcessCommands();

        WorldTransform wt{};
        const Transform local =
            Transform::FromTRS(WorldPosition::FromVector3(position), Quaternion(1.0f, 0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f));
        wt.Position = local.Position;
        wt.Basis = local.Basis;
        m_World.AddComponentImmediate(e, wt);

        m_World.AddComponentImmediate(e, PhysicsCollider{});

        SphereColliderShape sphere{};
        sphere.radius = 0.5f;
        m_World.AddComponentImmediate(e, sphere);

        PhysicsBody body{};
        body.motionType = GameEngine::Physics::MotionType::Dynamic;
        body.mass = 2.5f;
        body.gravityScale = 0.75f;
        m_World.AddComponentImmediate(e, body);
        return e;
    }

    void RunInit() { m_Init.Update(m_World, 1.0f / 60.0f); }
    void RunWriteback() { m_Writeback.Update(m_World, 1.0f / 60.0f); }

    bool HasLiveBody(EntityHandle e) const
    {
        auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
        const auto* body = m_World.GetComponent<PhysicsBody>(e);
        return pw && body && body->initialized && pw->IsBodyValid(body->body) &&
               pw->IsShapeValid(body->shape);
    }

    void MoveTo(EntityHandle e, const Vector3& position)
    {
        const Transform local =
            Transform::FromTRS(WorldPosition::FromVector3(position), Quaternion(1.0f, 0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f));
        m_World.AddComponentImmediate(e, local);

        WorldTransform wt{};
        if (const auto* existing = m_World.GetComponent<WorldTransform>(e))
            wt = *existing;
        wt.Position = local.Position;
        wt.Basis = local.Basis;
        ++wt.Version;
        m_World.AddComponentImmediate(e, wt);
    }

    Vector3 WorldPositionOf(EntityHandle e) const
    {
        const auto* wt = m_World.GetComponent<WorldTransform>(e);
        if (!wt)
            return Vector3(0.0f, 0.0f, 0.0f);
        return wt->GetPosition() - WorldPosition{};
    }

    World m_World;
    GameEngine::PhysicsECS::PhysicsInitSystem m_Init;
    GameEngine::PhysicsECS::PhysicsWritebackSystem m_Writeback;
};

TEST_F(PhysicsEntityDuplicateTests, DuplicateArrivesOwningNoBody)
{
    const EntityHandle original = CreatePhysicsEntity(Vector3(0.0f, 5.0f, 0.0f));
    RunInit();
    // Precondition, not decoration: the defect needs the original to hold a
    // LIVE body. Duplicate before one exists and the copied handles are dead,
    // both entities rebuild, and every assertion below passes on broken code.
    ASSERT_TRUE(HasLiveBody(original)) << "the fixture never gave the original a body";

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());

    const auto* body = m_World.GetComponent<PhysicsBody>(clone);
    ASSERT_NE(body, nullptr);
    EXPECT_FALSE(body->initialized) << "the copy claims to be provisioned";
    EXPECT_FALSE(body->body.IsValid()) << "the copy names the original's body";
    EXPECT_FALSE(body->shape.IsValid()) << "the copy names the original's shape";
    // Two more fields that a copy forgets are gated where a fixture can actually
    // set them: childShapeCount by DuplicatingACompoundLeavesTheOriginalsChildShapesAlone
    // (a second collider), hasPrevPhysicsTransform by
    // DuplicateIsNotBlendedFromTheOriginalsPreviousPose (a mid-step alpha). Asserting
    // them here would only restate this fixture's single-sphere, never-stepped
    // starting state.

    // Authoring data is not runtime state; clearing the handles must not reset it.
    const auto* originalBody = m_World.GetComponent<PhysicsBody>(original);
    ASSERT_NE(originalBody, nullptr);
    EXPECT_EQ(body->motionType, originalBody->motionType);
    EXPECT_FLOAT_EQ(body->mass, originalBody->mass);
    EXPECT_FLOAT_EQ(body->gravityScale, originalBody->gravityScale);
    EXPECT_EQ(Entity(&m_World, clone).IsEnabled<PhysicsBody>(), Entity(&m_World, original).IsEnabled<PhysicsBody>());
}

TEST_F(PhysicsEntityDuplicateTests, DuplicateGetsItsOwnBodyAndLeavesTheOriginalsAlone)
{
    auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
    ASSERT_NE(pw, nullptr);

    const EntityHandle original = CreatePhysicsEntity(Vector3(0.0f, 5.0f, 0.0f));
    RunInit();
    ASSERT_TRUE(HasLiveBody(original)) << "the fixture never gave the original a body";
    const auto originalBodyHandle = m_World.GetComponent<PhysicsBody>(original)->body;
    const auto originalShapeHandle = m_World.GetComponent<PhysicsBody>(original)->shape;

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());
    RunInit();

    // The original is untouched. This is what a repair that clears `initialized`
    // but leaves the copied handles breaks: the copy stops taking the early
    // return, falls into the rebuild path, and destroys what it names — which
    // is the original's body, shape and compound children.
    const auto* originalAfter = m_World.GetComponent<PhysicsBody>(original);
    ASSERT_NE(originalAfter, nullptr);
    EXPECT_EQ(originalAfter->body.Value(), originalBodyHandle.Value())
        << "duplicating re-provisioned the ORIGINAL's body";
    EXPECT_TRUE(pw->IsBodyValid(originalAfter->body)) << "the copy destroyed the original's body";
    EXPECT_TRUE(pw->IsShapeValid(originalAfter->shape)) << "the copy destroyed the original's shape";

    // And the copy is simulated in its own right.
    //
    // The `initialized` / IsBodyValid pair below cannot fail in an unrepaired
    // world — the copy arrives holding the original's LIVE handles, so both are
    // satisfied by the defect itself. They are deliberately not the gate. They
    // guard the opposite failure: a repair that over-clears (or one that removes
    // the copy's PhysicsBody outright) leaves the duplicate with no body at all,
    // and only these two would notice. The EXPECT_NE pair below is what pins the
    // aliasing.
    const auto* cloneAfter = m_World.GetComponent<PhysicsBody>(clone);
    ASSERT_NE(cloneAfter, nullptr);
    EXPECT_TRUE(cloneAfter->initialized) << "PhysicsInitSystem never provisioned the duplicate";
    ASSERT_TRUE(pw->IsBodyValid(cloneAfter->body)) << "the duplicate has no body of its own";
    EXPECT_NE(cloneAfter->body.Value(), originalBodyHandle.Value())
        << "the duplicate shares the original's body — two entities, one rigid body";
    EXPECT_NE(cloneAfter->shape.Value(), originalShapeHandle.Value())
        << "the duplicate shares the original's shape";
}

// The undo entry is built the instant the duplicate is made — HierarchyPanel and
// SceneViewPanel both construct the command on the line after
// DuplicateEntitySubtreeRoots — and DeleteEntitiesCommand snapshots component
// bytes in its constructor. So the snapshot freezes the clone's PhysicsBody as
// this channel just left it: owning nothing. PhysicsInitSystem then gives the
// clone a real body a tick later, and Undo destroys the entity without freeing
// it. Redo replays "owns nothing" and a fresh body is built beside the stranded
// one.
//
// This fixture's world registers no removal hooks, so ReleasePhysicsOf
// is the only thing standing between the clone's body and that leak — which is
// what this gate is for. RegisterPhysicsWorldHooks would also free it, and
// DestroyingADuplicateUnderTheRemovalHookSparesTheOriginalsBody covers that
// route; the command may not lean on it, since not every world has hooks.
//
// The ORDER below is the whole test. Provision the clone before committing the
// command and the snapshot names the live body instead, Redo re-adopts it, and
// the count balances on its own — which is why deleting an already-simulated
// entity does not leak today, and why this gate has to reproduce the editor's
// ordering rather than a convenient one.
TEST_F(PhysicsEntityDuplicateTests, DuplicateUndoRedoCyclesKeepTheBodyCountExact)
{
    auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
    ASSERT_NE(pw, nullptr);

    const EntityHandle original = CreatePhysicsEntity(Vector3(0.0f, 5.0f, 0.0f));
    RunInit();
    ASSERT_TRUE(HasLiveBody(original)) << "the fixture never gave the original a body";
    const auto originalBodyHandle = m_World.GetComponent<PhysicsBody>(original)->body;

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());

    // Committed before any tick, exactly as Ctrl+D does it.
    UndoRedoService svc;
    svc.CommitAlreadyApplied(std::make_unique<DuplicateEntitiesCommand>(
        "Duplicate Entity", NewEntitiesKind::Duplicated, &m_World, nullptr, std::vector<EntityHandle>{clone},
        std::function<void()>{}, std::function<void()>{}));

    RunInit();
    ASSERT_TRUE(HasLiveBody(clone)) << "the clone never got a body of its own to strand";

    // Two entities, two bodies. Anything else and the counts below are measuring
    // something other than what this test claims to measure.
    ASSERT_EQ(pw->GetBodyCount(), 2u) << "the fixture is not in the state this test assumes";

    for (int cycle = 0; cycle < 3; ++cycle)
    {
        const auto* before = m_World.GetComponent<PhysicsBody>(clone);
        ASSERT_NE(before, nullptr) << "cycle " << cycle;
        const auto strandedBody = before->body;
        const auto strandedShape = before->shape;

        svc.Undo();
        ASSERT_FALSE(m_World.IsValid(clone)) << "cycle " << cycle << ": undo did not remove the clone";
        EXPECT_EQ(pw->GetBodyCount(), 1u)
            << "cycle " << cycle << ": undoing the duplicate left its body simulating";
        EXPECT_FALSE(pw->IsBodyValid(strandedBody))
            << "cycle " << cycle << ": the clone's body outlived the entity that owned it";
        EXPECT_FALSE(pw->IsShapeValid(strandedShape))
            << "cycle " << cycle << ": the clone's shape outlived the entity that owned it";

        svc.Redo();
        ASSERT_TRUE(m_World.IsValid(clone)) << "cycle " << cycle << ": redo did not restore the clone";
        RunInit();
        EXPECT_TRUE(HasLiveBody(clone)) << "cycle " << cycle << ": the restored clone was never re-provisioned";
        EXPECT_EQ(pw->GetBodyCount(), 2u)
            << "cycle " << cycle << ": redo minted a body without the previous one being freed";
    }

    // The original never participated. Without this, a fix that tears the whole
    // physics world down on undo satisfies every count above.
    EXPECT_TRUE(HasLiveBody(original)) << "the undo/redo cycles reached the ORIGINAL's body";
    const auto* originalAfterCycles = m_World.GetComponent<PhysicsBody>(original);
    ASSERT_NE(originalAfterCycles, nullptr) << "the cycles removed the ORIGINAL's PhysicsBody";
    EXPECT_EQ(originalAfterCycles->body.Value(), originalBodyHandle.Value())
        << "the original was re-provisioned by a cycle that should not have touched it";
}

// The same command, reached the way every other delete reaches it: the Delete key
// in the Scene View and the Hierarchy (both via DeleteEntitiesSelectionCommand,
// and both with a direct fallback when no undo service is wired), MCP
// delete_entity (with the same fallback), and SceneViewDropUndoCommand. None of
// them is a duplicate, and none was gated.
//
// The ordering is what makes this a different path rather than a restatement of
// the test above. Ctrl+D commits its undo entry before the clone is provisioned,
// so the snapshot already says "owns nothing" and only the freeing half of
// ReleasePhysicsOf does any work. A plain delete snapshots a LIVE
// body, so the scrubbing half is what decides whether Undo revives an entity that
// owns nothing — and is re-provisioned — or one that names a body this command
// just freed.
//
// It shares the duplicate fixture because the subject is the same: a provisioned
// physics entity, and the one command that deletes it.
TEST_F(PhysicsEntityDuplicateTests, DeletingAProvisionedEntityFreesItsBodyAndUndoRebuildsIt)
{
    auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
    ASSERT_NE(pw, nullptr);

    const EntityHandle entity = CreatePhysicsEntity(Vector3(0.0f, 5.0f, 0.0f));
    RunInit();

    // Precondition, not decoration: this path exists only when the snapshot is
    // taken over a LIVE body. Build the command before provisioning and it
    // degenerates into the duplicate ordering the test above already covers.
    ASSERT_TRUE(HasLiveBody(entity)) << "the fixture never gave the entity a body";
    ASSERT_EQ(pw->GetBodyCount(), 1u) << "the fixture is not in the state this test assumes";

    const auto* beforeDelete = m_World.GetComponent<PhysicsBody>(entity);
    ASSERT_NE(beforeDelete, nullptr);
    const auto deletedBody = beforeDelete->body;
    const auto deletedShape = beforeDelete->shape;
    const float massBefore = beforeDelete->mass;
    const float gravityScaleBefore = beforeDelete->gravityScale;

    DeleteEntitiesCommand cmd("Delete Entity", &m_World, nullptr, {entity});
    cmd.Do();

    ASSERT_FALSE(m_World.IsValid(entity)) << "the delete did not remove the entity";
    EXPECT_EQ(pw->GetBodyCount(), 0u) << "the deleted entity left its body simulating";
    EXPECT_FALSE(pw->IsBodyValid(deletedBody)) << "the body outlived the entity that owned it";
    EXPECT_FALSE(pw->IsShapeValid(deletedShape)) << "the shape outlived the entity that owned it";

    cmd.Undo();
    ASSERT_TRUE(m_World.IsValid(entity)) << "undo did not revive the entity";

    // Restored bytes that still named the freed body would satisfy
    // PhysicsInitSystem's "already provisioned" test on a dead handle.
    const auto* revived = m_World.GetComponent<PhysicsBody>(entity);
    ASSERT_NE(revived, nullptr) << "undo did not restore the PhysicsBody component";
    EXPECT_FALSE(revived->initialized) << "the revived entity claims a body the delete freed";
    EXPECT_FALSE(revived->body.IsValid()) << "the revived entity names a freed body";
    EXPECT_FALSE(revived->shape.IsValid()) << "the revived entity names a freed shape";
    EXPECT_EQ(pw->GetBodyCount(), 0u) << "undo alone minted a body";

    // Everything from here down is the opposite failure, not the gate, and it is
    // worth being explicit about which is which. Measured against both halves of
    // ReleasePhysicsOf removed in turn, the assertions above redden
    // and these do not: PhysicsInitSystem rebuilds from authoring data either
    // way, so "the entity ends up simulating" survives the defect. These pin the
    // repair that goes too far — one that frees the body but never re-provisions
    // it, or scrubs the authoring fields the rebuild reads.
    RunInit();
    EXPECT_TRUE(HasLiveBody(entity)) << "the revived entity was never re-provisioned";
    EXPECT_EQ(pw->GetBodyCount(), 1u) << "the rebuild left a second body behind";

    const auto* rebuilt = m_World.GetComponent<PhysicsBody>(entity);
    ASSERT_NE(rebuilt, nullptr);
    EXPECT_FLOAT_EQ(rebuilt->mass, massBefore) << "the scrub reset authoring data";
    EXPECT_FLOAT_EQ(rebuilt->gravityScale, gravityScaleBefore) << "the scrub reset authoring data";
}

// The writeback half specifically: with the copy holding the original's handle,
// PhysicsWritebackSystem poses the copy from the original's body every frame.
TEST_F(PhysicsEntityDuplicateTests, DuplicateIsPosedFromItsOwnBodyNotTheOriginals)
{
    const EntityHandle original = CreatePhysicsEntity(Vector3(0.0f, 5.0f, 0.0f));
    RunInit();
    ASSERT_TRUE(HasLiveBody(original)) << "the fixture never gave the original a body";

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());

    // A duplicate the user drags off the original before it is provisioned.
    // Its body must be built HERE, and it must stay here.
    MoveTo(clone, Vector3(20.0f, 5.0f, 0.0f));

    RunInit();
    RunWriteback();

    EXPECT_NEAR(WorldPositionOf(clone).x, 20.0f, 1.0e-3f)
        << "the duplicate was posed from the ORIGINAL's body and snapped onto it";
    EXPECT_NEAR(WorldPositionOf(original).x, 0.0f, 1.0e-3f)
        << "the original moved when its duplicate did";
}

// childShapeCount is the only bound on childShapes[], so a copy that keeps the
// count keeps the original's child handles addressable. PhysicsInitSystem's
// rebuild path then walks that count and destroys every handle it finds before
// building the copy's own compound — and those handles are the ORIGINAL's.
//
// This needs a compound body, which is what a body with more than one collider
// gets. A single-collider body never populates childShapes[] at all, which is
// why the single-sphere fixture the other tests use cannot see this.
TEST_F(PhysicsEntityDuplicateTests, DuplicatingACompoundLeavesTheOriginalsChildShapesAlone)
{
    auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
    ASSERT_NE(pw, nullptr);

    const EntityHandle original = CreatePhysicsEntity(Vector3(0.0f, 5.0f, 0.0f));
    BoxColliderShape box{};
    box.halfExtentsX = 0.25f;
    box.halfExtentsY = 0.25f;
    box.halfExtentsZ = 0.25f;
    m_World.AddComponentImmediate(original, box);

    RunInit();
    ASSERT_TRUE(HasLiveBody(original)) << "the fixture never gave the original a body";

    // Precondition, not decoration: with one collider the body is not a
    // compound, childShapes[] stays empty, and every assertion below passes on
    // broken code.
    const auto* originalBody = m_World.GetComponent<PhysicsBody>(original);
    ASSERT_NE(originalBody, nullptr);
    ASSERT_EQ(originalBody->childShapeCount, 2u) << "the fixture did not build a compound body";
    const auto originalChildA = originalBody->childShapes[0];
    const auto originalChildB = originalBody->childShapes[1];
    ASSERT_TRUE(pw->IsShapeValid(originalChildA));
    ASSERT_TRUE(pw->IsShapeValid(originalChildB));

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());
    EXPECT_EQ(m_World.GetComponent<PhysicsBody>(clone)->childShapeCount, 0u)
        << "the copy claims the original's compound children";

    // The rebuild that destroys them, if it can reach them.
    RunInit();

    EXPECT_TRUE(pw->IsShapeValid(originalChildA))
        << "provisioning the duplicate destroyed the ORIGINAL's first child shape";
    EXPECT_TRUE(pw->IsShapeValid(originalChildB))
        << "provisioning the duplicate destroyed the ORIGINAL's second child shape";

    const auto* originalAfter = m_World.GetComponent<PhysicsBody>(original);
    ASSERT_NE(originalAfter, nullptr);
    EXPECT_EQ(originalAfter->childShapeCount, 2u);
    EXPECT_EQ(originalAfter->childShapes[0].Value(), originalChildA.Value());
    EXPECT_EQ(originalAfter->childShapes[1].Value(), originalChildB.Value());

    // And the copy owns a compound of its own rather than none.
    const auto* cloneAfter = m_World.GetComponent<PhysicsBody>(clone);
    ASSERT_NE(cloneAfter, nullptr);
    ASSERT_EQ(cloneAfter->childShapeCount, 2u) << "the duplicate never built its own compound";
    EXPECT_NE(cloneAfter->childShapes[0].Value(), originalChildA.Value());
    EXPECT_NE(cloneAfter->childShapes[1].Value(), originalChildB.Value());
}

// prevPhysicsTransform is where the ORIGINAL's body was before the last step.
// Copied along with its valid flag, the duplicate's first writeback blends its
// own pose toward a position it was never at — the copy is drawn part-way back
// onto the thing it was duplicated from for as long as it takes the step system
// to write a snapshot of its own.
//
// Only visible while a step is in flight, which is what alpha < 1 means. The
// fixture pins alpha to 1 so the other tests read the raw body pose; this test
// is the one that must un-pin it.
TEST_F(PhysicsEntityDuplicateTests, DuplicateIsNotBlendedFromTheOriginalsPreviousPose)
{
    using GameEngine::PhysicsECS::PhysicsWorldService;
    auto* pw = PhysicsWorldService::TryGet();
    ASSERT_NE(pw, nullptr);

    const EntityHandle original = CreatePhysicsEntity(Vector3(0.0f, 5.0f, 0.0f));
    RunInit();
    ASSERT_TRUE(HasLiveBody(original)) << "the fixture never gave the original a body";

    // What PhysicsStepSystem leaves on a body that moved: a snapshot of where it
    // was, well away from where it is.
    {
        auto* body = m_World.GetComponentForWrite<PhysicsBody>(original);
        ASSERT_NE(body, nullptr);
        body->prevPhysicsTransform = pw->GetBodyTransform(body->body);
        body->prevPhysicsTransform.position.X = -40.0;
        body->hasPrevPhysicsTransform = true;
    }

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());
    MoveTo(clone, Vector3(20.0f, 5.0f, 0.0f));
    RunInit();
    ASSERT_TRUE(HasLiveBody(clone)) << "the clone has no body of its own to be posed from";

    // Mid-step. Without this the interpolation branch is dead and the
    // assertion below cannot distinguish a cleared flag from a copied one.
    auto& clock = m_World.GetSimulationClock();
    clock.Advance(clock.GetFixedDeltaSeconds() * 0.5);
    ASSERT_LT(clock.GetAlpha(), 1.0f);

    // The clone's own body is at x=20, so the only route to any other x is the
    // interpolation branch reading a snapshot the clone did not take.
    const auto* cloneBody = m_World.GetComponent<PhysicsBody>(clone);
    ASSERT_NE(cloneBody, nullptr);
    ASSERT_NEAR(pw->GetBodyTransform(cloneBody->body).position.X, 20.0, 1.0e-3);

    RunWriteback();

    EXPECT_NEAR(WorldPositionOf(clone).x, 20.0f, 1.0e-3f)
        << "the duplicate was blended toward a pose the ORIGINAL's body was in";
}

// The other tests here reach a body through DeleteEntitiesCommand, which frees
// bodies by hand. RegisterPhysicsWorldHooks adds a second, blunter route: an
// OnRemove hook that destroys whatever the component's handles name, fired by
// any entity destruction including ~World. A copy that still named the source's
// body would therefore free it on a plain delete, with no undo command involved.
TEST_F(PhysicsEntityDuplicateTests, DestroyingADuplicateUnderTheRemovalHookSparesTheOriginalsBody)
{
    auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
    ASSERT_NE(pw, nullptr);
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(m_World);

    const EntityHandle original = CreatePhysicsEntity(Vector3(0.0f, 5.0f, 0.0f));
    RunInit();
    ASSERT_TRUE(HasLiveBody(original)) << "the fixture never gave the original a body";
    const auto originalBodyHandle = m_World.GetComponent<PhysicsBody>(original)->body;

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());
    RunInit();
    ASSERT_TRUE(HasLiveBody(clone)) << "the clone never got a body of its own";
    const auto cloneBodyHandle = m_World.GetComponent<PhysicsBody>(clone)->body;

    m_World.DestroyEntityImmediate(clone);

    // Instrument check first: if the hook were not registered, the clone's body
    // would simply leak and the assertion below would pass without the hook ever
    // having run — measuring nothing.
    EXPECT_FALSE(pw->IsBodyValid(cloneBodyHandle))
        << "the removal hook never fired, so this test cannot see what it claims to";

    EXPECT_TRUE(pw->IsBodyValid(originalBodyHandle))
        << "destroying the duplicate freed the ORIGINAL entity's body";
    EXPECT_TRUE(HasLiveBody(original));
}

// MorphTargetWeights.runtimeModelGuid / runtimeMeshGpuHandleId name a mesh
// MorphTargetSystem baked from ONE entity's weights, registered under a GUID
// derived from that entity's id, so a duplicate names no mesh and bakes its own.
//
// SCOPE: this gate pins the channel's output. It does NOT drive MorphTargetSystem —
// that needs a MeshGPURegistry and therefore an IDevice, which EditorTests has no
// business creating. MorphFollowMaterialTests drives the system with a copied part.
class MorphEntityDuplicateTests : public SharedEditorEngineTest
{
protected:
    static void FillGuidBytes(std::uint8_t (&bytes)[16], std::uint8_t seed)
    {
        for (std::size_t i = 0; i < 16; ++i)
            bytes[i] = static_cast<std::uint8_t>(seed + i);
    }

    static bool GuidBytesAreZero(const std::uint8_t (&bytes)[16])
    {
        for (std::size_t i = 0; i < 16; ++i)
        {
            if (bytes[i] != 0)
                return false;
        }
        return true;
    }

    // A character with a blendshape dialled in, after MorphTargetSystem has
    // baked and registered a mesh for it.
    EntityHandle CreateMorphingEntity()
    {
        const EntityHandle e = CreateNamedTransformEntity(m_World, "Morphing", Vector3(1.0f, 0.0f, 0.0f));
        m_World.ProcessCommands();

        MeshRenderer renderer{};
        renderer.meshId = 3;
        m_World.AddComponentImmediate(e, renderer);

        MorphTargetWeights morph{};
        morph.weightCount = 2;
        morph.weights[0] = 0.75f;
        morph.weights[1] = 0.25f;
        morph.sourceMeshId = 3;
        morph.sourceMeshGpuHandleId = 0x1111u;
        FillGuidBytes(morph.sourceModelGuid, 0xA0);
        // What MorphTargetSystem writes once it owns a baked runtime mesh.
        FillGuidBytes(morph.runtimeModelGuid, 0xB0);
        morph.runtimeMeshGpuHandleId = 0x2222u;
        m_World.AddComponentImmediate(e, morph);
        return e;
    }

    World m_World;
};

TEST_F(MorphEntityDuplicateTests, DuplicateCarriesNoRuntimeMorphEntry)
{
    const EntityHandle original = CreateMorphingEntity();

    const auto* beforePtr = m_World.GetComponent<MorphTargetWeights>(original);
    ASSERT_NE(beforePtr, nullptr);
    // Read out by value: duplicating adds components and can move the source.
    const MorphTargetWeights before = *beforePtr;

    // Precondition: the defect needs the source to actually own a baked entry.
    ASSERT_FALSE(GuidBytesAreZero(before.runtimeModelGuid))
        << "the fixture never gave the source a runtime morph entry";
    ASSERT_NE(before.runtimeMeshGpuHandleId, 0u);

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());

    const auto* cloned = m_World.GetComponent<MorphTargetWeights>(clone);
    ASSERT_NE(cloned, nullptr);
    EXPECT_TRUE(GuidBytesAreZero(cloned->runtimeModelGuid))
        << "the duplicate names the source's baked morph mesh";
    EXPECT_EQ(cloned->runtimeMeshGpuHandleId, 0u)
        << "the duplicate names the source's morph mesh GPU handle";

    // The source is untouched — it keeps the entry it owns.
    const auto* originalAfter = m_World.GetComponent<MorphTargetWeights>(original);
    ASSERT_NE(originalAfter, nullptr);
    EXPECT_EQ(std::memcmp(originalAfter->runtimeModelGuid, before.runtimeModelGuid,
                          sizeof(before.runtimeModelGuid)),
              0)
        << "repairing the duplicate rewrote the SOURCE's runtime entry";
    EXPECT_EQ(originalAfter->runtimeMeshGpuHandleId, before.runtimeMeshGpuHandleId);
}

TEST_F(MorphEntityDuplicateTests, DuplicateKeepsItsWeightsAndSharedSourceMesh)
{
    const EntityHandle original = CreateMorphingEntity();
    const MorphTargetWeights before = *m_World.GetComponent<MorphTargetWeights>(original);

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());

    const auto* cloned = m_World.GetComponent<MorphTargetWeights>(clone);
    ASSERT_NE(cloned, nullptr);

    // The dialled-in expression travels: clearing the runtime entry must not
    // reset the copy to neutral.
    EXPECT_TRUE(Entity(&m_World, clone).IsEnabled<MorphTargetWeights>());
    EXPECT_EQ(cloned->weightCount, before.weightCount);
    EXPECT_FLOAT_EQ(cloned->weights[0], before.weights[0]);
    EXPECT_FLOAT_EQ(cloned->weights[1], before.weights[1]);

    // sourceMesh* name the shared model submesh every instance registers and no
    // instance unregisters — not runtime state the copy has to give up.
    EXPECT_EQ(cloned->sourceMeshId, before.sourceMeshId);
    EXPECT_EQ(cloned->sourceMeshGpuHandleId, before.sourceMeshGpuHandleId);
    EXPECT_EQ(std::memcmp(cloned->sourceModelGuid, before.sourceModelGuid,
                          sizeof(before.sourceModelGuid)),
              0);
}

// The engine frees the GPUScene slot of MeshGPUData.instanceIndex on remove (ReleaseMeshGpuInstance in
// RenderWorldHooks.cpp), and GPUScene reissues the lowest free slot first, so Undo must not replay a stale index. These
// tests stop at the component: a fixture hook mirrors the slot rule, because EditorTests creates no device.
class MeshGpuDataEntityDeleteTests : public SharedEditorEngineTest
{
protected:
    static constexpr std::uint32_t kUnassigned = 0xFFFFFFFFu;

    // The GPU scene's slot rule over its own free set: the lowest free slot first, else a fresh one.
    // FreeCount counts every free; DoubleFrees counts a free of a free slot.
    struct SlotAllocator
    {
        // Bit i is set while slot i is free.
        GameEngine::HierarchicalBitSet Slots;
        std::uint32_t FreeCount = 0;
        std::uint32_t DoubleFrees = 0;

        std::uint32_t Allocate()
        {
            const std::uint32_t slot = Slots.FindLowestSet();
            if (slot != GameEngine::HierarchicalBitSet::kNone)
            {
                Slots.Reset(slot);
                return slot;
            }
            Slots.PushBack();
            return Slots.GetSize() - 1u;
        }

        void Free(std::uint32_t slot)
        {
            ++FreeCount;
            if (Slots.IsSet(slot))
            {
                ++DoubleFrees;
                return;
            }
            Slots.Set(slot);
        }
    };

    void SetUp() override
    {
        s_Slots = &m_Slots;
        // Mirrors ReleaseMeshGpuInstance (RenderWorldHooks.cpp): a destroy frees the slot of the live component and sets
        // the sentinel. RegisterOnRemove takes a plain function pointer, so the allocator is fixture-static. ~World fires
        // the hook at teardown, so it touches only m_Slots, which is declared before m_World and outlives it.
        m_World.RegisterOnRemove<MeshGPUData>([](MeshGPUData& gpu) {
            if (gpu.instanceIndex == kUnassigned)
                return;
            if (s_Slots)
                s_Slots->Free(gpu.instanceIndex);
            gpu.instanceIndex = kUnassigned;
        });
    }

    EntityHandle CreateRenderableEntity(const char* name)
    {
        const EntityHandle e = CreateNamedTransformEntity(m_World, name, Vector3(0.0f, 0.0f, 0.0f));
        m_World.ProcessCommands();
        MeshRenderer renderer{};
        renderer.meshId = 3;
        m_World.AddComponentImmediate(e, renderer);
        m_World.AddComponentImmediate(e, MeshGPUData{});
        return e;
    }

    // Extraction's Op::Add apply, reduced to the slot handoff: only an
    // unassigned bridge is given a slot; any other value is treated as owned
    // (RenderExtractionSystem's instanceIndex == 0xFFFFFFFF test).
    std::uint32_t ExtractOnce(EntityHandle e)
    {
        auto* gpu = m_World.GetComponentForWrite<MeshGPUData>(e);
        EXPECT_NE(gpu, nullptr);
        if (!gpu)
            return kUnassigned;
        if (gpu->instanceIndex == kUnassigned)
            gpu->instanceIndex = m_Slots.Allocate();
        return gpu->instanceIndex;
    }

    SlotAllocator m_Slots; // outlives m_World: ~World fires the hook above
    World m_World;
    static SlotAllocator* s_Slots;
};

MeshGpuDataEntityDeleteTests::SlotAllocator* MeshGpuDataEntityDeleteTests::s_Slots = nullptr;

// The user-visible defect: delete an extracted entity, let anything spawn into
// the scene, undo — the revived entity comes back naming the slot the delete
// freed, which the spawn now owns. Two entities, one GPU instance: whichever
// extracts last drives it, and the other's edits land on the wrong mesh.
//
// The ORDER is the delete ordering: the snapshot is taken over a LIVE bridge.
// (The duplicate ordering snapshots a clone whose bridge the copy channel
// already reset, and is pinned by the cycles test below.)
TEST_F(MeshGpuDataEntityDeleteTests, UndoRevivesAnUnassignedBridgeNotTheFreedSlot)
{
    const EntityHandle entity = CreateRenderableEntity("Extracted");
    const std::uint32_t deletedSlot = ExtractOnce(entity);
    ASSERT_NE(deletedSlot, kUnassigned);

    // Junk in the paired fields proves the restore is the full default, not a
    // lone index scrub that leaves half a stale bridge behind.
    {
        auto* gpu = m_World.GetComponentForWrite<MeshGPUData>(entity);
        ASSERT_NE(gpu, nullptr);
        gpu->meshIndex = 7u;
        gpu->materialIndex = 9u;
        gpu->LastTransformVersion = 42u;
        gpu->hlodEvicted = true;
    }

    DeleteEntitiesCommand cmd("Delete Entity", &m_World, nullptr, {entity});
    cmd.Do();

    ASSERT_FALSE(m_World.IsValid(entity)) << "the delete did not remove the entity";
    ASSERT_EQ(m_Slots.FreeCount, 1u) << "the destroy hook did not free the slot";

    // The reuse premise, asserted rather than assumed: the next spawn is handed
    // exactly the slot the delete freed.
    const EntityHandle intruder = CreateRenderableEntity("Intruder");
    const std::uint32_t intruderSlot = ExtractOnce(intruder);
    ASSERT_EQ(intruderSlot, deletedSlot)
        << "the fixture no longer reproduces GPUScene's slot reuse";

    cmd.Undo();
    ASSERT_TRUE(m_World.IsValid(entity)) << "undo did not revive the entity";

    const auto* revived = m_World.GetComponent<MeshGPUData>(entity);
    ASSERT_NE(revived, nullptr) << "undo did not restore the MeshGPUData component";
    EXPECT_EQ(revived->instanceIndex, kUnassigned)
        << "the revived entity names the freed slot, which the intruder now owns";
    EXPECT_EQ(revived->meshIndex, kUnassigned) << "half the bridge survived the scrub";
    EXPECT_EQ(revived->materialIndex, kUnassigned) << "half the bridge survived the scrub";
    EXPECT_EQ(revived->LastTransformVersion, kUnassigned)
        << "a stale skip-gate cache survived the scrub";
    EXPECT_FALSE(revived->hlodEvicted)
        << "a preserved eviction flag can strand the revived entity invisible";

    // Extraction re-provisions: the revived entity gets a slot of its own.
    const std::uint32_t revivedSlot = ExtractOnce(entity);
    EXPECT_NE(revivedSlot, kUnassigned) << "the revived entity was never re-provisioned";
    EXPECT_NE(revivedSlot, intruderSlot) << "two entities drive one GPU instance slot";
    EXPECT_EQ(m_Slots.FreeCount, 1u) << "reviving freed something";
}

// Each destroy frees one slot and each revive restores an unassigned bridge; FreeCount,
// the set count and DoubleFrees pin the books across cycles.
TEST_F(MeshGpuDataEntityDeleteTests, DeleteUndoRedoCyclesKeepSlotAccountingExact)
{
    const EntityHandle entity = CreateRenderableEntity("Extracted");
    ASSERT_NE(ExtractOnce(entity), kUnassigned);

    UndoRedoService svc;
    svc.Execute(std::make_unique<DeleteEntitiesCommand>("Delete Entity", &m_World, nullptr,
                                                        std::vector<EntityHandle>{entity}));

    std::uint32_t expectedFrees = 1u;
    ASSERT_EQ(m_Slots.FreeCount, expectedFrees) << "the delete did not free the slot";

    for (int cycle = 0; cycle < 3; ++cycle)
    {
        svc.Undo();
        ASSERT_TRUE(m_World.IsValid(entity)) << "cycle " << cycle << ": undo did not revive";

        const auto* revived = m_World.GetComponent<MeshGPUData>(entity);
        ASSERT_NE(revived, nullptr) << "cycle " << cycle;
        ASSERT_EQ(revived->instanceIndex, kUnassigned)
            << "cycle " << cycle << ": undo revived a slot a previous cycle freed";
        EXPECT_EQ(m_Slots.FreeCount, expectedFrees)
            << "cycle " << cycle << ": undo alone changed the books";

        ASSERT_NE(ExtractOnce(entity), kUnassigned) << "cycle " << cycle;
        EXPECT_EQ(m_Slots.Slots.GetSetCount(), 0u)
            << "cycle " << cycle << ": re-extraction left a freed slot unclaimed";

        svc.Redo();
        ASSERT_FALSE(m_World.IsValid(entity)) << "cycle " << cycle << ": redo did not delete";
        ++expectedFrees;
        EXPECT_EQ(m_Slots.FreeCount, expectedFrees)
            << "cycle " << cycle << ": redo freed more or fewer than the one slot";
        EXPECT_EQ(m_Slots.DoubleFrees, 0u) << "cycle " << cycle << ": the same slot was freed twice";
        EXPECT_EQ(m_Slots.Slots.GetSetCount(), 1u) << "cycle " << cycle << ": redo freed more than one slot";
    }
}

// The duplicate ordering: Ctrl+D commits its undo entry before the clone is
// ever extracted, so the snapshot already holds the unassigned default and the
// working half is the destroy hook. What this pins is the delegation —
// DuplicateEntitiesCommand's Undo must free the slot extraction gave the clone
// AFTER the commit, and its Redo must revive a bridge extraction re-provisions
// — cycle after cycle, with the books exact and the original untouched.
TEST_F(MeshGpuDataEntityDeleteTests, DuplicateUndoRedoCyclesKeepSlotAccountingExact)
{
    const EntityHandle original = CreateRenderableEntity("Original");
    const std::uint32_t originalSlot = ExtractOnce(original);
    ASSERT_NE(originalSlot, kUnassigned);

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());

    {
        const auto* cloneGpu = m_World.GetComponent<MeshGPUData>(clone);
        ASSERT_NE(cloneGpu, nullptr);
        ASSERT_EQ(cloneGpu->instanceIndex, kUnassigned)
            << "the clone arrived owning the original's slot — the copy channel regressed";
    }

    // Committed before the clone is extracted, exactly as Ctrl+D does it.
    UndoRedoService svc;
    svc.CommitAlreadyApplied(std::make_unique<DuplicateEntitiesCommand>(
        "Duplicate Entity", NewEntitiesKind::Duplicated, &m_World, nullptr, std::vector<EntityHandle>{clone},
        std::function<void()>{}, std::function<void()>{}));

    ASSERT_NE(ExtractOnce(clone), kUnassigned);

    std::uint32_t expectedFrees = 0u;
    for (int cycle = 0; cycle < 3; ++cycle)
    {
        svc.Undo();
        ASSERT_FALSE(m_World.IsValid(clone)) << "cycle " << cycle << ": undo did not remove the clone";
        ++expectedFrees;
        EXPECT_EQ(m_Slots.FreeCount, expectedFrees)
            << "cycle " << cycle << ": undoing the duplicate left its slot claimed";

        svc.Redo();
        ASSERT_TRUE(m_World.IsValid(clone)) << "cycle " << cycle << ": redo did not restore the clone";
        const auto* revived = m_World.GetComponent<MeshGPUData>(clone);
        ASSERT_NE(revived, nullptr) << "cycle " << cycle;
        ASSERT_EQ(revived->instanceIndex, kUnassigned)
            << "cycle " << cycle << ": redo revived a freed slot";
        ASSERT_NE(ExtractOnce(clone), kUnassigned) << "cycle " << cycle;
        EXPECT_EQ(m_Slots.Slots.GetSetCount(), 0u)
            << "cycle " << cycle << ": re-extraction left a freed slot unclaimed";
    }

    // The original never participated.
    const auto* originalGpu = m_World.GetComponent<MeshGPUData>(original);
    ASSERT_NE(originalGpu, nullptr);
    EXPECT_EQ(originalGpu->instanceIndex, originalSlot) << "the cycles reached the ORIGINAL's slot";
    EXPECT_EQ(m_Slots.FreeCount, expectedFrees) << "something other than the clone's destroys freed a slot";
}

class CharacterEntityDuplicateTests : public SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        using GameEngine::PhysicsECS::PhysicsWorldService;
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();

        GameEngine::Physics::PhysicsWorldSettings settings{};
        settings.gravity = GameEngine::Physics::Vector3(0.0f, -9.81f, 0.0f);
        settings.numThreads = 1;
        settings.maxBodies = 1024;
        settings.maxBodyPairs = 1024;
        settings.maxContactConstraints = 1024;
        settings.tempAllocatorBytes = 16u * 1024u * 1024u;
        PhysicsWorldService::Initialize(settings, nullptr);
    }

    void TearDown() override
    {
        using GameEngine::PhysicsECS::PhysicsWorldService;
        if (PhysicsWorldService::IsInitialized())
            PhysicsWorldService::Shutdown();
    }

    EntityHandle CreateCharacterEntity(const Vector3& position)
    {
        const EntityHandle e = CreateNamedTransformEntity(m_World, "Character", position);
        m_World.ProcessCommands();

        WorldTransform wt{};
        const Transform local =
            Transform::FromTRS(WorldPosition::FromVector3(position), Quaternion(1.0f, 0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f));
        wt.Position = local.Position;
        wt.Basis = local.Basis;
        m_World.AddComponentImmediate(e, wt);

        CharacterController cc{};
        cc.mass = 70.0f;
        m_World.AddComponentImmediate(e, cc);
        return e;
    }

    void RunInit() { m_Init.Update(m_World, 1.0f / 60.0f); }

    bool HasLiveCharacter(EntityHandle e) const
    {
        auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
        const auto* cc = m_World.GetComponent<CharacterController>(e);
        return pw && cc && cc->initialized && pw->IsCharacterValid(cc->character);
    }

    World m_World;
    GameEngine::PhysicsECS::CharacterControllerSystem m_Init;
};

TEST_F(CharacterEntityDuplicateTests, DuplicateArrivesOwningNoCharacter)
{
    const EntityHandle original = CreateCharacterEntity(Vector3(0.0f, 2.0f, 0.0f));
    RunInit();
    ASSERT_TRUE(HasLiveCharacter(original)) << "the fixture never gave the original a character";
    const auto originalHandle = m_World.GetComponent<CharacterController>(original)->character;

    const EntityHandle clone = DuplicateOnce(m_World, original);
    ASSERT_TRUE(clone.IsValid());

    const auto* cc = m_World.GetComponent<CharacterController>(clone);
    ASSERT_NE(cc, nullptr);
    EXPECT_FALSE(cc->initialized) << "the copy claims to be provisioned";
    EXPECT_FALSE(cc->character.IsValid()) << "the copy names a character handle";

    auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
    ASSERT_NE(pw, nullptr);
    EXPECT_TRUE(pw->IsCharacterValid(originalHandle))
        << "repair destroyed the ORIGINAL's character instead of clearing the copy";
}

TEST_F(CharacterEntityDuplicateTests, DestroyingADuplicateUnderTheRemovalHookSparesTheOriginal)
{
    auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
    ASSERT_NE(pw, nullptr);
    GameEngine::PhysicsECS::RegisterPhysicsWorldHooks(m_World);

    const EntityHandle original = CreateCharacterEntity(Vector3(0.0f, 2.0f, 0.0f));
    RunInit();
    ASSERT_TRUE(HasLiveCharacter(original));
    const auto originalHandle = m_World.GetComponent<CharacterController>(original)->character;

    const EntityHandle clone = DuplicateOnce(m_World, original);
    RunInit();
    ASSERT_TRUE(HasLiveCharacter(clone));
    const auto cloneHandle = m_World.GetComponent<CharacterController>(clone)->character;
    ASSERT_NE(cloneHandle.Value(), originalHandle.Value());

    m_World.DestroyEntityImmediate(clone);

    EXPECT_FALSE(pw->IsCharacterValid(cloneHandle))
        << "the removal hook never fired, so this test cannot see what it claims to";
    EXPECT_TRUE(pw->IsCharacterValid(originalHandle))
        << "destroying the duplicate freed the ORIGINAL entity's character";
}

TEST_F(CharacterEntityDuplicateTests, DeletingAProvisionedEntityFreesItsCharacterAndUndoRebuildsIt)
{
    auto* pw = GameEngine::PhysicsECS::PhysicsWorldService::TryGet();
    ASSERT_NE(pw, nullptr);

    const EntityHandle entity = CreateCharacterEntity(Vector3(0.0f, 2.0f, 0.0f));
    RunInit();
    ASSERT_TRUE(HasLiveCharacter(entity));

    const auto* beforeDelete = m_World.GetComponent<CharacterController>(entity);
    ASSERT_NE(beforeDelete, nullptr);
    const auto deletedHandle = beforeDelete->character;
    const float massBefore = beforeDelete->mass;

    DeleteEntitiesCommand cmd("Delete Entity", &m_World, nullptr, {entity});
    cmd.Do();

    ASSERT_FALSE(m_World.IsValid(entity));
    EXPECT_FALSE(pw->IsCharacterValid(deletedHandle))
        << "the character outlived the entity that owned it";

    cmd.Undo();
    ASSERT_TRUE(m_World.IsValid(entity));

    const auto* revived = m_World.GetComponent<CharacterController>(entity);
    ASSERT_NE(revived, nullptr);
    EXPECT_FALSE(revived->initialized) << "the revived entity claims a character the delete freed";
    EXPECT_FALSE(revived->character.IsValid()) << "the revived entity names a freed character";

    RunInit();
    EXPECT_TRUE(HasLiveCharacter(entity));
    const auto* rebuilt = m_World.GetComponent<CharacterController>(entity);
    ASSERT_NE(rebuilt, nullptr);
    EXPECT_FLOAT_EQ(rebuilt->mass, massBefore) << "the scrub reset authoring data";
}

class AnimatorGraphDuplicateTests : public SharedEditorEngineTest
{
};

TEST_F(AnimatorGraphDuplicateTests, DuplicateDoesNotShareGraphStoreSlot)
{
    using GameEngine::Animation::AnimationEventCollectorStore;
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;
    auto& store = AnimationGraphStore::Instance();
    store.ClearForTest();
    const uint64_t graphId = store.Create(std::make_unique<AnimationGraphPlayer>());
    ASSERT_NE(graphId, 0u);
    auto& collectors = AnimationEventCollectorStore::Instance();
    const uint64_t collectorId = collectors.Create();
    ASSERT_NE(collectorId, 0u);

    World world;
    GameEngine::Engine::Renderer::RegisterRenderWorldHooks(world);
    const EntityHandle original = CreateNamedTransformEntity(world, "Anim", Vector3{});
    world.ProcessCommands();
    Animator animator{};
    animator.source = GameEngine::Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.eventCollectorId = collectorId;
    world.AddComponentImmediate(original, animator);

    const EntityHandle clone = DuplicateOnce(world, original);
    ASSERT_TRUE(clone.IsValid());
    const auto* copied = world.GetComponent<Animator>(clone);
    ASSERT_NE(copied, nullptr);
    EXPECT_EQ(copied->graphRuntimeId, 0u);
    EXPECT_TRUE(copied->graphInstanceGuid.IsNull());
    EXPECT_EQ(copied->eventCollectorId, 0u);
    EXPECT_NE(store.Get(graphId), nullptr);

    world.DestroyEntityImmediate(clone);
    EXPECT_NE(store.Get(graphId), nullptr);
    EXPECT_NE(collectors.Get(collectorId), nullptr) << "the copy's removal left the source's collector";
    store.ClearForTest();
    collectors.ClearForTest();
}

} // namespace

// A model-backed instance carries its durable rig source (model GUID plus the
// instance owner) beside the runtime caches. Duplicating it must yield a
// SECOND group: the clone's entities name the cloned owner, their repaired
// runtime carries that identity, and the shared resolver keeps that runtime
// instead of regrouping the clone under the original or orphaning the repair.
class ModelBackedSkinnedDuplicateTests : public SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        auto& store = SkeletonStore::Instance();
        m_SkelId = store.CreateSkeleton(3);
        auto* skel = store.Get(m_SkelId);
        ASSERT_NE(skel, nullptr);
        skel->SkinJointCount = 3;
        skel->JointNodes = {0, 1, 2};

        m_Model = GameEngine::MakeShared<GameEngine::ModelAsset>(m_ModelGuid, "rig.fbx");
        m_Model->SetMeshesForTest({});
        m_Model->SetSkeletonIdForTest(m_SkelId);
        m_Assets.RegisterLoadedAsset(m_ModelGuid, m_Model);

        m_World.RegisterOnRemove<SkeletonRef>(&GameEngine::Engine::Renderer::ReleaseSkeletonRuntime);
    }

    // ModelEntityFactory's spawn shape after resolution: a container root
    // owning the group, a submesh and a helper node naming it.
    void SpawnResolvedInstance()
    {
        m_Root = CreateNamedTransformEntity(m_World, "Skinned", Vector3(1.0f, 2.0f, 3.0f));
        m_Child = CreateNamedTransformEntity(m_World, "SkinnedChild", Vector3(0.0f, 1.0f, 0.0f));
        m_Helper = CreateNamedTransformEntity(m_World, "SkinnedSocket", Vector3(0.0f, 2.0f, 0.0f));
        m_World.ProcessCommands();
        for (EntityHandle e : {m_Child, m_Helper})
        {
            m_World.AddComponentImmediate(e, Parent{m_Root});
            SkeletonRef ref{};
            ref.sourceModelGuid.Set(m_ModelGuid);
            ref.ownerMode = GameEngine::Components::SkeletonInstanceOwner::Entity;
            ref.instanceOwner = m_Root;
            m_World.AddComponentImmediate(e, ref);
        }
        // The submesh draws a skinned mesh, so the instance holds a Skin runtime.
        m_World.AddComponentImmediate(m_Child, GameEngine::Components::SkinnedMeshRenderer{});
        GameEngine::Engine::Renderer::ResolveSkinnedMeshAnimation(m_World, m_Assets);
        m_RuntimeId = RuntimeOf(m_Child);
    }

    std::vector<EntityHandle> DuplicateInstance()
    {
        const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(m_World, {m_Root});
        EXPECT_EQ(duplicate.NewRoots.size(), 1u);
        if (duplicate.NewRoots.empty())
            return {};
        m_CloneRoot = duplicate.NewRoots.front();
        return DeleteEntitiesCommand::CollectSubtree(m_World, m_CloneRoot);
    }

    std::uint32_t RuntimeOf(EntityHandle e) const
    {
        const auto* ref = m_World.GetComponent<SkeletonRef>(e);
        return ref ? ref->runtimeId : 0u;
    }

    World m_World;
    GameEngine::AssetManager m_Assets;
    GameEngine::GUID m_ModelGuid = GameEngine::GUID::Generate();
    GameEngine::SharedPtr<GameEngine::ModelAsset> m_Model;
    std::uint32_t m_SkelId = 0;
    std::uint32_t m_RuntimeId = 0;
    EntityHandle m_Root{};
    EntityHandle m_Child{};
    EntityHandle m_Helper{};
    EntityHandle m_CloneRoot{};
};

TEST_F(ModelBackedSkinnedDuplicateTests, DuplicateOwnsItsOwnGroupThroughTheSharedResolver)
{
    auto& store = SkeletonStore::Instance();

    SpawnResolvedInstance();
    ASSERT_NE(m_RuntimeId, 0u);
    ASSERT_EQ(store.GetRuntimeRefCount(m_RuntimeId), 2u);

    const auto clones = DuplicateInstance();
    ASSERT_EQ(clones.size(), 3u);
    std::vector<EntityHandle> cloneParts;
    for (EntityHandle e : clones)
        if (m_World.GetComponent<SkeletonRef>(e))
            cloneParts.push_back(e);
    ASSERT_EQ(cloneParts.size(), 2u);

    const std::uint32_t repaired = RuntimeOf(cloneParts[0]);
    ASSERT_NE(repaired, 0u) << "the clone lost its skeleton binding entirely";
    ASSERT_NE(repaired, m_RuntimeId);
    for (EntityHandle e : cloneParts)
    {
        const auto* ref = m_World.GetComponent<SkeletonRef>(e);
        EXPECT_EQ(ref->instanceOwner, m_CloneRoot)
            << "a copied part still names the ORIGINAL owner; the resolver will regroup it there"
            << " (owner=" << ref->instanceOwner.ToString() << " original=" << m_Root.ToString() << " clone=" << m_CloneRoot.ToString() << ")";
        EXPECT_EQ(ref->runtimeGeneration, store.GetRuntimeGeneration(repaired))
            << "the copied generation names the original's allocation, not the repaired one";
    }

    // The frame after a duplicate, the shared binder resolves the changed refs.
    GameEngine::Engine::Renderer::ResolveSkinnedMeshAnimation(m_World, m_Assets);

    const std::uint32_t cloneRuntime = RuntimeOf(cloneParts[0]);
    ASSERT_NE(cloneRuntime, 0u);
    EXPECT_NE(cloneRuntime, m_RuntimeId)
        << "the clone shares the original's runtime — one pose for two instances";
    EXPECT_EQ(RuntimeOf(cloneParts[1]), cloneRuntime)
        << "the clone's own entities must share ONE runtime, as the original's do";
    EXPECT_EQ(cloneRuntime, repaired)
        << "the resolver discarded the repaired runtime and allocated another (clone=" << cloneRuntime
        << " original=" << m_RuntimeId << " repaired=" << repaired << ")";
    EXPECT_EQ(store.GetRuntimeRefCount(m_RuntimeId), 2u)
        << "duplicating changed the ORIGINAL instance's reference count";
    EXPECT_EQ(store.GetRuntimeRefCount(cloneRuntime), 2u)
        << "the clone's two SkeletonRefs must hold exactly two references";
    if (cloneRuntime != repaired)
    {
        EXPECT_EQ(store.GetRuntime(repaired), nullptr)
            << "the repaired runtime is orphaned: resident forever, named by nobody";
    }
}

namespace
{
using GameEngine::Components::SplineNetworkOverride;
using GameEngine::Components::SplineNetworkOverrides;
using GameEngine::Components::SplineNodeRule;
using GameEngine::SplineECS::SplineNetwork;
using GameEngine::SplineECS::SplineNode;

// A junction record names the other member of its junction: a duplicate, a delete and its undo
// keep every rule on its meeting (World::RedirectEntityReferences).
class SplineNetworkDuplicateTests : public SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        m_OwnsSplines = !GameEngine::SplineECS::SplineService::IsInitialized();
        if (m_OwnsSplines)
            GameEngine::SplineECS::SplineService::Initialize();
        m_OwnsNetwork = !SplineNetwork::IsInitialized();
        if (m_OwnsNetwork)
            SplineNetwork::Initialize();
        m_World = std::make_unique<World>();
    }

    void TearDown() override
    {
        m_World.reset();
        if (m_OwnsNetwork)
            SplineNetwork::Shutdown();
        if (m_OwnsSplines)
            GameEngine::SplineECS::SplineService::Shutdown();
    }

    EntityHandle AddRoad(const std::vector<Vector3>& points)
    {
        auto& splines = GameEngine::SplineECS::SplineService::Get();
        const auto handle = splines.CreateSpline(GameEngine::Spline::SplineType::Linear, false);
        auto* data = splines.GetSplineData(handle);
        for (const Vector3& point : points)
            data->AddPoint(point, 3.0f);
        splines.RebuildCache(handle);
        const EntityHandle entity = m_World->CreateEntity();
        SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        m_World->AddComponentImmediate(entity, spline);
        m_World->AddComponentImmediate(entity, Transform{});
        m_World->AddComponentImmediate(entity, WorldTransform{});
        m_World->AddComponentImmediate(
            entity, GameEngine::Components::SplineNetworkMember{GameEngine::Components::SplineNetworkMemberKind::Road});
        return entity;
    }

    void SetPoints(EntityHandle entity, const std::vector<Vector3>& points)
    {
        auto& splines = GameEngine::SplineECS::SplineService::Get();
        const auto* spline = m_World->GetComponent<SplineComponent>(entity);
        const GameEngine::SplineECS::SplineHandle handle(spline->SplineDataIndex, spline->SplineDataGeneration);
        auto* data = splines.GetSplineData(handle);
        data->Points.clear();
        for (const Vector3& point : points)
            data->AddPoint(point, 3.0f);
        splines.RebuildCache(handle);
    }

    void WriteAtGrade(EntityHandle holder, EntityHandle other, float arc, float otherArc)
    {
        SplineNetworkOverrides overrides{};
        overrides.Records[0] = {other, arc, otherArc, SplineNodeRule::AtGrade, {}};
        m_World->AddComponentImmediate(holder, overrides);
    }

    void Derive() { SplineNetwork::Get().Update(*m_World); }

    // The node of the pair within 1 m of (x, z), or null.
    const SplineNode* NodeAt(EntityHandle a, EntityHandle b, float x, float z) const
    {
        for (const SplineNode& node : SplineNetwork::Get().GetNodes(*m_World))
        {
            const bool pair = (node.Members[0] == a && node.Members[1] == b) || (node.Members[0] == b && node.Members[1] == a);
            if (pair && std::hypot(node.Position.X - x, node.Position.Z - z) <= 1.0f)
                return &node;
        }
        return nullptr;
    }

    std::unique_ptr<World> m_World;

private:
    bool m_OwnsSplines = false;
    bool m_OwnsNetwork = false;
};

TEST_F(SplineNetworkDuplicateTests, ARoadDuplicatedAloneKeepsItsRuleAgainstTheOriginalPartnerUntilMovedAway)
{
    const EntityHandle high = AddRoad({{-50.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}});
    const EntityHandle ford = AddRoad({{10.0f, 0.0f, -50.0f}, {10.0f, 0.0f, 50.0f}});
    WriteAtGrade(high, ford, 60.0f, 50.0f);
    Derive();
    ASSERT_NE(NodeAt(high, ford, 10.0f, 0.0f), nullptr);
    ASSERT_EQ(NodeAt(high, ford, 10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);

    const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(*m_World, {high});
    ASSERT_EQ(duplicate.NewRoots.size(), 1u);
    const EntityHandle copy = duplicate.NewRoots.front();
    EXPECT_EQ(m_World->GetComponent<SplineNetworkOverrides>(copy)->Records[0].Other, ford);
    Derive();
    ASSERT_NE(NodeAt(copy, ford, 10.0f, 0.0f), nullptr);
    EXPECT_EQ(NodeAt(copy, ford, 10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(copy, ford, 10.0f, 0.0f)->RuleHolder, copy);
    EXPECT_EQ(NodeAt(high, ford, 10.0f, 0.0f)->RuleHolder, high);

    SetPoints(copy, {{-50.0f, 0.0f, 80.0f}, {50.0f, 0.0f, 80.0f}});
    Derive();
    EXPECT_EQ(NodeAt(copy, ford, 10.0f, 80.0f), nullptr);
    ASSERT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World).size(), 1u);
    EXPECT_EQ(SplineNetwork::Get().GetHeldRecords(*m_World)[0].Holder, copy);
    EXPECT_EQ(NodeAt(high, ford, 10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(high, ford, 10.0f, 0.0f)->RuleHolder, high);
}

TEST_F(SplineNetworkDuplicateTests, APairDuplicatedTogetherAndMovedCarriesItsRuleOnTheCopiedJunction)
{
    const EntityHandle high = AddRoad({{-50.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}});
    const EntityHandle ford = AddRoad({{10.0f, 0.0f, -50.0f}, {10.0f, 0.0f, 50.0f}});
    WriteAtGrade(high, ford, 60.0f, 50.0f);
    Derive();

    const auto duplicate = GameEngine::Editor::DuplicateEntitySubtreeRoots(*m_World, {high, ford});
    ASSERT_EQ(duplicate.NewRoots.size(), 2u);
    EntityHandle highCopy{};
    EntityHandle fordCopy{};
    for (const EntityHandle root : duplicate.NewRoots)
        (m_World->GetComponent<SplineNetworkOverrides>(root) ? highCopy : fordCopy) = root;
    ASSERT_TRUE(highCopy.IsValid());
    ASSERT_TRUE(fordCopy.IsValid());
    EXPECT_EQ(m_World->GetComponent<SplineNetworkOverrides>(highCopy)->Records[0].Other, fordCopy);

    SetPoints(highCopy, {{50.0f, 0.0f, 100.0f}, {150.0f, 0.0f, 100.0f}});
    SetPoints(fordCopy, {{110.0f, 0.0f, 50.0f}, {110.0f, 0.0f, 150.0f}});
    Derive();
    ASSERT_NE(NodeAt(highCopy, fordCopy, 110.0f, 100.0f), nullptr);
    EXPECT_EQ(NodeAt(highCopy, fordCopy, 110.0f, 100.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(highCopy, fordCopy, 110.0f, 100.0f)->RuleHolder, highCopy);
    ASSERT_NE(NodeAt(high, ford, 10.0f, 0.0f), nullptr);
    EXPECT_EQ(NodeAt(high, ford, 10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(high, ford, 10.0f, 0.0f)->RuleHolder, high);
    EXPECT_TRUE(SplineNetwork::Get().GetHeldRecords(*m_World).empty());
}

TEST_F(SplineNetworkDuplicateTests, AMemberDeletedThenRestoredKeepsItsRecords)
{
    const EntityHandle high = AddRoad({{-50.0f, 0.0f, 0.0f}, {50.0f, 0.0f, 0.0f}});
    const EntityHandle ford = AddRoad({{10.0f, 0.0f, -50.0f}, {10.0f, 0.0f, 50.0f}});
    WriteAtGrade(high, ford, 60.0f, 50.0f);
    Derive();
    const SplineNetworkOverride before = m_World->GetComponent<SplineNetworkOverrides>(high)->Records[0];

    UndoRedoService svc;
    svc.Execute(std::make_unique<DeleteEntitiesCommand>("Delete Entity", m_World.get(), nullptr,
                                                        DeleteEntitiesCommand::CollectSubtree(*m_World, high)));
    Derive();
    EXPECT_TRUE(SplineNetwork::Get().GetNodes(*m_World).empty());

    svc.Undo();
    Derive();
    ASSERT_TRUE(m_World->IsValid(high));
    EXPECT_EQ(m_World->GetComponent<SplineNetworkOverrides>(high)->Records[0], before);
    ASSERT_NE(NodeAt(high, ford, 10.0f, 0.0f), nullptr);
    EXPECT_EQ(NodeAt(high, ford, 10.0f, 0.0f)->Rule, SplineNodeRule::AtGrade);
    EXPECT_EQ(NodeAt(high, ford, 10.0f, 0.0f)->RuleHolder, high);
}

// A paving's members are byte-copied: a bed duplicated with its square is the copy's member;
// a square duplicated alone keeps excluding the original bed (World::RedirectEntityReferences).
TEST_F(SplineNetworkDuplicateTests, APavingDuplicatedWithItsBedExcludesTheCopiedBed)
{
    const EntityHandle square = AddRoad({{-20.0f, 0.0f, -20.0f}, {20.0f, 0.0f, -20.0f}, {20.0f, 0.0f, 20.0f}});
    const EntityHandle bed = AddRoad({{-2.0f, 0.0f, -2.0f}, {2.0f, 0.0f, -2.0f}, {2.0f, 0.0f, 2.0f}});
    GameEngine::Components::SplinePaving paved{};
    paved.MemberCount = 1;
    paved.Members[0] = {bed, GameEngine::Components::SplinePavingMemberMode::Exclude};
    m_World->AddComponentImmediate(square, paved);

    const auto together = GameEngine::Editor::DuplicateEntitySubtreeRoots(*m_World, {square, bed});
    ASSERT_EQ(together.NewRoots.size(), 2u);
    EntityHandle squareCopy{};
    EntityHandle bedCopy{};
    for (const EntityHandle root : together.NewRoots)
        (m_World->GetComponent<GameEngine::Components::SplinePaving>(root) ? squareCopy : bedCopy) = root;
    ASSERT_TRUE(squareCopy.IsValid());
    ASSERT_TRUE(bedCopy.IsValid());
    EXPECT_EQ(m_World->GetComponent<GameEngine::Components::SplinePaving>(squareCopy)->Members[0].Entity, bedCopy);

    const auto alone = GameEngine::Editor::DuplicateEntitySubtreeRoots(*m_World, {square});
    ASSERT_EQ(alone.NewRoots.size(), 1u);
    EXPECT_EQ(m_World->GetComponent<GameEngine::Components::SplinePaving>(alone.NewRoots.front())->Members[0].Entity, bed);
}
} // namespace
