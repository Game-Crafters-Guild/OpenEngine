#pragma once

#include "RecordingCommandList.h"

#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"

#include <memory>
#include <utility>
#include <vector>

namespace GameEngine::Tests
{

/// A Vulkan device whose command lists are RecordingCommandLists on Log, and which logs each
/// storage-buffer binding that UpdateDescriptorSet sends (UpdateDescriptorSetBatch is not logged).
/// It unwraps the lists before it submits them.
class RecordingVulkanDevice final : public Rendering::VulkanDevice
{
  public:
    FrameRecordLog Log;

    std::unique_ptr<Rendering::CommandList> CreateCommandList(QueueType queue) override
    {
        std::unique_ptr<Rendering::CommandList> inner = VulkanDevice::CreateCommandList(queue);
        if (!inner)
            return nullptr;
        return std::make_unique<RecordingCommandList>(std::move(inner), &Log);
    }

    void UpdateDescriptorSet(Rendering::DescriptorSetHandle descriptorSet,
                             const Rendering::DescriptorSetUpdate& update) override
    {
        if (update.type == Rendering::DescriptorType::StorageBuffer)
        {
            for (size_t index = 0; index < update.buffers.size(); ++index)
            {
                const size_t offset = index < update.bufferOffsets.size() ? update.bufferOffsets[index] : 0u;
                const size_t range = index < update.bufferRanges.size() ? update.bufferRanges[index] : 0u;
                Log.StorageBindings.push_back(
                    {update.binding + static_cast<uint32_t>(index), update.buffers[index], offset, range});
            }
        }
        VulkanDevice::UpdateDescriptorSet(descriptorSet, update);
    }

    bool QueueSubmit(QueueType queue, const std::vector<Rendering::CommandList*>& cmdLists,
                     const std::vector<std::pair<Rendering::SemaphoreHandle, uint64_t>>& waitSemaphores,
                     const std::vector<std::pair<Rendering::SemaphoreHandle, uint64_t>>& signalSemaphores) override
    {
        Log.AddSubmission(cmdLists);
        std::vector<Rendering::CommandList*> unwrapped;
        unwrapped.reserve(cmdLists.size());
        for (Rendering::CommandList* commandList : cmdLists)
            unwrapped.push_back(RecordingCommandList::Unwrap(commandList));
        return VulkanDevice::QueueSubmit(queue, unwrapped, waitSemaphores, signalSemaphores);
    }

    void ExecuteCommandLists(const std::vector<Rendering::CommandList*>& commandLists) override
    {
        std::vector<Rendering::CommandList*> unwrapped;
        unwrapped.reserve(commandLists.size());
        for (Rendering::CommandList* commandList : commandLists)
            unwrapped.push_back(RecordingCommandList::Unwrap(commandList));
        VulkanDevice::ExecuteCommandLists(unwrapped);
    }
};

} // namespace GameEngine::Tests
