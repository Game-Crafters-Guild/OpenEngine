// What the Scene View's spline overlay draws for the splines of a scene: only those in the view, no knot that is under a
// quarter of a pixel, and from points it keeps while a spline does not change.

#include "SceneView/SplineTool/SplineSceneGizmo.h"

#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "DrawnGizmoPoints.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Settings/SplineEditorSettings.h"
#include "GizmoTestView.h"
#include "Memory/AllocationCountScope.h"
#include "Scene/SceneTlas.h"
#include "Scripting/ScriptsConfig.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "StoppedClock.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Editor::SceneTools;
using Editor::SplineControlRenderShape;
using Editor::SplineEditorSettings;
using Editor::TestStubs::DrawnGizmoPoints;
using Editor::TestStubs::MakeGizmoTestView;
using Mathematics::Vector3;
using Mathematics::WorldPosition;

namespace
{

constexpr Rendering::ViewId kView = 9331;
// The height of the test's view in pixels. At its 90 degree field of view a knot of 0.1 m is a quarter of a pixel wide at
// 200 m.
constexpr float kViewportHeight = 1000.0f;

struct DrawnCounts
{
    std::size_t Markers = 0;
    std::size_t ThickLines = 0;
};

class SplineSceneGizmoCostTests : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ScriptsConfig scripts{};
            scripts.disableClr = true;
            scripts.enableHotReload = false;
            scripts.enableAsyncHotReload = false;
            scripts.enableAutoProjectGeneration = false;
            engine.SetScriptsConfig(scripts);
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        if (!SplineECS::SplineService::IsInitialized())
            SplineECS::SplineService::Initialize();
    }

    void SetUp() override
    {
        m_World = EngineCore::GetInstance().EnsurePrimaryWorld();
        ASSERT_NE(m_World, nullptr);
        m_World->Clear();
        AcquireSplineInteractionState(*m_World)->Selection() = {};
        SplineEditorSettings& settings = SplineEditorSettings::Get();
        m_Drape = settings.GetDrapeToSurface();
        m_Envelope = settings.GetShowWidthEnvelope();
        m_ShowAll = settings.GetShowAllControls();
        m_ConstantScreen = settings.GetConstantScreenSize();
        m_KnotSize = settings.GetKnotSize();
        m_Shape = settings.GetControlRenderShape();
        settings.SetDrapeToSurface(false);
        settings.SetShowWidthEnvelope(false);
        settings.SetShowAllControls(true);
        settings.SetConstantScreenSize(false);
        settings.SetKnotSize(0.1f);
        settings.SetControlRenderShape(SplineControlRenderShape::Cube);
    }

    void TearDown() override
    {
        ReleaseGizmoGroups(kView);
        SplineEditorSettings& settings = SplineEditorSettings::Get();
        settings.SetDrapeToSurface(m_Drape);
        settings.SetShowWidthEnvelope(m_Envelope);
        settings.SetShowAllControls(m_ShowAll);
        settings.SetConstantScreenSize(m_ConstantScreen);
        settings.SetKnotSize(m_KnotSize);
        settings.SetControlRenderShape(m_Shape);
    }

    // A straight Linear spline of `knotCount` knots, one meter apart along X from `position`.
    ECS::EntityHandle AddSpline(const WorldPosition& position, std::uint32_t knotCount)
    {
        SplineECS::SplineService& splines = SplineECS::SplineService::Get();
        const SplineECS::SplineHandle handle = splines.CreateSpline(Spline::SplineType::Linear, /*closed=*/false);
        Spline::SplineData* data = splines.GetSplineData(handle);
        for (std::uint32_t i = 0; i < knotCount; ++i)
            data->AddPoint(Vector3(static_cast<float>(i), 0.0f, 0.0f), 1.0f);
        splines.RebuildCache(handle);
        const ECS::EntityHandle entity = m_World->CreateEntity();
        Components::WorldTransform transform{};
        transform.Position = position;
        m_World->AddComponentImmediate(entity, transform);
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        m_World->AddComponentImmediate(entity, spline);
        return entity;
    }

    Spline::SplineData* DataOf(ECS::EntityHandle entity)
    {
        const auto* spline = m_World->GetComponent<Components::SplineComponent>(entity);
        return SplineECS::SplineService::Get().GetSplineData(
            SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration));
    }

    // One frame of the overlay from the world origin, looking along +Z.
    DrawnCounts Render(SplineSceneGizmo& gizmo)
    {
        Editor::TestStubs::ResetDrawnGizmos(kView);
        const WorldPosition eye{};
        GizmoRenderContext context(kView, kView, MakeGizmoTestView(eye, Vector3(0.0f, 0.0f, 1.0f)), &eye, nullptr,
                                   m_World);
        context.SetViewportHeight(kViewportHeight);
        Scene::GetSceneTlas(*m_World).WaitCurrent(*m_World); // the overlay reads the tree that is ready
        gizmo.Render(context);
        DrawnCounts counts;
        if (const auto* groups = GetGizmoTriangleGroups(kView))
        {
            for (const GizmoTriangleGroup& group : *groups)
            {
                counts.Markers += group.Cubes.size() + group.Spheres.size();
                counts.ThickLines += group.ThickLines.size();
                EXPECT_TRUE(group.vertices.empty()) << "the overlay wrote triangle vertices";
            }
        }
        return counts;
    }

    // The highest point the last frame drew.
    static float HighestPoint()
    {
        float highest = -1.0e6f;
        for (const auto& point : DrawnGizmoPoints(kView))
            highest = std::max(highest, point.Position.y);
        return highest;
    }

    ECS::World* m_World = nullptr;
    bool m_Drape = true;
    bool m_Envelope = true;
    bool m_ShowAll = true;
    bool m_ConstantScreen = true;
    float m_KnotSize = 0.1f;
    SplineControlRenderShape m_Shape = SplineControlRenderShape::Cube;
};

} // namespace

