#pragma once

#include "Rendering/Camera/CameraTypes.h"
#include "Types/Types.h"

#include <array>
#include <memory>
#include <optional>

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
    // The near draw starts at slot zero. Read its count with the roots from the same view and frame.
    void Tick(Rendering::RenderGraph::RGFrame& frame, Rendering::IDevice* device,
              Rendering::RenderGraph::RGBuffer instances, Rendering::RenderGraph::RGBuffer args,
              Rendering::ViewId viewId);

private:
    static constexpr uint32 kSampleCount = 3u;
    std::shared_ptr<Rendering::RGBufferReadbackTicket> m_Roots;
    std::shared_ptr<Rendering::RGBufferReadbackTicket> m_NearCount;
    Rendering::ViewId m_View = 0;
    std::array<std::optional<float>, kSampleCount> m_LastRootY{};
    bool m_Idle = false;
};

} // namespace GameEngine::TerrainGrass
