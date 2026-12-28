#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>
#include <gtest/gtest.h>

#include <GLFW/glfw3.h>

#include "Core/Application.h"
#include "Core/Engine.h"

#include "GizmoTestCamera.h"
#include "ScenePointerTestRay.h"

#include "SceneView/SceneViewGizmos.h"
#include "SceneView/TransformTool.h"
#include "SceneView/SceneViewController.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Editor/Settings/SplineEditorSettings.h"
#include "ECS/ECSTemplates.h" // template implementations for World::GetComponent<T>
#include "ECS/Entity.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "SplineECS/SplineService.h"

#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Scripting/ScriptingABI.h"
#include "Types/Fnv1a.h"

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;

using GameEngine::ECS::Entity;
using GameEngine::ECS::World;

using GameEngine::Components::Parent;
using GameEngine::Components::LocalBounds;
using GameEngine::Components::SplineComponent;
using GameEngine::Components::Transform;
using GameEngine::Components::WorldTransform;
using GameEngine::Components::ComputeWorldPose;
using GameEngine::Components::ComputeChainRotation;

using GameEngine::Engine::Renderer::TransformHierarchySystem;

using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;

using GameEngine::Editor::SceneTools::GetGizmoLineGroups;
using GameEngine::Editor::SceneTools::GetGizmoTriangleGroups;
using GameEngine::Editor::SceneTools::GizmoCollector;
using GameEngine::Editor::SceneTools::GizmoDepthMode;
using GameEngine::Editor::SceneTools::kGizmoDepthModeDrawOrder;
using GameEngine::Editor::SceneTools::GizmoHit;
using GameEngine::Editor::SceneTools::GizmoHitKind;
using GameEngine::Editor::SceneTools::GizmoRenderContext;
using GameEngine::Editor::SceneTools::PointerButton;
using GameEngine::Editor::SceneTools::PointerPhase;
using GameEngine::Editor::SceneTools::ResetGizmoLineGroups;
using GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups;
using GameEngine::Editor::SceneTools::ScenePointerEvent;
using GameEngine::Editor::SceneTools::TransformMode;
using GameEngine::Editor::SceneTools::TransformTool;
using GameEngine::Editor::SceneTools::TransformTranslateGizmo;
using GameEngine::Editor::TestStubs::MakeGizmoTestCamera;
using GameEngine::Rendering::CameraId;
using GameEngine::Rendering::ViewId;

namespace
{

class ScopedSplineCenterPivotSetting
{
  public:
    explicit ScopedSplineCenterPivotSetting(bool value)
        : m_Previous(GameEngine::Editor::SplineEditorSettings::Get().GetPivotFromSplineCenter())
    {
        GameEngine::Editor::SplineEditorSettings::Get().SetPivotFromSplineCenter(value);
    }

    ~ScopedSplineCenterPivotSetting()
    {
        GameEngine::Editor::SplineEditorSettings::Get().SetPivotFromSplineCenter(m_Previous);
    }

  private:
    bool m_Previous = false;
};

class SceneViewTransformToolTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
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
        return EngineCore::GetInstance().EnsurePrimaryWorld();
    }

    static constexpr float kPosEpsilon = 1.0e-4f;
    static constexpr float kRotEpsilon = 1.0e-4f;
};

TEST_F(SceneViewTransformToolTests, RootEntityTranslationUpdatesWorldAndPivot)
{
    World* world = GetWorld();

    Entity entity = world->Create();

    Vector3 startPos(1.0f, 2.0f, -3.0f);
    Quaternion startRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 startScale(1.0f, 1.0f, 1.0f);

    Transform local = Transform::FromTRS(WorldPosition::FromVector3(startPos),startRot, startScale);
    entity.Set(local);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    auto* worldBefore = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldBefore, nullptr);

    Vector3 initialPivot = worldBefore->GetPosition() - WorldPosition{};

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    tool.SetPivot(WorldPosition::FromVector3(initialPivot));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    const Vector3 gizmoPivotBefore = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(gizmoPivotBefore[0], initialPivot[0], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotBefore[1], initialPivot[1], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotBefore[2], initialPivot[2], kPosEpsilon);

    const Vector3 deltaWorld(0.5f, -1.25f, 2.0f);
    tool.ApplyTranslationDelta(deltaWorld);

    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    auto* worldAfter = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldAfter, nullptr);

    Vector3 worldPosAfter = worldAfter->GetPosition() - WorldPosition{};

    EXPECT_NEAR(worldPosAfter[0], initialPivot[0] + deltaWorld[0], kPosEpsilon);
    EXPECT_NEAR(worldPosAfter[1], initialPivot[1] + deltaWorld[1], kPosEpsilon);
    EXPECT_NEAR(worldPosAfter[2], initialPivot[2] + deltaWorld[2], kPosEpsilon);

    const Vector3 gizmoPivotAfter = translateGizmo->GetPivot() - WorldPosition{};

    EXPECT_NEAR(gizmoPivotAfter[0], worldPosAfter[0], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[1], worldPosAfter[1], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[2], worldPosAfter[2], kPosEpsilon);
}

TEST_F(SceneViewTransformToolTests, TranslationKeepsOffsetPivotInSync)
{
    World* world = GetWorld();

    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(
        WorldPosition{},
        Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
        Vector3(1.0f, 1.0f, 1.0f)));

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    const Vector3 offsetPivot(10.0f, 0.0f, 5.0f);
    tool.SetPivot(WorldPosition::FromVector3(offsetPivot));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    const Vector3 deltaWorld(2.0f, 0.0f, -1.5f);
    tool.ApplyTranslationDelta(deltaWorld);

    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    const auto* localAfter = world->GetComponent<Transform>(entity.GetHandle());
    ASSERT_NE(localAfter, nullptr);
    const Vector3 posAfter = localAfter->GetPosition() - WorldPosition{};
    EXPECT_NEAR(posAfter.x, deltaWorld[0], kPosEpsilon);
    EXPECT_NEAR(posAfter.y, deltaWorld[1], kPosEpsilon);
    EXPECT_NEAR(posAfter.z, deltaWorld[2], kPosEpsilon);

    const Vector3 gizmoPivotAfter = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(gizmoPivotAfter[0], offsetPivot[0] + deltaWorld[0], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[1], offsetPivot[1] + deltaWorld[1], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[2], offsetPivot[2] + deltaWorld[2], kPosEpsilon);
}

TEST_F(SceneViewTransformToolTests, InteractiveMultiSelectionAppliesSequentialPointerMoves)
{
    World* world = GetWorld();
    Entity first = world->Create(Transform::FromTRS(
        WorldPosition{}, Quaternion{}, Vector3(1.0f, 1.0f, 1.0f)));
    Entity second = world->Create(Transform::FromTRS(
        WorldPosition{10.0, 0.0, 0.0}, Quaternion{}, Vector3(1.0f, 1.0f, 1.0f)));
    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(first.GetHandle());
    tool.SetSelectedEntities({first.GetHandle(), second.GetHandle()});
    const Vector3 pivot(0.0f, 0.0f, 0.0f);
    tool.SetPivot(WorldPosition::FromVector3(pivot));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_EQ(collector.GetGizmos().size(), 1u);
    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    GizmoHit planeHit{};
    planeHit.kind = GizmoHitKind::Plane;
    planeHit.handleId = 0u; // XY plane

    auto makeEvent = [](PointerPhase phase, float rayOriginX) {
        ScenePointerEvent event{};
        event.button = PointerButton::Left;
        event.phase = phase;
        GameEngine::Editor::TestStubs::SetTestPointerRay(event, Vector3(rayOriginX, 0.0f, -10.0f),
                                                         Vector3(0.0f, 0.0f, 1.0f));
        return event;
    };

    ASSERT_TRUE(translateGizmo->HandlePointerEvent(
        makeEvent(PointerPhase::Down, 0.0f), planeHit));
    ASSERT_TRUE(tool.IsInteractiveEditActive());
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(
        makeEvent(PointerPhase::Move, 1.0f), planeHit));
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(
        makeEvent(PointerPhase::Move, 3.0f), planeHit));

    // UIManager dispatches one coalesced pointer position per UI frame. The
    // transform tool applies each delivered delta directly to every target.
    EXPECT_NEAR(world->GetComponent<Transform>(first.GetHandle())->GetPosition().X,
                3.0f, kPosEpsilon);
    EXPECT_NEAR(world->GetComponent<Transform>(second.GetHandle())->GetPosition().X,
                13.0f, kPosEpsilon);
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(
        makeEvent(PointerPhase::Up, 3.0f), planeHit));
}

TEST_F(SceneViewTransformToolTests, RefreshPivotUsesLocalBoundsCenter)
{
    World* world = GetWorld();

    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(
        WorldPosition{1.0, 2.0, 3.0},
        Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
        Vector3(1.0f, 1.0f, 1.0f)));

    LocalBounds bounds{};
    bounds.Box.center = Vector3(8.0f, 0.0f, -2.0f);
    bounds.Box.halfExtents = Vector3(1.0f, 1.0f, 1.0f);
    entity.Set(bounds);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    tool.RefreshPivotFromTargetEntity();

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    const Vector3 pivot = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(pivot[0], 9.0f, kPosEpsilon);
    EXPECT_NEAR(pivot[1], 2.0f, kPosEpsilon);
    EXPECT_NEAR(pivot[2], 1.0f, kPosEpsilon);
}

TEST_F(SceneViewTransformToolTests, RefreshPivotUsesSplineFirstPointInsteadOfTransformOrigin)
{
    ScopedSplineCenterPivotSetting centerPivot(false);

    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);

    const auto handle = splineService->CreateSpline(GameEngine::Spline::SplineType::Linear, false);
    auto* data = splineService->GetSplineData(handle);
    ASSERT_NE(data, nullptr);
    data->AddPoint(Vector3(8.0f, 0.0f, -2.0f), 1.0f);
    data->AddPoint(Vector3(12.0f, 0.0f, -2.0f), 1.0f);
    splineService->RebuildCache(handle);

    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(
        WorldPosition{1.0, 2.0, 3.0},
        Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
        Vector3(1.0f, 1.0f, 1.0f)));

    SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    entity.Set(spline);

    LocalBounds bounds{};
    bounds.Box.center = Vector3(-20.0f, 5.0f, 4.0f);
    bounds.Box.halfExtents = Vector3(1.0f, 1.0f, 1.0f);
    entity.Set(bounds);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    tool.RefreshPivotFromTargetEntity();

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    const Vector3 pivot = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(pivot[0], 9.0f, kPosEpsilon);
    EXPECT_NEAR(pivot[1], 2.0f, kPosEpsilon);
    EXPECT_NEAR(pivot[2], 1.0f, kPosEpsilon);

    const Vector3 deltaWorld(2.0f, -1.0f, 0.5f);
    tool.ApplyTranslationDelta(deltaWorld);

    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    const Vector3 movedPivot = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(movedPivot[0], 11.0f, kPosEpsilon);
    EXPECT_NEAR(movedPivot[1], 1.0f, kPosEpsilon);
    EXPECT_NEAR(movedPivot[2], 1.5f, kPosEpsilon);

    ASSERT_GE(data->Points.size(), 1u);
    EXPECT_NEAR(data->Points.front().Position.x, 8.0f, kPosEpsilon);
    EXPECT_NEAR(data->Points.front().Position.y, 0.0f, kPosEpsilon);
    EXPECT_NEAR(data->Points.front().Position.z, -2.0f, kPosEpsilon);
}

TEST_F(SceneViewTransformToolTests, RefreshPivotCanUseSplineCenter)
{
    ScopedSplineCenterPivotSetting centerPivot(true);

    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);

    const auto handle = splineService->CreateSpline(GameEngine::Spline::SplineType::Linear, false);
    auto* data = splineService->GetSplineData(handle);
    ASSERT_NE(data, nullptr);
    data->AddPoint(Vector3(-2.0f, 0.0f, 4.0f), 1.0f);
    data->AddPoint(Vector3(6.0f, 2.0f, 12.0f), 1.0f);
    data->AddPoint(Vector3(4.0f, -4.0f, 8.0f), 1.0f);
    splineService->RebuildCache(handle);

    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(
        WorldPosition{10.0, 20.0, 30.0},
        Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
        Vector3(1.0f, 1.0f, 1.0f)));

    SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    entity.Set(spline);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    tool.RefreshPivotFromTargetEntity();

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    const Vector3 pivot = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(pivot[0], 12.0f, kPosEpsilon);
    EXPECT_NEAR(pivot[1], 19.0f, kPosEpsilon);
    EXPECT_NEAR(pivot[2], 38.0f, kPosEpsilon);
}

