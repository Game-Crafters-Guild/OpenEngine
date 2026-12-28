#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <gtest/gtest.h>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

#include "ScenePointerTestRay.h"

#include "Core/Application.h"
#include "Core/Engine.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "Editor/Settings/SettingsStore.h"
#include "Editor/Settings/SplineEditorSettings.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Input/KeyCodes.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Terrain/TerrainTypes.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Memory/AllocationCountScope.h"
#include "PendingBvhGrid.h"
#include "SceneView/SplineTool/SplineDrapePolylines.h"
#include "SceneView/SplineTool/SplineOwnerQuery.h"
#include "SceneView/SplineTool/SplineSceneGizmo.h"
#include "SceneView/SplineTool/SplineTool.h"
#include "DrawnGizmoPoints.h"
#include "GizmoTestCamera.h"
#include "GizmoTestView.h"
#include "SceneView/SplineTool/SplineToolStripEntry.h"
#include "SceneView/TransformTool.h"
#include "Scene/MeshBvhCache.h"
#include "Scene/SceneTlas.h"
#include "ScopedEditorUserDataRoot.h"
#include "Scripting/ScriptsConfig.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineNetwork.h"
#include "SplineECS/SplineService.h"
#include "StoppedClock.h"
#include "WorkerBlocker.h"
#include "TestTempDir.h"
#include "TerrainECS/TerrainService.h"
#include "Types/ColorUtils.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoRedo/Spline/SplineUndoHelpers.h"

using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;

using GameEngine::Components::SplineComponent;
using GameEngine::Components::Terrain;
using GameEngine::Components::Transform;
using GameEngine::Components::WorldTransform;
using GameEngine::ECS::Entity;
using GameEngine::ECS::World;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;

using GameEngine::Editor::SceneTools::ComputeSplineScreenScale;
using GameEngine::Editor::SceneTools::AcquireSplineInteractionState;
using GameEngine::Editor::SceneTools::SplineInteractionState;
using GameEngine::Editor::SceneTools::GizmoRay;
using GameEngine::Editor::SceneTools::GizmoRenderContext;
using GameEngine::Editor::SceneTools::PickScreenScale;
using GameEngine::Editor::SceneTools::PointerButton;
using GameEngine::Editor::SceneTools::PointerPhase;
using GameEngine::Editor::SceneTools::ScenePointerEvent;
using GameEngine::Editor::SceneTools::SplineTool;
using GameEngine::Rendering::CameraId;
using GameEngine::Rendering::ViewId;

namespace
{

class SplineToolTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            GameEngine::ScriptsConfig scriptsConfig{};
            scriptsConfig.disableClr = true;
            scriptsConfig.enableHotReload = false;
            scriptsConfig.enableAsyncHotReload = false;
            scriptsConfig.enableAutoProjectGeneration = false;
            engine.SetScriptsConfig(scriptsConfig);

            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        if (!GameEngine::SplineECS::SplineService::IsInitialized())
            GameEngine::SplineECS::SplineService::Initialize();
        if (!GameEngine::TerrainECS::TerrainService::IsInitialized())
            GameEngine::TerrainECS::TerrainService::Initialize();
    }

    void SetUp() override
    {
        World* world = GetWorld();
        ASSERT_NE(world, nullptr);
        world->Clear();
        State = AcquireSplineInteractionState(*world);
        State->Selection() = {};
        State->Hover() = {};
    }

    std::shared_ptr<SplineInteractionState> State;

    World* GetWorld() const
    {
        return EngineCore::GetInstance().EnsurePrimaryWorld();
    }
};

class ScopedSplineStickToMeshSetting
{
  public:
    explicit ScopedSplineStickToMeshSetting(bool value)
        : m_Previous(GameEngine::Editor::SplineEditorSettings::Get().GetStickToMesh())
    {
        GameEngine::Editor::SplineEditorSettings::Get().SetStickToMesh(value);
    }

    ~ScopedSplineStickToMeshSetting()
    {
        GameEngine::Editor::SplineEditorSettings::Get().SetStickToMesh(m_Previous);
    }

  private:
    bool m_Previous = false;
};

// The snap's settings at their defaults, saved under a scratch user-data root, restored after.
class ScopedSplineSnapSettings
{
  public:
    explicit ScopedSplineSnapSettings(const char* name)
        : m_Root(GameEngine::TestUtils::MakeUniqueTempDirectory(name)),
          m_UserData(m_Root)
    {
        GameEngine::Editor::SplineEditorSettings& settings = GameEngine::Editor::SplineEditorSettings::Get();
        m_KnotSize = settings.GetKnotSize();
        m_ConstantScreenSize = settings.GetConstantScreenSize();
        m_SmartDistance = settings.GetSmartDistanceScaling();
        m_AutoConnect = settings.GetAutoConnect();
        m_AutoCloseLoop = settings.GetAutoCloseLoop();
        m_Smoothing = settings.GetSmoothingIterations();
        m_Conform = settings.GetConformToSurface();
        m_SnapToMeshes = settings.GetSnapToMeshes();
        settings.SetKnotSize(0.3f);
        settings.SetConstantScreenSize(true);
        settings.SetSmartDistanceScaling(false);
        settings.SetAutoConnect(true);
        settings.SetAutoCloseLoop(true);
        settings.SetSmoothingIterations(0);
        settings.SetConformToSurface(false);
        settings.SetSnapToMeshes(true);
    }

    ~ScopedSplineSnapSettings()
    {
        GameEngine::Editor::SplineEditorSettings& settings = GameEngine::Editor::SplineEditorSettings::Get();
        settings.SetKnotSize(m_KnotSize);
        settings.SetConstantScreenSize(m_ConstantScreenSize);
        settings.SetSmartDistanceScaling(m_SmartDistance);
        settings.SetAutoConnect(m_AutoConnect);
        settings.SetAutoCloseLoop(m_AutoCloseLoop);
        settings.SetSmoothingIterations(m_Smoothing);
        settings.SetConformToSurface(m_Conform);
        settings.SetSnapToMeshes(m_SnapToMeshes);
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    const std::filesystem::path& Root() const { return m_Root; }

  private:
    std::filesystem::path m_Root;
    ScopedEditorUserDataRoot m_UserData;
    float m_KnotSize = 0.0f;
    bool m_ConstantScreenSize = true;
    bool m_SmartDistance = false;
    bool m_AutoConnect = true;
    bool m_AutoCloseLoop = true;
    int m_Smoothing = 0;
    bool m_Conform = false;
    bool m_SnapToMeshes = true;
};

Vector3 Normalized(Vector3 v)
{
    const float lenSq = Vector3::Dot(v, v);
    if (lenSq <= 0.0f)
        return Vector3(0.0f, 0.0f, -1.0f);
    return v * (1.0f / std::sqrt(lenSq));
}

// A left-button pointer event whose ray starts at `rayOrigin`, an offset from `anchor`.
ScenePointerEvent MakePointer(PointerPhase phase,
                              float viewX,
                              float viewY,
                              const Vector3& rayOrigin,
                              const Vector3& rayDirection,
                              const WorldPosition& anchor = {})
{
    ScenePointerEvent event{};
    event.phase = phase;
    event.button = PointerButton::Left;
    event.viewX = viewX;
    event.viewY = viewY;
    event.viewW = 800.0f;
    event.viewH = 600.0f;
    GameEngine::Editor::TestStubs::SetTestPointerRay(event, rayOrigin, Normalized(rayDirection), anchor);
    event.CameraOffset = rayOrigin;
    event.CameraRight = Vector3(1.0f, 0.0f, 0.0f);
    event.CameraUp = Vector3(0.0f, 1.0f, 0.0f);
    event.CameraForward = Vector3(0.0f, 0.0f, -1.0f);
    event.TanHalfFovY = 0.5f;
    return event;
}

TEST_F(SplineToolTests, DirectKnotDragUsesStableViewPlaneWhenSceneRayMisses)
{
    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);

    const auto splineHandle = splineService->CreateSpline(GameEngine::Spline::SplineType::Linear, false);
    auto* splineData = splineService->GetSplineData(splineHandle);
    ASSERT_NE(splineData, nullptr);
    splineData->AddPoint(Vector3(0.0f, 10.0f, 0.0f), 1.0f);
    splineData->AddPoint(Vector3(4.0f, 10.0f, 0.0f), 1.0f);
    splineService->RebuildCache(splineHandle);

    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(
        WorldPosition{},
        Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
        Vector3(1.0f, 1.0f, 1.0f)));

    SplineComponent spline{};
    spline.SplineDataIndex = splineHandle.Index();
    spline.SplineDataGeneration = splineHandle.Generation();
    entity.Set(spline);
    world->ProcessCommands();

    SplineTool tool(*GetWorld());
    tool.SetSelectionListQuery([handle = entity.GetHandle()] {
        return std::vector<GameEngine::ECS::EntityHandle>{handle};
    });

    const Vector3 camera(0.0f, 10.0f, 10.0f);
    tool.OnPointerEvent(MakePointer(
        PointerPhase::Down,
        100.0f,
        100.0f,
        camera,
        Vector3(0.0f, 0.0f, -1.0f)));

    tool.OnPointerEvent(MakePointer(
        PointerPhase::Move,
        120.0f,
        100.0f,
        camera,
        Vector3(2.0f, 0.0f, -10.0f)));

    ASSERT_GE(splineData->Points.size(), 1u);
    EXPECT_NEAR(splineData->Points[0].Position.x, 2.0f, 1.0e-4f);
    EXPECT_NEAR(splineData->Points[0].Position.y, 10.0f, 1.0e-4f);
    EXPECT_NEAR(splineData->Points[0].Position.z, 0.0f, 1.0e-4f);

    tool.OnPointerEvent(MakePointer(
        PointerPhase::Move,
        140.0f,
        100.0f,
        camera,
        Vector3(3.0f, 0.0f, -10.0f)));

    EXPECT_NEAR(splineData->Points[0].Position.x, 3.0f, 1.0e-4f);
    EXPECT_NEAR(splineData->Points[0].Position.y, 10.0f, 1.0e-4f);
    EXPECT_NEAR(splineData->Points[0].Position.z, 0.0f, 1.0e-4f);

    tool.OnPointerEvent(MakePointer(
        PointerPhase::Up,
        140.0f,
        100.0f,
        camera,
        Vector3(3.0f, 0.0f, -10.0f)));
}

// A click on a knot changes the selection and no value: the Inspector is told of a selection, not to build again.
TEST_F(SplineToolTests, AClickOnAKnotRaisesTheSelectionAndAsksForNoInspectorRebuild)
{
    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);
    const auto splineHandle = splineService->CreateSpline(GameEngine::Spline::SplineType::Linear, false);
    splineService->GetSplineData(splineHandle)->AddPoint(Vector3(0.0f, 10.0f, 0.0f), 1.0f);
    splineService->GetSplineData(splineHandle)->AddPoint(Vector3(4.0f, 10.0f, 0.0f), 1.0f);
    splineService->RebuildCache(splineHandle);
    Entity entity = world->Create();
    entity.Set(Transform{});
    SplineComponent spline{};
    spline.SplineDataIndex = splineHandle.Index();
    spline.SplineDataGeneration = splineHandle.Generation();
    entity.Set(spline);
    world->ProcessCommands();

    using GameEngine::Editor::EditorChangeNotifications;
    EditorChangeNotifications notifications;
    int rebuilds = 0;
    (void)notifications.SubscribeComponentChanged(
        [&rebuilds](const EditorChangeNotifications::ComponentChangedEvent& event)
        { rebuilds += event.kind == EditorChangeNotifications::ChangeKind::InspectorRebuild ? 1 : 0; });
    std::vector<int> selected;
    const auto selection = State->SelectionChanged().Subscribe(
        [&selected, this] { selected.push_back(State->Selection().PointIndex); });
    SplineTool tool(*world);
    tool.SetChangeNotifications(&notifications);
    tool.SetSelectionListQuery([handle = entity.GetHandle()]
                               { return std::vector<GameEngine::ECS::EntityHandle>{handle}; });
    const auto click = [&tool](const Vector3& direction)
    {
        const Vector3 camera(0.0f, 10.0f, 10.0f);
        tool.OnPointerEvent(MakePointer(PointerPhase::Down, 100.0f, 100.0f, camera, direction));
        tool.OnPointerEvent(MakePointer(PointerPhase::Up, 100.0f, 100.0f, camera, direction));
    };

    click(Vector3(0.0f, 0.0f, -1.0f));
    ASSERT_FALSE(selected.empty()) << "the click on the first knot raised nothing";
    EXPECT_EQ(selected.back(), 0);
    click(Vector3(4.0f, 0.0f, -10.0f));
    EXPECT_EQ(selected.back(), 1);
    click(Vector3(0.0f, 5.0f, -1.0f));
    EXPECT_EQ(selected.back(), -1) << "a click beside every knot keeps the selection";
    EXPECT_EQ(rebuilds, 0) << "a selection built the Spline section again";

    click(Vector3(0.0f, 0.0f, -1.0f));
    ASSERT_EQ(selected.back(), 0);
    tool.OnDeactivated();
    EXPECT_EQ(selected.back(), -1) << "the tool that closes drops the selection and raises nothing";
}

// Stop and a save record the open edit. What the drag wrote after that would be in no undo step, and after Stop it
// would put the place of Play on the point of the scene.
TEST_F(SplineToolTests, AKnotDragEndsWithItsUndoStep)
{
    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);
    const auto splineHandle = splineService->CreateSpline(GameEngine::Spline::SplineType::Linear, false);
    auto* splineData = splineService->GetSplineData(splineHandle);
    ASSERT_NE(splineData, nullptr);
    splineData->AddPoint(Vector3(0.0f, 10.0f, 0.0f), 1.0f);
    splineData->AddPoint(Vector3(4.0f, 10.0f, 0.0f), 1.0f);
    splineService->RebuildCache(splineHandle);
    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(WorldPosition{}, Quaternion(1.0f, 0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)));
    SplineComponent spline{};
    spline.SplineDataIndex = splineHandle.Index();
    spline.SplineDataGeneration = splineHandle.Generation();
    entity.Set(spline);
    world->ProcessCommands();

    GameEngine::Editor::UndoRedoService undo;
    SplineTool tool(*GetWorld());
    tool.SetUndoRedoService(&undo);
    tool.SetSelectionListQuery([handle = entity.GetHandle()]
                               { return std::vector<GameEngine::ECS::EntityHandle>{handle}; });
    const auto point = [&tool](PointerPhase phase, float viewX, float rayX)
    {
        const Vector3 origin(0.0f, 10.0f, 10.0f);
        tool.OnPointerEvent(MakePointer(phase, viewX, 100.0f, origin, Vector3(rayX, 0.0f, -10.0f)));
    };

    point(PointerPhase::Down, 100.0f, 0.0f);
    point(PointerPhase::Move, 120.0f, 2.0f);
    ASSERT_NEAR(splineData->Points[0].Position.x, 2.0f, 1.0e-4f);
    undo.CommitPendingEdit();
    point(PointerPhase::Move, 140.0f, 3.0f);
    point(PointerPhase::Up, 140.0f, 3.0f);
    EXPECT_NEAR(splineData->Points[0].Position.x, 2.0f, 1.0e-4f) << "the drag wrote with no undo step";
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    EXPECT_NEAR(splineService->GetSplineData(splineHandle)->Points[0].Position.x, 0.0f, 1.0e-4f);

    point(PointerPhase::Down, 100.0f, 0.0f);
    point(PointerPhase::Move, 120.0f, 2.0f);
    EXPECT_NEAR(splineService->GetSplineData(splineHandle)->Points[0].Position.x, 2.0f, 1.0e-4f) << "the next drag";
    point(PointerPhase::Up, 120.0f, 2.0f);
}

// The edit-drag plane normal comes from the camera forward behind a fallback
// ladder: camera forward, then the pointer ray, then +Z. Only the normalize's
// boolean can step that ladder, so a guard that reports success on a
// non-finite input pins a NaN plane and every pointer position projects onto
// it. The ray rung here carries the same direction the healthy camera does, so
// a working ladder must land the knot exactly where the sibling drag test
// above lands it.
TEST_F(SplineToolTests, DirectKnotDragFallsBackWhenCameraForwardIsNonFinite)
{
    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);

    const auto splineHandle = splineService->CreateSpline(GameEngine::Spline::SplineType::Linear, false);
    auto* splineData = splineService->GetSplineData(splineHandle);
    ASSERT_NE(splineData, nullptr);
    splineData->AddPoint(Vector3(0.0f, 10.0f, 0.0f), 1.0f);
    splineData->AddPoint(Vector3(4.0f, 10.0f, 0.0f), 1.0f);
    splineService->RebuildCache(splineHandle);

    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(
        WorldPosition{},
        Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
        Vector3(1.0f, 1.0f, 1.0f)));

    SplineComponent spline{};
    spline.SplineDataIndex = splineHandle.Index();
    spline.SplineDataGeneration = splineHandle.Generation();
    entity.Set(spline);
    world->ProcessCommands();

    SplineTool tool(*GetWorld());
    tool.SetSelectionListQuery([handle = entity.GetHandle()] {
        return std::vector<GameEngine::ECS::EntityHandle>{handle};
    });

    const float nan = std::numeric_limits<float>::quiet_NaN();
    auto withNonFiniteForward = [nan](ScenePointerEvent event) {
        event.CameraForward = Vector3(nan, nan, nan);
        return event;
    };

    const Vector3 camera(0.0f, 10.0f, 10.0f);
    tool.OnPointerEvent(withNonFiniteForward(MakePointer(
        PointerPhase::Down,
        100.0f,
        100.0f,
        camera,
        Vector3(0.0f, 0.0f, -1.0f))));

    tool.OnPointerEvent(withNonFiniteForward(MakePointer(
        PointerPhase::Move,
        120.0f,
        100.0f,
        camera,
        Vector3(2.0f, 0.0f, -10.0f))));

    ASSERT_GE(splineData->Points.size(), 1u);
    EXPECT_TRUE(std::isfinite(splineData->Points[0].Position.x));
    EXPECT_TRUE(std::isfinite(splineData->Points[0].Position.y));
    EXPECT_TRUE(std::isfinite(splineData->Points[0].Position.z));
    EXPECT_NEAR(splineData->Points[0].Position.x, 2.0f, 1.0e-4f);
    EXPECT_NEAR(splineData->Points[0].Position.y, 10.0f, 1.0e-4f);
    EXPECT_NEAR(splineData->Points[0].Position.z, 0.0f, 1.0e-4f);

    tool.OnPointerEvent(withNonFiniteForward(MakePointer(
        PointerPhase::Up,
        140.0f,
        100.0f,
        camera,
        Vector3(3.0f, 0.0f, -10.0f))));
}

