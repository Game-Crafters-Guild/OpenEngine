#pragma once

namespace GameEngine
{
namespace Rendering
{

/// Keeps every loaded DLL of an installed driver (one under DriverStore\FileRepository) in the process until it ends.
/// Call it after each call that makes a Vulkan instance, because that call loads the graphics drivers.
/// Does nothing off Windows.
#if defined(_WIN32)
void PinVulkanDriverModules();
#else
inline void PinVulkanDriverModules() {}
#endif

} // namespace Rendering
} // namespace GameEngine