TEST_F(SceneViewTransformToolTests, ChildUnderRotatedScaledParentPreservesWorldDelta)
{
    World* world = GetWorld();

    Entity parent = world->Create();
    Entity child = world->Create();

    Vector3 parentPos(0.0f, 1.0f, 0.0f);
    // 45 degrees around Y with non-uniform scale to exercise full TRS math.
    const float s = std::sqrt(0.5f);
    Quaternion parentRot(s, 0.0f, s, 0.0f);
    Vector3 parentScale(2.0f, 1.5f, 0.5f);

    Transform parentLocal = Transform::FromTRS(WorldPosition::FromVector3(parentPos),parentRot, parentScale);

    Vector3 childLocalPos(1.0f, 0.0f, 0.0f);
    Quaternion childRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 childScale(1.0f, 1.0f, 1.0f);
    Transform childLocal = Transform::FromTRS(WorldPosition::FromVector3(childLocalPos),childRot, childScale);

    Parent parentComp{};
    parentComp.Entity = parent.GetHandle();

    parent.Set(parentLocal);
    child.Set(childLocal);
    child.Set(parentComp);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    auto* parentWorldBefore = world->GetComponent<WorldTransform>(parent.GetHandle());
    auto* childWorldBefore = world->GetComponent<WorldTransform>(child.GetHandle());
    ASSERT_NE(parentWorldBefore, nullptr);
    ASSERT_NE(childWorldBefore, nullptr);

    Vector3 childWorldPosBefore = childWorldBefore->GetPosition() - WorldPosition{};

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(child.GetHandle());
    tool.SetPivot(WorldPosition::FromVector3(childWorldPosBefore));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    const Vector3 deltaWorld(1.25f, -0.5f, 2.0f);
    tool.ApplyTranslationDelta(deltaWorld);

    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    auto* parentWorldAfter = world->GetComponent<WorldTransform>(parent.GetHandle());
    auto* childWorldAfter = world->GetComponent<WorldTransform>(child.GetHandle());
    ASSERT_NE(parentWorldAfter, nullptr);
    ASSERT_NE(childWorldAfter, nullptr);

    // Parent world transform must remain unchanged by child translation.
    EXPECT_EQ(parentWorldAfter->Position, parentWorldBefore->Position);
    for (int i = 0; i < 9; ++i)
    {
        EXPECT_NEAR(parentWorldAfter->Basis.Data()[i], parentWorldBefore->Basis.Data()[i], 1.0e-5f);
    }

    Vector3 childWorldPosAfter = childWorldAfter->GetPosition() - WorldPosition{};

    EXPECT_NEAR(childWorldPosAfter[0], childWorldPosBefore[0] + deltaWorld[0], kPosEpsilon);
    EXPECT_NEAR(childWorldPosAfter[1], childWorldPosBefore[1] + deltaWorld[1], kPosEpsilon);
    EXPECT_NEAR(childWorldPosAfter[2], childWorldPosBefore[2] + deltaWorld[2], kPosEpsilon);

    const Vector3 gizmoPivotAfter = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(gizmoPivotAfter[0], childWorldPosAfter[0], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[1], childWorldPosAfter[1], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[2], childWorldPosAfter[2], kPosEpsilon);
}

// A float holds the parent's 300 km position to 31 mm, so a float world-to-local step misses by millimeters.
TEST_F(SceneViewTransformToolTests, ChildOfAFarRotatedScaledParentMovesByTheExactDelta)
{
    World* world = GetWorld();
    Entity parent = world->Create();
    Entity child = world->Create();
    parent.Set(Transform::FromTRS(WorldPosition{300000.0001, 2.5, -299000.0003},
                                  Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.7f), Vector3(2.0f, 1.5f, 0.5f)));
    child.Set(Transform::FromTRS(WorldPosition{1.0, 0.25, -3.0}, Quaternion(), Vector3(1.0f, 1.0f, 1.0f)));
    child.Set(Parent{parent.GetHandle()});
    world->ProcessCommands();
    const WorldPosition before = ComputeWorldPose(*world, child.GetHandle()).GetPosition();

    TransformTool tool(*world);
    tool.SetTargetEntity(child.GetHandle());
    tool.ApplyTranslationDelta(Vector3(0.25f, 0.0f, 0.0f));
    world->ProcessCommands();

    const WorldPosition after = ComputeWorldPose(*world, child.GetHandle()).GetPosition();
    EXPECT_NEAR(after.X, before.X + 0.25, 1e-9);
    EXPECT_NEAR(after.Y, before.Y, 1e-9);
    EXPECT_NEAR(after.Z, before.Z, 1e-9);
}

// Each selected entity turns about its own origin, so its local position stays exact far from the origin.
TEST_F(SceneViewTransformToolTests, RotatingSeveralFarEntitiesKeepsEachPosition)
{
    World* world = GetWorld();
    Entity root = world->Create();
    Entity parent = world->Create();
    Entity child = world->Create();
    root.Set(Transform::FromTRS(WorldPosition{-300000.0007, 4.0, 299000.0001}, Quaternion(), Vector3(1.0f, 1.0f, 1.0f)));
    parent.Set(Transform::FromTRS(WorldPosition{300000.0001, 2.5, -299000.0003},
                                  Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.7f), Vector3(2.0f, 1.5f, 0.5f)));
    child.Set(Transform::FromTRS(WorldPosition{1.0, 0.25, -3.0}, Quaternion(), Vector3(1.0f, 1.0f, 1.0f)));
    child.Set(Parent{parent.GetHandle()});
    world->ProcessCommands();
    const WorldPosition rootBefore = ComputeWorldPose(*world, root.GetHandle()).GetPosition();
    const WorldPosition childBefore = ComputeWorldPose(*world, child.GetHandle()).GetPosition();

    TransformTool tool(*world);
    tool.SetTargetEntity(root.GetHandle());
    tool.SetSelectedEntities({root.GetHandle(), child.GetHandle()});
    tool.SetMode(GameEngine::Editor::SceneTools::TransformMode::Rotate);
    tool.ApplyRotationDeltaWorldAxis(Vector3(0.0f, 1.0f, 0.0f), 0.5f);
    world->ProcessCommands();

    const WorldPosition rootAfter = ComputeWorldPose(*world, root.GetHandle()).GetPosition();
    const WorldPosition childAfter = ComputeWorldPose(*world, child.GetHandle()).GetPosition();
    EXPECT_NEAR(rootAfter.X, rootBefore.X, 1e-9);
    EXPECT_NEAR(rootAfter.Z, rootBefore.Z, 1e-9);
    EXPECT_NEAR(childAfter.X, childBefore.X, 1e-9);
    EXPECT_NEAR(childAfter.Y, childBefore.Y, 1e-9);
    EXPECT_NEAR(childAfter.Z, childBefore.Z, 1e-9);
}

// A parent with non-uniform scale shears a rotated child's basis. A small turn changes the child's
// local rotation by that turn only.
TEST_F(SceneViewTransformToolTests, SmallTurnUnderNonUniformParentKeepsTheChildLocalRotation)
{
    World* world = GetWorld();
    Entity parent = world->Create();
    Entity child = world->Create();
    const Quaternion parentRot = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.7f);
    const Quaternion childRot = Quaternion::FromAxisAngle(Vector3(1.0f, 0.0f, 0.0f), 0.5f) *
                                Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), 0.3f);
    parent.Set(Transform::FromTRS(WorldPosition{3.0, 1.0, -2.0}, parentRot, Vector3(2.0f, 1.5f, 0.5f)));
    child.Set(Transform::FromTRS(WorldPosition{1.0, 0.0, 0.0}, childRot, Vector3(1.0f, 1.0f, 1.0f)));
    child.Set(Parent{parent.GetHandle()});
    world->ProcessCommands();

    TransformTool tool(*world);
    tool.SetTargetEntity(child.GetHandle());
    tool.SetMode(GameEngine::Editor::SceneTools::TransformMode::Rotate);
    tool.ApplyRotationDeltaWorldAxis(Vector3(0.0f, 1.0f, 0.0f), 1.0e-3f);
    world->ProcessCommands();

    const Quaternion read = world->GetComponent<Transform>(child.GetHandle())->GetRotation();
    const float cosHalf = std::fabs(read.GetGLM().w * childRot.GetGLM().w + read.GetGLM().x * childRot.GetGLM().x +
                                    read.GetGLM().y * childRot.GetGLM().y + read.GetGLM().z * childRot.GetGLM().z);
    EXPECT_LT(2.0f * std::acos(std::min(cosHalf, 1.0f)), 2.0e-3f);
}

TEST_F(SceneViewTransformToolTests, ChildUnderIdentityParentPreservesWorldDelta)
{
    World* world = GetWorld();

    Entity parent = world->Create();
    Entity child = world->Create();

    // Parent at an arbitrary world position but with identity rotation and scale.
    Vector3 parentPos(10.0f, -3.0f, 5.0f);
    Quaternion parentRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 parentScale(1.0f, 1.0f, 1.0f);

    Transform parentLocal = Transform::FromTRS(WorldPosition::FromVector3(parentPos),parentRot, parentScale);

    Vector3 childLocalPos(1.0f, 2.0f, -4.0f);
    Quaternion childRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 childScale(1.0f, 1.0f, 1.0f);
    Transform childLocal = Transform::FromTRS(WorldPosition::FromVector3(childLocalPos),childRot, childScale);

    Parent parentComp{};
    parentComp.Entity = parent.GetHandle();

    parent.Set(parentLocal);
    child.Set(childLocal);
    child.Set(parentComp);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    auto* parentWorldBefore = world->GetComponent<WorldTransform>(parent.GetHandle());
    auto* childWorldBefore = world->GetComponent<WorldTransform>(child.GetHandle());
    ASSERT_NE(parentWorldBefore, nullptr);
    ASSERT_NE(childWorldBefore, nullptr);

    Vector3 childWorldPosBefore = childWorldBefore->GetPosition() - WorldPosition{};

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(child.GetHandle());
    tool.SetPivot(WorldPosition::FromVector3(childWorldPosBefore));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    const Vector3 deltaWorld(-0.75f, 1.5f, 3.25f);
    tool.ApplyTranslationDelta(deltaWorld);

    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    auto* parentWorldAfter = world->GetComponent<WorldTransform>(parent.GetHandle());
    auto* childWorldAfter = world->GetComponent<WorldTransform>(child.GetHandle());
    ASSERT_NE(parentWorldAfter, nullptr);
    ASSERT_NE(childWorldAfter, nullptr);

    // Parent world transform must remain unchanged by child translation.
    EXPECT_EQ(parentWorldAfter->Position, parentWorldBefore->Position);
    for (int i = 0; i < 9; ++i)
    {
        EXPECT_NEAR(parentWorldAfter->Basis.Data()[i], parentWorldBefore->Basis.Data()[i], 1.0e-5f);
    }

    Vector3 childWorldPosAfter = childWorldAfter->GetPosition() - WorldPosition{};

    EXPECT_NEAR(childWorldPosAfter[0], childWorldPosBefore[0] + deltaWorld[0], kPosEpsilon);
    EXPECT_NEAR(childWorldPosAfter[1], childWorldPosBefore[1] + deltaWorld[1], kPosEpsilon);
    EXPECT_NEAR(childWorldPosAfter[2], childWorldPosBefore[2] + deltaWorld[2], kPosEpsilon);

    const Vector3 gizmoPivotAfter = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(gizmoPivotAfter[0], childWorldPosAfter[0], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[1], childWorldPosAfter[1], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[2], childWorldPosAfter[2], kPosEpsilon);
}

TEST_F(SceneViewTransformToolTests, FrameLoop_OrderMatchesEngine_KeepsGizmoInSync)
{
    World* world = GetWorld();

    Entity entity = world->Create();

    Vector3 startPos(1.0f, 2.0f, -3.0f);
    Quaternion startRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 startScale(1.0f, 1.0f, 1.0f);

    Transform local = Transform::FromTRS(WorldPosition::FromVector3(startPos),startRot, startScale);
    entity.Set(local);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    auto* worldBefore = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldBefore, nullptr);

    Vector3 initialWorldPos = worldBefore->GetPosition() - WorldPosition{};

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    tool.SetPivot(WorldPosition::FromVector3(initialWorldPos));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    ViewId viewId = 1;
    CameraId cameraId = 1;
    GizmoRenderContext context(viewId, cameraId, MakeGizmoTestCamera());

    // Frame 0: baseline render after hierarchy update; gizmo should snap to WorldTransform.
    ResetGizmoLineGroups(viewId);
    ResetGizmoTriangleGroups(viewId);
    translateGizmo->Render(context);

    const Vector3 gizmoPivotFrame0 = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(gizmoPivotFrame0[0], initialWorldPos[0], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotFrame0[1], initialWorldPos[1], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotFrame0[2], initialWorldPos[2], kPosEpsilon);

    // Frame 1: simulate the real engine ordering:
    //   ApplyTranslationDelta (Editor update)
    //   world->ProcessCommands()
    //   TransformHierarchySystem::Update()
    //   gizmo Render() during Scene View overlay.
    const Vector3 deltaWorld(0.5f, -1.25f, 2.0f);
    tool.ApplyTranslationDelta(deltaWorld);

    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    auto* worldAfter = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldAfter, nullptr);

    Vector3 worldPosAfter = worldAfter->GetPosition() - WorldPosition{};

    // Let the gizmo resample its pivot from ECS state for this frame.
    ResetGizmoLineGroups(viewId);
    ResetGizmoTriangleGroups(viewId);
    translateGizmo->Render(context);

    const Vector3 gizmoPivotAfter = translateGizmo->GetPivot() - WorldPosition{};

    // Sanity: world transform applied the expected delta.
    EXPECT_NEAR(worldPosAfter[0], initialWorldPos[0] + deltaWorld[0], kPosEpsilon);
    EXPECT_NEAR(worldPosAfter[1], initialWorldPos[1] + deltaWorld[1], kPosEpsilon);
    EXPECT_NEAR(worldPosAfter[2], initialWorldPos[2] + deltaWorld[2], kPosEpsilon);

    // Primary invariant: gizmo pivot for this frame matches the WorldTransform
    // used by rendering, i.e., no one-frame latency.
    EXPECT_NEAR(gizmoPivotAfter[0], worldPosAfter[0], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[1], worldPosAfter[1], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotAfter[2], worldPosAfter[2], kPosEpsilon);
}

