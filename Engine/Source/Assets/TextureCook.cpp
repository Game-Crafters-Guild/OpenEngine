#include "Assets/TextureCook.h"

#include "Assets/BlockLevelLayout.h"
#include "Assets/TextureCookWorkers.h"
#include "BlockCompression/BC7.h"
#include "FileSystem/FileSystem.h"
#include "Image/Decode.h"
#include "Image/Resample.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Memory/Arena.h"
#include "Memory/ScratchScope.h"
#include "Types/Fnv1a.h"
#include "Types/FunctionRef.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <climits>
#include <cstdint>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <limits>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <xlocale.h>
#endif

#if defined(GE_HAVE_KTX)
#include <ktx.h>
#include <vulkan/vulkan_core.h>
#endif
#if defined(GE_HAVE_DIRECTXTEX)
#include <DirectXTex.h>
#endif
// BC7 encodes through BlockCompression (bc7e) and every other BC format through DirectXTex:
// the cook encodes only when both are compiled in (GE_HAVE_BC7E: Engine/CMakeLists.txt).
#if defined(GE_HAVE_DIRECTXTEX) && defined(GE_HAVE_BC7E)
#define GE_TEXTURE_COOK_ENCODER 1
#endif

namespace GameEngine {

namespace
{
struct SlotUsage
{
    std::string_view Name;
    StringId Slot;
    TextureCookUsage Usage;
    // The surface shaders multiply this slot's alpha into the opacity that a Mask material cuts.
    bool CarriesOpacity = false;
};

constexpr SlotUsage MakeSlotUsage(std::string_view name, TextureCookUsage usage, bool carriesOpacity = false)
{
    return {name, HashStringId(name), usage, carriesOpacity};
}

constexpr SlotUsage kSlotUsages[] = {
    MakeSlotUsage("albedoMap", TextureCookUsage::Color, true),
    MakeSlotUsage("emissiveMap", TextureCookUsage::Color),
    MakeSlotUsage("triplanarAlbedoTop", TextureCookUsage::Color, true),
    MakeSlotUsage("triplanarAlbedoSide", TextureCookUsage::Color, true),
    MakeSlotUsage("triplanarAlbedoBottom", TextureCookUsage::Color, true),
    MakeSlotUsage("normalMap", TextureCookUsage::Normal),
    MakeSlotUsage("coatNormalMap", TextureCookUsage::Normal),
    MakeSlotUsage("triplanarNormalTop", TextureCookUsage::Normal),
    MakeSlotUsage("triplanarNormalSide", TextureCookUsage::Normal),
    MakeSlotUsage("triplanarNormalBottom", TextureCookUsage::Normal),
    MakeSlotUsage("metallicRoughnessMap", TextureCookUsage::Packed),
    MakeSlotUsage("aoMap", TextureCookUsage::Mask),
    MakeSlotUsage("roughnessMap", TextureCookUsage::Mask),
    MakeSlotUsage("metallicMap", TextureCookUsage::Mask),
    // The relief march reads R of a linear height map (1 = the polygon surface).
    MakeSlotUsage("heightMap", TextureCookUsage::Mask),
};

const SlotUsage* FindSlotUsage(StringId slotName)
{
    for (const auto& entry : kSlotUsages)
    {
        if (entry.Slot == slotName)
            return &entry;
    }
    return nullptr;
}

// The side of a BC block (4 x 4 pixels), the bytes of one BC7 block and of one RGBA8 texel. The BC7
// decode and the coverage search use them in every build, and the encoder in builds that have one.
constexpr uint32 kCompressionBlockSide = 4;
constexpr size_t kBC7BlockBytes = TextureFormatBlockBytes(TextureFormat::BC7);
constexpr size_t kTexelBytes = 4;
} // namespace

TextureCookUsage TextureCookUsageForMaterialSlot(StringId slotName)
{
    const SlotUsage* entry = FindSlotUsage(slotName);
    return entry ? entry->Usage : TextureCookUsage::Auto;
}

std::string_view TextureCookUsageSlotName(StringId slotName)
{
    const SlotUsage* entry = FindSlotUsage(slotName);
    return entry ? entry->Name : std::string_view{};
}

bool IsOpacityTextureSlot(StringId slotName)
{
    const SlotUsage* entry = FindSlotUsage(slotName);
    return entry && entry->CarriesOpacity;
}

std::optional<TextureCookUsage> WidenTextureCookUsage(TextureCookUsage current, TextureCookUsage required)
{
    if (required == TextureCookUsage::Auto || required == current)
        return current;
    if (current == TextureCookUsage::Auto)
        return required;
    // Two different usages, neither Auto: Mask and Packed are the only pair one cook serves.
    const bool maskAndPacked = (current == TextureCookUsage::Mask && required == TextureCookUsage::Packed) ||
                               (current == TextureCookUsage::Packed && required == TextureCookUsage::Mask);
    if (!maskAndPacked)
        return std::nullopt;
    return TextureCookUsage::Packed;
}

bool IsLinearTextureUsage(TextureCookUsage usage)
{
    return usage == TextureCookUsage::Normal || usage == TextureCookUsage::Mask ||
           usage == TextureCookUsage::Packed;
}

bool IsLinearTextureSlot(StringId slotName)
{
    return IsLinearTextureUsage(TextureCookUsageForMaterialSlot(slotName));
}

bool ResolveTextureCookInputs(
    const std::string& extensionLower,
    const std::function<bool(const char*, std::string&)>& readMetadata,
    TextureCookInputs& inputs, std::string& error)
{
    inputs = {};
    error.clear();
    std::string value;
    if (readMetadata(kTextureCompressionMetaKey, value))
        ParseTextureCookCompressionMeta(value, inputs.Settings.Compression);
    value.clear();
    if (readMetadata(kTextureUsageMetaKey, value))
        ParseTextureCookUsageMeta(value, inputs.Settings.Usage);
    value.clear();
    if (readMetadata(kTextureMipsMetaKey, value))
        inputs.Settings.MipsEnabled = value != "0";
    value.clear();
    if (readMetadata(kTextureMipLimitMetaKey, value) && !value.empty())
        inputs.Settings.MipLimit = static_cast<uint32>(std::strtoul(value.c_str(), nullptr, 10));
    inputs.ColorSpace = GuessTextureColorSpace(extensionLower);
    value.clear();
    if (readMetadata(kTextureColorSpaceMetaKey, value))
        ParseTextureColorSpaceMeta(value, inputs.ColorSpace);
    value.clear();
    if (!readMetadata(kTextureSwizzleMetaKey, value) || !ParseTextureSwizzleMeta(value, inputs.Swizzle))
        std::memset(inputs.Swizzle, 0, sizeof(inputs.Swizzle));
    std::string coverageEnabled, coverageCutoff;
    readMetadata(kTextureAlphaCoverageMetaKey, coverageEnabled);
    readMetadata(kTextureAlphaCutoffMetaKey, coverageCutoff);
    return ResolveTextureAlphaCoverage(coverageEnabled, coverageCutoff, extensionLower == ".hdr", inputs.Settings,
                                       error);
}

bool IsTextureCookSourceExtension(const std::string& extensionLower)
{
    return extensionLower == ".png" || extensionLower == ".jpg" || extensionLower == ".jpeg" ||
           extensionLower == ".bmp" || extensionLower == ".tga" || extensionLower == ".hdr" ||
           extensionLower == ".psd" || extensionLower == ".gif" || extensionLower == ".pic" ||
           extensionLower == ".pnm" || extensionLower == ".ppm" || extensionLower == ".pgm";
}

bool NeedsTextureCook(const TextureCookInputs& inputs, TextureCookOutput output)
{
    return output != TextureCookOutput::Uncompressed || inputs.Settings.MipsEnabled || inputs.Swizzle[0] != 0;
}

const char* TextureCookOutputName(TextureCookOutput output)
{
    // No default: -Wswitch fails the build when an output has no name.
    switch (output)
    {
    case TextureCookOutput::Uncompressed: return "Uncompressed";
    case TextureCookOutput::BC1:          return "BC1";
    case TextureCookOutput::BC4:          return "BC4";
    case TextureCookOutput::BC5:          return "BC5";
    case TextureCookOutput::BC6H:         return "BC6H";
    case TextureCookOutput::BC7:          return "BC7";
    }
    return "Unknown";
}

namespace
{
    constexpr size_t kCookHashDigits = 16;

    // The artifacts that one source keeps for each output, because several materials can ask one image for
    // different alpha cutoffs. A texture with more settings in use than this cooks again when it loads; its
    // picture is never wrong, because an artifact's name holds its settings.
    constexpr size_t kMaxArtifactsPerSource = 4;

    // The start of every artifact name of `guid` and `output` (TextureCookArtifactName).
    std::string TextureCookArtifactPrefix(const GUID& guid, TextureCookOutput output)
    {
        return guid.ToString() + "-" + TextureCookOutputName(output) + "-";
    }

    // The hash of the source in `name`; empty when `name` does not start with `texturePrefix`, the texture's GUID.
    std::string_view SourceHashInName(std::string_view name, std::string_view texturePrefix)
    {
        const size_t outputEnd = name.starts_with(texturePrefix) ? name.find('-', texturePrefix.size()) : name.npos;
        return outputEnd == name.npos ? std::string_view() : name.substr(outputEnd + 1, kCookHashDigits);
    }
}

std::string TextureCookArtifactName(const GUID& guid, uint64 sourceHash,
                                    const TextureCookInputs& inputs, TextureCookOutput output)
{
    char hashes[34];
    std::snprintf(hashes, sizeof(hashes), "%016llx-%016llx",
                  static_cast<unsigned long long>(sourceHash),
                  static_cast<unsigned long long>(ComputeTextureCookConfigHash(inputs, output)));
    return TextureCookArtifactPrefix(guid, output) + hashes + ".ktx2";
}

std::filesystem::path TextureCookVarianceCompanionPath(const std::filesystem::path& parentArtifact)
{
    std::filesystem::path companion = parentArtifact;
    companion.replace_extension(".nvar.ktx2");
    return companion;
}

void RemoveSupersededTextureCookArtifacts(const std::filesystem::path& kept, const GUID& guid,
                                          TextureCookOutput output)
{
    const std::string texturePrefix = guid.ToString() + "-";
    const std::string outputPrefix = TextureCookArtifactPrefix(guid, output);
    const std::string keptName = PathToUtf8(kept.filename());
    const std::string_view source = SourceHashInName(keptName, texturePrefix);

    std::vector<std::filesystem::path> staying = {kept, TextureCookVarianceCompanionPath(kept)};
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> others;
    std::error_code error; // RemoveSupersededSiblings logs a folder that cannot be listed
    for (std::filesystem::directory_iterator it(FileSystem::ExtendedLengthPath(kept.parent_path()), error), end;
         !error && it != end; it.increment(error))
    {
        const std::filesystem::path file = it->path().filename();
        const std::string name = PathToUtf8(file);
        if (SourceHashInName(name, texturePrefix) != source)
            continue;
        if (!name.starts_with(outputPrefix))
        {
            staying.push_back(file);
            continue;
        }
        // The artifacts of one GUID and output have names of one length; companions and temporary files are longer.
        std::error_code timeError;
        if (name.size() == keptName.size() && name != keptName)
            others.emplace_back(it->last_write_time(timeError), file);
    }
    std::sort(others.begin(), others.end(), std::greater<>());
    others.resize(std::min(others.size(), kMaxArtifactsPerSource - 1));
    for (const auto& [written, file] : others)
    {
        staying.push_back(file);
        staying.push_back(TextureCookVarianceCompanionPath(file));
    }
    FileSystem::RemoveSupersededSiblings(staying, texturePrefix, {}, {});
}

namespace
{
    // Bump when the cook recipe changes (filtering, encoder settings, container
    // layout): every cached artifact re-keys to a clean miss.
    constexpr uint32 kTextureCookVersion = 3;
    // Bump when the normal-variance companion recipe changes: only normal maps re-key.
    constexpr uint32 kNormalVarianceCompanionVersion = 1;
    // Bump when the alpha coverage recipe changes: only textures with coverage on re-key.
    constexpr uint32 kAlphaCoverageVersion = 6;

