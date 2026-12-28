#include "TerrainGrassRootsReadback.h"

#include "GrassBladeInstanceGPU.h"
#include "TerrainGrass/TerrainGrassPlacementStats.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Logger/Logger.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <cstring>

namespace GameEngine::TerrainGrass
{

void TerrainGrassRootsReadback::Tick(Rendering::RenderGraph::RGFrame& frame, Rendering::IDevice* device,
                                     Rendering::RenderGraph::RGBuffer instances, Rendering::RenderGraph::RGBuffer args,
                                     Rendering::ViewId viewId)
{
    constexpr uint32 kRootsBytes = kGrassBladeInstanceBytes * kSampleCount;
    if (m_Roots)
    {
        Rendering::BufferReadbackResult roots;
        Rendering::BufferReadbackResult count;
        if (!m_Roots->TryGet(roots))
        {
            if (!m_Roots->IsConsumed())
                return;
            // The device discarded both buffers. Print the first valid sample after the rebuild.
            *this = {};
        }
        else if (m_NearCount && m_NearCount->TryGet(count) && count.bytes.size() == sizeof(uint32)
                 && roots.bytes.size() == kRootsBytes)
        {
            uint32 nearCount = 0;
            std::memcpy(&nearCount, count.bytes.data(), sizeof(nearCount));
            if (nearCount == 0 && !m_Idle)
                Logger::Log::Info("TerrainGrass.Roots view={} near=0 (roots readback idle)", m_View);
            m_Idle = nearCount == 0;
            for (uint32 i = 0; i < kSampleCount; ++i)
            {
                GrassBladeInstanceGPU blade{};
                if (i < nearCount)
                    std::memcpy(&blade, roots.bytes.data() + i * kGrassBladeInstanceBytes, sizeof(blade));
                // Only the dimensions are defined for a rejected slot.
                if (blade.BladeHeight <= 0.0f && blade.BladeWidth <= 0.0f)
                {
                    m_LastRootY[i].reset();
                    continue;
                }
                if (m_LastRootY[i] == blade.RootY)
                    continue;
                m_LastRootY[i] = blade.RootY;
                Logger::Log::Info("TerrainGrass.Roots view={} i{}=({},{},{})", m_View, i,
                                  blade.WorldX, blade.WorldZ, blade.RootY);
            }
        }
    }

    if (viewId != m_View)
    {
        m_View = viewId;
        m_LastRootY = {};
        m_Idle = false;
    }
    // Both copies share a submission token. Drop an incomplete pair instead of borrowing another frame's count.
    m_Roots = Rendering::RequestBufferReadbackRG(device, frame, instances, 0u, kRootsBytes, "TerrainGrass.Roots");
    m_NearCount = m_Roots ? Rendering::RequestBufferReadbackRG(
                                device, frame, args, offsetof(GrassIndirectDrawGPU, InstanceCount), sizeof(uint32),
                                "TerrainGrass.NearCount")
                          : nullptr;
}

} // namespace GameEngine::TerrainGrass