TEST_F(SceneViewTransformToolTests, FrameLoop_BadOrderingProducesOneFrameDesync)
{
    World* world = GetWorld();

    Entity entity = world->Create();

    Vector3 startPos(1.0f, 2.0f, -3.0f);
    Quaternion startRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 startScale(1.0f, 1.0f, 1.0f);

    Transform local = Transform::FromTRS(WorldPosition::FromVector3(startPos),startRot, startScale);
    entity.Set(local);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    auto* worldBefore = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldBefore, nullptr);

    Vector3 worldPosFrame0 = worldBefore->GetPosition() - WorldPosition{};

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    tool.SetPivot(WorldPosition::FromVector3(worldPosFrame0));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    ViewId viewId = 2;
    CameraId cameraId = 2;
    GizmoRenderContext context(viewId, cameraId, MakeGizmoTestCamera());

    // Frame 0: baseline render; gizmo should be aligned with WorldTransform.
    ResetGizmoLineGroups(viewId);
    ResetGizmoTriangleGroups(viewId);
    translateGizmo->Render(context);

    const Vector3 gizmoPivotFrame0 = translateGizmo->GetPivot() - WorldPosition{};
    EXPECT_NEAR(gizmoPivotFrame0[0], worldPosFrame0[0], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotFrame0[1], worldPosFrame0[1], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotFrame0[2], worldPosFrame0[2], kPosEpsilon);

    // Frame 1: deliberately use a "bad" ordering where gizmo Render() runs
    // before the TransformHierarchySystem update for this frame. With the
    // current design, the TransformTool updates the gizmo pivot immediately
    // when ApplyTranslationDelta() is called, while the world transform
    // (and thus the mesh) would still be using the previous frame's
    // WorldTransform until the hierarchy system runs.
    const Vector3 deltaWorld(1.0f, -2.0f, 3.0f);
    tool.ApplyTranslationDelta(deltaWorld);

    // BAD ORDERING: render gizmo against stale WorldTransform before running
    // the hierarchy system for this frame.
    ResetGizmoLineGroups(viewId);
    ResetGizmoTriangleGroups(viewId);
    translateGizmo->Render(context);

    const Vector3 gizmoPivotFrame1 = translateGizmo->GetPivot() - WorldPosition{};

    // Now run the hierarchy update that would normally precede rendering in
    // the real engine frame loop.
    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    auto* worldAfter = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldAfter, nullptr);

    Vector3 worldPosFrame1 = worldAfter->GetPosition() - WorldPosition{};

    // Sanity: the world transform has moved by deltaWorld relative to frame 0.
    EXPECT_NEAR(worldPosFrame1[0], worldPosFrame0[0] + deltaWorld[0], kPosEpsilon);
    EXPECT_NEAR(worldPosFrame1[1], worldPosFrame0[1] + deltaWorld[1], kPosEpsilon);
    EXPECT_NEAR(worldPosFrame1[2], worldPosFrame0[2] + deltaWorld[2], kPosEpsilon);

    // Because we updated the tool (and thus the gizmo pivot) before updating
    // the hierarchy, a bad frame ordering where the gizmo overlay renders
    // before the world pass would show the gizmo at the *new* position while
    // the mesh is still drawn at the previous frame's WorldTransform. That
    // is still a one-frame gizmo/mesh desync, just in the opposite direction
    // from the original implementation that resampled the pivot from ECS in
    // Render().

    // Sanity: gizmo pivot reflects the new world position after the move.
    EXPECT_NEAR(gizmoPivotFrame1[0], worldPosFrame1[0], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotFrame1[1], worldPosFrame1[1], kPosEpsilon);
    EXPECT_NEAR(gizmoPivotFrame1[2], worldPosFrame1[2], kPosEpsilon);

    // And under this bad ordering, the position that the mesh would still be
    // using for frame 1 (worldPosFrame0) no longer matches the gizmo pivot;
    // this encodes the kind of one-frame desync we want to avoid.
    EXPECT_GT(std::fabs(gizmoPivotFrame1[0] - worldPosFrame0[0]), kPosEpsilon);
    EXPECT_GT(std::fabs(gizmoPivotFrame1[1] - worldPosFrame0[1]), kPosEpsilon);
    EXPECT_GT(std::fabs(gizmoPivotFrame1[2] - worldPosFrame0[2]), kPosEpsilon);
}

TEST_F(SceneViewTransformToolTests, RootEntityRotationAroundWorldYAxisMatchesExpectedQuaternion)
{
    World* world = GetWorld();

    Entity entity = world->Create();

    Vector3 startPos(0.0f, 0.0f, 0.0f);
    Quaternion startRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 startScale(1.0f, 1.0f, 1.0f);

    Transform local = Transform::FromTRS(WorldPosition::FromVector3(startPos),startRot, startScale);
    entity.Set(local);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    auto* worldBefore = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldBefore, nullptr);

    Vector3 pivot = worldBefore->GetPosition() - WorldPosition{};

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    tool.SetPivot(WorldPosition::FromVector3(pivot));
    tool.SetMode(GameEngine::Editor::SceneTools::TransformMode::Rotate);

    // Rotate 90 degrees (pi/2 radians) around world Y axis (axisIndex = 1).
    const float kAngle = 0.5f * 3.14159265358979323846f;
    tool.ApplyRotationDelta(1u, kAngle);

    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    auto* worldAfter = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldAfter, nullptr);

    // Extract rotation from WorldTransform by reconstructing a Transform.
    Transform worldTrsAfter;
    worldTrsAfter.Position = worldAfter->Position;
    worldTrsAfter.Basis = worldAfter->Basis;
    Quaternion worldRotAfter = worldTrsAfter.GetRotation();

    const float s = std::sqrt(0.5f);
    Quaternion expectedRot(s, 0.0f, s, 0.0f);

    {
        const auto& a = worldRotAfter.GetGLM();
        const auto& b = expectedRot.GetGLM();
        EXPECT_NEAR(a.x, b.x, kRotEpsilon);
        EXPECT_NEAR(a.y, b.y, kRotEpsilon);
        EXPECT_NEAR(a.z, b.z, kRotEpsilon);
        EXPECT_NEAR(a.w, b.w, kRotEpsilon);
    }
}

TEST_F(SceneViewTransformToolTests, RootEntityScaleDeltaUpdatesLocalAndWorldScale)
{
    World* world = GetWorld();

    Entity entity = world->Create();

    Vector3 startPos(1.0f, -2.0f, 3.0f);
    Quaternion startRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 startScale(1.0f, 2.0f, 3.0f);

    Transform local = Transform::FromTRS(WorldPosition::FromVector3(startPos),startRot, startScale);
    entity.Set(local);

    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    auto* worldBefore = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldBefore, nullptr);

    Vector3 pivot = worldBefore->GetPosition() - WorldPosition{};

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    tool.SetPivot(WorldPosition::FromVector3(pivot));
    tool.SetMode(GameEngine::Editor::SceneTools::TransformMode::Scale);

    const Vector3 deltaScale(2.0f, 0.5f, 1.5f);
    tool.ApplyScaleDelta(deltaScale);

    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    auto* localAfter = world->GetComponent<Transform>(entity.GetHandle());
    ASSERT_NE(localAfter, nullptr);
    Vector3 newLocalScale = localAfter->GetScale();

    EXPECT_NEAR(newLocalScale.x, startScale.x * deltaScale[0], kPosEpsilon);
    EXPECT_NEAR(newLocalScale.y, startScale.y * deltaScale[1], kPosEpsilon);
    EXPECT_NEAR(newLocalScale.z, startScale.z * deltaScale[2], kPosEpsilon);

    auto* worldAfter = world->GetComponent<WorldTransform>(entity.GetHandle());
    ASSERT_NE(worldAfter, nullptr);

    Transform worldTrsAfter;
    worldTrsAfter.Position = worldAfter->Position;
    worldTrsAfter.Basis = worldAfter->Basis;
    Vector3 worldScaleAfter = worldTrsAfter.GetScale();

    EXPECT_NEAR(worldScaleAfter.x, newLocalScale.x, kPosEpsilon);
    EXPECT_NEAR(worldScaleAfter.y, newLocalScale.y, kPosEpsilon);
    EXPECT_NEAR(worldScaleAfter.z, newLocalScale.z, kPosEpsilon);
}

namespace
{
// A pointer event whose ray comes straight down `ringNormal` onto the point `pivot + onRing`.
ScenePointerEvent RingPointerEvent(PointerPhase phase, const Vector3& pivot, const Vector3& onRing,
                                   const Vector3& ringNormal, bool rotateSnap45)
{
    ScenePointerEvent event{};
    event.button = PointerButton::Left;
    event.phase = phase;
    event.rotateSnap45 = rotateSnap45;
    GameEngine::Editor::TestStubs::SetTestPointerRay(event, pivot + onRing + ringNormal * 10.0f, ringNormal * -1.0f);
    return event;
}

// Drags `ring` a quarter turn around `normal`, from `tangent` through the halfway point to
// `bitangent`, through the rotate gizmo's pointer path.
void DragRingQuarterTurn(GameEngine::Editor::SceneTools::TransformRotateGizmo& rotateGizmo, const GizmoHit& ring,
                         const Vector3& pivot, const Vector3& normal, const Vector3& tangent,
                         const Vector3& bitangent, bool rotateSnap45)
{
    const Vector3 halfway = (tangent + bitangent) * std::sqrt(0.5f);
    const Vector3 path[] = {tangent, halfway, bitangent, bitangent};
    const PointerPhase phases[] = {PointerPhase::Down, PointerPhase::Move, PointerPhase::Move, PointerPhase::Up};
    for (int step = 0; step < 4; ++step)
    {
        ScenePointerEvent event = RingPointerEvent(phases[step], pivot, path[step], normal, rotateSnap45);
        // The screen-space ring measures in the camera's (right, up) frame about its forward axis;
        // the camera looks down -normal.
        event.CameraRight = tangent;
        event.CameraUp = bitangent;
        event.CameraForward = normal * -1.0f;
        ASSERT_TRUE(rotateGizmo.HandlePointerEvent(event, ring));
    }
}
} // namespace

// Dragging a rotate ring turns the entity about the axis the ring is drawn around, the way the
// pointer went, in both axis spaces. The rings are drawn along the world axes in World space and
// along the entity's axes in Local space (TransformTool::GetAxisDirections). The pointer goes a
// quarter turn around the Y ring, from the ring's tangent (the Z axis) to its bitangent (the X
// axis), so the entity's Z axis must end on the ring's X axis and its Y axis must stay where it was.
TEST_F(SceneViewTransformToolTests, RotateRingDragTurnsAboutTheDrawnAxisTowardThePointer)
{
    using GameEngine::Editor::SceneTools::TransformAxisSpace;
    using GameEngine::Editor::SceneTools::TransformRotateGizmo;
    World* world = GetWorld();
    TransformHierarchySystem hierarchySystem;

    // 45 degrees about X, so the entity's Y and Z axes are not world axes.
    const float halfAngle = 0.125f * 3.14159265358979323846f;
    const Quaternion startRot(std::cos(halfAngle), std::sin(halfAngle), 0.0f, 0.0f);
    const Vector3 pivot(0.0f, 0.0f, 0.0f);

    for (const bool rotateSnap45 : {false, true})
    {
        for (const TransformAxisSpace space : {TransformAxisSpace::World, TransformAxisSpace::Local})
        {
            SCOPED_TRACE(space == TransformAxisSpace::World ? "World" : "Local");
            SCOPED_TRACE(rotateSnap45 ? "snapped" : "free");
            world->Clear();
            Entity entity = world->Create(Transform::FromTRS(WorldPosition::FromVector3(pivot),startRot, Vector3(1.0f, 1.0f, 1.0f)));
            world->ProcessCommands();
            hierarchySystem.Update(*world, 0.0f);

            Vector3 ringAxes[3] = {Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f)};
            if (space == TransformAxisSpace::Local)
            {
                for (Vector3& ringAxis : ringAxes)
                {
                    ringAxis = startRot.Rotate(ringAxis);
                }
            }

            TransformTool tool(*GetWorld());
            tool.SetTargetEntity(entity.GetHandle());
            tool.SetMode(TransformMode::Rotate);
            tool.SetAxisSpace(space);
            tool.SetPivot(WorldPosition::FromVector3(pivot));

            GizmoCollector collector;
            tool.GatherGizmos(collector);
            ASSERT_EQ(collector.GetGizmos().size(), 1u);
            auto* rotateGizmo = dynamic_cast<TransformRotateGizmo*>(collector.GetGizmos()[0]);
            ASSERT_NE(rotateGizmo, nullptr);

            GizmoHit yRing{};
            yRing.kind = GizmoHitKind::Axis;
            yRing.handleId = 1u;
            const Vector3& normal = ringAxes[1];
            const Vector3& tangent = ringAxes[2];
            const Vector3& bitangent = ringAxes[0];
            DragRingQuarterTurn(*rotateGizmo, yRing, pivot, normal, tangent, bitangent, rotateSnap45);

            const Quaternion after = world->GetComponent<Transform>(entity.GetHandle())->GetRotation();
            const Vector3 entityY = after.Rotate(Vector3(0.0f, 1.0f, 0.0f));
            const Vector3 entityZ = after.Rotate(Vector3(0.0f, 0.0f, 1.0f));
            const Vector3 startY = startRot.Rotate(Vector3(0.0f, 1.0f, 0.0f));
            const Vector3 startZ = startRot.Rotate(Vector3(0.0f, 0.0f, 1.0f));
            // The turn about the ring's normal by +90 degrees, which carries the tangent onto the bitangent.
            const Quaternion turn = Quaternion::FromAxisAngle(normal, 0.5f * 3.14159265358979323846f);
            EXPECT_NEAR(Vector3::Dot(turn.Rotate(tangent), bitangent), 1.0f, kRotEpsilon);
            EXPECT_NEAR(Vector3::Dot(entityY, turn.Rotate(startY)), 1.0f, kRotEpsilon);
            EXPECT_NEAR(Vector3::Dot(entityZ, turn.Rotate(startZ)), 1.0f, kRotEpsilon);
        }
    }
}

