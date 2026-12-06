#include "TerrainECS/TerrainRenderedViews.h"

#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TileStreamingManager.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::TerrainECS
{

namespace
{
// Whether `view` can draw the terrain of world `worldId`: its purpose draws the terrain, and it draws that world.
bool ViewCanDrawTerrainOfWorld(const Rendering::ViewDesc& view, uint64 worldId)
{
    return TerrainRenderFeature::PurposeDrawsTerrain(view.purpose) && view.DrawsWorldId(worldId);
}
} // namespace

void TerrainRenderedViews::Collect(const Engine::Renderer::ViewRegistry& views, uint64 worldId)
{
    // Every field starts at its default; the lists keep their storage, so a refill does not allocate.
    TerrainRenderedViews rendered;
    rendered.CameraEyes = std::move(CameraEyes);
    rendered.ViewIds = std::move(ViewIds);
    rendered.PageCameras = std::move(PageCameras);
    rendered.CameraEyes.clear();
    rendered.ViewIds.clear();
    rendered.PageCameras.clear();
    for (const auto& view : views.GetViews())
    {
        if (!view.RenderedByPipeline() || !ViewCanDrawTerrainOfWorld(view, worldId))
            continue;
        const auto* camData = views.FindCameraData(view.cameraId);
        if (!camData)
            continue;

        const float32 focalScale = std::abs(camData->proj[1][1]);
        const Mathematics::WorldPosition eye = Engine::Renderer::CameraEye(*camData);
        rendered.CameraEyes.push_back(eye);
        rendered.ViewIds.push_back(focalScale > 0.0f ? view.id : Rendering::ViewId{0});
        rendered.PageFocalScale = std::max(rendered.PageFocalScale, focalScale);
        // LH view: row 2 is forward; proj[0][0] is 1 / tan(horizontal half field).
        const Mathematics::Vector3 forward{camData->view[0][2], camData->view[1][2], camData->view[2][2]};
        const Mathematics::Vector3 roundedEye = eye - Mathematics::WorldPosition{};
        rendered.PageCameras.push_back(PageRequestCamera{Mathematics::WorldPosition::FromVector3(roundedEye), forward,
                                                         std::atan(1.0f / std::abs(camData->proj[0][0])), true});
        if (rendered.CameraEyes.size() == 1)
        {
            rendered.Direction = TilePriorityViewDirectionXZ(camData->view);
            rendered.RenderOriginSector = Engine::Renderer::CameraRenderOriginSector(*camData);
        }

        // The far clip is the culling range the camera's owner set; zero when the owner set none.
        rendered.MaxFarClip = std::max(rendered.MaxFarClip, views.FindCameraRanges(view.cameraId).CullingRange);
    }
    *this = std::move(rendered);
}

float32 TerrainRenderedViews::TileStreamingRadius(float32 streamingRadius, float32 tileSize, bool publishesGpuPages) const
{
    if (publishesGpuPages)
        return streamingRadius;
    return std::max(streamingRadius, MaxFarClip + tileSize);
}

} // namespace GameEngine::TerrainECS