    // The smallest level the coverage rule corrects. A 2 x 2 or 1 x 1 level holds so few values
    // that the nearest one can sit far from level 0's share, so a chain that keeps its coverage
    // ends at its last level of this many texels or more.
    constexpr size_t kSmallestCorrectedTexels = 16;

    // Encoder-library versions folded into the config hash: a vcpkg bump that
    // changes artifact bytes under an unchanged recipe must re-key to a clean
    // miss, never serve a stale artifact (mirrors GE_MESHOPT_VERSION in the
    // mesh-LOD cook). The encoder versions only reach block-compressed outputs;
    // stbir shapes every mip chain.
#if defined(GE_HAVE_DIRECTXTEX)
    constexpr uint32 kDirectXTexVersion = DIRECTX_TEX_VERSION;
#else
    constexpr uint32 kDirectXTexVersion = 0;
#endif
#if defined(GE_STBIR_VERSION)
    constexpr const char* kStbirVersion = GE_STBIR_VERSION;
#else
    constexpr const char* kStbirVersion = "stbir-none";
#endif

    constexpr uint64 kFnvOffset = 14695981039346656037ull;
    constexpr uint64 kFnvPrime = 1099511628211ull;

    uint64 FnvAppend(uint64 hash, const void* data, size_t size)
    {
        const auto* bytes = static_cast<const uint8*>(data);
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= bytes[i];
            hash *= kFnvPrime;
        }
        return hash;
    }
}

bool ParseTextureCookCompressionMeta(const std::string& value, TextureCookCompression& out)
{
    if (value == "bc1") { out = TextureCookCompression::BC1; return true; }
    if (value == "bc4") { out = TextureCookCompression::BC4; return true; }
    if (value == "bc5") { out = TextureCookCompression::BC5; return true; }
    if (value == "bc6h") { out = TextureCookCompression::BC6H; return true; }
    if (value == "bc7") { out = TextureCookCompression::BC7; return true; }
    if (value == "none") { out = TextureCookCompression::None; return true; }
    return false; // "auto" / empty / unrecognized -> keep default
}

const char* TextureCookCompressionMetaValue(TextureCookCompression c)
{
    switch (c)
    {
    case TextureCookCompression::BC1:  return "bc1";
    case TextureCookCompression::BC4:  return "bc4";
    case TextureCookCompression::BC5:  return "bc5";
    case TextureCookCompression::BC6H: return "bc6h";
    case TextureCookCompression::BC7:  return "bc7";
    case TextureCookCompression::None: return "none";
    default:                           return "auto";
    }
}

bool ParseTextureCookUsageMeta(const std::string& value, TextureCookUsage& out)
{
    if (value == "color") { out = TextureCookUsage::Color; return true; }
    if (value == "normal") { out = TextureCookUsage::Normal; return true; }
    if (value == "mask") { out = TextureCookUsage::Mask; return true; }
    if (value == "packed") { out = TextureCookUsage::Packed; return true; }
    return false;
}

const char* TextureCookUsageMetaValue(TextureCookUsage u)
{
    switch (u)
    {
    case TextureCookUsage::Color:  return "color";
    case TextureCookUsage::Normal: return "normal";
    case TextureCookUsage::Mask:   return "mask";
    case TextureCookUsage::Packed: return "packed";
    default:                       return "auto";
    }
}

bool ParseTextureFilterMeta(const std::string& value, TextureFilterMode& out)
{
    if (value == "trilinear") { out = TextureFilterMode::Trilinear; return true; }
    if (value == "bilinear") { out = TextureFilterMode::Bilinear; return true; }
    if (value == "point") { out = TextureFilterMode::Point; return true; }
    return false;
}

const char* TextureFilterMetaValue(TextureFilterMode f)
{
    switch (f)
    {
    case TextureFilterMode::Trilinear: return "trilinear";
    case TextureFilterMode::Bilinear:  return "bilinear";
    case TextureFilterMode::Point:     return "point";
    default:                           return "inherit";
    }
}

bool ParseTextureAlphaCoverageMeta(const std::string& enabled, const std::string& cutoff,
                                   TextureCookSettings& settings, std::string& error)
{
    error.clear();
    if (enabled.empty() || enabled == "0")
    {
        settings.PreserveAlphaCoverage = false;
        settings.AlphaCoverageCutoff = 0.5f;
        return true;
    }
    if (enabled != "1" && enabled != kTextureAlphaCoverageDefault)
    {
        error = std::string("alpha coverage enable must be 0, 1 or ") + kTextureAlphaCoverageDefault;
        return false;
    }
    float value = 0.5f;
    if (!cutoff.empty())
    {
#if defined(__APPLE__)
        // Floating-point from_chars requires macOS 26. Use an explicit C locale
        // on older deployment targets without changing the process locale.
        locale_t locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
        char* end = nullptr;
        const int savedErrno = errno;
        errno = 0;
        if (locale) value = strtof_l(cutoff.c_str(), &end, locale);
        const bool rangeError = errno == ERANGE && (value == 0.0f || !std::isfinite(value));
        errno = savedErrno;
        if (locale) freelocale(locale);
        // Match from_chars: no leading whitespace/plus or hexadecimal input.
        const bool decimalStart = (cutoff[0] >= '0' && cutoff[0] <= '9') ||
                                  cutoff[0] == '-' || cutoff[0] == '.';
        const bool parsedAll = locale && decimalStart && cutoff.find_first_of("xX") == std::string::npos &&
                               end == cutoff.data() + cutoff.size() && !rangeError;
#else
        const auto parsed = std::from_chars(cutoff.data(), cutoff.data() + cutoff.size(), value);
        const bool parsedAll = parsed.ec == std::errc{} && parsed.ptr == cutoff.data() + cutoff.size();
#endif
        if (!parsedAll ||
            !std::isfinite(value) || value < 0.0f || value > 1.0f)
        {
            error = "alpha coverage cutoff must be a finite number in [0,1]";
            return false;
        }
    }
    settings.PreserveAlphaCoverage = true;
    settings.AlphaCoverageCutoff = value == 0.0f ? 0.0f : value;
    return true;
}

std::string TextureAlphaCutoffMetaValue(float cutoff)
{
    if (!std::isfinite(cutoff) || cutoff < 0.0f || cutoff > 1.0f)
        return {};
    if (cutoff == 0.0f) cutoff = 0.0f; // canonical positive zero
    char text[32];
    const auto result = std::to_chars(text, text + sizeof(text), cutoff,
                                      std::chars_format::general,
                                      std::numeric_limits<float>::max_digits10);
    return result.ec == std::errc{} ? std::string(text, result.ptr) : std::string{};
}

bool ValidateTextureAlphaCoverageSettings(const TextureCookSettings& settings,
                                          bool isFloat, std::string& error)
{
    error.clear();
    if (!settings.PreserveAlphaCoverage)
        return true;
    if (!std::isfinite(settings.AlphaCoverageCutoff) || settings.AlphaCoverageCutoff < 0.0f ||
        settings.AlphaCoverageCutoff > 1.0f)
        error = "alpha coverage cutoff must be finite and in [0,1]";
    else if (isFloat || settings.Usage == TextureCookUsage::Normal)
        error = "alpha coverage requires LDR color alpha, not HDR or normal-map data";
    else if ((settings.Compression != TextureCookCompression::Auto &&
              settings.Compression != TextureCookCompression::None &&
              settings.Compression != TextureCookCompression::BC7) ||
             (settings.Compression == TextureCookCompression::Auto &&
              settings.Usage == TextureCookUsage::Mask))
        error = "alpha coverage requires requested uncompressed or BC7 output";
    return error.empty();
}

bool ResolveTextureAlphaCoverage(const std::string& enabled, const std::string& cutoff, bool isFloat,
                                 TextureCookSettings& settings, std::string& error)
{
    if (!ParseTextureAlphaCoverageMeta(enabled, cutoff, settings, error))
        return false;
    if (ValidateTextureAlphaCoverageSettings(settings, isFloat, error))
        return true;
    if (enabled != kTextureAlphaCoverageDefault)
        return false;
    // The default never refuses a texture: settings it cannot use turn it off.
    error.clear();
    settings.PreserveAlphaCoverage = false;
    settings.AlphaCoverageCutoff = 0.5f;
    return true;
}

std::optional<float> MaskedTextureCoverageCutoff(
    const std::string& extensionLower, const std::function<bool(const char*, std::string&)>& readMetadata,
    float materialCutoff)
{
    // At cutoff 0 every texel passes, so there is no coverage to keep.
    if (!std::isfinite(materialCutoff) || materialCutoff <= 0.0f)
        return std::nullopt;
    if (!IsTextureCookSourceExtension(extensionLower) || extensionLower == ".hdr")
        return std::nullopt;
    std::string policy;
    readMetadata(kTextureAlphaCoverageMetaKey, policy);
    const bool storedDefault = policy == kTextureAlphaCoverageDefault;
    if (!policy.empty() && !storedDefault)
        return std::nullopt;
    TextureCookInputs inputs;
    std::string error;
    if (!ResolveTextureCookInputs(extensionLower, readMetadata, inputs, error))
        return std::nullopt;
    const float candidate = std::min(materialCutoff, 1.0f);
    std::string storedCutoff;
    TextureCookSettings stored;
    if (storedDefault && readMetadata(kTextureAlphaCutoffMetaKey, storedCutoff) &&
        ParseTextureAlphaCoverageMeta("1", storedCutoff, stored, error) && stored.AlphaCoverageCutoff <= candidate)
        return std::nullopt;
    inputs.Settings.PreserveAlphaCoverage = true;
    inputs.Settings.AlphaCoverageCutoff = candidate;
    if (!ValidateTextureAlphaCoverageSettings(inputs.Settings, /*isFloat*/ false, error))
        return std::nullopt;
    return candidate;
}

bool IsTextureCookEncoderAvailable()
{
#if defined(GE_TEXTURE_COOK_ENCODER) && defined(GE_HAVE_KTX)
    return true;
#else
    return false;
#endif
}

bool IsTextureCookDisabled()
{
    static const bool disabled = []() {
        const char* v = std::getenv("GE_TEXTURE_COOK_DISABLE");
        return v && v[0] == '1';
    }();
    return disabled;
}

std::optional<BlockLevelLayout> MeasureBlockLevel(uint32 width, uint32 height, uint64 blockBytes, uint64 texelBytes,
                                                  uint64 payloadSize, uint64 maxBytes)
{
    // In 64 bits and compared by division, so no rounding or product wraps before the bounds check.
    if (width == 0 || height == 0 || blockBytes == 0 || texelBytes == 0)
        return std::nullopt;
    const uint64 blocksW = (static_cast<uint64>(width) + kCompressionBlockSide - 1) / kCompressionBlockSide;
    const uint64 blocksH = (static_cast<uint64>(height) + kCompressionBlockSide - 1) / kCompressionBlockSide;
    const uint64 texels = static_cast<uint64>(width) * height;
    if (blocksW * blocksH > payloadSize / blockBytes || texels > maxBytes / texelBytes)
        return std::nullopt;
    return BlockLevelLayout{static_cast<uint32>(blocksW), static_cast<uint32>(blocksH), texels * texelBytes};
}