// Under a parent with non-uniform scale, the Local axes are the chain rotation of the unit axes, not
// the axes of the sheared basis. A drag of the Local X handle moves the entity along that axis.
TEST_F(SceneViewTransformToolTests, LocalAxesUnderNonUniformParentFollowTheChainRotation)
{
    using GameEngine::Editor::SceneTools::TransformAxisSpace;
    World* world = GetWorld();
    Entity parent = world->Create();
    Entity child = world->Create();
    const Quaternion childRot = Quaternion::FromAxisAngle(Vector3(1.0f, 0.0f, 0.0f), 0.5f) *
                                Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), 0.3f);
    parent.Set(Transform::FromTRS(WorldPosition{3.0, 1.0, -2.0}, Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.7f),
                                  Vector3(2.0f, 1.5f, 0.5f)));
    child.Set(Transform::FromTRS(WorldPosition{1.0, 0.0, 0.0}, childRot, Vector3(1.0f, 1.0f, 1.0f)));
    child.Set(Parent{parent.GetHandle()});
    world->ProcessCommands();
    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    const Quaternion chain = ComputeChainRotation(*world, child.GetHandle());
    const Vector3 axisX = chain.Rotate(Vector3(1.0f, 0.0f, 0.0f));
    const Vector3 axisY = chain.Rotate(Vector3(0.0f, 1.0f, 0.0f));
    const WorldPosition before = ComputeWorldPose(*world, child.GetHandle()).GetPosition();
    const Vector3 pivot = before - WorldPosition{};

    TransformTool tool(*world);
    tool.SetTargetEntity(child.GetHandle());
    tool.SetAxisSpace(TransformAxisSpace::Local);
    tool.SetPivot(WorldPosition::FromVector3(pivot));
    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_EQ(collector.GetGizmos().size(), 1u);
    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    // The pointer looks down the Local Y axis and moves one meter along the Local X axis.
    GizmoHit xHandle{};
    xHandle.kind = GizmoHitKind::Axis;
    xHandle.handleId = 0u;
    ScenePointerEvent event{};
    event.button = PointerButton::Left;
    event.phase = PointerPhase::Down;
    GameEngine::Editor::TestStubs::SetTestPointerRay(event, pivot + axisY * 5.0f, axisY * -1.0f);
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(event, xHandle));
    event.phase = PointerPhase::Move;
    GameEngine::Editor::TestStubs::SetTestPointerRay(event, pivot + axisX + axisY * 5.0f, axisY * -1.0f);
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(event, xHandle));
    event.phase = PointerPhase::Up;
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(event, xHandle));
    world->ProcessCommands();

    const WorldPosition after = ComputeWorldPose(*world, child.GetHandle()).GetPosition();
    EXPECT_NEAR(after.X - before.X, axisX.x, kPosEpsilon);
    EXPECT_NEAR(after.Y - before.Y, axisX.y, kPosEpsilon);
    EXPECT_NEAR(after.Z - before.Z, axisX.z, kPosEpsilon);
}

// Dragging the screen-space ring (enhanced mode) a quarter turn from the camera's right to its up
// turns the entity a quarter turn about the camera's forward axis, the way the pointer went: on
// screen, the entity's point on the right moves to the top.
TEST_F(SceneViewTransformToolTests, ScreenRingDragTurnsAboutTheViewAxisTowardThePointer)
{
    using GameEngine::Editor::SceneTools::TransformRotateGizmo;
    World* world = GetWorld();
    TransformHierarchySystem hierarchySystem;

    const float halfAngle = 0.125f * 3.14159265358979323846f;
    const Quaternion startRot(std::cos(halfAngle), std::sin(halfAngle), 0.0f, 0.0f);
    const Vector3 pivot(0.0f, 0.0f, 0.0f);
    Entity entity = world->Create(Transform::FromTRS(WorldPosition::FromVector3(pivot),startRot, Vector3(1.0f, 1.0f, 1.0f)));
    world->ProcessCommands();
    hierarchySystem.Update(*world, 0.0f);

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    tool.SetMode(TransformMode::Rotate);
    tool.SetRotateGizmoEnhanced(true);
    tool.SetPivot(WorldPosition::FromVector3(pivot));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_EQ(collector.GetGizmos().size(), 1u);
    auto* rotateGizmo = dynamic_cast<TransformRotateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(rotateGizmo, nullptr);

    // A camera looking down +Z with +X right and +Y up.
    const Vector3 right(1.0f, 0.0f, 0.0f);
    const Vector3 up(0.0f, 1.0f, 0.0f);
    const Vector3 forward(0.0f, 0.0f, 1.0f);
    GizmoHit screenRing{};
    screenRing.kind = GizmoHitKind::Axis;
    screenRing.handleId = 3u; // TransformRotateGizmo's screen-space ring handle
    DragRingQuarterTurn(*rotateGizmo, screenRing, pivot, forward * -1.0f, right, up, false);

    const Quaternion after = world->GetComponent<Transform>(entity.GetHandle())->GetRotation();
    const Quaternion turn = Quaternion::FromAxisAngle(forward, 0.5f * 3.14159265358979323846f);
    EXPECT_NEAR(Vector3::Dot(turn.Rotate(right), up), 1.0f, kRotEpsilon);
    for (const Vector3& axis : {Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f)})
    {
        EXPECT_NEAR(Vector3::Dot(after.Rotate(axis), turn.Rotate(startRot.Rotate(axis))), 1.0f, kRotEpsilon);
    }
}

TEST_F(SceneViewTransformToolTests, KeyEventsDoNotSwitchModeOnRAndU)
{
    TransformTool tool(*GetWorld());

    EXPECT_EQ(tool.GetMode(), TransformMode::Translate);

    GameEngine::Editor::SceneTools::SceneKeyEvent event{};
    event.pressed = true;
    event.alt = false;
    event.ctrl = false;
    event.shift = false;

    // Tool-mode keys are handled by SceneViewPanel catalog bindings, not
    // TransformTool. OnKeyEvent only toggles World/Local via the catalog,
    // which the EditorTests stub never matches.
    event.keyCode = static_cast<std::uint32_t>(GLFW_KEY_R);
    tool.OnKeyEvent(event);
    EXPECT_EQ(tool.GetMode(), TransformMode::Translate);

    event.keyCode = static_cast<std::uint32_t>(GLFW_KEY_U);
    tool.OnKeyEvent(event);
    EXPECT_EQ(tool.GetMode(), TransformMode::Translate);
}

TEST_F(SceneViewTransformToolTests, ClearingMissingExternalPointTargetDoesNotCancelEntityDrag)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    Entity entity = world->Create();

    Vector3 startPos(0.0f, 0.0f, 0.0f);
    Quaternion startRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3 startScale(1.0f, 1.0f, 1.0f);
    entity.Set(Transform::FromTRS(WorldPosition::FromVector3(startPos),startRot, startScale));
    world->ProcessCommands();

    TransformTool tool(*GetWorld());
    tool.SetTargetEntity(entity.GetHandle());
    Vector3 pivot(startPos.x, startPos.y, startPos.z);
    tool.SetPivot(WorldPosition::FromVector3(pivot));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    using GameEngine::Editor::SceneTools::GizmoHit;
    using GameEngine::Editor::SceneTools::GizmoHitKind;
    using GameEngine::Editor::SceneTools::PointerButton;
    using GameEngine::Editor::SceneTools::PointerPhase;
    using GameEngine::Editor::SceneTools::ScenePointerEvent;

    GizmoHit hit{};
    hit.kind = GizmoHitKind::Axis;
    hit.handleId = 0u;
    hit.distance = 1.0f;

    ScenePointerEvent down{};
    down.button = PointerButton::Left;
    down.phase = PointerPhase::Down;
    GameEngine::Editor::TestStubs::SetTestPointerRay(down, Vector3(startPos.x, startPos.y, startPos.z + 5.0f),
                                                     Vector3(0.0f, 0.0f, -1.0f));

    ASSERT_TRUE(translateGizmo->HandlePointerEvent(down, hit));
    EXPECT_TRUE(tool.IsInteractiveEditActive());

    // The spline tool calls this while the spline entity itself is selected
    // and no knot/handle is selected. It must not reset the active root drag.
    tool.ClearExternalPointTarget();
    EXPECT_TRUE(tool.IsInteractiveEditActive());

    ScenePointerEvent move1 = down;
    move1.phase = PointerPhase::Move;
    GameEngine::Editor::TestStubs::SetTestPointerRay(move1, down.AnchorRay.origin + Vector3(1.0f, 0.0f, 0.0f),
                                                     down.AnchorRay.direction);
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(move1, hit));

    tool.ClearExternalPointTarget();
    EXPECT_TRUE(tool.IsInteractiveEditActive());

    ScenePointerEvent move2 = down;
    move2.phase = PointerPhase::Move;
    GameEngine::Editor::TestStubs::SetTestPointerRay(move2, down.AnchorRay.origin + Vector3(2.0f, 0.0f, 0.0f),
                                                     down.AnchorRay.direction);
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(move2, hit));

    ScenePointerEvent up = down;
    up.phase = PointerPhase::Up;
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(up, hit));
    EXPECT_FALSE(tool.IsInteractiveEditActive());

    auto* tAfter = world->GetComponent<Transform>(entity.GetHandle());
    ASSERT_NE(tAfter, nullptr);
    const Vector3 posAfter = tAfter->GetPosition() - WorldPosition{};
    EXPECT_NEAR(posAfter.x, 2.0f, kPosEpsilon);
    EXPECT_NEAR(posAfter.y, 0.0f, kPosEpsilon);
    EXPECT_NEAR(posAfter.z, 0.0f, kPosEpsilon);
}

TEST_F(SceneViewTransformToolTests, GizmoDragTranslateCoalescesToSingleUndoAndUndoRedoRestoresTransform)
{
    World* world = GetWorld();
    ASSERT_NE(world, nullptr);

    Entity entity = world->Create();

    Vector3 startPos(0.0f, 0.0f, 0.0f);
    Quaternion startRot(1.0f, 0.0f, 0.0f, 0.0f);
    Vector3   startScale(1.0f, 1.0f, 1.0f);
    Transform local = Transform::FromTRS(WorldPosition::FromVector3(startPos),startRot, startScale);
    entity.Set(local);
    world->ProcessCommands();

    GameEngine::Editor::UndoRedoService undo;
    GameEngine::Editor::EditorChangeNotifications changes;

    TransformTool tool(*GetWorld());
    tool.SetUndoRedoService(&undo);
    tool.SetChangeNotifications(&changes);
    tool.SetTargetEntity(entity.GetHandle());

    Vector3 pivot(startPos.x, startPos.y, startPos.z);
    tool.SetPivot(WorldPosition::FromVector3(pivot));

    GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_FALSE(collector.Empty());
    ASSERT_EQ(collector.GetGizmos().size(), 1u);

    auto* translateGizmo = dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translateGizmo, nullptr);

    // Simulate a simple X-axis drag via pointer events:
    // - ray origin shifts along +X while pointing toward -Z
    // - this produces deterministic line projections for the gizmo math
    using GameEngine::Editor::SceneTools::GizmoHit;
    using GameEngine::Editor::SceneTools::GizmoHitKind;
    using GameEngine::Editor::SceneTools::PointerButton;
    using GameEngine::Editor::SceneTools::PointerPhase;
    using GameEngine::Editor::SceneTools::ScenePointerEvent;
    using GameEngine::Mathematics::Vector3;

    GizmoHit hit{};
    hit.kind = GizmoHitKind::Axis;
    hit.handleId = 0u; // X axis
    hit.distance = 1.0f;

    ScenePointerEvent down{};
    down.button = PointerButton::Left;
    down.phase = PointerPhase::Down;
    GameEngine::Editor::TestStubs::SetTestPointerRay(down, Vector3(startPos.x, startPos.y, startPos.z + 5.0f),
                                                     Vector3(0.0f, 0.0f, -1.0f));

    ASSERT_TRUE(translateGizmo->HandlePointerEvent(down, hit));
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_EQ(undo.GetRedoCount(), 0u);

    ScenePointerEvent move1 = down;
    move1.phase = PointerPhase::Move;
    GameEngine::Editor::TestStubs::SetTestPointerRay(move1, down.AnchorRay.origin + Vector3(1.0f, 0.0f, 0.0f),
                                                     down.AnchorRay.direction);
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(move1, hit));
    EXPECT_EQ(undo.GetUndoCount(), 0u); // still previewing

    ScenePointerEvent move2 = down;
    move2.phase = PointerPhase::Move;
    GameEngine::Editor::TestStubs::SetTestPointerRay(move2, down.AnchorRay.origin + Vector3(2.0f, 0.0f, 0.0f),
                                                     down.AnchorRay.direction);
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(move2, hit));
    EXPECT_EQ(undo.GetUndoCount(), 0u); // still previewing

    ScenePointerEvent up = down;
    up.phase = PointerPhase::Up;
    ASSERT_TRUE(translateGizmo->HandlePointerEvent(up, hit));

    // One command for the whole drag.
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_EQ(undo.GetRedoCount(), 0u);

    auto* tAfter = world->GetComponent<Transform>(entity.GetHandle());
    ASSERT_NE(tAfter, nullptr);
    Vector3 posAfter = tAfter->GetPosition() - WorldPosition{};
    EXPECT_NEAR(posAfter.x, 2.0f, kPosEpsilon);
    EXPECT_NEAR(posAfter.y, 0.0f, kPosEpsilon);
    EXPECT_NEAR(posAfter.z, 0.0f, kPosEpsilon);

    undo.Undo();
    auto* tUndo = world->GetComponent<Transform>(entity.GetHandle());
    ASSERT_NE(tUndo, nullptr);
    Vector3 posUndo = tUndo->GetPosition() - WorldPosition{};
    EXPECT_NEAR(posUndo.x, startPos.x, kPosEpsilon);
    EXPECT_NEAR(posUndo.y, startPos.y, kPosEpsilon);
    EXPECT_NEAR(posUndo.z, startPos.z, kPosEpsilon);

    undo.Redo();
    auto* tRedo = world->GetComponent<Transform>(entity.GetHandle());
    ASSERT_NE(tRedo, nullptr);
    Vector3 posRedo = tRedo->GetPosition() - WorldPosition{};
    EXPECT_NEAR(posRedo.x, 2.0f, kPosEpsilon);
    EXPECT_NEAR(posRedo.y, 0.0f, kPosEpsilon);
    EXPECT_NEAR(posRedo.z, 0.0f, kPosEpsilon);
}

