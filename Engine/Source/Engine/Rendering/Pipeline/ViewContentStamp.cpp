#include "Engine/Rendering/Pipeline/ViewContentStamp.h"

#include "Engine/Rendering/RenderServices.h"

#include <cstring>

namespace GameEngine::Engine::Renderer::Pipeline
{
ViewContentStamp ViewContentStamp::Capture(const RenderServices& rs, uint64_t worldId)
{
    ViewContentStamp stamp;
    stamp.WorldId = worldId;
    stamp.RenderContentVersion = rs.RenderContentVersion(worldId);
    stamp.ShadowCasterContentVersion = rs.ReadShadowCasterContentVersion(worldId);
    stamp.LightListVersion = rs.WorldLightListVersion(worldId);
    stamp.AppFrame = rs.Spine().WorldFrameEpoch();
    return stamp;
}

bool ViewContentStamp::SameContent(const ViewContentStamp& other) const
{
    return WorldId == other.WorldId && RenderContentVersion == other.RenderContentVersion &&
           ShadowCasterContentVersion == other.ShadowCasterContentVersion &&
           LightListVersion == other.LightListVersion;
}

bool ViewContentStamp::ViewIsStill(const ViewContentStamp& previous,
                                   const ViewContentStamp& current,
                                   const Rendering::CameraData& previousCamera,
                                   const Rendering::CameraData& currentCamera, bool viewHasMovers)
{
    // The relative frame holds a move of the exact eye at any distance; the full-world viewProj
    // holds the eye rounded to fp32 and misses a move under one fp32 step far from the origin.
    return current.WorldId != 0u && previous.SameContent(current) &&
           current.AppFrame == previous.AppFrame + 1u && !viewHasMovers &&
           std::memcmp(previousCamera.renderOriginSector, currentCamera.renderOriginSector,
                       sizeof(currentCamera.renderOriginSector)) == 0 &&
           std::memcmp(previousCamera.viewProjRel.Data(), currentCamera.viewProjRel.Data(),
                       sizeof(currentCamera.viewProjRel)) == 0;
}
} // namespace GameEngine::Engine::Renderer::Pipeline
