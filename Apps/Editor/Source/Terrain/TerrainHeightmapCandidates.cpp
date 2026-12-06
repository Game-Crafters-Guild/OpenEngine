#include "Terrain/TerrainHeightmapCandidates.h"

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetRegistry.h"
#include "TerrainECS/RawHeightmap.h"
#include "TerrainECS/TerrainService.h"
#include "Types/StringUtils.h"
#include "UI/AssetField.h"

#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace GameEngine
{

namespace
{
// An image with more bits a sample than this is a heightmap; one with this many or fewer gives at
// most 256 height steps and waits behind "Show all images".
constexpr uint32_t kMostBitsOfAColorImage = 8;
// The bits a sample of a float format (.r32, Radiance HDR).
constexpr uint32_t kFloatBitsPerSample = 32;

bool IsHeightmapCandidate(const AssetIndexRecord& record)
{
    return TerrainECS::TerrainService::ReadsHeightmapAsset(record.Type, record.Path);
}

std::string FormatExtent(uint32_t width, uint32_t height)
{
    return std::to_string(width) + " x " + std::to_string(height);
}

std::string FormatSampleType(uint32_t bitsPerSample)
{
    return std::to_string(bitsPerSample) + (bitsPerSample == kFloatBitsPerSample ? "-bit float" : "-bit");
}
} // namespace

void TerrainHeightmapCandidates::ApplyTo(AssetField& field, const AssetRegistry& registry,
                                         JobSystem::WorkStealingThreadPool& jobs)
{
    field.SetAcceptedTypes({AssetType::TerrainHeightmap, AssetType::Texture});
    field.SetMetadataFilter(IsHeightmapCandidate);
    field.SetCandidateText({
        .Placeholder = "Search heightmaps",
        // It names each file type the default list shows, so it is true when only 8-bit images are
        // present. The 360 px status bar holds one line: a longer text wraps and is clipped.
        .NoCandidates = "Drag a .r16, .r32, .hdr or 16-bit PNG/PSD/PNM into Assets.",
        .Refusal = "Drop a .r16 or .r32 heightmap, or a PNG, JPEG, TGA, BMP, HDR, PSD, GIF, PIC or PNM image.",
        .ListedName = "heightmaps",
        .AllName = "all images",
    });
    field.SetListPreference(
        [candidates = std::make_shared<TerrainHeightmapCandidates>(registry)](
            const AssetIndexRecord& record, AssetSearchProvider::ListingRead read) {
            return candidates->Describe(record, read);
        },
        jobs);
}

TerrainHeightmapCandidates::TerrainHeightmapCandidates(const AssetRegistry& registry)
    : m_Registry(registry)
{
}

AssetSearchProvider::Listing TerrainHeightmapCandidates::Describe(const AssetIndexRecord& record,
                                                                  AssetSearchProvider::ListingRead read)
{
    if (record.Type == AssetType::TerrainHeightmap)
        return DescribeRaw(record);
    std::optional<Image::ImageHeader> header = CachedHeader(record);
    if (!header)
    {
        if (read == AssetSearchProvider::ListingRead::CachedOnly)
            return {.Listed = false, .Pending = true, .FromFile = true};
        header = ReadHeader(record);
    }
    if (!header->Valid)
        return {.Listed = false, .FromFile = true};
    return {.Listed = header->BitsPerSample > kMostBitsOfAColorImage,
            .DetailPrefix =
                FormatExtent(header->Width, header->Height) + ", " + FormatSampleType(header->BitsPerSample),
            .FromFile = true};
}

// A raw file records no grid: the grid comes from its size and its Samples X and Samples Z.
AssetSearchProvider::Listing TerrainHeightmapCandidates::DescribeRaw(const AssetIndexRecord& record) const
{
    const bool floatSamples = ToLowerAscii(record.Path.extension().string()) == ".r32";
    const std::size_t bytesPerSample = floatSamples ? sizeof(float) : sizeof(uint16_t);
    const std::string sampleType = FormatSampleType(static_cast<uint32_t>(bytesPerSample * CHAR_BIT));
    TerrainECS::RawHeightmapLayout declared;
    TerrainECS::RawHeightmapLayout layout;
    const bool resolved =
        TerrainECS::ResolveDeclaredRawHeightmapLayout(TerrainECS::ReadRawHeightmapSettings(m_Registry, record.Path),
                                                      declared)
            .empty() &&
        TerrainECS::ResolveRawHeightmapLayout(record.FileSize, bytesPerSample, declared.Width, declared.Height, layout)
            .empty();
    if (!resolved)
        return {true, sampleType + ", set Samples X and Samples Z"};
    return {true, FormatExtent(layout.Width, layout.Height) + ", " + sampleType};
}

// The header read while the file had its current modification time; empty when none was read.
std::optional<Image::ImageHeader> TerrainHeightmapCandidates::CachedHeader(const AssetIndexRecord& record)
{
    std::lock_guard lock(m_HeadersMutex);
    const HeaderEntry* entry = m_Headers.Find(record.Path.generic_string());
    if (!entry || entry->LastModified != record.LastModified)
        return std::nullopt;
    return entry->Header;
}

// Reads the header outside the lock, then keeps it for the file's modification time.
Image::ImageHeader TerrainHeightmapCandidates::ReadHeader(const AssetIndexRecord& record)
{
    const Image::ImageHeader header = Image::ReadImageHeader(record.Path);
    std::lock_guard lock(m_HeadersMutex);
    m_Headers.InsertOrAssign(record.Path.generic_string(), {record.LastModified, header});
    return header;
}

} // namespace GameEngine
