#pragma once

#include "Rendering/Core/Device.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

namespace GameEngine::TestUtils
{

// The name of a graphics interface, as a test records it and as a test names its instances.
inline const char* GraphicsInterfaceName(Rendering::GraphicsAPI api)
{
    switch (api)
    {
    case Rendering::GraphicsAPI::Vulkan:
        return "Vulkan";
    case Rendering::GraphicsAPI::Metal:
        return "Metal";
    case Rendering::GraphicsAPI::WebGPU:
        return "WebGPU";
    case Rendering::GraphicsAPI::Auto:
        return "Auto";
    }
    return "Unknown";
}

// The interfaces this build has, one test instance each. WebGPU is left out: a desktop build runs it only on request,
// for the web renderer.
inline std::vector<Rendering::GraphicsAPI> GraphicsInterfacesInThisBuild()
{
    std::vector<Rendering::GraphicsAPI> interfaces;
    for (Rendering::GraphicsAPI api : Rendering::DeviceFactory::GetAvailableAPIs())
        if (api != Rendering::GraphicsAPI::WebGPU)
            interfaces.push_back(api);
    return interfaces;
}

// Names an instance by its interface ("Vulkan", "Metal"), so a filter such as '*/Metal' picks one interface.
inline std::string GraphicsInterfaceInstanceName(const ::testing::TestParamInfo<Rendering::GraphicsAPI>& info)
{
    return GraphicsInterfaceName(info.param);
}

// Makes and initializes a device of the interface that desc.preferredAPI names. Null, with the reason the test skips
// in skipReason, when the machine has no such device or when GE_GFX_API names another interface: the override narrows
// a run to the instances of its interface.
inline std::unique_ptr<Rendering::IDevice> CreateTestDeviceOfInterface(const Rendering::DeviceDesc& desc,
                                                                       std::string& skipReason)
{
    std::unique_ptr<Rendering::IDevice> device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
    {
        skipReason = std::string("no ") + GraphicsInterfaceName(desc.preferredAPI) + " device";
        return nullptr;
    }
    if (device->GetAPI() != desc.preferredAPI)
    {
        skipReason = std::string("GE_GFX_API replaced the ") + GraphicsInterfaceName(desc.preferredAPI) +
                     " device with a " + GraphicsInterfaceName(device->GetAPI()) + " one";
        device->Shutdown();
        return nullptr;
    }
    return device;
}

} // namespace GameEngine::TestUtils
