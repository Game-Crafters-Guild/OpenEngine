#pragma once

#include "Rendering/Core/Device.h"

#include <memory>

namespace RayQueryTestDetail
{
inline GameEngine::Rendering::DeviceDesc MakeVulkanDesc(bool enableVulkanValidation)
{
    GameEngine::Rendering::DeviceDesc desc{};
    desc.preferredAPI = GameEngine::Rendering::GraphicsAPI::Vulkan;
    desc.enableDebugLayer = enableVulkanValidation;
    desc.enableDynamicRendering = true;
    desc.allowFaultInjectionFromEnvironment = true;
    return desc;
}

inline GameEngine::Rendering::DeviceDesc MakeMetalDesc()
{
    GameEngine::Rendering::DeviceDesc desc{};
    desc.preferredAPI = GameEngine::Rendering::GraphicsAPI::Metal;
    return desc;
}
}  // namespace RayQueryTestDetail

// Vulkan with ray query, else Metal; null when no backend has an acceleration-structure backend.
// With enableVulkanValidation, a Vulkan device without the layer still returns:
// a Vulkan caller checks GetValidationStats().Enabled and skips.
template <typename MakeVulkanFn, typename MakeMetalFn>
inline std::unique_ptr<GameEngine::Rendering::IDevice> CreateRayQueryDeviceWithFactories(
    MakeVulkanFn&& makeVulkan, MakeMetalFn&& makeMetal, bool enableVulkanValidation = false)
{
    const GameEngine::Rendering::DeviceDesc vulkanDesc =
        RayQueryTestDetail::MakeVulkanDesc(enableVulkanValidation);
    if (auto vulkanDevice = makeVulkan(vulkanDesc);
        vulkanDevice && vulkanDevice->Initialize(vulkanDesc))
    {
        if (vulkanDevice->GetCapabilities().supportsRayQuery &&
            vulkanDevice->GetAccelerationStructureBackend() != nullptr)
        {
            return vulkanDevice;
        }
        vulkanDevice->Shutdown();
    }

    const GameEngine::Rendering::DeviceDesc metalDesc = RayQueryTestDetail::MakeMetalDesc();
    if (auto metalDevice = makeMetal(metalDesc);
        metalDevice && metalDevice->Initialize(metalDesc))
    {
        if (metalDevice->GetAPI() == GameEngine::Rendering::GraphicsAPI::Metal &&
            metalDevice->GetCapabilities().supportsRayQuery &&
            metalDevice->GetAccelerationStructureBackend() != nullptr)
        {
            return metalDevice;
        }
        metalDevice->Shutdown();
    }
    return nullptr;
}

// CreateRayQueryDeviceWithFactories with the device factory. Each caller owns its device:
// device-loss tests read the fault environment when the device is created.
inline std::unique_ptr<GameEngine::Rendering::IDevice> CreateRayQueryDevice(
    bool enableVulkanValidation = false)
{
    return CreateRayQueryDeviceWithFactories(
        [](const GameEngine::Rendering::DeviceDesc& desc)
        { return GameEngine::Rendering::DeviceFactory::CreateDevice(desc); },
        [](const GameEngine::Rendering::DeviceDesc& desc)
        { return GameEngine::Rendering::DeviceFactory::CreateDevice(desc); },
        enableVulkanValidation);
}
