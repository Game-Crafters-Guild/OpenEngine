#pragma once

#include "Engine/Rendering/TextureService.h"

#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine
{
namespace Rendering
{
class IDevice;
}

namespace Engine::Renderer
{

/// The device textures with one debug label that the service's list does not hold.
struct ResidentTextureRemainder
{
    std::string Name;
    uint32_t Count = 0;
    uint64_t Bytes = 0;
};

/// Debug: the textures a device holds at one moment. Each device texture is in the service's list
/// (by GUID, with its companion) or in the remainder (by label), so ListedBytes + RemainderBytes
/// equals TotalBytes when the count is correct.
struct ResidentTextureReport
{
    /// The device's graphics API. A backend without IDevice::DebugDescribeTexture lists nothing, and
    /// its asset textures are in the remainder.
    std::string Backend;
    /// IDevice::DebugGetTextureBytes before the list was read.
    uint64_t TotalBytes = 0;
    /// False when the total changed while the list was read: then the list and the total disagree.
    bool Steady = false;
    std::vector<ResidentTextureInfo> Listed;
    uint64_t ListedBytes = 0;
    /// Sorted by bytes, largest first.
    std::vector<ResidentTextureRemainder> Remainder;
    uint64_t RemainderBytes = 0;
    /// The caller's frame number and whether the caller's wait for a quiet frame ended settled.
    uint64_t Frame = 0;
    bool Settled = false;

    [[nodiscard]] bool Balanced() const { return ListedBytes + RemainderBytes == TotalBytes; }
};

/// Reads the device's texture total, the service's list and the device's rows. A device texture
/// that is not a listed texture or companion goes to the remainder under its label.
ResidentTextureReport BuildResidentTextureReport(const Rendering::IDevice& device, const TextureService& textures);

/// The report as indented JSON text.
std::string ResidentTextureReportToJson(const ResidentTextureReport& report);

} // namespace Engine::Renderer
} // namespace GameEngine
