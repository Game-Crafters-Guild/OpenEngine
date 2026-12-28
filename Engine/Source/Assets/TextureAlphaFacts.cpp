#include "Assets/TextureAlphaFacts.h"

#include "Assets/AlphaCutoffThreshold.h"
#include "Assets/AssetRegistry.h"
#include "Assets/TextureAlphaProbe.h"
#include "Assets/TextureCook.h"
#include "Types/PathUtils.h"

#include <fstream>
#include <iterator>
#include <vector>

namespace GameEngine
{
namespace
{
constexpr std::string_view kNoAlphaChannelValue = "none";
} // namespace

std::optional<std::string> TextureAlphaMetaValue(const uint8* bytes, size_t size, std::string_view extension)
{
    // The header tier alone: the decode tier answers only a KTX2 container (ProbeTextureMinAlphaFromBytes), and the
    // cook takes no KTX2 source (IsTextureCookSourceExtension), so a lowest alpha is never known here.
    if (ProbeTextureAlphaFromBytes(bytes, size, extension) == TextureAlphaContent::NoAlphaSource)
        return std::string(kNoAlphaChannelValue);
    return std::nullopt;
}

TextureAlphaFacts ReadTextureAlphaFacts(const AssetRegistry& registry, const std::filesystem::path& assetPath)
{
    std::string recorded;
    const bool recordedNone =
        registry.TryGetSessionOrStoredMetaValue(assetPath, kTexturePackagedAlphaMetaKey, recorded) &&
        recorded == kNoAlphaChannelValue;
    TextureAlphaFacts facts;
    // The export's record, else the header tier: a source with no alpha channel needs no decode.
    if (recordedNone || ProbeTextureFileAlpha(assetPath) == TextureAlphaContent::NoAlphaSource)
    {
        facts.Status = TextureAlphaProbeStatus::Answered;
        facts.NoAlphaSource = true;
        return facts;
    }
    const TextureAlphaProbeResult probe = ProbeTextureMinAlphaFromFile(assetPath);
    facts.Status = probe.Status;
    facts.MinAlpha = probe.MinAlpha;
    return facts;
}

TextureAlphaFacts ExportedTextureAlphaFacts(const std::filesystem::path& stagedPath)
{
    TextureAlphaFacts facts;
    if (!IsTextureCookSourceExtension(LowerCaseExtension(stagedPath)))
    {
        if (ProbeTextureFileAlpha(stagedPath) == TextureAlphaContent::NoAlphaSource)
        {
            facts.Status = TextureAlphaProbeStatus::Answered;
            facts.NoAlphaSource = true;
            return facts;
        }
        const TextureAlphaProbeResult probe = ProbeTextureMinAlphaFromFile(stagedPath);
        facts.Status = probe.Status;
        facts.MinAlpha = probe.MinAlpha;
        return facts;
    }
    std::ifstream file(stagedPath, std::ios::binary);
    const std::vector<uint8> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    if (TextureAlphaMetaValue(bytes.data(), bytes.size(), LowerCaseExtension(stagedPath)))
    {
        facts.Status = TextureAlphaProbeStatus::Answered;
        facts.NoAlphaSource = true;
    }
    return facts;
}

bool TextureAlphaCannotDiscard(const TextureAlphaFacts& facts, float cutoff)
{
    if (facts.Status != TextureAlphaProbeStatus::Answered)
        return false;
    // No alpha channel: no authored cutout for the cook to erase, so Opaque is right at any cutoff.
    if (facts.NoAlphaSource)
        return true;
    // The cooked alpha can fall up to kCookedAlphaDropBound below the source's; no threshold means no proof.
    const std::optional<uint32_t> threshold = AlphaCutoffOpaqueThreshold(cutoff, kCookedAlphaDropBound);
    return threshold && static_cast<uint32_t>(facts.MinAlpha) >= *threshold;
}

bool TextureAlphaIsUniformlyOpaque(const TextureAlphaFacts& facts)
{
    return facts.Status == TextureAlphaProbeStatus::Answered && (facts.NoAlphaSource || facts.MinAlpha == 255u);
}
} // namespace GameEngine