// 300 km out a 32-bit world value steps by 31.25 mm. The eye stands in the sector whose origin is kFarAnchor.
const WorldPosition kFarAnchor{300032.0, 0.0, 300032.0};

// The world position of `local`, a point of the spline of the root entity `entity`: its position plus the point,
// in double. No transform pass runs in the test, so the root's Transform is its place.
WorldPosition SplinePointWorld(const World& world, GameEngine::ECS::EntityHandle entity, const Vector3& local)
{
    return world.GetComponent<Transform>(entity)->GetPosition() + local;
}

// A stroke 300 km out on the fallback plane stores the points where the exact pointer ray meets the plane, not the
// 32-bit world values of those points.
TEST_F(SplineToolTests, AStroke300KmOutStoresTheExactHitOfItsPoints)
{
    ScopedSplineSnapSettings snapSettings("SplineFarStroke");
    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);

    const Vector3 down(0.0f, -1.0f, 0.0f);
    const Vector3 first(-31.988f, 10.0f, -24.993f);
    const Vector3 last(-27.988f, 10.0f, -24.993f);
    SplineTool tool(*world);
    tool.OnPointerEvent(MakePointer(PointerPhase::Down, 100.0f, 100.0f, first, down, kFarAnchor));
    tool.OnPointerEvent(MakePointer(PointerPhase::Move, 120.0f, 100.0f, Vector3(-29.988f, 10.0f, -24.993f), down,
                                    kFarAnchor));
    tool.OnPointerEvent(MakePointer(PointerPhase::Up, 140.0f, 100.0f, last, down, kFarAnchor));

    GameEngine::ECS::EntityHandle created{};
    world->Query<GameEngine::ECS::Read<SplineComponent>>().Each(
        [&created](GameEngine::ECS::EntityHandle entity, const SplineComponent&) { created = entity; });
    ASSERT_TRUE(created.IsValid()) << "the stroke made no spline";
    EXPECT_TRUE(world->HasComponent<GameEngine::Components::HierarchyOrder>(created)) << "the row has no place";
    const SplineComponent& spline = *world->GetComponent<SplineComponent>(created);
    const auto* data = splineService->GetSplineData(
        GameEngine::SplineECS::SplineHandle(spline.SplineDataIndex, spline.SplineDataGeneration));
    ASSERT_NE(data, nullptr);
    ASSERT_GE(data->Points.size(), 2u);

    const WorldPosition firstHit = kFarAnchor + Vector3(first.x, 0.0f, first.z);
    const WorldPosition lastHit = kFarAnchor + Vector3(last.x, 0.0f, last.z);
    const WorldPosition storedFirst = SplinePointWorld(*world, created, data->Points.front().Position);
    const WorldPosition storedLast = SplinePointWorld(*world, created, data->Points.back().Position);
    EXPECT_NEAR(storedFirst.X, firstHit.X, 1.0e-3);
    EXPECT_NEAR(storedFirst.Y, firstHit.Y, 1.0e-3);
    EXPECT_NEAR(storedFirst.Z, firstHit.Z, 1.0e-3);
    EXPECT_NEAR(storedLast.X, lastHit.X, 1.0e-3);
    EXPECT_NEAR(storedLast.Z, lastHit.Z, 1.0e-3);
}

// A knot dragged 10 mm 300 km out moves 10 mm: the drag adds no 31.25 mm step of a 32-bit world value.
TEST_F(SplineToolTests, AKnotDragOf10Mm300KmOutMovesTheKnot10Mm)
{
    World* world = GetWorld();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(splineService, nullptr);

    const auto splineHandle = splineService->CreateSpline(GameEngine::Spline::SplineType::Linear, false);
    auto* splineData = splineService->GetSplineData(splineHandle);
    ASSERT_NE(splineData, nullptr);
    splineData->AddPoint(Vector3(0.0f, 10.0f, 0.0f), 1.0f);
    splineData->AddPoint(Vector3(4.0f, 10.0f, 0.0f), 1.0f);
    splineService->RebuildCache(splineHandle);

    const WorldPosition position{300000.012, 0.0, 300000.007};
    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(position, Quaternion(1.0f, 0.0f, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)));
    WorldTransform placed{};
    placed.Position = position;
    entity.Set(placed);
    SplineComponent spline{};
    spline.SplineDataIndex = splineHandle.Index();
    spline.SplineDataGeneration = splineHandle.Generation();
    entity.Set(spline);
    world->ProcessCommands();

    SplineTool tool(*world);
    tool.SetSelectionListQuery([handle = entity.GetHandle()] {
        return std::vector<GameEngine::ECS::EntityHandle>{handle};
    });

    // The eye stands 10 m in front of the first knot; a ray turned by 1 mrad meets the knot's plane 10 mm aside.
    const Vector3 knot = position - kFarAnchor + Vector3(0.0f, 10.0f, 0.0f);
    const Vector3 camera = knot + Vector3(0.0f, 0.0f, 10.0f);
    tool.OnPointerEvent(MakePointer(PointerPhase::Down, 100.0f, 100.0f, camera, Vector3(0.0f, 0.0f, -1.0f), kFarAnchor));
    tool.OnPointerEvent(
        MakePointer(PointerPhase::Move, 120.0f, 100.0f, camera, Vector3(0.001f, 0.0f, -1.0f), kFarAnchor));
    tool.OnPointerEvent(
        MakePointer(PointerPhase::Up, 120.0f, 100.0f, camera, Vector3(0.001f, 0.0f, -1.0f), kFarAnchor));

    EXPECT_NEAR(splineData->Points[0].Position.x, 0.010f, 1.0e-3f);
    EXPECT_NEAR(splineData->Points[0].Position.y, 10.0f, 1.0e-3f);
    EXPECT_NEAR(splineData->Points[0].Position.z, 0.0f, 1.0e-3f);
}

TEST_F(SplineToolTests, BrushStrokeCanContinueAcrossTerrain)
{
    ScopedSplineStickToMeshSetting stickToMesh(true);

    World* world = GetWorld();
    auto* terrainService = GameEngine::TerrainECS::TerrainService::TryGet();
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(terrainService, nullptr);
    ASSERT_NE(splineService, nullptr);

    GameEngine::Terrain::TerrainConfig config{};
    config.HeightmapWidth = 9;
    config.HeightmapHeight = 9;
    config.WorldSizeX = 20.0f;
    config.WorldSizeZ = 20.0f;
    config.HeightScale = 1.0f;
    config.LODLevels = 1;
    config.PatchGridSize = 8;

    const auto terrainHandle = terrainService->CreateTerrain(config);
    ASSERT_NE(terrainHandle.Generation, 0u);

    Entity terrainEntity = world->Create();
    Terrain terrain{};
    terrain.SizeX = config.WorldSizeX;
    terrain.SizeZ = config.WorldSizeZ;
    terrain.HeightScale = config.HeightScale;
    terrain.TerrainDataHandle = terrainHandle.Index;
    terrain.TerrainDataGeneration = terrainHandle.Generation;
    terrainEntity.Set(terrain);
    terrainEntity.Set(WorldTransform{});
    world->ProcessCommands();

    SplineTool tool(*GetWorld());
    tool.OnPointerEvent(MakePointer(
        PointerPhase::Down,
        100.0f,
        100.0f,
        Vector3(-2.0f, 10.0f, 0.0f),
        Vector3(0.0f, -1.0f, 0.0f)));

    tool.OnPointerEvent(MakePointer(
        PointerPhase::Move,
        120.0f,
        100.0f,
        Vector3(0.0f, 10.0f, 0.0f),
        Vector3(0.0f, -1.0f, 0.0f)));

    tool.OnPointerEvent(MakePointer(
        PointerPhase::Up,
        140.0f,
        100.0f,
        Vector3(2.0f, 10.0f, 0.0f),
        Vector3(0.0f, -1.0f, 0.0f)));

    int splineEntityCount = 0;
    const GameEngine::Spline::SplineData* createdSpline = nullptr;
    world->Query<GameEngine::ECS::Read<SplineComponent>>()
        .Each([&](GameEngine::ECS::EntityHandle, const SplineComponent& spline)
        {
            ++splineEntityCount;
            const GameEngine::SplineECS::SplineHandle handle(
                spline.SplineDataIndex, spline.SplineDataGeneration);
            createdSpline = splineService->GetSplineData(handle);
        });

    EXPECT_EQ(splineEntityCount, 1);
    ASSERT_NE(createdSpline, nullptr);
    EXPECT_GE(createdSpline->Points.size(), 2u);
}

// Escape cancels a brush stroke mid-drag: the Scene View hands the tool the input layer's key
// codes, so the rest of the drag and its release make no spline.
TEST_F(SplineToolTests, EscapeCancelsABrushStrokeMidDrag)
{
    World* world = GetWorld();
    auto* terrainService = GameEngine::TerrainECS::TerrainService::TryGet();
    ASSERT_NE(terrainService, nullptr);
    GameEngine::Terrain::TerrainConfig config{};
    config.HeightmapWidth = 9;
    config.HeightmapHeight = 9;
    config.WorldSizeX = 20.0f;
    config.WorldSizeZ = 20.0f;
    config.HeightScale = 1.0f;
    config.LODLevels = 1;
    config.PatchGridSize = 8;
    const auto terrainHandle = terrainService->CreateTerrain(config);
    ASSERT_NE(terrainHandle.Generation, 0u);
    Entity terrainEntity = world->Create();
    Terrain terrain{};
    terrain.SizeX = config.WorldSizeX;
    terrain.SizeZ = config.WorldSizeZ;
    terrain.HeightScale = config.HeightScale;
    terrain.TerrainDataHandle = terrainHandle.Index;
    terrain.TerrainDataGeneration = terrainHandle.Generation;
    terrainEntity.Set(terrain);
    terrainEntity.Set(WorldTransform{});
    world->ProcessCommands();

    SplineTool tool(*world);
    const auto pointer = [](PointerPhase phase, float x) {
        return MakePointer(phase, 100.0f + x * 10.0f, 100.0f, Vector3(x, 10.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f));
    };
    tool.OnPointerEvent(pointer(PointerPhase::Down, -3.0f));
    tool.OnPointerEvent(pointer(PointerPhase::Move, -1.0f));
    GameEngine::Editor::SceneTools::SceneKeyEvent escape{};
    escape.keyCode = static_cast<std::uint32_t>(GameEngine::Input::kKeyCode_Escape);
    escape.pressed = true;
    tool.OnKeyEvent(escape);
    tool.OnPointerEvent(pointer(PointerPhase::Move, 1.0f));
    tool.OnPointerEvent(pointer(PointerPhase::Up, 3.0f));

    int splines = 0;
    world->Query<GameEngine::ECS::Read<SplineComponent>>().Each(
        [&splines](GameEngine::ECS::EntityHandle, const SplineComponent&) { ++splines; });
    EXPECT_EQ(splines, 0) << "the stroke Escape cancelled made a spline at its release";
}

// ---- Control point deletion ----

struct SplineFixture
{
    GameEngine::SplineECS::SplineHandle Handle{};
    GameEngine::Spline::SplineData* Data = nullptr;
    GameEngine::ECS::EntityHandle SplineEntity{};
};

// A flat terrain at y = 0, `worldSize` meters on a side, placed at `place`, that a raycast and a drape can hit.
void CreateFlatTerrain(World* world, float worldSize, const WorldPosition& place = WorldPosition{})
{
    auto* terrainService = GameEngine::TerrainECS::TerrainService::TryGet();
    ASSERT_NE(terrainService, nullptr);
    GameEngine::Terrain::TerrainConfig config{};
    config.HeightmapWidth = 9;
    config.HeightmapHeight = 9;
    config.WorldSizeX = worldSize;
    config.WorldSizeZ = worldSize;
    config.HeightScale = 1.0f;
    config.LODLevels = 1;
    config.PatchGridSize = 8;
    const auto terrainHandle = terrainService->CreateTerrain(config);
    ASSERT_NE(terrainHandle.Generation, 0u);
    Entity terrainEntity = world->Create();
    Terrain terrain{};
    terrain.SizeX = config.WorldSizeX;
    terrain.SizeZ = config.WorldSizeZ;
    terrain.HeightScale = config.HeightScale;
    terrain.TerrainDataHandle = terrainHandle.Index;
    terrain.TerrainDataGeneration = terrainHandle.Generation;
    terrainEntity.Set(terrain);
    WorldTransform placed{};
    placed.Position = place;
    terrainEntity.Set(placed);
    world->ProcessCommands();
}

SplineFixture MakeSplineEntity(World* world, uint32_t pointCount, bool closed = false)
{
    SplineFixture fixture;
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    EXPECT_NE(splineService, nullptr);

    fixture.Handle = splineService->CreateSpline(GameEngine::Spline::SplineType::Linear, closed);
    fixture.Data = splineService->GetSplineData(fixture.Handle);
    EXPECT_NE(fixture.Data, nullptr);

    for (uint32_t i = 0; i < pointCount; ++i)
    {
        fixture.Data->AddPoint(Vector3(static_cast<float>(i) * 4.0f, 10.0f, 0.0f),
                               1.0f + static_cast<float>(i));
        fixture.Data->SetPointRoll(i, 0.25f * static_cast<float>(i + 1));
        fixture.Data->SetPointTangents(i,
                                       Vector3(-1.0f * static_cast<float>(i + 1), 0.0f, 0.0f),
                                       Vector3(1.0f * static_cast<float>(i + 1), 0.0f, 0.0f));
    }
    splineService->RebuildCache(fixture.Handle);

    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(
        WorldPosition{},
        Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
        Vector3(1.0f, 1.0f, 1.0f)));

    SplineComponent spline{};
    spline.SplineDataIndex = fixture.Handle.Index();
    spline.SplineDataGeneration = fixture.Handle.Generation();
    entity.Set(spline);
    world->ProcessCommands();

    fixture.SplineEntity = entity.GetHandle();
    return fixture;
}

void SelectKnot(SplineInteractionState& state, GameEngine::ECS::EntityHandle entity, int32_t index)
{
    auto& selection = state.Selection();
    selection = {};
    selection.Entity = entity;
    selection.PointIndex = index;
    selection.Kind = 1;
    selection.KnotIndices = {index};
    selection.Controls = {{entity, index, 1}};
}

TEST_F(SplineToolTests, DeleteSelectedControlPointErasesOnlyThatKnot)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 4);

    const Vector3 p0 = fixture.Data->Points[0].Position;
    const Vector3 p2 = fixture.Data->Points[2].Position;
    const Vector3 p3 = fixture.Data->Points[3].Position;

    SplineTool tool(*GetWorld());
    SelectKnot(*State, fixture.SplineEntity, 1);

    EXPECT_TRUE(tool.DeleteSelectedControlPoints());

    ASSERT_EQ(fixture.Data->Points.size(), 3u);
    EXPECT_FLOAT_EQ(fixture.Data->Points[0].Position.x, p0.x);
    EXPECT_FLOAT_EQ(fixture.Data->Points[1].Position.x, p2.x);
    EXPECT_FLOAT_EQ(fixture.Data->Points[2].Position.x, p3.x);
}

// The whole point of the feature: with no knot selected the tool must decline
// the key so the scene view can still delete the entity.
TEST_F(SplineToolTests, DeleteWithNoKnotSelectedIsDeclined)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 4);

    SplineTool tool(*GetWorld());
    State->Selection() = {};

    EXPECT_FALSE(tool.DeleteSelectedControlPoints());
    EXPECT_EQ(fixture.Data->Points.size(), 4u);
}

// A Bezier handle is a property of its point, not a deletable control.
TEST_F(SplineToolTests, DeleteWithOnlyAHandleSelectedIsDeclined)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 4);

    SplineTool tool(*GetWorld());
    auto& selection = State->Selection();
    selection = {};
    selection.Entity = fixture.SplineEntity;
    selection.PointIndex = 1;
    selection.Kind = 2; // handle in
    selection.Controls = {{fixture.SplineEntity, 1, 2}};

    EXPECT_FALSE(tool.DeleteSelectedControlPoints());
    EXPECT_EQ(fixture.Data->Points.size(), 4u);
}

