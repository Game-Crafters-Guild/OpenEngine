// The Spline section of the Inspector: its Spline Info card and its Resample Tolerance row.

#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "InspectorRegistry.h"
#include "Inspectors/Spline/SplineInspector.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "UI/Controls/CollapsibleInfoCard.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <vector>

namespace GameEngine
{
namespace
{

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

class SplineInspectorTest : public ::testing::Test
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
    }

    void SetUp() override
    {
        m_OwnsSplines = !SplineECS::SplineService::IsInitialized();
        if (m_OwnsSplines)
            SplineECS::SplineService::Initialize();
        RegisterSplineInspectors();
    }

    void TearDown() override
    {
        SplineECS::SplineService::Get().DestroySpline(m_Spline);
        if (m_OwnsSplines)
            SplineECS::SplineService::Shutdown();
    }

    // Makes an entity at `position` with an open spline of straight segments through `points`.
    void CreateSpline(const std::vector<Mathematics::Vector3>& points, const Mathematics::WorldPosition& position)
    {
        SplineECS::SplineService& splines = SplineECS::SplineService::Get();
        m_Spline = splines.CreateSpline(Spline::SplineType::Linear, false);
        for (const Mathematics::Vector3& point : points)
            Data()->AddPoint(point, 1.0f);
        splines.RebuildCache(m_Spline);

        m_Entity = m_World.CreateEntity();
        Components::SplineComponent spline{};
        spline.SplineDataIndex = m_Spline.Index();
        spline.SplineDataGeneration = m_Spline.Generation();
        m_World.AddComponentImmediate(m_Entity, spline);
        Components::Transform local{};
        local.Position = position;
        m_World.AddComponentImmediate(m_Entity, local);
        Components::WorldTransform placed{};
        placed.Position = position;
        m_World.AddComponentImmediate(m_Entity, placed);
    }

    Spline::SplineData* Data() { return SplineECS::SplineService::Get().GetSplineData(m_Spline); }

    void ShowSection()
    {
        InspectorContext context;
        context.Parent = &m_Section;
        context.World = &m_World;
        context.Entity = m_Entity;
        context.SimulationRefreshCallbacks = &m_Followers;
        (*InspectorRegistry::Get().TryGetComponentInspector<Components::SplineComponent>())(context);
    }

    ECS::World m_World;
    ECS::EntityHandle m_Entity{};
    SplineECS::SplineHandle m_Spline{};
    UIElement m_Section;
    std::vector<std::function<void()>> m_Followers;
    bool m_OwnsSplines = false;
};

} // namespace

// Five collinear knots on a diagonal, on an entity 300 km out: a 10 mm tolerance keeps the two ends. The samples
// are measured from the entity's sector, so they lie on the line within a few micrometers.
TEST_F(SplineInspectorTest, AStraightSpline300KmOutKeepsItsTwoEndsAtATenMillimeterTolerance)
{
    std::vector<Mathematics::Vector3> knots;
    for (int knot = 0; knot < 5; ++knot)
        knots.emplace_back(10.0f * static_cast<float>(knot), 0.0f, 7.0f * static_cast<float>(knot));
    CreateSpline(knots, Mathematics::WorldPosition{300000.012, 0.0, 300000.007});
    ShowSection();

    Label* label = FindLabel(m_Section, "Resample Tolerance");
    ASSERT_NE(label, nullptr) << "the Spline inspector has no Resample Tolerance row";
    // The label stands in its own cell: the row is the cell's parent.
    UIElement* row = label->GetParent() ? label->GetParent()->GetParent() : nullptr;
    ASSERT_NE(row, nullptr);
    FloatField* tolerance = FindFirst<FloatField>(*row);
    ASSERT_NE(tolerance, nullptr);
    tolerance->SetValueWithoutNotify(0.01f);
    tolerance->NotifyValueChanged();

    EXPECT_EQ(Data()->Points.size(), 2u)
        << "the samples of the straight spline do not lie on one line in the simplify";
}

// An edit in the Scene View builds no row of the section, so the card follows the spline by itself.
TEST_F(SplineInspectorTest, TheSplineInfoCardFollowsAnEditOfThePointsAndOfTheScale)
{
    CreateSpline({{0.0f, 0.0f, 0.0f}, {10.0f, 0.0f, 0.0f}, {20.0f, 0.0f, 0.0f}}, {});
    ShowSection();
    auto* card = FindFirst<EditorUI::CollapsibleInfoCard>(m_Section);
    ASSERT_NE(card, nullptr);
    EXPECT_EQ(card->GetFullText(), "Points: 3\nSegments: 2\nLength: 20.0 m");
    const auto follow = [this]
    {
        for (const std::function<void()>& follower : m_Followers)
            follower();
    };

    Data()->AddPoint({30.0f, 0.0f, 0.0f}, 1.0f);
    SplineECS::SplineService::Get().RebuildCache(m_Spline);
    follow();
    EXPECT_EQ(card->GetFullText(), "Points: 4\nSegments: 3\nLength: 30.0 m");

    m_World.GetComponentForWrite<Components::WorldTransform>(m_Entity)->Basis =
        Mathematics::Matrix3x3::FromRows({2.0f, 0.0f, 0.0f}, {0.0f, 2.0f, 0.0f}, {0.0f, 0.0f, 2.0f});
    follow();
    EXPECT_EQ(card->GetFullText(), "Points: 4\nSegments: 3\nLength: 60.0 m");
}

} // namespace GameEngine
