// The navigation debug gizmo far from the world origin: the debug data that NavigationDebugSystem
// writes draws through the gizmo context in the view's render-origin frame, on the agent.

#include <gtest/gtest.h>

#include "Components/Navigation/NavigationAgent.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "GizmoTestCamera.h"
#include "Mathematics/WorldPosition.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "PathfindingECS/Components/NavigationDebugSettings.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationDebugSystem.h"
#include "SceneView/NavDebugGizmo.h"
#include "SceneView/SceneViewGizmos.h"

#include <cmath>

using namespace GameEngine;

namespace
{

constexpr Rendering::ViewId kView = 33;
constexpr float32 kAgentRadius = 0.25f;
// Meters: under half a pixel at 2 m from the eye (2.1 mm per pixel at a 60 degree field of view, 1,080 rows).
constexpr double kTolerance = 1.0e-3;

} // namespace

// An agent 300 km out, with no axis a 32-bit value: its radius circle draws around the agent's exact
// position, seen from 2 m. A 32-bit world position rounds each far axis by 12 mm here.
TEST(NavDebugGizmoTest, AgentRadiusCircleDrawsOnTheAgent300KmOut)
{
    if (!PathfindingECS::NavigationService::IsInitialized())
        PathfindingECS::NavigationService::Initialize();

    ECS::World world;
    Components::NavigationDebugSettings settings{};
    settings.ShowAgentRadii = true;
    world.Create(settings);

    const Mathematics::WorldPosition agentPosition{300000.012, 2.0, 300000.012};
    auto agent = world.Create();
    Components::NavigationAgent navigationAgent{};
    navigationAgent.Radius = kAgentRadius;
    agent.Set(navigationAgent);
    agent.Set(Components::NavigationAgentState{});
    Components::WorldTransform transform{};
    transform.Position = agentPosition;
    agent.Set(transform);
    world.ProcessCommands();

    PathfindingECS::NavigationDebugSystem system;
    system.Update(world, 1.0f / 60.0f);

    using namespace Editor::SceneTools;
    ResetGizmoLineGroups(kView);
    ResetGizmoTriangleGroups(kView);
    const Mathematics::WorldPosition eye = agentPosition + Mathematics::Vector3(0.0f, 1.2f, -1.6f);
    const Rendering::CameraData camera = Editor::TestStubs::MakeGizmoTestCamera(eye);
    GizmoRenderContext context(kView, kView, camera, &eye);
    NavDebugGizmo gizmo;
    gizmo.Render(context);

    // The gizmo vertices are offsets from the render origin.
    const Mathematics::WorldPosition renderOrigin =
        Mathematics::WorldPosition::FromSector(Engine::Renderer::CameraRenderOriginSector(camera), {});
    const Mathematics::Vector3F64 agentFromOrigin = agentPosition.ExactOffsetFrom(renderOrigin);

    const auto* groups = GetGizmoLineGroups(kView);
    ASSERT_NE(groups, nullptr);
    std::size_t vertexCount = 0;
    double sumX = 0.0;
    double sumZ = 0.0;
    for (const auto& group : *groups)
    {
        for (std::size_t i = 0; i + 2 < group.vertices.size(); i += 3)
        {
            const double dx = group.vertices[i] - agentFromOrigin.X;
            const double dy = group.vertices[i + 1] - agentFromOrigin.Y;
            const double dz = group.vertices[i + 2] - agentFromOrigin.Z;
            EXPECT_NEAR(std::sqrt(dx * dx + dz * dz), kAgentRadius, kTolerance) << "vertex " << vertexCount;
            EXPECT_NEAR(dy, 0.05, kTolerance) << "vertex " << vertexCount;
            sumX += dx;
            sumZ += dz;
            ++vertexCount;
        }
    }
    ASSERT_GT(vertexCount, 0u);
    // The circle's vertices are spaced evenly, so their mean is its center: the agent.
    EXPECT_NEAR(sumX / static_cast<double>(vertexCount), 0.0, kTolerance);
    EXPECT_NEAR(sumZ / static_cast<double>(vertexCount), 0.0, kTolerance);
}
