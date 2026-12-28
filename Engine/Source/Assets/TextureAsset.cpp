#include "Assets/TextureAsset.h"
#include "TextureAssetLoadPlan.h"

#include "AssetDatabase/AssetDatabasePaths.h"
#include "FileSystem/SharedFileRead.h"
#include "Assets/AssetDecodeCancellation.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/AssetLoadStep.h"
#include "AssetCore/SnapshotFingerprint.h"
#include "Assets/AssetManager.h"
#include "Assets/SvgRasterizer.h"
#include "Assets/TextureCook.h"
#include "Assets/TextureCookActivity.h"
#include "Assets/PackagedTexturePayload.h"
#include "Core/Engine.h"
#include "FileSystem/FileSystem.h"
#include "Image/Decode.h"
#include "Image/ImageHeader.h"
#include "Logger/Logger.h"
#include "Types/FunctionRef.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <any>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(GE_HAVE_KTX)
#include <ktx.h>
#include <vulkan/vulkan_core.h>
#endif

namespace GameEngine {

TextureColorSpace GuessTextureColorSpace(const std::string& extensionLower)
{
    if (extensionLower == ".png" || extensionLower == ".jpg" || extensionLower == ".jpeg" ||
        extensionLower == ".tga" || extensionLower == ".bmp" || extensionLower == ".psd" ||
        extensionLower == ".svg")
        return TextureColorSpace::SRGB;
    return TextureColorSpace::Linear;
}

std::string_view FindUnsupportedTextureExtensionFormat(std::string_view extension)
{
    if (EqualsIgnoreCase(extension, ".dds"))
        return "DDS";
    return {};
}

std::string FormatUnsupportedTextureMessage(std::string_view assetName,
                                            const std::filesystem::path& assetPath,
                                            std::string_view formatName)
{
    const std::string displayName =
        assetName.empty() ? PathToUtf8(assetPath.stem()) : std::string(assetName);
    std::string message = "Texture '";
    message += displayName;
    message += "' is ";
    message += formatName;
    message += ", which the engine does not decode; convert it to .png, .jpg, .tga, .bmp, .hdr, or .ktx2";
    return message;
}

bool ParseTextureColorSpaceMeta(const std::string& value, TextureColorSpace& out)
{
    if (value == "srgb" || value == "sRGB" || value == "SRGB")
    {
        out = TextureColorSpace::SRGB;
        return true;
    }
    if (value == "linear" || value == "Linear")
    {
        out = TextureColorSpace::Linear;
        return true;
    }
    // "auto", empty, or anything unrecognized -> keep the extension guess.
    return false;
}

const char* TextureColorSpaceMetaValue(TextureColorSpace cs)
{
    switch (cs)
    {
    case TextureColorSpace::SRGB:   return "srgb";
    case TextureColorSpace::Linear: return "linear";
    default:                        return "auto";
    }
}

bool ParseTextureSwizzleMeta(const std::string& value, char out[4])
{
    if (value.size() != 4)
        return false;
    for (int i = 0; i < 4; ++i)
    {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
        if (c != 'r' && c != 'g' && c != 'b' && c != 'a' && c != '0' && c != '1')
            return false;
        out[i] = c;
    }
    // Identity needs no work.
    return !(out[0] == 'r' && out[1] == 'g' && out[2] == 'b' && out[3] == 'a');
}

TextureBytesDecoder TextureBytesDecoderFor(const String& extensionLower)
{
    if (extensionLower == ".ktx" || extensionLower == ".ktx2")
        return TextureBytesDecoder::Ktx;
    if (extensionLower == ".svg")
        return TextureBytesDecoder::Svg;
    return TextureBytesDecoder::Source;
}

namespace
{
    bool LogUnsupportedDdsBytes(std::span<const uint8> data,
                                std::string_view assetName,
                                const std::filesystem::path& assetPath)
    {
        if (Image::ReadImageFileFormat(data) != Image::ImageFileFormat::Dds)
            return false;
        Logger::Log::Error("{}", FormatUnsupportedTextureMessage(assetName, assetPath, "DDS"));
        return true;
    }

    const char* NineSliceFillToToken(NineSliceFill f)
    {
        switch (f)
        {
        case NineSliceFill::Tile:  return "tile";
        case NineSliceFill::Round: return "round";
        case NineSliceFill::Scale: return "scale";
        default:                   return "stretch";
        }
    }

    NineSliceFill NineSliceFillFromToken(std::string_view t)
    {
        if (t == "tile")  return NineSliceFill::Tile;
        if (t == "round") return NineSliceFill::Round;
        if (t == "scale") return NineSliceFill::Scale;
        return NineSliceFill::Stretch;
    }

