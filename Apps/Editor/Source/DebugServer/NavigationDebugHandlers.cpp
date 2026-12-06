#include "DebugServer/NavigationDebugHandlers.h"

#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Mathematics/WorldPosition.h"
#include "Pathfinding/NavigationWorld.h"
#include "Pathfinding/PathBuffer.h"
#include "Pathfinding/SolverScratchStatistics.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSource.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Pathfinding/DetourNavMap.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"
#include "PathfindingECS/Systems/NavigationPathfindingStatistics.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

// Every NavigationSurface of the primary world with its bake state and its mesh tile counts.
json SurfaceTileCounts()
{
    json surfaces = json::array();
    auto* world = EngineCore::GetInstance().GetPrimaryWorld();
    if (!world)
        return surfaces;
    world->Query<ECS::Read<Components::NavigationSurface>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationSurface& surface) {
            const auto* mesh = PathfindingECS::ResolveNavigationSurfaceMesh(*world, surface);
            surfaces.push_back({{"entityId", Editor::EntityJson(entity)},
                                {"bakeStatus", Navigation::FormatBakeStatus(surface)},
                                {"version", surface.BakeVersion},
                                {"tiles",
                                 {{"declared", surface.Mode == Components::NavigationSurfaceMode::Mesh ? surface.BakeTotal : 0u},
                                  {"resident", mesh ? mesh->GetTileCount() : 0u},
                                  {"dirty", surface.TilesDirty},
                                  {"baking", surface.TilesBaking},
                                  {"stale", surface.StaleTiles},
                                  {"built", surface.TilesBuilt}}}});
        });
    return surfaces;
}

// Grid solve counts by GridSolveEnd, keyed by the end's name.
template <class Count>
json GridSolvesByEnd(const std::array<Count, Pathfinding::kGridSolveEndCount>& counts)
{
    using Pathfinding::GridSolveEnd;
    return json{{"reached", counts[static_cast<std::size_t>(GridSolveEnd::Reached)]},
                {"refused", counts[static_cast<std::size_t>(GridSolveEnd::Refused)]},
                {"otherRegion", counts[static_cast<std::size_t>(GridSolveEnd::OtherRegion)]},
                {"unreachable", counts[static_cast<std::size_t>(GridSolveEnd::Unreachable)]}};
}

const char* GridSolveEndName(Pathfinding::GridSolveEnd end)
{
    switch (end)
    {
    case Pathfinding::GridSolveEnd::Reached: return "Reached";
    case Pathfinding::GridSolveEnd::Refused: return "Refused";
    case Pathfinding::GridSolveEnd::OtherRegion: return "OtherRegion";
    case Pathfinding::GridSolveEnd::Unreachable: return "Unreachable";
    }
    return "Refused";
}

json WorstGridSolves(const PathfindingECS::NavigationPathfindingStatistics& stats)
{
    json solves = json::array();
    for (uint32 i = 0; i < stats.WorstGridSolveCount; ++i)
    {
        const auto& ranked = stats.WorstGridSolves[i];
        const Pathfinding::GridSolveRecord& record = ranked.Record;
        solves.push_back({{"frame", ranked.Frame},
                          {"end", GridSolveEndName(record.End)},
                          {"expansions", record.Expansions},
                          {"microseconds", record.Microseconds},
                          {"start", {record.StartX, record.StartZ}},
                          {"goal", {record.GoalX, record.GoalZ}},
                          {"agentCellRadius", record.AgentCellRadius}});
    }
    return solves;
}

