// The Spline inspector's Resample Tolerance row: the simplify measures the spline's samples in world units, so a
// straight spline 300 km out keeps only its two ends at a 10 mm tolerance.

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
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"
#include "UIElementSearch.h"

#include <gtest/gtest.h>

#include <memory>

namespace GameEngine
{
namespace
{

using EditorTesting::FindFirst;
using EditorTesting::FindLabel;

class SplineInspectorResampleTest : public ::testing::Test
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
        if (m_OwnsSplines)
            SplineECS::SplineService::Shutdown();
    }

    ECS::World m_World;
    bool m_OwnsSplines = false;
};

} // namespace

// Five collinear knots on a diagonal, on an entity 300 km out: a 10 mm tolerance keeps the two ends. The samples
// are measured from the entity's sector, so they lie on the line within a few micrometers.
TEST_F(SplineInspectorResampleTest, AStraightSpline300KmOutKeepsItsTwoEndsAtATenMillimeterTolerance)
{
    SplineECS::SplineService& splines = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle handle = splines.CreateSpline(Spline::SplineType::Linear, false);
    Spline::SplineData* data = splines.GetSplineData(handle);
    ASSERT_NE(data, nullptr);
    for (int knot = 0; knot < 5; ++knot)
        data->AddPoint(Mathematics::Vector3(10.0f * static_cast<float>(knot), 0.0f, 7.0f * static_cast<float>(knot)),
                       1.0f);
    splines.RebuildCache(handle);

    const ECS::EntityHandle entity = m_World.CreateEntity();
    Components::SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    m_World.AddComponentImmediate(entity, spline);
    Components::Transform local{};
    local.Position = Mathematics::WorldPosition{300000.012, 0.0, 300000.007};
    m_World.AddComponentImmediate(entity, local);
    Components::WorldTransform placed{};
    placed.Position = local.Position;
    m_World.AddComponentImmediate(entity, placed);

    UIElement parent;
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::SplineComponent>();
    ASSERT_NE(inspector, nullptr);
    InspectorContext context;
    context.Parent = &parent;
    context.World = &m_World;
    context.Entity = entity;
    (*inspector)(context);

    Label* label = FindLabel(parent, "Resample Tolerance");
    ASSERT_NE(label, nullptr) << "the Spline inspector has no Resample Tolerance row";
    // The label stands in its own cell: the row is the cell's parent.
    UIElement* row = label->GetParent() ? label->GetParent()->GetParent() : nullptr;
    ASSERT_NE(row, nullptr);
    FloatField* tolerance = FindFirst<FloatField>(*row);
    ASSERT_NE(tolerance, nullptr);
    tolerance->SetValueWithoutNotify(0.01f);
    tolerance->NotifyValueChanged();

    EXPECT_EQ(splines.GetSplineData(handle)->Points.size(), 2u)
        << "the samples of the straight spline do not lie on one line in the simplify";
    splines.DestroySpline(handle);
}

} // namespace GameEngine
