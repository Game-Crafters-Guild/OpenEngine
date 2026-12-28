#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationScriptApi.h"

#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/NavigationSurfaceRuntime.h"

#include "NavigationBakedData.h"
#include "NavigationSourceCollector.h"

#include "AssetCore/Asset.h"
#include "Assets/AssetManager.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldBounds.h"
#include "Pathfinding/DetourNavMap.h"
#include "Pathfinding/NavSurfaceFile.h"
#include "Types/FlatSet.h"
#include "Types/FormatNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>

namespace GameEngine::Navigation
{

namespace
{

using Components::NavigationBakeFailure;
using Components::NavigationBakePhase;
using Components::NavigationSurface;
using Components::NavigationSurfaceMode;

std::string TilePair(int32 x, int32 z)
{
    return "(" + std::to_string(x) + ", " + std::to_string(z) + ")";
}

std::string Units(NavigationSurfaceMode mode)
{
    return mode == NavigationSurfaceMode::Grid ? "cells" : "tiles";
}

std::string FormatFailure(const NavigationSurface& surface)
{
    switch (surface.BakeFailure)
    {
    case NavigationBakeFailure::NoGeometry:
        return "Failed: no geometry inside the bounds; the bake reads the terrain, static collider shapes and "
               "mesh renderers";
    case NavigationBakeFailure::SphericalTerrain:
        return "Failed: navigation is not supported on a planet. Move this surface onto a flat terrain, or "
               "remove it.";
    case NavigationBakeFailure::TooLarge:
        if (surface.Mode == NavigationSurfaceMode::Mesh)
            return "Failed: the bounds need " + FormatGroupedInteger(surface.BakeTotal) +
                   " tiles and a mesh surface spans at most " +
                   std::to_string(Pathfinding::kNavChartTilesPerSide) + " x " +
                   std::to_string(Pathfinding::kNavChartTilesPerSide) + " tiles (" +
                   FormatGroupedInteger(static_cast<uint64>(Pathfinding::kNavChartTilesPerSide *
                                                            Pathfinding::kNavMeshTileCells * surface.CellSize)) +
                   " m on a side at this Cell Size): shrink the bounds or raise Cell Size";
        return "Failed: the bounds need " + FormatGroupedInteger(surface.BakeTotal) + " " + Units(surface.Mode) +
               ": raise Cell Size or shrink the bounds";
    case NavigationBakeFailure::TileBuild:
        return "Failed: tile " + TilePair(surface.BlockingTileX, surface.BlockingTileZ) +
               " did not build (the log says why): raise Cell Size or shrink the bounds";
    case NavigationBakeFailure::GridBuild:
        return "Failed: the grid bake failed (the log says why)";
    case NavigationBakeFailure::GeometryBuild:
        return "Failed: the static geometry did not build (the log says why)";
    case NavigationBakeFailure::RefusedSettings:
        if (surface.Mode == NavigationSurfaceMode::Grid)
            return "Failed: Cell Size must be a positive finite number";
        return "Failed: a setting is out of range (the log says which): check Cell Size, Agent Radius, Agent "
               "Height, Step Height and Max Slope";
    case NavigationBakeFailure::None:
        break;
    }
    return "Failed";
}

std::string ModeName(NavigationSurfaceMode mode)
{
    return mode == NavigationSurfaceMode::Grid ? "Grid" : "Mesh";
}

std::string FormatBaked(const NavigationSurface& surface)
{
    // The numbers count the bake's tiles or cells, whatever Mode says now.
    const std::string count = FormatGroupedInteger(surface.BakeTotal) + " " + Units(surface.BakedMode);
    if (surface.SettingsChanged)
    {
        const std::string mode = surface.BakedMode != surface.Mode ? ModeName(surface.BakedMode) + ", " : "";
        return "Out of date: the settings changed since the last bake (" + mode + count + "). Bake to apply.";
    }
    std::string text = "Baked: " + count + ", " + FormatGroupedInteger(surface.BakedWalkable) +
                       (surface.BakedMode == NavigationSurfaceMode::Grid ? " walkable, " : " polygons, ") +
                       FormatMebibytes(surface.BakedBytes) + ", version " + std::to_string(surface.BakeVersion);
    if (surface.StaleTiles > 0)
        text += ". Stale: " + FormatGroupedInteger(surface.StaleTiles) + " tiles, " +
                TilePair(surface.BlockingTileX, surface.BlockingTileZ) +
                " among them, whose ground changed since the bake: rebaking";
    else if (surface.TilesDirty + surface.TilesBaking > 0)
        text += ". Rebaking: " + FormatGroupedInteger(surface.TilesDirty + surface.TilesBaking) + " tiles";
    return text;
}

// The model's name in the asset registry (its file name as spelled on disk, without the
// extension), else its GUID.
std::string ModelName(const GUID& model)
{
    auto& engine = EngineCore::GetInstance();
    AssetMetadata metadata{};
    if (engine.IsInitialized() && engine.GetAssetManager().GetRegistry().TryGetAssetMetadata(model, metadata) &&
        !metadata.Name.empty())
        return metadata.Name;
    return model.ToString();
}

} // namespace

bool RequestBake(ECS::World& world, ECS::EntityHandle surface)
{
    auto* component = world.GetComponentForWrite<NavigationSurface>(surface);
    if (!component)
        return false;
    component->BakeRequested = true;
    return true;
}

bool MarkDirty(ECS::World& world, ECS::EntityHandle surface, Mathematics::WorldPosition min,
               Mathematics::WorldPosition max)
{
    const auto* component = world.GetComponent<NavigationSurface>(surface);
    if (!component || component->Mode != NavigationSurfaceMode::Mesh)
        return false;
    PathfindingECS::NavigationService::QueueDirtyBox(world.GetWorldId(),
                                                     {surface, Mathematics::WorldBounds::FromCorners(min, max)});
    return true;
}

std::string FormatAgentStatus(const AgentStatus& status)
{
    std::string reason;
    switch (status.Reason)
    {
    case StatusReason::None: break;
    case StatusReason::NoSurface:
        reason = "no surface: set Surface, or keep one Navigation Surface in the scene";
        break;
    case StatusReason::SurfaceNotBaked:
        reason = status.PendingTiles > 0
                     ? "the surface is baking, " + FormatGroupedInteger(status.PendingTiles) + " tiles left"
                     : "the surface is not baked";
        break;
    case StatusReason::DestinationOffSurface: reason = "the destination is off the surface"; break;
    case StatusReason::StartOffSurface: reason = "the agent stands off the surface"; break;
    case StatusReason::NoRoute: reason = "no walkable route to the destination"; break;
    case StatusReason::DynamicBody:
        reason = "a dynamic body fights the movement: make the body kinematic or remove it";
        break;
    case StatusReason::BlockedByAgent:
        reason = "an agent that holds its place, or has no room to step aside, closes the way";
        break;
    }

    switch (status.State)
    {
    case AgentState::Idle: return "Idle: no order";
    case AgentState::Waiting: return reason.empty() ? "Waiting for its path" : "Waiting: " + reason;
    case AgentState::Walking:
        return status.PartialPath ? "Walking to the reachable point nearest the destination" : "Walking";
    case AgentState::Arrived:
        return status.PartialPath ? "Arrived at the reachable point nearest the destination" : "Arrived";
    case AgentState::Failed: return reason.empty() ? "Failed" : "Failed: " + reason;
    }
    return {};
}

std::string FormatBakeStatus(const NavigationSurface& surface)
{
    switch (surface.BakePhase)
    {
    case NavigationBakePhase::NotBaked:
        return "Not baked";
    case NavigationBakePhase::Waiting:
        if (surface.BakeWait == Components::NavigationBakeWait::TerrainData)
            return "Waiting for: the terrain's heightfield to be built";
        if (surface.BakeWait == Components::NavigationBakeWait::BakedData)
            return "Waiting for: the baked data (.navsurface) to load";
        if (surface.BakeWait == Components::NavigationBakeWait::SplineRecipes)
            return "Waiting for: the scene's spline recipes to build";
        if (surface.BakeWait == Components::NavigationBakeWait::Model)
            return "Waiting for: model " + ModelName(surface.BlockingModel.ToGuid()) + " is still loading";
        return "Waiting for: terrain height near X " + FormatFixed(surface.BlockingPoint.X, 0) + ", Z " +
               FormatFixed(surface.BlockingPoint.Z, 0) + " to load";
    case NavigationBakePhase::Baking:
        // Fitted bounds with no planar terrain are known, and so is the bake's size, once a job fits them.
        if (surface.BakeTotal == 0)
            return "Baking: measuring the fitted bounds";
        // A grid bakes as one job, so only its size is known until it is published.
        if (surface.Mode == NavigationSurfaceMode::Grid)
            return "Baking: " + FormatGroupedInteger(surface.BakeTotal) + " " + Units(surface.Mode);
        return "Baking: " + FormatGroupedInteger(surface.BakeDone) + " of " + FormatGroupedInteger(surface.BakeTotal) +
               " " + Units(surface.Mode);
    case NavigationBakePhase::Baked:
        return FormatBaked(surface);
    case NavigationBakePhase::Failed:
        return FormatFailure(surface);
    }
    return {};
}

bool SurfaceBounds(ECS::World& world, ECS::EntityHandle surface, Mathematics::WorldPosition& outMin,
                   Mathematics::WorldPosition& outMax)
{
    const auto* component = world.GetComponent<NavigationSurface>(surface);
    if (!component)
        return false;
    const auto* transform = world.GetComponent<Components::WorldTransform>(surface);
    const PathfindingECS::NavigationTerrainSource terrain =
        component->FitBounds ? PathfindingECS::ResolveNavigationTerrainSource(world, transform) : PathfindingECS::NavigationTerrainSource{};
    // Only a fitted surface with no planar terrain reads the box of the sources' triangles.
    const PathfindingECS::NavigationBounds bounds =
        component->FitBounds && !terrain.Query.IsValid()
            ? PathfindingECS::FitNavigationBoundsToSources(
                  PathfindingECS::SnapshotNavigationGeometrySources(world, PathfindingECS::FindEngineMeshRegistry()),
                  nullptr, nullptr)
            : PathfindingECS::NavigationSurfaceBounds(*component, transform, terrain,
                                                      PathfindingECS::NavigationStaticGeometry{});
    if (bounds.Empty)
        return false;
    outMin = bounds.Box.Min;
    outMax = bounds.Box.Max;
    return true;
}

bool ListBakeSources(ECS::World& world, ECS::EntityHandle surface, std::vector<BakeSource>& out)
{
    out.clear();
    const auto* component = world.GetComponent<NavigationSurface>(surface);
    if (!component)
        return false;
    const auto* transform = world.GetComponent<Components::WorldTransform>(surface);
    const PathfindingECS::NavigationTerrainSource terrain =
        PathfindingECS::ResolveNavigationTerrainSource(world, transform);
    const PathfindingECS::NavigationGeometrySources sources =
        PathfindingECS::SnapshotNavigationGeometrySources(world, PathfindingECS::FindEngineMeshRegistry());
    // A box fitted with no planar terrain is the box of the sources. Any other box is known first, and
    // the sources are read at its corner, so a surface far from the world origin lists what it bakes.
    const bool fitsSources = component->FitBounds && !terrain.Query.IsValid();
    PathfindingECS::NavigationStaticGeometry geometry;
    if (fitsSources)
        geometry = PathfindingECS::BuildNavigationStaticGeometry(sources, PathfindingECS::NavigationFittingOrigin(sources),
                                                                 nullptr, nullptr);
    const PathfindingECS::NavigationBounds bounds =
        PathfindingECS::NavigationSurfaceBounds(*component, transform, terrain, geometry);
    if (!fitsSources)
        geometry = PathfindingECS::BuildNavigationStaticGeometry(sources, bounds.Box.Min, nullptr, nullptr);
    // One entry per entity and kind: an entity with several collider shapes is one collider source.
    // The items are of live entities, so the index alone names the entity.
    FlatSet<uint64> listed;
    for (const auto& item : geometry.Items)
    {
        if (!geometry.Overlaps(item, bounds))
            continue;
        const uint64 key = (static_cast<uint64>(item.Source.Entity.Index) << 8) | static_cast<uint64>(item.Source.Kind);
        if (listed.Insert(key))
            out.push_back(item.Source);
    }
    return true;
}

uint64 BakeUnitCount(const NavigationSurface& surface, const Mathematics::WorldPosition& min,
                     const Mathematics::WorldPosition& max)
{
    const PathfindingECS::NavigationBounds bounds{Mathematics::WorldBounds::FromCorners(min, max), false};
    return PathfindingECS::NavigationBakeExtentOf(surface, bounds).Count();
}

bool WriteBakedSurface(ECS::World& world, ECS::EntityHandle surface, std::vector<uint8>& out)
{
    out.clear();
    const auto* component = world.GetComponent<NavigationSurface>(surface);
    if (!component || component->BakePhase != NavigationBakePhase::Baked ||
        component->BakedMode != NavigationSurfaceMode::Mesh)
        return false;
    const auto* mesh = PathfindingECS::ResolveNavigationSurfaceMesh(world, *component);
    if (!mesh || !mesh->IsBuilt())
        return false;
    return Pathfinding::WriteNavSurface(PathfindingECS::MakeNavigationBakedData(*component, *mesh), out);
}

} // namespace GameEngine::Navigation