json HandleNavigationStats(const EditorDebugServer::RequestContext&)
{
    auto* loop = EngineCore::GetInstance().GetRenderingLoop();
    auto* systems = loop ? loop->GetSystemManager() : nullptr;
    if (!systems)
        return Editor::RefuseRequest("No ECS system manager is running (the rendering loop has not started)");
    const auto* pathfinding = systems->GetSystem<PathfindingECS::NavigationPathfindingSystem>();
    if (!pathfinding)
        return Editor::RefuseRequest(
            "NavigationPathfindingSystem is not in the running schedule (the PathfindingECS systems are not registered)");

    const PathfindingECS::NavigationPathfindingStatistics& stats = pathfinding->GetStatistics();
    const Pathfinding::NavigationWorld* navigation = PathfindingECS::NavigationService::TryGet();
    const Pathfinding::SolverScratchStatistics scratch =
        navigation ? navigation->GetSolverScratchStatistics() : Pathfinding::SolverScratchStatistics{};
    return json{
        {"maxPathSolvesPerFrame", pathfinding->MaxPathSolvesPerFrame},
        {"frames", stats.Frames},
        {"frame",
         {{"newRequests", stats.NewRequests},
          {"solved", stats.Solved},
          {"backlog", stats.Backlog},
          {"oldestWaitFrames", stats.OldestWaitFrames},
          {"oldestWaitSeconds", stats.OldestWaitSeconds},
          {"longestSolvedWaitFrames", stats.LongestSolvedWaitFrames},
          {"longestSolvedWaitSeconds", stats.LongestSolvedWaitSeconds},
          {"gridSolves", stats.GridSolves},
          {"expansions", stats.GridSolveExpansions},
          {"mostExpansions", stats.MostGridSolveExpansions},
          {"slowestSolveMicroseconds", stats.SlowestGridSolveMicroseconds},
          {"solvesByEnd", GridSolvesByEnd(stats.GridSolvesByEnd)}}},
        {"totals",
         {{"newRequests", stats.TotalNewRequests},
          {"solved", stats.TotalSolved},
          {"expansions", stats.TotalGridSolveExpansions},
          {"gridSolvesByEnd", GridSolvesByEnd(stats.TotalGridSolvesByEnd)}}},
        {"worstSolves", WorstGridSolves(stats)},
        {"solverScratch",
         {{"solvers", scratch.Solvers},
          {"solversHoldingScratch", scratch.SolversHoldingScratch},
          {"heldBytes", scratch.HeldBytes},
          {"solverHighWaterBytes", scratch.SolverHighWaterBytes}}},
        {"surfaces", SurfaceTileCounts()},
    };
}

const char* PathStatusName(Pathfinding::PathStatus status)
{
    switch (status)
    {
    case Pathfinding::PathStatus::Invalid: return "Invalid";
    case Pathfinding::PathStatus::Pending: return "Pending";
    case Pathfinding::PathStatus::Complete: return "Complete";
    case Pathfinding::PathStatus::Partial: return "Partial";
    case Pathfinding::PathStatus::Failed: return "Failed";
    }
    return "Invalid";
}

// A world point given as [x, y, z], read in double.
std::optional<Mathematics::WorldPosition> ReadPoint(const json& params, const char* name)
{
    if (!params.contains(name))
        return std::nullopt;
    const auto& point = params[name];
    if (!point.is_array() || point.size() != 3u || !point[0].is_number() || !point[1].is_number() ||
        !point[2].is_number())
        return std::nullopt;
    return Mathematics::WorldPosition{point[0].get<float64>(), point[1].get<float64>(), point[2].get<float64>()};
}

// The surface the request's entityId names, else the only one in the scene. Null, with the refusal
// in `outRefusal`, when there is none to pick.
std::optional<ECS::EntityHandle> ResolveSurfaceEntity(ECS::World& world, const json& params, json& outRefusal)
{
    if (params.contains("entityId"))
    {
        ECS::EntityHandle named;
        std::string error;
        if (!Editor::ReadEntityJson(params["entityId"], "entityId", named, error))
        {
            outRefusal = Editor::RefuseRequest(error);
            return std::nullopt;
        }
        if (!world.IsValid(named) || !world.HasComponent<Components::NavigationSurface>(named))
        {
            outRefusal = Editor::RefuseRequest("Entity " + named.ToString() + " has no NavigationSurface");
            return std::nullopt;
        }
        return named;
    }
    ECS::EntityHandle only{};
    uint32 surfaces = 0;
    world.Query<ECS::Read<Components::NavigationSurface>>().Each(
        [&](ECS::EntityHandle entity, const Components::NavigationSurface&) {
            ++surfaces;
            only = entity;
        });
    if (surfaces == 1)
        return only;
    outRefusal = surfaces == 0 ? Editor::RefuseRequest("The scene has no NavigationSurface: add one with Add Component > "
                                                       "Navigation > Navigation Surface")
                               : Editor::RefuseRequest("The scene has " + std::to_string(surfaces) +
                                                       " NavigationSurfaces: pass entityId to pick one");
    return std::nullopt;
}

