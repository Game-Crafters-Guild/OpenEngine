#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/Device.h"

namespace GameEngine::Rendering::RenderGraph
{
class RGFrame;
struct RGBuffer;
}

namespace GameEngine::Engine::Renderer
{

// Persistent upload buffers for TLAS instance rows, one for each frame in flight and one more, chosen by frame index,
// so the CPU never rewrites rows that a frame in flight reads. Capacity grows only.
class TlasInstanceUploadRing
{
  public:
    using SlotNames = std::array<const char*, Rendering::IDevice::kMaxSupportedFramesInFlight + 1u>;

    explicit TlasInstanceUploadRing(const SlotNames& slotNames);
    TlasInstanceUploadRing(const SlotNames&&) = delete;
    ~TlasInstanceUploadRing() = default;
    TlasInstanceUploadRing(const TlasInstanceUploadRing&) = delete;
    TlasInstanceUploadRing& operator=(const TlasInstanceUploadRing&) = delete;

    // Imports this frame's buffer and writes `rows` into it. An invalid result means the import or the map failed:
    // declare no TLAS build.
    Rendering::RenderGraph::RGBuffer Stage(Rendering::RenderGraph::RGFrame& frame,
                                           std::span<const Rendering::TlasInstanceData> rows);
    void Reset();  // after a device rebuild, or when the service releases its TLAS

  private:
    const SlotNames& m_SlotNames;
    uint64_t m_CapacityBytes = 0;
};

}  // namespace GameEngine::Engine::Renderer
