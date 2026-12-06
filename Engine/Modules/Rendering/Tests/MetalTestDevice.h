#pragma once

#include "Rendering/Core/Device.h"

#include <memory>

namespace GameEngine::Rendering::Tests
{

/// Creates a Metal device with no swapchain. Returns null when no Metal device initializes, so the
/// test can skip.
inline std::unique_ptr<IDevice> CreateHeadlessMetalDevice()
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Metal;
    desc.enableSwapchain = false;
    auto device = DeviceFactory::CreateDevice(desc);
    if (device && device->Initialize(desc) && device->GetAPI() == GraphicsAPI::Metal)
        return device;
    return nullptr;
}

} // namespace GameEngine::Rendering::Tests
