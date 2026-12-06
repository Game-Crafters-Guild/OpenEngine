#include "Engine/Build/TexturePackageCook.h"

#include "FileSystem/SharedFileRead.h"
#include "AssetDatabase/AssetDatabasePaths.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAssetLoadFbx.h"
#include "Assets/PackagedTexturePayload.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <fstream>
#include <optional>

namespace GameEngine
{
namespace fs = std::filesystem;
namespace
{
bool ValidArtifact(std::span<const uint8> bytes, TextureCookOutput output,
                   const TextureCookInputs& inputs, bool hdr)
{
    if (bytes.empty())
        return false;
    TextureAsset texture(GUID::Null(), "cooked-validation.ktx2");
    if (!texture.LoadFromData(bytes) || !texture.GetWidth() || !texture.GetHeight())
        return false;
    // Indexed by TextureCookOutput: a new output must add its format here, or
    // validation would read past the table and accept whatever it found.
    const TextureFormat expected[] = {hdr ? TextureFormat::RGBA32F : TextureFormat::RGBA8,
        TextureFormat::BC1, TextureFormat::BC4, TextureFormat::BC5, TextureFormat::BC6H, TextureFormat::BC7};
    static_assert(std::size(expected) == static_cast<size_t>(TextureCookOutput::BC7) + 1,
                  "TextureCookOutput and the expected-format table must stay in step");
    const bool supportsSrgb = !hdr && (output == TextureCookOutput::Uncompressed ||
        output == TextureCookOutput::BC1 || output == TextureCookOutput::BC7);
    const auto expectedColorSpace = supportsSrgb ? inputs.ColorSpace : TextureColorSpace::Linear;
    return texture.GetFormat() == expected[static_cast<size_t>(output)] &&
           texture.GetColorSpace() == expectedColorSpace &&
           texture.GetMipmapLevels() == ComputeTextureCookMipCount(
               texture.GetWidth(), texture.GetHeight(), inputs.Settings);
}

// A normal-variance companion (HasNormalVarianceCompanion): single-channel BC4, linear.
bool ValidVarianceCompanion(std::span<const uint8> bytes)
{
    TextureAsset texture(GUID::Null(), "cooked-variance-validation.ktx2");
    return !bytes.empty() && texture.LoadFromData(bytes) && texture.GetWidth() && texture.GetHeight() &&
           texture.GetFormat() == TextureFormat::BC4 && texture.GetColorSpace() == TextureColorSpace::Linear;
}

// The artifact at `file`, and its companion beside it when `withCompanion`; both valid or neither read.
bool ReadArtifactPair(const fs::path& file, bool withCompanion, TextureCookOutput output,
                      const TextureCookInputs& inputs, bool hdr, ByteBuffer& cooked, ByteBuffer& companion)
{
    if (!ReadFileBytesShared(file, cooked) || !ValidArtifact(cooked, output, inputs, hdr))
        return false;
    companion = ByteBuffer();
    return !withCompanion ||
           (ReadFileBytesShared(TextureCookVarianceCompanionPath(file), companion) && ValidVarianceCompanion(companion));
}

bool PublishArtifact(const fs::path& destination, std::span<const uint8> bytes, std::string& error)
{
    static std::atomic<uint64> sequence{0};
    std::error_code directoryError;
    fs::create_directories(destination.parent_path(), directoryError);
    if (directoryError)
    {
        error = "Could not create the cooked texture folder " + PathToUtf8(destination.parent_path()) + ": " +
                directoryError.message();
        return false;
    }
    fs::path temporary = destination;
    temporary += ".tmp." + std::to_string(sequence.fetch_add(1));
    struct Cleanup
    {
        fs::path Path;
        ~Cleanup() { std::error_code ec; fs::remove(Path, ec); }
    } cleanup{temporary};
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream || !stream.write(reinterpret_cast<const char*>(bytes.data()), bytes.size()))
        {
            error = "Could not write cooked texture: " + PathToUtf8(temporary);
            return false;
        }
        stream.close();
        if (stream.fail())
        {
            error = "Could not finish cooked texture: " + PathToUtf8(temporary);
            return false;
        }
    }
    if (!FileSystem::PublishFile(temporary, destination))
    {
        error = "Could not publish cooked texture: " + PathToUtf8(destination);
        return false;
    }
    return true;
}