bool DecodeBlockPayloadRGBA8(TextureFormat format, uint32 width, uint32 height,
                             const uint8* payload, size_t payloadSize,
                             std::vector<uint8>& outRgba8)
{
    outRgba8.clear();
    if (format == TextureFormat::BC7)
    {
        // The engine's one BC7 decode: block by block through DecodeBC7Block, clipped at the level's edges.
        const std::optional<BlockLevelLayout> layout = MeasureBlockLevel(
            width, height, kBC7BlockBytes, kTexelBytes, payloadSize, std::numeric_limits<size_t>::max());
        if (!layout)
            return false;
        const uint32 blocksW = layout->BlocksWide;
        const uint32 blocksH = layout->BlocksHigh;
        outRgba8.resize(static_cast<size_t>(layout->DecodedBytes));
        std::array<uint8, kCompressionBlockSide * kCompressionBlockSide * kTexelBytes> texels{};
        const size_t blockRowBytes = kCompressionBlockSide * kTexelBytes;
        for (uint32 by = 0; by < blocksH; ++by)
        {
            const uint32 rows = std::min(kCompressionBlockSide, height - by * kCompressionBlockSide);
            for (uint32 bx = 0; bx < blocksW; ++bx)
            {
                const size_t blockIndex = static_cast<size_t>(by) * blocksW + bx;
                BlockCompression::DecodeBC7Block(
                    std::span<const uint8, kBC7BlockBytes>(payload + blockIndex * kBC7BlockBytes, kBC7BlockBytes),
                    texels);
                const uint32 columns = std::min(kCompressionBlockSide, width - bx * kCompressionBlockSide);
                for (uint32 row = 0; row < rows; ++row)
                {
                    const size_t texel = (static_cast<size_t>(by) * kCompressionBlockSide + row) * width +
                                         static_cast<size_t>(bx) * kCompressionBlockSide;
                    std::memcpy(outRgba8.data() + texel * kTexelBytes, texels.data() + row * blockRowBytes,
                                columns * kTexelBytes);
                }
            }
        }
        return true;
    }
#if defined(GE_HAVE_DIRECTXTEX)
    DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
    switch (format)
    {
    case TextureFormat::BC1: dxgi = DXGI_FORMAT_BC1_UNORM; break;
    case TextureFormat::BC4: dxgi = DXGI_FORMAT_BC4_UNORM; break;
    case TextureFormat::BC5: dxgi = DXGI_FORMAT_BC5_UNORM; break;
    default: return false; // BC6H (HDR) and non-block formats unsupported here
    }
    const size_t blockBytes = TextureFormatBlockBytes(format);

    const std::optional<BlockLevelLayout> layout =
        MeasureBlockLevel(width, height, blockBytes, kTexelBytes, payloadSize, std::numeric_limits<size_t>::max());
    if (!layout)
        return false;
    DirectX::Image src{};
    src.width = width;
    src.height = height;
    src.format = dxgi;
    src.rowPitch = static_cast<size_t>(layout->BlocksWide) * blockBytes;
    src.slicePitch = src.rowPitch * layout->BlocksHigh;
    src.pixels = const_cast<uint8*>(payload);

    DirectX::ScratchImage decoded;
    if (FAILED(DirectX::Decompress(src, DXGI_FORMAT_R8G8B8A8_UNORM, decoded)) ||
        !decoded.GetImage(0, 0, 0))
        return false;
    const DirectX::Image* img = decoded.GetImage(0, 0, 0);
    outRgba8.resize(static_cast<size_t>(layout->DecodedBytes));
    for (uint32 y = 0; y < height; ++y)
        std::memcpy(outRgba8.data() + static_cast<size_t>(y) * width * kTexelBytes,
                    img->pixels + static_cast<size_t>(y) * img->rowPitch,
                    static_cast<size_t>(width) * kTexelBytes);
    return true;
#else
    (void)format; (void)width; (void)height; (void)payload; (void)payloadSize;
    return false;
#endif
}

bool DecodeBlockPayloadRGBA32F(TextureFormat format, uint32 width, uint32 height,
                               const uint8* payload, size_t payloadSize,
                               std::vector<float>& outRgba32f)
{
    outRgba32f.clear();
#if defined(GE_HAVE_DIRECTXTEX)
    if (format != TextureFormat::BC6H)
        return false;
    constexpr size_t kBc6hBlockBytes = TextureFormatBlockBytes(TextureFormat::BC6H);
    constexpr size_t kRgba32fTexelBytes = 4 * sizeof(float);
    const std::optional<BlockLevelLayout> layout = MeasureBlockLevel(
        width, height, kBc6hBlockBytes, kRgba32fTexelBytes, payloadSize, std::numeric_limits<size_t>::max());
    if (!layout)
        return false;
    DirectX::Image src{};
    src.width = width;
    src.height = height;
    src.format = DXGI_FORMAT_BC6H_UF16;
    src.rowPitch = static_cast<size_t>(layout->BlocksWide) * kBc6hBlockBytes;
    src.slicePitch = src.rowPitch * layout->BlocksHigh;
    src.pixels = const_cast<uint8*>(payload);
    DirectX::ScratchImage decoded;
    if (FAILED(DirectX::Decompress(src, DXGI_FORMAT_R32G32B32A32_FLOAT, decoded)) || !decoded.GetImage(0, 0, 0))
        return false;
    const DirectX::Image* img = decoded.GetImage(0, 0, 0);
    const size_t rowBytes = static_cast<size_t>(width) * kRgba32fTexelBytes;
    const size_t rowFloats = rowBytes / sizeof(float);
    outRgba32f.resize(rowFloats * height);
    for (uint32 y = 0; y < height; ++y)
        std::memcpy(outRgba32f.data() + y * rowFloats, img->pixels + static_cast<size_t>(y) * img->rowPitch,
                    rowBytes);
    return true;
#else
    (void)format; (void)width; (void)height; (void)payload; (void)payloadSize;
    return false;
#endif
}

namespace
{
    // One mip level in storage that its owner keeps: tightly packed RGBA8, or RGBA32F as bytes.
    struct MipLevelView
    {
        std::span<uint8> Bytes;
        uint32 Width = 0;
        uint32 Height = 0;
    };

    MipLevelView ViewOf(TextureCookMipLevel& level)
    {
        return {level.Bytes, level.Width, level.Height};
    }

    // The extent of mip `level` of a base extent, as successive halving to at least 1 gives it.
    uint32 MipExtent(uint32 baseExtent, uint32 level)
    {
        return level < 32u ? std::max(baseExtent >> level, 1u) : 1u;
    }
}

#if defined(GE_TEXTURE_COOK_ENCODER)
namespace
{

    DXGI_FORMAT DxgiTargetFor(TextureCookOutput out)
    {
        switch (out)
        {
        case TextureCookOutput::BC1:  return DXGI_FORMAT_BC1_UNORM;
        case TextureCookOutput::BC4:  return DXGI_FORMAT_BC4_UNORM;
        case TextureCookOutput::BC5:  return DXGI_FORMAT_BC5_UNORM;
        case TextureCookOutput::BC6H: return DXGI_FORMAT_BC6H_UF16;
        case TextureCookOutput::BC7:  return DXGI_FORMAT_BC7_UNORM;
        default:                      return DXGI_FORMAT_UNKNOWN;
        }
    }

    // A level's BCn blocks: ceil(w/4) in each row, and ceil(h/4) rows, at least 1.
    struct LevelBlocks
    {
        uint32 PerRow = 0;
        uint32 Rows = 0;
        size_t RowBytes = 0;
        size_t Bytes() const { return RowBytes * Rows; }
    };

    LevelBlocks BlocksOf(DXGI_FORMAT format, uint32 width, uint32 height)
    {
        const uint32 perRow = (width + kCompressionBlockSide - 1) / kCompressionBlockSide;
        const size_t blockBytes = DirectX::BitsPerPixel(format) * kCompressionBlockSide * kCompressionBlockSide / 8;
        return {perRow, std::max(1u, (height + kCompressionBlockSide - 1) / kCompressionBlockSide),
                perRow * blockBytes};
    }
}
#endif

#if defined(GE_TEXTURE_COOK_ENCODER)
namespace
{
    // One level's encode, split into block-row bands that each land at their own
    // offset of the level's payload. BCn blocks encode independently (bc7e
    // encodes each 16-texel block alone; DirectXTex keeps no cross-block state at
    // TEX_COMPRESS_DEFAULT, and dithering, which would diffuse error across block
    // rows, is not enabled) and every band starts on a block-row boundary, so the
    // payload is byte-identical however the bands are sized and whichever thread
    // encodes each one.
    struct LevelBands
    {
        std::span<const uint8> Pixels; // the level, tightly packed
        uint32 Width = 0;
        uint32 Height = 0;
        bool IsFloat = false;
        TextureCookOutput Output = TextureCookOutput::BC7;
        DXGI_FORMAT SourceFormat = DXGI_FORMAT_UNKNOWN;
        DXGI_FORMAT TargetFormat = DXGI_FORMAT_UNKNOWN;
        size_t RowPitch = 0;      // source bytes per pixel row
        size_t BlockRowBytes = 0; // payload bytes per block row
        uint32 BandHeight = 0;    // pixel rows per band, a multiple of kCompressionBlockSide
        uint32 BandCount = 0;
        uint8* Payload = nullptr; // the level's whole payload, sized up front
        std::atomic<long> FirstFailure{0}; // HRESULT of the first band that failed
        bool KeepsAlpha = false;  // a level of one block that keeps its alpha coverage: BC7 weights alpha
    };

    constexpr uint32 kBlockTexels = kCompressionBlockSide * kCompressionBlockSide;

    // How much more an alpha error counts than a color error when a level of one block keeps its
    // alpha coverage: the encoder then keeps alpha codes apart that the cutoff tells apart.
    constexpr uint32 kKeptAlphaWeight = 64;

    uint8 SaturateToUnorm8(float value)
    {
        return static_cast<uint8>(Math::Clamp01(value) * 255.0f + 0.5f);
    }

    // One texel of the level as RGBA8 in memory order (R first), as bc7e reads it.
    uint32 LevelTexelRGBA8(const LevelBands& bands, uint32 x, uint32 y)
    {
        const size_t texel = static_cast<size_t>(y) * bands.Width + x;
        uint8 rgba[4];
        if (bands.IsFloat)
        {
            float channels[4];
            std::memcpy(channels, bands.Pixels.data() + texel * sizeof(channels), sizeof(channels));
            for (int c = 0; c < 4; ++c)
                rgba[c] = SaturateToUnorm8(channels[c]);
        }
        else
        {
            std::memcpy(rgba, bands.Pixels.data() + texel * 4, 4);
        }
        uint32 packed = 0;
        std::memcpy(&packed, rgba, sizeof(packed));
        return packed;
    }