// At the two-point floor the removal is refused — but the key is still
// reported as handled, because falling through would delete the entity, which
// is precisely the behaviour this path exists to prevent.
TEST_F(SplineToolTests, DeleteAtTwoPointFloorIsRefusedYetHandled)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 2);

    SplineTool tool(*GetWorld());
    SelectKnot(*State, fixture.SplineEntity, 0);

    EXPECT_TRUE(tool.DeleteSelectedControlPoints());
    EXPECT_EQ(fixture.Data->Points.size(), 2u);
}

TEST_F(SplineToolTests, DeleteMovesSelectionToASurvivingNeighbour)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 4);

    SplineTool tool(*GetWorld());

    // Erasing a middle knot leaves the selection on the point that took its
    // index, so a repeated Delete keeps walking the spline.
    SelectKnot(*State, fixture.SplineEntity, 1);
    ASSERT_TRUE(tool.DeleteSelectedControlPoints());
    EXPECT_EQ(State->Selection().PointIndex, 1);
    EXPECT_EQ(State->Selection().Kind, 1);
    EXPECT_EQ(State->Selection().Entity, fixture.SplineEntity);

    // Erasing the tail clamps onto the new last point.
    ASSERT_EQ(fixture.Data->Points.size(), 3u);
    SelectKnot(*State, fixture.SplineEntity, 2);
    ASSERT_TRUE(tool.DeleteSelectedControlPoints());
    ASSERT_EQ(fixture.Data->Points.size(), 2u);
    EXPECT_EQ(State->Selection().PointIndex, 1);
}

TEST_F(SplineToolTests, DeleteErasesEverySelectedKnotInOneStep)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 5);

    const Vector3 p0 = fixture.Data->Points[0].Position;
    const Vector3 p2 = fixture.Data->Points[2].Position;
    const Vector3 p4 = fixture.Data->Points[4].Position;

    SplineTool tool(*GetWorld());
    auto& selection = State->Selection();
    selection = {};
    selection.Entity = fixture.SplineEntity;
    selection.PointIndex = 3;
    selection.Kind = 1;
    selection.KnotIndices = {1, 3};
    selection.Controls = {{fixture.SplineEntity, 1, 1},
                          {fixture.SplineEntity, 3, 1}};

    EXPECT_TRUE(tool.DeleteSelectedControlPoints());

    ASSERT_EQ(fixture.Data->Points.size(), 3u);
    EXPECT_FLOAT_EQ(fixture.Data->Points[0].Position.x, p0.x);
    EXPECT_FLOAT_EQ(fixture.Data->Points[1].Position.x, p2.x);
    EXPECT_FLOAT_EQ(fixture.Data->Points[2].Position.x, p4.x);
}

// Deleting more knots than the floor allows is all-or-nothing: a partial erase
// would leave the author guessing which knots survived.
TEST_F(SplineToolTests, DeleteIsRefusedWhenTheSelectionWouldBreachTheFloor)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 3);

    SplineTool tool(*GetWorld());
    auto& selection = State->Selection();
    selection = {};
    selection.Entity = fixture.SplineEntity;
    selection.PointIndex = 2;
    selection.Kind = 1;
    selection.KnotIndices = {0, 1, 2};
    selection.Controls = {{fixture.SplineEntity, 0, 1},
                          {fixture.SplineEntity, 1, 1},
                          {fixture.SplineEntity, 2, 1}};

    EXPECT_TRUE(tool.DeleteSelectedControlPoints());
    EXPECT_EQ(fixture.Data->Points.size(), 3u);
}

// Undo must put the point back at its index with every authored channel
// intact, not merely restore the count.
TEST_F(SplineToolTests, UndoRestoresTheDeletedPointExactly)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 4);

    const std::vector<GameEngine::Spline::SplineControlPoint> before = fixture.Data->Points;

    GameEngine::Editor::UndoRedoService undo;
    SplineTool tool(*GetWorld());
    tool.SetUndoRedoService(&undo);
    SelectKnot(*State, fixture.SplineEntity, 1);

    ASSERT_TRUE(tool.DeleteSelectedControlPoints());
    ASSERT_EQ(fixture.Data->Points.size(), 3u);
    ASSERT_TRUE(undo.CanUndo());

    undo.Undo();

    ASSERT_EQ(fixture.Data->Points.size(), before.size());
    for (size_t i = 0; i < before.size(); ++i)
    {
        EXPECT_FLOAT_EQ(fixture.Data->Points[i].Position.x, before[i].Position.x) << "Position " << i;
        EXPECT_FLOAT_EQ(fixture.Data->Points[i].Position.y, before[i].Position.y) << "Position " << i;
        EXPECT_FLOAT_EQ(fixture.Data->Points[i].Radius, before[i].Radius) << "Radius " << i;
        EXPECT_FLOAT_EQ(fixture.Data->Points[i].Roll, before[i].Roll) << "Roll " << i;
        EXPECT_FLOAT_EQ(fixture.Data->Points[i].TangentIn.x, before[i].TangentIn.x) << "TangentIn " << i;
        EXPECT_FLOAT_EQ(fixture.Data->Points[i].TangentOut.x, before[i].TangentOut.x) << "TangentOut " << i;
    }

    undo.Redo();
    EXPECT_EQ(fixture.Data->Points.size(), 3u);
}

// The spline tool the tool strip registers edits through its view's undo service, and
// takes the Delete key through the tool hook the view calls.
TEST_F(SplineToolTests, TheRegisteredSplineToolUndoesTheEditItsDeleteHookMade)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 4);

    GameEngine::Editor::UndoRedoService undo;
    GameEngine::Editor::SplineToolServices services;
    services.Undo = &undo;
    const std::unique_ptr<GameEngine::Editor::SceneTools::ISceneTool> tool =
        GameEngine::Editor::CreateSplineTool(*world, std::move(services));
    SelectKnot(*State, fixture.SplineEntity, 1);

    ASSERT_TRUE(tool->DeleteSelection());
    ASSERT_EQ(fixture.Data->Points.size(), 3u);
    ASSERT_TRUE(undo.CanUndo());
    undo.Undo();
    EXPECT_EQ(fixture.Data->Points.size(), 4u);
}

// Selecting a spline makes the spline entry claim the view, and a selected knot is what
// Frame Selected centers on.
TEST_F(SplineToolTests, TheSplineEntryClaimsASplineSelectionAndFramesItsKnot)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 4);
    const GameEngine::ECS::EntityHandle plain = world->Create().GetHandle();
    const GameEngine::Editor::SceneViewToolStripEntry entry = GameEngine::Editor::MakeSplineToolStripEntry();
    ASSERT_TRUE(entry.ActivatesForSelection);
    ASSERT_TRUE(entry.FrameTarget);

    EXPECT_FALSE(entry.ActivatesForSelection(*world, plain, {plain}));
    EXPECT_TRUE(entry.ActivatesForSelection(*world, plain, {plain, fixture.SplineEntity}));

    WorldPosition target{};
    EXPECT_FALSE(entry.FrameTarget(*world, target));
    SelectKnot(*State, fixture.SplineEntity, 2);
    ASSERT_TRUE(entry.FrameTarget(*world, target));
    EXPECT_DOUBLE_EQ(target.X, fixture.Data->Points[2].Position.x);
}

// 300 km out the knot that Frame Selected centers on, and the transform tool's pivot, is the knot's exact
// position: the entity's position plus the knot, not a 32-bit world value.
TEST_F(SplineToolTests, TheFrameTargetOfAKnot300KmOutIsItsExactPosition)
{
    World* world = GetWorld();
    SplineFixture fixture = MakeSplineEntity(world, 4);
    const WorldPosition position{300000.012, 0.0, 300000.007};
    WorldTransform placed{};
    placed.Position = position;
    world->AddComponentImmediate(fixture.SplineEntity, placed);
    SelectKnot(*State, fixture.SplineEntity, 1);

    WorldPosition target{};
    ASSERT_TRUE(GameEngine::Editor::MakeSplineToolStripEntry().FrameTarget(*world, target));
    const Vector3 knot = fixture.Data->Points[1].Position;
    EXPECT_NEAR(target.X, position.X + knot.x, 1.0e-3);
    EXPECT_NEAR(target.Y, position.Y + knot.y, 1.0e-3);
    EXPECT_NEAR(target.Z, position.Z + knot.z, 1.0e-3);
}

// Two Shift+clicks from one sector and a third after the eye moves into the next sector: the points the tool
// holds stay at their hits, so a ray straight down at each hit, from the new sector, picks that point. The pick
// radius (kControlPointPickRadius, 1.5 m) bounds the check: it finds a point left one sector away, not a mm error.
TEST_F(SplineToolTests, ClickedPointsKeepTheirPlaceWhenTheEyeMovesIntoTheNextSector)
{
    World* world = GetWorld();
    const WorldPosition next = kFarAnchor + Vector3(1024.0f, 0.0f, 0.0f);
    const std::vector<WorldPosition> hits{{301000.012, 0.0, 300040.007},
                                          {301030.012, 0.0, 300040.007},
                                          {301015.012, 0.0, 300070.007}};
    const Vector3 down(0.0f, -1.0f, 0.0f);
    const Vector3 above(0.0f, 10.0f, 0.0f);
    SplineTool tool(*world);
    tool.OnActivated();
    for (std::size_t point = 0; point < hits.size(); ++point)
    {
        const WorldPosition& anchor = point < 2 ? kFarAnchor : next;
        ScenePointerEvent click = MakePointer(PointerPhase::Down, 100.0f, 100.0f, (hits[point] - anchor) + above, down,
                                              anchor);
        click.shift = true;
        tool.OnPointerEvent(click);
    }

    GameEngine::Editor::SceneTools::GizmoCollector collector;
    tool.GatherGizmos(collector);
    GameEngine::Editor::SceneTools::IGizmo* preview = nullptr;
    for (GameEngine::Editor::SceneTools::IGizmo* gizmo : collector.GetGizmos())
    {
        if (dynamic_cast<GameEngine::Editor::SceneTools::SplineGizmo*>(gizmo))
            preview = gizmo;
    }
    ASSERT_NE(preview, nullptr);
    for (std::size_t point = 0; point < hits.size(); ++point)
    {
        const ScenePointerEvent probe =
            MakePointer(PointerPhase::Move, 100.0f, 100.0f, (hits[point] - next) + above, down, next);
        const GameEngine::Editor::SceneTools::GizmoHitResult hit = preview->HitTest(probe);
        ASSERT_TRUE(hit.hit) << "no held point under point " << point;
        EXPECT_EQ(hit.info.handleId, point) << "the ray at point " << point << " picks another point";
    }
}

// A spline another feature owns as its shape (a mark-up region's outline) is left out of "show
// all controls": a road's edit never offers its knots, its own edit offers no road's, and a
// hidden owner's knots never show, while the selected region still offers its own.
TEST_F(SplineToolTests, AClaimedSplineOffersItsKnotsOnlyWhileSelectedAndShown)
{
    World* world = GetWorld();
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool showAllBefore = settings.GetShowAllControls();
    settings.SetShowAllControls(true);
    const SplineFixture road = MakeSplineEntity(world, 2); // knots at x = 0 and 4
    const SplineFixture region = MakeSplineEntity(world, 3, /*closed=*/true);
    for (std::size_t i = 0; i < region.Data->Points.size(); ++i)
        region.Data->Points[i].Position.x += 20.0f; // knots at x = 20, 24 and 28
    GameEngine::SplineECS::SplineService::TryGet()->RebuildCache(region.Handle);
    bool regionHidden = false;
    GameEngine::Editor::SetSplineOwnerQuery(
        [&](const GameEngine::ECS::World&, GameEngine::ECS::EntityHandle entity) {
            return GameEngine::Editor::SplineOwnerClaim{entity == region.SplineEntity,
                                                         entity == region.SplineEntity && regionHidden};
        });

    SplineTool tool(*world);
    GameEngine::ECS::EntityHandle selected = road.SplineEntity;
    tool.SetSelectionListQuery([&selected] { return std::vector<GameEngine::ECS::EntityHandle>{selected}; });
    // The entity whose knot the pointer hovers when aimed straight at the knot at `x`.
    const auto hoveredAt = [&](float x) {
        ScenePointerEvent move = MakePointer(PointerPhase::Move, 100.0f, 100.0f, Vector3(x, 10.0f, 10.0f),
                                             Vector3(0.0f, 0.0f, -1.0f));
        move.button = PointerButton::None;
        tool.OnPointerEvent(move);
        return State->Hover().Entity;
    };

    EXPECT_EQ(hoveredAt(4.0f), road.SplineEntity) << "positive control: the selected road's own knot";
    EXPECT_FALSE(hoveredAt(24.0f) == region.SplineEntity) << "a road edit offered the region's knot";
    selected = region.SplineEntity;
    EXPECT_EQ(hoveredAt(24.0f), region.SplineEntity) << "the selected region did not offer its own knot";
    EXPECT_FALSE(hoveredAt(4.0f) == road.SplineEntity) << "a region edit offered the road's knot";
    regionHidden = true;
    EXPECT_FALSE(hoveredAt(24.0f).IsValid()) << "a hidden region offered its knot";

    GameEngine::Editor::SetSplineOwnerQuery({});
    settings.SetShowAllControls(showAllBefore);
}

// A generated spline (a paving's approach piece) is its generator's: claimed and hidden with no owner query.
TEST_F(SplineToolTests, AGeneratedSplineIsClaimedAndHidden)
{
    World* world = GetWorld();
    const SplineFixture authored = MakeSplineEntity(world, 2);
    const SplineFixture generated = MakeSplineEntity(world, 2);
    world->AddComponentImmediate(generated.SplineEntity, GameEngine::Components::RuntimeOnlyEntity{});

    EXPECT_FALSE(GameEngine::Editor::QuerySplineOwner(*world, authored.SplineEntity).Claimed);
    const GameEngine::Editor::SplineOwnerClaim claim = GameEngine::Editor::QuerySplineOwner(*world, generated.SplineEntity);
    EXPECT_TRUE(claim.Claimed);
    EXPECT_TRUE(claim.Hidden);
}

// The spline gizmo draws knots by the same rule: while a region is selected, "show all controls"
// draws no road's knots (the vertices drawn match the setting off), while a selected road's edit
// draws the other road's (the positive control: the count sees knots).
TEST_F(SplineToolTests, AClaimedSplinesEditDrawsNoOtherSplinesKnots)
{
    World* world = GetWorld();
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool showAllBefore = settings.GetShowAllControls();
    const bool drapeBefore = settings.GetDrapeToSurface();
    settings.SetDrapeToSurface(false);
    const SplineFixture road = MakeSplineEntity(world, 2);    // knots at x = 0 and 4
    const SplineFixture otherRoad = MakeSplineEntity(world, 2);
    const SplineFixture region = MakeSplineEntity(world, 3, /*closed=*/true);
    // Creating a spline can move the service's spline storage: write through the handles.
    auto* splines = GameEngine::SplineECS::SplineService::TryGet();
    for (auto& point : splines->GetSplineData(otherRoad.Handle)->Points)
        point.Position.z += 20.0f;
    for (auto& point : splines->GetSplineData(region.Handle)->Points)
        point.Position.x += 20.0f;
    splines->RebuildCache(otherRoad.Handle);
    splines->RebuildCache(region.Handle);
    for (const GameEngine::ECS::EntityHandle entity : {road.SplineEntity, otherRoad.SplineEntity, region.SplineEntity})
        world->AddComponentImmediate(entity, WorldTransform{});
    GameEngine::Editor::SetSplineOwnerQuery([&](const GameEngine::ECS::World&, GameEngine::ECS::EntityHandle entity) {
        return GameEngine::Editor::SplineOwnerClaim{entity == region.SplineEntity, false};
    });

    constexpr GameEngine::Rendering::ViewId kView = 9081;
    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    GameEngine::ECS::EntityHandle selected = region.SplineEntity;
    gizmo.SetSelectionQuery([&selected] { return selected; });
    const auto drawnPoints = [&](bool showAll) {
        settings.SetShowAllControls(showAll);
        GameEngine::Editor::SceneTools::ResetGizmoLineGroups(kView);
        GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(kView);
        const Vector3 camera(10.0f, 40.0f, -40.0f);
        const WorldPosition eye = WorldPosition::FromVector3(camera);
        GameEngine::Editor::SceneTools::GizmoRenderContext context(kView, kView, GameEngine::Editor::TestStubs::MakeGizmoTestCamera(eye), &eye, nullptr, world);
        GameEngine::Scene::GetSceneTlas(*world).WaitCurrent(*world); // the overlay reads the tree that is ready
        gizmo.Render(context);
        return GameEngine::Editor::TestStubs::DrawnGizmoPoints(kView).size();
    };

    const std::size_t regionAlone = drawnPoints(false);
    EXPECT_EQ(drawnPoints(true), regionAlone) << "a region edit drew a road's knots";
    selected = road.SplineEntity;
    const std::size_t roadAlone = drawnPoints(false);
    EXPECT_GT(drawnPoints(true), roadAlone) << "positive control: a road edit draws the other road's knots";

    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(kView);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(kView);
    GameEngine::Editor::SetSplineOwnerQuery({});
    settings.SetShowAllControls(showAllBefore);
    settings.SetDrapeToSurface(drapeBefore);
}

