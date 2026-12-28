#include "VulkanAddressBindingReport.h"

#include "Core/GpuAddressBindingRecord.h"

#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

namespace
{

GpuAddressObjectKind KindOf(VkObjectType type)
{
    switch (type)
    {
    case VK_OBJECT_TYPE_BUFFER: return GpuAddressObjectKind::Buffer;
    case VK_OBJECT_TYPE_IMAGE: return GpuAddressObjectKind::Image;
    case VK_OBJECT_TYPE_DEVICE_MEMORY: return GpuAddressObjectKind::Memory;
    default: return GpuAddressObjectKind::Other;
    }
}

const VkDeviceAddressBindingCallbackDataEXT* FindBindingData(const VkDebugUtilsMessengerCallbackDataEXT& data)
{
    for (auto* next = static_cast<const VkBaseInStructure*>(data.pNext); next != nullptr; next = next->pNext)
    {
        if (next->sType == VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT)
            return reinterpret_cast<const VkDeviceAddressBindingCallbackDataEXT*>(next);
    }
    return nullptr;
}

VKAPI_ATTR VkBool32 VKAPI_CALL AddressBindingCallback(VkDebugUtilsMessageSeverityFlagBitsEXT,
                                                      VkDebugUtilsMessageTypeFlagsEXT messageType,
                                                      const VkDebugUtilsMessengerCallbackDataEXT* data,
                                                      void* userData)
{
    if (data != nullptr && userData != nullptr &&
        (messageType & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) != 0)
    {
        NoteAddressBindingMessage(*data, *static_cast<GpuAddressBindingRecord*>(userData));
    }
    return VK_FALSE;
}

} // namespace

void NoteAddressBindingMessage(const VkDebugUtilsMessengerCallbackDataEXT& data, GpuAddressBindingRecord& record)
{
    const VkDeviceAddressBindingCallbackDataEXT* binding = FindBindingData(data);
    if (binding == nullptr)
        return;
    // The extension names the object whose range changed as the first object of the message.
    VkObjectType type = VK_OBJECT_TYPE_UNKNOWN;
    uint64_t handle = 0;
    std::string_view name;
    if (data.objectCount > 0 && data.pObjects != nullptr)
    {
        type = data.pObjects[0].objectType;
        handle = data.pObjects[0].objectHandle;
        if (data.pObjects[0].pObjectName != nullptr)
            name = data.pObjects[0].pObjectName;
    }
    const uint64_t begin = static_cast<uint64_t>(binding->baseAddress);
    const uint64_t size = static_cast<uint64_t>(binding->size);
    if (binding->bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT)
        record.NoteBound(begin, size, KindOf(type), handle, name);
    else
        record.NoteUnbound(begin, size, KindOf(type), handle, name);
}

VkDebugUtilsMessengerEXT CreateAddressBindingMessenger(VkInstance instance, GpuAddressBindingRecord& record)
{
    const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
    if (create == nullptr)
        return VK_NULL_HANDLE;
    VkDebugUtilsMessengerCreateInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    // The extension reports at INFO; every severity is taken so that a driver that picks another one still feeds.
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT;
    info.pfnUserCallback = AddressBindingCallback;
    info.pUserData = &record;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    if (create(instance, &info, nullptr, &messenger) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return messenger;
}

void DestroyAddressBindingMessenger(VkInstance instance, VkDebugUtilsMessengerEXT messenger)
{
    if (messenger == VK_NULL_HANDLE)
        return;
    const auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
    if (destroy != nullptr)
        destroy(instance, messenger, nullptr);
}

std::vector<std::string> DescribeFaultAddresses(std::span<const DeviceFaultAddressRange> faults,
                                                AddressBindingRecordState state, const GpuAddressBindingRecord* record)
{
    if (state == AddressBindingRecordState::Unavailable)
        return {"fault addresses are not named: this device has no VK_EXT_device_address_binding_report"};
    if (state == AddressBindingRecordState::Off || record == nullptr)
        return {"fault addresses are not named: set GE_VK_GPU_CHECKPOINTS=1 to record the GPU address ranges of objects"};
    std::vector<std::string> lines;
    if (faults.empty())
        lines.push_back("the driver reported no fault address to name");
    for (size_t i = 0; i < faults.size(); ++i)
        lines.push_back("[" + std::to_string(i) + "] " + record->Describe(faults[i].Begin, faults[i].End));
    lines.push_back(record->Coverage());
    return lines;
}

} // namespace Rendering
} // namespace GameEngine