// The textures a packaged scene or prefab names as a terrain heightmap. TerrainService reads
// their 16-bit source by path, so these sources ship. The field follows an entity section ('.')
// or a prefab override's address ('/'). The edges are the ones the collection read from each file, so the
// result does not depend on the derived cache. Returns false, with `error` naming the file, for a scene or
// prefab entry that has no edge record.
bool CollectTerrainHeightmapTextures(const AssetManifest& manifest, FlatSet<GUID>& heightmaps, std::string& error)
{
    const std::string_view field = Scene::kTerrainHeightmapSceneField;
    for (const auto& entry : manifest.entries)
    {
        if (entry.type != AssetType::Scene && entry.type != AssetType::Prefab)
            continue;
        if (!entry.dependencyEdges)
        {
            error = PathToUtf8(entry.sourcePath) +
                    ": the build has no record of the assets that this scene or prefab uses, so it cannot tell "
                    "which terrain heightmap sources to ship. A build step that adds a scene or prefab to the "
                    "build's assets must set the entry's dependencyEdges from AssetRegistry::RefreshDependencyEdges.";
            return false;
        }
        for (const DepEdge& edge : *entry.dependencyEdges)
        {
            const std::string_view locator = edge.FieldLocator;
            if (edge.Target.IsNull() || locator.size() <= field.size() || !EndsWithIgnoreCase(locator, field))
                continue;
            const char separator = locator[locator.size() - field.size() - 1];
            if (separator == '.' || separator == '/')
                heightmaps.Insert(edge.Target);
        }
    }
    return true;
}

// The companion first, so a published parent always has its companion beside it.
bool PublishArtifactPair(const fs::path& destination, std::span<const uint8> cooked, std::span<const uint8> companion,
                         std::string& error)
{
    return (companion.empty() || PublishArtifact(TextureCookVarianceCompanionPath(destination), companion, error)) &&
           PublishArtifact(destination, cooked, error);
}

// One usage for every slot that binds a texture, one bit per usage. An unknown slot may read the
// texture any way, so it stays Auto (uncompressed); otherwise the slots widen to one usage
// (WidenTextureCookUsage), and a pair no single cook serves stays Auto too.
TextureCookUsage WidenBoundUsages(unsigned boundUsages)
{
    if (boundUsages & (1u << static_cast<unsigned>(TextureCookUsage::Auto)))
        return TextureCookUsage::Auto;
    std::optional<TextureCookUsage> usage = TextureCookUsage::Auto;
    for (const auto candidate : {TextureCookUsage::Color, TextureCookUsage::Normal, TextureCookUsage::Mask,
                                 TextureCookUsage::Packed})
        if (usage && (boundUsages & (1u << static_cast<unsigned>(candidate))))
            usage = WidenTextureCookUsage(*usage, candidate);
    return usage.value_or(TextureCookUsage::Auto);
}

// The slots that bind one texture: one bit per usage, and the lowest cutoff of the Mask materials
// that read it as opacity, so the result does not depend on the manifest order.
struct BoundTexture
{
    unsigned Usages = 0;
    std::optional<float> MaskCutoff;
};

// A texture in the manifest that a material map of a model in the manifest names: the slot it fills (empty for a
// map that fills none) and whether the load reads its source.
struct ModelTextureSlot
{
    GUID Texture;
    std::string Slot;
    bool ReadsSource = false;
};

// One row for each material map of a model in `manifest` that names a texture of `manifest`
// (FbxImport::ListTextureFileUses). The import reads each model file again.
std::vector<ModelTextureSlot> CollectModelTextureSlots(const AssetManifest& manifest, const AssetRegistry& registry)
{
    FlatSet<GUID> textures;
    for (const auto& entry : manifest.entries)
        if (entry.type == AssetType::Texture) textures.Insert(entry.guid);
    std::vector<ModelTextureSlot> rows;
    for (const auto& entry : manifest.entries)
    {
        if (entry.type != AssetType::Model) continue;
        for (auto& use : FbxImport::ListTextureFileUses(entry.sourcePath))
        {
            if (use.OutsideProject) continue; // The load does not read a file outside the project.
            const GUID guid = registry.ResolveGuid(registry.GetAssetGUID(use.Path));
            if (!guid.IsNull() && textures.Contains(guid))
                rows.push_back({guid, use.FillsSlot ? std::move(use.Map) : std::string{}, use.ReadsSource});
        }
    }
    return rows;
}
}

