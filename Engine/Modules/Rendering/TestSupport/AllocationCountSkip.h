#pragma once

// The skip rule of a test that counts the engine's allocations on a device.

#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/Device.h"

#include <string_view>

namespace GameEngine::Rendering::Testing
{

/// The skip reason of a count test on a device that a validation layer watches.
inline constexpr std::string_view kValidationLayerAllocationsCounted =
    "a validation layer is loaded on this device: it runs in this process on the recording thread, so its own "
    "operator new calls fall in every count window and the engine's count cannot be read; run without the layer";

/// True when `report` shows a validation layer on its device: the engine asked for the layer, or the runtime
/// reports an attached tool with the validation purpose (a layer forced in through VK_INSTANCE_LAYERS).
inline bool ValidationLayerInToolingReport(const GpuToolingReport& report)
{
    if (report.ValidationLayerEnabled)
        return true;
    for (const AttachedGraphicsTool& tool : report.AttachedTools)
    {
        if ((tool.PurposeBits & AttachedGraphicsTool::kValidationPurposeBit) != 0)
            return true;
    }
    return false;
}

/// The layer's skip reason for a count test on `device`, or empty when no validation layer watches it.
/// A suite that carries its own allocation hook (RenderGraphTests) takes this one. It reads the device's tooling
/// report, which allocates: call it outside every count window, and before the device shuts down.
inline std::string_view ValidationLayerCountSkipReason(const IDevice& device)
{
    if (ValidationLayerInToolingReport(device.GetGpuToolingReport()))
        return kValidationLayerAllocationsCounted;
    return {};
}

/// Why a count test on `device` cannot read the engine's own allocations (Engine.dll has no hook, or a layer
/// watches the device), or empty when it can. A suite that counts through Engine.dll (Engine/Tests) takes this one.
///
///     if (const std::string_view why = Rendering::Testing::EngineAllocationCountSkipReason(*device); !why.empty())
///         GTEST_SKIP() << why;
inline std::string_view EngineAllocationCountSkipReason(const IDevice& device)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        return Memory::Testing::kEngineAllocationsNotCounted;
    return ValidationLayerCountSkipReason(device);
}

} // namespace GameEngine::Rendering::Testing
