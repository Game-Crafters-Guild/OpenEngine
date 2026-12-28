#pragma once

#include "AssetCore/GUID.h"
#include "Mathematics/WorldPosition.h"
#include "NavigationBakeExtent.h"
#include "NavigationBounds.h"
#include "NavigationGeometrySources.h"
#include "NavigationStaticGeometry.h"
#include "NavigationTerrainSource.h"
#include "NavigationTriangles.h"
#include "Types/Types.h"

#include <atomic>
#include <vector>

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Components
{
struct NavigationSurface;
enum class NavigationSurfaceMode : uint8;
} // namespace GameEngine::Components

namespace GameEngine::Rendering
{
class MeshGPURegistry;
} // namespace GameEngine::Rendering

namespace JobSystem
{
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine::PathfindingECS
{

// `meshes` supplies the kept CPU copy of each generated mesh a renderer with no model draws; null
// reads none. The snapshot can run in an ECS wave on a job: it copies the mesh owners it needs under
// one TableScope, then, with no lock, copies the triangles of each model mesh and references the rest.
NavigationGeometrySources SnapshotNavigationGeometrySources(ECS::World& world, const Rendering::MeshGPURegistry* meshes);

// The frame in which a bake reads the sources to fit its bounds to them: the minimum corner of their
// positions, so the fitted box is the same about the sources wherever they are; with no source, the
// world origin.
Mathematics::WorldPosition NavigationFittingOrigin(const NavigationGeometrySources& sources);

// Every instance as one item, in order, spread over `pool` (null: on the caller). A vertex is the pose's
// basis times the local vertex, plus the pose's position minus `origin`, subtracted in double. A chunk that
// starts once `cancelled` is set (null: never) is skipped, and then the geometry is empty: no triangle, no item
// and no spatial index. The caller that set the flag drops it.
NavigationStaticGeometry BuildNavigationStaticGeometry(const NavigationGeometrySources& sources,
                                                       const Mathematics::WorldPosition& origin,
                                                       JobSystem::WorkStealingThreadPool* pool,
                                                       const std::atomic<bool>* cancelled);

// SnapshotNavigationGeometrySources and BuildNavigationStaticGeometry on the caller.
NavigationStaticGeometry GatherNavigationStaticGeometry(ECS::World& world, const Rendering::MeshGPURegistry* meshes,
                                                        const Mathematics::WorldPosition& origin);

// The box of the triangles of `sources`: the bounds of a fitted surface with no planar terrain; empty with no
// triangle. Builds them in NavigationFittingOrigin's frame, spread over `pool`; empty when a chunk of the build
// saw `cancelled` set.
NavigationBounds FitNavigationBoundsToSources(const NavigationGeometrySources& sources,
                                              JobSystem::WorkStealingThreadPool* pool,
                                              const std::atomic<bool>* cancelled);

// Tests only: where the bake code calls the bake hook.
enum class BakeHookPoint : uint8
{
    GeometryBuild,       // A mesh bake's geometry job and a bounds fit, before they build the static triangles.
    StaticTriangleChunk, // Each chunk of the static triangle build, before it reads the cancel flag.
    SlopeChunk,          // Each chunk of the grid bake's slope pass, before it reads the cancel flag.
    ModelScan            // FindUnloadedNavigationModels, on the thread of the update.
};
// Tests only: when set, the bake code calls it at each BakeHookPoint; a throw from it in a bake job fails that job.
void SetBakeHookForTests(void (*hook)(BakeHookPoint point));
// Calls the hook SetBakeHookForTests set, if any.
void CallBakeHookForTests(BakeHookPoint point);

// The mesh registry of the engine's renderer, or null when no renderer runs.
const Rendering::MeshGPURegistry* FindEngineMeshRegistry();

// A model that is not resident, and the first mesh renderer that shows it.
struct UnloadedNavigationModel
{
    GUID Model;
    ECS::EntityHandle Entity;
};

// Fills `found` with the models the mesh renderers GatherNavigationStaticGeometry reads show that are not
// resident, each once. Primitives and generated meshes have no asset behind them and are never listed. Reads every
// mesh renderer of `world`. `found` keeps its storage, so a scan of the same models again allocates nothing.
void FindUnloadedNavigationModels(ECS::World& world, std::vector<UnloadedNavigationModel>& found);

// `surfaceTransform` is the navigation surface's transform; null reads the terrain under the world origin.
NavigationTerrainSource ResolveNavigationTerrainSource(ECS::World& world,
                                                       const Components::WorldTransform* surfaceTransform);

// Appends the quads of every `stride`-th lattice corner touching the XZ rectangle to `out`, each at the
// terrain's finest height. The rectangle and the vertices are offsets from `origin` in meters. False when a
// corner has no finest height on the CPU yet: `outWaitPoint` is that corner and `out` is left as it was.
bool AppendTerrainLattice(const NavigationTerrainSource& terrain, const Mathematics::WorldPosition& origin,
                          float32 minX, float32 minZ, float32 maxX, float32 maxZ, uint32 stride,
                          NavigationTriangles& out, Mathematics::WorldPosition& outWaitPoint);

// The box a surface covers: its explicit bounds around the entity (`transform` may be null), or,
// fitted, the planar terrain's footprint, else the box of `geometry`, which holds everything the
// bake reads.
NavigationBounds NavigationSurfaceBounds(const Components::NavigationSurface& surface,
                                         const Components::WorldTransform* transform,
                                         const NavigationTerrainSource& terrain,
                                         const NavigationStaticGeometry& geometry);

// Cells of `cellSize` that cover `length` meters: at least one.
uint32 NavigationCellsAlong(float32 length, float32 cellSize);

// The tiles or grid cells that a bake of `surface` lays over the X and Z extent of `bounds`.
NavigationBakeExtent NavigationBakeExtentOf(const Components::NavigationSurface& surface,
                                            const NavigationBounds& bounds);

// Lattice corners to step per vertex so the terrain is not sampled much finer than `cellSize`.
uint32 TerrainLatticeStride(const NavigationTerrainSource& terrain, float32 cellSize);

} // namespace GameEngine::PathfindingECS