FlatMap<GUID, PackagedTextureBinding> CollectPackagedTextureBindings(
    const fs::path& contentRoot, const AssetManifest& manifest, const AssetManager& manager)
{
    FlatMap<GUID, BoundTexture> bindings;
    FlatMap<GUID, const AssetManifestEntry*> textures;
    for (const auto& entry : manifest.entries)
    {
        if (entry.type != AssetType::Texture || entry.guid.IsNull()) continue;
        const AssetManifestEntry*& first = textures.GetOrInsert(entry.guid);
        if (!first) first = &entry;
    }
    const auto findTexture = [&textures](const GUID& guid) -> const AssetManifestEntry* {
        const auto* const* found = textures.Find(guid);
        return found ? *found : nullptr;
    };
    for (const auto& entry : manifest.entries)
    {
        if (entry.type != AssetType::Material) continue;
        // Parse the copied bytes with authoring path context. MaterialX resolves
        // relative image paths here; a null load context keeps its parser from
        // registering assets in the caller's registry as a side effect.
        MaterialAsset material(entry.guid, entry.sourcePath);
        ByteBuffer bytes;
        bool loaded = false;
        if (ReadFileBytesShared(contentRoot / entry.outputPath, bytes))
        {
            AssetManager::ScopedThreadAssetManager readOnlyParse(nullptr);
            loaded = material.LoadFromData(bytes);
        }
        if (!loaded)
        {
            Logger::Log::Warning("Build: Cannot classify texture bindings from material '{}'", PathToUtf8(entry.outputPath));
            continue;
        }
        const std::optional<float> maskCutoff = material.GetDocument().MaskCutoff();
        for (const auto& [slot, reference] : material.GetDocument().textures)
        {
            if (reference.empty() || reference.starts_with("__embedded:")) continue;
            const auto& registry = manager.GetRegistry();
            const GUID parsed(reference);
            GUID guid = registry.ResolveGuid(parsed);
            auto* texture = guid.IsNull() ? nullptr : findTexture(guid);
            // V2 path refs and V3 stale-GUID path companions use the existing
            // source-aware resolver, without registering or rewriting assets.
            const auto path = material.GetDocument().texturePaths.find(slot);
            AssetMetadata metadata;
            const bool knownGuid = !guid.IsNull() && registry.TryGetAssetMetadata(guid, metadata) && !metadata.Path.empty();
            if (!texture && !knownGuid && (parsed.IsNull() || path != material.GetDocument().texturePaths.end()))
            {
                guid = registry.GetAssetGUID(manager.ResolveAssetPathFromReference(
                    parsed.IsNull() ? reference : path->second, entry.sourcePath));
                texture = guid.IsNull() ? nullptr : findTexture(guid);
            }
            if (!texture || texture->type != AssetType::Texture)
            {
                Logger::Log::Warning("Build: Unresolved texture binding '{}' in material '{}' slot '{}'", reference,
                                     PathToUtf8(entry.outputPath), slot);
                continue;
            }
            const StringId slotName = HashStringId(slot);
            BoundTexture& bound = bindings.GetOrInsert(guid);
            bound.Usages |= 1u << static_cast<unsigned>(TextureCookUsageForMaterialSlot(slotName));
            if (maskCutoff && IsOpacityTextureSlot(slotName))
                bound.MaskCutoff = std::min(bound.MaskCutoff.value_or(*maskCutoff), *maskCutoff);
        }
    }
    // A model's own material slots classify the texture files that its importer reads. A map
    // that fills no material slot (an FBX opacity map) adds no usage.
    for (const auto& row : CollectModelTextureSlots(manifest, manager.GetRegistry()))
    {
        if (!row.Slot.empty())
            bindings.GetOrInsert(row.Texture).Usages |=
                1u << static_cast<unsigned>(TextureCookUsageForMaterialSlot(HashStringId(row.Slot)));
    }
    FlatMap<GUID, PackagedTextureBinding> result;
    result.Reserve(bindings.Size());
    for (const auto& [guid, bound] : bindings)
        result.InsertOrAssign(guid, {WidenBoundUsages(bound.Usages), bound.MaskCutoff});
    return result;
}

