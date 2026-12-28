#include "SceneView/LightGizmo.h"

#include "Components/Rendering/Light.h"
#include "Components/Transform.h"
#include "DrawnGizmoPoints.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "GizmoTestView.h"
#include "Memory/AllocationCountScope.h"
#include "SceneView/Gizmos/GizmoOverlayStreams.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Editor::SceneTools;
using Components::Light;
using Components::LightType;
using Editor::TestStubs::DrawnGizmoPoints;
using Editor::TestStubs::MakeGizmoTestView;
using Mathematics::Vector3;
using Mathematics::WorldPosition;

namespace
{

constexpr Rendering::ViewId kView = 9301;
const Vector3 kForward(0.0f, 0.0f, 1.0f);

class LightGizmoTests : public ::testing::Test
{
protected:
    void TearDown() override { ReleaseGizmoGroups(kView); }

    ECS::EntityHandle AddLight(LightType type, const WorldPosition& position, float range = 10.0f)
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        Components::WorldTransform transform{};
        transform.Position = position;
        m_World.AddComponentImmediate(entity, transform);
        Light light{};
        light.Type = type;
        light.Range = range;
        light.InnerAngle = 0.3f;
        light.OuterAngle = 0.6f;
        m_World.AddComponentImmediate(entity, light);
        return entity;
    }

    // One frame of the light gizmo from the world origin, looking along +Z.
    void Render()
    {
        Editor::TestStubs::ResetDrawnGizmos(kView);
        const WorldPosition eye{};
        GizmoRenderContext context(kView, kView, MakeGizmoTestView(eye, kForward), &eye, nullptr, &m_World);
        m_Gizmo.Render(context);
    }

    static std::size_t InstanceCount()
    {
        std::size_t count = 0;
        if (const auto* groups = GetGizmoShapeGroups(kView))
            for (const GizmoShapeGroup& group : *groups)
                count += group.Instances.size();
        return count;
    }

    ECS::World m_World;
    LightGizmo m_Gizmo;
};

} // namespace

// Each light costs one instance for each shape it shows, and no light writes a vertex: the shapes are uploaded once.
TEST_F(LightGizmoTests, ALightDrawsOneInstanceForEachShapeItShows)
{
    AddLight(LightType::Point, {0.0, 0.0, 20.0}); // the bulb and the range sphere
    Render();
    EXPECT_EQ(InstanceCount(), 2u);
    AddLight(LightType::Spot, {2.0, 0.0, 20.0}); // the flashlight and two cones
    Render();
    EXPECT_EQ(InstanceCount(), 5u);
    const ECS::EntityHandle sun = AddLight(LightType::Directional, {4.0, 0.0, 20.0}); // the sun; its aim on selection
    AddLight(LightType::Area, {6.0, 0.0, 20.0});                                      // the emitter and its aim
    AddLight(LightType::Ambient, {8.0, 0.0, 20.0});                                   // the half sun
    Render();
    EXPECT_EQ(InstanceCount(), 9u);
    m_Gizmo.SetSelection({sun});
    Render();
    EXPECT_EQ(InstanceCount(), 10u);
    EXPECT_EQ(GetGizmoLineGroups(kView), nullptr) << "a light wrote its own line vertices";
    EXPECT_EQ(GetGizmoTriangleGroups(kView), nullptr);
}

// A light behind the camera draws nothing. A light whose icon is outside the view still draws the range sphere that
// reaches into it.
TEST_F(LightGizmoTests, OnlyShapesInTheViewDraw)
{
    AddLight(LightType::Point, {0.0, 0.0, -30.0}, 10.0f);
    AddLight(LightType::Spot, {0.0, 0.0, -30.0}, 10.0f);
    Render();
    EXPECT_EQ(InstanceCount(), 0u) << "a light behind the camera drew";

    AddLight(LightType::Point, {0.0, 0.0, -30.0}, 40.0f);
    Render();
    EXPECT_EQ(InstanceCount(), 1u) << "the range sphere around the camera draws and its icon does not";
}