    // Encodes the band's block rows at bc7e's `slow` profile: each row's blocks are gathered to
    // 16 contiguous texels, edge-replicated past the level's right and bottom
    // edges (only extents that are not a multiple of 4 reach them, the 2x2 and
    // 1x1 tails among them), and compressed in one call per row. The gathered row lives in
    // the encoding thread's scratch, so a steady encode takes nothing from the heap.
    void EncodeBC7Band(const LevelBands& bands, uint32 y, uint32 height, uint8* payload)
    {
        const uint32 blocksPerRow = static_cast<uint32>(bands.BlockRowBytes / kBC7BlockBytes);
        Memory::ScratchScope scratch;
        const std::span<uint32> gathered =
            scratch.AllocateArrayForOverwrite<uint32>(static_cast<size_t>(blocksPerRow) * kBlockTexels);
        const BlockCompression::BC7EncodeSettings settings{BlockCompression::BC7Profile::Slow,
                                                           bands.KeepsAlpha ? kKeptAlphaWeight : 1u};
        for (uint32 rowY = 0; rowY < height; rowY += kCompressionBlockSide)
        {
            for (uint32 block = 0; block < blocksPerRow; ++block)
            {
                for (uint32 ty = 0; ty < kCompressionBlockSide; ++ty)
                {
                    const uint32 sy = std::min(y + rowY + ty, bands.Height - 1);
                    for (uint32 tx = 0; tx < kCompressionBlockSide; ++tx)
                    {
                        const uint32 sx = std::min(block * kCompressionBlockSide + tx, bands.Width - 1);
                        gathered[static_cast<size_t>(block) * kBlockTexels + ty * kCompressionBlockSide + tx] =
                            LevelTexelRGBA8(bands, sx, sy);
                    }
                }
            }
            uint8* rowBlocks = payload + static_cast<size_t>(rowY / kCompressionBlockSide) * bands.BlockRowBytes;
            BlockCompression::EncodeBC7Blocks(gathered, std::span<uint8>(rowBlocks, bands.BlockRowBytes), settings);
        }
    }

    // A level of one block as the GPU samples it: encoded as EncodeLevelBand encodes it, endpoint
    // repair included, then decoded in place. The level is at most 4 x 4 texels. The decode uses
    // stack storage, so it allocates nothing.
    void RoundTripBC7Block(const MipLevelView& level)
    {
        constexpr size_t kBlockRowBytes = kCompressionBlockSide * kTexelBytes;
        LevelBands bands;
        bands.Pixels = level.Bytes;
        bands.Width = level.Width;
        bands.Height = level.Height;
        bands.BlockRowBytes = kBC7BlockBytes;
        bands.KeepsAlpha = true;
        std::array<uint8, kBC7BlockBytes> block{};
        EncodeBC7Band(bands, 0, level.Height, block.data());
        BlockCompression::RepairBC7TransparentEndpoints(level.Bytes.data(), level.Width, level.Height, block);
        std::array<uint8, kCompressionBlockSide * kBlockRowBytes> decoded{};
        BlockCompression::DecodeBC7Block(block, decoded);
        const size_t rowBytes = static_cast<size_t>(level.Width) * kTexelBytes;
        for (uint32 y = 0; y < level.Height; ++y)
            std::memcpy(level.Bytes.data() + y * rowBytes, decoded.data() + y * kBlockRowBytes, rowBytes);
    }

    bool EncodeDirectXTexBand(LevelBands& bands, const DirectX::Image& src, uint8* payload)
    {
        DirectX::ScratchImage compressed;
        const HRESULT hr = DirectX::Compress(src, bands.TargetFormat, DirectX::TEX_COMPRESS_DEFAULT,
                                             DirectX::TEX_THRESHOLD_DEFAULT, compressed);
        const DirectX::Image* img = SUCCEEDED(hr) ? compressed.GetImage(0, 0, 0) : nullptr;
        const size_t expectedBytes =
            bands.BlockRowBytes * ((src.height + kCompressionBlockSide - 1) / kCompressionBlockSide);
        if (!img || img->slicePitch != expectedBytes)
        {
            long expected = 0;
            bands.FirstFailure.compare_exchange_strong(expected, FAILED(hr) ? static_cast<long>(hr) : E_FAIL);
            return false;
        }
        std::memcpy(payload, img->pixels, img->slicePitch);
        return true;
    }

    bool EncodeLevelBand(LevelBands& bands, uint32 band)
    {
        const uint32 y = band * bands.BandHeight;

        DirectX::Image src{};
        src.width = bands.Width;
        src.height = std::min(bands.BandHeight, bands.Height - y);
        src.format = bands.SourceFormat;
        src.rowPitch = bands.RowPitch;
        src.slicePitch = bands.RowPitch * src.height;
        src.pixels = const_cast<uint8*>(bands.Pixels.data()) + static_cast<size_t>(y) * bands.RowPitch;

        uint8* payload = bands.Payload + static_cast<size_t>(y / kCompressionBlockSide) * bands.BlockRowBytes;
        if (bands.Output != TextureCookOutput::BC7)
            return EncodeDirectXTexBand(bands, src, payload);

        const uint32 height = static_cast<uint32>(src.height);
        EncodeBC7Band(bands, y, height, payload);
        // A transparent endpoint can come out with p-bit 1 and decode to alpha 1/255
        // or 4/255; see BlockCompression/BC7.h. Per block, so banding stays
        // byte-exact.
        if (!bands.IsFloat)
        {
            const size_t bandBytes =
                bands.BlockRowBytes * ((height + kCompressionBlockSide - 1) / kCompressionBlockSide);
            BlockCompression::RepairBC7TransparentEndpoints(src.pixels, bands.Width, height,
                                                            std::span<uint8>(payload, bandBytes));
        }
        return true;
    }
}
#endif

namespace
{
    // Block-compresses one tightly packed level into `payload`, which holds exactly its
    // ceil(w/4) x ceil(h/4) blocks: CompressTextureCookLevel's encode, into storage the caller
    // owns. `keepsAlpha` weights alpha in a BC7 level of one block, as RoundTripBC7Block does.
    // A failure leaves `payload` partly written.
    bool CompressLevelInto(std::span<const uint8> pixels, uint32 width, uint32 height, bool isFloat,
                           TextureCookOutput output, uint32 bandBlocks, std::span<uint8> payload,
                           std::string& outError, const std::function<bool()>& cancelRequested,
                           TextureCookWorkers* workers, bool keepsAlpha)
    {
#if defined(GE_TEXTURE_COOK_ENCODER)
        const DXGI_FORMAT dstFormat = DxgiTargetFor(output);
        if (dstFormat == DXGI_FORMAT_UNKNOWN)
        {
            outError = "not a block-compressed output";
            return false;
        }

        LevelBands bands;
        bands.Pixels = pixels;
        bands.Width = width;
        bands.Height = height;
        bands.IsFloat = isFloat;
        bands.Output = output;
        // Only a corrected level of one block, 4 x 4, weights alpha above color.
        bands.KeepsAlpha = keepsAlpha && !isFloat && width == kCompressionBlockSide && height == kCompressionBlockSide;
        bands.SourceFormat = isFloat ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
        bands.TargetFormat = dstFormat;
        bands.RowPitch = static_cast<size_t>(width) * 4 * (isFloat ? sizeof(float) : 1);

        // No TEX_COMPRESS_PARALLEL: it starts an OpenMP thread team for each calling thread, so
        // concurrent cooks starve the machine. One texture spreads across the JobSystem's workers
        // through `workers` instead, in a budget that every cook shares.
        const LevelBlocks blocks = BlocksOf(dstFormat, width, height);
        const uint32 targetBlocks = bandBlocks != 0 ? bandBlocks : kTextureCookBandBlocks;
        // Clamp to the level's own block rows: a large bandBlocks over a narrow level otherwise
        // wraps bandHeight to 0, and the encoder refuses a zero-height band. A band at or above
        // the level is one whole-level call.
        const uint32 bandBlockRows = std::clamp(targetBlocks / std::max(1u, blocks.PerRow), 1u, blocks.Rows);
        bands.BandHeight = bandBlockRows * kCompressionBlockSide;
        bands.BandCount = (blocks.Rows + bandBlockRows - 1) / bandBlockRows;
        bands.BlockRowBytes = blocks.RowBytes;
        if (payload.size() != blocks.Bytes())
        {
            outError = "the payload does not hold the level's blocks";
            return false;
        }
        bands.Payload = payload.data();

        const auto encodeBand = [&bands](uint32 band) { return EncodeLevelBand(bands, band); };
        bool encoded = true;
        if (workers)
        {
            encoded = workers->RunBands(bands.BandCount, encodeBand, cancelRequested);
        }
        else
        {
            for (uint32 band = 0; band < bands.BandCount && encoded; ++band)
                encoded = !(cancelRequested && cancelRequested()) && encodeBand(band);
        }
        if (encoded)
            return true;

        const long failure = bands.FirstFailure.load();
        if (failure != 0)
            outError = "BC encode failed (hr=" + std::to_string(failure) + ")";
        else
            outError = kTextureCookCancelledError;
        return false;
#else
        (void)pixels;
        (void)width;
        (void)height;
        (void)isFloat;
        (void)output;
        (void)bandBlocks;
        (void)payload;
        (void)cancelRequested;
        (void)workers;
        (void)keepsAlpha;
        outError = "BC encoder not compiled in";
        return false;
#endif
    }
}

bool CompressTextureCookLevel(const TextureCookMipLevel& level, bool isFloat,
                              TextureCookOutput output, uint32 bandBlocks,
                              std::vector<uint8>& outBytes, std::string& outError,
                              const std::function<bool()>& cancelRequested,
                              TextureCookWorkers* workers, bool keepsAlpha)
{
    outBytes.clear();
#if defined(GE_TEXTURE_COOK_ENCODER)
    const DXGI_FORMAT dstFormat = DxgiTargetFor(output);
    if (dstFormat == DXGI_FORMAT_UNKNOWN)
    {
        outError = "not a block-compressed output";
        return false;
    }
    outBytes.resize(BlocksOf(dstFormat, level.Width, level.Height).Bytes());
#endif
    if (CompressLevelInto(level.Bytes, level.Width, level.Height, isFloat, output, bandBlocks, outBytes, outError,
                          cancelRequested, workers, keepsAlpha))
        return true;
    // A partial payload must never reach the container: drop every band.
    outBytes.clear();
    return false;
}

TextureCookOutput ResolveTextureCookOutput(const TextureCookSettings& settings,
                                           bool sourceIsHDR,
                                           bool deviceSupportsBC,
                                           bool encoderAvailable)
{
    const bool bcViable = deviceSupportsBC && encoderAvailable;

    TextureCookOutput wanted = TextureCookOutput::Uncompressed;
    switch (settings.Compression)
    {
    case TextureCookCompression::BC1:  wanted = TextureCookOutput::BC1; break;
    case TextureCookCompression::BC4:  wanted = TextureCookOutput::BC4; break;
    case TextureCookCompression::BC5:  wanted = TextureCookOutput::BC5; break;
    case TextureCookCompression::BC6H: wanted = TextureCookOutput::BC6H; break;
    case TextureCookCompression::BC7:  wanted = TextureCookOutput::BC7; break;
    case TextureCookCompression::None: return TextureCookOutput::Uncompressed;
    case TextureCookCompression::Auto:
        if (sourceIsHDR)
        {
            // HDR content (sky / environment) compresses to BC6H regardless of
            // usage; LDR usages below never apply to float sources.
            wanted = TextureCookOutput::BC6H;
        }
        else
        {
            switch (settings.Usage)
            {
            case TextureCookUsage::Color:  wanted = TextureCookOutput::BC7; break;
            case TextureCookUsage::Normal: wanted = TextureCookOutput::BC5; break;
            case TextureCookUsage::Mask:   wanted = TextureCookOutput::BC4; break;
            case TextureCookUsage::Packed: wanted = TextureCookOutput::BC7; break;
            case TextureCookUsage::Auto:
            default:
                // Unknown usage: stay uncompressed so CPU readers (UI backgrounds,
                // terrain masks) keep per-pixel access. A material bind or the export
                // tags a usage; a texture that no material or render graph names stays here.
                return TextureCookOutput::Uncompressed;
            }
        }
        break;
    }

    return bcViable ? wanted : TextureCookOutput::Uncompressed;
}

uint64 ComputeTextureCookSourceHash(const uint8* bytes, size_t size)
{
    return Hashing::Fnv1a64(bytes, size);
}