namespace
{
// Reads one staged metadata value, as ResolveTextureCookInputs's reader does.
bool ReadStagedMetadata(const AssetDatabase::AssetRecord& record, const char* key, std::string& value)
{
    const auto found = record.kv.find(key);
    if (found == record.kv.end())
        return false;
    value = found->second;
    return true;
}

// Stores the Mask coverage default with the lowest cutoff of the stored default and the exported
// Mask materials; drops a stored default that no exported Mask material reads.
void StageMaskedTextureCoverage(const AssetManifestEntry& entry, const PackagedTextureBinding& binding,
                                AssetDatabase::AssetRecord& record)
{
    if (!binding.MaskCutoff)
    {
        const auto stored = record.kv.find(kTextureAlphaCoverageMetaKey);
        if (stored != record.kv.end() && stored->second == kTextureAlphaCoverageDefault)
        {
            record.kv.erase(stored);
            record.kv.erase(kTextureAlphaCutoffMetaKey);
        }
        return;
    }
    const std::optional<float> cutoff = MaskedTextureCoverageCutoff(
        LowerCaseExtension(entry.outputPath),
        [&record](const char* key, std::string& value) { return ReadStagedMetadata(record, key, value); },
        *binding.MaskCutoff);
    if (!cutoff)
        return;
    record.kv[kTextureAlphaCoverageMetaKey] = kTextureAlphaCoverageDefault;
    record.kv[kTextureAlphaCutoffMetaKey] = TextureAlphaCutoffMetaValue(*cutoff);
}
} // namespace

void StageTextureImportMetadata(const AssetRegistry& registry, const AssetManifestEntry& entry,
                                const PackagedTextureBinding& binding, AssetDatabase::AssetRecord& record)
{
    TextureCookUsage materialUsage = binding.Usage;
    std::string value;
    for (const auto& key : kRuntimeAssetMetadataKeys)
        if (key.Type == AssetType::Texture && registry.TryGetMetaValue(entry.sourcePath, key.Name, value))
            record.kv[key.Name] = value;
    // An authored usage wins over the slots' unless a slot needs it wider: the stored tag does
    // not record whether a person or a material bind wrote it, and a narrower cook drops channels
    // the slot reads.
    TextureCookUsage authored = TextureCookUsage::Auto;
    const auto existing = record.kv.find(kTextureUsageMetaKey);
    if (existing != record.kv.end() && ParseTextureCookUsageMeta(existing->second, authored))
        materialUsage = WidenTextureCookUsage(authored, materialUsage).value_or(authored);
    if (materialUsage != TextureCookUsage::Auto)
        record.kv[kTextureUsageMetaKey] = TextureCookUsageMetaValue(materialUsage);
    TextureColorSpace authoredColor;
    const auto color = record.kv.find(kTextureColorSpaceMetaKey);
    const bool explicitColor = color != record.kv.end() && ParseTextureColorSpaceMeta(color->second, authoredColor);
    if (!explicitColor && IsLinearTextureUsage(materialUsage))
        record.kv[kTextureColorSpaceMetaKey] = TextureColorSpaceMetaValue(TextureColorSpace::Linear);
    // The coverage default follows the editor's rule: only where the source infers import settings.
    if (registry.GetDerivedArtifactPolicy(entry.guid).InfersTextureImportSettings)
        StageMaskedTextureCoverage(entry, binding, record);
}

