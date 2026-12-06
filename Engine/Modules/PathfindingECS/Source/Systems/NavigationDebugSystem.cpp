#include "PathfindingECS/Systems/NavigationDebugSystem.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"
#include "Components/Navigation/NavigationAgent.h"
#include "PathfindingECS/Components/NavigationAgentState.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/Components/NavigationDebugSettings.h"
#include "Components/Transform.h"
#include "ECS/Query.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/GridMap.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/PathBuffer.h"
#include "Pathfinding/PathfindingTypes.h"
#include "Mathematics/VectorOps.h"

#include <cmath>

namespace GameEngine::PathfindingECS
{

namespace
{

constexpr uint32 kCircleSegments = 16;

// Meters that the debug drawing floats above what it marks, so that it does not z-fight with it.
constexpr float32 kGridLift = 0.01f;
constexpr float32 kNavMeshLift = 0.02f;
constexpr float32 kPathLift = 0.05f;
constexpr float32 kAgentCircleLift = 0.05f;

// The four lifted corners of a grid cell, on the cell's minimum and maximum x and z.
struct CellCorners
{
    Mathematics::WorldPosition MinXMinZ;
    Mathematics::WorldPosition MaxXMinZ;
    Mathematics::WorldPosition MinXMaxZ;
    Mathematics::WorldPosition MaxXMaxZ;
};

// Each corner is the cell's exact center plus its 32-bit offset, added in double.
CellCorners LiftedCellCorners(const Pathfinding::GridMap& gridMap, uint32 cellX, uint32 cellZ)
{
    const Mathematics::WorldPosition center = gridMap.GetSettings().ToWorld(gridMap.CellCenter(cellX, cellZ));
    const float32 halfCell = gridMap.GetSettings().CellSize * 0.5f;
    return {center + Mathematics::Vector3(-halfCell, kGridLift, -halfCell),
            center + Mathematics::Vector3(halfCell, kGridLift, -halfCell),
            center + Mathematics::Vector3(-halfCell, kGridLift, halfCell),
            center + Mathematics::Vector3(halfCell, kGridLift, halfCell)};
}

void AddGridTopologyLines(NavDebugData& debugData,
                          const Pathfinding::GridMap& gridMap,
                          bool showCosts)
{
    const auto& settings = gridMap.GetSettings();

    for (uint32 cz = 0; cz < settings.Depth; ++cz)
    {
        for (uint32 cx = 0; cx < settings.Width; ++cx)
        {
            // Determine color based on cell state
            float32 r = 0.0f, g = 0.0f, b = 0.0f, a = 0.5f;

            if (gridMap.IsCellBlocked(cx, cz))
            {
                r = 0.5f; g = 0.5f; b = 0.5f; a = 0.7f; // Gray for blocked
            }
            else if (showCosts)
            {
                float32 cost = gridMap.GetCellCost(cx, cz);
                if (cost <= 1.0f)
                {
                    r = 0.0f; g = 0.8f; b = 0.0f; // Green for low cost
                }
                else if (cost <= 3.0f)
                {
                    float32 t = (cost - 1.0f) / 2.0f;
                    r = t; g = 0.8f * (1.0f - t * 0.5f); b = 0.0f; // Yellow
                }
                else
                {
                    r = 0.8f; g = 0.0f; b = 0.0f; // Red for high cost
                }
            }
            else
            {
                r = 0.3f; g = 0.6f; b = 0.3f; // Default green
            }

            // Draw cell edges only on boundary or between different-cost neighbors
            bool drawTop = (cz == 0);
            bool drawBottom = (cz == settings.Depth - 1);
            bool drawLeft = (cx == 0);
            bool drawRight = (cx == settings.Width - 1);

            if (!drawTop && cz > 0)
            {
                float32 neighborCost = gridMap.GetCellCost(cx, cz - 1);
                bool neighborBlocked = gridMap.IsCellBlocked(cx, cz - 1);
                if (neighborBlocked != gridMap.IsCellBlocked(cx, cz) ||
                    std::fabs(neighborCost - gridMap.GetCellCost(cx, cz)) > 0.5f)
                    drawTop = true;
            }
            if (!drawBottom && cz + 1 < settings.Depth)
            {
                float32 neighborCost = gridMap.GetCellCost(cx, cz + 1);
                bool neighborBlocked = gridMap.IsCellBlocked(cx, cz + 1);
                if (neighborBlocked != gridMap.IsCellBlocked(cx, cz) ||
                    std::fabs(neighborCost - gridMap.GetCellCost(cx, cz)) > 0.5f)
                    drawBottom = true;
            }
            if (!drawLeft && cx > 0)
            {
                float32 neighborCost = gridMap.GetCellCost(cx - 1, cz);
                bool neighborBlocked = gridMap.IsCellBlocked(cx - 1, cz);
                if (neighborBlocked != gridMap.IsCellBlocked(cx, cz) ||
                    std::fabs(neighborCost - gridMap.GetCellCost(cx, cz)) > 0.5f)
                    drawLeft = true;
            }
            if (!drawRight && cx + 1 < settings.Width)
            {
                float32 neighborCost = gridMap.GetCellCost(cx + 1, cz);
                bool neighborBlocked = gridMap.IsCellBlocked(cx + 1, cz);
                if (neighborBlocked != gridMap.IsCellBlocked(cx, cz) ||
                    std::fabs(neighborCost - gridMap.GetCellCost(cx, cz)) > 0.5f)
                    drawRight = true;
            }

            const CellCorners corners = LiftedCellCorners(gridMap, cx, cz);
            const Color color(r, g, b, a);
            if (drawTop)
                debugData.CachedLines.push_back({corners.MinXMinZ, corners.MaxXMinZ, color});
            if (drawBottom)
                debugData.CachedLines.push_back({corners.MinXMaxZ, corners.MaxXMaxZ, color});
            if (drawLeft)
                debugData.CachedLines.push_back({corners.MinXMinZ, corners.MinXMaxZ, color});
            if (drawRight)
                debugData.CachedLines.push_back({corners.MaxXMinZ, corners.MaxXMaxZ, color});
        }
    }
}

// Each cell that a walker holds. The movement system ends each step with a sweep of the stamps that expired on its
// clock, so every stamp left in the grid is live.
void AddGridReservationLines(NavDebugData& debugData, const Pathfinding::GridMap& gridMap)
{
    const auto& settings = gridMap.GetSettings();

    for (uint32 cz = 0; cz < settings.Depth; ++cz)
    {
        for (uint32 cx = 0; cx < settings.Width; ++cx)
        {
            Pathfinding::CellReservation reservation = gridMap.GetCellReservation(cx, cz);
            if (reservation.AgentId == 0)
                continue;

            // Body occupancy (bright). Lookahead reservation (dim).
            float32 rr = 1.0f;
            float32 rg = reservation.Occupancy != 0 ? 0.45f : 0.78f;
            float32 rb = reservation.Occupancy != 0 ? 0.0f : 0.2f;
            float32 ra = reservation.Occupancy != 0 ? 0.9f : 0.4f;
            const CellCorners corners = LiftedCellCorners(gridMap, cx, cz);
            const Color color(rr, rg, rb, ra);
            debugData.DynamicLines.push_back({corners.MinXMinZ, corners.MaxXMinZ, color});
            debugData.DynamicLines.push_back({corners.MaxXMinZ, corners.MaxXMaxZ, color});
            debugData.DynamicLines.push_back({corners.MaxXMaxZ, corners.MinXMaxZ, color});
            debugData.DynamicLines.push_back({corners.MinXMaxZ, corners.MinXMinZ, color});
        }
    }
}

void AddPathLines(NavDebugData& debugData,
                  const Components::NavigationAgentState& state,
                  const Pathfinding::PathBuffer& pathBuffer)
{
    Pathfinding::PathHandle pathHandle{state.PathIndex, state.PathGeneration};
    uint32 pointCount = pathBuffer.GetPointCount(pathHandle);
    if (pointCount < 2)
        return;

    // Blue line strip for path
    constexpr Color kPathColor(0.0f, 0.3f, 1.0f, 1.0f);
    const Mathematics::Vector3 lift(0.0f, kPathLift, 0.0f);

    for (uint32 i = 0; i + 1 < pointCount; ++i)
    {
        debugData.DynamicLines.push_back(
            {pathBuffer.GetPoint(pathHandle, i) + lift, pathBuffer.GetPoint(pathHandle, i + 1) + lift, kPathColor});
    }
}

// A circle of `radius` on the XZ plane around the agent's exact position: each point adds its
// 32-bit offset to the position in double.
void AddAgentRadiusCircle(NavDebugData& debugData,
                          const Mathematics::WorldPosition& position,
                          float32 radius)
{
    // Cyan circle on the XZ plane
    constexpr Color kCircleColor(0.0f, 0.8f, 0.8f, 0.8f);

    for (uint32 i = 0; i < kCircleSegments; ++i)
    {
        float32 angle0 = (static_cast<float32>(i) / static_cast<float32>(kCircleSegments)) * 2.0f * Mathematics::Pi;
        float32 angle1 = (static_cast<float32>(i + 1) / static_cast<float32>(kCircleSegments)) * 2.0f * Mathematics::Pi;

        const Mathematics::Vector3 from(radius * std::cos(angle0), kAgentCircleLift, radius * std::sin(angle0));
        const Mathematics::Vector3 to(radius * std::cos(angle1), kAgentCircleLift, radius * std::sin(angle1));
        debugData.DynamicLines.push_back({position + from, position + to, kCircleColor});
    }
}

// A vertex of the Pathfinding module's debug mesh, lifted. That mesh holds 32-bit world values, so
// the widening is exact and keeps the module's rounding.
Mathematics::WorldPosition LiftedNavMeshVertex(const float32* vertices, uint32 index)
{
    const float32* vertex = &vertices[static_cast<size_t>(index) * 3];
    return Mathematics::WorldPosition::FromVector3(
        Mathematics::Vector3(vertex[0], vertex[1] + kNavMeshLift, vertex[2]));
}

void AddNavMeshDebugTriangles(NavDebugData& debugData,
                              const Pathfinding::DetourNavMap& navMap)
{
    uint32 vertCount = navMap.GetDebugVertexCount();
    uint32 triCount = navMap.GetDebugTriangleCount();
    const float32* verts = navMap.GetDebugVertices();
    const uint32* indices = navMap.GetDebugIndices();

    if (!verts || !indices || vertCount == 0 || triCount == 0)
        return;

    // Semi-transparent green triangles
    constexpr Color kNavMeshColor(0.0f, 0.6f, 0.2f, 0.3f);

    for (uint32 i = 0; i < triCount; ++i)
    {
        uint32 i0 = indices[i * 3 + 0];
        uint32 i1 = indices[i * 3 + 1];
        uint32 i2 = indices[i * 3 + 2];

        if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount)
            continue;

        debugData.CachedTriangles.push_back({LiftedNavMeshVertex(verts, i0), LiftedNavMeshVertex(verts, i1),
                                             LiftedNavMeshVertex(verts, i2), kNavMeshColor});
    }
}

} // anonymous namespace

void NavigationDebugSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    auto* navWorld = NavigationService::TryGet();
    if (!navWorld)
        return;

    NavDebugData& debugData = NavigationService::GetDebugData();
    debugData.Clear();

    // Find active debug settings (use first one found)
    bool showGrid = false;
    bool showNavMesh = false;
    bool showPaths = false;
    bool showAgentRadii = false;
    bool showCellCosts = false;
    bool showReservations = false;

    world.Query<ECS::Read<Components::NavigationDebugSettings>>().Each(
        [&](ECS::EntityHandle /*e*/, const Components::NavigationDebugSettings& settings)
        {
            showGrid = showGrid || settings.ShowGrid;
            showNavMesh = showNavMesh || settings.ShowNavMesh;
            showPaths = showPaths || settings.ShowPaths;
            showAgentRadii = showAgentRadii || settings.ShowAgentRadii;
            showCellCosts = showCellCosts || settings.ShowCellCosts;
            showReservations = showReservations || settings.ShowReservations;
        });

    // Early out if nothing is enabled
    if (!showGrid && !showNavMesh && !showPaths && !showAgentRadii &&
        !showCellCosts && !showReservations)
        return;

    auto& pathBuffer = navWorld->GetPathBuffer();

    // Grid visualization
    if (showGrid || showReservations || showCellCosts)
    {
        world.Query<ECS::Read<Components::NavigationSurface>>().Each(
            [&](ECS::EntityHandle, const Components::NavigationSurface& source)
            {
                auto* gridMap = ResolveNavigationSurfaceGrid(world, source);
                if (!gridMap)
                    return;

                // A re-bake replaces the grid behind the same handle, so the bake version is part of
                // what the cached lines were drawn from.
                uint64 key = (static_cast<uint64>(source.NavMapGeneration) << 32) | source.NavMapIndex;
                uint32 currentVersion = gridMap->GetTopologyVersion() + (static_cast<uint32>(source.BakeVersion) << 16);
                const uint32* cachedVersion = m_GridVersionCache.Find(key);
                bool needsRegen = (!cachedVersion ||
                                   *cachedVersion != currentVersion ||
                                   m_LastShowCosts != showCellCosts);

                if (needsRegen && (showGrid || showCellCosts))
                {
                    debugData.ClearCached();
                    AddGridTopologyLines(debugData, *gridMap, showCellCosts);
                    m_GridVersionCache.InsertOrAssign(key, currentVersion);
                }

                if (showReservations)
                {
                    AddGridReservationLines(debugData, *gridMap);
                }
            });
        m_LastShowCosts = showCellCosts;
    }

    // NavMesh visualization
    if (showNavMesh)
    {
        world.Query<ECS::Read<Components::NavigationSurface>>().Each(
            [&](ECS::EntityHandle /*e*/, const Components::NavigationSurface& source)
            {
                auto* detourMap = ResolveNavigationSurfaceMesh(world, source);
                if (detourMap && detourMap->IsBuilt())
                {
                    AddNavMeshDebugTriangles(debugData, *detourMap);
                }
            });
    }

    // Path and agent visualization
    if (showPaths || showAgentRadii)
    {
        world.Query<ECS::Read<Components::NavigationAgent>,
                    ECS::Read<Components::NavigationAgentState>,
                    ECS::Read<Components::WorldTransform>>().Each(
            [&](ECS::EntityHandle /*e*/, const Components::NavigationAgent& agent,
                const Components::NavigationAgentState& state,
                const Components::WorldTransform& wt)
            {
                if (showPaths)
                {
                    const Pathfinding::PathStatus status = state.Status;
                    if (status == Pathfinding::PathStatus::Complete ||
                        status == Pathfinding::PathStatus::Partial)
                    {
                        AddPathLines(debugData, state, pathBuffer);
                    }
                }

                if (showAgentRadii)
                {
                    AddAgentRadiusCircle(debugData, wt.GetPosition(), agent.Radius);
                }
            });
    }

    debugData.Finalize();
}

} // namespace GameEngine::PathfindingECS