// Manipulation handles are drawn unoccluded and after every other gizmo. Every
// group a transform gizmo emits must carry Handle: a SceneDepth group leaves
// part of a handle dimmed wherever geometry sits in front of it, and an
// AlwaysOnTop group is drawn before a transparent world overlay that then tints
// it.
TEST_F(SceneViewTransformToolTests, TransformHandlesRenderAsHandles)
{
    World* world = GetWorld();

    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(
        WorldPosition{},
        Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
        Vector3(1.0f, 1.0f, 1.0f)));
    world->ProcessCommands();

    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(*world, 0.0f);

    struct ModeCase
    {
        TransformMode Mode;
        const char*   Name;
    };
    const ModeCase cases[] = {
        {TransformMode::Translate, "Translate"},
        {TransformMode::Rotate, "Rotate"},
        {TransformMode::Scale, "Scale"},
    };

    const ViewId viewId = 7;
    const CameraId cameraId = 7;

    for (const ModeCase& testCase : cases)
    {
        TransformTool tool(*GetWorld());
        tool.SetTargetEntity(entity.GetHandle());
        const Vector3 pivot(0.0f, 0.0f, 0.0f);
        tool.SetPivot(WorldPosition::FromVector3(pivot));
        tool.SetMode(testCase.Mode);

        GizmoCollector collector;
        tool.GatherGizmos(collector);
        ASSERT_EQ(collector.GetGizmos().size(), 1u) << testCase.Name;

        GizmoRenderContext context(viewId, cameraId, MakeGizmoTestCamera());
        ResetGizmoLineGroups(viewId);
        ResetGizmoTriangleGroups(viewId);
        collector.GetGizmos()[0]->Render(context);

        // Either collection may legitimately be absent — the accessors return
        // null for an empty set, and the rotate rings are solid tubes, so that
        // gizmo emits triangles and no lines. What must hold is that the gizmo
        // drew something and that everything it drew is a handle.
        const auto* lineGroups = GetGizmoLineGroups(viewId);
        const auto* triGroups = GetGizmoTriangleGroups(viewId);

        std::size_t vertexCount = 0;
        if (lineGroups)
        {
            for (const auto& group : *lineGroups)
            {
                vertexCount += group.vertices.size();
                EXPECT_EQ(group.depthMode, GizmoDepthMode::Handle)
                    << testCase.Name << " line group";
            }
        }
        if (triGroups)
        {
            for (const auto& group : *triGroups)
            {
                vertexCount += group.vertices.size();
                EXPECT_EQ(group.depthMode, GizmoDepthMode::Handle)
                    << testCase.Name << " triangle group";
            }
        }
        EXPECT_GT(vertexCount, 0u) << testCase.Name << " emitted no geometry";

        // The mode is sticky context state shared by every gizmo in the frame,
        // so the scope must restore it or the descriptive gizmos rendered after
        // this one inherit the handle mode.
        EXPECT_EQ(context.GetDepthMode(), GizmoDepthMode::SceneDepth) << testCase.Name;
    }
}

// The overlay pass draws the handles after every other depth mode, so a transparent world overlay
// cannot tint them.
TEST(SceneViewGizmoDrawOrder, HandlesDrawLast)
{
    ASSERT_FALSE(kGizmoDepthModeDrawOrder.empty());
    EXPECT_EQ(kGizmoDepthModeDrawOrder.back(), GizmoDepthMode::Handle);
    EXPECT_EQ(std::count(kGizmoDepthModeDrawOrder.begin(), kGizmoDepthModeDrawOrder.end(), GizmoDepthMode::Handle), 1);
}

// The vertices the translate gizmo of an entity at `entityPosition` emits, seen from `eye`: the line
// streams, then the triangle streams, in the order the view draws them.
struct TranslateGizmoDraw
{
    std::vector<float> Lines;
    std::vector<float> Triangles;
};

TranslateGizmoDraw RenderTranslateGizmo(World& world, const WorldPosition& entityPosition, const WorldPosition& eye,
                                        ViewId viewId)
{
    Entity entity = world.Create();
    entity.Set(Transform::FromTRS(entityPosition, Quaternion(1.0f, 0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)));
    world.ProcessCommands();
    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(world, 0.0f);

    TransformTool tool(world);
    tool.SetTargetEntity(entity.GetHandle());
    tool.RefreshPivotFromTargetEntity();
    tool.SetMode(TransformMode::Translate);
    GizmoCollector collector;
    tool.GatherGizmos(collector);

    GizmoRenderContext context(viewId, viewId, MakeGizmoTestCamera(eye), &eye, nullptr, &world);
    ResetGizmoLineGroups(viewId);
    ResetGizmoTriangleGroups(viewId);
    for (auto* gizmo : collector.GetGizmos())
        gizmo->Render(context);

    TranslateGizmoDraw draw;
    if (const auto* lines = GetGizmoLineGroups(viewId))
        for (const auto& group : *lines)
            draw.Lines.insert(draw.Lines.end(), group.vertices.begin(), group.vertices.end());
    if (const auto* triangles = GetGizmoTriangleGroups(viewId))
        for (const auto& group : *triangles)
            draw.Triangles.insert(draw.Triangles.end(), group.vertices.begin(), group.vertices.end());
    return draw;
}

// 300 km out the translate gizmo draws in the view's render-origin frame: its center vertex is the
// entity's offset from the render origin, not a world value near 300 km. The entity sits on a
// 32-bit value, so the 32-bit pivot is not what this measures.
TEST_F(SceneViewTransformToolTests, FarTranslateGizmoCenterIsTheEntityOffsetFromTheRenderOrigin)
{
    constexpr double kCenterTolerance = 1.0e-3;
    const WorldPosition entityPosition{300000.0, 2.0, 300000.0};
    const WorldPosition eye{300000.0, 2.0, 299995.0};
    const TranslateGizmoDraw draw = RenderTranslateGizmo(*GetWorld(), entityPosition, eye, ViewId{41});

    const WorldPosition origin =
        WorldPosition::FromSector(GameEngine::Engine::Renderer::ComputeRenderOriginSector(eye), Vector3{});
    const GameEngine::Mathematics::Vector3F64 expected = entityPosition.ExactOffsetFrom(origin);
    ASSERT_FALSE(draw.Lines.empty());
    double nearest = std::numeric_limits<double>::max();
    for (std::size_t i = 0; i + 2 < draw.Lines.size(); i += 3)
    {
        const double dx = draw.Lines[i] - expected.X;
        const double dy = draw.Lines[i + 1] - expected.Y;
        const double dz = draw.Lines[i + 2] - expected.Z;
        nearest = std::min(nearest, std::sqrt(dx * dx + dy * dy + dz * dz));
    }
    EXPECT_LT(nearest, kCenterTolerance);
}

// Near the origin the gizmo keeps its bits: the streams of an entity at (10.3, 2, 10.3) seen from
// (10.3, 2, 5.3), sector (0,0,0), hash to the values pinned before the draw interface took exact
// world positions (default settings).
TEST_F(SceneViewTransformToolTests, NearOriginTranslateGizmoKeepsItsVertexBits)
{
    constexpr std::size_t kPinnedLineFloats = 90;
    constexpr std::size_t kPinnedTriangleFloats = 5004;
    constexpr std::uint64_t kPinnedLineHash = 0xb56099fdd7d085c1ull;
    constexpr std::uint64_t kPinnedTriangleHash = 0x34ba9511e91eaa09ull;
    const TranslateGizmoDraw draw =
        RenderTranslateGizmo(*GetWorld(), WorldPosition{10.3, 2.0, 10.3}, WorldPosition{10.3, 2.0, 5.3}, ViewId{42});

    ASSERT_EQ(draw.Lines.size(), kPinnedLineFloats);
    ASSERT_EQ(draw.Triangles.size(), kPinnedTriangleFloats);
    EXPECT_EQ(GameEngine::Hashing::Fnv1a64(draw.Lines.data(), draw.Lines.size() * sizeof(float)), kPinnedLineHash);
    EXPECT_EQ(GameEngine::Hashing::Fnv1a64(draw.Triangles.data(), draw.Triangles.size() * sizeof(float)),
              kPinnedTriangleHash);
}

// The opt-in must stay an opt-in: an unqualified draw still depth-tests, so a
// gizmo added later gets occlusion without knowing the mode exists.
TEST_F(SceneViewTransformToolTests, UnqualifiedDrawsStaySceneDepth)
{
    const ViewId viewId = 8;
    const CameraId cameraId = 8;

    GizmoRenderContext context(viewId, cameraId, MakeGizmoTestCamera());
    EXPECT_EQ(context.GetDepthMode(), GizmoDepthMode::SceneDepth);

    ResetGizmoLineGroups(viewId);

    const Vector3 from(0.0f, 0.0f, 0.0f);
    const Vector3 to(1.0f, 0.0f, 0.0f);
    const GameEngine::Color color(1.0f, 1.0f, 1.0f, 1.0f);
    context.DrawColoredLine(context.ToDrawFrame(WorldPosition::FromVector3(from)),
                            context.ToDrawFrame(WorldPosition::FromVector3(to)), color, 1.0f);

    const auto* lineGroups = GetGizmoLineGroups(viewId);
    ASSERT_NE(lineGroups, nullptr);
    ASSERT_EQ(lineGroups->size(), 1u);
    EXPECT_EQ((*lineGroups)[0].depthMode, GizmoDepthMode::SceneDepth);
}

} // namespace

TEST_F(SceneViewTransformToolTests, IndependentWorldBindingsDoNotEditCollidingHandles)
{
    World first;
    World second;
    auto a = first.Create();
    auto b = second.Create();
    ASSERT_EQ(a.GetHandle(), b.GetHandle());
    a.Set(Transform::FromTRS(WorldPosition{1.0, 0.0, 0.0}, Quaternion(1, 0, 0, 0), Vector3(1, 1, 1)));
    b.Set(Transform::FromTRS(WorldPosition{10.0, 0.0, 0.0}, Quaternion(1, 0, 0, 0), Vector3(1, 1, 1)));
    first.ProcessCommands();
    second.ProcessCommands();
    TransformHierarchySystem hierarchy;
    hierarchy.Update(first, 0);
    hierarchy.Update(second, 0);
    TransformTool selected(first);
    TransformTool unselected(second);
    selected.SetTargetEntity(a.GetHandle());
    selected.ApplyTranslationDelta(Vector3(5, 0, 0));
    unselected.ApplyTranslationDelta(Vector3(5, 0, 0));
    first.ProcessCommands();
    second.ProcessCommands();
    hierarchy.Update(first, 0);
    hierarchy.Update(second, 0);
    EXPECT_DOUBLE_EQ(first.GetComponent<WorldTransform>(a.GetHandle())->Position.X, 6.0);
    EXPECT_DOUBLE_EQ(second.GetComponent<WorldTransform>(b.GetHandle())->Position.X, 10.0);
}

TEST(SceneViewOwnership, MeasureSelectionIsLocalAndResetsWithItsWorld)
{
    World first;
    World second;
    const auto a = first.Create().GetHandle();
    const auto b = second.Create().GetHandle();
    ASSERT_EQ(a, b);
    GameEngine::Editor::SceneTools::MeasureSceneGizmo gizmoA(first);
    GameEngine::Editor::SceneTools::MeasureSceneGizmo gizmoB(second);
    gizmoA.Selection() = {a, 1};
    EXPECT_FALSE(gizmoB.Selection().IsValid());
    gizmoB.Selection() = {b, 2};
    first.Clear();
    EXPECT_FALSE(gizmoA.Selection().IsValid());
    EXPECT_EQ(gizmoB.Selection().Endpoint, 2);
}

// A press whose pick is deferred (the scene TLAS is refitting on the job
// system) is neither a miss nor a hit: the tool arms no marquee, and the
// release does not pick again. The owner applies the press once, as a click,
// when the refit finishes.
TEST_F(SceneViewTransformToolTests, DeferredPressArmsNoMarqueeAndIsNotPickedAgain)
{
    using GameEngine::Editor::SceneTools::PointerButton;
    using GameEngine::Editor::SceneTools::PointerPhase;
    using GameEngine::Editor::SceneTools::ScenePickOutcome;
    using GameEngine::Editor::SceneTools::ScenePointerEvent;

    TransformTool tool(*GetWorld());
    int picks = 0;
    int marquees = 0;
    tool.SetScenePickDelegate([&picks](const ScenePointerEvent&, bool)
    {
        ++picks;
        return ScenePickOutcome{{}, /*Deferred=*/true};
    });
    tool.SetOnEntitiesMarqueeCallback(
        [&marquees](const std::vector<GameEngine::ECS::EntityHandle>&, bool) { ++marquees; });

    ScenePointerEvent down{};
    down.button = PointerButton::Left;
    down.phase = PointerPhase::Down;
    down.viewX = 100.0f;
    down.viewY = 100.0f;
    GameEngine::Editor::TestStubs::SetTestPointerRay(down, Vector3(0.0f, 5.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f));
    // A marquee arms only with a camera forward to build its plane from.
    down.CameraForward = down.AnchorRay.direction;
    ScenePointerEvent up = down;
    up.phase = PointerPhase::Up;

    // Released in place.
    tool.OnPointerEvent(down);
    tool.OnPointerEvent(up);
    EXPECT_EQ(picks, 1) << "the release picked the deferred press again";
    EXPECT_EQ(marquees, 0);

    // Dragged past the marquee threshold before the release.
    ScenePointerEvent move = down;
    move.phase = PointerPhase::Move;
    move.viewX = 160.0f;
    move.viewY = 160.0f;
    ScenePointerEvent upAway = move;
    upAway.phase = PointerPhase::Up;
    tool.OnPointerEvent(down);
    tool.OnPointerEvent(move);
    tool.OnPointerEvent(upAway);
    EXPECT_EQ(picks, 2) << "one pick per press";
    EXPECT_EQ(marquees, 0) << "a deferred press armed a marquee";
}