// A bulb draws while its tip, 0.95 icon radii above the light, is in the view, though the light itself is outside it.
TEST_F(LightGizmoTests, ABulbThatReachesIntoTheViewDraws)
{
    // The view's lower edge is the plane y = -z, and its normal is the up axis of a bulb that stands on it.
    const Vector3 onTheEdge(0.0f, -20.0f, 20.0f);
    const Vector3 intoTheView = Vector3(0.0f, 1.0f, 1.0f).NormalizeOrZero();
    const float iconRadius = ComputeGizmoIconWorldRadius(onTheEdge, 0.0f);
    AddLight(LightType::Point, WorldPosition{} + (onTheEdge - intoTheView * (iconRadius * 1.1f)), 0.0f);
    Render();
    EXPECT_EQ(InstanceCount(), 0u) << "a bulb outside the view drew";

    AddLight(LightType::Point, WorldPosition{} + (onTheEdge - intoTheView * (iconRadius * 0.9f)), 0.0f);
    Render();
    EXPECT_EQ(InstanceCount(), 1u) << "a bulb whose tip is in the view did not draw";
}

// The range sphere passes through every distance the light reaches, and the bulb stands in the plane that faces the
// camera at the icon's radius.
TEST_F(LightGizmoTests, TheRangeSphereAndTheIconHaveTheirSizes)
{
    constexpr float kRange = 7.5f;
    AddLight(LightType::Point, {3.0, 1.0, 20.0}, kRange);
    Render();
    const Vector3 light(3.0f, 1.0f, 20.0f);
    const float iconRadius = ComputeGizmoIconWorldRadius(light, 0.0f);
    std::size_t rangePoints = 0;
    std::size_t iconPoints = 0;
    float iconReach = 0.0f;
    for (const auto& point : DrawnGizmoPoints(kView))
    {
        const Vector3 offset = point.Position - light;
        if (offset.Length() > kRange * 0.5f)
        {
            EXPECT_NEAR(offset.Length(), kRange, 1e-4f);
            ++rangePoints;
            continue;
        }
        EXPECT_NEAR(Vector3::Dot(offset, light.NormalizeOrZero()), 0.0f, 1e-4f) << "an icon point off its plane";
        iconReach = std::max(iconReach, offset.Length());
        ++iconPoints;
    }
    EXPECT_EQ(rangePoints, 3u * 32u * 2u);
    EXPECT_GT(iconPoints, 0u);
    EXPECT_NEAR(iconReach, iconRadius * std::hypot(0.12f, 0.95f), iconRadius * 0.02f);
}

// A scene with a thousand point lights in the view uploads two instances for each light and the two shapes once, and
// allocates nothing after the first frames.
TEST_F(LightGizmoTests, AThousandLightsUploadTheirInstancesAndAllocateNothing)
{
    constexpr std::size_t kLights = 1000;
    for (std::size_t i = 0; i < kLights; ++i)
        AddLight(LightType::Point, {static_cast<double>(i % 40) - 20.0, static_cast<double>(i / 40) - 12.0, 60.0});
    Render();
    Render();
    std::uint64_t allocations = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        Render();
        allocations = scope.Count();
    }
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ(InstanceCount(), 2u * kLights);

    const GizmoOverlayStreams streams(kView);
    constexpr std::size_t kBytesForInstances = 2u * kLights * sizeof(GizmoShapeInstance);
    constexpr std::size_t kBytesForBothShapes = 8192;
    EXPECT_GE(streams.GetByteSize(), kBytesForInstances);
    EXPECT_LE(streams.GetByteSize(), kBytesForInstances + kBytesForBothShapes);
    EXPECT_EQ(streams.GetLineDrawCount(), 2u) << "one draw for each shape, whatever the lights' colors";
}
