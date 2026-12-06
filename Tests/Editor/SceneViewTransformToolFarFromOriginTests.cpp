#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstring>

#include "Core/Application.h"
#include "Core/Engine.h"

#include "ScenePointerTestRay.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "SceneView/MeasureSceneGizmo.h"
#include "SceneView/SceneViewProjection.h"
#include "SceneView/SceneViewport/SceneViewportEdits.h"
#include "SceneView/TransformTool.h"
#include "SplineECS/SplineService.h"

// The transform tool and the measure ends 300 km from the world origin, where a 32-bit world value has a 31.25 mm
// step: their drags and the pivot work in offsets from the eye's sector origin. Near the origin the drags keep the
// bits they had.

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;
using GameEngine::Components::ComputeWorldPose;
using GameEngine::Components::MeasureComponent;
using GameEngine::Components::Parent;
using GameEngine::Components::Transform;
using GameEngine::Components::WorldTransform;
using GameEngine::ECS::Entity;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Editor::SceneTools::GizmoCollector;
using GameEngine::Editor::SceneTools::GizmoHit;
using GameEngine::Editor::SceneTools::GizmoHitKind;
using GameEngine::Editor::SceneTools::PointerAnchorOf;
using GameEngine::Editor::SceneTools::PointerButton;
using GameEngine::Editor::SceneTools::PointerPhase;
using GameEngine::Editor::SceneTools::ScenePickOutcome;
using GameEngine::Editor::SceneTools::ScenePointerEvent;
using GameEngine::Editor::SceneTools::TransformMode;
using GameEngine::Editor::SceneTools::TransformRotateGizmo;
using GameEngine::Editor::SceneTools::TransformTool;
using GameEngine::Editor::SceneTools::TransformTranslateGizmo;

