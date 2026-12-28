#pragma once

#include "Rendering/Core/Device.h"

#include <memory>

// The description of the fast test device: Vulkan, no validation layer, fault injection from the environment.
inline GameEngine::Rendering::DeviceDesc FastVulkanDeviceDesc()
{
    GameEngine::Rendering::DeviceDesc desc{};
    desc.preferredAPI = GameEngine::Rendering::GraphicsAPI::Vulkan;
    desc.enableDebugLayer = false;
    desc.enableDynamicRendering = true;
    desc.allowFaultInjectionFromEnvironment = true;
    return desc;
}

inline std::unique_ptr<GameEngine::Rendering::IDevice> CreateVulkanDeviceFast()
{
    const GameEngine::Rendering::DeviceDesc desc = FastVulkanDeviceDesc();
    auto device = GameEngine::Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        return nullptr;
    return device;
}