bool StagePackagedTextureCooks(const fs::path& contentRoot,
                              const AssetManifest& manifest,
                              const AssetRegistry& sourceRegistry,
                              TextureCookWorkers* encodeWorkers,
                              JobSystem::WorkStealingThreadPool* manifestParsePool,
                              const std::function<bool()>& cancelRequested,
                              TexturePackageCookStats& stats,
                              std::string& error)
{
    stats = {};
    error.clear();
    const auto cancelled = [&] { return cancelRequested && cancelRequested(); };
    FlatMap<fs::path, std::unique_ptr<AssetDatabase::AssetStore_TextJsonl>> stores;
    FlatSet<std::string> staged;
    std::vector<fs::path> replacedSources;
    FlatSet<GUID> terrainHeightmaps;
    if (!CollectTerrainHeightmapTextures(manifest, terrainHeightmaps, error))
        return false;
    // An FBX model loads its textures as payloads. The sources of the files it decodes (alpha merge inputs) and of
    // the files it finds only by a directory search, which reads the disk, ship beside the payload.
    FlatSet<GUID> modelReadSources;
    for (const auto& row : CollectModelTextureSlots(manifest, sourceRegistry))
        if (row.ReadsSource) modelReadSources.Insert(row.Texture);
    try
    {
        for (const auto& entry : manifest.entries)
        {
            if (cancelled()) { error = kTextureCookCancelledError; return false; }
            const std::string extension = LowerCaseExtension(entry.outputPath);
            if (!IsTextureCookSourceExtension(extension))
                continue; // DDS/KTX/SVG retain their existing native loading paths.
            if (entry.type != AssetType::Texture || entry.guid.IsNull())
            {
                ++stats.SkippedTextures;
                Logger::Log::Warning("Build: Texture '{}' has no registered texture identity; shipping raw pixels without a prebuilt cook",
                                     PathToUtf8(entry.outputPath));
                continue;
            }

            const bool package = !entry.sourceAlias.empty() &&
                entry.sourceAlias != kAssetSourceAliasProject && entry.sourceAlias != kAssetSourceAliasEditor;
            const fs::path mountRoot = package ? contentRoot / "Packages" / entry.sourceAlias : contentRoot;
            const fs::path assetRoot = mountRoot / "Assets";
            auto& store = stores.GetOrInsert(mountRoot);
            if (!store)
            {
                store = std::make_unique<AssetDatabase::AssetStore_TextJsonl>(manifestParsePool);
                if (!store->LoadFromFile(assetRoot / ".assetmanifest", &error))
                    return false;
            }
            AssetDatabase::AssetRecord record;
            if (!store->TryGetAsset(entry.guid, record))
            {
                error = "Texture missing from staged asset manifest: " + PathToUtf8(entry.outputPath);
                return false;
            }
            const fs::path source = (assetRoot / record.path).lexically_normal();
            if (source != (contentRoot / entry.outputPath).lexically_normal())
            {
                error = "Texture manifest path disagrees with staged asset: " + PathToUtf8(entry.outputPath);
                return false;
            }
            TextureCookInputs inputs;
            if (!ResolveTextureCookInputs(extension,
                [&record](const char* key, std::string& value) {
                    const auto found = record.kv.find(key);
                    if (found == record.kv.end()) return false;
                    value = found->second;
                    return true;
                }, inputs, error))
            {
                error = "Invalid texture import policy for '" + PathToUtf8(entry.outputPath) + "': " + error;
                return false;
            }
            // No material binds an unclassified texture, so a reader can open its source by path
            // rather than through TextureAsset. Its source ships beside the payload.
            const bool unclassified = inputs.Settings.Usage == TextureCookUsage::Auto &&
                inputs.Settings.Compression == TextureCookCompression::Auto && extension != ".hdr";
            if (unclassified)
            {
                ++stats.UnclassifiedTextures;
                Logger::Log::Warning("Build: Texture '{}' has unresolved or conflicting material usage; Auto keeps uncompressed pixels. Set per-texture Usage or Compression to override",
                                     PathToUtf8(entry.outputPath));
            }
            const bool hdr = extension == ".hdr";
            // One form per texture: every target this export serves samples BC (Windows,
            // Linux, macOS, Steam Deck; the web target exports through WebExportRunner), so
            // the texture's settings alone choose it, and uncompressed pixels ship only for
            // Compression None, an unclassified texture, or a host without the encoder.
            const auto output = ResolveTextureCookOutput(inputs.Settings, hdr, /*deviceSupportsBC=*/true,
                                                         IsTextureCookEncoderAvailable());
            if (!NeedsTextureCook(inputs, output))
                continue;
            ByteBuffer sourceBytes;
            if (!ReadFileBytesShared(source, sourceBytes) || sourceBytes.Size() == 0)
            {
                error = "Could not read staged texture: " + PathToUtf8(source);
                return false;
            }
            const uint64 sourceHash = ComputeTextureCookSourceHash(sourceBytes.Data(), sourceBytes.Size());
            ++stats.Textures;
            if (cancelled()) { error = kTextureCookCancelledError; return false; }
            const auto filename = TextureCookArtifactName(entry.guid, sourceHash, inputs, output);
            record.kv[kTexturePackagedMetaKey] = filename;
            // The artifact publishes into the staged mount's own Tex/, which is where the
            // packaged game's read-only mount of that content looks (its cache root defaults
            // to the content itself). The source mount's derived cache (TryGetCacheRoot: the
            // project's .Cache, or the host's Packages/<alias> cache for a git or engine
            // package) is where the editor's own cooks land under the same name: the bake
            // reuses an artifact found there and publishes one it encoded there, so neither
            // side encodes a texture the other already has. A mount the editor does not cook
            // into (a mounted package) is only read. Creation permission must not choose a path.
            const auto destination = mountRoot / AssetDatabase::kTextureCacheDirectoryName / filename;
            if (staged.Insert(PathToUtf8(destination)))
            {
                const auto cacheRoot = sourceRegistry.TryGetCacheRoot(entry.guid);
                const bool sourceCooks = cacheRoot && sourceRegistry.GetDerivedArtifactPolicy(entry.guid).CooksOnMiss;
                const auto sourceCacheFile = cacheRoot
                    ? *cacheRoot / AssetDatabase::kTextureCacheDirectoryName / filename : fs::path{};
                // A normal map's variance companion travels with it (TextureAsset::LoadPackagedTexture).
                const bool withCompanion = HasNormalVarianceCompanion(inputs, output);
                ByteBuffer cooked;
                ByteBuffer companion;
                bool inSourceCache = false;
                bool reused = ReadArtifactPair(destination, withCompanion, output, inputs, hdr, cooked, companion);
                if (!reused && cacheRoot)
                    reused = inSourceCache =
                        ReadArtifactPair(sourceCacheFile, withCompanion, output, inputs, hdr, cooked, companion);
                if (!reused)
                {
                    Logger::Log::Info("Build: Baking texture '{}' ({})", PathToUtf8(entry.outputPath), filename);
                    std::vector<uint8> encoded;
                    std::vector<uint8> encodedCompanion;
                    if (!CookTexture(sourceBytes.Data(), sourceBytes.Size(), PathToUtf8(source), extension,
                                     inputs, output, encoded, error, cancelRequested,
                                     encodeWorkers, &encodedCompanion))
                    {
                        if (error != kTextureCookCancelledError)
                            error = "Texture bake failed for '" + PathToUtf8(entry.outputPath) + "': " + error;
                        return false;
                    }
                    cooked = ByteBuffer::CopyOf(encoded);
                    companion = ByteBuffer::CopyOf(encodedCompanion);
                    if (!ValidArtifact(cooked, output, inputs, hdr) ||
                        (withCompanion && !ValidVarianceCompanion(companion)))
                    {
                        error = "Cooked texture failed validation: " + PathToUtf8(entry.outputPath);
                        return false;
                    }
                }
                if (cancelled()) { error = kTextureCookCancelledError; return false; }
                if (!PublishArtifactPair(destination, cooked, companion, error))
                    return false;
                std::string cacheError;
                if (sourceCooks && !inSourceCache)
                {
                    // The editor removes superseded artifacts only when it cooks, and one that
                    // adopts this artifact does not cook.
                    if (PublishArtifactPair(sourceCacheFile, cooked, companion, cacheError))
                        RemoveSupersededTextureCookArtifacts(sourceCacheFile, entry.guid, output);
                    else
                        Logger::Log::Warning("Build: {}; the editor cooks '{}' again on its next load",
                                             cacheError, PathToUtf8(entry.outputPath));
                }
                ++stats.Artifacts;
                stats.ReusedArtifacts += reused ? 1 : 0;
                stats.Bytes += cooked.Size() + companion.Size();
            }
            if (!store->UpsertAsset(record, &error))
                return false;
            if (!unclassified && !terrainHeightmaps.Contains(entry.guid) && !modelReadSources.Contains(entry.guid))
                replacedSources.push_back(source);
        }
        if (cancelled()) { error = kTextureCookCancelledError; return false; }
        for (const auto& [mountRoot, store] : stores)
            if (!store->SaveToFile(mountRoot / "Assets" / ".assetmanifest", &error))
                return false;
        for (const auto& source : replacedSources)
            fs::remove(source);
        return true;
    }
    catch (const fs::filesystem_error& e)
    {
        error = "Texture package staging failed: " + std::string(e.what());
        return false;
    }
}
} // namespace GameEngine
