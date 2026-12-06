#pragma once

// Test-only seam onto the kept pass and view names and buffer copy records of RenderPipelineInstance. Friended by RenderPipelineInstance.

#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "KeptViewNamesTestAccess.h"

#include <algorithm>

namespace GameEngine::Engine::Renderer::Pipeline
{
struct RenderPipelineTestAccess
{
    // True when the pipeline keeps a pass name of `viewId`.
    static bool KeepsPassNamesOf(const RenderPipelineInstance& instance, Rendering::ViewId viewId)
    {
        return KeptViewNamesTestAccess::KeepsNamesOf(instance.m_PassNames, viewId);
    }
    // Makes the node instances of a new blueprint, as the next Declare does.
    static void MakeNodeInstances(RenderPipelineInstance& instance) { instance.EnsureNodeInstances(); }
    // The kept pass name of the node `nodeIdx` for `viewId`, with no suffix.
    static const std::string& NodePassName(RenderPipelineInstance& instance, uint32_t nodeIdx, Rendering::ViewId viewId)
    {
        return instance.DeclarePassName(nodeIdx, viewId, nullptr);
    }
    // The view clear passes that keep a name.
    using ViewClearPass = RenderPipelineInstance::ViewClearPass;
    // The kept name of the view clear pass `pass` for `viewId`.
    static const std::string& ViewClearPassName(RenderPipelineInstance& instance, ViewClearPass pass,
                                                Rendering::ViewId viewId)
    {
        return instance.ViewClearPassName(pass, viewId);
    }
    // True when the pipeline keeps a view name of `viewId`.
    static bool KeepsViewNamesOf(const RenderPipelineInstance& instance, Rendering::ViewId viewId)
    {
        return KeptViewNamesTestAccess::KeepsNamesOf(instance.m_ViewNames, viewId);
    }
    // True when the pipeline keeps a texture pool name of `viewId`.
    static bool KeepsTexturePoolNamesOf(const RenderPipelineInstance& instance, Rendering::ViewId viewId)
    {
        return KeptViewNamesTestAccess::KeepsNamesOf(instance.m_TexturePoolNames, viewId);
    }
    // True when the pipeline keeps a buffer copy record of `viewId`: its key, a per-view pool name, holds
    // ".View<id>.".
    static bool KeepsBufferCopiesOf(const RenderPipelineInstance& instance, Rendering::ViewId viewId)
    {
        const std::string segment = ".View" + std::to_string(static_cast<uint32_t>(viewId)) + ".";
        return std::ranges::any_of(instance.m_BufferCopies,
                                   [&segment](const auto& entry) { return entry.first.find(segment) != std::string::npos; });
    }
};
} // namespace GameEngine::Engine::Renderer::Pipeline
