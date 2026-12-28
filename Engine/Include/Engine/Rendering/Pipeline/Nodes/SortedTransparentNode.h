#pragma once

#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include <string>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
// Per-view node that drains the sorted transparent (order-dependent Blend) draw
// set after the world pass (transparency-scale design S1). WorldRenderNode still BUILDS the sorted set (so the
// opaque batch peel sees the active flag); this node declares the drain.
//
// S2: the drain is GPU-driven — a fused gather+key+sort+scatter dispatch
// (sorted_transparent_drain.comp) followed by one DrawIndexedIndirectCount per
// (surface×blend) run, drawing through the GE_INSTANCED buffer-reference path
// into the same HDR SceneColor + depth the world pass wrote. See
// RenderServices::AddSortedTransparentDrainForView.
//
// JSON shape (place AFTER the WorldRender entry):
// {
//   "id": "SortedTransparent",
//   "type": "SortedTransparent",
//   "enabled": true,
//   "keywords": ["ForwardPlus", "Instanced", "Shadows", "IBL"]
// }
// The "keywords" array MUST stay in sync with the WorldRender node's: the drain
// selects the material color variant from these keywords, so a mismatch compiles
// a different variant than the opaque pass and the transparents shade
// inconsistently.
class SortedTransparentNode final : public IRenderPipelineNode
{
  public:
    const char* GetTypeName() const override { return "SortedTransparent"; }

    bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) override;
    void DeclareForView(ViewDeclare& d) override;
    // A paused view records the key that its live frames draw the order-dependent blends with (SortedPassKey),
    // for the scene warm.
    void RequestPipelinesAhead(const ViewPipelinesAhead& ahead) override;

  private:
    // The keywords the drain draws with. `heightFog` is the height fog keyword of what the graph publishes.
    Rendering::MaterialKeyword DrainKeywords(RenderServices& services, const Rendering::ViewDesc& view,
                                             Rendering::MaterialKeyword heightFog) const;

    std::string m_Id;
    std::string m_Json;
    Rendering::MaterialKeyword m_PassKeywords = Rendering::MaterialKeyword::None;
};

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