// A spline in the view draws one marker for each knot and one line for each segment. One behind the camera, or past the
// view's edge, draws nothing.
TEST_F(SplineSceneGizmoCostTests, OnlySplinesInTheViewDraw)
{
    SplineSceneGizmo gizmo(*m_World, &GameEngine::TestUtils::StoppedClock);
    AddSpline({0.0, 0.0, -20.0}, 8);
    AddSpline({40.0, 0.0, 20.0}, 8);
    DrawnCounts counts = Render(gizmo);
    EXPECT_EQ(counts.Markers, 0u) << "a spline outside the view drew its knots";
    EXPECT_EQ(counts.ThickLines, 0u) << "a spline outside the view drew its line";

    AddSpline({0.0, 0.0, 20.0}, 8);
    counts = Render(gizmo);
    EXPECT_EQ(counts.Markers, 8u);
    EXPECT_EQ(counts.ThickLines, 7u);
}

// A spline whose last knot is just past the edge of the view still draws: its marker reaches into the view.
TEST_F(SplineSceneGizmoCostTests, AMarkerThatReachesIntoTheViewDraws)
{
    SplineEditorSettings::Get().SetKnotSize(2.0f); // cubes of 1 m half extent
    SplineSceneGizmo gizmo(*m_World, &GameEngine::TestUtils::StoppedClock);
    AddSpline({20.5, 0.0, 20.0}, 2); // the view's right edge is at x = 20
    EXPECT_EQ(Render(gizmo).Markers, 2u);
}

// The knots of an unselected spline are not drawn where they are under a quarter of a pixel wide, and its line is. The
// knots of a selected spline are drawn at every distance, and so are knots with a constant size on the screen.
TEST_F(SplineSceneGizmoCostTests, KnotsUnderAQuarterPixelDrawOnlyOnASelectedSpline)
{
    SplineSceneGizmo gizmo(*m_World, &GameEngine::TestUtils::StoppedClock);
    const ECS::EntityHandle far = AddSpline({0.0, 0.0, 210.0}, 8);
    DrawnCounts counts = Render(gizmo);
    EXPECT_EQ(counts.Markers, 0u) << "knots of 0.1 m at 210 m are under a quarter pixel";
    EXPECT_EQ(counts.ThickLines, 7u) << "the line stays";

    AddSpline({0.0, 0.0, 190.0}, 8);
    EXPECT_EQ(Render(gizmo).Markers, 8u) << "knots of 0.1 m at 190 m are over a quarter pixel";

    gizmo.SetSelectionQuery([far] { return far; });
    EXPECT_EQ(Render(gizmo).Markers, 16u) << "a selected spline shows every knot";

    gizmo.SetSelectionQuery({});
    SplineEditorSettings::Get().SetConstantScreenSize(true);
    EXPECT_EQ(Render(gizmo).Markers, 16u) << "a constant screen size never falls under it";
}

// The overlay keeps the points of an unselected spline until an edit is published or the entity moves, and reads the
// points of a selected one on each frame, because a drag writes them before it publishes.
TEST_F(SplineSceneGizmoCostTests, AnUnselectedSplineIsPlacedAgainOnlyWhenItChanges)
{
    SplineSceneGizmo gizmo(*m_World, &GameEngine::TestUtils::StoppedClock);
    const ECS::EntityHandle spline = AddSpline({0.0, 0.0, 20.0}, 3);
    Render(gizmo);
    EXPECT_NEAR(HighestPoint(), 0.0f, 1e-4f);

    DataOf(spline)->Points[1].Position.y = 2.0f;
    Render(gizmo);
    EXPECT_NEAR(HighestPoint(), 0.0f, 1e-4f) << "the overlay read the points of a spline that did not change";

    const auto* component = m_World->GetComponent<Components::SplineComponent>(spline);
    SplineECS::SplineService::Get().RebuildCache(
        SplineECS::SplineHandle(component->SplineDataIndex, component->SplineDataGeneration));
    Render(gizmo);
    EXPECT_NEAR(HighestPoint(), 2.0f, 1e-4f) << "a published edit did not show";

    m_World->GetComponentForWrite<Components::WorldTransform>(spline)->Position.Y = 3.0;
    Render(gizmo);
    EXPECT_NEAR(HighestPoint(), 5.0f, 1e-4f) << "a move did not show";

    gizmo.SetSelectionQuery([spline] { return spline; });
    DataOf(spline)->Points[1].Position.y = 4.0f;
    Render(gizmo);
    EXPECT_NEAR(HighestPoint(), 7.0f, 1e-4f) << "a drag of the selected spline did not show in its frame";
}

// A scene of 350 splines with 46 knots each: one marker for each knot, one line for each segment, and no allocation
// after the first frames.
TEST_F(SplineSceneGizmoCostTests, ASceneOfSplinesDrawsInstancesAndAllocatesNothing)
{
    constexpr std::uint32_t kSplines = 350;
    constexpr std::uint32_t kKnots = 46;
    for (std::uint32_t i = 0; i < kSplines; ++i)
        AddSpline({-23.0, static_cast<double>(i) * 0.1 - 17.0, 40.0}, kKnots);
    SplineSceneGizmo gizmo(*m_World, &GameEngine::TestUtils::StoppedClock);
    Render(gizmo);
    Render(gizmo);
    DrawnCounts counts;
    std::uint64_t allocations = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        counts = Render(gizmo);
        allocations = scope.Count();
    }
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ(counts.Markers, static_cast<std::size_t>(kSplines) * kKnots);
    EXPECT_EQ(counts.ThickLines, static_cast<std::size_t>(kSplines) * (kKnots - 1u));
}