bool HasNormalVarianceCompanion(const TextureCookInputs& inputs, TextureCookOutput output)
{
    return inputs.Settings.Usage == TextureCookUsage::Normal &&
           inputs.Settings.Compression == TextureCookCompression::Auto &&
           output == TextureCookOutput::BC5 && inputs.Settings.MipsEnabled && inputs.Settings.MipLimit != 1;
}

uint64 ComputeTextureCookConfigHash(const TextureCookInputs& inputs, TextureCookOutput output)
{
    // Canonical debuggable key string. The encoder-version folds tie the key to
    // the built libraries, so keys can differ across platforms/toolchains —
    // fine: the derived cache is machine-local by design.
    char swizzle[5] = {'-', '-', '-', '-', 0};
    if (inputs.Swizzle[0] != 0)
        for (int i = 0; i < 4; ++i)
            swizzle[i] = inputs.Swizzle[i];

    std::string key = "texcook.v" + std::to_string(kTextureCookVersion);
    key += "|cmp="; key += TextureCookCompressionMetaValue(inputs.Settings.Compression);
    key += "|use="; key += TextureCookUsageMetaValue(inputs.Settings.Usage);
    key += "|mips="; key += inputs.Settings.MipsEnabled ? '1' : '0';
    key += "|lim="; key += std::to_string(inputs.Settings.MipLimit);
    key += "|cs="; key += TextureColorSpaceMetaValue(inputs.ColorSpace);
    key += "|sw="; key += swizzle;
    key += "|out="; key += std::to_string(static_cast<uint32>(output));
    key += "|mip="; key += kStbirVersion;
    if (HasNormalVarianceCompanion(inputs, output))
    {
        key += "|nvar="; key += std::to_string(kNormalVarianceCompanionVersion);
    }
    if (inputs.Settings.PreserveAlphaCoverage)
    {
        // A disabled policy adds nothing to the key; exact float bits distinguish
        // cutoff-adjacent references.
        const float cutoff = inputs.Settings.AlphaCoverageCutoff == 0.0f
            ? 0.0f : inputs.Settings.AlphaCoverageCutoff;
        key += "|acov=" + std::to_string(kAlphaCoverageVersion) + "|cut=";
        key += std::to_string(std::bit_cast<uint32>(cutoff));
    }
    if (output == TextureCookOutput::BC7)
    {
        // The instruction set keys BC7 artifacts: the sets give different bytes for a small share of
        // blocks, so a cache built on a CPU with another set cooks again.
        key += "|enc=bc7e-"; key += BlockCompression::BC7EncoderVersion();
        key += '-'; key += BlockCompression::BC7EncoderInstructionSet();
    }
    else if (output != TextureCookOutput::Uncompressed)
    {
        key += "|enc=dxtex-"; key += std::to_string(kDirectXTexVersion);
    }
    return FnvAppend(kFnvOffset, key.data(), key.size());
}

uint32 ComputeTextureCookMipCount(uint32 width, uint32 height, const TextureCookSettings& settings)
{
    if (!settings.MipsEnabled || width == 0 || height == 0)
        return 1;
    uint32 levels = 1;
    uint32 w = width, h = height;
    while (w > 1 || h > 1)
    {
        w = std::max(w / 2u, 1u);
        h = std::max(h / 2u, 1u);
        if (settings.PreserveAlphaCoverage && static_cast<size_t>(w) * h < kSmallestCorrectedTexels)
            break;
        ++levels;
    }
    if (settings.MipLimit > 0)
        levels = std::min(levels, settings.MipLimit);
    return levels;
}

namespace
{
    using Mathematics::Vector3;

    constexpr float kMinNormalLength = 1e-5f;

    // An RGBA8 texel's XYZ as a unit normal; a degenerate texel decodes as +Z.
    Vector3 DecodeUnitNormal(const uint8* px)
    {
        const Vector3 n(static_cast<float>(px[0]) / 255.0f * 2.0f - 1.0f,
                        static_cast<float>(px[1]) / 255.0f * 2.0f - 1.0f,
                        static_cast<float>(px[2]) / 255.0f * 2.0f - 1.0f);
        const float length = n.Length();
        return length > kMinNormalLength ? n / length : Vector3(0.0f, 0.0f, 1.0f);
    }

    // Coverage is the share of bilinear samples that pass the cutoff at a level's own footprint:
    // four sub-samples per texel, a quarter texel from its center, with wrap addressing. A
    // sub-sample weights its texel 9, the two side neighbors 3 each and the corner 1, of 16.
    constexpr uint32 kCenterWeight = 9;
    constexpr uint32 kSideWeight = 3;
    constexpr double kSampleWeightTotal = 16.0;
    constexpr double kSubSamplesPerTexel = 4.0;
    // Bisection steps over [0, kMaxAlphaScale]: the scale is found to 255 / 2^24. A coverage that
    // only a narrower range of scales gives is not found, so "nearest" holds to that resolution.
    constexpr int kScaleSearchSteps = 24;
    constexpr double kMaxAlphaScale = 255.0;
    using AlphaScaleTable = std::array<uint8, 256>;

    uint8 ScaleAlphaByte(uint32 alpha, double scale)
    {
        return static_cast<uint8>(std::clamp(std::floor(alpha * scale + 0.5), 0.0, 255.0));
    }

    AlphaScaleTable MakeAlphaScaleTable(double scale)
    {
        AlphaScaleTable table{};
        for (uint32 alpha = 0; alpha < 256; ++alpha)
            table[alpha] = ScaleAlphaByte(alpha, scale);
        return table;
    }

    uint32 ScaledAlphaAt(const MipLevelView& mip, const AlphaScaleTable& table, uint32 column, uint32 row)
    {
        return table[mip.Bytes[(static_cast<size_t>(row) * mip.Width + column) * 4 + 3]];
    }

    // The share of sub-samples whose filtered alpha, after `table`, reaches `cutoff`.
    double SampledAlphaCoverage(const MipLevelView& mip, const AlphaScaleTable& table, float cutoff)
    {
        const double threshold = static_cast<double>(cutoff) * 255.0 * kSampleWeightTotal;
        const uint32 width = mip.Width, height = mip.Height;
        uint64 passing = 0;
        for (uint32 y = 0; y < height; ++y)
        {
            const uint32 rows[2] = {(y + height - 1) % height, (y + 1) % height};
            for (uint32 x = 0; x < width; ++x)
            {
                const uint32 columns[2] = {(x + width - 1) % width, (x + 1) % width};
                const uint32 center = kCenterWeight * ScaledAlphaAt(mip, table, x, y);
                for (const uint32 row : rows)
                    for (const uint32 column : columns)
                    {
                        const uint32 sum = center + kSideWeight * (ScaledAlphaAt(mip, table, column, y) +
                                                                   ScaledAlphaAt(mip, table, x, row)) +
                                           ScaledAlphaAt(mip, table, column, row);
                        passing += static_cast<double>(sum) >= threshold ? 1u : 0u;
                    }
            }
        }
        return static_cast<double>(passing) / (kSubSamplesPerTexel * width * height);
    }

    double CoverageAtScale(const MipLevelView& mip, float cutoff, double scale)
    {
        return SampledAlphaCoverage(mip, MakeAlphaScaleTable(scale), cutoff);
    }

    // A bracket of scales around a step of the coverage: coverage at Low does not pass the limit,
    // coverage at High does.
    struct ScaleBracket
    {
        double Low = 0.0;
        double High = 0.0;
    };

    // Narrows [low, high] to the step where coverage first passes `limit` (coverage never falls as
    // the scale grows), given that coverage at `low` does not pass it and coverage at `high` does.
    ScaleBracket StepAbove(const MipLevelView& mip, float cutoff, double limit, double low, double high)
    {
        for (int step = 0; step < kScaleSearchSteps; ++step)
        {
            const double middle = 0.5 * (low + high);
            if (CoverageAtScale(mip, cutoff, middle) <= limit)
                low = middle;
            else
                high = middle;
        }
        return {low, high};
    }

    // The scale whose sampled coverage is nearest `target` among the uniform scales, a tie to the
    // lower coverage; among the scales that give that coverage, the one nearest 1.
    double ChooseAlphaScale(const MipLevelView& mip, float cutoff, double target)
    {
        // The run of scales with the highest coverage not above the target. Coverage at scale 0 is 0.
        double belowLowest = 0.0, belowHighest = kMaxAlphaScale;
        double belowCoverage = CoverageAtScale(mip, cutoff, kMaxAlphaScale);
        if (belowCoverage > target)
        {
            const ScaleBracket step = StepAbove(mip, cutoff, target, 0.0, kMaxAlphaScale);
            belowHighest = step.Low;
            belowCoverage = CoverageAtScale(mip, cutoff, step.Low);
            // The run with the lowest coverage above the target starts at the step.
            const double aboveCoverage = CoverageAtScale(mip, cutoff, step.High);
            if (aboveCoverage - target < target - belowCoverage)
            {
                double aboveHighest = kMaxAlphaScale;
                if (CoverageAtScale(mip, cutoff, kMaxAlphaScale) > aboveCoverage)
                    aboveHighest = StepAbove(mip, cutoff, aboveCoverage, step.High, kMaxAlphaScale).Low;
                return std::clamp(1.0, step.High, aboveHighest);
            }
        }
        if (CoverageAtScale(mip, cutoff, belowLowest) < belowCoverage)
            belowLowest = StepAbove(mip, cutoff, std::nextafter(belowCoverage, 0.0), 0.0, belowHighest).High;
        return std::clamp(1.0, belowLowest, belowHighest);
    }

    // A build without the encoder block-compresses no level, so it has no decoded level to judge.
#if defined(GE_TEXTURE_COOK_ENCODER)
    constexpr bool kJudgesDecodedBlocks = true;

    void RoundTripBlock(const MipLevelView& level)
    {
        RoundTripBC7Block(level);
    }
#else
    constexpr bool kJudgesDecodedBlocks = false;

    void RoundTripBlock(const MipLevelView&)
    {
    }
#endif

    // The sampled coverage of a level of one block at `scale`, encoded and decoded.
    double DecodedCoverageAtScale(const MipLevelView& mip, float cutoff, double scale)
    {
        std::array<uint8, kCompressionBlockSide * kCompressionBlockSide * 4> bytes{};
        const AlphaScaleTable table = MakeAlphaScaleTable(scale);
        std::copy(mip.Bytes.begin(), mip.Bytes.end(), bytes.begin());
        for (size_t i = 3; i < mip.Bytes.size(); i += 4)
            bytes[i] = table[bytes[i]];
        const MipLevelView scaled{std::span(bytes).first(mip.Bytes.size()), mip.Width, mip.Height};
        RoundTripBlock(scaled);
        return SampledAlphaCoverage(scaled, MakeAlphaScaleTable(1.0), cutoff);
    }

    // One scale for each distinct scaled level of `mip`, in `scratch`: a scaled byte is
    // round(alpha x scale), so the level changes only where alpha x scale crosses k + 0.5, and one
    // scale between each pair of such crossings stands for all scales between them.
    std::span<double> DistinctScales(const MipLevelView& mip, Memory::ScratchScope& scratch)
    {
        std::array<bool, 256> present{};
        for (size_t i = 3; i < mip.Bytes.size(); i += 4)
            present[mip.Bytes[i]] = true;
        const size_t distinct = static_cast<size_t>(std::count(present.begin() + 1, present.end(), true));
        const std::span<double> crossings = scratch.AllocateArrayForOverwrite<double>(distinct * 255 + 2);
        size_t count = 0;
        crossings[count++] = 0.0;
        crossings[count++] = kMaxAlphaScale;
        for (uint32 alpha = 1; alpha < 256; ++alpha)
            if (present[alpha])
                for (uint32 code = 1; code < 256; ++code)
                    if (const double scale = (code - 0.5) / alpha; scale < kMaxAlphaScale)
                        crossings[count++] = scale;
        std::sort(crossings.begin(), crossings.begin() + count);
        count = static_cast<size_t>(std::unique(crossings.begin(), crossings.begin() + count) - crossings.begin());
        // Each scale lands where its lower crossing was, so the span is rewritten in place.
        for (size_t i = 0; i + 1 < count; ++i)
            crossings[i] = 0.5 * (crossings[i] + crossings[i + 1]);
        crossings[count - 1] = kMaxAlphaScale;
        return crossings.first(count);
    }