namespace
{
using GameEngine::ECS::EntityHandle;
using GameEngine::Editor::EditorChangeNotifications;
using GameEngine::Editor::UndoRedoService;
using GameEngine::Editor::SceneTools::IGizmo;
using GameEngine::Editor::SceneTools::TransformAxisSpace;
using GameEngine::Editor::SceneTools::TransformRotateGizmo;
using GameEngine::Editor::SceneTools::TransformScaleGizmo;
using GameEngine::Mathematics::Matrix3x3;
using GameEngine::Mathematics::ToRadians;

constexpr int kBasisElementCount = 9;
constexpr int kAxisCount = 3;
constexpr WorldPosition kShapeStartPosition{1.0, 2.0, 3.0};
// The pointer ray starts this far from the point it passes through.
constexpr float kPointerDistance = 10.0f;
// A scale handle drag presses one meter from the pivot, so the factor is the pointer's distance in meters.
constexpr float kScalePressDistance = 1.0f;
constexpr float kUniformScalePressX = 100.0f;
// A long drag goes up 400 steps, down 200 steps and up 400 steps: 1,000 steps that end 600 steps from the press.
constexpr int kLongDragUpSteps = 400;
constexpr int kLongDragDownSteps = 200;
constexpr float kLongRingStepRadians = 0.002f;
// Each step changes the scale by more than the scale gizmo's dead band of 0.1 percent.
constexpr float kLongScaleStepMeters = 0.004f;

Matrix3x3 RotationBasis(const Quaternion& rotation)
{
    return Transform::FromTRS(WorldPosition{}, rotation, Vector3(1.0f, 1.0f, 1.0f)).Basis;
}

// The basis of a node turned 45 degrees about Z under a parent scaled (2, 1, 1): the columns (1.41421, 0.70711, 0),
// (-1.41421, 0.70711, 0) and (0, 0, 1). The X and Y columns are not orthogonal.
Matrix3x3 ShearedBasis()
{
    const Matrix3x3 parentScale =
        Matrix3x3::FromRows(Vector3(2.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f));
    return parentScale * RotationBasis(Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), ToRadians(45.0f)));
}

// A turn of 30 degrees about Y with scale (-1, 1, 1): the determinant is -1.
Matrix3x3 MirroredBasis()
{
    return Transform::FromTRS(WorldPosition{}, Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), ToRadians(30.0f)),
                              Vector3(-1.0f, 1.0f, 1.0f))
        .Basis;
}

// A basis that a rotation times a positive scale cannot hold.
struct BasisCase
{
    const char* Name;
    Matrix3x3 Basis;
};

std::array<BasisCase, 2> ShearedAndMirroredBases()
{
    return {{{"sheared", ShearedBasis()}, {"mirrored", MirroredBasis()}}};
}

// The positive controls of the shape tests: the bases hold a shear and a mirror.
void AssertTheBasesHoldAShearAndAMirror()
{
    const Matrix3x3 sheared = ShearedBasis();
    ASSERT_GT(std::fabs(Vector3::Dot(Vector3(sheared[0]), Vector3(sheared[1]))), 1.0f)
        << "positive control: the X and Y columns of the sheared basis are not orthogonal";
    ASSERT_NEAR(glm::determinant(MirroredBasis().GetGLM()), -1.0f, 1.0e-5f)
        << "positive control: the determinant of the mirrored basis is -1";
}

Transform TransformAt(const WorldPosition& position, const Matrix3x3& basis)
{
    Transform transform;
    transform.Position = position;
    transform.Basis = basis;
    return transform;
}

const Transform& Stored(World& world, EntityHandle entity)
{
    return *world.GetComponent<Transform>(entity);
}

// Applies the queued commands and runs the hierarchy pass, as an editor frame does. The tool places the gizmo pivot
// from the target's WorldTransform.
void RefreshWorldPoses(World& world)
{
    world.ProcessCommands();
    TransformHierarchySystem hierarchySystem;
    hierarchySystem.Update(world, 0.0f);
}

void ExpectBasisEq(const Matrix3x3& actual, const Matrix3x3& expected)
{
    for (int element = 0; element < kBasisElementCount; ++element)
        EXPECT_EQ(actual.Data()[element], expected.Data()[element]) << "basis element " << element;
}

void ExpectBasisNear(const Matrix3x3& actual, const Matrix3x3& expected, float tolerance)
{
    for (int element = 0; element < kBasisElementCount; ++element)
        EXPECT_NEAR(actual.Data()[element], expected.Data()[element], tolerance) << "basis element " << element;
}

// Undo of a drag gives back the position and the nine basis numbers of the start.
void ExpectStartTransform(const Transform& actual, const Transform& start)
{
    EXPECT_EQ(actual.Position, start.Position);
    ExpectBasisEq(actual.Basis, start.Basis);
}

Matrix3x3 ColumnScaled(Matrix3x3 basis, int column, float factor)
{
    basis[column] *= factor;
    return basis;
}

Matrix3x3 Scaled(Matrix3x3 basis, float factor)
{
    for (int column = 0; column < kAxisCount; ++column)
        basis[column] *= factor;
    return basis;
}

// The transform tool on one target with an undo service and its pivot on the target, as the Scene View sets it up.
struct ToolOnTarget
{
    ToolOnTarget(World& world, EntityHandle target, TransformMode mode, TransformAxisSpace space) : Tool(world)
    {
        Tool.SetUndoRedoService(&Undo);
        Tool.SetChangeNotifications(&Changes);
        Tool.SetTargetEntity(target);
        Tool.SetMode(mode);
        Tool.SetAxisSpace(space);
        Tool.SetPivot(ComputeWorldPose(world, target).GetPosition());
    }

    // The gizmo of the tool's mode.
    template <typename TGizmo>
    TGizmo* Gizmo()
    {
        GizmoCollector collector;
        Tool.GatherGizmos(collector);
        return collector.GetGizmos().size() == 1u ? dynamic_cast<TGizmo*>(collector.GetGizmos()[0]) : nullptr;
    }

    UndoRedoService Undo;
    EditorChangeNotifications Changes;
    TransformTool Tool;
};

// The axes that the tool draws (TransformTool::GetAxisDirections): the world axes, or in Local space the target's
// chain rotation of them.
std::array<Vector3, kAxisCount> DrawnAxes(World& world, EntityHandle target, TransformAxisSpace space)
{
    std::array<Vector3, kAxisCount> axes = {Vector3(1.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f),
                                            Vector3(0.0f, 0.0f, 1.0f)};
    if (space == TransformAxisSpace::Local)
    {
        const Quaternion chain = ComputeChainRotation(world, target);
        for (Vector3& axis : axes)
            axis = chain.Rotate(axis).Normalize();
    }
    return axes;
}

GizmoHit AxisHandle(std::uint32_t handle)
{
    GizmoHit hit{};
    hit.kind = GizmoHitKind::Axis;
    hit.handleId = handle;
    return hit;
}

// A left-button pointer event whose ray looks along `view` through `point`.
ScenePointerEvent PointerThrough(PointerPhase phase, const Vector3& point, const Vector3& view, bool rotateSnap45)
{
    ScenePointerEvent event{};
    event.button = PointerButton::Left;
    event.phase = phase;
    event.rotateSnap45 = rotateSnap45;
    GameEngine::Editor::TestStubs::SetTestPointerRay(event, point - view * kPointerDistance, view);
    return event;
}

// One drag of `hit`: the press with the pointer on the first point, a move to each later point, and the release.
void DragThrough(IGizmo& gizmo, const GizmoHit& hit, const std::vector<Vector3>& points, const Vector3& view,
                 bool rotateSnap45)
{
    for (std::size_t step = 0; step < points.size(); ++step)
    {
        const PointerPhase phase = step == 0 ? PointerPhase::Down : PointerPhase::Move;
        ASSERT_TRUE(gizmo.HandlePointerEvent(PointerThrough(phase, points[step], view, rotateSnap45), hit))
            << "step " << step;
    }
    ASSERT_TRUE(gizmo.HandlePointerEvent(PointerThrough(PointerPhase::Up, points.back(), view, rotateSnap45), hit));
}

std::vector<Vector3> AxisPoints(const Vector3& pivot, const Vector3& axis, const std::vector<float>& distances)
{
    std::vector<Vector3> points;
    for (const float distance : distances)
        points.push_back(pivot + axis * distance);
    return points;
}

// The points of a ring about `pivot` at each angle in radians from `tangent` toward `bitangent`.
std::vector<Vector3> RingPoints(const Vector3& pivot, const Vector3& tangent, const Vector3& bitangent,
                                const std::vector<float>& angles)
{
    std::vector<Vector3> points;
    for (const float angle : angles)
        points.push_back(pivot + tangent * std::cos(angle) + bitangent * std::sin(angle));
    return points;
}

// A drag of the uniform scale handle: the press, a move to each horizontal offset in pixels, and the release.
void DragUniformScale(IGizmo& gizmo, const std::vector<float>& offsets)
{
    GizmoHit center{};
    center.kind = GizmoHitKind::Volume;
    center.handleId = 3u;
    ScenePointerEvent event{};
    event.button = PointerButton::Left;
    event.phase = PointerPhase::Down;
    event.viewX = kUniformScalePressX;
    ASSERT_TRUE(gizmo.HandlePointerEvent(event, center));
    event.phase = PointerPhase::Move;
    for (const float offset : offsets)
    {
        event.viewX = kUniformScalePressX + offset;
        ASSERT_TRUE(gizmo.HandlePointerEvent(event, center));
    }
    event.phase = PointerPhase::Up;
    ASSERT_TRUE(gizmo.HandlePointerEvent(event, center));
}

// The 1,000 values of a long drag from `start` in steps of `step`, the press value excluded.
std::vector<float> LongDragValues(float start, float step)
{
    std::vector<float> values;
    int position = 0;
    for (int up = 0; up < kLongDragUpSteps; ++up)
        values.push_back(start + step * static_cast<float>(++position));
    for (int down = 0; down < kLongDragDownSteps; ++down)
        values.push_back(start + step * static_cast<float>(--position));
    for (int up = 0; up < kLongDragUpSteps; ++up)
        values.push_back(start + step * static_cast<float>(++position));
    return values;
}

// A drag of ring `ring` about the pivot through `angles`, from angle 0. A positive angle turns the target about the
// ring's axis the way that carries the tangent toward the bitangent.
void DragRing(IGizmo& gizmo, std::uint32_t ring, const Vector3& pivot, const std::array<Vector3, kAxisCount>& axes,
              const std::vector<float>& angles, bool rotateSnap45)
{
    std::vector<float> path = {0.0f};
    path.insert(path.end(), angles.begin(), angles.end());
    const Vector3& normal = axes[ring];
    DragThrough(gizmo, AxisHandle(ring),
                RingPoints(pivot, axes[(ring + 1u) % kAxisCount], axes[(ring + 2u) % kAxisCount], path),
                normal * -1.0f, rotateSnap45);
}

// A drag of scale handle `handle` from one meter on its axis through `distances` in meters.
void DragScaleHandle(IGizmo& gizmo, std::uint32_t handle, const Vector3& pivot,
                     const std::array<Vector3, kAxisCount>& axes, const std::vector<float>& distances)
{
    std::vector<float> path = {kScalePressDistance};
    path.insert(path.end(), distances.begin(), distances.end());
    DragThrough(gizmo, AxisHandle(handle), AxisPoints(pivot, axes[handle], path),
                axes[(handle + 1u) % kAxisCount] * -1.0f, false);
}

// A drag of one handle of a mode: the press on the first point, then a move to each later one.
struct HeldDrag
{
    const char* Name;
    TransformMode Mode;
    std::uint32_t Handle;
    Vector3 View;
    std::array<Vector3, 3> Points;
};

std::array<HeldDrag, 3> HeldDrags()
{
    const float eighthTurn = std::sqrt(0.5f);
    return {{{"move", TransformMode::Translate, 0u, {0.0f, 0.0f, -1.0f},
              {Vector3{}, {1.0f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.0f}}},
             {"rotate", TransformMode::Rotate, 2u, {0.0f, 0.0f, -1.0f},
              {Vector3(1.0f, 0.0f, 0.0f), {eighthTurn, eighthTurn, 0.0f}, {0.0f, 1.0f, 0.0f}}},
             {"scale", TransformMode::Scale, 0u, {0.0f, -1.0f, 0.0f},
              {Vector3(1.0f, 0.0f, 0.0f), {1.5f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.0f}}}}};
}
} // namespace

// A move changes only the position: the nine numbers of a sheared or a mirrored basis stay as they are, and undo
// gives back the start transform.
TEST_F(SceneViewTransformToolTests, MoveDragKeepsAShearedOrMirroredBasis)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    World* world = GetWorld();
    for (const BasisCase& shape : ShearedAndMirroredBases())
    {
        SCOPED_TRACE(shape.Name);
        world->Clear();
        const Transform start = TransformAt(kShapeStartPosition, shape.Basis);
        const EntityHandle entity = world->Create(start).GetHandle();
        RefreshWorldPoses(*world);

        ToolOnTarget tool(*world, entity, TransformMode::Translate, TransformAxisSpace::World);
        auto* gizmo = tool.Gizmo<TransformTranslateGizmo>();
        ASSERT_NE(gizmo, nullptr);
        const Vector3 pivot = start.Position - WorldPosition{};
        ASSERT_NO_FATAL_FAILURE(DragThrough(*gizmo, AxisHandle(0u),
                                            AxisPoints(pivot, Vector3(1.0f, 0.0f, 0.0f), {0.0f, 0.5f, 1.25f, 2.0f}),
                                            Vector3(0.0f, 0.0f, -1.0f), false));

        ASSERT_EQ(tool.Undo.GetUndoCount(), 1u);
        EXPECT_NEAR(Stored(*world, entity).Position.X, 3.0, kPosEpsilon);
        ExpectBasisEq(Stored(*world, entity).Basis, start.Basis);
        tool.Undo.Undo();
        ExpectStartTransform(Stored(*world, entity), start);
    }
}

