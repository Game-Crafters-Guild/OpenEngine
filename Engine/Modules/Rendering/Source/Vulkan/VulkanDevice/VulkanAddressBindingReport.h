#pragma once

#include <vulkan/vulkan.h>

#include "VulkanDeviceFault.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

class GpuAddressBindingRecord;

/// Events the address record keeps while VK_EXT_device_address_binding_report feeds it: about 6 MiB.
inline constexpr size_t kAddressBindingRecordCapacity = 65536;

/// Creates an instance messenger that feeds each address-binding event of every device of `instance` into
/// `record`. It takes no other message type, so it adds no validation output. `record` must outlive it.
/// Returns VK_NULL_HANDLE when the instance cannot create a messenger.
VkDebugUtilsMessengerEXT CreateAddressBindingMessenger(VkInstance instance, GpuAddressBindingRecord& record);

/// Destroys a messenger from CreateAddressBindingMessenger. Accepts VK_NULL_HANDLE.
void DestroyAddressBindingMessenger(VkInstance instance, VkDebugUtilsMessengerEXT messenger);

/// Feeds one debug-utils callback into `record`. Does nothing for a message that carries no
/// VkDeviceAddressBindingCallbackDataEXT. The messenger calls it for each message it takes.
void NoteAddressBindingMessage(const VkDebugUtilsMessengerCallbackDataEXT& data, GpuAddressBindingRecord& record);

/// Whether the device-loss report can name fault addresses on a device.
enum class AddressBindingRecordState : uint8_t
{
    Off,         ///< GE_VK_GPU_CHECKPOINTS is not set: no record.
    Unavailable, ///< Asked for, and the device has no VK_EXT_device_address_binding_report.
    Armed        ///< The driver feeds the record.
};

/// The lines that the device-loss report prints after the fault records: for each fault range, the ranges
/// that hold or held it, then how far back the record reaches. One line that states the cause when the
/// record is off or unavailable. `record` is null unless `state` is Armed.
std::vector<std::string> DescribeFaultAddresses(std::span<const DeviceFaultAddressRange> faults,
                                                AddressBindingRecordState state, const GpuAddressBindingRecord* record);

} // namespace Rendering
} // namespace GameEngine
