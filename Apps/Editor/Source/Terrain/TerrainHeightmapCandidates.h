#pragma once

#include "Assets/AssetSearchProvider.h"
#include "Image/ImageHeader.h"
#include "Types/FlatMap.h"

#include <filesystem>
#include <mutex>
#include <optional>
#include <string>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{

class AssetField;
class AssetRegistry;
struct AssetIndexRecord;

// The Heightmap row's candidates: every asset TerrainService::ReadsHeightmapAsset accepts, with the raw
// heightmaps and the images of more than 8 bits a sample listed first and the other images behind
// "Show all images". An image header is read on a job, once while its file is unchanged.
class TerrainHeightmapCandidates
{
public:
    // Sets `field` to these candidates. `registry` holds the raw grid settings and outlives the field;
    // `jobs` reads the image headers.
    static void ApplyTo(AssetField& field, const AssetRegistry& registry, JobSystem::WorkStealingThreadPool& jobs);

    explicit TerrainHeightmapCandidates(const AssetRegistry& registry);

    // How the picker lists `record`. Thread-safe for images: the provider asks with ReadFiles on a job.
    AssetSearchProvider::Listing Describe(const AssetIndexRecord& record, AssetSearchProvider::ListingRead read);

private:
    struct HeaderEntry
    {
        std::filesystem::file_time_type LastModified;
        Image::ImageHeader Header;
    };

    AssetSearchProvider::Listing DescribeRaw(const AssetIndexRecord& record) const;
    std::optional<Image::ImageHeader> CachedHeader(const AssetIndexRecord& record);
    Image::ImageHeader ReadHeader(const AssetIndexRecord& record);

    const AssetRegistry& m_Registry;
    std::mutex m_HeadersMutex;
    FlatMap<std::string, HeaderEntry> m_Headers;
};

} // namespace GameEngine
