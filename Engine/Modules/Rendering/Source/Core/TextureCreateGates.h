#pragma once

// TextureCreateGates.h — the checks a backend's CreateTexture makes on a TextureDesc before it allocates.
// Each gate logs one error that names the texture; when a gate refuses, the backend returns INVALID_TEXTURE_HANDLE.

#include "Rendering/Core/Device.h"
#include "Rendering/Core/DeviceFormatting.h"
#include "Logger/Logger.h"

#include <algorithm>

namespace GameEngine::Rendering
{

/// True when `device` must refuse `desc` because its own IsTextureFormatSupported answers NO. Logs the reason
/// either way. Developer configs (GE_DEV_DIAG) refuse; Release leaves the texture to the API.
inline bool TextureFormatSupportGateRefuses(const IDevice& device, const TextureDesc& desc)
{
    const auto format = static_cast<TextureFormat>(desc.format);
    if (device.IsTextureFormatSupported(format, desc.usage))
        return false;

    const char* name = desc.debugName ? desc.debugName : "<unnamed>";
    Logger::Log::Error("CreateTexture: '{}' asks for {} with usage {}, which this device reports as "
                       "unsupported; fix the declaration or pick the format through "
                       "IsTextureFormatSupported",
                       name, ToString(format), FormatTextureUsage(desc.usage));
#if defined(GE_DEV_DIAG)
    return true;
#else
    return false;
#endif
}

/// True when `desc` asks for a side or a layer count over the device's texture limits. Refuses in every config:
/// the API does not define a create past a limit (Metal's validation stops the process; a Vulkan driver can return
/// a valid image). A volume (IsVolumeTexture) is a 3D texture; a cube face is one layer.
inline bool TextureSizeGateRefuses(const IDevice& device, const TextureDesc& desc)
{
    const RenderingDeviceCapabilities& caps = device.GetCapabilities();
    const char* name = desc.debugName ? desc.debugName : "<unnamed>";
    const bool is3D = IsVolumeTexture(desc);
    const uint32_t side = std::max({desc.width, desc.height, is3D ? desc.depth : 1u});
    const uint32_t sideLimit = is3D ? caps.maxTextureDimension3D : caps.maxTextureDimension2D;
    const char* sideField = is3D ? "maxTextureDimension3D" : "maxTextureDimension2D";
    if (side > sideLimit)
    {
        Logger::Log::Error("CreateTexture: '{}' asks for {}x{}x{}, over this device's {} of {}; the texture is not "
                           "made. Size it from RenderingDeviceCapabilities::{}",
                           name, desc.width, desc.height, desc.depth, sideField, sideLimit, sideField);
        return true;
    }
    if (!is3D && desc.arrayLayers > caps.maxTextureArrayLayers)
    {
        Logger::Log::Error("CreateTexture: '{}' asks for {} array layers, over this device's maxTextureArrayLayers "
                           "of {}; the texture is not made. Size it from "
                           "RenderingDeviceCapabilities::maxTextureArrayLayers",
                           name, desc.arrayLayers, caps.maxTextureArrayLayers);
        return true;
    }
    return false;
}

} // namespace GameEngine::Rendering