namespace
{

constexpr double kMillimeter = 1.0e-3;
constexpr float kDegreesPerRadian = 57.29577951308232f;

// No axis of these points is a 32-bit value.
const WorldPosition kFarEntity{300000.012, 2.0, 300000.012};
const WorldPosition kFarEye{300000.013, 2.007, 299995.011};
const WorldPosition kNearEntity{10.3, 2.0, 10.3};
const WorldPosition kNearEye{10.301, 2.007, 5.299};

class SceneViewTransformToolFarFromOriginTests : public ::testing::Test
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
        m_World = EngineCore::GetInstance().EnsurePrimaryWorld();
        ASSERT_NE(m_World, nullptr);
        m_World->Clear();
    }

    EntityHandle MakeEntity(const WorldPosition& position)
    {
        Entity entity = m_World->Create(Transform::FromTRS(position, Quaternion{}, Vector3(1.0f, 1.0f, 1.0f)));
        m_World->ProcessCommands();
        GameEngine::Engine::Renderer::TransformHierarchySystem hierarchy;
        hierarchy.Update(*m_World, 0.0f);
        return entity.GetHandle();
    }

    // A tool on `entity` whose frame outside a pointer event is the sector of `eye`, as the Scene View sets it.
    static void AimTool(TransformTool& tool, EntityHandle entity, const WorldPosition& eye)
    {
        const WorldPosition anchor = PointerAnchorOf(eye);
        tool.SetPointerAnchorSource([anchor]() { return anchor; });
        tool.SetTargetEntity(entity);
        tool.RefreshPivotFromTargetEntity();
    }

    // A left-button event whose ray starts at the exact `origin`, in the frame of the sector of `eye`.
    static ScenePointerEvent PointerAt(PointerPhase phase, const WorldPosition& eye, const WorldPosition& origin,
                                       const Vector3& direction)
    {
        ScenePointerEvent event{};
        event.button = PointerButton::Left;
        event.phase = phase;
        event.viewW = 800.0f;
        event.viewH = 600.0f;
        const WorldPosition anchor = PointerAnchorOf(eye);
        GameEngine::Editor::TestStubs::SetTestPointerRay(event, origin - anchor, direction, anchor);
        event.Ray.Origin = origin;
        event.CameraOffset = eye - anchor;
        event.CameraForward = Vector3(0.0f, 0.0f, 1.0f);
        event.TanHalfFovY = 0.5f;
        return event;
    }

    TransformTranslateGizmo* TranslateGizmoOf(TransformTool& tool)
    {
        GizmoCollector collector;
        tool.GatherGizmos(collector);
        return collector.GetGizmos().size() == 1u ? dynamic_cast<TransformTranslateGizmo*>(collector.GetGizmos()[0])
                                                  : nullptr;
    }

    // Drags the XY plane handle with rays along +Z whose origins step by `stepX` meters on x, `steps` times.
    WorldPosition PlaneDrag(const WorldPosition& entityPosition, const WorldPosition& eye, double stepX, int steps)
    {
        const EntityHandle entity = MakeEntity(entityPosition);
        TransformTool tool(*m_World);
        AimTool(tool, entity, eye);
        TransformTranslateGizmo* gizmo = TranslateGizmoOf(tool);
        EXPECT_NE(gizmo, nullptr);
        if (!gizmo)
            return {};
        GizmoHit xyPlane{};
        xyPlane.kind = GizmoHitKind::Plane;
        xyPlane.handleId = 0u;
        const Vector3 alongZ(0.0f, 0.0f, 1.0f);
        EXPECT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Down, eye, eye, alongZ), xyPlane));
        for (int step = 1; step <= steps; ++step)
        {
            const WorldPosition origin{eye.X + stepX * step, eye.Y, eye.Z};
            EXPECT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Move, eye, origin, alongZ), xyPlane));
        }
        EXPECT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Up, eye, eye, alongZ), xyPlane));
        m_World->ProcessCommands();
        return ComputeWorldPose(*m_World, entity).GetPosition();
    }

    // Drags the X axis handle by `meters` with rays from `eye` to the entity and then to the entity moved on x.
    WorldPosition AxisDrag(const WorldPosition& entityPosition, const WorldPosition& eye, double meters)
    {
        const EntityHandle entity = MakeEntity(entityPosition);
        TransformTool tool(*m_World);
        AimTool(tool, entity, eye);
        TransformTranslateGizmo* gizmo = TranslateGizmoOf(tool);
        EXPECT_NE(gizmo, nullptr);
        if (!gizmo)
            return {};
        GizmoHit xAxis{};
        xAxis.kind = GizmoHitKind::Axis;
        xAxis.handleId = 0u;
        const WorldPosition target{entityPosition.X + meters, entityPosition.Y, entityPosition.Z};
        const Vector3 toStart = Direction(eye, entityPosition);
        const Vector3 toEnd = Direction(eye, target);
        EXPECT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Down, eye, eye, toStart), xAxis));
        EXPECT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Move, eye, eye, toEnd), xAxis));
        EXPECT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Up, eye, eye, toEnd), xAxis));
        m_World->ProcessCommands();
        return ComputeWorldPose(*m_World, entity).GetPosition();
    }

    // Drags the Y ring from the ring's +Z point by `degrees` about the pivot, with rays straight down.
    Quaternion RingDrag(const WorldPosition& entityPosition, const WorldPosition& eye, float degrees)
    {
        const EntityHandle entity = MakeEntity(entityPosition);
        TransformTool tool(*m_World);
        tool.SetMode(TransformMode::Rotate);
        AimTool(tool, entity, eye);
        GizmoCollector collector;
        tool.GatherGizmos(collector);
        auto* gizmo = collector.GetGizmos().size() == 1u ? dynamic_cast<TransformRotateGizmo*>(collector.GetGizmos()[0])
                                                         : nullptr;
        EXPECT_NE(gizmo, nullptr);
        if (!gizmo)
            return {};
        GizmoHit yRing{};
        yRing.kind = GizmoHitKind::Axis;
        yRing.handleId = 1u;
        const Vector3 down(0.0f, -1.0f, 0.0f);
        const float radians = degrees / kDegreesPerRadian;
        const WorldPosition startPoint{entityPosition.X, entityPosition.Y + 10.0, entityPosition.Z + 1.0};
        const WorldPosition endPoint{entityPosition.X + std::sin(radians), entityPosition.Y + 10.0,
                                     entityPosition.Z + std::cos(radians)};
        EXPECT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Down, eye, startPoint, down), yRing));
        EXPECT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Move, eye, endPoint, down), yRing));
        EXPECT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Up, eye, endPoint, down), yRing));
        m_World->ProcessCommands();
        return m_World->GetComponent<Transform>(entity)->GetRotation();
    }

    // The unit direction from `from` to `to`, from their exact offset.
    static Vector3 Direction(const WorldPosition& from, const WorldPosition& to)
    {
        const auto offset = to.ExactOffsetFrom(from);
        return Vector3(static_cast<float>(offset.X), static_cast<float>(offset.Y), static_cast<float>(offset.Z))
            .NormalizeOrZero();
    }

    // The midpoint of the exact positions of two entities.
    WorldPosition MidpointOf(EntityHandle a, EntityHandle b) const
    {
        const WorldPosition first = ComputeWorldPose(*m_World, a).GetPosition();
        const WorldPosition second = ComputeWorldPose(*m_World, b).GetPosition();
        return WorldPosition{(first.X + second.X) * 0.5, (first.Y + second.Y) * 0.5, (first.Z + second.Z) * 0.5};
    }

    // A measure at kFarEntity whose root is off the midpoint of its ends, as after an endpoint drag.
    EntityHandle MakeMeasure()
    {
        const EntityHandle root = MakeEntity(kFarEntity);
        const Vector3 unitScale(1.0f, 1.0f, 1.0f);
        Entity start = m_World->Create(Transform::FromTRS(WorldPosition{0.5, 0.0, 0.0}, Quaternion{}, unitScale));
        Entity end = m_World->Create(Transform::FromTRS(WorldPosition{2.5, 0.0, 0.5}, Quaternion{}, unitScale));
        start.Set(Parent{root});
        end.Set(Parent{root});
        m_World->ProcessCommands();
        MeasureComponent measure{};
        measure.StartEntity = start.GetHandle();
        measure.EndEntity = end.GetHandle();
        measure.Start = ComputeWorldPose(*m_World, measure.StartEntity).GetPosition();
        measure.End = ComputeWorldPose(*m_World, measure.EndEntity).GetPosition();
        m_World->AddComponentImmediate(root, measure);
        GameEngine::Engine::Renderer::TransformHierarchySystem hierarchy;
        hierarchy.Update(*m_World, 0.0f);
        return root;
    }

    static std::uint64_t Bits(double value)
    {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }

    World* m_World = nullptr;
};