json HandleFindPath(const EditorDebugServer::RequestContext& ctx)
{
    const auto from = ReadPoint(ctx.params, "from");
    const auto to = ReadPoint(ctx.params, "to");
    if (!from || !to)
        return Editor::RefuseRequest("Missing from or to — expected [x, y, z] world points");

    auto* world = EngineCore::GetInstance().GetPrimaryWorld();
    auto* navigation = PathfindingECS::NavigationService::TryGet();
    if (!world || !navigation)
        return Editor::RefuseRequest("No world or navigation service is running");

    json refusal;
    const std::optional<ECS::EntityHandle> resolved = ResolveSurfaceEntity(*world, ctx.params, refusal);
    if (!resolved)
        return refusal;
    const ECS::EntityHandle surfaceEntity = *resolved;

    const auto& surface = *world->GetComponent<Components::NavigationSurface>(surfaceEntity);
    const std::string bakeStatus = Navigation::FormatBakeStatus(surface);
    const Pathfinding::NavMapHandle map = PathfindingECS::ResolveNavigationSurfaceMap(*world, surface);
    if (surface.BakePhase != Components::NavigationBakePhase::Baked || !map.IsValid())
        return Editor::RefuseRequest("The surface on entity " + surfaceEntity.ToString() +
                                     " is not baked: " + bakeStatus);

    Pathfinding::PathRequest request;
    request.Start = *from;
    request.End = *to;
    request.AgentRadius = surface.AgentRadius;
    request.AgentHeight = surface.AgentHeight;
    Pathfinding::PathHandle path;
    const Pathfinding::PathStatus status = navigation->FindPath(map, request, path);

    json points = json::array();
    float64 length = 0.0;
    if (path.IsValid())
    {
        auto& buffer = navigation->GetPathBuffer();
        const uint32 count = buffer.GetPointCount(path);
        for (uint32 pointIndex = 0; pointIndex < count; ++pointIndex)
        {
            const Mathematics::WorldPosition point = buffer.GetPoint(path, pointIndex);
            if (pointIndex > 0)
            {
                const Mathematics::WorldPosition previous = buffer.GetPoint(path, pointIndex - 1);
                length += point.ExactOffsetFrom(previous).Length();
            }
            points.push_back({point.X, point.Y, point.Z});
        }
        buffer.FreePath(path);
    }
    return json{{"status", PathStatusName(status)},
                {"surfaceEntityId", Editor::EntityJson(surfaceEntity)},
                {"bakeStatus", bakeStatus},
                {"pointCount", points.size()},
                {"lengthMeters", length},
                {"points", std::move(points)}};
}

const char* BakeSourceKindName(Navigation::BakeSourceKind kind)
{
    return kind == Navigation::BakeSourceKind::Mesh ? "Mesh" : "Collider";
}

const char* SourcePolicyName(Components::NavigationSourcePolicy policy)
{
    switch (policy)
    {
    case Components::NavigationSourcePolicy::Auto: return "Auto";
    case Components::NavigationSourcePolicy::Include: return "Include";
    case Components::NavigationSourcePolicy::Exclude: return "Exclude";
    }
    return "Auto";
}

