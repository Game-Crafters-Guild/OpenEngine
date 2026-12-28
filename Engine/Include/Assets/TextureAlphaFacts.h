#pragma once

#include "Assets/TextureAlphaDecodeProbe.h"
#include "Types/Types.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine
{
class AssetRegistry;

// Generated export metadata: "none" when the source that the export cooked has no alpha channel, else absent. The cook
// removes most sources, so a Player reads this and not the source.
inline constexpr const char* kTexturePackagedAlphaMetaKey = "assets.texture.packagedAlpha";

// What the Mask demotion and AlphaIsUniformlyOpaque know of a texture's alpha.
struct TextureAlphaFacts
{
    // Answered: NoAlphaSource or MinAlpha holds. Deferred: the decode cap was full; ask again later.
    TextureAlphaProbeStatus Status = TextureAlphaProbeStatus::Unprobeable;
    bool NoAlphaSource = false; // the source has no alpha channel: alpha is 1 everywhere
    uint8 MinAlpha = 0;         // the lowest alpha when the source has a channel
};

// The kTexturePackagedAlphaMetaKey value for a cooked source's bytes: "none" when its header has no alpha channel,
// else nullopt. It decodes nothing.
std::optional<std::string> TextureAlphaMetaValue(const uint8* bytes, size_t size, std::string_view extension);

// The alpha of the texture at `assetPath`: the export's record first, else the probes of the source file.
TextureAlphaFacts ReadTextureAlphaFacts(const AssetRegistry& registry, const std::filesystem::path& assetPath);

// The facts that a Player of an export reads for the staged texture at `stagedPath`, before the export cooks it: for a
// source that the texture cook replaces (IsTextureCookSourceExtension) only the record TextureAlphaMetaValue gives,
// else the probes of the file, as ReadTextureAlphaFacts reads a file that ships.
TextureAlphaFacts ExportedTextureAlphaFacts(const std::filesystem::path& stagedPath);

// True when no texel of an Answered texture is discarded at `cutoff` after the cook: no alpha channel, or a lowest
// alpha above the cutoff by more than the cook can lower it (kCookedAlphaDropBound).
bool TextureAlphaCannotDiscard(const TextureAlphaFacts& facts, float cutoff);

// True when every texel of an Answered texture has alpha 1.
bool TextureAlphaIsUniformlyOpaque(const TextureAlphaFacts& facts);
} // namespace GameEngine