// Two 10 mm moves of the pointer over the XY handle move the entity 20 mm: no 31.25 mm step.
TEST_F(SceneViewTransformToolFarFromOriginTests, TwoTenMillimeterPlaneDragsMoveTheEntityTwentyMillimeters)
{
    const WorldPosition after = PlaneDrag(kFarEntity, kFarEye, 0.010, 2);
    EXPECT_NEAR(after.X - kFarEntity.X, 0.020, kMillimeter);
    EXPECT_NEAR(after.Y - kFarEntity.Y, 0.0, kMillimeter);
    EXPECT_NEAR(after.Z - kFarEntity.Z, 0.0, kMillimeter);
}

// A 2 m drag along the X handle, seen from 5 m with no axis of the eye a 32-bit value, ends 2 m from its start.
TEST_F(SceneViewTransformToolFarFromOriginTests, TwoMeterAxisDragEndsTwoMetersFromItsStart)
{
    const WorldPosition after = AxisDrag(kFarEntity, kFarEye, 2.0);
    EXPECT_NEAR(after.X - kFarEntity.X, 2.0, kMillimeter);
    EXPECT_NEAR(after.Y - kFarEntity.Y, 0.0, kMillimeter);
    EXPECT_NEAR(after.Z - kFarEntity.Z, 0.0, kMillimeter);
}

// A press on the entity and a 10 mm move of the pointer drag the entity 10 mm in the view plane.
TEST_F(SceneViewTransformToolFarFromOriginTests, TenMillimeterDirectDragMovesTheEntityTenMillimeters)
{
    const EntityHandle entity = MakeEntity(kFarEntity);
    TransformTool tool(*m_World);
    AimTool(tool, entity, kFarEye);
    tool.SetScenePickDelegate([entity](const ScenePointerEvent&, bool) { return ScenePickOutcome{entity}; });
    const Vector3 alongZ(0.0f, 0.0f, 1.0f);
    ScenePointerEvent down = PointerAt(PointerPhase::Down, kFarEye, kFarEye, alongZ);
    ScenePointerEvent move =
        PointerAt(PointerPhase::Move, kFarEye, WorldPosition{kFarEye.X + 0.010, kFarEye.Y, kFarEye.Z}, alongZ);
    move.viewX = 10.0f;
    ScenePointerEvent up = move;
    up.phase = PointerPhase::Up;
    tool.OnPointerEvent(down);
    tool.OnPointerEvent(move);
    tool.OnPointerEvent(up);
    m_World->ProcessCommands();

    const WorldPosition after = ComputeWorldPose(*m_World, entity).GetPosition();
    EXPECT_NEAR(after.X - kFarEntity.X, 0.010, kMillimeter);
    EXPECT_NEAR(after.Y - kFarEntity.Y, 0.0, kMillimeter);
    EXPECT_NEAR(after.Z - kFarEntity.Z, 0.0, kMillimeter);
}

