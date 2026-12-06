#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "TerrainECS/PageLevelRule.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::Engine::Renderer
{
class ViewRegistry;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::TerrainECS
{

/// The views the terrain streams tiles and requests pages for this frame: the views the pipeline renders
/// that draw the terrain's world.
struct TerrainRenderedViews
{
    /// Each view's exact eye (Engine::Renderer::CameraEye): tile streaming, camera-cut tracking and the
    /// height pages measure from it.
    std::vector<Mathematics::WorldPosition> CameraEyes;
    /// Each rendered view's id, parallel to CameraEyes, or 0 while its camera has no projection.
    std::vector<Rendering::ViewId> ViewIds;
    /// Each view's eye rounded once to a 32-bit world point, its forward and its horizontal half field:
    /// the surface pages' wedges.
    std::vector<PageRequestCamera> PageCameras;
    /// The first view's XZ look direction, for the tile in-front priority.
    Mathematics::Vector3 Direction{0.0f, 0.0f, 1.0f};
    /// The largest culling range of the views (CameraRanges::CullingRange): the floor of the tile streaming radius
    /// of a terrain that draws from its textures (TileStreamingRadius).
    float32 MaxFarClip = 1000.0f;
    /// The largest 1 / tan(vfov / 2) of the views: the page level rule serves the narrowest field of view.
    float32 PageFocalScale = 0.0f;
    /// The render-origin sector of the first view.
    Mathematics::Vector3Int RenderOriginSector;

    /// Collects the views the pipeline renders this frame (ViewDesc::RenderedByPipeline) that can draw the
    /// terrain of world `worldId`: a Game, Scene or preview view of that world or of every world (world id 0).
    /// A view of another world (a thumbnail) and a capture view request no terrain page.
    /// Sets every field again; the lists keep their storage, so an object kept across frames refills without
    /// allocation.
    void Collect(const Engine::Renderer::ViewRegistry& views, uint64 worldId);

    /// The CPU tile streaming radius in meters around each view: `streamingRadius` for a terrain whose pages
    /// publish GPU tables (TerrainPublishesGpuPages), else at least MaxFarClip plus one tile of `tileSize`.
    float32 TileStreamingRadius(float32 streamingRadius, float32 tileSize, bool publishesGpuPages) const;
};

} // namespace GameEngine::TerrainECS
