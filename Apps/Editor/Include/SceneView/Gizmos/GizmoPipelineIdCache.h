#pragma once

#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"

#include <cstdint>

namespace GameEngine::Editor::SceneTools
{

// Device-interned ids only. Each pass selects its own format and sample count.
class GizmoPipelineIdCache
{
public:
    // The pipelines of one kind of gizmo geometry: in front of scene depth, behind it, and with no depth test.
    struct DepthVariants
    {
        Rendering::GraphicsPipelineId Visible{};
        Rendering::GraphicsPipelineId Occluded{};
        Rendering::GraphicsPipelineId Always{};

        bool IsValid() const { return Visible.IsValid() && Occluded.IsValid() && Always.IsValid(); }
    };

    struct Ids
    {
        DepthVariants Lines;
        DepthVariants Triangles;
        DepthVariants ThickLines;
        DepthVariants Markers;
        DepthVariants LineShapes;
        Rendering::GraphicsPipelineId Composite{};

        bool HasGeometry() const
        {
            return Lines.IsValid() && Triangles.IsValid() && ThickLines.IsValid() && Markers.IsValid() &&
                   LineShapes.IsValid();
        }
    };

    // A clear, an eviction or a device replacement moves the cache epoch; the ids are then interned again.
    Ids& For(uint64_t cacheEpoch)
    {
        if (m_CacheEpoch != cacheEpoch)
        {
            m_Ids = Ids{};
            m_CacheEpoch = cacheEpoch;
        }
        return m_Ids;
    }

private:
    uint64_t m_CacheEpoch = 0;
    Ids m_Ids;
};

} // namespace GameEngine::Editor::SceneTools
