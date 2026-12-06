#include "TerrainGrassRootsReadback.h"

#include "GrassBladeInstanceGPU.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Logger/Logger.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <cstring>

namespace GameEngine::TerrainGrass
{

void TerrainGrassRootsReadback::Tick(Rendering::RenderGraph::RGFrame& frame, Rendering::IDevice* device,
                                     Rendering::RenderGraph::RGBuffer instances, Rendering::ViewId viewId,
                                     uint32 placed)
{
    // The roots of the first three blades show whether they sit on the terrain. A placement of 0 blades does
    // not rewrite the buffer, so only a known placed count > 0 prints roots; 0 prints its own line on a
    // change, and an unresolved count prints nothing.
    constexpr uint32 kRootsReadbackBytes = kGrassBladeInstanceBytes * 3u;
    if (m_Ticket)
    {
        Rendering::BufferReadbackResult res{};
        if (m_Ticket->TryGet(res) && res.bytes.size() >= kRootsReadbackBytes)
        {
            if (placed == 0)
            {
                if (!m_Idle)
                {
                    m_Idle = true;
                    m_LastRootY = -1e9f; // re-arm so live roots reprint when placement resumes
                    Logger::Log::Info(
                        "TerrainGrass.Roots view={} placed=0 (instance buffer not rewritten; "
                        "roots readback idle)",
                        static_cast<uint32>(viewId));
                }
            }
            else if (placed != 0xFFFFFFFFu)
            {
                m_Idle = false;
                GrassBladeInstanceGPU blades[3];
                std::memcpy(blades, res.bytes.data(), sizeof(blades));
                if (blades[0].RootY != m_LastRootY)
                {
                    m_LastRootY = blades[0].RootY;
                    Logger::Log::Info(
                        "TerrainGrass.Roots view={} i0=({},{},{}) i1=({},{},{}) i2=({},{},{})",
                        static_cast<uint32>(viewId), blades[0].WorldX, blades[0].WorldZ, blades[0].RootY,
                        blades[1].WorldX, blades[1].WorldZ, blades[1].RootY, blades[2].WorldX, blades[2].WorldZ,
                        blades[2].RootY);
                }
            }
            m_Ticket.reset();
        }
        else if (m_Ticket->IsConsumed())
        {
            // A device rebuild consumed the ticket: start over, so that the first read on the new device prints.
            *this = {};
        }
    }
    if (!m_Ticket)
        m_Ticket = Rendering::RequestBufferReadbackRG(device, frame, instances, 0u, kRootsReadbackBytes,
                                                      "TerrainGrass.Roots");
}

} // namespace GameEngine::TerrainGrass