// A ring drag of 0.5 degrees turns the entity 0.5 degrees: no 1.8 degree step at 1 m from the pivot.
TEST_F(SceneViewTransformToolFarFromOriginTests, HalfDegreeRingDragTurnsTheEntityHalfADegree)
{
    const Quaternion after = RingDrag(kFarEntity, kFarEye, 0.5f);
    const float degrees = 2.0f * std::acos(std::fmin(1.0f, std::fabs(after.GetGLM().w))) * kDegreesPerRadian;
    EXPECT_NEAR(degrees, 0.5f, 0.05f);
}

// After a 10 mm translate the drawn pivot is the entity's exact position, within 1 mm on each axis.
TEST_F(SceneViewTransformToolFarFromOriginTests, PivotAfterATranslateIsTheEntityPosition)
{
    const EntityHandle entity = MakeEntity(kFarEntity);
    TransformTool tool(*m_World);
    AimTool(tool, entity, kFarEye);
    TransformTranslateGizmo* gizmo = TranslateGizmoOf(tool);
    ASSERT_NE(gizmo, nullptr);
    GizmoHit xyPlane{};
    xyPlane.kind = GizmoHitKind::Plane;
    xyPlane.handleId = 0u;
    const Vector3 alongZ(0.0f, 0.0f, 1.0f);
    const WorldPosition moved{kFarEye.X + 0.010, kFarEye.Y, kFarEye.Z};
    ASSERT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Down, kFarEye, kFarEye, alongZ), xyPlane));
    ASSERT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Move, kFarEye, moved, alongZ), xyPlane));
    ASSERT_TRUE(gizmo->HandlePointerEvent(PointerAt(PointerPhase::Up, kFarEye, moved, alongZ), xyPlane));
    m_World->ProcessCommands();

    const WorldPosition position = ComputeWorldPose(*m_World, entity).GetPosition();
    const WorldPosition pivot = gizmo->GetPivot();
    EXPECT_NEAR(pivot.X, position.X, kMillimeter);
    EXPECT_NEAR(pivot.Y, position.Y, kMillimeter);
    EXPECT_NEAR(pivot.Z, position.Z, kMillimeter);
}

// A turn of a measure root moves the root so that the center of its two ends stays where it was.
TEST_F(SceneViewTransformToolFarFromOriginTests, RotatingAMeasureKeepsItsCenter)
{
    // The root is off the midpoint of its two ends, so a turn about the root moves the center and the tool must
    // move the root back.
    const EntityHandle root = MakeMeasure();
    const MeasureComponent measure = *m_World->GetComponent<MeasureComponent>(root);
    const WorldPosition before = MidpointOf(measure.StartEntity, measure.EndEntity);

    TransformTool tool(*m_World);
    tool.SetMode(TransformMode::Rotate);
    AimTool(tool, root, kFarEye);
    tool.ApplyRotationDeltaWorldAxis(Vector3(0.0f, 1.0f, 0.0f), 0.6f);
    m_World->ProcessCommands();
    GameEngine::Engine::Renderer::TransformHierarchySystem hierarchy;
    hierarchy.Update(*m_World, 0.0f);

    const WorldPosition after = MidpointOf(measure.StartEntity, measure.EndEntity);
    EXPECT_NEAR(after.X, before.X, kMillimeter);
    EXPECT_NEAR(after.Y, before.Y, kMillimeter);
    EXPECT_NEAR(after.Z, before.Z, kMillimeter);
}