// A move of a sheared and a mirrored entity, selected together with grid snap on, changes only their positions.
TEST_F(SceneViewTransformToolTests, MoveDragOfASnappedSelectionKeepsEachBasis)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    World* world = GetWorld();
    const Transform shearedStart = TransformAt(WorldPosition{1.2, 2.0, 3.0}, ShearedBasis());
    const Transform mirroredStart = TransformAt(WorldPosition{-4.0, 0.5, 2.0}, MirroredBasis());
    const EntityHandle sheared = world->Create(shearedStart).GetHandle();
    const EntityHandle mirrored = world->Create(mirroredStart).GetHandle();
    RefreshWorldPoses(*world);

    ToolOnTarget tool(*world, sheared, TransformMode::Translate, TransformAxisSpace::World);
    tool.Tool.SetSelectedEntities({sheared, mirrored});
    tool.Tool.SetGridSnap(true, 0.5f);
    auto* gizmo = tool.Gizmo<TransformTranslateGizmo>();
    ASSERT_NE(gizmo, nullptr);
    const Vector3 pivot = shearedStart.Position - WorldPosition{};
    ASSERT_NO_FATAL_FAILURE(DragThrough(*gizmo, AxisHandle(0u),
                                        AxisPoints(pivot, Vector3(1.0f, 0.0f, 0.0f), {0.0f, 0.7f, 1.6f}),
                                        Vector3(0.0f, 0.0f, -1.0f), false));

    // The target snaps from X 2.8 to 3; the other entity moves by the same 1.8 m.
    EXPECT_NEAR(Stored(*world, sheared).Position.X, 3.0, kPosEpsilon);
    EXPECT_NEAR(Stored(*world, mirrored).Position.X, -2.2, kPosEpsilon);
    ExpectBasisEq(Stored(*world, sheared).Basis, shearedStart.Basis);
    ExpectBasisEq(Stored(*world, mirrored).Basis, mirroredStart.Basis);
}

// A rotate drag turns the whole basis: the new basis is the drag's turn times the start basis, so a shear or a mirror
// turns with the entity. A Local ring comes from the chain rotation, so each Local case uses a ring whose axis stays
// put (Z for the sheared basis in the XY plane; Y for the mirrored basis, whose Local axes are the world axes).
TEST_F(SceneViewTransformToolTests, RotateRingDragTurnsAShearedOrMirroredBasisByTheDragTurn)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    struct RingCase
    {
        const char* Name;
        Matrix3x3 Basis;
        TransformAxisSpace Space;
        std::uint32_t Ring;
    };
    const RingCase cases[] = {{"sheared, World, Y ring", ShearedBasis(), TransformAxisSpace::World, 1u},
                              {"mirrored, World, Y ring", MirroredBasis(), TransformAxisSpace::World, 1u},
                              {"sheared, Local, Z ring", ShearedBasis(), TransformAxisSpace::Local, 2u},
                              {"mirrored, Local, Y ring", MirroredBasis(), TransformAxisSpace::Local, 1u}};
    const float quarterTurn = ToRadians(90.0f);
    World* world = GetWorld();
    for (const bool rotateSnap45 : {false, true})
    {
        for (const RingCase& ringCase : cases)
        {
            SCOPED_TRACE(ringCase.Name);
            SCOPED_TRACE(rotateSnap45 ? "snapped" : "free");
            world->Clear();
            const Transform start = TransformAt(kShapeStartPosition, ringCase.Basis);
            const EntityHandle entity = world->Create(start).GetHandle();
            RefreshWorldPoses(*world);

            ToolOnTarget tool(*world, entity, TransformMode::Rotate, ringCase.Space);
            auto* gizmo = tool.Gizmo<TransformRotateGizmo>();
            ASSERT_NE(gizmo, nullptr);
            const std::array<Vector3, kAxisCount> axes = DrawnAxes(*world, entity, ringCase.Space);
            ASSERT_NO_FATAL_FAILURE(DragRing(*gizmo, ringCase.Ring, start.Position - WorldPosition{}, axes,
                                             {0.5f * quarterTurn, quarterTurn}, rotateSnap45));

            const Quaternion turn = Quaternion::FromAxisAngle(axes[ringCase.Ring], quarterTurn);
            ASSERT_EQ(tool.Undo.GetUndoCount(), 1u);
            ExpectBasisNear(Stored(*world, entity).Basis, RotationBasis(turn) * start.Basis, kRotEpsilon);
            EXPECT_EQ(Stored(*world, entity).Position, start.Position);
            tool.Undo.Undo();
            ExpectStartTransform(Stored(*world, entity), start);
        }
    }
}

// A rotate drag of two selected entities turns each one about its own origin by the turn of the drag.
TEST_F(SceneViewTransformToolTests, RotateRingDragTurnsEachSelectedBasisAboutItsOwnOrigin)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    World* world = GetWorld();
    const Transform shearedStart = TransformAt(kShapeStartPosition, ShearedBasis());
    const Transform mirroredStart = TransformAt(WorldPosition{-4.0, 0.5, 2.0}, MirroredBasis());
    const EntityHandle sheared = world->Create(shearedStart).GetHandle();
    const EntityHandle mirrored = world->Create(mirroredStart).GetHandle();
    RefreshWorldPoses(*world);

    ToolOnTarget tool(*world, sheared, TransformMode::Rotate, TransformAxisSpace::World);
    tool.Tool.SetSelectedEntities({sheared, mirrored});
    auto* gizmo = tool.Gizmo<TransformRotateGizmo>();
    ASSERT_NE(gizmo, nullptr);
    const float quarterTurn = ToRadians(90.0f);
    const std::array<Vector3, kAxisCount> axes = DrawnAxes(*world, sheared, TransformAxisSpace::World);
    ASSERT_NO_FATAL_FAILURE(DragRing(*gizmo, 1u, shearedStart.Position - WorldPosition{}, axes,
                                     {0.5f * quarterTurn, quarterTurn}, false));

    const Matrix3x3 turn = RotationBasis(Quaternion::FromAxisAngle(axes[1], quarterTurn));
    ExpectBasisNear(Stored(*world, sheared).Basis, turn * shearedStart.Basis, kRotEpsilon);
    ExpectBasisNear(Stored(*world, mirrored).Basis, turn * mirroredStart.Basis, kRotEpsilon);
    EXPECT_EQ(Stored(*world, sheared).Position, shearedStart.Position);
    EXPECT_EQ(Stored(*world, mirrored).Position, mirroredStart.Position);
}

// A child of a sheared parent keeps its own sheared or mirrored basis when it moves. A rotate drag turns its local
// basis by the turn of the drag in the frame of the parent's chain rotation, as for an ordinary child.
TEST_F(SceneViewTransformToolTests, AShearedOrMirroredChildOfAShearedParentKeepsItsShape)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    World* world = GetWorld();
    for (const BasisCase& shape : ShearedAndMirroredBases())
    {
        SCOPED_TRACE(shape.Name);
        world->Clear();
        const EntityHandle parent =
            world->Create(TransformAt(WorldPosition{5.0, 0.0, 0.0}, ShearedBasis())).GetHandle();
        const Transform start = TransformAt(WorldPosition{1.0, 0.5, 0.0}, shape.Basis);
        const EntityHandle child = world->Create(start, Parent{parent}).GetHandle();
        RefreshWorldPoses(*world);
        const Vector3 pivot = ComputeWorldPose(*world, child).GetPosition() - WorldPosition{};

        {
            ToolOnTarget tool(*world, child, TransformMode::Translate, TransformAxisSpace::World);
            auto* gizmo = tool.Gizmo<TransformTranslateGizmo>();
            ASSERT_NE(gizmo, nullptr);
            ASSERT_NO_FATAL_FAILURE(DragThrough(*gizmo, AxisHandle(0u),
                                                AxisPoints(pivot, Vector3(1.0f, 0.0f, 0.0f), {0.0f, 1.0f, 2.0f}),
                                                Vector3(0.0f, 0.0f, -1.0f), false));
            EXPECT_NEAR(ComputeWorldPose(*world, child).GetPosition().X, pivot.x + 2.0, kPosEpsilon);
            ExpectBasisEq(Stored(*world, child).Basis, start.Basis);
            tool.Undo.Undo();
            RefreshWorldPoses(*world);
        }

        ToolOnTarget tool(*world, child, TransformMode::Rotate, TransformAxisSpace::World);
        auto* gizmo = tool.Gizmo<TransformRotateGizmo>();
        ASSERT_NE(gizmo, nullptr);
        const float quarterTurn = ToRadians(90.0f);
        const std::array<Vector3, kAxisCount> axes = DrawnAxes(*world, child, TransformAxisSpace::World);
        ASSERT_NO_FATAL_FAILURE(DragRing(*gizmo, 1u, pivot, axes, {0.5f * quarterTurn, quarterTurn}, false));

        const Quaternion parentRotation = ComputeChainRotation(*world, parent);
        const Quaternion worldTurn = Quaternion::FromAxisAngle(axes[1], quarterTurn);
        const Quaternion localTurn = (parentRotation.Conjugated() * worldTurn * parentRotation).Normalized();
        ExpectBasisNear(Stored(*world, child).Basis, RotationBasis(localTurn) * start.Basis, kRotEpsilon);
    }
}

// A scale handle drag multiplies the basis column of the handle's axis by the drag's factor, in both axis spaces, so
// a shear or a mirror stays. Undo gives back the start transform.
TEST_F(SceneViewTransformToolTests, ScaleHandleDragScalesOneColumnOfAShearedOrMirroredBasis)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    World* world = GetWorld();
    for (const TransformAxisSpace space : {TransformAxisSpace::World, TransformAxisSpace::Local})
    {
        for (const BasisCase& shape : ShearedAndMirroredBases())
        {
            SCOPED_TRACE(shape.Name);
            SCOPED_TRACE(space == TransformAxisSpace::World ? "World" : "Local");
            world->Clear();
            const Transform start = TransformAt(kShapeStartPosition, shape.Basis);
            const EntityHandle entity = world->Create(start).GetHandle();
            RefreshWorldPoses(*world);

            ToolOnTarget tool(*world, entity, TransformMode::Scale, space);
            auto* gizmo = tool.Gizmo<TransformScaleGizmo>();
            ASSERT_NE(gizmo, nullptr);
            ASSERT_NO_FATAL_FAILURE(DragScaleHandle(*gizmo, 0u, start.Position - WorldPosition{},
                                                    DrawnAxes(*world, entity, space), {1.1f, 1.25f, 1.5f}));

            ASSERT_EQ(tool.Undo.GetUndoCount(), 1u);
            ExpectBasisNear(Stored(*world, entity).Basis, ColumnScaled(start.Basis, 0, 1.5f), kRotEpsilon);
            EXPECT_EQ(Stored(*world, entity).Position, start.Position);
            tool.Undo.Undo();
            ExpectStartTransform(Stored(*world, entity), start);
        }
    }
}

// A drag of the uniform scale handle multiplies the whole basis by one factor, so a shear or a mirror stays.
TEST_F(SceneViewTransformToolTests, UniformScaleDragScalesAShearedOrMirroredBasis)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    World* world = GetWorld();
    for (const BasisCase& shape : ShearedAndMirroredBases())
    {
        SCOPED_TRACE(shape.Name);
        world->Clear();
        const Transform start = TransformAt(kShapeStartPosition, shape.Basis);
        const EntityHandle entity = world->Create(start).GetHandle();
        RefreshWorldPoses(*world);

        ToolOnTarget tool(*world, entity, TransformMode::Scale, TransformAxisSpace::World);
        auto* gizmo = tool.Gizmo<TransformScaleGizmo>();
        ASSERT_NE(gizmo, nullptr);
        ASSERT_NO_FATAL_FAILURE(DragUniformScale(*gizmo, {10.0f, 30.0f, 60.0f}));

        // The factor is read from the Z column, which the shape leaves unsheared; all nine numbers must follow it.
        const float factor = Vector3(Stored(*world, entity).Basis[2]).Length() / Vector3(start.Basis[2]).Length();
        EXPECT_GT(factor, 1.2f) << "positive control: the drag scaled the entity";
        ExpectBasisNear(Stored(*world, entity).Basis, Scaled(start.Basis, factor), kRotEpsilon);
        tool.Undo.Undo();
        ExpectStartTransform(Stored(*world, entity), start);
    }
}