    // A level's scale, the coverage the rule gives it before encoding, and the coverage its decoded
    // BC7 level keeps.
    struct DecodedChoice
    {
        double Scale = 1.0;
        double Rule = 0.0;
        double Delivered = 0.0;
    };

    // The scale of a level of one block, among those that give `searched`'s coverage before
    // encoding, whose decoded BC7 level keeps that coverage: the encoder moves alpha by a few
    // codes, and in a level of one block no other block averages that move out. Nearest
    // `searched` first, a tie to the smaller scale; every such scale is tried. When none
    // keeps it, the try whose decoded coverage is nearest the rule's, a tie to the lower coverage.
    DecodedChoice ChooseDecodedScale(const MipLevelView& mip, float cutoff, double searched)
    {
        const double rule = CoverageAtScale(mip, cutoff, searched);
        if (!kJudgesDecodedBlocks)
            return {searched, rule, rule};
        DecodedChoice best{searched, rule, DecodedCoverageAtScale(mip, cutoff, searched)};
        if (best.Delivered == rule)
            return best;
        Memory::ScratchScope scratch;
        const std::span<double> scales = DistinctScales(mip, scratch);
        const auto ruleEnd = std::partition(scales.begin(), scales.end(), [&mip, cutoff, rule](double scale) {
            return CoverageAtScale(mip, cutoff, scale) == rule;
        });
        std::sort(scales.begin(), ruleEnd, [searched](double a, double b) {
            const double toA = std::abs(a - searched), toB = std::abs(b - searched);
            return toA != toB ? toA < toB : a < b;
        });
        const size_t tries = static_cast<size_t>(ruleEnd - scales.begin());
        for (size_t i = 0; i < tries; ++i)
        {
            const double delivered = DecodedCoverageAtScale(mip, cutoff, scales[i]);
            if (delivered == rule)
                return {scales[i], rule, delivered};
            const double distance = std::abs(delivered - rule), bestDistance = std::abs(best.Delivered - rule);
            if (distance < bestDistance || (distance == bestDistance && delivered < best.Delivered))
                best = {scales[i], rule, delivered};
        }
        return best;
    }

    void PreserveMipAlphaCoverage(std::span<MipLevelView> chain, float cutoff)
    {
        // The material discards alpha < cutoff: cutoff 0 admits every texel.
        if (cutoff <= 0.0f)
            return;
        const double share = SampledAlphaCoverage(chain[0], MakeAlphaScaleTable(1.0), cutoff);
        for (size_t level = 1; level < chain.size(); ++level)
        {
            auto& mip = chain[level];
            double scale = ChooseAlphaScale(mip, cutoff, share);
            if (mip.Width <= kCompressionBlockSide && mip.Height <= kCompressionBlockSide)
            {
                const DecodedChoice choice = ChooseDecodedScale(mip, cutoff, scale);
                // One level of one block is corrected per texture, so this logs at most once for it.
                if (choice.Delivered != choice.Rule)
                    Logger::Log::Info("Alpha coverage: BC7 keeps {} at the {}x{} level, where the rule gives {}: "
                                      "no scale tried keeps the rule's value, so the nearest one ships",
                                      choice.Delivered, mip.Width, mip.Height, choice.Rule);
                scale = choice.Scale;
            }
            if (scale == 1.0)
                continue;
            const AlphaScaleTable table = MakeAlphaScaleTable(scale);
            for (size_t i = 3; i < mip.Bytes.size(); i += 4)
                mip.Bytes[i] = table[mip.Bytes[i]];
        }
    }

    // Re-unit-length XYZ after filtering (same recipe as Tools/TextureCompiler):
    // filtered normals shorten, which flattens relief at distance.
    void RenormalizeNormalsRGBA8(const MipLevelView& mip)
    {
        const auto toByte = [](float v) {
            return static_cast<uint8>(std::clamp((v * 0.5f + 0.5f) * 255.0f + 0.5f, 0.0f, 255.0f));
        };
        const size_t count = static_cast<size_t>(mip.Width) * mip.Height;
        for (size_t i = 0; i < count; ++i)
        {
            uint8* px = mip.Bytes.data() + i * 4;
            const Vector3 n = DecodeUnitNormal(px);
            px[0] = toByte(n.x);
            px[1] = toByte(n.y);
            px[2] = toByte(n.z);
        }
    }
}

namespace
{
    // The mip chain's input contract: valid coverage settings and, when coverage is on, one
    // tightly packed RGBA8 base (`levelsHeld` == 1) and a mip count within the kept chain, whose
    // every level holds kSmallestCorrectedTexels or more (ComputeTextureCookMipCount).
    bool ValidateMipChainInputs(const MipLevelView& base, size_t levelsHeld, uint32 mipCount, bool isFloat,
                                const TextureCookSettings& settings, std::string& error)
    {
        if (!ValidateTextureAlphaCoverageSettings(settings, isFloat, error))
            return false;
        if (!settings.PreserveAlphaCoverage)
            return true;
        TextureCookSettings keptChain = settings;
        keptChain.MipLimit = 0;
        const uint64 pixels = levelsHeld == 0 ? 0 : static_cast<uint64>(base.Width) * base.Height;
        if (levelsHeld != 1 || !pixels || pixels > std::numeric_limits<uint32>::max() || base.Width > INT_MAX ||
            base.Height > INT_MAX || pixels * 4 != base.Bytes.size() || mipCount == 0 ||
            mipCount > ComputeTextureCookMipCount(base.Width, base.Height, keptChain))
        {
            error = "alpha coverage requires one valid tightly packed RGBA8 base and a mip count no longer than "
                    "its kept chain (ComputeTextureCookMipCount)";
            return false;
        }
        return true;
    }

    // One step of the mip recipe: `source` resampled into `destination`, which holds the next
    // extent, and a normal map's XYZ made unit length again. False when the resample fails.
    bool ResampleMipLevel(const MipLevelView& source, const MipLevelView& destination, bool isFloat, bool srgb,
                          TextureCookUsage usage)
    {
        if (isFloat)
        {
            return Image::ResampleRgba32F(
                std::span(reinterpret_cast<const float*>(source.Bytes.data()), source.Bytes.size() / sizeof(float)),
                source.Width, source.Height,
                std::span(reinterpret_cast<float*>(destination.Bytes.data()),
                          destination.Bytes.size() / sizeof(float)),
                destination.Width, destination.Height);
        }
        if (!Image::ResampleRgba8(source.Bytes, source.Width, source.Height, destination.Bytes, destination.Width,
                                  destination.Height,
                                  srgb ? Image::ResampleColorSpace::Srgb : Image::ResampleColorSpace::Linear))
            return false;
        if (usage == TextureCookUsage::Normal)
            RenormalizeNormalsRGBA8(destination);
        return true;
    }

    // Fills levels 1 and up of `chain` from level 0, each into the storage its view names, then
    // corrects their alpha coverage when the settings ask. False when a resample fails.
    bool BuildMipLevels(std::span<MipLevelView> chain, bool isFloat, bool srgb, const TextureCookSettings& settings)
    {
        for (size_t level = 1; level < chain.size(); ++level)
            if (!ResampleMipLevel(chain[level - 1], chain[level], isFloat, srgb, settings.Usage))
                return false;
        if (settings.PreserveAlphaCoverage)
            PreserveMipAlphaCoverage(chain, settings.AlphaCoverageCutoff);
        return true;
    }

    // The most levels a chain of 32-bit extents has.
    constexpr uint32 kMaxMipLevels = 32;

    using MipChainStorage = std::array<MipLevelView, kMaxMipLevels>;

    // Sets the first `count` views of `storage` to `viewOfLevel(level)` and returns them, so a
    // chain of views takes no allocation. `count` is at most kMaxMipLevels.
    std::span<MipLevelView> FillMipChainViews(MipChainStorage& storage, size_t count,
                                              FunctionRef<MipLevelView(uint32)> viewOfLevel)
    {
        const std::span<MipLevelView> chain = std::span(storage).first(count);
        for (uint32 level = 0; level < chain.size(); ++level)
            chain[level] = viewOfLevel(level);
        return chain;
    }
}

bool BuildTextureCookMipChain(std::vector<TextureCookMipLevel>& chain, uint32 mipCount, bool isFloat,
                              bool srgb, const TextureCookSettings& settings, std::string* error)
{
    if (error) error->clear();
    std::string validationError;
    const MipLevelView base = chain.empty() ? MipLevelView{} : ViewOf(chain[0]);
    if (!ValidateMipChainInputs(base, chain.size(), mipCount, isFloat, settings, validationError))
    {
        if (error) *error = validationError;
        return false;
    }
    while (chain.size() < mipCount)
    {
        TextureCookMipLevel next;
        next.Width = std::max(chain.back().Width / 2u, 1u);
        next.Height = std::max(chain.back().Height / 2u, 1u);
        next.Bytes.resize(static_cast<size_t>(next.Width) * next.Height * 4 * (isFloat ? sizeof(float) : 1));
        chain.push_back(std::move(next));
        if (!ResampleMipLevel(ViewOf(chain[chain.size() - 2]), ViewOf(chain.back()), isFloat, srgb, settings.Usage))
        {
            chain.pop_back();
            return false;
        }
    }
    if (settings.PreserveAlphaCoverage)
    {
        // Validation holds the chain to its kept count, at most kMaxMipLevels.
        MipChainStorage storage;
        PreserveMipAlphaCoverage(
            FillMipChainViews(storage, chain.size(), [&chain](uint32 level) { return ViewOf(chain[level]); }),
            settings.AlphaCoverageCutoff);
    }
    return true;
}

#if defined(GE_HAVE_KTX)

namespace
{
    void ApplySwizzleRGBA8(std::span<uint8> pixels, const char swizzle[4])
    {
        const size_t count = pixels.size() / 4;
        for (size_t i = 0; i < count; ++i)
        {
            uint8* px = pixels.data() + i * 4;
            const uint8 src[4] = {px[0], px[1], px[2], px[3]};
            for (int c = 0; c < 4; ++c)
            {
                switch (swizzle[c])
                {
                case 'r': px[c] = src[0]; break;
                case 'g': px[c] = src[1]; break;
                case 'b': px[c] = src[2]; break;
                case 'a': px[c] = src[3]; break;
                case '0': px[c] = 0; break;
                case '1': px[c] = 255; break;
                default: break;
                }
            }
        }
    }

    // Output rows per variance band: a band of a 512-texel-wide level is 16k means, enough work
    // to repay a helper's hand-off.
    constexpr uint32 kVarianceBandRows = 32;

    // sigma of a mean normal of length L, sigma^2 = (1 - L) / L (Toksvig), L clamped to [0.5, 1].
    uint8 EncodeNormalSigmaByte(const Vector3& mean)
    {
        const float length = std::clamp(mean.Length(), 0.5f, 1.0f);
        const float sigma = std::sqrt((1.0f - length) / length);
        return static_cast<uint8>(std::clamp(sigma * 255.0f + 0.5f, 0.0f, 255.0f));
    }