// A stroke ending on a region's knot makes a spline of its own: the auto-connect never joins a
// region's outline (it skips closed splines), while the same stroke ending on a road's end joins it.
TEST_F(SplineToolTests, AStrokeEndingOnARegionsKnotNeverJoinsIt)
{
    World* world = GetWorld();
    auto* terrainService = GameEngine::TerrainECS::TerrainService::TryGet();
    ASSERT_NE(terrainService, nullptr);
    GameEngine::Terrain::TerrainConfig config{};
    config.HeightmapWidth = 9;
    config.HeightmapHeight = 9;
    config.WorldSizeX = 40.0f;
    config.WorldSizeZ = 40.0f;
    config.HeightScale = 1.0f;
    config.LODLevels = 1;
    config.PatchGridSize = 8;
    const auto terrainHandle = terrainService->CreateTerrain(config);
    ASSERT_NE(terrainHandle.Generation, 0u);
    Entity terrainEntity = world->Create();
    Terrain terrain{};
    terrain.SizeX = config.WorldSizeX;
    terrain.SizeZ = config.WorldSizeZ;
    terrain.HeightScale = config.HeightScale;
    terrain.TerrainDataHandle = terrainHandle.Index;
    terrain.TerrainDataGeneration = terrainHandle.Generation;
    terrainEntity.Set(terrain);
    terrainEntity.Set(WorldTransform{});
    world->ProcessCommands();

    // The defaults put the snap reach 0.75 m around an end seen from 10 m.
    ScopedSplineSnapSettings snapSettings("SplineStrokeRegionKnot");
    // Knots on the ground (y = 0): the region's first at x = 0, the road's last at x = 4 + 10.
    const SplineFixture region = MakeSplineEntity(world, 3, /*closed=*/true);
    const SplineFixture road = MakeSplineEntity(world, 2);
    // Creating a spline can move the service's spline storage: every read and write goes through
    // the handle, never a SplineData pointer taken before.
    auto* splines = GameEngine::SplineECS::SplineService::TryGet();
    for (auto& point : splines->GetSplineData(region.Handle)->Points)
        point.Position = Vector3(point.Position.x, 0.0f, point.Position.x * 0.5f - 8.0f);
    for (auto& point : splines->GetSplineData(road.Handle)->Points)
        point.Position = Vector3(point.Position.x + 10.0f, 0.0f, 0.0f);
    splines->RebuildCache(region.Handle);
    splines->RebuildCache(road.Handle);
    GameEngine::Editor::SetSplineOwnerQuery([&](const GameEngine::ECS::World&, GameEngine::ECS::EntityHandle entity) {
        return GameEngine::Editor::SplineOwnerClaim{entity == region.SplineEntity, false};
    });

    SplineTool tool(*world);
    // A brush stroke along z = `z` from x = -6 to `endX`, straight down onto the terrain.
    const auto stroke = [&tool](float z, float endX) {
        const auto pointer = [z](PointerPhase phase, float x) {
            return MakePointer(phase, 100.0f + x * 10.0f, 100.0f, Vector3(x, 10.0f, z), Vector3(0.0f, -1.0f, 0.0f));
        };
        tool.OnPointerEvent(pointer(PointerPhase::Down, -6.0f));
        tool.OnPointerEvent(pointer(PointerPhase::Move, (endX - 6.0f) * 0.5f));
        tool.OnPointerEvent(pointer(PointerPhase::Up, endX));
    };
    const auto knotsOf = [splines](const SplineFixture& fixture) -> std::size_t {
        const auto* data = splines->GetSplineData(fixture.Handle);
        return data ? data->Points.size() : 0u;
    };
    const auto splineCount = [world] {
        int count = 0;
        world->Query<GameEngine::ECS::Read<SplineComponent>>().Each(
            [&count](GameEngine::ECS::EntityHandle, const SplineComponent&) { ++count; });
        return count;
    };

    stroke(-8.0f, -0.5f); // ends 0.5 m from the region's knot at (0, 0, -8)
    EXPECT_EQ(knotsOf(region), 3u) << "the stroke joined the region's outline";
    EXPECT_EQ(splineCount(), 3) << "the stroke made no spline of its own";

    const std::size_t roadKnots = knotsOf(road);
    stroke(0.0f, 9.5f); // ends 0.5 m from the road's first knot at (10, 0, 0)
    EXPECT_GT(knotsOf(road), roadKnots) << "positive control: the stroke did not join the road";
    EXPECT_EQ(splineCount(), 3);

    GameEngine::Editor::SetSplineOwnerQuery({});
}

// Picking sizes a knot's hit radius with PickScreenScale and drawing sizes the
// marker with ComputeSplineScreenScale; from the same eye at the same distance
// the two must agree, or the pick area drifts from the drawn circle.
TEST(SplineScreenScaleTests, PickAndDrawScaleAgreeFromTheSameEye)
{
    const Vector3 camera(0.0f, 2.0f, -10.0f);
    const WorldPosition eye = WorldPosition::FromVector3(camera);
    GizmoRenderContext context(ViewId{31}, CameraId{31}, GameEngine::Editor::TestStubs::MakeGizmoTestCamera(eye), &eye);
    GizmoRay ray;
    ray.origin = camera;
    const Vector3 knot(1.0f, 0.0f, 3.0f);

    for (const bool smartDistance : {false, true})
    {
        const float drawScale =
            ComputeSplineScreenScale(context, context.ToDrawFrame(WorldPosition::FromVector3(knot)), true, smartDistance);
        EXPECT_NE(drawScale, 1.0f) << "smartDistance " << smartDistance;
        EXPECT_FLOAT_EQ(PickScreenScale(ray, knot, true, smartDistance), drawScale)
            << "smartDistance " << smartDistance;
    }
}

TEST(ColorUtilsTests, UnpackArgbReadsArgbChannelForChannel)
{
    const GameEngine::Color color = GameEngine::ColorUtils::UnpackArgb(0x80FF4000u);
    EXPECT_FLOAT_EQ(color.r, 1.0f);
    EXPECT_FLOAT_EQ(color.g, 64.0f / 255.0f);
    EXPECT_FLOAT_EQ(color.b, 0.0f);
    EXPECT_FLOAT_EQ(color.a, 128.0f / 255.0f);
}

} // namespace


TEST(SplineInteractionStateTests, CollidingHandlesKeepSelectionAndHoverInTheirWorld)
{
    World first;
    World second;
    const auto a = first.Create().GetHandle();
    const auto b = second.Create().GetHandle();
    ASSERT_EQ(a, b);
    const auto stateA = AcquireSplineInteractionState(first);
    const auto stateB = AcquireSplineInteractionState(second);
    stateA->Selection().Entity = a;
    stateA->Selection().PointIndex = 3;
    stateA->Hover().Entity = a;
    stateA->Hover().PointIndex = 2;
    EXPECT_FALSE(stateB->Selection().Entity.IsValid());
    EXPECT_FALSE(stateB->Hover().Entity.IsValid());
    stateB->Selection().Entity = b;
    stateB->Selection().PointIndex = 7;
    EXPECT_EQ(stateA->Selection().PointIndex, 3);
    EXPECT_EQ(AcquireSplineInteractionState(first), stateA);
    first.Clear();
    EXPECT_FALSE(stateA->Selection().Entity.IsValid());
    EXPECT_FALSE(stateA->Hover().Entity.IsValid());
    EXPECT_EQ(stateB->Selection().PointIndex, 7);
}

TEST_F(SplineToolTests, TwoDimensionalBrushDrawsInXYWithoutGroundHit)
{
    ScopedSplineStickToMeshSetting stickToMesh(false);
    SplineTool tool(*GetWorld());
    for (const auto phase : {PointerPhase::Down, PointerPhase::Move, PointerPhase::Up})
    {
        const float x = phase == PointerPhase::Down ? -2.0f : phase == PointerPhase::Move ? 0.0f : 2.0f;
        auto event = MakePointer(phase, 100.0f + x * 20.0f, 100.0f, {x, 3.0f, -10.0f}, {0, 0, 1});
        event.IsEditor2D = true;
        event.OrthoHeight = 10.0f;
        event.TanHalfFovY = 0.0f;
        tool.OnPointerEvent(event);
    }
    auto* service = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(service, nullptr);
    size_t count = 0;
    GetWorld()->Query<GameEngine::ECS::Read<SplineComponent>, GameEngine::ECS::Read<Transform>>()
        .Each([&](const SplineComponent& reference, const Transform& transform)
        {
            ++count;
            const auto* spline = service->GetSplineData({reference.SplineDataIndex, reference.SplineDataGeneration});
            ASSERT_NE(spline, nullptr);
            ASSERT_GE(spline->Points.size(), 2u);
            for (const auto& point : spline->Points)
            {
                EXPECT_NEAR(point.Position.y + transform.GetPosition().Y, 3.0, 0.001);
                EXPECT_NEAR(point.Position.z + transform.GetPosition().Z, 0.0, 0.001);
            }
        });
    EXPECT_EQ(count, 1u);
}

TEST_F(SplineToolTests, TwoDimensionalBrushDrawsInTheTiltedPlaneOfTheSelection)
{
    ScopedSplineStickToMeshSetting stickToMesh(false);
    const Vector3 ownerPosition(1.0f, 2.0f, 5.0f);
    const Quaternion ownerRotation = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.5f);
    WorldTransform ownerWorld{};
    const Transform ownerPose =
        Transform::FromTRS(WorldPosition::FromVector3(ownerPosition), ownerRotation, Vector3(1.0f, 1.0f, 1.0f));
    ownerWorld.Position = ownerPose.Position;
    ownerWorld.Basis = ownerPose.Basis;
    const GameEngine::ECS::EntityHandle owner = GetWorld()->CreateEntity();
    GetWorld()->AddComponentImmediate(owner, ownerWorld);

    SplineTool tool(*GetWorld());
    tool.SetSelectionQuery([owner] { return owner; });
    for (const auto phase : {PointerPhase::Down, PointerPhase::Move, PointerPhase::Up})
    {
        const float x = phase == PointerPhase::Down ? -2.0f : phase == PointerPhase::Move ? 0.0f : 2.0f;
        auto event = MakePointer(phase, 100.0f + x * 20.0f, 100.0f, {x, 3.0f, -10.0f}, {0, 0, 1});
        event.IsEditor2D = true;
        event.OrthoHeight = 10.0f;
        event.TanHalfFovY = 0.0f;
        tool.OnPointerEvent(event);
    }

    // Every world point lies in the selected entity's local XY plane.
    const Vector3 ownerNormal = ownerRotation.Rotate(Vector3(0.0f, 0.0f, 1.0f));
    auto* service = GameEngine::SplineECS::SplineService::TryGet();
    ASSERT_NE(service, nullptr);
    size_t count = 0;
    GetWorld()->Query<GameEngine::ECS::Read<SplineComponent>, GameEngine::ECS::Read<Transform>>()
        .Each([&](const SplineComponent& reference, const Transform& transform)
        {
            ++count;
            const auto* spline = service->GetSplineData({reference.SplineDataIndex, reference.SplineDataGeneration});
            ASSERT_NE(spline, nullptr);
            ASSERT_GE(spline->Points.size(), 2u);
            for (const auto& point : spline->Points)
            {
                const Vector3 world = point.Position + (transform.GetPosition() - WorldPosition{});
                EXPECT_NEAR(Vector3::Dot(world - ownerPosition, ownerNormal), 0.0f, 0.001f);
                EXPECT_NEAR(world.y, 3.0f, 0.001f);
            }
        });
    EXPECT_EQ(count, 1u);
}

// The lowest world y of every point the gizmo draws in one frame.
float LowestDrawnGizmoY(GameEngine::Editor::SceneTools::SplineSceneGizmo& gizmo, World* world, ViewId view, bool is2D)
{
    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(view);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(view);
    const Vector3 camera(2.0f, 10.0f, -40.0f);
    const WorldPosition eye = WorldPosition::FromVector3(camera);
    GameEngine::Editor::SceneTools::GizmoRenderContext context(view, view, GameEngine::Editor::TestStubs::MakeGizmoTestCamera(eye), &eye, nullptr, world);
    context.SetEditor2DMode(is2D);
    GameEngine::Scene::GetSceneTlas(*world).WaitCurrent(*world); // the overlay reads the tree that is ready
    gizmo.Render(context);
    float lowest = std::numeric_limits<float>::max();
    for (const auto& point : GameEngine::Editor::TestStubs::DrawnGizmoPoints(view))
        lowest = std::min(lowest, point.Position.y);
    return lowest;
}

// The points drawn in `color`.
std::vector<Vector3> DrawnPointsOfColor(ViewId view, const GameEngine::Color& color)
{
    std::vector<Vector3> points;
    for (const auto& point : GameEngine::Editor::TestStubs::DrawnGizmoPoints(view))
        if (point.DrawnColor == color)
            points.push_back(point.Position);
    return points;
}

// A 2D view shows a spline at its authored height: nothing draped on the ground draws there.
TEST_F(SplineToolTests, TwoDimensionalViewDrawsTheSplineWithoutTheGroundDrape)
{
    World* world = GetWorld();
    CreateFlatTerrain(world, 40.0f);
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool drapeBefore = settings.GetDrapeToSurface();
    settings.SetDrapeToSurface(true);
    const bool envelopeBefore = settings.GetShowWidthEnvelope();
    settings.SetShowWidthEnvelope(true);
    const SplineFixture spline = MakeSplineEntity(world, 2); // knots at y = 10
    world->AddComponentImmediate(spline.SplineEntity, WorldTransform{});

    constexpr ViewId kView = 9082;
    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    gizmo.SetSelectionQuery([&spline] { return spline.SplineEntity; });

    EXPECT_LT(LowestDrawnGizmoY(gizmo, world, kView, false), 1.0f)
        << "positive control: the 3D view drapes the spline onto the terrain";
    EXPECT_GT(LowestDrawnGizmoY(gizmo, world, kView, true), 5.0f) << "the 2D view drew the ground drape";

    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(kView);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(kView);
    settings.SetDrapeToSurface(drapeBefore);
    settings.SetShowWidthEnvelope(envelopeBefore);
}

// A draped line that lies in the view draws, also when the knots it belongs to stand above the view.
TEST_F(SplineToolTests, ADrapedLineInTheViewDrawsWithItsKnotsAboveTheView)
{
    World* world = GetWorld();
    CreateFlatTerrain(world, 40.0f);
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool drapeBefore = settings.GetDrapeToSurface();
    settings.SetDrapeToSurface(true);
    const SplineFixture spline = MakeSplineEntity(world, 2); // knots at y = 10
    world->AddComponentImmediate(spline.SplineEntity, WorldTransform{});

    constexpr ViewId kView = 9084;
    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    // 5 m from the spline, the view reaches from 4 m under the eye to 6 m over the ground.
    const WorldPosition eye{2.0, 1.0, -5.0};
    GameEngine::Editor::TestStubs::ResetDrawnGizmos(kView);
    GizmoRenderContext context(kView, kView,
                               GameEngine::Editor::TestStubs::MakeGizmoTestView(eye, Vector3(0.0f, 0.0f, 1.0f)), &eye,
                               nullptr, world);
    ASSERT_FALSE(context.IsInView(context.ToDrawFrame(WorldPosition{0.0, 10.0, 0.0}), 0.5f)) << "precondition";
    GameEngine::Scene::GetSceneTlas(*world).WaitCurrent(*world); // the overlay reads the tree that is ready
    gizmo.Render(context);
    const std::vector<Vector3> line =
        DrawnPointsOfColor(kView, GameEngine::ColorUtils::UnpackArgb(settings.GetSplineColor()));
    ASSERT_FALSE(line.empty()) << "the draped line did not draw";
    EXPECT_LT(line.front().y, 1.0f);

    GameEngine::Editor::TestStubs::ResetDrawnGizmos(kView);
    settings.SetDrapeToSurface(drapeBefore);
}

// One Scene View frame of the spline gizmo seen from `eye`: the view's gizmo groups reset, then one Render.
void RenderSplineGizmoFrame(GameEngine::Editor::SceneTools::SplineSceneGizmo& gizmo, World* world, ViewId view,
                            const WorldPosition& eye = WorldPosition{4.0, 20.0, -30.0})
{
    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(view);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(view);
    GameEngine::Editor::SceneTools::GizmoRenderContext context(view, view, GameEngine::Editor::TestStubs::MakeGizmoTestCamera(eye), &eye, nullptr, world);
    GameEngine::Scene::GetSceneTlas(*world).WaitCurrent(*world); // the overlay reads the tree that is ready
    gizmo.Render(context);
}

// The xyz of every point the view draws, in the order its gizmos recorded them.
std::vector<float> DrawnGizmoStreams(ViewId view)
{
    std::vector<float> streams;
    for (const auto& point : GameEngine::Editor::TestStubs::DrawnGizmoPoints(view))
        streams.insert(streams.end(), {point.Position.x, point.Position.y, point.Position.z});
    return streams;
}

