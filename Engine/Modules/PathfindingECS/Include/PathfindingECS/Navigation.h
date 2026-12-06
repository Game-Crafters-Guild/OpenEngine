#pragma once

#include "ECS/ECS.h"
#include "Components/Navigation/NavigationSource.h"
#include "Types/Types.h"

#include <string>
#include <vector>

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Components
{
struct NavigationSurface;
} // namespace GameEngine::Components

namespace GameEngine::Mathematics
{
struct WorldPosition;
} // namespace GameEngine::Mathematics

// The editor's, the tools' and the engine's view of a NavigationSurface: what a bake reads, its state as
// text, its box, and its baked tiles as a file; and an agent's order, also as text. What a game calls is
// in PathfindingECS/NavigationScriptApi.h.
namespace GameEngine::Navigation
{

struct AgentStatus;

/// What a bake reads from an entity besides the terrain.
enum class BakeSourceKind : uint8
{
    /// A box, sphere, capsule or plane collider on a Static physics body.
    Collider = 0,
    /// The mesh a MeshRenderer shows: a model submesh or a primitive.
    Mesh = 1,
};

/// One source a bake reads. For a mesh, Policy is the NavigationSource policy that admitted it, Auto
/// or Include (an excluded mesh is never listed). A collider keeps its own rule and has no policy:
/// Policy holds Auto.
struct BakeSource
{
    ECS::EntityHandle Entity;
    BakeSourceKind Kind = BakeSourceKind::Collider;
    Components::NavigationSourcePolicy Policy = Components::NavigationSourcePolicy::Auto;
};

/// Lists in `out` every collider and mesh a bake of the NavigationSurface on `surface` reads inside
/// its bounds, each entity once per kind, in the order the bake gathers them. Gathered, so not for
/// every frame. False, with `out` empty, when the entity has no NavigationSurface.
bool ListBakeSources(ECS::World& world, ECS::EntityHandle surface, std::vector<BakeSource>& out);

/// The order of the entity's NavigationAgent, as GetStatus gives it, for code that holds the world
/// read only: for example an AI task on a job thread while no system writes the agents.
AgentStatus ReadAgentStatus(const ECS::World& world, ECS::EntityHandle agent);

/// An agent's order (GetStatus) as one line of text, for example "Walking", "Waiting: the surface is
/// baking, 212 tiles left" or "Failed: no walkable route to the destination". A reason names what to
/// change.
std::string FormatAgentStatus(const AgentStatus& status);

/// The surface's bake state as one line of text, for example "Baking: 212 of 1,024 tiles",
/// "Baking: 65,536 cells" or "Baked: 1,024 tiles, 1,948 polygons, 0.5 MiB, version 12". A failure
/// names what to change.
std::string FormatBakeStatus(const Components::NavigationSurface& surface);

/// The box the NavigationSurface on `surface` covers, in world meters: its explicit bounds (exact), or, with Fit
/// Bounds, the planar terrain's footprint (a 32-bit corner), else what a bake reads (gathered; exact in Mesh mode,
/// 32-bit values in Grid mode). False when the entity has no surface or the box is empty.
bool SurfaceBounds(ECS::World& world, ECS::EntityHandle surface, Mathematics::WorldPosition& outMin,
                   Mathematics::WorldPosition& outMax);

/// What a bake of `surface` over the box from `min` to `max` makes, as the bake counts it: mesh
/// tiles in Mesh mode, grid cells in Grid mode.
uint64 BakeUnitCount(const Components::NavigationSurface& surface, const Mathematics::WorldPosition& min,
                     const Mathematics::WorldPosition& max);

/// The baked tiles of the mesh surface on `surface`, with their content hashes, as the bytes of a
/// .navsurface file: what the editor writes beside the scene for the surface's BakedData. False,
/// with `out` empty, when the entity has no mesh surface whose bake is complete.
bool WriteBakedSurface(ECS::World& world, ECS::EntityHandle surface, std::vector<uint8>& out);

} // namespace GameEngine::Navigation
