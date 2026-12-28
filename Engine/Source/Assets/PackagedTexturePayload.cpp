#include "Assets/PackagedTexturePayload.h"

#include "AssetDatabase/AssetDatabasePaths.h"
#include "Assets/AssetRegistry.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <string>

namespace GameEngine
{
namespace
{
bool IsPayloadFilename(const std::string& filename)
{
    return !filename.empty() && filename.find_first_of("/\\:") == std::string::npos &&
           std::filesystem::path(filename).extension() == ".ktx2";
}
}

bool TextureMetaLookup::Read(const std::filesystem::path& assetPath, const char* key, std::string& value) const
{
    if (!WithoutDisk)
        return Registry.TryGetSessionOrStoredMetaValue(assetPath, key, value);
    const std::optional<bool> found = Registry.TryGetSessionOrStoredMetaValueWithoutDisk(assetPath, key, value);
    Unknown = Unknown || !found;
    return found.value_or(false);
}

std::optional<std::filesystem::path> ResolvePackagedTexturePayload(const TextureMetaLookup& meta, const GUID& guid)
{
    const AssetRegistry& registry = meta.Registry;
    AssetMetadata metadata;
    if (registry.GetDerivedArtifactPolicy(guid).CooksOnMiss ||
        !registry.TryGetAssetMetadata(guid, metadata))
        return std::nullopt;
    std::string payload;
    if (!meta.Read(metadata.Path, kTexturePackagedMetaKey, payload))
        return std::nullopt;
    const auto root = registry.TryGetCacheRoot(guid);
    if (!root || !IsPayloadFilename(payload))
    {
        Logger::Log::Error("TextureAsset[{}]: invalid packaged payload; rebuild the package", PathToNativeUtf8(metadata.Path));
        return std::filesystem::path{};
    }
    return *root / AssetDatabase::kTextureCacheDirectoryName / payload;
}
} // namespace GameEngine
