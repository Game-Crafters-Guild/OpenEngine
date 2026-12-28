#pragma once

// Test-only seam onto the kept world pass names, the per-view frame graph values and the staged sorted transparent records of RenderServices. Friended by RenderServices.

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
    // The GPUScene instance of each record that the last sorted transparent build of `viewId` staged,
    // in the order of the staged records.
    static std::vector<uint32_t> SortedTransparentInstancesOf(const RenderServices& renderServices,
                                                              Rendering::ViewId viewId)
    {
        std::vector<uint32_t> instances;
        if (const RenderServices::SortedTransparentView* view = renderServices.m_SortedTransparentByView.Find(viewId))
        {
            for (const SortedTransparentRecord& record : view->Records)
                instances.push_back(record.InstanceIndex);
        }
        return instances;
    }
};
} // namespace GameEngine::Engine::Renderer