// A 10 mm drag of a measure end 300 km out moves the end and the measure's Start 10 mm: no 31.25 mm step.
TEST_F(SceneViewTransformToolFarFromOriginTests, TenMillimeterEndDragMovesTheEndTenMillimeters)
{
    const EntityHandle root = MakeMeasure();
    const MeasureComponent measure = *m_World->GetComponent<MeasureComponent>(root);
    const WorldPosition startBefore = ComputeWorldPose(*m_World, measure.StartEntity).GetPosition();

    GameEngine::Editor::SceneTools::MeasureSceneGizmo gizmo(*m_World);
    Vector3 dragged(0.0f, 0.0f, 0.0f);
    gizmo.SetEndpointDraggedCallback(
        [&](const Vector3& delta)
        {
            dragged = dragged + delta;
            GameEngine::SceneViewportEdits::MoveMeasureEnd(*m_World, root, 1u, startBefore + dragged);
        });
    // Rays along +Z meet the drag plane, which faces +Z through the end, at their own x and y.
    const Vector3 alongZ(0.0f, 0.0f, 1.0f);
    const WorldPosition pressOrigin{startBefore.X, startBefore.Y, kFarEye.Z};
    const WorldPosition moveOrigin{startBefore.X + 0.010, startBefore.Y, kFarEye.Z};
    const ScenePointerEvent down = PointerAt(PointerPhase::Down, kFarEye, pressOrigin, alongZ);
    const auto hit = gizmo.HitTest(down);
    ASSERT_TRUE(hit.hit);
    EXPECT_TRUE(gizmo.HandlePointerEvent(down, hit.info));
    EXPECT_TRUE(gizmo.HandlePointerEvent(PointerAt(PointerPhase::Move, kFarEye, moveOrigin, alongZ), hit.info));
    EXPECT_TRUE(gizmo.HandlePointerEvent(PointerAt(PointerPhase::Up, kFarEye, moveOrigin, alongZ), hit.info));

    const WorldPosition startAfter = ComputeWorldPose(*m_World, measure.StartEntity).GetPosition();
    EXPECT_NEAR(startAfter.X - startBefore.X, 0.010, kMillimeter);
    EXPECT_NEAR(startAfter.Y - startBefore.Y, 0.0, kMillimeter);
    EXPECT_NEAR(startAfter.Z - startBefore.Z, 0.0, kMillimeter);
    const WorldPosition saved = m_World->GetComponent<MeasureComponent>(root)->Start;
    EXPECT_NEAR(saved.X - startBefore.X, 0.010, kMillimeter);
    EXPECT_NEAR(saved.Z - startBefore.Z, 0.0, kMillimeter);
}

// A measure end with no Transform reads its WorldTransform: the pivot is the midpoint of the two cached ends.
TEST_F(SceneViewTransformToolFarFromOriginTests, AnEndWithNoTransformReadsItsWorldTransform)
{
    const EntityHandle root = MakeEntity(kFarEntity);
    WorldTransform startPose{};
    startPose.Position = WorldPosition{kFarEntity.X + 1.0, kFarEntity.Y, kFarEntity.Z};
    WorldTransform endPose{};
    endPose.Position = WorldPosition{kFarEntity.X + 3.0, kFarEntity.Y, kFarEntity.Z + 2.0};
    const EntityHandle start = m_World->CreateEntity();
    const EntityHandle end = m_World->CreateEntity();
    m_World->AddComponentImmediate(start, startPose);
    m_World->AddComponentImmediate(end, endPose);
    MeasureComponent measure{};
    measure.StartEntity = start;
    measure.EndEntity = end;
    m_World->AddComponentImmediate(root, measure);

    TransformTool tool(*m_World);
    AimTool(tool, root, kFarEye);
    TransformTranslateGizmo* gizmo = TranslateGizmoOf(tool);
    ASSERT_NE(gizmo, nullptr);

    const WorldPosition pivot = gizmo->GetPivot();
    EXPECT_NEAR(pivot.X, kFarEntity.X + 2.0, kMillimeter);
    EXPECT_NEAR(pivot.Y, kFarEntity.Y, kMillimeter);
    EXPECT_NEAR(pivot.Z, kFarEntity.Z + 1.0, kMillimeter);
}

// With the eye in sector (0,0,0) the anchor is the world origin, and each drag writes the pinned bits of the
// world-origin frame.
TEST_F(SceneViewTransformToolFarFromOriginTests, NearOriginDragsKeepTheirBits)
{
    const WorldPosition plane = PlaneDrag(kNearEntity, kNearEye, 0.010, 2);
    EXPECT_EQ(Bits(plane.X), 4621999261831764378ull);
    EXPECT_EQ(Bits(plane.Y), 4611686018427387904ull);
    EXPECT_EQ(Bits(plane.Z), 4621988002574997914ull);

    m_World->Clear();
    const WorldPosition axis = AxisDrag(kNearEntity, kNearEye, 2.0);
    EXPECT_EQ(Bits(axis.X), 4623113902481840538ull);
    EXPECT_EQ(Bits(axis.Y), 4611686018427387904ull);
    EXPECT_EQ(Bits(axis.Z), 4621988002574997914ull);

    m_World->Clear();
    const Quaternion ring = RingDrag(kNearEntity, kNearEye, 0.5f);
    std::uint32_t ringBits[4] = {};
    std::memcpy(ringBits, &ring, sizeof(ringBits));
    EXPECT_EQ(ringBits[0], 0u);
    EXPECT_EQ(ringBits[1], 999225434u);
    EXPECT_EQ(ringBits[2], 0u);
    EXPECT_EQ(ringBits[3], 1065353056u);
}

} // namespace