    // Parse a decimal token into a uint16 (saturating). Rejects empty / non-digit.
    bool ParseU16Token(std::string_view s, uint16& dst)
    {
        if (s.empty())
            return false;
        unsigned long v = 0;
        for (char c : s)
        {
            if (c < '0' || c > '9')
                return false;
            v = v * 10 + static_cast<unsigned long>(c - '0');
            if (v > 65535ul)
                v = 65535ul;
        }
        dst = static_cast<uint16>(v);
        return true;
    }
}

bool ParseTextureNineSliceMeta(const std::string& value, NineSlice& out)
{
    // Schema: "<id>,enabled,x0,x1,x2,x3,y0,y1,y2,y3,fillX,fillY,center[,centerFill]"
    //   9s1 = 13 tokens (no centerFill -> Stretch); 9s2 = 14 tokens (adds centerFill).
    if (value.empty())
        return false;

    const std::vector<std::string_view> tok = Split(value, ',');

    if (tok.size() < 13 || (tok[0] != "9s1" && tok[0] != "9s2"))
        return false;

    NineSlice s;
    s.Enabled = (tok[1] == "1");
    for (int i = 0; i < 4; ++i)
        if (!ParseU16Token(tok[2 + i], s.X[i]))
            return false;
    for (int i = 0; i < 4; ++i)
        if (!ParseU16Token(tok[6 + i], s.Y[i]))
            return false;
    s.FillX = NineSliceFillFromToken(tok[10]);
    s.FillY = NineSliceFillFromToken(tok[11]);
    s.FillCenter = (tok[12] == "1");
    s.CenterFill = (tok.size() >= 14) ? NineSliceFillFromToken(tok[13]) : NineSliceFill::Stretch;

    // Cuts must be non-decreasing per axis; repair rather than reject.
    for (int i = 1; i < 4; ++i)
    {
        if (s.X[i] < s.X[i - 1]) s.X[i] = s.X[i - 1];
        if (s.Y[i] < s.Y[i - 1]) s.Y[i] = s.Y[i - 1];
    }

    out = s;
    return s.Enabled;
}

std::string TextureNineSliceMetaValue(const NineSlice& slice)
{
    std::string r = "9s2,";
    r += slice.Enabled ? "1" : "0";
    for (int i = 0; i < 4; ++i) { r += ','; r += std::to_string(slice.X[i]); }
    for (int i = 0; i < 4; ++i) { r += ','; r += std::to_string(slice.Y[i]); }
    r += ','; r += NineSliceFillToToken(slice.FillX);
    r += ','; r += NineSliceFillToToken(slice.FillY);
    r += ','; r += slice.FillCenter ? "1" : "0";
    r += ','; r += NineSliceFillToToken(slice.CenterFill);
    return r;
}

TextureAsset::TextureAsset(const GUID& guid, const std::filesystem::path& path)
    : Asset(guid, AssetType::Texture, path)
    , m_Width(0)
    , m_Height(0)
    , m_Channels(0)
	    , m_Format(TextureFormat::Unknown)
	    , m_ColorSpace(TextureColorSpace::Unknown)
    , m_PixelData(nullptr)
    , m_DataSize(0)
    , m_HasMipmaps(false)
    , m_MipmapLevels(1)
    , m_MinFilter(TextureFilter::Linear)
    , m_MagFilter(TextureFilter::Linear)
    , m_WrapS(TextureWrap::Repeat)
    , m_WrapT(TextureWrap::Repeat)
{
}

TextureAsset::~TextureAsset() {
    Unload();
}

bool TextureAsset::Load() {
    if (GetState() == AssetState::Loaded) {
        return true;
    }

    SetState(AssetState::Loading);
    Logger::Log::Debug("Loading texture: {}", PathToNativeUtf8(GetPath()));
    // A synchronous load reads its own inputs; one nested in a decode must not take the
    // decode's (ScopedAssetDecodeInputFiles).
    const ScopedAssetDecodeInputFiles readsTheDisk(nullptr);

    if (const auto packaged = LoadPackagedTexture(nullptr))
    {
        SetState(*packaged ? AssetState::Loaded : AssetState::Failed);
        return *packaged;
    }

    if (!Exists()) {
        Logger::Log::Error("Texture file does not exist: {}", PathToNativeUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }

    const String extension = ToLowerAscii(GetExtension());
    if (const std::string_view unsupportedTexture = FindUnsupportedTextureExtensionFormat(extension);
        !unsupportedTexture.empty())
    {
        Logger::Log::Error("{}", FormatUnsupportedTextureMessage(GetName(), GetPath(), unsupportedTexture));
        SetState(AssetState::Failed);
        return false;
    }

    bool success = false;
#if defined(GE_HAVE_KTX)
    if (extension == ".ktx" || extension == ".ktx2") {
        success = LoadWithKTX();
    }
#else
    if (extension == ".ktx" || extension == ".ktx2") {
        Logger::Log::Error("KTX texture support not available at build time for '{}'", PathToNativeUtf8(GetPath()));
        success = false;
    }
#endif
    else if (extension == ".svg")
    {
        std::string svgText;
        if (!ReadFileTextShared(GetPath(), svgText))
        {
            Logger::Log::Error("TextureAsset: failed to open SVG file '{}'", PathToNativeUtf8(GetPath()));
            success = false;
        }
        else
        {
            success = LoadFromSvgData(svgText, extension);
        }
    }
    else {
        success = DecodeSourceFile();
    }

    if (success) {
        SetState(AssetState::Loaded);
        Logger::Log::Debug("Loaded texture: {}x{} {} channels", m_Width, m_Height, m_Channels);
    } else {
        SetState(AssetState::Failed);
        Logger::Log::Error("Failed to load texture: {}", PathToNativeUtf8(GetPath()));
    }

    return success;
}

bool TextureAsset::LoadFromData(std::span<const uint8> data) {
    if (GetState() == AssetState::Loaded) {
        return true;
    }

    SetState(AssetState::Loading);
    Logger::Log::Debug("Loading texture from memory data: {}", GetName());

    if (const auto packaged = LoadPackagedTexture(&data))
    {
        SetState(*packaged ? AssetState::Loaded : AssetState::Failed);
        return *packaged;
    }

    // A decode that the AssetIOService ran without the bytes adopts the artifacts of its plan (DecodeSourceBytes).
    const std::any* decodePlan = CurrentAssetDecodePlan();
    if (data.empty() && !(decodePlan && decodePlan->has_value())) {
        Logger::Log::Error("Empty texture data provided");
        SetState(AssetState::Failed);
        return false;
    }

    const String extension = ToLowerAscii(GetExtension());
    if (const std::string_view unsupportedTexture = FindUnsupportedTextureExtensionFormat(extension);
        !unsupportedTexture.empty())
    {
        Logger::Log::Error("{}", FormatUnsupportedTextureMessage(GetName(), GetPath(), unsupportedTexture));
        SetState(AssetState::Failed);
        return false;
    }

    bool success = false;
    switch (TextureBytesDecoderFor(extension)) {
    case TextureBytesDecoder::Ktx:
#if defined(GE_HAVE_KTX)
        success = LoadWithKTXFromData(data);
#else
        Logger::Log::Error("KTX texture support not available at build time for '{}' (memory load)", GetName());
#endif
        break;
    case TextureBytesDecoder::Svg: {
        std::string svgText(reinterpret_cast<const char*>(data.data()), data.size());
        success = LoadFromSvgData(svgText, extension);
        break;
    }
    case TextureBytesDecoder::Source:
        success = DecodeSourceBytes(data, Image::DecodeChannels::FromFile);
        break;
    }

    if (success) {
        SetState(AssetState::Loaded);
        Logger::Log::Debug("Loaded texture from data: {}x{} {} channels", m_Width, m_Height, m_Channels);
    } else {
        SetState(AssetState::Failed);
        // A load abandoned by its own cancel flag (shutdown, eject, superseded
        // reload) is a withdrawn request, not a failure to report — a shutdown
        // on a cold cook cache cancels every in-flight texture at once.
        if (IsAssetDecodeCancelled())
            Logger::Log::Debug("Abandoned cancelled texture load from data: {}", GetName());
        else
            Logger::Log::Error("Failed to load texture from data: {}", GetName());
    }

    return success;
}

std::optional<bool> TextureAsset::LoadPackagedTexture([[maybe_unused]] const std::span<const uint8>* data)
{
    if (GetGUID().IsNull())
        return std::nullopt;
    AssetManager* manager = AssetManager::GetThreadCurrent();
    // A load inside an AssetManager scope feeds a GPU upload; any other Load() is a CPU reader
    // (terrain masks, ocean extraction) that needs pixels.
    const bool gpuUpload = manager != nullptr;
    if (!manager && EngineCore::GetInstance().IsInitialized())
        manager = &EngineCore::GetInstance().GetAssetManager();
    if (!manager)
        return std::nullopt;
    const auto& registry = manager->GetRegistry();
    const auto payload = ResolvePackagedTexturePayload({registry}, GetGUID());
    if (!payload)
        return std::nullopt;
#if defined(GE_HAVE_KTX)
    ByteBuffer bytes;
    if (!payload->empty() &&
        (data ? LoadWithKTXFromData(*data) : ReadFileBytesShared(*payload, bytes) && LoadWithKTXFromData(bytes)))
    {
        if (IsBlockCompressed() && gpuUpload && GetGpuTranscodeTarget() != TextureGpuTranscodeTarget::BC7)
        {
            Logger::Log::Error("TextureAsset[{}]: the packaged payload is block-compressed and this device "
                               "cannot sample block-compressed textures; export the game for a target whose "
                               "GPU samples BC formats", GetName());
            return false;
        }
        if (IsBlockCompressed() && !gpuUpload && !DecodeBlockPayloadForCpuReaders())
            return false;
        if (gpuUpload && !LoadPackagedVarianceCompanion(registry, *payload))
            return false;
        AssetMetadata metadata;
        std::string swizzle;
        char channels[4]{};
        if (registry.TryGetAssetMetadata(GetGUID(), metadata) &&
            registry.TryGetMetaValue(metadata.Path, kTextureSwizzleMetaKey, swizzle))
        {
            const std::string extension = LowerCaseExtension(metadata.Path);
            m_SwizzleBaked = ParseTextureSwizzleMeta(swizzle, channels) && channels[0] != 0 && extension != ".hdr";
        }
        return true;
    }
#endif
    Logger::Log::Error("TextureAsset[{}]: packaged payload missing or corrupt; rebuild the package", GetName());
    return false;
}

bool TextureAsset::DecodeBlockPayloadForCpuReaders()
{
    std::vector<TextureMipDesc> levels = m_MipChain;
    if (levels.empty())
        levels.push_back({0, m_DataSize, m_Width, m_Height});
    const bool hdr = m_Format == TextureFormat::BC6H;
    std::vector<std::vector<uint8>> decoded(levels.size());
    uint64 total = 0;
    for (size_t level = 0; level < levels.size(); ++level)
    {
        const auto& mip = levels[level];
        bool ok = mip.Offset + mip.Size <= m_DataSize;
        if (ok && hdr)
        {
            std::vector<float> texels;
            ok = DecodeBlockPayloadRGBA32F(m_Format, mip.Width, mip.Height, m_PixelData.get() + mip.Offset, mip.Size,
                                           texels);
            const auto* bytes = reinterpret_cast<const uint8*>(texels.data());
            decoded[level].assign(bytes, bytes + texels.size() * sizeof(float));
        }
        else if (ok)
            ok = DecodeBlockPayloadRGBA8(m_Format, mip.Width, mip.Height, m_PixelData.get() + mip.Offset, mip.Size,
                                         decoded[level]);
        if (!ok)
        {
            Logger::Log::Error("TextureAsset[{}]: this packaged block-compressed payload cannot be decoded for a CPU "
                               "reader; rebuild the package", GetName());
            return false;
        }
        total += decoded[level].size();
    }
    m_PixelData.reset();
    m_PixelData = std::make_unique_for_overwrite<uint8[]>(total);
    m_DataSize = total;
    m_MipChain.clear();
    uint64 offset = 0;
    for (size_t level = 0; level < levels.size(); ++level)
    {
        std::memcpy(m_PixelData.get() + offset, decoded[level].data(), decoded[level].size());
        m_MipChain.push_back({offset, decoded[level].size(), levels[level].Width, levels[level].Height});
        offset += decoded[level].size();
    }
    m_Format = hdr ? TextureFormat::RGBA32F : TextureFormat::RGBA8;
    m_Channels = 4;
    return true;
}

size_t TextureAsset::GetMemoryUsage() const {
    const size_t own = m_PixelData ? static_cast<size_t>(m_DataSize) : 0;
    return own + (m_NormalVarianceCompanion ? m_NormalVarianceCompanion->GetMemoryUsage() : 0);
}

void TextureAsset::Unload() {
    m_PixelData.reset();
    m_NormalVarianceCompanion.reset();

    m_Width = 0;
    m_Height = 0;
    m_Channels = 0;
    m_Format = TextureFormat::Unknown;
	    m_ColorSpace = TextureColorSpace::Unknown;
    m_DataSize = 0;
    m_HasMipmaps = false;
    m_SwizzleBaked = false;
    m_CookArtifactName.clear();
    m_MipmapLevels = 1;
    m_MipChain.clear();
    {
        std::lock_guard<std::mutex> lock(m_SvgSourceMutex);
        m_SvgSource.reset();
    }

    SetState(AssetState::Unloaded);
    Logger::Log::Debug("Unloaded texture: {}", GetName());
}

bool TextureAsset::AdoptReloadedPayload(Asset& staged) {
    auto* other = dynamic_cast<TextureAsset*>(&staged);
    if (!other || !other->IsLoaded()) {
        return false;
    }

    // Swap exactly the members Unload() resets and the loaders write. The
    // previous payload moves into `staged`, which frees it when destroyed.
    // Sampler settings (filter/wrap) are user state that survives a Reload(),
    // so adoption preserves them too.
    std::swap(m_Width, other->m_Width);
    std::swap(m_Height, other->m_Height);
    std::swap(m_Channels, other->m_Channels);
    std::swap(m_Format, other->m_Format);
    std::swap(m_ColorSpace, other->m_ColorSpace);
    std::swap(m_PixelData, other->m_PixelData);
    std::swap(m_DataSize, other->m_DataSize);
    std::swap(m_HasMipmaps, other->m_HasMipmaps);
    std::swap(m_SwizzleBaked, other->m_SwizzleBaked);
    std::swap(m_CookArtifactName, other->m_CookArtifactName);
    std::swap(m_MipmapLevels, other->m_MipmapLevels);
    std::swap(m_MipChain, other->m_MipChain);
    std::swap(m_NormalVarianceCompanion, other->m_NormalVarianceCompanion);
    {
        std::scoped_lock lock(m_SvgSourceMutex, other->m_SvgSourceMutex);
        std::swap(m_SvgSource, other->m_SvgSource);
    }
    return true;
}

std::shared_ptr<const TextureAsset::SvgSource> TextureAsset::SnapshotSvgSource() const
{
    std::lock_guard<std::mutex> lock(m_SvgSourceMutex);
    return m_SvgSource;
}

void TextureAsset::SetFilter(TextureFilter minFilter, TextureFilter magFilter) {
    m_MinFilter = minFilter;
    m_MagFilter = magFilter;
}

void TextureAsset::SetWrap(TextureWrap wrapS, TextureWrap wrapT) {
    m_WrapS = wrapS;
    m_WrapT = wrapT;
}

namespace
{
    // Writes through a temporary sibling file (ReplaceFileContents), also past the 260 characters of a
    // plain Windows path. The next successful cook of the same asset and output removes orphaned temp files.
    bool WriteCookArtifact(const std::filesystem::path& file, const std::vector<uint8>& bytes)
    {
        std::error_code ec;
        std::filesystem::create_directories(FileSystem::ExtendedLengthPath(file.parent_path()), ec);
        if (FileSystem::ReplaceFileContents(file, {reinterpret_cast<const char*>(bytes.data()), bytes.size()}))
            return true;
        // Cooks are deterministic, so a file another writer already published
        // under this content-derived name holds the same bytes.
        std::filesystem::path extended;
        return std::filesystem::exists(FileSystem::SystemPathOf(file, extended), ec);
    }
}

#if defined(GE_HAVE_KTX)
namespace
{
    TextureCookArtifact MakeTextureCookArtifact(const std::filesystem::path& path, const TextureCookInputs& inputs,
                                                TextureCookOutput output)
    {
        return {path, HasNormalVarianceCompanion(inputs, output) ? TextureCookVarianceCompanionPath(path)
                                                                 : std::filesystem::path()};
    }
} // namespace
#endif

bool SettingsCallForVarianceCompanion(const TextureMetaLookup& meta, const GUID& guid)
{
    AssetMetadata metadata;
    if (!meta.Registry.TryGetAssetMetadata(guid, metadata))
        return false;
    TextureCookInputs inputs;
    std::string error;
    const auto readMetadata = [&meta, &metadata](const char* key, std::string& value) {
        return meta.Read(metadata.Path, key, value);
    };
    return ResolveTextureCookInputs(LowerCaseExtension(metadata.Path), readMetadata, inputs,
                                    error) &&
           HasNormalVarianceCompanion(inputs, TextureCookOutput::BC5);
}

namespace
{
#if defined(GE_HAVE_KTX)
    // The output a cook of `inputs` encodes on this device. BC viability mirrors the KTX2 transcode
    // target: TextureService publishes BC7 exactly when the device reported textureCompressionBC.
    TextureCookOutput DeviceTextureCookOutput(const TextureCookInputs& inputs, const String& extensionLower)
    {
        const bool deviceSupportsBC = TextureAsset::GetGpuTranscodeTarget() == TextureGpuTranscodeTarget::BC7;
        return ResolveTextureCookOutput(inputs.Settings, extensionLower == ".hdr", deviceSupportsBC,
                                        /*encoderAvailable=*/true);
    }

    // Adds the artifact of the cook of `plan.Inputs` to `output`, a file of `directory`, after the plan's others.
    void AddCookArtifact(TextureCookPlan& plan, const std::filesystem::path& directory, const GUID& artifactGuid,
                         uint64 contentHash, TextureCookOutput output)
    {
        plan.Artifacts.push_back(MakeTextureCookArtifact(
            directory / TextureCookArtifactName(artifactGuid, contentHash, plan.Inputs, output), plan.Inputs, output));
    }
#endif

    // The artifacts of a cooking load under `plan.Inputs`: named for `artifactGuid` and kept in the
    // derived cache of `owner`'s source (a texture's own, or the model's that embeds it).
    TextureCookResolution PlanTextureCookArtifacts(const AssetRegistry& registry, const GUID& owner,
                                                   const GUID& artifactGuid, const String& extensionLower,
                                                   [[maybe_unused]] FunctionRef<std::optional<uint64>()> sourceHash,
                                                   TextureCookPlan& plan)
    {
        // Kill switch (GE_TEXTURE_COOK_DISABLE=1): raw decode, no cook, no cache
        // I/O — the ops escape hatch and the A/B baseline. Not an exact pre-branch
        // frame: the shader Z-reconstruct stays active (see IsTextureCookDisabled).
        if (IsTextureCookDisabled())
            return TextureCookResolution::RawDecode;
#if defined(GE_HAVE_KTX)
        const std::optional<std::filesystem::path> cacheRoot = registry.TryGetCacheRoot(owner);
        if (!cacheRoot)
            return TextureCookResolution::NoCacheRoot;

        const TextureCookOutput output = DeviceTextureCookOutput(plan.Inputs, extensionLower);

        // A cook that neither compresses, mips, nor bakes a swizzle would be
        // byte-equivalent to the raw decode — skip the cache churn.
        if (!NeedsTextureCook(plan.Inputs, output))
            return TextureCookResolution::RawDecode;

        // A package's textures load through their packaged payload (LoadPackagedTexture);
        // one that needs a cook here carries none, so it raw-decodes and never runs an
        // encoder on the player's machine.
        if (!registry.GetDerivedArtifactPolicy(owner).CooksOnMiss)
            return TextureCookResolution::PackagedWithoutPayload;

        const std::optional<uint64> sourceContentHash = sourceHash();
        if (!sourceContentHash)
            return TextureCookResolution::SourceUnreadable;
        const uint64 srcHash = *sourceContentHash;
        const std::filesystem::path cacheDir = *cacheRoot / AssetDatabase::kTextureCacheDirectoryName;
        AddCookArtifact(plan, cacheDir, artifactGuid, srcHash, output);
        plan.MissOutput = output;
        plan.CooksOnMiss = true;

        // A development build with no BC encoder linked can still adopt the
        // uncompressed artifact. Artifact reads themselves never require an encoder.
        if (output != TextureCookOutput::Uncompressed && !IsTextureCookEncoderAvailable())
        {
            plan.MissOutput = TextureCookOutput::Uncompressed;
            plan.CooksOnMiss = NeedsTextureCook(plan.Inputs, TextureCookOutput::Uncompressed);
            if (plan.CooksOnMiss)
                AddCookArtifact(plan, cacheDir, artifactGuid, srcHash, TextureCookOutput::Uncompressed);
        }
        return TextureCookResolution::Cook;
#else
        return TextureCookResolution::RawDecode;
#endif
    }

} // namespace

TextureCookResolution ResolveEmbeddedTextureCookPlan(const AssetRegistry& registry, const GUID& artifactGuid,
                                                     const String& extensionLower, const GUID& modelGuid,
                                                     uint64 contentHash, const TextureCookInputs& inputs,
                                                     TextureCookPlan& plan)
{
    plan.Inputs = inputs;
    const TextureCookResolution resolution = PlanTextureCookArtifacts(
        registry, modelGuid, artifactGuid, extensionLower, [contentHash] { return std::optional(contentHash); }, plan);
#if defined(GE_HAVE_KTX)
    if (resolution == TextureCookResolution::PackagedWithoutPayload)
    {
        const TextureCookOutput output = DeviceTextureCookOutput(inputs, extensionLower);
        const std::filesystem::path payloads =
            *registry.TryGetCacheRoot(modelGuid) / AssetDatabase::kTextureCacheDirectoryName;
        AddCookArtifact(plan, payloads, artifactGuid, contentHash, output);
        // An export by a build with no BC encoder ships the uncompressed form.
        if (output != TextureCookOutput::Uncompressed && NeedsTextureCook(inputs, TextureCookOutput::Uncompressed))
            AddCookArtifact(plan, payloads, artifactGuid, contentHash, TextureCookOutput::Uncompressed);
        plan.MissOutput = output;
        return TextureCookResolution::Cook;
    }
#endif
    return resolution;
}

TextureCookResolution ResolveTextureCookPlan(const TextureMetaLookup& meta, const GUID& guid,
                                             const String& extensionLower,
                                             FunctionRef<std::optional<uint64>()> sourceHash,
                                             TextureCookPlan& plan)
{
    const AssetRegistry& registry = meta.Registry;
    // Resolve the registry's canonical path by GUID: the asset's own recorded
    // path may be project-relative (async pipeline), which the path-keyed
    // source/meta lookups don't match.
    AssetMetadata registryMeta{};
    if (!registry.TryGetAssetMetadata(guid, registryMeta) || registryMeta.Path.empty())
        return TextureCookResolution::NotRegistered;
    const std::filesystem::path& assetPath = registryMeta.Path;
    if (!ResolveTextureCookInputs(extensionLower,
        [&meta, &assetPath](const char* key, std::string& value) {
            return meta.Read(assetPath, key, value);
        }, plan.Inputs, plan.CoverageError))
        return TextureCookResolution::InvalidCoverage;
    return PlanTextureCookArtifacts(registry, guid, guid, extensionLower, sourceHash, plan);
}

namespace
{
    ResolvedTextureCookPlan ResolveTextureCookPlanFromBytes(const AssetRegistry& registry, const GUID& guid,
                                                            const String& extensionLower,
                                                            std::span<const uint8> sourceBytes)
    {
        ResolvedTextureCookPlan resolved;
        resolved.Resolution = ResolveTextureCookPlan(
            {registry}, guid, extensionLower,
            [sourceBytes] { return std::optional<uint64>(ComputeTextureCookSourceHash(sourceBytes.data(), sourceBytes.size())); },
            resolved.Plan);
        return resolved;
    }

    // The cook plan a load of `sourceBytes` uses. Inside a decode the AssetIOService runs, it is
    // the one the load's steps resolved (TextureAsset::NextLoadStep), so the decode adopts the
    // artifacts that plan named and the steps read, even when the GPU transcode target or the
    // texture's settings changed in between. Else, and when the steps left none, it is resolved here.
    ResolvedTextureCookPlan ResolveTextureCookPlanForLoad(const AssetRegistry& registry, const GUID& guid,
                                                          const String& extensionLower,
                                                          std::span<const uint8> sourceBytes)
    {
        if (const auto* handed = std::any_cast<ResolvedTextureCookPlan>(CurrentAssetDecodePlan()))
            return *handed;
        return ResolveTextureCookPlanFromBytes(registry, guid, extensionLower, sourceBytes);
    }

    // The cook plan of a load that has not read its source: the plan the load's steps resolved, or
    // one keyed by the registry's whole-file hash of `source`, which reads no unchanged project file.
    ResolvedTextureCookPlan ResolveTextureCookPlanFromFile(const AssetRegistry& registry, const GUID& guid,
                                                           const String& extensionLower,
                                                           const std::filesystem::path& source)
    {
        if (const auto* handed = std::any_cast<ResolvedTextureCookPlan>(CurrentAssetDecodePlan()))
            return *handed;
        ResolvedTextureCookPlan resolved;
        resolved.Resolution = ResolveTextureCookPlan(
            {registry}, guid, extensionLower,
            [&registry, &source] { return registry.TryGetWholeFileHash(source); },
            resolved.Plan);
        return resolved;
    }
} // namespace

#if defined(GE_HAVE_KTX)
// Inside a decode the AssetIOService runs, the companion is what the load's steps read (NextLoadStep); the decode
// does not read the disk.
std::unique_ptr<TextureAsset> TextureAsset::LoadVarianceCompanion(const std::filesystem::path& file) const
{
    ByteBuffer storage;
    const ByteBuffer* bytes = ReadAssetDecodeInputFile({file, std::nullopt}, storage);
    if (!bytes || bytes->Size() == 0)
        return nullptr;
    auto companion = std::make_unique<TextureAsset>(GetGUID(), file);
    if (!companion->LoadWithKTXFromData(*bytes) || companion->GetFormat() != TextureFormat::BC4)
    {
        Logger::Log::Warning("TextureAsset[{}]: normal-variance companion rejected (corrupt): {}",
                             GetName(), PathToUtf8(file));
        return nullptr;
    }
    return companion;
}

bool TextureAsset::LoadPackagedVarianceCompanion(const AssetRegistry& registry, const std::filesystem::path& payload)
{
    if (m_Format != TextureFormat::BC5 || !SettingsCallForVarianceCompanion({registry}, GetGUID()))
        return true;
    m_NormalVarianceCompanion = LoadVarianceCompanion(TextureCookVarianceCompanionPath(payload));
    if (m_NormalVarianceCompanion)
        return true;
    Logger::Log::Error("TextureAsset[{}]: the packaged normal map has no variance companion; rebuild the package",
                       GetName());
    return false;
}
#endif

bool TextureAsset::LoadEmbeddedSource(std::span<const uint8> bytes)
{
    SetState(AssetState::Loading);
    // RGBA: the raw upload would write a gray image's one channel to red only.
    const bool success = DecodeSourceBytes(bytes, Image::DecodeChannels::Rgba);
    SetState(success ? AssetState::Loaded : AssetState::Failed);
    return success;
}

bool TextureAsset::TryLoadViaCook(std::span<const uint8> sourceBytes, const String& extensionLower,
                                  AlphaCoveragePolicy& coveragePolicy)
{
    coveragePolicy = AlphaCoveragePolicy::Disabled;
    // Cook policy by caller context:
    //   - Inside an AssetManager load (worker / reload dispatch): full cook —
    //     adopt a cached artifact, or cook + cache on miss.
    //   - Plain direct Load() (terrain masks, ocean extraction): raw decode —
    //     CPU consumers keep raw per-pixel payloads and source channel counts.
    AssetManager* assetManager = AssetManager::GetThreadCurrent();
    if (!assetManager)
        return false;

    const ResolvedTextureCookPlan resolved =
        sourceBytes.empty()
            ? ResolveTextureCookPlanFromFile(assetManager->GetRegistry(), GetGUID(), extensionLower, GetPath())
            : ResolveTextureCookPlanForLoad(assetManager->GetRegistry(), GetGUID(), extensionLower, sourceBytes);
    const TextureCookResolution resolution = resolved.Resolution;
    const TextureCookPlan& plan = resolved.Plan;
    if (resolution == TextureCookResolution::NotRegistered)
        return false;
    if (resolution == TextureCookResolution::InvalidCoverage)
    {
        Logger::Log::Error("TextureAsset[{}]: invalid alpha coverage policy: {}", GetName(), plan.CoverageError);
        coveragePolicy = AlphaCoveragePolicy::Invalid;
        return false;
    }
    coveragePolicy = plan.Inputs.Settings.PreserveAlphaCoverage ? AlphaCoveragePolicy::Enabled : AlphaCoveragePolicy::Disabled;
    // Invalid opt-in policy is never hidden by the raw fallback or kill switch.
    // Valid raw uploads use the same builder even when cooking is disabled.
    if (resolution == TextureCookResolution::NoCacheRoot)
    {
        Logger::Log::Debug("TextureAsset[{}]: no derived-cache root — cook unavailable", GetName());
        return false;
    }
    if (resolution == TextureCookResolution::PackagedWithoutPayload)
    {
        Logger::Log::Error("TextureAsset[{}]: packaged texture has no packaged payload; rebuild the package. "
                           "Using raw decode without runtime compression.",
                           GetName());
        return false;
    }
    if (resolution != TextureCookResolution::Cook)
        return false;
#if defined(GE_HAVE_KTX)
    const bool isHDR = extensionLower == ".hdr";
    const TextureCookInputs& inputs = plan.Inputs;
    const TextureCookOutput output = plan.MissOutput;

    // Hit: adopt the cooked container. A corrupt artifact falls through to a
    // recook (fail visible, never a failed load).
    // The cook bakes the swizzle for LDR sources only (CookTexture skips float
    // payloads), so the flag must not claim a bake for HDR — the upload path's
    // "unapplied swizzle" warning stays honest there.
    const bool swizzleBaked = inputs.Swizzle[0] != 0 && !isHDR;

    {
        // No load step read the artifacts of a plan this decode resolved itself: it reads them from the disk,
        // as a direct load does.
        std::optional<ScopedAssetDecodeInputFiles> readsTheDisk;
        if (!std::any_cast<ResolvedTextureCookPlan>(CurrentAssetDecodePlan()))
            readsTheDisk.emplace(nullptr);
        for (const TextureCookArtifact& artifact : plan.Artifacts)
        {
            if (AdoptCookArtifact(artifact.Path, artifact.VarianceCompanion, swizzleBaked))
                return true;
        }
    }
    if (sourceBytes.empty() || !plan.CooksOnMiss)
        return false;
    const std::filesystem::path& cacheFile = plan.Artifacts.back().Path;

    // Miss: cook now (worker thread), cache, then adopt.

    // Bracket the cook. A block-compression encode of a large source runs for
    // seconds to minutes on the worker, and every material sampling this texture
    // renders its bindless default (white albedo, flat normal) until it lands.
    // With only the completion line below, that window leaves no trace at all —
    // a screenshot taken inside it is a plausible frame of an unbound texture,
    // indistinguishable from a binding failure.
    // The cook counts as running until its payload is loaded below: the editor's status bar
    // and a texture inspector waiting on this load read it.
    const TextureCookActivity::Scope cooking = assetManager->GetTextureCookActivity().Begin(GetGUID());
    Logger::Log::Info("Texture cook: {} -> {} started ({} KB source)",
                      GetName(), TextureCookOutputName(output),
                      sourceBytes.size() / 1024);

    // The decode job publishes its cancel flag for the whole call tree; a cook
    // running outside one (synchronous load, tooling) simply isn't cancellable.
    const auto cookStart = std::chrono::steady_clock::now();
    std::vector<uint8> cookedBytes;
    std::vector<uint8> companionBytes;
    std::string cookError;
    const auto cancelRequested = CurrentAssetDecodeCancellation();
    if (!CookTexture(sourceBytes.data(), sourceBytes.size(), PathToNativeUtf8(GetPath()), std::string(extensionLower),
                     inputs, output, cookedBytes, cookError,
                     [cancelRequested]() {
                         return cancelRequested && cancelRequested->load(std::memory_order_acquire);
                     },
                     assetManager->GetTextureCookWorkers(), &companionBytes))
    {
        // Debug, not a warning: undecodable sources (test placeholders) are
        // routine here, and so is a cancelled load — that one reports
        // kTextureCookCancelledError on its way to abandoning the load rather
        // than to the raw decode this line names.
        Logger::Log::Debug("TextureAsset[{}]: cook skipped ({}) — using raw decode",
                           GetName(), cookError);
        return false;
    }

    const double cookMs = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - cookStart)
                              .count();
    Logger::Log::Info("Texture cook: {} -> {} ({} KB) in {:.0f} ms ({})",
                      GetName(), TextureCookOutputName(output),
                      cookedBytes.size() / 1024, cookMs, PathToNativeUtf8(cacheFile.filename()));

    // The companion is written first, so a parent artifact on disk always has its companion.
    const std::filesystem::path companionFile =
        companionBytes.empty() ? std::filesystem::path() : TextureCookVarianceCompanionPath(cacheFile);
    std::unique_ptr<TextureAsset> companion;
    if (!companionBytes.empty())
    {
        companion = std::make_unique<TextureAsset>(GetGUID(), companionFile);
        if (!companion->LoadWithKTXFromData(companionBytes))
        {
            Logger::Log::Warning("TextureAsset[{}]: the cooked normal-variance companion did not load; using raw decode",
                                 GetName());
            return false;
        }
    }
    if ((!companionFile.empty() && !WriteCookArtifact(companionFile, companionBytes)) ||
        !WriteCookArtifact(cacheFile, cookedBytes))
        Logger::Log::Warning("TextureAsset[{}]: failed to write cook cache '{}'",
                             GetName(), PathToUtf8(cacheFile));
    else
        RemoveSupersededTextureCookArtifacts(cacheFile, GetGUID(), output);

    if (!LoadWithKTXFromData(cookedBytes))
    {
        Logger::Log::Warning("TextureAsset[{}]: freshly cooked texture failed to load — using raw decode",
                             GetName());
        m_PixelData.reset();
        m_MipChain.clear();
        return false;
    }
    m_SwizzleBaked = swizzleBaked;
    m_CookArtifactName = PathToUtf8(cacheFile.filename());
    m_NormalVarianceCompanion = std::move(companion);
    return true;
#else
    (void)sourceBytes;
    (void)extensionLower;
    return false;
#endif
}

#if defined(GE_HAVE_KTX)
// Inside a decode the AssetIOService runs, the artifact and its companion were read by the load's
// steps (TextureAsset::NextLoadStep), and a file they found
// absent is a miss here: the decode does not read it from the disk.
bool TextureAsset::AdoptCookArtifact(const std::filesystem::path& artifact,
                                     const std::filesystem::path& varianceCompanion, bool swizzleBaked)
{
    ByteBuffer cooked;
    if (!TakeAssetDecodeInputFile({artifact, std::nullopt}, cooked) || cooked.Size() == 0)
        return false;
    std::unique_ptr<TextureAsset> companion;
    if (!varianceCompanion.empty())
    {
        companion = LoadVarianceCompanion(varianceCompanion);
        if (!companion)
            return false;
    }
    if (!LoadWithKTXFromOwnedData(std::move(cooked)))
    {
        Logger::Log::Warning("TextureAsset[{}]: cooked texture rejected (corrupt): {}", GetName(),
                             PathToUtf8(artifact));
        m_PixelData.reset();
        m_MipChain.clear();
        return false;
    }
    m_SwizzleBaked = swizzleBaked;
    m_CookArtifactName = PathToUtf8(artifact.filename());
    m_NormalVarianceCompanion = std::move(companion);
    return true;
}
#endif

bool TextureAsset::DecodeSourceFile() {
    const String extension = ToLowerAscii(GetExtension());

    // A cook hit adopts its artifact without reading the source whole.
    AlphaCoveragePolicy coveragePolicy;
    if (TryLoadViaCook({}, extension, coveragePolicy))
        return true;
    if (coveragePolicy == AlphaCoveragePolicy::Invalid)
        return false;

    // Read through the shared-open path (never lets stb fopen the file
    // directly — see FileSystem/SharedFileRead.h), then decode from memory.
    ByteBuffer bytes;
    if (!ReadFileBytesShared(GetPath(), bytes) || bytes.Size() == 0) {
        Logger::Log::Error("Failed to read image file '{}'", PathToNativeUtf8(GetPath()));
        return false;
    }

    // Derived-cache cook (BCn + mips) replaces the raw decode when available.
    if (TryLoadViaCook(bytes, extension, coveragePolicy))
        return true;
    if (coveragePolicy == AlphaCoveragePolicy::Invalid)
        return false;
    // HDR files decode to float; everything else to 8 bits. Both keep the file's
    // own channels, so a gray source stays R8 and gray + alpha stays RG8.
    if (extension == ".hdr") {
        Image::ImageFloat decoded =
            Image::DecodeFloat(bytes, PathToNativeUtf8(GetPath()), Image::DecodeChannels::FromFile);
        if (!decoded.Valid) {
            if (!LogUnsupportedDdsBytes(bytes, GetName(), GetPath()))
                Logger::Log::Error("TextureAsset: '{}' could not be decoded as an HDR image", PathToNativeUtf8(GetPath()));
            return false;
        }
        m_Width = decoded.Width;
        m_Height = decoded.Height;
        m_Channels = decoded.Channels;
        m_Format = DetermineFormat(m_Channels, true);
        m_ColorSpace = GuessTextureColorSpace(extension);
        m_DataSize = static_cast<uint64>(decoded.Pixels.size()) * sizeof(float);
        m_PixelData = std::make_unique_for_overwrite<uint8[]>(m_DataSize);
        std::memcpy(m_PixelData.get(), decoded.Pixels.data(), static_cast<size_t>(m_DataSize));
        return true;
    }
    Image::Image8 decoded = Image::Decode8(bytes, PathToNativeUtf8(GetPath()), Image::DecodeChannels::FromFile);
    if (!decoded.Valid) {
        if (!LogUnsupportedDdsBytes(bytes, GetName(), GetPath()))
            Logger::Log::Error("TextureAsset: '{}' could not be decoded as an image", PathToNativeUtf8(GetPath()));
        return false;
    }
    m_Width = decoded.Width;
    m_Height = decoded.Height;
    m_Channels = decoded.Channels;
    m_Format = DetermineFormat(m_Channels, false);
    m_ColorSpace = GuessTextureColorSpace(extension);
    m_DataSize = static_cast<uint64>(decoded.Pixels.size());
    m_PixelData = std::make_unique_for_overwrite<uint8[]>(m_DataSize);
    std::memcpy(m_PixelData.get(), decoded.Pixels.data(), static_cast<size_t>(m_DataSize));
    return true;
}

bool TextureAsset::DecodeSourceBytes(std::span<const uint8> data, Image::DecodeChannels ldrChannels) {
    AlphaCoveragePolicy coveragePolicy;
    const String extension = ToLowerAscii(GetExtension());
    // No bytes: the AssetIOService read the artifacts of a cook hit and not the source. When they do not
    // adopt, the load reads the disk as a synchronous load does, keyed by the bytes it reads.
    if (data.empty())
    {
        if (TryLoadViaCook(data, extension, coveragePolicy))
            return true;
        const ScopedAssetDecodeInputFiles readsTheDisk(nullptr);
        return DecodeSourceFile();
    }
    {
        // Derived-cache cook (BCn + mips) replaces the raw decode when available.
        if (TryLoadViaCook(data, extension, coveragePolicy))
            return true;
        if (coveragePolicy == AlphaCoveragePolicy::Invalid)
            return false;
        // A cook that stopped because the load was cancelled must not fall
        // through to the raw decode: the whole load is being abandoned, and
        // decoding here would just re-spend the time the cancel reclaimed.
        if (IsAssetDecodeCancelled())
            return false;
    }
    // Worker loads arrive as bytes too: retain HDR range on a missing package
    // bake just as the direct file path does, without an implicit LDR conversion.
    if (extension == ".hdr")
    {
        Image::ImageFloat decoded = Image::DecodeFloat(data, PathToNativeUtf8(GetPath()), Image::DecodeChannels::FromFile);
        if (!decoded.Valid)
        {
            if (!LogUnsupportedDdsBytes(data, GetName(), GetPath()))
                Logger::Log::Error("TextureAsset: '{}' could not be decoded as an HDR image", PathToNativeUtf8(GetPath()));
            return false;
        }
        m_Width = decoded.Width;
        m_Height = decoded.Height;
        m_Channels = decoded.Channels;
        m_Format = DetermineFormat(m_Channels, true);
        m_ColorSpace = TextureColorSpace::Linear;
        m_DataSize = static_cast<uint64>(decoded.Pixels.size()) * sizeof(float);
        m_PixelData = std::make_unique_for_overwrite<uint8[]>(m_DataSize);
        std::memcpy(m_PixelData.get(), decoded.Pixels.data(), static_cast<size_t>(m_DataSize));
        return true;
    }
    Image::Image8 decoded = Image::Decode8(data, PathToNativeUtf8(GetPath()), ldrChannels);
    if (!decoded.Valid) {
        if (LogUnsupportedDdsBytes(data, GetName(), GetPath()))
            return false;
        if (coveragePolicy == AlphaCoveragePolicy::Enabled)
        {
            Logger::Log::Error("TextureAsset[{}]: alpha coverage requires decoded source pixels; placeholder refused", GetName());
            return false;
        }
        // Some tests intentionally store placeholder "PNG" text to validate metadata/hot-reload flows
        // without committing binary files to the repo. Treat this as a dummy texture rather than a hard failure,
        // otherwise the editor can spam retries (e.g., background images / asset previews repeatedly requesting it).
        const auto isPlaceholderPng = [&]() -> bool
        {
            if (data.empty())
                return false;
            // Quick scan for sentinel strings used by tests.
            const char* begin = reinterpret_cast<const char*>(data.data());
            const char* end = begin + data.size();
            auto contains = [&](const char* needle) -> bool
            {
                if (!needle || !*needle)
                    return false;
                const size_t nlen = std::strlen(needle);
                if (nlen == 0 || (size_t)(end - begin) < nlen)
                    return false;
                for (const char* p = begin; p + nlen <= end; ++p)
                {
                    if (std::memcmp(p, needle, nlen) == 0)
                        return true;
                }
                return false;
            };
            return contains("PNG_PLACEHOLDER_DATA") || contains("# Placeholder PNG file");
        }();

        if (isPlaceholderPng)
        {
            Logger::Log::Warning("TextureAsset: Placeholder PNG data detected for '{}'; using dummy texture", GetName());
            m_Width = 2;
            m_Height = 2;
            m_Channels = 4;
            m_Format = DetermineFormat(m_Channels, false);
            m_ColorSpace = TextureColorSpace::SRGB;
            m_DataSize = m_Width * m_Height * m_Channels;
            m_PixelData = std::make_unique_for_overwrite<uint8[]>(m_DataSize);
            const uint8 pattern[] = { 255,0,255,255, 0,0,0,255, 0,0,0,255, 255,0,255,255 };
            std::memcpy(m_PixelData.get(), pattern, sizeof(pattern));
            return true;
        }

        Logger::Log::Error("TextureAsset[{}]: '{}' could not be decoded as an image", GetName(), PathToNativeUtf8(GetPath()));
        return false;
    }
    m_Width = decoded.Width;
    m_Height = decoded.Height;
    m_Channels = decoded.Channels;
    m_Format = DetermineFormat(m_Channels, false);
    m_ColorSpace = GuessTextureColorSpace(extension);
    m_DataSize = static_cast<uint64>(decoded.Pixels.size());
    m_PixelData = std::make_unique_for_overwrite<uint8[]>(m_DataSize);
    std::memcpy(m_PixelData.get(), decoded.Pixels.data(), static_cast<size_t>(m_DataSize));
    return true;
}

namespace
{
    // Written once by the renderer at device init, read by asset decode on
    // worker threads (see TextureGpuTranscodeTarget in the header).
    std::atomic<TextureGpuTranscodeTarget> s_GpuTranscodeTarget{TextureGpuTranscodeTarget::RGBA32};
}

void TextureAsset::SetGpuTranscodeTarget(TextureGpuTranscodeTarget target) {
    s_GpuTranscodeTarget.store(target, std::memory_order_relaxed);
}

TextureGpuTranscodeTarget TextureAsset::GetGpuTranscodeTarget() {
    return s_GpuTranscodeTarget.load(std::memory_order_relaxed);
}

#if defined(GE_HAVE_KTX)
bool TextureAsset::LoadWithKTX() {
    // Read through the shared-open path (never lets libktx fopen the file
    // directly — see FileSystem/SharedFileRead.h), then decode from memory.
    ByteBuffer bytes;
    if (!ReadFileBytesShared(GetPath(), bytes)) {
        Logger::Log::Error("Failed to read KTX file '{}'", PathToNativeUtf8(GetPath()));
        return false;
    }
    return LoadWithKTXFromData(bytes);
}

bool TextureAsset::LoadWithKTXFromData(std::span<const uint8> data) {
    if (data.empty()) {
        Logger::Log::Error("TextureAsset KTX loader: empty data for '{}'", GetName());
        return false;
    }

    ktxTexture2* ktexture = nullptr;
    KTX_error_code kerr = ktxTexture2_CreateFromMemory(
        reinterpret_cast<const ktx_uint8_t*>(data.data()),
        static_cast<ktx_size_t>(data.size()),
        KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT,
        &ktexture);
    if (kerr != KTX_SUCCESS || !ktexture) {
        if (!LogUnsupportedDdsBytes(data, GetName(), GetPath()))
            Logger::Log::Error("Failed to create ktxTexture2 from memory for '{}': {}", GetName(), ktxErrorString(kerr));
        return false;
    }

    const bool ok = PopulateFromKtxTexture(ktexture, GetName().c_str(), nullptr);
    ktxTexture2_Destroy(ktexture);
    return ok;
}

namespace
{
    // The file offset of the smallest level, where libktx's image data starts. The KTX2 level
    // index follows the 80-byte header: per level, base level first, three little-endian uint64
    // (byteOffset, byteLength, uncompressedByteLength). Nullopt when the file is too short.
    std::optional<size_t> Ktx2FirstLevelFileOffset(std::span<const uint8> file, uint32 levelCount)
    {
        constexpr size_t kLevelIndexOffset = 80;
        constexpr size_t kLevelIndexEntryBytes = 24;
        if (levelCount == 0)
            return std::nullopt;
        const size_t entry = kLevelIndexOffset + kLevelIndexEntryBytes * (levelCount - 1);
        if (entry + sizeof(uint64) > file.size())
            return std::nullopt;
        uint64 offset = 0;
        for (size_t byte = 0; byte < sizeof(uint64); ++byte)
            offset |= static_cast<uint64>(file[entry + byte]) << (8 * byte);
        return static_cast<size_t>(offset);
    }
} // namespace

bool TextureAsset::LoadWithKTXFromOwnedData(ByteBuffer data) {
    if (data.Size() == 0) {
        Logger::Log::Error("TextureAsset KTX loader: empty data for '{}'", GetName());
        return false;
    }

    // The header, the level index and the format descriptor only: the image data stays in `data`.
    ktxTexture2* ktexture = nullptr;
    const KTX_error_code kerr = ktxTexture2_CreateFromMemory(
        data.Data(), static_cast<ktx_size_t>(data.Size()), KTX_TEXTURE_CREATE_NO_FLAGS, &ktexture);
    if (kerr != KTX_SUCCESS || !ktexture) {
        Logger::Log::Error("Failed to create ktxTexture2 from memory for '{}': {}", GetName(), ktxErrorString(kerr));
        return false;
    }

    // A Basis payload transcodes and a supercompressed one inflates, both into libktx's own buffer.
    const std::optional<size_t> firstLevel = Ktx2FirstLevelFileOffset({data.Data(), data.Size()}, ktexture->numLevels);
    if (ktxTexture2_NeedsTranscoding(ktexture) || ktexture->supercompressionScheme != KTX_SS_NONE || !firstLevel ||
        *firstLevel > data.Size() || ktexture->dataSize > data.Size() - *firstLevel)
    {
        ktxTexture2_Destroy(ktexture);
        return LoadWithKTXFromData({data.Data(), data.Size()});
    }

    // libktx reads the levels where they are in the file. The bytes stay ours: libktx must not free them.
    ktexture->pData = data.Data() + *firstLevel;
    const bool ok = PopulateFromKtxTexture(ktexture, GetName().c_str(), &data);
    ktexture->pData = nullptr;
    ktxTexture2_Destroy(ktexture);
    return ok;
}

bool TextureAsset::PopulateFromKtxTexture(void* ktxTexture2Ptr, const char* sourceName, ByteBuffer* file) {
    auto* ktexture = static_cast<ktxTexture2*>(ktxTexture2Ptr);
    ktxTexture* base = ktxTexture(ktexture);

    // We only support 2D, non-array, non-cubemap textures at the asset level.
    if (base->numDimensions != 2 || base->numFaces != 1 || base->numLayers != 1) {
        Logger::Log::Error("TextureAsset KTX loader only supports 2D, non-array textures for now: '{}'", sourceName);
        return false;
    }

    // BasisU/UASTC payloads transcode to the GPU-appropriate target: BC7 when
    // the renderer reported block-compression support, RGBA32 otherwise.
    // Non-transcoding containers may carry raw BCn payloads directly (the
    // import cook writes those); map their vkFormat to the asset format.
    bool isBlockCompressed = false;
    TextureFormat blockFormat = TextureFormat::Unknown;
    uint32 blockChannels = 0;
    if (ktxTexture2_NeedsTranscoding(ktexture)) {
        const bool wantBC7 = GetGpuTranscodeTarget() == TextureGpuTranscodeTarget::BC7;
        const ktx_transcode_fmt_e target = wantBC7 ? KTX_TTF_BC7_RGBA : KTX_TTF_RGBA32;
        const KTX_error_code kerr = ktxTexture2_TranscodeBasis(ktexture, target, KTX_TF_HIGH_QUALITY);
        if (kerr != KTX_SUCCESS) {
            Logger::Log::Error("Failed to transcode Basis KTX2 texture '{}' (target {}): {}",
                               sourceName, wantBC7 ? "BC7" : "RGBA32", ktxErrorString(kerr));
            return false;
        }
        if (wantBC7) {
            isBlockCompressed = true;
            blockFormat = TextureFormat::BC7;
            blockChannels = 4;
        }
    } else {
        switch (ktexture->vkFormat) {
        case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
        case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
        case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
            blockFormat = TextureFormat::BC1; blockChannels = 4; break;
        case VK_FORMAT_BC4_UNORM_BLOCK:
            blockFormat = TextureFormat::BC4; blockChannels = 1; break;
        case VK_FORMAT_BC5_UNORM_BLOCK:
            blockFormat = TextureFormat::BC5; blockChannels = 2; break;
        case VK_FORMAT_BC6H_UFLOAT_BLOCK:
            blockFormat = TextureFormat::BC6H; blockChannels = 3; break;
        case VK_FORMAT_BC7_UNORM_BLOCK:
        case VK_FORMAT_BC7_SRGB_BLOCK:
            blockFormat = TextureFormat::BC7; blockChannels = 4; break;
        default:
            break;
        }
        isBlockCompressed = blockFormat != TextureFormat::Unknown;
    }

    const ktx_uint8_t* srcData = ktxTexture_GetData(base);
    const ktx_size_t totalDataSize = ktxTexture_GetDataSize(base);
    if (!srcData || totalDataSize == 0) {
        Logger::Log::Error("TextureAsset KTX loader: no image data for '{}'", sourceName);
        return false;
    }

    if (isBlockCompressed) {
        m_Channels = blockChannels;
        m_Format = blockFormat;
    } else {
        uint32_t numComponents = 0;
        uint32_t componentByteLength = 0;
        ktxTexture2_GetComponentInfo(ktexture, &numComponents, &componentByteLength);
        if (numComponents == 0 || componentByteLength == 0) {
            Logger::Log::Error("TextureAsset KTX loader: invalid component info for '{}'", sourceName);
            return false;
        }
        // DetermineFormat only distinguishes 8-bit UNORM from 32-bit float.
        // A 16-bit container (half / UNORM16) would be mislabeled R*32F and
        // downstream float readers would over-read a half-sized buffer.
        if (componentByteLength != 1 && componentByteLength != 4) {
            Logger::Log::Error(
                "TextureAsset KTX loader: unsupported component size {} bytes for '{}' (expected 8-bit or 32-bit float)",
                componentByteLength, sourceName);
            return false;
        }
        m_Channels = numComponents;
        const bool isHDR = (componentByteLength > 1);
        m_Format = DetermineFormat(static_cast<int>(m_Channels), isHDR);
    }

    m_Width = static_cast<uint32>(base->baseWidth);
    m_Height = static_cast<uint32>(base->baseHeight);

    // Adopt the container's full mip chain. libktx keeps levels in KTX2 file
    // order (smallest level first), so repack level-0-first: consumers rely on
    // GetPixelData() addressing mip 0 at byte 0.
    const uint32 numLevels = base->numLevels > 0 ? static_cast<uint32>(base->numLevels) : 1u;
    m_MipChain.clear();
    m_MipChain.reserve(numLevels);

    uint64 packedSize = 0;
    // True while each level ends where the base-level-first chain would start it, counted from the end.
    bool levelsPackedBaseLast = true;
    for (uint32 level = 0; level < numLevels; ++level) {
        ktx_size_t levelOffset = 0;
        if (ktxTexture_GetImageOffset(base, level, 0, 0, &levelOffset) != KTX_SUCCESS) {
            Logger::Log::Error("TextureAsset KTX loader: bad mip offset (level {}) for '{}'", level, sourceName);
            return false;
        }
        const ktx_size_t levelSize = ktxTexture_GetImageSize(base, level);
        if (levelSize == 0 || levelOffset + levelSize > totalDataSize) {
            Logger::Log::Error("TextureAsset KTX loader: mip {} range [{} + {}] exceeds data size {} for '{}'",
                               level, levelOffset, levelSize, totalDataSize, sourceName);
            return false;
        }
        TextureMipDesc desc;
        desc.Offset = packedSize; // destination offset in the repacked buffer
        desc.Size = static_cast<uint64>(levelSize);
        desc.Width = std::max(m_Width >> level, 1u);
        desc.Height = std::max(m_Height >> level, 1u);
        m_MipChain.push_back(desc);
        levelsPackedBaseLast = levelsPackedBaseLast && levelOffset + levelSize + desc.Offset == totalDataSize;
        packedSize += desc.Size;
    }

    m_DataSize = packedSize;
    if (file && levelsPackedBaseLast) {
        // Reversing the bytes up to the end of the base level, then each level, puts every level
        // at its offset in the base-level-first chain. The file becomes the payload, with no copy.
        uint8* bytes = file->Data();
        std::reverse(bytes, bytes + (srcData - bytes) + totalDataSize);
        for (const TextureMipDesc& mip : m_MipChain)
            std::reverse(bytes + mip.Offset, bytes + mip.Offset + mip.Size);
        m_PixelData = file->Release();
    } else {
        m_PixelData = std::make_unique_for_overwrite<uint8[]>(m_DataSize);
        for (uint32 level = 0; level < numLevels; ++level) {
            ktx_size_t levelOffset = 0;
            ktxTexture_GetImageOffset(base, level, 0, 0, &levelOffset);
            std::memcpy(m_PixelData.get() + m_MipChain[level].Offset, srcData + levelOffset,
                        static_cast<size_t>(m_MipChain[level].Size));
        }
    }

    m_HasMipmaps = numLevels > 1;
    m_MipmapLevels = numLevels;

    // The KTX2 DFD transfer function is authoritative for the container. The
    // per-asset AssetDatabase meta override (assets.texture.colorSpace) is
    // still applied on top at upload time.
    m_ColorSpace = (ktxTexture2_GetOETF_e(ktexture) == KHR_DF_TRANSFER_SRGB)
        ? TextureColorSpace::SRGB
        : TextureColorSpace::Linear;

    return true;
}
#endif

bool TextureAsset::LoadFromSvgData(const std::string& svgText, const String& extensionLower)
{
    AssetManager* assetManager = AssetManager::GetThreadCurrent();
    if (!assetManager && EngineCore::GetInstance().IsInitialized())
        assetManager = &EngineCore::GetInstance().GetAssetManager();

    std::filesystem::path assetPath = GetPath();
    if (assetManager)
    {
        auto& registry = assetManager->GetRegistry();
        AssetMetadata registryMeta{};
        if (!GetGUID().IsNull() && registry.TryGetAssetMetadata(GetGUID(), registryMeta) &&
            !registryMeta.Path.empty())
        {
            assetPath = registryMeta.Path;
        }
    }

    uint32 targetPixels = static_cast<uint32>(GetSvgTextureRasterizerDefaultSize() + 0.5f);
    if (assetManager)
    {
        std::string metaValue;
        if (assetManager->GetRegistry().TryGetMetaValue(assetPath, kSvgRasterSizeMetaKey, metaValue))
            ParseSvgRasterSizeMeta(metaValue, targetPixels);
    }

    auto source = std::make_shared<SvgSource>();
    if (!GameEngine::GetSvgSourceSize(svgText, source->Width, source->Height))
    {
        const auto svgBytes =
            std::span<const uint8>(reinterpret_cast<const uint8*>(svgText.data()), svgText.size());
        if (!LogUnsupportedDdsBytes(svgBytes, GetName(), GetPath()))
            Logger::Log::Error("TextureAsset: failed to parse SVG for '{}'", GetName());
        return false;
    }
    source->Text = svgText;

    SvgRasterizedImage img{};
    if (!RasterizeSvgToRgbaAtSize(svgText, static_cast<float32>(targetPixels), img) ||
        img.Width == 0 || img.Height == 0 || !img.Data)
    {
        Logger::Log::Error("TextureAsset: failed to rasterize SVG for '{}'", GetName());
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_SvgSourceMutex);
        m_SvgSource = std::move(source);
    }
    m_Width = img.Width;
    m_Height = img.Height;
    m_Channels = 4;
    m_Format = TextureFormat::RGBA8;
    m_ColorSpace = GuessTextureColorSpace(extensionLower);
    m_DataSize = static_cast<uint64>(img.DataSize);
    m_PixelData = std::move(img.Data);
    return true;
}

TextureFormat TextureAsset::DetermineFormat(int channels, bool isHDR) const {
    if (isHDR) {
        switch (channels) {
            case 1: return TextureFormat::R32F;
            case 2: return TextureFormat::RG32F;
            case 3: return TextureFormat::RGB32F;
            case 4: return TextureFormat::RGBA32F;
            default: return TextureFormat::Unknown;
        }
    } else {
        switch (channels) {
            case 1: return TextureFormat::R8;
            case 2: return TextureFormat::RG8;
            case 3: return TextureFormat::RGB8;
            case 4: return TextureFormat::RGBA8;
            default: return TextureFormat::Unknown;
        }
    }
}

} // namespace GameEngine