// A box mesh of `size` meters centered at `center`, in the scene TLAS when the call returns.
GameEngine::ECS::EntityHandle AddBoxMesh(World* world, const WorldPosition& center, const Vector3& size)
{
    Entity mesh = world->Create();
    GameEngine::Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
    mesh.Set(renderer);
    GameEngine::Components::LocalBounds bounds{};
    bounds.Box.halfExtents = {0.5f, 0.5f, 0.5f};
    mesh.Set(bounds);
    WorldTransform transform{};
    transform.Basis[0].x = size.x;
    transform.Basis[1].y = size.y;
    transform.Basis[2].z = size.z;
    transform.Position = center;
    transform.Version = 1u;
    mesh.Set(transform);
    world->ProcessCommands();
    GameEngine::Scene::GetSceneTlas(*world).WaitCurrent(*world);
    return mesh.GetHandle();
}

// A 2 m cube on the ground at (x, 0), in the scene TLAS when the call returns.
void AddCubeOnTheGround(World* world, float x)
{
    AddBoxMesh(world, WorldPosition{x, 1.0, 0.0}, Vector3(2.0f, 2.0f, 2.0f));
}

// A Scene View that shows the same splines again allocates nothing: the gizmo's batches and the
// view's vertex streams keep their capacity from the frame before. The test covers each knot shape,
// the draped passive lines, the selected spline's width band and its Bezier handles.
TEST_F(SplineToolTests, ASteadySplineGizmoFrameAllocatesNothingAfterWarmup)
{
    World* world = GetWorld();
    CreateFlatTerrain(world, 40.0f);
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool drapeBefore = settings.GetDrapeToSurface();
    const bool envelopeBefore = settings.GetShowWidthEnvelope();
    const bool showAllBefore = settings.GetShowAllControls();
    const GameEngine::Editor::SplineControlRenderShape shapeBefore = settings.GetControlRenderShape();
    settings.SetDrapeToSurface(true);
    settings.SetShowWidthEnvelope(true);
    const SplineFixture selected = MakeSplineEntity(world, 4);
    const SplineFixture bezier = MakeSplineEntity(world, 3);
    const SplineFixture linear = MakeSplineEntity(world, 3);
    // Creating a spline can move the service's spline storage: write through the handles.
    auto* splines = GameEngine::SplineECS::SplineService::TryGet();
    struct Placement
    {
        SplineFixture Fixture;
        float Z = 0.0f;
        GameEngine::Spline::SplineType Type = GameEngine::Spline::SplineType::Linear;
    };
    const Placement placements[] = {{selected, 0.0f, GameEngine::Spline::SplineType::CubicBezier},
                                    {bezier, 3.0f, GameEngine::Spline::SplineType::CubicBezier},
                                    {linear, 6.0f, GameEngine::Spline::SplineType::Linear}};
    for (const Placement& placement : placements)
    {
        GameEngine::Spline::SplineData* data = splines->GetSplineData(placement.Fixture.Handle);
        data->Type = placement.Type;
        for (auto& point : data->Points)
            point.Position.z += placement.Z;
        splines->RebuildCache(placement.Fixture.Handle);
        world->AddComponentImmediate(placement.Fixture.SplineEntity, WorldTransform{});
    }

    constexpr ViewId kView = 9083;
    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    gizmo.SetSelectionQuery([&selected] { return selected.SplineEntity; });
    using GameEngine::Editor::SplineControlRenderShape;
    for (const bool showAll : {false, true})
    {
        for (const SplineControlRenderShape shape :
             {SplineControlRenderShape::Ring, SplineControlRenderShape::Sphere, SplineControlRenderShape::Cube})
        {
            settings.SetShowAllControls(showAll);
            settings.SetControlRenderShape(shape);
            // Two warmup frames: the second frame of a new world still builds state once.
            RenderSplineGizmoFrame(gizmo, world, kView);
            RenderSplineGizmoFrame(gizmo, world, kView);
            const std::vector<float> warmup = DrawnGizmoStreams(kView);
            std::uint64_t allocations = 0;
            {
                GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
                RenderSplineGizmoFrame(gizmo, world, kView);
                allocations = scope.Count();
            }
            EXPECT_EQ(allocations, 0u) << "show all " << showAll << ", shape " << static_cast<int>(shape);
            EXPECT_FALSE(warmup.empty()) << "positive control: the gizmo drew the splines";
            EXPECT_EQ(DrawnGizmoStreams(kView), warmup) << "the second frame drew other geometry";
        }
    }

    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(kView);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(kView);
    settings.SetShowAllControls(showAllBefore);
    settings.SetControlRenderShape(shapeBefore);
    settings.SetDrapeToSurface(drapeBefore);
    settings.SetShowWidthEnvelope(envelopeBefore);
}

// The drape lands on meshes too. A mesh that arrives under a spline after its first drape is
// on the drape the next frame, as a gizmo that drapes the spline for the first time draws it.
TEST_F(SplineToolTests, TheDrapeRidesAMeshThatArrivesUnderTheSplineAfterTheFirstDrape)
{
    World* world = GetWorld();
    CreateFlatTerrain(world, 40.0f);
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool drapeBefore = settings.GetDrapeToSurface();
    settings.SetDrapeToSurface(true);
    const SplineFixture spline = MakeSplineEntity(world, 2); // knots at x = 0 and 4, y = 10
    world->AddComponentImmediate(spline.SplineEntity, WorldTransform{});

    constexpr ViewId kView = 9084;
    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    RenderSplineGizmoFrame(gizmo, world, kView);
    const std::vector<float> beforeTheMesh = DrawnGizmoStreams(kView);

    // A 2 m cube on the ground under the middle of the spline.
    AddCubeOnTheGround(world, 2.0f);

    RenderSplineGizmoFrame(gizmo, world, kView);
    const std::vector<float> afterTheMesh = DrawnGizmoStreams(kView);
    GameEngine::Editor::SceneTools::SplineSceneGizmo firstDrape(*world, &GameEngine::TestUtils::StoppedClock);
    RenderSplineGizmoFrame(firstDrape, world, kView);
    const std::vector<float> drapedWithTheMesh = DrawnGizmoStreams(kView);
    EXPECT_NE(drapedWithTheMesh, beforeTheMesh) << "positive control: the drape does not reach the mesh";
    EXPECT_EQ(afterTheMesh, drapedWithTheMesh) << "the drape kept the ground it measured before the mesh arrived";

    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(kView);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(kView);
    settings.SetDrapeToSurface(drapeBefore);
}

// A steady frame reads none of the meshes under the draped splines. A change in the scene makes
// each draped spline read them once, and a moved spline reads them once for itself.
TEST_F(SplineToolTests, TheDrapeReadsTheMeshesUnderASplineOnlyWhenTheSceneOrTheSplineChanges)
{
    constexpr int kSteadyFrames = 8;
    World* world = GetWorld();
    CreateFlatTerrain(world, 40.0f);
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool drapeBefore = settings.GetDrapeToSurface();
    settings.SetDrapeToSurface(true);
    const SplineFixture still = MakeSplineEntity(world, 2);
    const SplineFixture moved = MakeSplineEntity(world, 2);
    world->AddComponentImmediate(still.SplineEntity, WorldTransform{});
    world->AddComponentImmediate(moved.SplineEntity, WorldTransform{});

    constexpr ViewId kView = 9085;
    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    RenderSplineGizmoFrame(gizmo, world, kView);
    RenderSplineGizmoFrame(gizmo, world, kView);
    const uint64_t warm = gizmo.GetSceneDigestRefreshCountForTesting();
    EXPECT_EQ(warm, 2u) << "the first frames did not read the meshes once per draped spline";
    for (int frame = 0; frame < kSteadyFrames; ++frame)
        RenderSplineGizmoFrame(gizmo, world, kView);
    EXPECT_EQ(gizmo.GetSceneDigestRefreshCountForTesting(), warm) << "a steady frame read the meshes again";

    AddCubeOnTheGround(world, 2.0f);
    RenderSplineGizmoFrame(gizmo, world, kView);
    RenderSplineGizmoFrame(gizmo, world, kView);
    EXPECT_EQ(gizmo.GetSceneDigestRefreshCountForTesting(), warm + 2u)
        << "a mesh that arrived was not read once per draped spline";

    auto* transform = world->GetComponentForWrite<WorldTransform>(moved.SplineEntity);
    transform->Position.X = 1.0;
    ++transform->Version;
    RenderSplineGizmoFrame(gizmo, world, kView);
    RenderSplineGizmoFrame(gizmo, world, kView);
    EXPECT_EQ(gizmo.GetSceneDigestRefreshCountForTesting(), warm + 3u)
        << "the moved spline did not read the meshes under it once";

    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(kView);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(kView);
    settings.SetDrapeToSurface(drapeBefore);
}

// Places the root entity `entity` at `position`: its Transform and its WorldTransform, with a new transform version.
void PlaceRoot(World* world, GameEngine::ECS::EntityHandle entity, const WorldPosition& position)
{
    world->GetComponentForWrite<Transform>(entity)->Position = position;
    WorldTransform placed{};
    if (const WorldTransform* current = world->GetComponent<WorldTransform>(entity))
        placed = *current;
    placed.Position = position;
    ++placed.Version;
    world->AddComponentImmediate(entity, placed);
}

// The mean of the points drawn in `color`; NaN when there are none.
Vector3 DrawnCentroid(ViewId view, const GameEngine::Color& color)
{
    Vector3 sum(0.0f, 0.0f, 0.0f);
    std::size_t count = 0;
    for (const auto& point : GameEngine::Editor::TestStubs::DrawnGizmoPoints(view))
    {
        if (point.DrawnColor != color)
            continue;
        sum = sum + point.Position;
        ++count;
    }
    const float nan = std::numeric_limits<float>::quiet_NaN();
    return count == 0u ? Vector3(nan, nan, nan) : sum * (1.0f / static_cast<float>(count));
}

// 300 km out a 32-bit world value steps by 31.25 mm, and the gizmo draws each spline in the frame of its anchor.
// A selected road's knots and handles and a selected region's knots draw where they draw at the origin, with the
// splines and the eye moved by whole sectors, and the selected knot stands on its knot within 0.1 mm.
TEST_F(SplineToolTests, SelectedSplinesFarFromTheOriginDrawTheirHandlesOnTheirKnots)
{
    World* world = GetWorld();
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool drapeBefore = settings.GetDrapeToSurface();
    settings.SetDrapeToSurface(false);
    const SplineFixture road = MakeSplineEntity(world, 3); // knots at x = 0, 4 and 8, y = 10
    const SplineFixture region = MakeSplineEntity(world, 3, /*closed=*/true);
    auto* splines = GameEngine::SplineECS::SplineService::TryGet();
    splines->GetSplineData(road.Handle)->Type = GameEngine::Spline::SplineType::CubicBezier;
    splines->RebuildCache(road.Handle);
    GameEngine::Editor::SetSplineOwnerQuery([&](const GameEngine::ECS::World&, GameEngine::ECS::EntityHandle entity) {
        return GameEngine::Editor::SplineOwnerClaim{entity == region.SplineEntity, false};
    });
    SelectKnot(*State, road.SplineEntity, 1);

    constexpr ViewId kView = 9086;
    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    gizmo.SetIsEntitySelectedQuery([&](GameEngine::ECS::EntityHandle entity) {
        return entity == road.SplineEntity || entity == region.SplineEntity;
    });
    const Vector3 roadOffset(12.012f, 0.0f, 7.007f);
    const Vector3 regionOffset(-20.009f, 0.0f, 30.013f);
    const Vector3 eyeOffset(4.0f, 20.0f, -30.0f);
    const GameEngine::Color selectedColor = GameEngine::ColorUtils::UnpackArgb(settings.GetKnotSelectedColor());

    PlaceRoot(world, road.SplineEntity, WorldPosition{} + roadOffset);
    PlaceRoot(world, region.SplineEntity, WorldPosition{} + regionOffset);
    RenderSplineGizmoFrame(gizmo, world, kView, WorldPosition{} + eyeOffset);
    const std::vector<float> nearStreams = DrawnGizmoStreams(kView);

    PlaceRoot(world, road.SplineEntity, kFarAnchor + roadOffset);
    PlaceRoot(world, region.SplineEntity, kFarAnchor + regionOffset);
    RenderSplineGizmoFrame(gizmo, world, kView, kFarAnchor + eyeOffset);
    const std::vector<float> farStreams = DrawnGizmoStreams(kView);
    // The eye's sector origin is kFarAnchor: drawn vertices are meters from it.
    const Vector3 knot = (kFarAnchor + roadOffset + Vector3(4.0f, 10.0f, 0.0f)) - kFarAnchor;
    const Vector3 drawnKnot = DrawnCentroid(kView, selectedColor);

    ASSERT_FALSE(nearStreams.empty()) << "positive control: the gizmo drew the splines";
    ASSERT_EQ(farStreams.size(), nearStreams.size());
    float largest = 0.0f;
    for (std::size_t i = 0; i < nearStreams.size(); ++i)
        largest = std::max(largest, std::abs(farStreams[i] - nearStreams[i]));
    EXPECT_LE(largest, 1.0e-4f) << "a far vertex stands off its place at the origin";
    EXPECT_NEAR(drawnKnot.x, knot.x, 1.0e-4f);
    EXPECT_NEAR(drawnKnot.y, knot.y, 1.0e-4f);
    EXPECT_NEAR(drawnKnot.z, knot.z, 1.0e-4f);

    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(kView);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(kView);
    GameEngine::Editor::SetSplineOwnerQuery({});
    settings.SetDrapeToSurface(drapeBefore);
}

// The drape of a spline 300 km out stands on its knots within 0.1 mm, and its cache keys take the anchor: a move
// of 10 mm drapes the line again 10 mm over, and a move by one sector, which leaves every frame value the same,
// drapes it again on the ground there.
TEST_F(SplineToolTests, AFarDrapeFollowsItsSplineAndItsAnchor)
{
    World* world = GetWorld();
    CreateFlatTerrain(world, 40.0f, kFarAnchor);
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool drapeBefore = settings.GetDrapeToSurface();
    const bool showAllBefore = settings.GetShowAllControls();
    settings.SetDrapeToSurface(true);
    // Only the draped line draws: no knot of an unselected spline.
    settings.SetShowAllControls(false);
    const SplineFixture spline = MakeSplineEntity(world, 2); // knots at x = 0 and 4, y = 10
    world->AddComponentImmediate(spline.SplineEntity, WorldTransform{});

    constexpr ViewId kView = 9087;
    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    const Vector3 offset(0.012f, 0.0f, 0.007f);
    const WorldPosition eye = kFarAnchor + Vector3(4.0f, 20.0f, -30.0f);
    const Vector3 knot(0.0f, 10.0f, 0.0f);

    PlaceRoot(world, spline.SplineEntity, kFarAnchor + offset);
    RenderSplineGizmoFrame(gizmo, world, kView, eye);
    const std::vector<float> placed = DrawnGizmoStreams(kView);
    ASSERT_GE(placed.size(), 3u);
    const Vector3 first = (kFarAnchor + offset + knot) - kFarAnchor;
    EXPECT_NEAR(placed[0], first.x, 1.0e-4f);
    EXPECT_NEAR(placed[2], first.z, 1.0e-4f);
    EXPECT_LT(placed[1], 1.0f) << "positive control: the line drapes on the far terrain";

    PlaceRoot(world, spline.SplineEntity, kFarAnchor + offset + Vector3(0.010f, 0.0f, 0.0f));
    RenderSplineGizmoFrame(gizmo, world, kView, eye);
    const std::vector<float> nudged = DrawnGizmoStreams(kView);
    ASSERT_GE(nudged.size(), 3u);
    EXPECT_NEAR(nudged[0] - placed[0], 0.010f, 1.0e-4f) << "a 10 mm move did not move the drape";

    // One sector over there is no ground: the line keeps its authored height.
    const WorldPosition nextSector = kFarAnchor + Vector3(1024.0f, 0.0f, 0.0f);
    PlaceRoot(world, spline.SplineEntity, nextSector + offset + Vector3(0.010f, 0.0f, 0.0f));
    RenderSplineGizmoFrame(gizmo, world, kView, nextSector + Vector3(4.0f, 20.0f, -30.0f));
    const std::vector<float> moved = DrawnGizmoStreams(kView);
    ASSERT_GE(moved.size(), 3u);
    EXPECT_NEAR(moved[0], nudged[0], 1.0e-4f);
    EXPECT_NEAR(moved[1], knot.y, 1.0e-3f) << "the drape kept the ground of the sector it left";

    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(kView);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(kView);
    settings.SetShowAllControls(showAllBefore);
    settings.SetDrapeToSurface(drapeBefore);
}

// The gizmo draws a knot stem in the spline color at this fraction of its alpha (kKnotStemAlphaScale).
constexpr float kKnotStemAlphaScale = 0.5f;

