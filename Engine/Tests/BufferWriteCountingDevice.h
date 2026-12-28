#pragma once

#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace GameEngine::Tests
{

/// A Vulkan device that counts what the CPU writes to each buffer name, records each destroyed buffer and can
/// refuse to create the buffers of one name.
class BufferWriteCountingDevice final : public Rendering::VulkanDevice
{
  public:
    struct WriteCount
    {
        uint32_t Calls = 0;
        size_t Bytes = 0;
    };

    /// The write calls and bytes to every buffer with this debug name since the last ClearWrites.
    WriteCount WritesTo(const std::string& debugName) const
    {
        const auto found = m_Writes.find(debugName);
        return found == m_Writes.end() ? WriteCount{} : found->second;
    }
    void ClearWrites() { m_Writes.clear(); }

    /// CreateBuffer fails for this debug name while it is set, as it does when the device has no memory left.
    void RefuseBuffer(std::string debugName) { m_RefusedName = std::move(debugName); }

    bool WasDestroyed(Rendering::BufferHandle buffer) const
    {
        return std::find(m_Destroyed.begin(), m_Destroyed.end(), buffer) != m_Destroyed.end();
    }

    Rendering::BufferHandle CreateBuffer(const Rendering::BufferDesc& desc) override
    {
        const std::string name = desc.debugName ? desc.debugName : "";
        if (!m_RefusedName.empty() && name == m_RefusedName)
            return {};
        const Rendering::BufferHandle buffer = VulkanDevice::CreateBuffer(desc);
        m_Names[buffer.id] = name;
        return buffer;
    }

    void DestroyBuffer(Rendering::BufferHandle buffer) override
    {
        m_Destroyed.push_back(buffer);
        VulkanDevice::DestroyBuffer(buffer);
    }

    void UpdateBuffer(Rendering::BufferHandle buffer, size_t offset, size_t size, const void* data) override
    {
        Count(buffer, size);
        VulkanDevice::UpdateBuffer(buffer, offset, size, data);
    }

    void UpdateBufferRanges(Rendering::BufferHandle buffer,
                            std::span<const Rendering::BufferUpdateRange> ranges) override
    {
        size_t bytes = 0;
        for (const Rendering::BufferUpdateRange& range : ranges)
            bytes += range.size;
        Count(buffer, bytes);
        VulkanDevice::UpdateBufferRanges(buffer, ranges);
    }

  private:
    void Count(Rendering::BufferHandle buffer, size_t bytes)
    {
        WriteCount& count = m_Writes[m_Names[buffer.id]];
        ++count.Calls;
        count.Bytes += bytes;
    }

    std::unordered_map<uint64_t, std::string> m_Names;
    std::unordered_map<std::string, WriteCount> m_Writes;
    std::vector<Rendering::BufferHandle> m_Destroyed;
    std::string m_RefusedName;
};

} // namespace GameEngine::Tests