// The name a source lists under. A mesh with no model is one a recipe or a script generated: when its
// parent has a name, the parent's name comes first ("Harbor Road / Section 0"), because many chunks
// share one name.
std::optional<std::string> SourceDisplayName(ECS::World& world, const Navigation::BakeSource& source)
{
    const auto* name = world.GetComponent<Components::Name>(source.Entity);
    if (!name)
        return std::nullopt;
    const auto* renderer = world.GetComponent<Components::MeshRenderer>(source.Entity);
    const auto* parent = world.GetComponent<Components::Parent>(source.Entity);
    const auto* parentName = parent ? world.GetComponent<Components::Name>(parent->Entity) : nullptr;
    if (source.Kind != Navigation::BakeSourceKind::Mesh || !renderer || !renderer->modelAssetGuid.IsNull() ||
        !parentName)
        return std::string(name->View());
    return std::string(parentName->View()) + " / " + std::string(name->View());
}

json HandleNavigationSources(const EditorDebugServer::RequestContext& ctx)
{
    auto* world = EngineCore::GetInstance().GetPrimaryWorld();
    if (!world)
        return Editor::RefuseRequest("No world is running");
    json refusal;
    const std::optional<ECS::EntityHandle> surface = ResolveSurfaceEntity(*world, ctx.params, refusal);
    if (!surface)
        return refusal;

    std::vector<Navigation::BakeSource> sources;
    Navigation::ListBakeSources(*world, *surface, sources);
    json list = json::array();
    for (const Navigation::BakeSource& source : sources)
    {
        json entry{{"entityId", Editor::EntityJson(source.Entity)}, {"kind", BakeSourceKindName(source.Kind)}};
        if (source.Kind == Navigation::BakeSourceKind::Mesh)
            entry["policy"] = SourcePolicyName(source.Policy);
        if (const std::optional<std::string> name = SourceDisplayName(*world, source))
            entry["name"] = *name;
        list.push_back(std::move(entry));
    }
    return json{{"surfaceEntityId", Editor::EntityJson(*surface)}, {"count", list.size()}, {"sources", std::move(list)}};
}

json HandleMarkNavigationDirty(const EditorDebugServer::RequestContext& ctx)
{
    const auto min = ReadPoint(ctx.params, "min");
    const auto max = ReadPoint(ctx.params, "max");
    if (!min || !max)
        return Editor::RefuseRequest("Missing min or max: expected [x, y, z] world points");
    auto* world = EngineCore::GetInstance().GetPrimaryWorld();
    if (!world)
        return Editor::RefuseRequest("No world is running");
    json refusal;
    const std::optional<ECS::EntityHandle> surface = ResolveSurfaceEntity(*world, ctx.params, refusal);
    if (!surface)
        return refusal;
    if (!Navigation::MarkDirty(*world, *surface, *min, *max))
        return Editor::RefuseRequest("The surface on entity " + surface->ToString() +
                                     " is a grid: a grid rebakes through RequestBake only");
    return json{{"surfaceEntityId", Editor::EntityJson(*surface)}};
}

json HandleSetDestination(const EditorDebugServer::RequestContext& ctx)
{
    const auto point = ReadPoint(ctx.params, "point");
    if (!point || !ctx.params.contains("entityId"))
        return Editor::RefuseRequest("Missing entityId or point: expected the agent's entity and an [x, y, z] world point");
    ECS::EntityHandle agent;
    std::string error;
    if (!Editor::ReadEntityJson(ctx.params["entityId"], "entityId", agent, error))
        return Editor::RefuseRequest(error);
    auto* world = EngineCore::GetInstance().GetPrimaryWorld();
    if (!world)
        return Editor::RefuseRequest("No world is running");
    if (!world->IsValid(agent) || !world->HasComponent<Components::NavigationAgent>(agent))
        return Editor::RefuseRequest("Entity " + agent.ToString() + " has no NavigationAgent");
    Navigation::SetDestination(*world, agent, *point);
    return json{{"agentEntityId", Editor::EntityJson(agent)},
                {"status", Navigation::FormatAgentStatus(Navigation::GetStatus(*world, agent))}};
}

} // namespace

