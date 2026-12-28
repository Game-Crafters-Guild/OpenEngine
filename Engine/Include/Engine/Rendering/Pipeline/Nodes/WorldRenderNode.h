#pragma once

#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/Core/RenderGraph/RGBarrier.h"

namespace GameEngine::Rendering
{
struct WorldPassViewState;
} // namespace GameEngine::Rendering

// Explicit imports from the Rendering module (CodingStyle: no namespace-scope using-directives in headers).
namespace GameEngine::Engine::Renderer
{
using ::GameEngine::Rendering::MaterialKeyword;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
// Parse the optional "keywords" string array out of a WorldRender pass's JSON
// into a MaterialKeyword mask. This is the single source of truth for the
// blueprint->keyword mapping: WorldRenderNode applies it at declaration time,
// and material prewarm reads it from the active blueprint so the variants it
// compiles match the keywords the world draw will actually request.
Rendering::MaterialKeyword ParseWorldPassKeywords(const std::string& passJson);

// The sky light keyword of a colour pass with `passKeywords` in `view` (decided once per frame per view by
// ImageBasedLightingFeature::DecideSkyLightPassKeyword); None without the feature. Each IBL colour pass asks it.
Rendering::MaterialKeyword DecideViewSkyLightKeyword(Engine::Renderer::RenderServices& services,
                                                     const Rendering::ViewDesc& view,
                                                     Rendering::MaterialKeyword passKeywords);

// The planet light's share of the sky light of view `viewId` this frame, 0 to 1, for its ViewParams (decided by
// ImageBasedLightingFeature::DecideSkyLightViewShare in the keyword's frame, on the real clock); 0 without
// the feature.
float DecideViewSkyLightShare(Engine::Renderer::RenderServices& services, Rendering::ViewId viewId);

// Inputs published earlier in the frame that ReadWorldPassViewState gates keywords on.
struct WorldPassPublishedInputs
{
    bool HeightFogParams = false;
    bool Gtao = false;
};

// Per-view keywords for a world pass: AO (needs `published.Gtao`), height fog (needs
// `published.HeightFogParams`), DDGI and sky light (IBL passes), and Parallax steps view.
// Caller sets Reflections from reflection slices, then composes via ComposeWorldPassViewKeywords.
Rendering::WorldPassViewState ReadWorldPassViewState(Engine::Renderer::RenderServices& services,
                                                     const Rendering::ViewDesc& view,
                                                     Rendering::MaterialKeyword passKeywords,
                                                     WorldPassPublishedInputs published);

// Per-view node that schedules the standard world/entities pass for each active view.
// Parses optional "keywords" from .rendergraph JSON to inject pass-level shader
// keywords (e.g. ForwardPlus, Instanced) into material variant selection at draw time.
class WorldRenderNode final : public IRenderPipelineNode
{
  public:
    const char* GetTypeName() const override { return "WorldRender"; }

    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void DeclareForView(ViewDeclare& d) override;
    void RequestPipelinesAhead(const ViewPipelinesAhead& ahead) override;

  private:
    std::string m_Id;
    std::string m_Json;
    Rendering::MaterialKeyword m_PassKeywords = Rendering::MaterialKeyword::None;
};

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
