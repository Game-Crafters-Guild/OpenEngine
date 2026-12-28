#pragma once

#include "Rendering/Core/Device.h"
#include "VulkanDevice/VulkanDevice.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace GameEngine::Rendering::Tests
{
// A Vulkan device that keeps each descriptor set update it receives, then makes the update.
// Updates can come from any thread, as on the device it extends.
class DescriptorUpdateRecordingDevice final : public VulkanDevice
{
  public:
    void UpdateDescriptorSet(DescriptorSetHandle set, const DescriptorSetUpdate& update) override
    {
        {
            std::lock_guard lock(m_Mutex);
            m_Sent.push_back({set, update});
        }
        VulkanDevice::UpdateDescriptorSet(set, update);
    }

    // How many updates wrote `texture` into `element` of `binding` in `set`.
    size_t TextureWriteCount(DescriptorSetHandle set, uint32_t binding, uint32_t element, TextureHandle texture) const
    {
        std::lock_guard lock(m_Mutex);
        size_t count = 0;
        for (const SentUpdate& sent : m_Sent)
        {
            const DescriptorSetUpdate& update = sent.Update;
            if (sent.Set != set || update.binding != binding || update.type != DescriptorType::Texture ||
                element < update.arrayElement || element - update.arrayElement >= update.textures.size())
                continue;
            if (update.textures[element - update.arrayElement] == texture)
                ++count;
        }
        return count;
    }

    // Forgets the updates kept so far.
    void ForgetSent()
    {
        std::lock_guard lock(m_Mutex);
        m_Sent.clear();
    }

  private:
    struct SentUpdate
    {
        DescriptorSetHandle Set;
        DescriptorSetUpdate Update;
    };

    mutable std::mutex m_Mutex;
    std::vector<SentUpdate> m_Sent;
};
} // namespace GameEngine::Rendering::Tests
