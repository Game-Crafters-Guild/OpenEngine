#include "Engine/Rendering/ResidentTextureReport.h"

#include "Rendering/Core/Device.h"
#include "Rendering/Core/DeviceFormatting.h"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace GameEngine
{
namespace Engine::Renderer
{
namespace
{

const char* BackendName(Rendering::GraphicsAPI api)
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
        break;
    }
    return "Unknown";
}

// Adds one device row to the remainder unless its handle is in `listed` (sorted).
void AddUnlistedRow(ResidentTextureReport& report, const std::vector<Rendering::Detail::HandleType>& listed,
                    const Rendering::DebugResourceInfo& row)
{
    if (row.Type != Rendering::DebugResourceInfo::Kind::Texture)
        return;
    if (row.Texture.IsValid() && std::binary_search(listed.begin(), listed.end(), row.Texture.id))
        return;
    auto bucket = std::find_if(report.Remainder.begin(), report.Remainder.end(),
                               [&row](const ResidentTextureRemainder& entry) { return entry.Name == row.Name; });
    if (bucket == report.Remainder.end())
        bucket = report.Remainder.insert(report.Remainder.end(), ResidentTextureRemainder{row.Name});
    ++bucket->Count;
    bucket->Bytes += row.Bytes;
    report.RemainderBytes += row.Bytes;
}

nlohmann::ordered_json DeviceRowToJson(const Rendering::DebugResourceInfo& row)
{
    return {{"name", row.Name},
            {"bytes", row.Bytes},
            {"width", row.Width},
            {"height", row.Height},
            {"format", Rendering::ToString(row.Format)},
            {"mipLevels", row.MipLevels},
            {"arrayLayers", row.ArrayLayers},
            {"sampleCount", row.SampleCount},
            {"usage", static_cast<uint32_t>(row.Usage)}};
}

} // namespace

ResidentTextureReport BuildResidentTextureReport(const Rendering::IDevice& device, const TextureService& textures)
{
    ResidentTextureReport report;
    report.Backend = BackendName(device.GetAPI());
    report.TotalBytes = device.DebugGetTextureBytes();
    textures.DebugEnumerateResidentTextures(
        [&report](const ResidentTextureInfo& row) { report.Listed.push_back(row); });

    std::vector<Rendering::Detail::HandleType> listed;
    for (const ResidentTextureInfo& row : report.Listed)
    {
        report.ListedBytes += row.Texture.Bytes + row.Companion.Bytes;
        listed.push_back(row.Texture.Texture.id);
        if (row.Companion.Texture.IsValid())
            listed.push_back(row.Companion.Texture.id);
    }
    std::sort(listed.begin(), listed.end());
    device.DebugEnumerateResources(
        [&report, &listed](const Rendering::DebugResourceInfo& row) { AddUnlistedRow(report, listed, row); });
    std::sort(report.Remainder.begin(), report.Remainder.end(),
              [](const ResidentTextureRemainder& a, const ResidentTextureRemainder& b) { return a.Bytes > b.Bytes; });
    report.Steady = device.DebugGetTextureBytes() == report.TotalBytes;
    return report;
}

std::string ResidentTextureReportToJson(const ResidentTextureReport& report)
{
    nlohmann::ordered_json listed = nlohmann::ordered_json::array();
    for (const ResidentTextureInfo& row : report.Listed)
    {
        nlohmann::ordered_json entry = DeviceRowToJson(row.Texture);
        entry["guid"] = row.Guid.ToString();
        entry["companionBytes"] = row.Companion.Bytes;
        listed.push_back(std::move(entry));
    }
    nlohmann::ordered_json remainder = nlohmann::ordered_json::array();
    for (const ResidentTextureRemainder& bucket : report.Remainder)
        remainder.push_back({{"name", bucket.Name}, {"count", bucket.Count}, {"bytes", bucket.Bytes}});

    const nlohmann::ordered_json json = {{"backend", report.Backend},
                                         {"frame", report.Frame},
                                         {"settled", report.Settled},
                                         {"steady", report.Steady},
                                         {"totalBytes", report.TotalBytes},
                                         {"listedBytes", report.ListedBytes},
                                         {"remainderBytes", report.RemainderBytes},
                                         {"balanced", report.Balanced()},
                                         {"listed", std::move(listed)},
                                         {"remainder", std::move(remainder)}};
    return json.dump(2);
}

} // namespace Engine::Renderer
} // namespace GameEngine