    // Box-filters rows [rowBegin, rowEnd) of a level of normals halved to max(extent / 2, 1), and
    // writes each mean and its sigma texel. An odd last row or column folds into the last texel,
    // so every source texel counts once. The means stay unnormalized.
    template <typename FetchNormal>
    void HalveNormalRows(uint32 width, uint32 height, const MipLevelView& sigmaLevel, uint32 rowBegin,
                         uint32 rowEnd, const FetchNormal& fetch, std::span<Vector3> means)
    {
        const uint32 halfWidth = sigmaLevel.Width;
        const uint32 halfHeight = sigmaLevel.Height;
        for (uint32 y = rowBegin; y < rowEnd; ++y)
        {
            const uint32 y0 = std::min(y * 2u, height - 1u);
            const uint32 y1 = y + 1u == halfHeight ? height : std::min(y * 2u + 2u, height);
            for (uint32 x = 0; x < halfWidth; ++x)
            {
                const uint32 x0 = std::min(x * 2u, width - 1u);
                const uint32 x1 = x + 1u == halfWidth ? width : std::min(x * 2u + 2u, width);
                Vector3 sum(0.0f, 0.0f, 0.0f);
                for (uint32 sy = y0; sy < y1; ++sy)
                    for (uint32 sx = x0; sx < x1; ++sx)
                        sum = sum + fetch(static_cast<size_t>(sy) * width + sx);
                const size_t index = static_cast<size_t>(y) * halfWidth + x;
                means[index] = sum / static_cast<float>((y1 - y0) * (x1 - x0));
                const uint8 sigma = EncodeNormalSigmaByte(means[index]);
                uint8* px = sigmaLevel.Bytes.data() + index * 4;
                px[0] = sigma;
                px[1] = sigma;
                px[2] = sigma;
                px[3] = 255;
            }
        }
    }

    // One companion level from a level of normals: the sigma level at half extent, and its means.
    // Bands run on the cook's workers or on this thread; each writes its own rows, so the bytes do not
    // depend on the split. False on a cancel.
    template <typename FetchNormal>
    bool BuildVarianceLevel(uint32 width, uint32 height, const FetchNormal& fetch, TextureCookWorkers* workers,
                            const std::function<bool()>& cancelRequested, const MipLevelView& outLevel,
                            std::span<Vector3> outMeans)
    {
        const uint32 bandCount = (outLevel.Height + kVarianceBandRows - 1u) / kVarianceBandRows;
        const auto runBand = [&](uint32 band)
        {
            const uint32 rowBegin = band * kVarianceBandRows;
            const uint32 rowEnd = std::min(rowBegin + kVarianceBandRows, outLevel.Height);
            HalveNormalRows(width, height, outLevel, rowBegin, rowEnd, fetch, outMeans);
            return true;
        };
        if (workers && bandCount > 1u)
            return workers->RunBands(bandCount, runBand, cancelRequested);
        for (uint32 band = 0; band < bandCount; ++band)
            runBand(band);
        return true;
    }

    // The companion's level count for a normal map of `normalMipCount` mips: level j is sigma of
    // normal mip j + 1, at that mip's extent.
    uint32 CompanionLevelCount(uint32 normalMipCount)
    {
        return std::max(normalMipCount, 2u) - 1u;
    }

    // Fills the companion's levels, each sized to its extent. The means box-filter the base's unit
    // normals, so each level sees its whole footprint; `means` and `previousMeans` each hold the
    // texels of level 0. False on a cancel.
    bool BuildNormalVarianceCompanionLevels(const MipLevelView& base, std::span<const MipLevelView> levels,
                                            std::span<Vector3> means, std::span<Vector3> previousMeans,
                                            TextureCookWorkers* workers,
                                            const std::function<bool()>& cancelRequested)
    {
        const uint8* baseBytes = base.Bytes.data();
        if (!BuildVarianceLevel(base.Width, base.Height,
                                [baseBytes](size_t index) { return DecodeUnitNormal(baseBytes + index * 4); },
                                workers, cancelRequested, levels[0], means))
            return false;
        for (size_t level = 1; level < levels.size(); ++level)
        {
            std::swap(previousMeans, means);
            const MipLevelView& previous = levels[level - 1];
            const std::span<const Vector3> previousLevelMeans = previousMeans;
            if (!BuildVarianceLevel(previous.Width, previous.Height,
                                    [previousLevelMeans](size_t index) { return previousLevelMeans[index]; },
                                    workers, cancelRequested, levels[level], means))
                return false;
        }
        return true;
    }

    uint32 VkFormatFor(TextureCookOutput out, bool srgb, bool isFloat)
    {
        switch (out)
        {
        case TextureCookOutput::BC1:  return srgb ? VK_FORMAT_BC1_RGB_SRGB_BLOCK : VK_FORMAT_BC1_RGB_UNORM_BLOCK;
        case TextureCookOutput::BC4:  return VK_FORMAT_BC4_UNORM_BLOCK;
        case TextureCookOutput::BC5:  return VK_FORMAT_BC5_UNORM_BLOCK;
        case TextureCookOutput::BC6H: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case TextureCookOutput::BC7:  return srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
        default:
            if (isFloat)
                return VK_FORMAT_R32G32B32A32_SFLOAT;
            return srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        }
    }

    // A ktxStream over bytes written in order; with no bytes it only counts. A write whose source
    // is already at the write position is skipped: a level payload encoded in place stays there.
    struct ByteRangeStream
    {
        uint8* Data = nullptr;
        size_t Size = 0;
        size_t Position = 0;
    };

    ByteRangeStream& RangeOf(ktxStream* stream)
    {
        return *static_cast<ByteRangeStream*>(stream->data.custom_ptr.address);
    }

    KTX_error_code WriteToByteRange(ktxStream* stream, const void* source, const ktx_size_t size,
                                    const ktx_size_t count)
    {
        ByteRangeStream& range = RangeOf(stream);
        const size_t bytes = static_cast<size_t>(size * count);
        if (range.Data)
        {
            if (bytes > range.Size - range.Position)
                return KTX_FILE_OVERFLOW;
            uint8* destination = range.Data + range.Position;
            const auto sourceAddress = reinterpret_cast<std::uintptr_t>(source);
            const auto rangeAddress = reinterpret_cast<std::uintptr_t>(range.Data);
            if (source != destination)
            {
                // A source inside the range that is not in place: libktx laid the file out
                // differently from the level storage it was given.
                if (sourceAddress >= rangeAddress && sourceAddress < rangeAddress + range.Size)
                    return KTX_INVALID_OPERATION;
                std::memcpy(destination, source, bytes);
            }
        }
        range.Position += bytes;
        return KTX_SUCCESS;
    }

    // Writes `texture`'s file into `range`, or counts its bytes when the range has none.
    KTX_error_code WriteKtx2(ktxTexture2* texture, ByteRangeStream& range)
    {
        ktxStream stream{};
        stream.read = [](ktxStream*, void*, const ktx_size_t) { return KTX_INVALID_OPERATION; };
        stream.skip = [](ktxStream*, const ktx_size_t) { return KTX_INVALID_OPERATION; };
        stream.write = WriteToByteRange;
        stream.getpos = [](ktxStream* s, ktx_off_t* const offset) {
            *offset = static_cast<ktx_off_t>(RangeOf(s).Position);
            return KTX_SUCCESS;
        };
        stream.setpos = [](ktxStream*, const ktx_off_t) { return KTX_INVALID_OPERATION; };
        stream.getsize = [](ktxStream* s, ktx_size_t* const size) {
            *size = RangeOf(s).Position;
            return KTX_SUCCESS;
        };
        stream.destruct = [](ktxStream*) {};
        stream.type = eStreamTypeCustom;
        stream.data.custom_ptr.address = &range;
        return ktxTexture2_WriteToStream(texture, &stream);
    }

    // Room for the header, the level index of kMaxMipLevels levels and the metadata, so the
    // file's bytes are sized once. A larger header costs one reallocation before any payload.
    constexpr size_t kKtx2HeaderReserveBytes = 2048;

    // A KTX2 file that libktx lays out and the cook writes in place: Begin sizes the bytes once
    // for the whole file, each level payload is written once at its file offset (Level), and
    // Finish writes the header, the level index and the metadata in front of the payloads.
    class Ktx2InPlaceWriter
    {
      public:
        explicit Ktx2InPlaceWriter(std::vector<uint8>& bytes) : m_Bytes(bytes) {}
        ~Ktx2InPlaceWriter()
        {
            if (!m_Texture)
                return;
            m_Texture->pData = nullptr; // the bytes are the caller's
            ktxTexture_Destroy(ktxTexture(m_Texture));
        }
        Ktx2InPlaceWriter(const Ktx2InPlaceWriter&) = delete;
        Ktx2InPlaceWriter& operator=(const Ktx2InPlaceWriter&) = delete;

        // The vkFormat carries the block layout and the transfer function; the loader reads the
        // color space from the container's format descriptor.
        bool Begin(TextureCookOutput output, bool srgb, bool isFloat, uint32 width, uint32 height,
                   uint32 levelCount, std::string& outError)
        {
            ktxTextureCreateInfo createInfo{};
            createInfo.vkFormat = VkFormatFor(output, srgb, isFloat);
            createInfo.baseWidth = width;
            createInfo.baseHeight = height;
            createInfo.baseDepth = 1;
            createInfo.numDimensions = 2;
            createInfo.numLevels = levelCount;
            createInfo.numLayers = 1;
            createInfo.numFaces = 1;
            createInfo.isArray = KTX_FALSE;
            createInfo.generateMipmaps = KTX_FALSE;
            KTX_error_code err = ktxTexture2_Create(&createInfo, KTX_TEXTURE_CREATE_NO_STORAGE, &m_Texture);
            if (err != KTX_SUCCESS)
            {
                m_Texture = nullptr;
                outError = std::string("ktxTexture2_Create failed: ") + ktxErrorString(err);
                return false;
            }

            // The writer key names the cook. libktx appends its own version to it, so a libktx
            // update changes the cooked bytes.
            const char* writer = "GameEngine.TextureCook v1";
            ktxHashList_AddKVPair(&m_Texture->kvDataHead, KTX_WRITER_KEY,
                                  static_cast<ktx_uint32_t>(std::strlen(writer) + 1), writer);

            // The levels sit smallest first, so the base level ends the payloads.
            ktx_size_t baseOffset = 0;
            ktxTexture_GetImageOffset(ktxTexture(m_Texture), 0, 0, 0, &baseOffset);
            const size_t payloadBytes = baseOffset + ktxTexture_GetImageSize(ktxTexture(m_Texture), 0);

            // Count the header first, with the payload range standing in for levels not written yet.
            m_Bytes.clear();
            m_Bytes.reserve(payloadBytes + kKtx2HeaderReserveBytes);
            m_Bytes.resize(payloadBytes);
            m_Texture->pData = m_Bytes.data();
            m_Texture->dataSize = payloadBytes;
            ByteRangeStream counter;
            err = WriteKtx2(m_Texture, counter);
            if (err != KTX_SUCCESS || counter.Position < payloadBytes)
            {
                outError = std::string("ktx header layout failed: ") + ktxErrorString(err);
                return false;
            }
            m_Bytes.resize(counter.Position);
            m_Texture->pData = m_Bytes.data() + (counter.Position - payloadBytes);
            return true;
        }

        // Level `level`'s payload, at its place in the file.
        std::span<uint8> Level(uint32 level) const
        {
            ktx_size_t offset = 0;
            ktxTexture_GetImageOffset(ktxTexture(m_Texture), level, 0, 0, &offset);
            return {m_Texture->pData + offset, ktxTexture_GetImageSize(ktxTexture(m_Texture), level)};
        }