// A selected draped spline 300 km out joins each knot to the ground under it: the lower end of each knot stem is
// at the far terrain plus the drape's lift, within 1 mm.
TEST_F(SplineToolTests, TheKnotStemsOfASelectedDrapedSpline300KmOutEndOnTheGround)
{
    World* world = GetWorld();
    CreateFlatTerrain(world, 40.0f, kFarAnchor);
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool drapeBefore = settings.GetDrapeToSurface();
    const bool envelopeBefore = settings.GetShowWidthEnvelope();
    settings.SetDrapeToSurface(true);
    settings.SetShowWidthEnvelope(false);
    const SplineFixture spline = MakeSplineEntity(world, 2); // knots at x = 0 and 4, y = 10
    world->AddComponentImmediate(spline.SplineEntity, WorldTransform{});
    PlaceRoot(world, spline.SplineEntity, kFarAnchor + Vector3(0.012f, 0.0f, 0.007f));

    constexpr ViewId kView = 9088;
    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    gizmo.SetSelectionQuery([&spline] { return spline.SplineEntity; });
    RenderSplineGizmoFrame(gizmo, world, kView, kFarAnchor + Vector3(4.0f, 20.0f, -30.0f));

    // The stems draw in meters from the eye's sector origin kFarAnchor.
    const GameEngine::Color splineColor = GameEngine::ColorUtils::UnpackArgb(settings.GetSplineColor());
    const GameEngine::Color stemColor(splineColor.r, splineColor.g, splineColor.b, splineColor.a * kKnotStemAlphaScale);
    const std::vector<Vector3> stems = DrawnPointsOfColor(kView, stemColor);
    const float ground = GameEngine::Editor::SceneTools::kDrapeSurfaceLiftMetres;
    std::size_t lowerEnds = 0;
    for (const Vector3& vertex : stems)
    {
        if (vertex.y > 5.0f)
            continue;
        ++lowerEnds;
        EXPECT_NEAR(vertex.y, ground, 1.0e-3f) << "a knot stem ends off the far ground";
    }
    EXPECT_EQ(lowerEnds * 2u, stems.size()) << "a stem vertex is neither at its knot nor at the ground";
    EXPECT_GE(lowerEnds, 2u) << "a knot of the selected spline drew no stem to the ground";

    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(kView);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(kView);
    settings.SetShowWidthEnvelope(envelopeBefore);
    settings.SetDrapeToSurface(drapeBefore);
}

// Above 16 km a frame anchor has a height. The drape gives the ground's height in meters from that anchor:
// ground 3.5 m over the anchor drapes to 3.5, not to its world height and not to that height less the anchor twice.
TEST_F(SplineToolTests, ADrapeUnderAnAnchorWithAHeightGivesTheGroundInItsFrame)
{
    World* world = GetWorld();
    const WorldPosition anchor = (kFarAnchor + Vector3(0.0f, 20490.0f, 0.0f)).FrameAnchor();
    ASSERT_EQ(anchor.Y, 20480.0) << "precondition: the anchor has a height";
    CreateFlatTerrain(world, 40.0f, anchor + Vector3(0.0f, 3.5f, 0.0f));
    float frameY = 0.0f;
    ASSERT_TRUE(GameEngine::Editor::SceneTools::DrapeRayDown(*world, anchor, Vector3(1.0f, 10.0f, 1.0f), frameY,
                                                             nullptr, GameEngine::Components::SplineConformTarget::Scene));
    EXPECT_NEAR(frameY, 3.5f, 1.0e-3f);
}

// The height of the first vertex the view draws at (knotX, 0) in its frame; NaN when none draws there.
float DrawnHeightAtKnot(ViewId view, float knotX)
{
    const std::vector<float> streams = DrawnGizmoStreams(view);
    for (std::size_t i = 0; i + 2 < streams.size(); i += 3)
        if (std::abs(streams[i] - knotX) < 1.0e-3f && std::abs(streams[i + 2]) < 1.0e-3f)
            return streams[i + 1];
    return std::numeric_limits<float>::quiet_NaN();
}

// A draped spline with no width, as a mark-up path draws, whose first knot stands `knotX` meters along X from the
// sector origin `sector`, over a box `propWidth` meters wide and 2 m tall under that knot. Returns the drawn
// height at the knot before and after the box rises 1 m.
std::pair<float, float> DrapeOverABoxThatRises(World* world, const WorldPosition& sector, float knotX,
                                               float propWidth, ViewId view)
{
    const SplineFixture spline = MakeSplineEntity(world, 2); // knots at x = 0 and 4, y = 10
    // With no width the run's bounds end at the end knots.
    spline.Data->SetPointRadius(0, 0.0f);
    spline.Data->SetPointRadius(1, 0.0f);
    GameEngine::SplineECS::SplineService::TryGet()->RebuildCache(spline.Handle);
    world->AddComponentImmediate(spline.SplineEntity, WorldTransform{});
    PlaceRoot(world, spline.SplineEntity, sector + Vector3(knotX, 0.0f, 0.0f));
    const GameEngine::ECS::EntityHandle box =
        AddBoxMesh(world, sector + Vector3(knotX, 1.0f, 0.0f), Vector3(propWidth, 2.0f, 2.0f));

    GameEngine::Editor::SceneTools::SplineSceneGizmo gizmo(*world, &GameEngine::TestUtils::StoppedClock);
    const WorldPosition eye = sector + Vector3(4.0f, 20.0f, -30.0f);
    RenderSplineGizmoFrame(gizmo, world, view, eye);
    const float before = DrawnHeightAtKnot(view, knotX);

    auto* transform = world->GetComponentForWrite<WorldTransform>(box);
    transform->Position.Y += 1.0;
    ++transform->Version;
    GameEngine::Scene::GetSceneTlas(*world).WaitCurrent(*world);
    RenderSplineGizmoFrame(gizmo, world, view, eye);
    RenderSplineGizmoFrame(gizmo, world, view, eye);
    const float after = DrawnHeightAtKnot(view, knotX);

    GameEngine::Editor::SceneTools::ResetGizmoLineGroups(view);
    GameEngine::Editor::SceneTools::ResetGizmoTriangleGroups(view);
    return {before, after};
}

// A pointer move with no button casts no ray onto the scene: nothing reads where it lands. A stroke casts one for
// each move, and takes the tree that is ready: while the tree's work runs the move gives no sample, and the work is
// not taken over.
TEST_F(SplineToolTests, AMoveCastsARayOnlyInAStrokeAndDoesNotWaitForTheSceneTree)
{
    World* world = GetWorld();
    auto* jobSystem = world->GetJobSystem();
    JobSystem::WorkStealingThreadPool pool(1);
    world->SetJobSystem(&pool);
    CreateFlatTerrain(world, 40.0f);
    const auto box = AddBoxMesh(world, WorldPosition{100.0, 0.0, 100.0}, Vector3(1.0f, 1.0f, 1.0f));
    const GameEngine::Scene::SceneTlas& tlas = GameEngine::Scene::GetSceneTlas(*world);
    SplineTool tool(*world);
    const auto pointer = [](PointerPhase phase, float x, PointerButton button)
    {
        ScenePointerEvent event = MakePointer(phase, 100.0f + 10.0f * x, 100.0f, Vector3(x, 10.0f, 0.0f), Vector3(0.0f, -1.0f, 0.0f));
        event.button = button;
        return event;
    };

    const uint64_t before = tlas.GetRequestCountForTesting();
    tool.OnPointerEvent(pointer(PointerPhase::Move, 0.0f, PointerButton::None));
    tool.OnPointerEvent(pointer(PointerPhase::Move, 1.0f, PointerButton::None));
    EXPECT_EQ(tlas.GetRequestCountForTesting(), before) << "a move with no button asked for the tree";

    tool.OnPointerEvent(pointer(PointerPhase::Down, 0.0f, PointerButton::Left));
    EXPECT_GT(tlas.GetRequestCountForTesting(), before) << "positive control: a press casts a ray";
    {
        GameEngine::TestUtils::WorkerBlocker blocker(pool);
        auto* transform = world->GetComponentForWrite<WorldTransform>(box);
        transform->Position.Y += 1.0;
        ++transform->Version;
        tool.OnPointerEvent(pointer(PointerPhase::Move, 1.0f, PointerButton::Left)); // asks for the tree of the moved box
        tool.OnPointerEvent(pointer(PointerPhase::Move, 2.0f, PointerButton::Left));
        EXPECT_TRUE(tlas.IsWorkInFlightForTesting()) << "a move of the stroke waited for the tree";
    }
    while (tlas.IsWorkInFlightForTesting())
        std::this_thread::yield();
    tool.OnPointerEvent(pointer(PointerPhase::Move, 3.0f, PointerButton::Left));
    tool.OnPointerEvent(pointer(PointerPhase::Up, 6.0f, PointerButton::Left));
    size_t splines = 0;
    world->Query<GameEngine::ECS::Read<SplineComponent>>().Each(
        [&splines](GameEngine::ECS::EntityHandle, const SplineComponent&) { ++splines; });
    EXPECT_EQ(splines, 1u) << "the stroke made no spline";
    world->SetJobSystem(jobSystem);
}

// Far out a 32-bit world box of a run rounds its edges by more than a narrow mesh is wide. The drape reads the
// meshes under a spline in its frame, so a box 10 mm wide under an end knot 300 km out, and one 0.2 m wide
// 10,000 km out, counts: when it rises 1 m the drape rises with it.
TEST_F(SplineToolTests, ANarrowMeshUnderAFarEndKnotThatRisesDrapesTheSplineAgain)
{
    World* world = GetWorld();
    auto& settings = GameEngine::Editor::SplineEditorSettings::Get();
    const bool drapeBefore = settings.GetDrapeToSurface();
    const bool showAllBefore = settings.GetShowAllControls();
    settings.SetDrapeToSurface(true);
    settings.SetShowAllControls(false);

    // Knot 300032.020 m: the world box's edge rounds to 300032.03125, past the box's far side at .025.
    const auto [before300Km, after300Km] = DrapeOverABoxThatRises(world, kFarAnchor, 0.020f, 0.010f, 9089);
    EXPECT_NEAR(before300Km, 2.0f + GameEngine::Editor::SceneTools::kDrapeSurfaceLiftMetres, 1.0e-2f)
        << "positive control: the drape does not land on the box";
    EXPECT_NEAR(after300Km - before300Km, 1.0f, 1.0e-2f) << "300 km out the drape missed the rise of the box";

    // Knot 10000384.7 m: the world box's edge rounds to 10000385, past the box's far side at .8.
    const WorldPosition farSector{10000384.0, 0.0, 10000384.0};
    ASSERT_EQ(farSector.FrameAnchor(), farSector) << "precondition: the position is a sector origin";
    const auto [before10000Km, after10000Km] = DrapeOverABoxThatRises(world, farSector, 0.7f, 0.2f, 9090);
    EXPECT_NEAR(before10000Km, 2.0f + GameEngine::Editor::SceneTools::kDrapeSurfaceLiftMetres, 1.0e-2f)
        << "positive control: the drape does not land on the box";
    EXPECT_NEAR(after10000Km - before10000Km, 1.0f, 1.0e-2f) << "10,000 km out the drape missed the rise of the box";

    settings.SetShowAllControls(showAllBefore);
    settings.SetDrapeToSurface(drapeBefore);
}

TEST(SplineInteractionStateTests, IndexDoesNotOwnTheStateAfterItsConsumersClose)
{
    World world;
    std::weak_ptr<SplineInteractionState> weak;
    {
        const auto state = AcquireSplineInteractionState(world);
        state->Selection().PointIndex = 4;
        weak = state;
    }
    EXPECT_TRUE(weak.expired());
    EXPECT_EQ(AcquireSplineInteractionState(world)->Selection().PointIndex, -1);
}

namespace
{

using GameEngine::Components::Name;
using GameEngine::Components::SplineNetworkMember;
using GameEngine::Components::SplineNetworkMemberKind;
using GameEngine::Editor::SplineEditorSettings;
using GameEngine::SplineECS::SplineNetwork;

// The reach at the defaults (knot size 0.3, Constant Screen Size on, smart distance off) for an
// end `height` meters below the eye: twice the knot's pick radius, 0.3 times PickScreenScale.
float ReachAtHeight(float height)
{
    return 2.0f * 0.3f * (height * 0.1875f / 1.5f);
}

// A pointer straight down from `height` above `ground`, the camera looking down.
ScenePointerEvent PointerAbove(PointerPhase phase, const Vector3& ground, float height, float viewX)
{
    ScenePointerEvent event =
        MakePointer(phase, viewX, 100.0f, ground + Vector3(0.0f, height, 0.0f), Vector3(0.0f, -1.0f, 0.0f));
    event.CameraForward = Vector3(0.0f, -1.0f, 0.0f);
    event.CameraUp = Vector3(0.0f, 0.0f, 1.0f);
    return event;
}

// A Linear spline with world points on an identity transform, a network member when `kind` is set.
GameEngine::ECS::EntityHandle MakeNamedSpline(World* world, const char* name, const std::vector<Vector3>& points,
                                              bool closed, std::optional<SplineNetworkMemberKind> kind)
{
    auto* splineService = GameEngine::SplineECS::SplineService::TryGet();
    const auto handle = splineService->CreateSpline(GameEngine::Spline::SplineType::Linear, closed);
    auto* data = splineService->GetSplineData(handle);
    for (const Vector3& point : points)
        data->AddPoint(point, 1.0f);
    splineService->RebuildCache(handle);
    Entity entity = world->Create();
    entity.Set(Transform::FromTRS(WorldPosition{}, Quaternion(1.0f, 0.0f, 0.0f, 0.0f),
                                  Vector3(1.0f, 1.0f, 1.0f)));
    entity.Set(WorldTransform{});
    SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    entity.Set(spline);
    Name entityName{};
    std::strncpy(entityName.value, name, sizeof(entityName.value) - 1);
    entity.Set(entityName);
    if (kind)
        entity.Set(SplineNetworkMember{*kind});
    world->ProcessCommands();
    return entity.GetHandle();
}

GameEngine::Spline::SplineData* DataOf(World* world, GameEngine::ECS::EntityHandle entity)
{
    const auto* spline = world->GetComponent<SplineComponent>(entity);
    return GameEngine::SplineECS::SplineService::TryGet()->GetSplineData(
        GameEngine::SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration));
}

void DeriveNetwork(World* world)
{
    if (!SplineNetwork::IsInitialized())
        SplineNetwork::Initialize();
    SplineNetwork::Get().Update(*world);
}

// Drags the knot at `from` to `to` with the eye `height` above each, and releases it there.
void DragKnot(SplineTool& tool, const Vector3& from, const Vector3& to, float height)
{
    tool.OnPointerEvent(PointerAbove(PointerPhase::Down, from, height, 100.0f));
    tool.OnPointerEvent(PointerAbove(PointerPhase::Move, to, height, 140.0f));
    tool.OnPointerEvent(PointerAbove(PointerPhase::Up, to, height, 140.0f));
}

// A brush stroke through `points` on the ground, the eye `height` above each sample.
void Stroke(SplineTool& tool, const std::vector<Vector3>& points, float height)
{
    tool.OnPointerEvent(PointerAbove(PointerPhase::Down, points.front(), height, 100.0f));
    for (size_t i = 1; i + 1 < points.size(); ++i)
        tool.OnPointerEvent(PointerAbove(PointerPhase::Move, points[i], height, 100.0f + 10.0f * static_cast<float>(i)));
    tool.OnPointerEvent(PointerAbove(PointerPhase::Move, points.back(), height, 300.0f));
    tool.OnPointerEvent(PointerAbove(PointerPhase::Up, points.back(), height, 300.0f));
}

std::vector<GameEngine::ECS::EntityHandle> Splines(World* world)
{
    std::vector<GameEngine::ECS::EntityHandle> entities;
    world->Query<GameEngine::ECS::Read<SplineComponent>>().Each(
        [&entities](GameEngine::ECS::EntityHandle entity, const SplineComponent&) { entities.push_back(entity); });
    return entities;
}

// Market Square, a 20 m closed area member on the ground, its north edge at z = 20.
GameEngine::ECS::EntityHandle MakeSquare(World* world)
{
    return MakeNamedSpline(world, "Market Square",
                           {{0.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 20.0f}, {0.0f, 0.0f, 20.0f}},
                           true, SplineNetworkMemberKind::Area);
}

// One camera case of the snap: the eye height and whether the knot keeps a constant screen size.
struct SnapCase
{
    float Height = 10.0f;
    bool ConstantScreenSize = true;
    float Reach = 0.0f;
};

std::vector<SnapCase> SnapCases()
{
    // Ten times farther, the reach grows ten times; with Constant Screen Size off it is twice the
    // knot size, 0.6 m, at any distance.
    return {{10.0f, true, ReachAtHeight(10.0f)}, {100.0f, true, ReachAtHeight(100.0f)}, {100.0f, false, 0.6f}};
}

std::string Describe(const SnapCase& snapCase)
{
    return "height " + std::to_string(snapCase.Height) +
           (snapCase.ConstantScreenSize ? ", constant screen size" : ", world size");
}

// A paved slab as a generator makes it: the unit cube scaled to `halfExtents` around `center`, tagged
// RuntimeOnlyEntity, and in the scene TLAS so the spline tool's ray hits it.
void MakeGeneratedSlab(World* world, const Vector3& center, const Vector3& halfExtents)
{
    using GameEngine::Engine::Renderer::RenderExtractionSystem;
    Entity slab = world->Create();
    GameEngine::Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
    slab.Set(renderer);
    GameEngine::Components::LocalBounds bounds{};
    bounds.Box.halfExtents = {0.5f, 0.5f, 0.5f};
    slab.Set(bounds);
    WorldTransform transform{};
    transform.Basis[0].x = 2.0f * halfExtents.x;
    transform.Basis[1].y = 2.0f * halfExtents.y;
    transform.Basis[2].z = 2.0f * halfExtents.z;
    transform.Position = WorldPosition::FromVector3(center);
    slab.Set(transform);
    slab.Set(GameEngine::Components::RuntimeOnlyEntity{});
    world->ProcessCommands();

    RenderExtractionSystem::WorldRenderableRecord record{};
    record.entity = slab.GetHandle();
    record.worldTransform = transform;
    record.worldTransform.Version = 1u;
    record.hasBounds = true;
    record.bounds.Box.center = center;
    record.bounds.Box.halfExtents = halfExtents;
    std::vector<RenderExtractionSystem::WorldRenderableRecord> records{record};
    GameEngine::Scene::GetSceneTlas(*world).SyncFromRecords(records);
}

