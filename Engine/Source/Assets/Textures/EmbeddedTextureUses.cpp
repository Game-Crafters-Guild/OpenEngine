#include "Assets/Textures/EmbeddedTextureUses.h"

#include "Assets/ModelAsset.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Types/ParseNumber.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <limits>

namespace GameEngine {

namespace
{
constexpr std::string_view kLinearTerm = "linear";
constexpr std::string_view kCoverageTerm = "coverage=";

// The meta value that an image file with these uses holds for `key`, for the readers of an image
// file's tags. False when it holds none.
bool ReadUsesAsMetadata(const EmbeddedTextureUses& uses, const char* key, std::string& value)
{
    const std::string_view name = key;
    if (name == kTextureUsageMetaKey && uses.Usage != TextureCookUsage::Auto)
        value = TextureCookUsageMetaValue(uses.Usage);
    else if (name == kTextureColorSpaceMetaKey && uses.Linear)
        value = TextureColorSpaceMetaValue(TextureColorSpace::Linear);
    else if (name == kTextureAlphaCoverageMetaKey && uses.CoverageCutoff)
        value = kTextureAlphaCoverageDefault;
    else if (name == kTextureAlphaCutoffMetaKey && uses.CoverageCutoff)
        value = TextureAlphaCutoffMetaValue(*uses.CoverageCutoff);
    else
        return false;
    return true;
}

// The text form of `uses` ("color", "normal;linear", "color;coverage=0.5"): a term of the key and one
// field of a packaged model's record.
std::string FormatEmbeddedTextureUses(const EmbeddedTextureUses& uses)
{
    std::vector<std::string> terms{TextureCookUsageMetaValue(uses.Usage)};
    if (uses.Linear)
        terms.emplace_back(kLinearTerm);
    if (uses.CoverageCutoff)
        terms.push_back(std::string(kCoverageTerm) + TextureAlphaCutoffMetaValue(*uses.CoverageCutoff));
    return Join(terms, ";");
}

// False for text that FormatEmbeddedTextureUses does not write; `uses` is then unchanged.
bool ParseEmbeddedTextureUses(std::string_view text, EmbeddedTextureUses& uses)
{
    const std::vector<std::string_view> terms = Split(text, ';');
    if (terms.empty())
        return false;
    EmbeddedTextureUses parsed;
    const std::string usage(terms.front());
    if (usage != TextureCookUsageMetaValue(TextureCookUsage::Auto) && !ParseTextureCookUsageMeta(usage, parsed.Usage))
        return false;
    for (size_t index = 1; index < terms.size(); ++index)
    {
        const std::string_view term = terms[index];
        if (term == kLinearTerm)
        {
            parsed.Linear = true;
            continue;
        }
        TextureCookSettings settings;
        std::string error;
        if (!term.starts_with(kCoverageTerm) ||
            !ParseTextureAlphaCoverageMeta("1", std::string(term.substr(kCoverageTerm.size())), settings, error))
            return false;
        parsed.CoverageCutoff = settings.AlphaCoverageCutoff;
    }
    uses = parsed;
    return true;
}

EmbeddedTextureClass ClassOf(TextureCookUsage usage, bool linear)
{
    if (usage == TextureCookUsage::Normal)
        return EmbeddedTextureClass::Normal;
    return linear ? EmbeddedTextureClass::Data : EmbeddedTextureClass::Color;
}
} // namespace

EmbeddedTextureClass EmbeddedTextureClassOfSlot(StringId slotName, bool linearData)
{
    return ClassOf(TextureCookUsageForMaterialSlot(slotName), linearData);
}

std::optional<uint32> EmbeddedImageIndex(std::string_view reference)
{
    if (!IsEmbeddedTextureRef(reference))
        return std::nullopt;
    const std::optional<uint64> index = ParseUnsigned(reference.substr(kEmbeddedTexturePrefixLen));
    if (!index || *index > std::numeric_limits<uint32>::max())
        return std::nullopt;
    return static_cast<uint32>(*index);
}

void AddEmbeddedTextureUse(EmbeddedTextureUses& uses, StringId slotName, bool linearData,
                           std::optional<float> maskCutoff, const std::string& extensionLower)
{
    TextureCookUsage usage = TextureCookUsageForMaterialSlot(slotName);
    // A color slot that its surface declares `linear` reads every channel as data.
    if (linearData && usage == TextureCookUsage::Color)
        usage = TextureCookUsage::Packed;
    // Within one class, one cook serves every pair of usages.
    uses.Usage = *WidenTextureCookUsage(uses.Usage, usage);
    uses.Linear = linearData;
    if (maskCutoff && IsOpacityTextureSlot(slotName))
    {
        const auto readMetadata = [&uses](const char* key, std::string& value)
        { return ReadUsesAsMetadata(uses, key, value); };
        if (const std::optional<float> cutoff = MaskedTextureCoverageCutoff(extensionLower, readMetadata, *maskCutoff))
            uses.CoverageCutoff = *cutoff;
    }
}

bool ResolveEmbeddedTextureCookInputs(const EmbeddedTextureUses& uses, const std::string& extensionLower,
                                      TextureCookInputs& inputs, std::string& error)
{
    return ResolveTextureCookInputs(
        extensionLower, [&uses](const char* key, std::string& value) { return ReadUsesAsMetadata(uses, key, value); },
        inputs, error);
}

GUID EmbeddedTextureKey(uint64 contentHash, size_t size, const EmbeddedTextureUses& uses)
{
    const GUID content = GUID::Derive(GUID{}, "embedded:" + std::to_string(contentHash) + ":" + std::to_string(size));
    return GUID::Derive(content, FormatEmbeddedTextureUses(uses));
}

std::string FormatModelEmbeddedTextureUses(std::span<const EmbeddedImageUses> images)
{
    std::vector<std::string> lines;
    lines.reserve(images.size());
    for (const EmbeddedImageUses& image : images)
    {
        std::vector<std::string> classes;
        for (const std::optional<EmbeddedTextureUses>& uses : image)
            if (uses)
                classes.push_back(FormatEmbeddedTextureUses(*uses));
        lines.push_back(Join(classes, ","));
    }
    return Join(lines, "\n");
}

bool ParseModelEmbeddedTextureUses(std::string_view text, std::vector<EmbeddedImageUses>& images)
{
    images.clear();
    for (const std::string_view line : Split(text, '\n'))
    {
        EmbeddedImageUses& image = images.emplace_back();
        for (const std::string_view field : Split(line, ','))
        {
            EmbeddedTextureUses uses;
            std::optional<EmbeddedTextureUses>* slot = nullptr;
            if (ParseEmbeddedTextureUses(field, uses))
                slot = &image[static_cast<size_t>(ClassOf(uses.Usage, uses.Linear))];
            if (!slot || slot->has_value())
            {
                images.clear();
                return false;
            }
            *slot = uses;
        }
    }
    return true;
}

} // namespace GameEngine
