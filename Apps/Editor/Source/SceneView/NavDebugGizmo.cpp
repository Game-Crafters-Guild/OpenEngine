#include "SceneView/NavDebugGizmo.h"
#include "Core/CpuProfiler.h"
#include "PathfindingECS/NavigationService.h"

#include <array>

namespace GameEngine::Editor::SceneTools
{

void NavDebugGizmo::Render(GizmoRenderContext& context)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.NavigationDebug");
    if (!PathfindingECS::NavigationService::IsInitialized())
        return;

    // The debug data holds exact world positions: each point narrows once into the drawn frame.
    const auto& debugData = PathfindingECS::NavigationService::GetDebugData();

    // Draw debug lines (grids, paths, agent radii, reservations)
    for (const auto& line : debugData.Lines)
        context.DrawColoredLine(context.ToDrawFrame(line.From), context.ToDrawFrame(line.To), line.DrawColor);

    // Draw debug triangles (navmesh faces)
    if (!debugData.Triangles.empty())
    {
        // DrawTriangles takes one color per call; the triangle groups batch the calls of one color.
        context.SetTriangleLayer(1); // transparent layer for overlay

        for (const auto& triangle : debugData.Triangles)
        {
            const std::array<GizmoPoint, 3> vertices = {context.ToDrawFrame(triangle.A),
                                                        context.ToDrawFrame(triangle.B),
                                                        context.ToDrawFrame(triangle.C)};
            context.DrawTriangles(vertices.data(), vertices.size(), triangle.DrawColor);
        }
    }
}

} // namespace GameEngine::Editor::SceneTools