// The world height of every knot of `spline`.
std::vector<float> KnotHeights(World* world, GameEngine::ECS::EntityHandle spline)
{
    const auto* origin = world->GetComponent<Transform>(spline);
    const float originY = origin ? (origin->GetPosition() - WorldPosition{}).y : 0.0f;
    std::vector<float> heights;
    for (const auto& point : DataOf(world, spline)->Points)
        heights.push_back(point.Position.y + originY);
    return heights;
}

// A large grid model under a fresh GUID and one renderer of it at `center`, in the scene TLAS. Its world
// box is 1 m tall. The first ray onto it finds its BVH pending: the cache starts the build on a job.
GameEngine::SharedPtr<GameEngine::ModelAsset> AddGridWithAPendingBvh(World* world, const Vector3& center)
{
    const GameEngine::GUID guid = GameEngine::GUID::Generate();
    auto model = GameEngine::MakeShared<GameEngine::ModelAsset>(guid, "stroke_pending_bvh_grid.glb");
    model->SetMeshesForTest({PendingBvhGrid::MakeGrid()});
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(guid, model);

    Entity mesh = world->Create();
    GameEngine::Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(guid);
    mesh.Set(renderer);
    GameEngine::Components::LocalBounds bounds{};
    bounds.Box.halfExtents = {0.5f * PendingBvhGrid::kGridSize, 0.5f, 0.5f * PendingBvhGrid::kGridSize};
    mesh.Set(bounds);
    WorldTransform transform{};
    transform.Position = WorldPosition::FromVector3(center);
    transform.Version = 1u;
    mesh.Set(transform);
    world->ProcessCommands();
    GameEngine::Scene::GetSceneTlas(*world).WaitCurrent(*world);
    return model;
}

} // namespace

// A dragged end released within the reach of a rim lands on it and the network records the
// junction; one released beyond the reach stays where it is dropped and no junction forms.
TEST_F(SplineToolTests, ADraggedEndWithinTheReachOfARimLandsOnItAndOneBeyondItStays)
{
    ScopedSplineSnapSettings scope("SplineSnapDrag");
    World* world = GetWorld();
    for (const SnapCase& snapCase : SnapCases())
    {
        for (const float fraction : {0.5f, 1.5f})
        {
            world->Clear();
            SplineEditorSettings::Get().SetConstantScreenSize(snapCase.ConstantScreenSize);
            const auto square = MakeSquare(world);
            const auto road = MakeNamedSpline(world, "Church Walk", {{10.0f, 0.0f, 40.0f}, {10.0f, 0.0f, 25.0f}},
                                              false, SplineNetworkMemberKind::Road);
            DeriveNetwork(world);
            SplineTool tool(*world);
            tool.SetSelectionListQuery([road] { return std::vector<GameEngine::ECS::EntityHandle>{road}; });

            const float dropZ = 20.0f + snapCase.Reach * fraction;
            DragKnot(tool, {10.0f, 0.0f, 25.0f}, {10.0f, 0.0f, dropZ}, snapCase.Height);
            DeriveNetwork(world);
            const Vector3 end = DataOf(world, road)->Points.back().Position;
            const auto nodes = SplineNetwork::Get().GetNodes(*world);
            const std::string what = Describe(snapCase) + ", dropped " + std::to_string(fraction) + " reach out";
            if (fraction < 1.0f)
            {
                EXPECT_NEAR(end.z, 20.0f, 1.0e-3f) << what;
                ASSERT_EQ(nodes.size(), 1u) << what;
                EXPECT_EQ(nodes[0].Members[1], square) << what;
            }
            else
            {
                EXPECT_NEAR(end.z, dropZ, 1.0e-3f) << what;
                EXPECT_TRUE(nodes.empty()) << what;
            }
        }
    }
}

// A stroke whose last point is placed within the reach of a rim ends on the rim.
TEST_F(SplineToolTests, AStrokeWhoseLastPointIsWithinTheReachOfARimEndsOnIt)
{
    ScopedSplineSnapSettings scope("SplineSnapStroke");
    World* world = GetWorld();
    for (const SnapCase& snapCase : SnapCases())
    {
        for (const float fraction : {0.5f, 1.5f})
        {
            world->Clear();
            CreateFlatTerrain(world, 400.0f);
            SplineEditorSettings::Get().SetConstantScreenSize(snapCase.ConstantScreenSize);
            const auto square = MakeSquare(world);
            DeriveNetwork(world);
            SplineTool tool(*world);
            const float endZ = 20.0f + snapCase.Reach * fraction;
            Stroke(tool, {{10.0f, 0.0f, 60.0f}, {10.0f, 0.0f, 40.0f}, {10.0f, 0.0f, endZ}}, snapCase.Height);

            const auto splines = Splines(world);
            ASSERT_EQ(splines.size(), 2u) << Describe(snapCase);
            const auto drawn = splines[0] == square ? splines[1] : splines[0];
            const auto* origin = world->GetComponent<Transform>(drawn);
            ASSERT_NE(origin, nullptr);
            const float lastZ = DataOf(world, drawn)->Points.back().Position.z + (origin->GetPosition() - WorldPosition{}).z;
            EXPECT_NEAR(lastZ, fraction < 1.0f ? 20.0f : endZ, 1.0e-3f)
                << Describe(snapCase) << ", ended " << fraction << " reach out";
        }
    }
}

// The tool menu's Snap Ends to Nearby Splines toggle turns the snap off: the end stays where it is dropped.
TEST_F(SplineToolTests, WithAutoConnectOffADraggedEndNeverSnaps)
{
    ScopedSplineSnapSettings scope("SplineSnapOff");
    SplineEditorSettings::Get().SetAutoConnect(false);
    World* world = GetWorld();
    MakeSquare(world);
    const auto road = MakeNamedSpline(world, "Church Walk", {{10.0f, 0.0f, 40.0f}, {10.0f, 0.0f, 25.0f}}, false,
                                      SplineNetworkMemberKind::Road);
    DeriveNetwork(world);
    SplineTool tool(*world);
    tool.SetSelectionListQuery([road] { return std::vector<GameEngine::ECS::EntityHandle>{road}; });
    const float dropZ = 20.0f + 0.25f * ReachAtHeight(10.0f);
    DragKnot(tool, {10.0f, 0.0f, 25.0f}, {10.0f, 0.0f, dropZ}, 10.0f);
    DeriveNetwork(world);
    EXPECT_NEAR(DataOf(world, road)->Points.back().Position.z, dropZ, 1.0e-3f);
    EXPECT_TRUE(SplineNetwork::Get().GetNodes(*world).empty());
}

// A stroke ending within the reach of another spline's end joins it, at two camera distances and
// with Constant Screen Size off; beyond the reach it makes a spline of its own.
TEST_F(SplineToolTests, AStrokeEndingWithinTheReachOfASplinesEndJoinsIt)
{
    ScopedSplineSnapSettings scope("SplineStrokeMerge");
    World* world = GetWorld();
    for (const SnapCase& snapCase : SnapCases())
    {
        for (const float fraction : {0.9f, 1.1f})
        {
            world->Clear();
            CreateFlatTerrain(world, 400.0f);
            SplineEditorSettings::Get().SetConstantScreenSize(snapCase.ConstantScreenSize);
            const auto lane = MakeNamedSpline(world, "Mill Lane", {{-40.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}}, false,
                                              std::nullopt);
            SplineTool tool(*world);
            const float endX = snapCase.Reach * fraction;
            Stroke(tool, {{40.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 0.0f}, {endX, 0.0f, 0.0f}}, snapCase.Height);
            const std::string what = Describe(snapCase) + ", ended " + std::to_string(fraction) + " reach out";
            if (fraction < 1.0f)
            {
                EXPECT_EQ(Splines(world).size(), 1u) << what;
                EXPECT_GT(DataOf(world, lane)->Points.size(), 2u) << what;
            }
            else
            {
                EXPECT_EQ(Splines(world).size(), 2u) << what;
            }
        }
    }
}

// The Inspector states the number of points: a stroke that adds points to a spline asks for its section again.
TEST_F(SplineToolTests, AStrokeThatExtendsASplineBuildsItsInspectorSectionAgain)
{
    ScopedSplineSnapSettings scope("SplineStrokeExtendInspector");
    World* world = GetWorld();
    const SnapCase snapCase = SnapCases().front();
    CreateFlatTerrain(world, 400.0f);
    SplineEditorSettings::Get().SetConstantScreenSize(snapCase.ConstantScreenSize);
    const auto lane = MakeNamedSpline(world, "Mill Lane", {{-40.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}}, false,
                                      std::nullopt);
    using GameEngine::Editor::EditorChangeNotifications;
    EditorChangeNotifications notifications;
    size_t pointsAtTheRebuild = 0;
    (void)notifications.SubscribeComponentChanged(
        [&](const EditorChangeNotifications::ComponentChangedEvent& event)
        {
            if (event.entity == lane && event.kind == EditorChangeNotifications::ChangeKind::InspectorRebuild)
                pointsAtTheRebuild = DataOf(world, lane)->Points.size();
        });
    SplineTool tool(*world);
    tool.SetChangeNotifications(&notifications);

    Stroke(tool, {{40.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 0.0f}, {snapCase.Reach * 0.5f, 0.0f, 0.0f}}, snapCase.Height);
    ASSERT_GT(DataOf(world, lane)->Points.size(), 2u);
    EXPECT_EQ(pointsAtTheRebuild, DataOf(world, lane)->Points.size());
}

// A listener of the world's structure reads the whole scene. An edit of points adds and removes no entity, so the
// spline alone is reported.
TEST_F(SplineToolTests, AnEditOfPointsIsReportedForItsSplineAndNotAsAStructureChange)
{
    ScopedSplineSnapSettings scope("SplineEditReport");
    World* world = GetWorld();
    const SnapCase snapCase = SnapCases().front();
    SplineEditorSettings::Get().SetConstantScreenSize(snapCase.ConstantScreenSize);
    for (const bool records : {true, false})
    {
        const std::string what = records ? "with an undo history" : "with no undo history";
        world->Clear();
        CreateFlatTerrain(world, 400.0f);
        const auto lane = MakeNamedSpline(world, "Mill Lane", {{-40.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}}, false,
                                          std::nullopt);
        using GameEngine::Editor::EditorChangeNotifications;
        EditorChangeNotifications notifications;
        int commits = 0;
        int structureChanges = 0;
        (void)notifications.SubscribeComponentChanged(
            [&commits, lane](const EditorChangeNotifications::ComponentChangedEvent& event)
            { commits += event.entity == lane && event.kind == EditorChangeNotifications::ChangeKind::Commit ? 1 : 0; });
        (void)notifications.SubscribeWorldStructureChanged(
            [&structureChanges](const EditorChangeNotifications::WorldStructureChangedEvent&) { ++structureChanges; });
        GameEngine::Editor::UndoRedoService undo;
        SplineTool tool(*world);
        tool.SetChangeNotifications(&notifications);
        if (records)
            tool.SetUndoRedoService(&undo);
        tool.SetSelectionListQuery([lane] { return std::vector<GameEngine::ECS::EntityHandle>{lane}; });

        const Vector3 end(0.0f, 0.0f, 0.0f);
        tool.OnPointerEvent(PointerAbove(PointerPhase::Down, end, snapCase.Height, 100.0f));
        tool.OnPointerEvent(PointerAbove(PointerPhase::Up, end, snapCase.Height, 100.0f));
        EXPECT_EQ(structureChanges, 0) << "a click on a knot, " << what;

        commits = 0;
        const Vector3 moved(0.0f, 0.0f, 8.0f);
        DragKnot(tool, end, moved, snapCase.Height);
        ASSERT_NEAR(DataOf(world, lane)->Points[1].Position.z, moved.z, 0.01f) << what;
        EXPECT_EQ(commits, 1) << "a knot drag, " << what;
        EXPECT_EQ(structureChanges, 0) << "a knot drag, " << what;

        commits = 0;
        Stroke(tool, {{40.0f, 0.0f, 8.0f}, {20.0f, 0.0f, 8.0f}, {snapCase.Reach * 0.5f, 0.0f, 8.0f}}, snapCase.Height);
        ASSERT_GT(DataOf(world, lane)->Points.size(), 2u) << what;
        EXPECT_GE(commits, 1) << "an extension, " << what;
        EXPECT_EQ(structureChanges, 0) << "an extension, " << what;
    }
}

// The stroke's loop close and the end drag's loop close reach as far as the stroke merge; with
// Auto-Close Loop off no loop closes. The end drag's close deletes a point, so it builds the Inspector section again.
TEST_F(SplineToolTests, TheLoopCloseReachesAsFarAsTheMergeAndAutoCloseLoopOffClosesNone)
{
    ScopedSplineSnapSettings scope("SplineLoopClose");
    World* world = GetWorld();
    const float height = 100.0f;
    const float reach = ReachAtHeight(height);
    using GameEngine::Editor::EditorChangeNotifications;
    EditorChangeNotifications notifications;
    GameEngine::ECS::EntityHandle rebuilt{};
    std::vector<size_t> pointsAtTheRebuild;
    (void)notifications.SubscribeComponentChanged(
        [&](const EditorChangeNotifications::ComponentChangedEvent& event)
        {
            if (event.entity == rebuilt && event.kind == EditorChangeNotifications::ChangeKind::InspectorRebuild)
                pointsAtTheRebuild.push_back(DataOf(world, rebuilt)->Points.size());
        });
    struct LoopCase
    {
        float Fraction;
        bool AutoCloseLoop;
        bool Closes;
    };
    for (const LoopCase loop : {LoopCase{0.9f, true, true}, LoopCase{1.1f, true, false}, LoopCase{0.5f, false, false}})
    {
        const std::string what = std::to_string(loop.Fraction) + " reach out, Auto-Close Loop " +
                                 (loop.AutoCloseLoop ? "on" : "off");
        SplineEditorSettings::Get().SetAutoCloseLoop(loop.AutoCloseLoop);

        // A stroke around a 40 m square that ends short of its start.
        world->Clear();
        CreateFlatTerrain(world, 400.0f);
        {
            SplineTool tool(*world);
            Stroke(tool,
                   {{0.0f, 0.0f, 0.0f}, {40.0f, 0.0f, 0.0f}, {40.0f, 0.0f, 40.0f}, {0.0f, 0.0f, 40.0f},
                    {0.0f, 0.0f, reach * loop.Fraction}},
                   height);
        }
        const auto strokes = Splines(world);
        ASSERT_EQ(strokes.size(), 1u) << what;
        EXPECT_EQ(DataOf(world, strokes[0])->Closed, loop.Closes) << "stroke, " << what;

        // An open U whose last end is dragged to the same distance from its first.
        world->Clear();
        const auto u = MakeNamedSpline(world, "Loop",
                                       {{0.0f, 0.0f, 0.0f}, {40.0f, 0.0f, 0.0f}, {40.0f, 0.0f, 40.0f}, {0.0f, 0.0f, 40.0f}},
                                       false, std::nullopt);
        {
            SplineTool tool(*world);
            tool.SetSelectionListQuery([u] { return std::vector<GameEngine::ECS::EntityHandle>{u}; });
            tool.SetChangeNotifications(&notifications);
            rebuilt = u;
            pointsAtTheRebuild.clear();
            DragKnot(tool, {0.0f, 0.0f, 40.0f}, {0.0f, 0.0f, reach * loop.Fraction}, height);
        }
        EXPECT_EQ(DataOf(world, u)->Closed, loop.Closes) << "drag, " << what;
        EXPECT_EQ(std::ranges::count(pointsAtTheRebuild, 3u), loop.Closes ? 1 : 0) << "drag, " << what;
    }
}

// A stroke that starts on generator output (a paved slab) and runs onto open ground saves an open spline
// that ends on the ground: the stroke does not stick to the slab, and its first samples, all within the
// loop-close reach of its start, do not latch the close.
TEST_F(SplineToolTests, AStrokeFromAGeneratedMeshOntoTheGroundStaysOpen)
{
    ScopedSplineSnapSettings scope("SplineStrokeFromGenerated");
    ScopedSplineStickToMeshSetting stickToMesh(true);
    World* world = GetWorld();
    world->Clear();
    CreateFlatTerrain(world, 400.0f);
    MakeGeneratedSlab(world, Vector3(0.0f, 0.0f, 0.0f), Vector3(5.0f, 0.5f, 5.0f));

    // One sample a meter from the slab's center to 20 m out; the reach at 100 m is 7.5 m.
    std::vector<Vector3> points;
    for (int i = 0; i <= 20; ++i)
        points.push_back(Vector3(static_cast<float>(i), 0.0f, 0.0f));
    {
        SplineTool tool(*world);
        Stroke(tool, points, 100.0f);
    }

    const auto strokes = Splines(world);
    ASSERT_EQ(strokes.size(), 1u);
    const auto* data = DataOf(world, strokes[0]);
    EXPECT_FALSE(data->Closed);
    const auto* origin = world->GetComponent<Transform>(strokes[0]);
    ASSERT_NE(origin, nullptr);
    EXPECT_NEAR(data->Points.back().Position.x + origin->Position.X, 20.0, 1.0e-3);
    EXPECT_NEAR(data->Points.back().Position.y + origin->Position.Y, 0.0, 1.0e-3);
}