void RegisterNavigationDebugHandlers(EditorDebugServer& server)
{
    // get_navigation_stats — NavigationPathfindingSystem's solve budget (NavigationPathfindingStatistics).
    // Answered on the main thread between frames (the debug server's request pump), so it reads the
    // counters of a finished Update. No parameters. Reply:
    //   maxPathSolvesPerFrame: the budget, solves one frame may start.
    //   frames: Updates the system has run.
    //   frame: the newest Update: newRequests (requests that joined the queue), solved, backlog
    //     (requests left queued), oldestWaitFrames / oldestWaitSeconds (the oldest request still
    //     queued; 0 when none is) and longestSolvedWaitFrames / longestSolvedWaitSeconds (the longest
    //     wait among the requests it solved). A request solved in the frame it joined waited 0.
    //     The newest Update's grid solves: gridSolves, expansions (cells closed, summed), mostExpansions,
    //     slowestSolveMicroseconds and solvesByEnd (reached, refused, otherRegion, unreachable).
    //   totals: newRequests, solved, expansions and gridSolvesByEnd since the system was created; read
    //     twice and subtract for a rate.
    //   worstSolves: the grid solves that closed the most cells, kept 8 s of system time after their
    //     Update, most first: frame, end, expansions, microseconds, start and goal cells as [x, z] and
    //     agentCellRadius.
    //   surfaces: every NavigationSurface of the primary world: entityId, bakeStatus (the inspector's
    //     line), version (BakeVersion) and tiles: declared (the mesh's tiles), resident (in the map),
    //     dirty (waiting to rebake), baking (rebaking now), stale (loaded tiles whose ground changed)
    //     and built (built with Recast since the surface appeared).
    // In edit mode the navigation systems do not run: the counters keep the values of the last Play.
    server.RegisterHandler("get_navigation_stats", HandleNavigationStats);

    // mark_navigation_dirty — Navigation::MarkDirty from the debug port. Params: min and max as
    // [x, y, z] world points; entityId names the surface (optional when the scene has one). Reply:
    // surfaceEntityId. The tiles join the surface's dirty queue on its next update.
    server.RegisterHandler("mark_navigation_dirty", HandleMarkNavigationDirty);

    // find_path — one path on a baked NavigationSurface, solved on the main thread between frames
    // with the surface's agent. Params: from and to as [x, y, z] world points; entityId names the
    // surface (optional when the scene has one). Reply: status (Complete, Partial or Failed),
    // surfaceEntityId, bakeStatus (the inspector's line), pointCount, lengthMeters and points as
    // [x, y, z]. Refused, with the reason, when the surface is missing, ambiguous or not baked.
    server.RegisterHandler("find_path", HandleFindPath);

    // get_navigation_sources — every collider and mesh a bake of a NavigationSurface reads inside its
    // bounds (Navigation::ListBakeSources), gathered on the main thread between frames. Params:
    // entityId names the surface (optional when the scene has one). Reply: surfaceEntityId, count and
    // sources, each with entityId, name (when the entity has one; a generated mesh's name follows its
    // parent's, "Harbor Road / Section 0"), kind (Collider or Mesh) and, for a
    // mesh, policy (the NavigationSource policy that admitted it: Auto or Include); colliders carry
    // no policy. Refused, with the reason, when the surface is missing or ambiguous.
    server.RegisterHandler("get_navigation_sources", HandleNavigationSources);

    // set_destination — Navigation::SetDestination from the debug port. Params: entityId names the walker; point is
    // the [x, y, z] world destination. Reply: agentEntityId and status, the inspector's status line ("Waiting for its
    // path" until a simulation step of Play solves it). Refused when the entity has no NavigationAgent.
    server.RegisterHandler("set_destination", HandleSetDestination);
}

} // namespace GameEngine
