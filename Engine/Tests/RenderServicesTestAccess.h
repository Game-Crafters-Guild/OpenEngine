#pragma once

// Test-only seam onto the kept world pass names and the per-view frame graph values of RenderServices. Friended by RenderServices.

#include "Engine/Rendering/RenderServices.h"
#include "KeptViewNamesTestAccess.h"

namespace GameEngine::Engine::Renderer
{
struct RenderServicesTestAccess
{
    // True when RenderServices keeps a world pass name of `viewId`.
    static bool KeepsWorldPassNamesOf(const RenderServices& renderServices, Rendering::ViewId viewId)
    {
        return KeptViewNamesTestAccess::KeepsNamesOf(renderServices.m_WorldPassNames, viewId);
    }
    // The kept name of the view's world pass for the slice `sliceCascadeIndex`.
    static const std::string& WorldPassNameOfSlice(RenderServices& renderServices, const Rendering::ViewDesc& view,
                                                   uint8_t sliceCascadeIndex)
    {
        RenderServices::WorldPassNameVariant variant{};
        variant.SliceCascadeIndex = sliceCascadeIndex;
        return renderServices.WorldPassName(view, variant);
    }
    // True when RenderServices keeps a forward command pass name of `viewId`.
    static bool KeepsForwardPassNamesOf(const RenderServices& renderServices, Rendering::ViewId viewId)
    {
        return KeptViewNamesTestAccess::KeepsNamesOf(renderServices.m_ForwardPassNames, viewId);
    }
    // True when RenderServices keeps an entry of `viewId`'s frame graph values.
    static bool KeepsViewFrameRGOf(const RenderServices& renderServices, Rendering::ViewId viewId)
    {
        return renderServices.m_ViewFrameRG.contains(viewId);
    }
    // The view's frame graph values for `frame`, made when absent.
    static void TouchViewFrameRG(RenderServices& renderServices, Rendering::RenderGraph::RGFrame& frame,
                                 Rendering::ViewId viewId)
    {
        renderServices.ViewFrameRGFor(frame, viewId);
    }
    // True when the view has frame graph values for `frame`.
    static bool HasViewFrameRGFor(const RenderServices& renderServices, Rendering::RenderGraph::RGFrame& frame,
                                  Rendering::ViewId viewId)
    {
        return renderServices.FindViewFrameRGFor(frame, viewId) != nullptr;
    }
};
} // namespace GameEngine::Engine::Renderer