// A stroke drawn over generator output (a paved slab) lands on the ground under it: the slab is rebuilt from
// its spline, so it is never the ground of a new stroke.
TEST_F(SplineToolTests, AStrokeOverAGeneratedMeshLandsOnTheGroundUnderIt)
{
    ScopedSplineSnapSettings scope("SplineStrokeOverGenerated");
    World* world = GetWorld();
    world->Clear();
    CreateFlatTerrain(world, 400.0f);
    MakeGeneratedSlab(world, Vector3(0.0f, 0.0f, 0.0f), Vector3(5.0f, 0.5f, 5.0f));

    std::vector<Vector3> points;
    for (int i = -4; i <= 4; ++i)
        points.push_back(Vector3(static_cast<float>(i), 0.0f, 1.0f));
    {
        SplineTool tool(*world);
        Stroke(tool, points, 100.0f);
    }

    const auto strokes = Splines(world);
    ASSERT_EQ(strokes.size(), 1u);
    const std::vector<float> heights = KnotHeights(world, strokes[0]);
    ASSERT_GE(heights.size(), 2u);
    for (size_t i = 0; i < heights.size(); ++i)
        EXPECT_NEAR(heights[i], 0.0f, 1.0e-3f) << "knot " << i << " is not on the ground under the slab";
}

// A stroke that starts over a mesh whose BVH is still building lands on the ground, not on the top of the
// mesh's box: a box is not a surface.
TEST_F(SplineToolTests, AStrokeOverAMeshWithAPendingBvhLandsOnTheGroundNotOnItsBox)
{
    ScopedSplineSnapSettings scope("SplineStrokeOverPendingBvh");
    World* world = GetWorld();
    world->Clear();
    CreateFlatTerrain(world, 400.0f);
    // The grid covers x from -19 to 1: only the first sample is over it, the one ray sure to find it pending.
    const auto grid = AddGridWithAPendingBvh(world, Vector3(-9.0f, 0.0f, 0.0f));

    std::vector<Vector3> points;
    for (int i = 0; i <= 10; ++i)
        points.push_back(Vector3(2.0f * static_cast<float>(i), 0.0f, 1.0f));
    {
        SplineTool tool(*world);
        Stroke(tool, points, 100.0f);
    }
    // Waits for the build job, so none outlives the test.
    (void)GameEngine::Scene::MeshBvhCache::Instance().GetOrBuild(grid->GetGUID(), 0, grid->GetMesh(0));
    GameEngine::Scene::MeshBvhCache::Instance().InvalidateAsset(grid->GetGUID());

    const auto strokes = Splines(world);
    ASSERT_EQ(strokes.size(), 1u);
    const std::vector<float> heights = KnotHeights(world, strokes[0]);
    ASSERT_GE(heights.size(), 2u);
    EXPECT_NEAR(heights.front(), 0.0f, 1.0e-3f) << "the first knot is not on the ground under the grid";
    for (size_t i = 0; i < heights.size(); ++i)
        EXPECT_LT(heights[i], 0.25f) << "knot " << i << " is on the top of the grid's box";
}

// A stroke that crosses the loop-close reach, steps back inside it, then turns and runs 20 m away saves an
// open spline: the close arms only after a sample is twice the reach from the start.
TEST_F(SplineToolTests, AStrokeThatStepsBackAtTheLoopCloseReachStaysOpen)
{
    ScopedSplineSnapSettings scope("SplineStrokeStepBack");
    World* world = GetWorld();
    world->Clear();
    CreateFlatTerrain(world, 400.0f);
    const float reach = ReachAtHeight(100.0f);

    // One sample a meter out to 8 m, one back at 7.4 m (the reach at 100 m is 7.5 m), then 20 m north.
    std::vector<Vector3> points;
    for (int i = 0; i <= 8; ++i)
        points.push_back(Vector3(static_cast<float>(i), 0.0f, 0.0f));
    points.push_back(Vector3(reach - 0.1f, 0.0f, 0.0f));
    for (int i = 1; i <= 20; ++i)
        points.push_back(Vector3(9.0f, 0.0f, static_cast<float>(i)));
    {
        SplineTool tool(*world);
        Stroke(tool, points, 100.0f);
    }

    const auto strokes = Splines(world);
    ASSERT_EQ(strokes.size(), 1u);
    EXPECT_FALSE(DataOf(world, strokes[0])->Closed);
}

// The stored reach settings are gone: a save writes neither key.
TEST_F(SplineToolTests, TheSplineSettingsSaveWritesNoStoredReach)
{
    ScopedSplineSnapSettings scope("SplineSettingsKeys");
    SplineEditorSettings::Get().SetAutoConnect(true);
    auto prefs = GameEngine::Editor::OpenEditorPreferences();
    std::string error;
    ASSERT_TRUE(prefs.Load(&error)) << error;
    EXPECT_TRUE(prefs.Contains("spline.autoConnect"));
    EXPECT_FALSE(prefs.Contains("spline.autoConnectTolerance"));
    EXPECT_FALSE(prefs.Contains("spline.closeLoopTolerance"));
}

TEST_F(SplineToolTests, TransformingControlsOnTwoSplinesIsOneUndoStep)
{
    auto* world = GetWorld();
    const auto first = MakeSplineEntity(world, 3);
    const auto second = MakeSplineEntity(world, 3);
    auto* service = GameEngine::SplineECS::SplineService::TryGet();
    const auto firstReference = *world->GetComponent<SplineComponent>(first.SplineEntity);
    const auto secondReference = *world->GetComponent<SplineComponent>(second.SplineEntity);
    const GameEngine::SplineECS::SplineHandle firstHandle{firstReference.SplineDataIndex, firstReference.SplineDataGeneration};
    const GameEngine::SplineECS::SplineHandle secondHandle{secondReference.SplineDataIndex, secondReference.SplineDataGeneration};
    const auto before = service->GetSplineData(firstHandle)->Points[0].Position;
    auto& selection = State->Selection();
    selection.Entity = first.SplineEntity;
    selection.PointIndex = 0;
    selection.Kind = 1;
    selection.Controls = {{first.SplineEntity, 0, 1}, {second.SplineEntity, 0, 1}};
    GameEngine::Editor::UndoRedoService undo;
    GameEngine::Editor::SceneTools::TransformTool transform(*world);
    using GameEngine::Editor::EditorChangeNotifications;
    EditorChangeNotifications notifications;
    std::vector<GameEngine::ECS::EntityHandle> committed;
    (void)notifications.SubscribeComponentChanged(
        [&committed](const EditorChangeNotifications::ComponentChangedEvent& event)
        {
            if (event.kind == EditorChangeNotifications::ChangeKind::Commit)
                committed.push_back(event.entity);
        });
    int structureChanges = 0;
    (void)notifications.SubscribeWorldStructureChanged(
        [&structureChanges](const EditorChangeNotifications::WorldStructureChangedEvent&) { ++structureChanges; });
    SplineTool spline(*world);
    spline.SetUndoRedoService(&undo);
    spline.SetChangeNotifications(&notifications);
    spline.SetTransformTool(&transform);
    GameEngine::Editor::SceneTools::GizmoCollector collector;
    spline.GatherGizmos(collector);
    GameEngine::Editor::SceneTools::TransformTranslateGizmo* gizmo = nullptr;
    for (auto* candidate : collector.GetGizmos())
        if (auto* translation = dynamic_cast<GameEngine::Editor::SceneTools::TransformTranslateGizmo*>(candidate))
            gizmo = translation;
    ASSERT_NE(gizmo, nullptr);
    GameEngine::Editor::SceneTools::GizmoHit hit{};
    hit.kind = GameEngine::Editor::SceneTools::GizmoHitKind::Axis;
    hit.handleId = 0;
    auto down = MakePointer(PointerPhase::Down, 400, 300, before + Vector3{0, 0, 5}, {0, 0, -1});
    ASSERT_TRUE(gizmo->HandlePointerEvent(down, hit));
    auto move = down;
    move.phase = PointerPhase::Move;
    GameEngine::Editor::TestStubs::SetTestPointerRay(move, down.AnchorRay.origin + Vector3{2, 0, 0},
                                                     down.AnchorRay.direction);
    ASSERT_TRUE(gizmo->HandlePointerEvent(move, hit));
    auto up = move;
    up.phase = PointerPhase::Up;
    ASSERT_TRUE(gizmo->HandlePointerEvent(up, hit));
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_EQ(committed, (std::vector{first.SplineEntity, second.SplineEntity}));
    EXPECT_EQ(structureChanges, 0) << "a move of points adds and removes no entity";
    EXPECT_FLOAT_EQ(service->GetSplineData(firstHandle)->Points[0].Position.x, before.x + 2);
    EXPECT_FLOAT_EQ(service->GetSplineData(secondHandle)->Points[0].Position.x, before.x + 2);
    const GameEngine::uint64 firstMoved = service->GetSplineData(firstHandle)->Version;
    const GameEngine::uint64 secondMoved = service->GetSplineData(secondHandle)->Version;
    undo.Undo();
    EXPECT_FLOAT_EQ(service->GetSplineData(firstHandle)->Points[0].Position.x, before.x);
    EXPECT_FLOAT_EQ(service->GetSplineData(secondHandle)->Points[0].Position.x, before.x);
    const GameEngine::uint64 firstUndone = service->GetSplineData(firstHandle)->Version;
    const GameEngine::uint64 secondUndone = service->GetSplineData(secondHandle)->Version;
    EXPECT_GT(firstUndone, firstMoved) << "a reader of the version misses the undo";
    EXPECT_GT(secondUndone, secondMoved) << "a reader of the version misses the undo";
    undo.Redo();
    EXPECT_FLOAT_EQ(service->GetSplineData(firstHandle)->Points[0].Position.x, before.x + 2);
    EXPECT_FLOAT_EQ(service->GetSplineData(secondHandle)->Points[0].Position.x, before.x + 2);
    EXPECT_GT(service->GetSplineData(firstHandle)->Version, firstUndone) << "a reader of the version misses the redo";
    EXPECT_GT(service->GetSplineData(secondHandle)->Version, secondUndone) << "a reader of the version misses the redo";

    // The history records the step of a drag before the button is released: the rest of the drag writes nothing.
    ASSERT_TRUE(gizmo->HandlePointerEvent(down, hit));
    ASSERT_TRUE(gizmo->HandlePointerEvent(move, hit));
    undo.CommitPendingEdit();
    ASSERT_FLOAT_EQ(service->GetSplineData(firstHandle)->Points[0].Position.x, before.x + 4);
    GameEngine::Editor::TestStubs::SetTestPointerRay(move, down.AnchorRay.origin + Vector3{5, 0, 0},
                                                     down.AnchorRay.direction);
    gizmo->HandlePointerEvent(move, hit);
    EXPECT_FLOAT_EQ(service->GetSplineData(firstHandle)->Points[0].Position.x, before.x + 4)
        << "the drag wrote with no undo step";
    gizmo->HandlePointerEvent(up, hit);

    // A save ends the step of a drag that did not move yet. The release changes nothing, so it announces no change:
    // that would mark the saved scene as changed.
    ASSERT_TRUE(gizmo->HandlePointerEvent(down, hit));
    undo.CommitPendingEdit();
    committed.clear();
    gizmo->HandlePointerEvent(up, hit);
    EXPECT_TRUE(committed.empty());
}

TEST_F(SplineToolTests, ComponentWritesKeepTheirEnclosingSplineSnapshotAndSeparateThePreviousAction)
{
    using namespace GameEngine;
    World* world = GetWorld();
    auto* service = SplineECS::SplineService::TryGet();
    ASSERT_NE(service, nullptr);
    for (const bool changeComponent : {false, true})
    {
        SCOPED_TRACE(changeComponent ? "points and component bytes" : "points only");
        const auto created = MakeSplineEntity(world, 3);
        const auto entity = created.SplineEntity;
        const auto handle = created.Handle;
        Editor::UndoRedoService::SnapshotTarget::Snapshot beforePoints;
        ASSERT_TRUE(Editor::SplineUndo::EncodeSplineConfig(service->GetSplineData(handle), beforePoints));
        const float beforeRadius = world->GetComponent<SplineComponent>(entity)->DefaultRadius;
        const Vector3 changedPosition(7.0f, 8.0f, 9.0f);
        Editor::UndoRedoService undo;
        auto move = undo.BeginInteractiveEdit("Move", Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
            world, {entity}, ECS::GetComponentTypeId<Transform>(), nullptr));
        move.Preview([world, entity] { world->GetComponentForWrite<Transform>(entity)->Translate(2.0f, 0.0f, 0.0f); });

        undo.BeginCompound("Set SplineComponent");
        auto splineEdit = undo.BeginInteractiveEdit("Set SplineComponent",
            Editor::SplineUndo::MakeSplineEditableSnapshotTarget(service, handle, world, entity, nullptr));
        ASSERT_TRUE(splineEdit);
        ASSERT_TRUE(Editor::CommitEntityComponentsEdit(*world, entity, &undo, nullptr, "Set SplineComponent",
            [world, entity, service, handle, changeComponent, changedPosition, beforeRadius]
            {
                service->GetSplineData(handle)->SetPointPosition(0, changedPosition);
                if (changeComponent)
                    world->GetComponentForWrite<SplineComponent>(entity)->DefaultRadius = beforeRadius + 2.0f;
                return true;
            }));
        splineEdit.Commit();
        undo.EndCompound();

        EXPECT_FALSE(move);
        ASSERT_EQ(undo.GetUndoCount(), 2u);
        EXPECT_FLOAT_EQ((service->GetSplineData(handle)->Points[0].Position - changedPosition).LengthSquared(), 0.0f);
        undo.Undo();
        Editor::UndoRedoService::SnapshotTarget::Snapshot restoredPoints;
        ASSERT_TRUE(Editor::SplineUndo::EncodeSplineConfig(service->GetSplineData(handle), restoredPoints));
        EXPECT_EQ(restoredPoints, beforePoints);
        EXPECT_FLOAT_EQ(world->GetComponent<SplineComponent>(entity)->DefaultRadius, beforeRadius);
        EXPECT_DOUBLE_EQ(world->GetComponent<Transform>(entity)->GetPosition().X, 2.0);
        undo.Undo();
        EXPECT_DOUBLE_EQ(world->GetComponent<Transform>(entity)->GetPosition().X, 0.0);
        undo.Redo();
        ASSERT_TRUE(Editor::SplineUndo::EncodeSplineConfig(service->GetSplineData(handle), restoredPoints));
        EXPECT_EQ(restoredPoints, beforePoints);
        undo.Redo();
        EXPECT_FLOAT_EQ((service->GetSplineData(handle)->Points[0].Position - changedPosition).LengthSquared(), 0.0f);
        EXPECT_FLOAT_EQ(world->GetComponent<SplineComponent>(entity)->DefaultRadius,
                        changeComponent ? beforeRadius + 2.0f : beforeRadius);
        EXPECT_DOUBLE_EQ(world->GetComponent<Transform>(entity)->GetPosition().X, 2.0);
    }
}

TEST_F(SplineToolTests, SnapshotFollowsTheOwnersRecreatedSplineWithoutRestoringRuntimeHandles)
{
    auto* world = GetWorld();
    const auto created = MakeSplineEntity(world, 3);
    auto* service = GameEngine::SplineECS::SplineService::TryGet();
    auto* component = world->GetComponentForWrite<SplineComponent>(created.SplineEntity);
    const GameEngine::SplineECS::SplineHandle original{component->SplineDataIndex, component->SplineDataGeneration};
    component->DefaultRadius = 3;
    service->GetSplineData(original)->SetPointPosition(0, {4, 5, 0});
    auto target = GameEngine::Editor::SplineUndo::MakeSplineEditableSnapshotTarget(
        service, original, world, created.SplineEntity, nullptr);
    GameEngine::Editor::UndoRedoService::SnapshotTarget::Snapshot snapshot;
    ASSERT_TRUE(target.Capture(snapshot));
    service->DestroySpline(original);
    const auto replacement = service->CreateSpline();
    component->SplineDataIndex = replacement.Index();
    component->SplineDataGeneration = replacement.Generation();
    component->DefaultRadius = 1;
    ASSERT_TRUE(target.Apply(snapshot));
    EXPECT_EQ(component->SplineDataGeneration, replacement.Generation());
    EXPECT_FLOAT_EQ(component->DefaultRadius, 1);
    EXPECT_FLOAT_EQ(service->GetSplineData(replacement)->Points[0].Position.x, 4);
    world->DestroyEntityImmediate(created.SplineEntity);
    EXPECT_FALSE(target.Apply(snapshot));
    service->DestroySpline(replacement);
}