// For a basis that is a rotation times a positive scale, each drag gives the basis that FromTRS composes from the
// dragged rotation and scale: a move keeps both, a turn multiplies the rotation, a scale drag multiplies the scale.
TEST_F(SceneViewTransformToolTests, ToolDragsOfAnOrdinaryEntityMatchTheComposedRotationAndScale)
{
    const Quaternion rotations[] = {
        Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), ToRadians(30.0f)),
        Quaternion::FromAxisAngle(Vector3(1.0f, 0.0f, 0.0f), ToRadians(45.0f)) *
            Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), ToRadians(20.0f)),
        Quaternion::FromAxisAngle(Vector3(1.0f, 1.0f, 1.0f).Normalize(), ToRadians(120.0f))};
    const Vector3 scales[] = {Vector3(2.0f, 0.5f, 1.5f), Vector3(0.3f, 1.0f, 4.0f)};
    const float quarterTurn = ToRadians(90.0f);
    const Quaternion turn = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), quarterTurn);
    World* world = GetWorld();
    for (const Quaternion& rotation : rotations)
    {
        for (const Vector3& scale : scales)
        {
            world->Clear();
            const EntityHandle entity =
                world->Create(Transform::FromTRS(kShapeStartPosition, rotation, scale)).GetHandle();
            RefreshWorldPoses(*world);
            const std::array<Vector3, kAxisCount> worldAxes = DrawnAxes(*world, entity, TransformAxisSpace::World);
            const Vector3 start = kShapeStartPosition - WorldPosition{};
            const WorldPosition moved{3.0, 2.0, 3.0};
            const Vector3 pivot = moved - WorldPosition{};
            {
                ToolOnTarget tool(*world, entity, TransformMode::Translate, TransformAxisSpace::World);
                auto* gizmo = tool.Gizmo<TransformTranslateGizmo>();
                ASSERT_NE(gizmo, nullptr);
                ASSERT_NO_FATAL_FAILURE(DragThrough(*gizmo, AxisHandle(0u),
                                                    AxisPoints(start, worldAxes[0], {0.0f, 1.0f, 2.0f}),
                                                    Vector3(0.0f, 0.0f, -1.0f), false));
                EXPECT_NEAR(Stored(*world, entity).Position.X, moved.X, kPosEpsilon);
                ExpectBasisNear(Stored(*world, entity).Basis, Transform::FromTRS(moved, rotation, scale).Basis,
                                kRotEpsilon);
            }
            RefreshWorldPoses(*world);
            {
                ToolOnTarget tool(*world, entity, TransformMode::Rotate, TransformAxisSpace::World);
                auto* gizmo = tool.Gizmo<TransformRotateGizmo>();
                ASSERT_NE(gizmo, nullptr);
                ASSERT_NO_FATAL_FAILURE(
                    DragRing(*gizmo, 1u, pivot, worldAxes, {0.5f * quarterTurn, quarterTurn}, false));
                ExpectBasisNear(Stored(*world, entity).Basis, Transform::FromTRS(moved, turn * rotation, scale).Basis,
                                kRotEpsilon);
            }
            RefreshWorldPoses(*world);
            {
                ToolOnTarget tool(*world, entity, TransformMode::Scale, TransformAxisSpace::World);
                auto* gizmo = tool.Gizmo<TransformScaleGizmo>();
                ASSERT_NE(gizmo, nullptr);
                ASSERT_NO_FATAL_FAILURE(DragScaleHandle(*gizmo, 0u, pivot, worldAxes, {1.1f, 1.25f, 1.5f}));
                const Vector3 scaled(scale.x * 1.5f, scale.y, scale.z);
                ExpectBasisNear(Stored(*world, entity).Basis, Transform::FromTRS(moved, turn * rotation, scaled).Basis,
                                kRotEpsilon);
            }
        }
    }
}

// A rotate drag and a scale drag of 1,000 small steps, back and forth, end at the basis that the end of the drag
// gives from the start basis: the steps do not add up an error.
TEST_F(SceneViewTransformToolTests, ThousandStepRotateAndScaleDragsDoNotDrift)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    const Quaternion ordinaryRotation = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), ToRadians(30.0f));
    const BasisCase cases[] = {
        {"sheared", ShearedBasis()},
        {"ordinary", Transform::FromTRS(WorldPosition{}, ordinaryRotation, Vector3(2.0f, 0.5f, 1.5f)).Basis}};
    const std::vector<float> angles = LongDragValues(0.0f, kLongRingStepRadians);
    const std::vector<float> distances = LongDragValues(kScalePressDistance, kLongScaleStepMeters);
    World* world = GetWorld();
    for (const BasisCase& shape : cases)
    {
        SCOPED_TRACE(shape.Name);
        world->Clear();
        const Transform start = TransformAt(kShapeStartPosition, shape.Basis);
        const EntityHandle turned = world->Create(start).GetHandle();
        const EntityHandle scaled = world->Create(start).GetHandle();
        RefreshWorldPoses(*world);
        const Vector3 pivot = start.Position - WorldPosition{};
        const std::array<Vector3, kAxisCount> axes = DrawnAxes(*world, turned, TransformAxisSpace::World);

        ToolOnTarget rotateTool(*world, turned, TransformMode::Rotate, TransformAxisSpace::World);
        auto* rotateGizmo = rotateTool.Gizmo<TransformRotateGizmo>();
        ASSERT_NE(rotateGizmo, nullptr);
        ASSERT_NO_FATAL_FAILURE(DragRing(*rotateGizmo, 1u, pivot, axes, angles, false));
        const Quaternion turn = Quaternion::FromAxisAngle(axes[1], angles.back());
        ExpectBasisNear(Stored(*world, turned).Basis, RotationBasis(turn) * start.Basis, kRotEpsilon);

        ToolOnTarget scaleTool(*world, scaled, TransformMode::Scale, TransformAxisSpace::World);
        auto* scaleGizmo = scaleTool.Gizmo<TransformScaleGizmo>();
        ASSERT_NE(scaleGizmo, nullptr);
        ASSERT_NO_FATAL_FAILURE(DragScaleHandle(*scaleGizmo, 0u, pivot, axes, distances));
        const float factor = distances.back() / kScalePressDistance;
        ExpectBasisNear(Stored(*world, scaled).Basis, ColumnScaled(start.Basis, 0, factor), kRotEpsilon);
    }
}

// A turn of a measure root moves the root so that the center of the measure's two ends stays where it was. That move
// writes only the position, so the root's sheared basis turns as a whole.
TEST_F(SceneViewTransformToolTests, ATurnOfAShearedMeasureKeepsItsShapeAndItsCenter)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    World* world = GetWorld();
    const Transform start = TransformAt(kShapeStartPosition, ShearedBasis());
    const EntityHandle root = world->Create(start).GetHandle();
    const EntityHandle firstEnd = world->Create(TransformAt(WorldPosition{0.5, 0.0, 0.0}, Matrix3x3::Identity()),
                                                Parent{root})
                                      .GetHandle();
    const EntityHandle secondEnd = world->Create(TransformAt(WorldPosition{2.5, 0.0, 0.5}, Matrix3x3::Identity()),
                                                 Parent{root})
                                       .GetHandle();
    RefreshWorldPoses(*world);
    GameEngine::Components::MeasureComponent measure{};
    measure.StartEntity = firstEnd;
    measure.EndEntity = secondEnd;
    measure.Start = ComputeWorldPose(*world, firstEnd).GetPosition();
    measure.End = ComputeWorldPose(*world, secondEnd).GetPosition();
    world->AddComponentImmediate(root, measure);
    RefreshWorldPoses(*world);
    const Vector3 centerBefore = (measure.Start - WorldPosition{} + (measure.End - WorldPosition{})) * 0.5f;

    TransformTool tool(*world);
    tool.SetTargetEntity(root);
    tool.SetMode(TransformMode::Rotate);
    tool.ApplyRotationDeltaWorldAxis(Vector3(0.0f, 1.0f, 0.0f), 0.3f);
    tool.ApplyRotationDeltaWorldAxis(Vector3(0.0f, 1.0f, 0.0f), 0.3f);
    RefreshWorldPoses(*world);

    const Quaternion turn = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.6f);
    ExpectBasisNear(Stored(*world, root).Basis, RotationBasis(turn) * start.Basis, kRotEpsilon);
    const Vector3 centerAfter = (ComputeWorldPose(*world, firstEnd).GetPosition() - WorldPosition{} +
                                 (ComputeWorldPose(*world, secondEnd).GetPosition() - WorldPosition{})) *
                                0.5f;
    EXPECT_NEAR(centerAfter.x, centerBefore.x, kPosEpsilon);
    EXPECT_NEAR(centerAfter.y, centerBefore.y, kPosEpsilon);
    EXPECT_NEAR(centerAfter.z, centerBefore.z, kPosEpsilon);
}

// A delete during a drag takes the target away, and a change of the active tool takes the release away.
TEST_F(SceneViewTransformToolTests, TheDragAfterACutOffDragIsAnUndoStepOfItsOwn)
{
    World* world = GetWorld();
    const Transform start = TransformAt(WorldPosition{}, Matrix3x3::Identity());
    for (const HeldDrag& drag : HeldDrags())
    {
        for (const bool isReleased : {true, false})
        {
            SCOPED_TRACE(std::string(drag.Name) + (isReleased ? " with the release" : " without the release"));
            const EntityHandle first = world->Create(start).GetHandle();
            const EntityHandle next = world->Create(start).GetHandle();
            RefreshWorldPoses(*world);
            ToolOnTarget held(*world, first, drag.Mode, TransformAxisSpace::World);
            auto* gizmo = held.Gizmo<IGizmo>();
            ASSERT_NE(gizmo, nullptr);
            const auto send = [&](PointerPhase phase, std::size_t point)
            {
                gizmo->HandlePointerEvent(PointerThrough(phase, drag.Points[point], drag.View, false),
                                          AxisHandle(drag.Handle));
            };

            send(PointerPhase::Down, 0);
            send(PointerPhase::Move, 1);
            held.Undo.CommitPendingEdit();
            const Transform recorded = Stored(*world, first);
            held.Tool.SetTargetEntity({});
            send(PointerPhase::Move, 2);
            if (isReleased)
            {
                send(PointerPhase::Up, 2);
                EXPECT_FALSE(held.Tool.IsInteractiveEditActive()) << "the terrain waits for the end of the drag";
            }

            held.Tool.SetTargetEntity(next);
            send(PointerPhase::Down, 0);
            send(PointerPhase::Move, 1);
            send(PointerPhase::Up, 1);
            EXPECT_EQ(held.Undo.GetUndoCount(), 2u);
            held.Undo.Undo();
            ExpectStartTransform(Stored(*world, next), start);
            ExpectStartTransform(Stored(*world, first), recorded);
        }
    }
}

// Stop, a save and an undo end the undo step of a drag while the mouse button is down. What the drag wrote after that
// would be in no step.
TEST_F(SceneViewTransformToolTests, AHeldDragEndsWithItsUndoStep)
{
    World* world = GetWorld();
    const Transform start = TransformAt(WorldPosition{}, Matrix3x3::Identity());
    for (const HeldDrag& drag : HeldDrags())
    {
        SCOPED_TRACE(drag.Name);
        const EntityHandle target = world->Create(start).GetHandle();
        RefreshWorldPoses(*world);
        ToolOnTarget held(*world, target, drag.Mode, TransformAxisSpace::World);
        auto* gizmo = held.Gizmo<IGizmo>();
        ASSERT_NE(gizmo, nullptr);
        const auto send = [&](PointerPhase phase, std::size_t point)
        {
            gizmo->HandlePointerEvent(PointerThrough(phase, drag.Points[point], drag.View, false),
                                      AxisHandle(drag.Handle));
        };

        send(PointerPhase::Down, 0);
        send(PointerPhase::Move, 1);
        held.Undo.CommitPendingEdit();
        ASSERT_EQ(held.Undo.GetUndoCount(), 1u);
        const Transform recorded = Stored(*world, target);
        send(PointerPhase::Move, 2);
        ExpectStartTransform(Stored(*world, target), recorded);
        send(PointerPhase::Up, 2);
        EXPECT_EQ(held.Undo.GetUndoCount(), 1u);
        held.Undo.Undo();
        ExpectStartTransform(Stored(*world, target), start);

        send(PointerPhase::Down, 0);
        send(PointerPhase::Move, 1);
        send(PointerPhase::Up, 1);
        EXPECT_EQ(held.Undo.GetUndoCount(), 1u) << "the next drag";
    }
}

// A second drag of the same tool starts where the first drag ended: the turn and the scale factors of the first drag
// do not apply again.
TEST_F(SceneViewTransformToolTests, ASecondDragOfTheToolStartsWhereTheFirstEnded)
{
    ASSERT_NO_FATAL_FAILURE(AssertTheBasesHoldAShearAndAMirror());
    World* world = GetWorld();
    const Transform start = TransformAt(kShapeStartPosition, ShearedBasis());
    const EntityHandle turned = world->Create(start).GetHandle();
    const EntityHandle scaled = world->Create(start).GetHandle();
    RefreshWorldPoses(*world);
    const Vector3 pivot = start.Position - WorldPosition{};
    const std::array<Vector3, kAxisCount> axes = DrawnAxes(*world, turned, TransformAxisSpace::World);
    const float quarterTurn = ToRadians(90.0f);

    ToolOnTarget rotateTool(*world, turned, TransformMode::Rotate, TransformAxisSpace::World);
    auto* rotateGizmo = rotateTool.Gizmo<TransformRotateGizmo>();
    ASSERT_NE(rotateGizmo, nullptr);
    ToolOnTarget scaleTool(*world, scaled, TransformMode::Scale, TransformAxisSpace::World);
    auto* scaleGizmo = scaleTool.Gizmo<TransformScaleGizmo>();
    ASSERT_NE(scaleGizmo, nullptr);
    ASSERT_NO_FATAL_FAILURE(DragRing(*rotateGizmo, 1u, pivot, axes, {0.5f * quarterTurn, quarterTurn}, false));
    ASSERT_NO_FATAL_FAILURE(DragScaleHandle(*scaleGizmo, 0u, pivot, axes, {1.1f, 1.25f, 1.5f}));
    RefreshWorldPoses(*world);
    ASSERT_NO_FATAL_FAILURE(DragRing(*rotateGizmo, 1u, pivot, axes, {0.5f * quarterTurn, quarterTurn}, false));
    ASSERT_NO_FATAL_FAILURE(DragScaleHandle(*scaleGizmo, 0u, pivot, axes, {1.1f, 1.25f, 1.5f}));

    EXPECT_EQ(rotateTool.Undo.GetUndoCount(), 2u);
    EXPECT_EQ(scaleTool.Undo.GetUndoCount(), 2u);
    const Quaternion halfTurn = Quaternion::FromAxisAngle(axes[1], 2.0f * quarterTurn);
    ExpectBasisNear(Stored(*world, turned).Basis, RotationBasis(halfTurn) * start.Basis, kRotEpsilon);
    ExpectBasisNear(Stored(*world, scaled).Basis, ColumnScaled(start.Basis, 0, 1.5f * 1.5f), kRotEpsilon);
}
