#pragma once
#include "Types/Types.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "ECS/ECS.h"
#include "ECS/RequiredComponents.h"
#include <type_traits>

namespace GameEngine::Components
{

/// What an agent's body does while it has no order and stands in the way of another agent. No Cells is for a grid
/// surface only: on a Mesh surface it acts as Steps Aside.
enum class NavigationGridBody : uint8
{
    /// With no order, it steps aside for an agent whose way it closes, then walks back. On a grid it holds its cells.
    StepsAside = 0,
    /// With no order, it keeps its place: agents whose way it closes wait. On a grid it holds its cells.
    HoldsPlace = 1,
    /// On a grid, the body holds no cell: other agents walk through it and do not wait for it. It still waits for theirs.
    NoCells = 2,
};

// An entity that walks a NavigationSurface. Navigation::SetDestination orders it; NavigationMovementSystem
// moves its Transform and turns it about +Y, so a physics body on it must be kinematic.
struct NavigationAgent
{
    // The entity whose NavigationSurface the agent walks. Empty: the only surface in the scene.
    // @ge-tooltip The entity whose Navigation Surface the agent walks. Empty: the only surface in the scene.
    ECS::EntityHandle Surface{};

    // Configuration: a write reaches the agent within two steps, also mid-walk; SmoothPaths waits for the next path solve
    // @ge-tooltip Meters per second at full speed.
    // @ge-range 0
    float32 Speed = 3.5f;
    // @ge-tooltip Meters per second squared: how fast the agent reaches its speed and changes its direction.
    // @ge-range 0
    float32 Acceleration = 8.0f;
    // @ge-tooltip Degrees per second. How fast the agent turns about up to face the way it moves. 0: navigation does not turn it.
    // @ge-range 0
    float32 TurnSpeed = 360.0f;
    // @ge-tooltip Meters. The agent counts a corner of its path as reached this close to it.
    // @ge-range 0
    float32 StoppingDistance = 0.1f;
    // @ge-tooltip Meters. The agent's size for avoidance and for the cells it holds on a grid.
    // @ge-range 0.01
    float32 Radius = 0.5f;
    // @ge-tooltip Meters. How far above and below the agent a path looks for the surface.
    // @ge-range 0.01
    float32 Height = 2.0f;
    // @ge-tooltip Cut the corners of a grid path where the way between them is clear.
    bool SmoothPaths = true;

    // Obstacle avoidance config
    // @ge-tooltip 0 to 3. Higher looks at more ways around other agents and costs more.
    // @ge-range 0 3
    uint8 AvoidanceQuality = 3;
    // Body config, in the padding after AvoidanceQuality.
    // @ge-label Body
    // @ge-tooltip Steps Aside: with no order, it steps aside and walks back. Holds Place: with no order, it keeps its place. No Cells: on a grid surface, other agents walk through it.
    NavigationGridBody GridBody = NavigationGridBody::StepsAside;
    // @ge-tooltip How strongly the agent keeps apart from agents near it.
    // @ge-range 0
    float32 SeparationWeight = 2.0f;

    // Replan config
    // @ge-tooltip Seconds between solves of a path the agent walks, so it follows changes on the way. 0: solve once.
    // @ge-range 0
    float32 ReplanInterval = 2.0f;
};

static_assert(std::is_trivially_copyable_v<NavigationAgent>);
static_assert(std::is_standard_layout_v<NavigationAgent>);

} // namespace GameEngine::Components

namespace GameEngine::ECS::Detail
{

template<>
struct RequiredComponents<GameEngine::Components::NavigationAgent>
{
    using type = TypeList<GameEngine::Components::NavigationAgentState>;
};

} // namespace GameEngine::ECS::Detail
