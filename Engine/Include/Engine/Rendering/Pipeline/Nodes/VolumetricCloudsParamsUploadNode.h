#pragma once

#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"

#include <string>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{

// Resolves the volumetric-clouds settings (plus the scene's primary
// directional light as the cloud sun) into the CloudParams UBO each frame and
// publishes it for volumetric_clouds_march.frag, with the irradiance cube of the
// view's image-based light for the composite and the depth that the clouds stand
// behind: View.DepthResolvedPostOcean, which has the water in it, when a node
// published it this frame, else the view's own. Mirrors
// HeightFogParamsUploadNode: no pass, just an upload-ring write at declaration.
class VolumetricCloudsParamsUploadNode final : public IRenderPipelineNode
{
public:
    const char* GetTypeName() const override { return "VolumetricCloudsParamsUpload"; }
    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void DeclareForView(ViewDeclare& d) override;

private:
    std::string m_Id;
    std::string m_Json;
    std::string m_BufferRef = "CloudParams";
    std::string m_SkyIrradianceRef; // empty = the graph does not read the sky's light
    std::string m_SceneDepthRef;    // empty = the graph does not read the depth from here
};

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
