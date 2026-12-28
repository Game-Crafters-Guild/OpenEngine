#include "Engine/Rendering/Pipeline/Nodes/VolumetricCloudsParamsUploadNode.h"

#include "Engine/Rendering/FogSunLightingResolver.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Pipeline/Nodes/DepthResolveNode.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/VolumetricCloudsParamsUBO.h"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

bool VolumetricCloudsParamsUploadNode::Initialize(std::string nodeId, std::string nodeJson,
                                                  std::string* outError)
{
    m_Id = std::move(nodeId);
    m_Json = std::move(nodeJson);

    try
    {
        auto j = nlohmann::json::parse(m_Json);
        if (j.is_object() && j.contains("buffer") && j["buffer"].is_string())
            m_BufferRef = j["buffer"].get<std::string>();
        if (j.is_object() && j.contains("skyIrradiance") && j["skyIrradiance"].is_string())
            m_SkyIrradianceRef = j["skyIrradiance"].get<std::string>();
        if (j.is_object() && j.contains("sceneDepth") && j["sceneDepth"].is_string())
            m_SceneDepthRef = j["sceneDepth"].get<std::string>();
    }
    catch (const std::exception& e)
    {
        if (outError)
            *outError = std::string("JSON parse failed: ") + e.what();
        return false;
    }

    return true;
}

void VolumetricCloudsParamsUploadNode::DeclareForView(ViewDeclare& d)
{
    const PostProcessSettings& pp =
        d.Services.GetEffectivePostProcessSettings(d.View.id, d.View.worldId);
    // No clouds: no ring allocation and no light resolve. Every consumer of
    // this buffer carries the same gate, so publishing nothing is inert.
    if (!pp.IsVolumetricCloudsActive())
        return;

    // Dissolved into the upload ring: settings resolved + written at
    // declaration; no pass, no graph declaration (host-coherent).
    auto alloc = d.Frame.AllocUpload<VolumetricCloudsParamsUBO>();
    if (!alloc.Valid())
        return;

    VolumetricCloudsParamsUBO ubo{};
    FillVolumetricCloudsParamsUBO(pp, ubo);
    // The march works relative to the view's render origin, the sector of the view parameters' relative frame.
    if (const CameraData* camera = d.Services.Views().FindCameraData(d.View.cameraId))
        FillVolumetricCloudsNoiseOrigin(CameraRenderOriginSector(*camera), ubo);

    // The cloud sun always tracks the primary directional light, with the sky
    // sun as fallback (ResolveFogSunLighting's chain). The resolved
    // direction points TOWARD the sun — the shader's light-march direction.
    const ResolvedFogSun fallback{Mathematics::Vector3(ubo.sunDirX, ubo.sunDirY, ubo.sunDirZ),
                                  ColorLinear(ubo.sunColorR, ubo.sunColorG, ubo.sunColorB), ubo.sunIntensity};
    const ResolvedFogSun sun = ResolveFogSunLighting(
        d.Services, d.View.id, /*trackDirectionalLight*/ true, /*sunIntensityScale*/ 1.0f, fallback);
    ubo.sunDirX = sun.Direction.x;
    ubo.sunDirY = sun.Direction.y;
    ubo.sunDirZ = sun.Direction.z;
    ubo.sunColorR = sun.Color.r;
    ubo.sunColorG = sun.Color.g;
    ubo.sunColorB = sun.Color.b;
    ubo.sunIntensity = sun.Intensity;

    ubo.marchPhase = static_cast<float>(d.Frame.FrameIndex() & 3u);

    // The sky's light on the clouds: the irradiance cube of the view's image-based light, which the sky bakes. The
    // composite binds a cube in any case, so a view without one gets a black cube and no sky light.
    auto* ibl = d.Services.GetFeature<ImageBasedLightingFeature>();
    const bool hasSkyLight = ibl && ibl->IsInitialized() && ibl->GetIrradianceCube().IsValid();
    ubo.skyLighting *= hasSkyLight ? std::max(ibl->GetIblIntensity(), 0.0f) : 0.0f;
    if (hasSkyLight)
    {
        const Mathematics::Vector3 up = ibl->GetSkyBakeEyeUp();
        ubo.iblUp[0] = up.x;
        ubo.iblUp[1] = up.y;
        ubo.iblUp[2] = up.z;
    }
    if (!m_SkyIrradianceRef.empty())
    {
        const RenderGraph::RGTexture cube =
            hasSkyLight ? d.Frame.ImportExternalTexture("IBL_Irradiance", ibl->GetIrradianceCube(),
                                                        ResourceState::ShaderResource, TextureFormat::R16G16B16A16_FLOAT,
                                                        1, ImageBasedLightingFeature::kNumCaptureFaces)
                        : d.Frame.ImportExternalTexture("Clouds_NoSkyIrradiance",
                                                        d.Services.Textures().GetDefaultBlackCubeTexture(),
                                                        ResourceState::ShaderResource);
        if (cube.IsValid())
            d.PublishTexture(m_SkyIrradianceRef, cube);
    }

    if (!m_SceneDepthRef.empty())
    {
        // Seen from under water, the surface stands in front of the clouds. The view's resolved depth lacks it.
        const RenderGraph::RGTexture depth = ResolveSceneDepth(d);
        if (depth.IsValid())
            d.PublishTexture(m_SceneDepthRef, depth);
    }

    *alloc.Ptr = ubo;
    d.PublishBuffer(m_BufferRef,
                    {alloc.Buffer, alloc.Offset, sizeof(VolumetricCloudsParamsUBO), /*Graph*/ {}});
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
