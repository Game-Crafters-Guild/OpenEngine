#pragma once

#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"

namespace GameEngine::Engine::Renderer
{
struct HeightFogParamsUBO;
struct PostProcessSettings;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{

// Uploads HeightFogParamsUBO from resolved PostProcessSettings each frame.
// JSON:
// {
//   "id": "HeightFogParamsUpload",
//   "type": "HeightFogParamsUpload",
//   "buffer": "HeightFogParams"
// }
class HeightFogParamsUploadNode final : public IRenderPipelineNode
{
  public:
    const char* GetTypeName() const override { return "HeightFogParamsUpload"; }

    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void DeclareForView(ViewDeclare& d) override;

    /// Fills the HeightFogParams of `post` for a view drawn from `camera` (null: the world origin's frame), lit
    /// by the sun of `sunViewId`. A view drawn without a pipeline of its own (a planar mirror) uses it with the
    /// settings of the view it serves.
    static void Build(RenderServices& services, Rendering::ViewId sunViewId, const PostProcessSettings& post,
                      const Rendering::CameraData* camera, HeightFogParamsUBO& out);

  private:
    std::string m_Id;
    std::string m_Json;
    std::string m_BufferRef = "HeightFogParams";
};

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
