#include "Engine/Rendering/TlasInstanceUploadRing.h"

#include <algorithm>
#include <cstring>
#include <type_traits>

#include "Rendering/Core/RenderGraph/RGFrame.h"

namespace GameEngine::Engine::Renderer
{

TlasInstanceUploadRing::TlasInstanceUploadRing(const SlotNames& slotNames)
    : m_SlotNames(slotNames)
{
}

Rendering::RenderGraph::RGBuffer TlasInstanceUploadRing::Stage(
    Rendering::RenderGraph::RGFrame& frame,
    std::span<const Rendering::TlasInstanceData> rows)
{
    static_assert(std::is_trivially_copyable_v<Rendering::TlasInstanceData>,
                  "Keep TlasInstanceData trivially copyable for std::memcpy into the upload ring");

    const char* slotName = m_SlotNames[frame.FrameIndex() % m_SlotNames.size()];
    if (!slotName)
        return {};

    const uint64_t requiredBytes =
        rows.empty() ? sizeof(Rendering::TlasInstanceData) : static_cast<uint64_t>(rows.size_bytes());
    const uint64_t targetBytes = std::max(m_CapacityBytes, requiredBytes);

    Rendering::BufferDesc desc{};
    desc.size        = targetBytes;
    desc.usage       = static_cast<uint32_t>(Rendering::BufferUsage::AccelerationStructureBuildInput
                                             | Rendering::BufferUsage::ShaderDeviceAddress);
    desc.memoryUsage = Rendering::BufferMemoryUsage::Upload;
    desc.flags       = Rendering::BufferCreateFlags::PersistentlyMapped;
    desc.debugName   = slotName;

    const Rendering::RenderGraph::RGBuffer buffer = frame.ImportPersistentBuffer(slotName, desc);
    if (!buffer.IsValid())
        return {};
    const Rendering::BufferHandle physical = frame.PhysicalBuffer(buffer);
    Rendering::IDevice* device             = frame.Device();
    if (!physical.IsValid() || !device)
        return {};
    void* mapped = device->MapBuffer(physical);
    if (!mapped)
        return {};

    if (!rows.empty())
        std::memcpy(mapped, rows.data(), rows.size_bytes());
    device->UnmapBuffer(physical);
    m_CapacityBytes = targetBytes;
    return buffer;
}

void TlasInstanceUploadRing::Reset()
{
    m_CapacityBytes = 0;
}

}  // namespace GameEngine::Engine::Renderer