        bool Finish(std::string& outError)
        {
            ByteRangeStream file{m_Bytes.data(), m_Bytes.size()};
            const KTX_error_code err = WriteKtx2(m_Texture, file);
            if (err != KTX_SUCCESS || file.Position != m_Bytes.size())
            {
                outError = std::string("ktx write failed: ") + ktxErrorString(err);
                return false;
            }
            return true;
        }

      private:
        std::vector<uint8>& m_Bytes;
        ktxTexture2* m_Texture = nullptr;
    };

    // Encodes each level of `chain` into its place in `file`; an uncompressed chain is there
    // already. This check catches a cancel between levels; the band encode checks again
    // between block-row bands within a level, which bounds the wait on a large base level.
    // `keepsAlpha` weights alpha in the levels of one block, as the coverage search judged them.
    bool EncodeLevels(std::span<const MipLevelView> chain, bool isFloat, TextureCookOutput output,
                      const Ktx2InPlaceWriter& file, std::string& outError,
                      const std::function<bool()>& cancelRequested, TextureCookWorkers* workers, bool keepsAlpha)
    {
        for (uint32 level = 0; level < chain.size(); ++level)
        {
            if (cancelRequested && cancelRequested())
            {
                outError = kTextureCookCancelledError;
                return false;
            }
            if (output != TextureCookOutput::Uncompressed &&
                !CompressLevelInto(chain[level].Bytes, chain[level].Width, chain[level].Height, isFloat, output,
                                   /*bandBlocks=*/0, file.Level(level), outError, cancelRequested, workers,
                                   keepsAlpha))
                return false;
        }
        return true;
    }

    // Arena allocations start on this boundary, so a level read as floats or Vector3s is aligned.
    constexpr size_t kCookLevelAlignment = 16;

    size_t AlignedCookBytes(size_t bytes)
    {
        return (bytes + kCookLevelAlignment - 1) / kCookLevelAlignment * kCookLevelAlignment;
    }

    size_t MipLevelBytes(uint32 baseWidth, uint32 baseHeight, uint32 level, size_t bytesPerTexel)
    {
        return static_cast<size_t>(MipExtent(baseWidth, level)) * MipExtent(baseHeight, level) * bytesPerTexel;
    }

    // What the cook's arena hands out: the chain's levels above the base when they are encoded,
    // and the companion's levels and means. Sized up front, so the arena takes one block.
    size_t CookArenaBytes(const MipLevelView& base, uint32 mipCount, size_t bytesPerTexel, bool chainInArena,
                          uint32 companionLevels)
    {
        size_t bytes = 0;
        for (uint32 level = 1; chainInArena && level < mipCount; ++level)
            bytes += AlignedCookBytes(MipLevelBytes(base.Width, base.Height, level, bytesPerTexel));
        for (uint32 level = 1; level <= companionLevels; ++level)
            bytes += AlignedCookBytes(MipLevelBytes(base.Width, base.Height, level, 4));
        if (companionLevels > 0)
            bytes += 2 * AlignedCookBytes(MipLevelBytes(base.Width, base.Height, 1, sizeof(Vector3)));
        return bytes;
    }

    // Mip `level` of `base` in storage from the cook's arena.
    MipLevelView ArenaMipLevel(Memory::Arena& arena, const MipLevelView& base, uint32 level, size_t bytesPerTexel)
    {
        const size_t bytes = MipLevelBytes(base.Width, base.Height, level, bytesPerTexel);
        return {std::span(static_cast<uint8*>(arena.Allocate(bytes, kCookLevelAlignment)), bytes),
                MipExtent(base.Width, level), MipExtent(base.Height, level)};
    }

    // Builds the BC4 normal-variance companion of `base` and writes its file into `outKtx2Bytes`.
    bool CookNormalVarianceCompanion(const MipLevelView& base, uint32 normalMipCount, Memory::Arena& arena,
                                     std::vector<uint8>& outKtx2Bytes, std::string& outError,
                                     const std::function<bool()>& cancelRequested, TextureCookWorkers* workers)
    {
        MipChainStorage storage;
        const std::span<MipLevelView> levels =
            FillMipChainViews(storage, CompanionLevelCount(normalMipCount),
                              [&arena, &base](uint32 level) { return ArenaMipLevel(arena, base, level + 1, 4); });
        const size_t meanCount = static_cast<size_t>(levels[0].Width) * levels[0].Height;
        const std::span<Vector3> means = arena.AllocateArrayForOverwrite<Vector3>(meanCount);
        const std::span<Vector3> previousMeans = arena.AllocateArrayForOverwrite<Vector3>(meanCount);
        if (!BuildNormalVarianceCompanionLevels(base, levels, means, previousMeans, workers, cancelRequested))
        {
            outError = kTextureCookCancelledError;
            return false;
        }
        Ktx2InPlaceWriter file(outKtx2Bytes);
        return file.Begin(TextureCookOutput::BC4, false, false, levels[0].Width, levels[0].Height,
                          static_cast<uint32>(levels.size()), outError) &&
               EncodeLevels(levels, false, TextureCookOutput::BC4, file, outError, cancelRequested, workers,
                            /*keepsAlpha=*/false) &&
               file.Finish(outError);
    }

    // A failed cook leaves no bytes in either output. Returns false for the caller to return.
    bool DropCookOutputs(std::vector<uint8>& outKtx2Bytes, std::vector<uint8>* outVarianceCompanionKtx2)
    {
        outKtx2Bytes.clear();
        if (outVarianceCompanionKtx2)
            outVarianceCompanionKtx2->clear();
        return false;
    }
} // namespace

bool CookTexture(const uint8* srcBytes, size_t srcSize, std::string_view sourceName, const std::string& extLower,
                 const TextureCookInputs& inputs, TextureCookOutput output,
                 std::vector<uint8>& outKtx2Bytes, std::string& outError,
                 const std::function<bool()>& cancelRequested,
                 TextureCookWorkers* workers,
                 std::vector<uint8>* outVarianceCompanionKtx2)
{
    const auto isCancelled = [&cancelRequested]
    { return cancelRequested && cancelRequested(); };

    outKtx2Bytes.clear();
    if (!srcBytes || srcSize == 0)
    {
        outError = "empty source";
        return false;
    }

    if (isCancelled())
    {
        outError = kTextureCookCancelledError;
        return false;
    }

#if !defined(GE_TEXTURE_COOK_ENCODER)
    if (output != TextureCookOutput::Uncompressed)
    {
        outError = "BC encoder not compiled in";
        return false;
    }
#endif

    const bool isFloat = extLower == ".hdr";
    const bool srgb = inputs.ColorSpace == TextureColorSpace::SRGB && !isFloat;
    if (!ValidateTextureAlphaCoverageSettings(inputs.Settings, isFloat, outError))
        return false;
    if (inputs.Settings.PreserveAlphaCoverage && output != TextureCookOutput::Uncompressed &&
        output != TextureCookOutput::BC7)
    {
        outError = "alpha coverage output must retain RGBA";
        return false;
    }

    // Decode the source to tightly-packed RGBA (8-bit or float). A source that does
    // not decode fails the cook; the decode's warning names it and says why.
    // The base level is the decoder's own pixels, viewed in place.
    const std::span<const uint8> source(srcBytes, srcSize);
    Image::ImageFloat decodedFloat;
    Image::Image8 decoded8;
    MipLevelView base;
    if (isFloat)
    {
        decodedFloat = Image::DecodeFloat(source, sourceName, Image::DecodeChannels::Rgba);
        if (!decodedFloat.Valid)
        {
            outError = "decode failed";
            return false;
        }
        base = {std::span(reinterpret_cast<uint8*>(decodedFloat.Pixels.data()),
                          decodedFloat.Pixels.size() * sizeof(float)),
                decodedFloat.Width, decodedFloat.Height};
    }
    else
    {
        decoded8 = Image::Decode8(source, sourceName, Image::DecodeChannels::Rgba);
        if (!decoded8.Valid)
        {
            outError = "decode failed";
            return false;
        }
        base = {decoded8.Pixels, decoded8.Width, decoded8.Height};
    }

    // Bake the upload swizzle so block-compressed payloads honor it too (the
    // upload path cannot swizzle blocks; see TextureAsset::IsSwizzleBaked).
    if (!isFloat && inputs.Swizzle[0] != 0)
        ApplySwizzleRGBA8(base.Bytes, inputs.Swizzle);

    const uint32 mipCount = ComputeTextureCookMipCount(base.Width, base.Height, inputs.Settings);
    if (!ValidateMipChainInputs(base, 1, mipCount, isFloat, inputs.Settings, outError))
        return false;
    const bool cookCompanion = outVarianceCompanionKtx2 && !isFloat && HasNormalVarianceCompanion(inputs, output);
    if (outVarianceCompanionKtx2)
        outVarianceCompanionKtx2->clear();

    // An uncompressed chain is built where the file holds it. An encoded chain's levels above
    // the base, and the companion, live in one arena for the cook.
    const size_t bytesPerTexel = isFloat ? 4 * sizeof(float) : 4;
    const bool encoded = output != TextureCookOutput::Uncompressed;
    Memory::Arena arena("Assets.TextureCook", CookArenaBytes(base, mipCount, bytesPerTexel, encoded,
                                                             cookCompanion ? CompanionLevelCount(mipCount) : 0));
    Ktx2InPlaceWriter file(outKtx2Bytes);
    if (!file.Begin(output, srgb, isFloat, base.Width, base.Height, mipCount, outError))
        return DropCookOutputs(outKtx2Bytes, outVarianceCompanionKtx2);
    MipChainStorage storage;
    const std::span<MipLevelView> chain = FillMipChainViews(
        storage, mipCount, [&file, &arena, &base, encoded, bytesPerTexel](uint32 level) {
            if (!encoded)
                return MipLevelView{file.Level(level), MipExtent(base.Width, level), MipExtent(base.Height, level)};
            return level == 0 ? base : ArenaMipLevel(arena, base, level, bytesPerTexel);
        });
    if (!encoded)
    {
        if (chain[0].Bytes.size() != base.Bytes.size())
        {
            outError = "the file's base level does not hold the decoded image";
            return DropCookOutputs(outKtx2Bytes, outVarianceCompanionKtx2);
        }
        std::memcpy(chain[0].Bytes.data(), base.Bytes.data(), base.Bytes.size());
    }
    if (!BuildMipLevels(chain, isFloat, srgb, inputs.Settings))
    {
        outError = "mip downsample failed";
        return DropCookOutputs(outKtx2Bytes, outVarianceCompanionKtx2);
    }

    if (cookCompanion && !CookNormalVarianceCompanion(chain[0], mipCount, arena, *outVarianceCompanionKtx2,
                                                      outError, cancelRequested, workers))
        return DropCookOutputs(outKtx2Bytes, outVarianceCompanionKtx2);
    // The levels of one block were judged as this encode decodes them.
    if (!EncodeLevels(chain, isFloat, output, file, outError, cancelRequested, workers,
                      inputs.Settings.PreserveAlphaCoverage) ||
        !file.Finish(outError))
        return DropCookOutputs(outKtx2Bytes, outVarianceCompanionKtx2);
    return true;
}

#else // !GE_HAVE_KTX

bool CookTexture(const uint8*, size_t, std::string_view, const std::string&, const TextureCookInputs&,
                 TextureCookOutput, std::vector<uint8>&, std::string& outError,
                 const std::function<bool()>&, TextureCookWorkers*, std::vector<uint8>*)
{
    outError = "texture cook requires libktx at build time";
    return false;
}

#endif

} // namespace GameEngine
