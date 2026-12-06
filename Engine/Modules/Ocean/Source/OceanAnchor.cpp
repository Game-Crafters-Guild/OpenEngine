#include "Ocean/OceanAnchor.h"

#include "Ocean/OceanTypes.h"

#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3Int.h"
#include "Rendering/Camera/CameraTypes.h"

#include <cmath>

namespace GameEngine::Ocean
{

namespace
{

// The period of the FFT pattern: the largest cascade tile, 0.5 m * 2^(cascades - 1).
constexpr float64 kFFTPatternPeriodMeters = 0.5 * static_cast<float64>(1u << (kOceanFFTCascades - 1u));

// One axis of OceanAnchorPointToWorld: an origin of 0 keeps the float's bits, -0 included.
double AddAnchorAxis(double origin, float local)
{
    return origin == 0.0 ? static_cast<double>(local) : origin + static_cast<double>(local);
}

} // namespace

OceanAnchor ResolveOceanAnchor(const Engine::Renderer::ViewRegistry& views)
{
    const Rendering::CameraId viewpoint = views.GetViewpointCamera();
    if (const Rendering::CameraData* camera = viewpoint != 0 ? views.FindCameraData(viewpoint) : nullptr)
        return OceanCameraSector(*camera);

    const Rendering::CameraData* firstPipelineCamera = nullptr;
    for (const Rendering::ViewDesc& view : views.GetViews())
    {
        if (!view.RenderedByPipeline() || view.cameraId == 0)
            continue;
        const Rendering::CameraData* camera = views.FindCameraData(view.cameraId);
        if (!camera)
            continue;
        if (view.purpose == Rendering::ViewPurpose::EditorScene &&
            view.renderLayerMask != Rendering::RenderLayerMask::None())
            return OceanCameraSector(*camera);
        if (!firstPipelineCamera)
            firstPipelineCamera = camera;
    }
    return firstPipelineCamera ? OceanCameraSector(*firstPipelineCamera) : OceanAnchor{};
}

OceanAnchor OceanCameraSector(const Rendering::CameraData& camera)
{
    const Mathematics::Vector3Int sector = Engine::Renderer::CameraRenderOriginSector(camera);
    return OceanAnchor{sector.x, sector.z};
}

Mathematics::WorldPosition OceanAnchorOrigin(const OceanAnchor& anchor)
{
    return Mathematics::WorldPosition{static_cast<double>(anchor.SectorX) * Mathematics::kWorldSectorSize, 0.0,
                                      static_cast<double>(anchor.SectorZ) * Mathematics::kWorldSectorSize};
}

OceanSnapEye OceanEyeInAnchor(const Rendering::CameraData& camera, const OceanAnchor& anchor)
{
    const Mathematics::WorldPosition eye = Engine::Renderer::CameraEye(camera);
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(anchor);
    return OceanSnapEye{anchor, static_cast<float>(eye.X - origin.X), static_cast<float>(eye.Z - origin.Z)};
}

Mathematics::WorldPosition OceanAnchorPointToWorld(const OceanAnchor& anchor, const Mathematics::Vector3& point)
{
    const Mathematics::WorldPosition origin = OceanAnchorOrigin(anchor);
    return Mathematics::WorldPosition{AddAnchorAxis(origin.X, point.x), static_cast<double>(point.y),
                                      AddAnchorAxis(origin.Z, point.z)};
}

Mathematics::Vector3 OceanPointInAnchor(const Mathematics::Vector3& point, const OceanAnchor& from,
                                        const OceanAnchor& to)
{
    if (from == to)
        return point;
    const double stepX = static_cast<double>(from.SectorX - to.SectorX) * Mathematics::kWorldSectorSize;
    const double stepZ = static_cast<double>(from.SectorZ - to.SectorZ) * Mathematics::kWorldSectorSize;
    return Mathematics::Vector3(static_cast<float>(static_cast<double>(point.x) + stepX), point.y,
                                static_cast<float>(static_cast<double>(point.z) + stepZ));
}

Mathematics::Matrix4x4 OceanAnchorViewProjection(const Rendering::CameraData& camera, const OceanAnchor& anchor)
{
    const Mathematics::Vector3Int cameraSector = Engine::Renderer::CameraRenderOriginSector(camera);
    if (anchor.SectorX == 0 && anchor.SectorZ == 0 && cameraSector.x == 0 && cameraSector.z == 0)
        return camera.viewProj;
    return Engine::Renderer::PostmultiplyTranslationBySectorDelta(
        camera.viewProjRel, cameraSector, Mathematics::Vector3Int{anchor.SectorX, 0, anchor.SectorZ});
}

Mathematics::Matrix4x4 OceanAnchorView(const Rendering::CameraData& camera, const OceanAnchor& anchor)
{
    const Mathematics::Vector3Int cameraSector = Engine::Renderer::CameraRenderOriginSector(camera);
    if (anchor.SectorX == 0 && anchor.SectorZ == 0 && cameraSector.x == 0 && cameraSector.z == 0)
        return camera.view;
    return Engine::Renderer::PostmultiplyTranslationBySectorDelta(
        camera.viewRel, cameraSector, Mathematics::Vector3Int{anchor.SectorX, 0, anchor.SectorZ});
}

float64 OceanAnchorGridPhase(float64 anchorOrigin, float32 texel)
{
    return Math::Wrap(anchorOrigin, static_cast<float64>(texel));
}

float32 OceanSnapToAnchorGrid(float64 anchorOrigin, float32 coordinate, float32 texel)
{
    const float32 phase = static_cast<float32>(OceanAnchorGridPhase(anchorOrigin, texel));
    return std::floor((coordinate + phase) / texel) * texel - phase;
}

float32 OceanFFTPatternOffset(float64 sectorOriginMeters)
{
    const int32 sector = static_cast<int32>(sectorOriginMeters / Mathematics::kWorldSectorSize);
    return static_cast<float32>(kFFTPatternPeriodMeters) *
           Mathematics::SectorOriginPatternCoordinate(sector, 1.0 / kFFTPatternPeriodMeters);
}

} // namespace GameEngine::Ocean
