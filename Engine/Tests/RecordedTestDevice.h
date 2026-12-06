#pragma once

#include "Rendering/Core/Device.h"
#include "SharedHeadlessDevice.h"
#include "TestGraphicsInterfaces.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>

#if !defined(GE_BUILD_CONFIG)
#error "The test target must define GE_BUILD_CONFIG ($<CONFIG>) to record the configuration of its test devices"
#endif

namespace GameEngine::TestUtils
{

// Records the interface and the description of the device and the build configuration as properties of the running
// test ("interface", "device", "configuration" in the XML report).
inline void RecordTestDevice(const Rendering::IDevice& device)
{
    ::testing::Test::RecordProperty("interface", GraphicsInterfaceName(device.GetAPI()));
    ::testing::Test::RecordProperty("device", device.GetHardwareDescription());
    ::testing::Test::RecordProperty("configuration", GE_BUILD_CONFIG);
}

// Makes the device as CreateTestDeviceOfInterface does and records it on the running test.
inline std::unique_ptr<Rendering::IDevice> CreateRecordedTestDevice(const Rendering::DeviceDesc& desc,
                                                                    std::string& skipReason)
{
    std::unique_ptr<Rendering::IDevice> device = CreateTestDeviceOfInterface(desc, skipReason);
    if (device)
        RecordTestDevice(*device);
    return device;
}

// The device of the interface that desc.preferredAPI names, recorded on the running test. A Vulkan test takes the
// executable's shared headless device (SharedHeadlessDevice.h), which it never shuts down, and reads no other field of
// desc. A test of another interface makes a device of its own in ownDevice. Null, with the reason in skipReason.
inline Rendering::IDevice* AcquireRecordedTestDevice(const Rendering::DeviceDesc& desc,
                                                     std::unique_ptr<Rendering::IDevice>& ownDevice,
                                                     std::string& skipReason)
{
    if (desc.preferredAPI != Rendering::GraphicsAPI::Vulkan)
    {
        ownDevice = CreateRecordedTestDevice(desc, skipReason);
        return ownDevice.get();
    }
    Rendering::IDevice* shared = SharedHeadlessDevice();
    if (shared == nullptr)
    {
        skipReason = "no Vulkan device";
        return nullptr;
    }
    if (shared->GetAPI() != Rendering::GraphicsAPI::Vulkan)
    {
        skipReason = std::string("GE_GFX_API replaced the Vulkan device with a ") +
                     GraphicsInterfaceName(shared->GetAPI()) + " one";
        return nullptr;
    }
    RecordTestDevice(*shared);
    return shared;
}

} // namespace GameEngine::TestUtils
