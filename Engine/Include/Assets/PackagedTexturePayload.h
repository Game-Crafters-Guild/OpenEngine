#pragma once

#include "AssetCore/GUID.h"

#include <filesystem>
#include <optional>
#include <string>

namespace GameEngine
{
class AssetRegistry;

// Generated export metadata: the filename, within the owning mount's Tex directory, of the
// one payload the export cooked for the texture: BCn per the texture's settings (BC6H for an
// HDR source, classified or not), uncompressed pixels for Compression None and an
// unclassified LDR texture.
inline constexpr const char* kTexturePackagedMetaKey = "assets.texture.packaged";

/// How a texture load reads its meta values: the session value first, as the load applies it. The decode and the
/// load's caller read AssetRegistry::TryGetSessionOrStoredMetaValue. A load step must not reach the disk (WithoutDisk):
/// it reads TryGetSessionOrStoredMetaValueWithoutDisk, and a value that only the disk can give sets Unknown.
struct TextureMetaLookup
{
    const AssetRegistry& Registry;
    bool WithoutDisk = false;
    mutable bool Unknown = false;

    bool Read(const std::filesystem::path& assetPath, const char* key, std::string& value) const;
};

/// Resolve a finished package payload without reading or hashing the source image.
/// Nullopt means an authored source; an empty path means malformed package metadata.
std::optional<std::filesystem::path> ResolvePackagedTexturePayload(const TextureMetaLookup& meta, const GUID& guid);
} // namespace GameEngine
