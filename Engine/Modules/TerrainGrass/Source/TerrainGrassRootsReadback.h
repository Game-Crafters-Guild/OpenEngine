#pragma once

#include "Rendering/Camera/CameraTypes.h"
#include "Types/Types.h"

#include <memory>

namespace GameEngine::Rendering
{
class IDevice;
class RGBufferReadbackTicket;
namespace RenderGraph
{
class RGFrame;
struct RGBuffer;
} // namespace RenderGraph
} // namespace GameEngine::Rendering

namespace GameEngine::TerrainGrass
{

// GE_TERRAIN_GRASS_DEBUG's read of the first three instance roots (the TerrainGrass.Roots line).
// A ticket's destructor calls into its device, so only the grass feature owns this: RenderServices
// destroys the features before RenderDeviceContext::Shutdown shuts the device down.
class TerrainGrassRootsReadback
{
public:
    // Logs the roots of the last ticket once they land, then keeps one ticket in flight on `frame`.
    // `placed` is the view's latched placed count (0xFFFFFFFF while unresolved).
    void Tick(Rendering::RenderGraph::RGFrame& frame, Rendering::IDevice* device,
              Rendering::RenderGraph::RGBuffer instances, Rendering::ViewId viewId, uint32 placed);

private:
    std::shared_ptr<Rendering::RGBufferReadbackTicket> m_Ticket;
    float m_LastRootY = -1e9f;
    bool m_Idle = false;
};

} // namespace GameEngine::TerrainGrass
