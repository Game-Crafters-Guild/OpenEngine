#include "Engine/Build/TexturePackageCook.h"

#include "FileSystem/SharedFileRead.h"
#include "AssetDatabase/AssetDatabasePaths.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Assets/ModelAssetLoadFbx.h"
#include "Assets/Parsers/ParserExtractionHelpers.h"
#include "Assets/PackagedTexturePayload.h"
#include "Assets/TextureAlphaFacts.h"
#include "Assets/Textures/EmbeddedTextureUses.h"
#include "Assets/Textures/TextureMimeType.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "TerrainECS/Scene/TerrainSceneSchemas.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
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
    std::error_code directoryError;
    fs::create_directories(FileSystem::ExtendedLengthPath(destination.parent_path()), directoryError);
    if (directoryError)
    {
        error = "Could not create the cooked texture folder " + PathToUtf8(destination.parent_path()) + ": " +
                FileSystem::SystemReason(directoryError) + ". Make the folder above it writable";
        return false;
    }
    if (!FileSystem::ReplaceFileContents(destination, {reinterpret_cast<const char*>(bytes.data()), bytes.size()}))
    {
        error = "Could not write cooked texture " + PathToUtf8(destination) +
                ". Make sure that its folder is writable and that the disk has free space; the log names the system's "
                "reason";
        return false;
    }
    return true;
}

// The textures a packaged scene or prefab names as a terrain heightmap. TerrainService reads
// their 16-bit source by path, so these sources ship. The edges are the ones the collection read from each
// file, so the result does not depend on the derived cache. Returns false, with `error` naming the file, for
// a scene or prefab entry that has no edge record.
bool CollectTerrainHeightmapTextures(const AssetManifest& manifest, FlatSet<GUID>& heightmaps, std::string& error)
{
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
            if (!edge.Target.IsNull()
                && Scene::LocatesSceneField(edge.FieldLocator, Scene::kTerrainHeightmapSceneField))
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

// The slots that bind one texture: one bit per usage, the lowest cutoff of the Mask materials
// that read it as opacity, and whether a surface declares one of the slots `linear`. None depends
// on the manifest order.
struct BoundTexture
{
    unsigned Usages = 0;
    std::optional<float> MaskCutoff;
    bool LinearData = false;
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

// The GUID that the manifest entry has of a texture that a document (a Particle Sheet, a render graph) names; null
// when the registry has none. A reference is read as the dependency parsers read it: a GUID, or a project path in
// either slash form. Registers nothing.
GUID DocumentTextureGuid(const AssetManager& manager, const std::string& reference)
{
    const AssetRegistry& registry = manager.GetRegistry();
    if (reference.empty())
        return GUID::Null();
    if (ParserExtraction::LooksLikeGuid(reference))
        return registry.ResolveGuid(GUID(reference));
    const std::optional<fs::path> path = PathFromUtf8IfValid(ParserExtraction::NormalizeAuthoredPath(reference));
    return path ? registry.ResolveGuid(registry.GetAssetGUID(manager.ResolveAssetPath(*path))) : GUID::Null();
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
    // The shader roots a material registration resolves its surface from.
    Rendering::MaterialBuildContext surfaceRoots;
    FillMaterialSourceRoots(manager, surfaceRoots);
    for (const auto& entry : manifest.entries)
    {
        if (entry.type != AssetType::Material) continue;
        // Parse the copied bytes with authoring path context. MaterialX resolves
        // relative image paths here; a null load context keeps its parser from
        // registering assets in the caller's registry as a side effect. The registry still gives the root of the
        // material's source, so an image that it names by "../" inside the source is found.
        MaterialAsset material(entry.guid, entry.sourcePath);
        material.SetSourceRoot(manager.GetRegistry().GetSourceRootOf(entry.sourcePath));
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
        const std::optional<Rendering::TextureSlotResolution> surfaceSlots =
            Rendering::ShaderComposer::ResolveTextureSlotsOfSurface(material.GetDocument().surfaceShader,
                                                                    entry.sourcePath.parent_path(), surfaceRoots);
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
                const std::optional<fs::path> authored =
                    PathFromUtf8IfValid(parsed.IsNull() ? reference : path->second);
                guid = authored ? registry.ResolveGuid(registry.GetAssetGUID(
                                      manager.ResolveAssetPathFromReference(*authored, entry.sourcePath)))
                                : GUID::Null();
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
            bound.LinearData = bound.LinearData || (surfaceSlots && surfaceSlots->DeclaresLinearData(slot));
            if (maskCutoff && IsOpacityTextureSlot(slotName))
                bound.MaskCutoff = std::min(bound.MaskCutoff.value_or(*maskCutoff), *maskCutoff);
        }
    }
    // A Particle Sheet's light maps hold data: the particle surface declares both of their slots `linear`.
    for (const auto& entry : manifest.entries)
    {
        if (entry.type != AssetType::ParticleSheet) continue;
        String text;
        Particles::ParticleSheetDocument sheet;
        std::string error;
        if (!ReadFileTextShared(contentRoot / entry.outputPath, text) ||
            !Particles::ParseParticleSheet(text, sheet, error))
        {
            Logger::Log::Warning("Build: Cannot classify the light maps of Particle Sheet '{}': {}",
                                 PathToUtf8(entry.outputPath), error);
            continue;
        }
        for (const std::string& reference : {sheet.Imported.LightMapA, sheet.Imported.LightMapB})
        {
            const GUID guid = DocumentTextureGuid(manager, reference);
            if (!guid.IsNull() && findTexture(guid))
                bindings.GetOrInsert(guid).LinearData = true;
        }
    }
    // A FullscreenShader or TemporalFullscreenShader pass of a render graph samples the textures of its
    // "assetTextures" as color (FullscreenShaderNode). No other pass type reads "assetTextures".
    for (const auto& entry : manifest.entries)
    {
        if (entry.type != AssetType::RenderPipeline) continue;
        String text;
        const nlohmann::json graph = ReadFileTextShared(contentRoot / entry.outputPath, text)
            ? nlohmann::json::parse(text, nullptr, false) : nlohmann::json();
        const auto passes = graph.is_object() ? graph.find("passes") : graph.end();
        if (passes == graph.end() || !passes->is_array())
        {
            Logger::Log::Warning("Build: Cannot classify the asset textures of render graph '{}'",
                                 PathToUtf8(entry.outputPath));
            continue;
        }
        for (const auto& pass : *passes)
        {
            if (!pass.is_object()) continue;
            const auto type = pass.find("type");
            if (type == pass.end() || !type->is_string() ||
                (*type != "FullscreenShader" && *type != "TemporalFullscreenShader"))
                continue;
            const auto assetTextures = pass.find("assetTextures");
            if (assetTextures == pass.end() || !assetTextures->is_object()) continue;
            for (const auto& reference : *assetTextures)
            {
                if (!reference.is_string()) continue;
                const GUID guid = DocumentTextureGuid(manager, reference.get<std::string>());
                if (!guid.IsNull() && findTexture(guid))
                    bindings.GetOrInsert(guid).Usages |= 1u << static_cast<unsigned>(TextureCookUsage::Color);
            }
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
        result.InsertOrAssign(guid, {WidenBoundUsages(bound.Usages), bound.MaskCutoff, bound.LinearData});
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
    // A surface's `linear` declaration wins over an explicit value, as the editor's bind does.
    if (binding.LinearData || (!explicitColor && IsLinearTextureUsage(materialUsage)))
        record.kv[kTextureColorSpaceMetaKey] = TextureColorSpaceMetaValue(TextureColorSpace::Linear);
    // The coverage default follows the editor's rule: only where the source infers import settings.
    if (registry.GetDerivedArtifactPolicy(registry.ResolveRecordGuid(entry.guid)).InfersTextureImportSettings)
        StageMaskedTextureCoverage(entry, binding, record);
}

namespace
{
// The staged mount of `entry`: a package's folder in the content root, or the content root itself.
fs::path StagedMountRoot(const fs::path& contentRoot, const AssetManifestEntry& entry)
{
    const bool package = !entry.sourceAlias.empty() && entry.sourceAlias != kAssetSourceAliasProject &&
                         entry.sourceAlias != kAssetSourceAliasEditor;
    return package ? contentRoot / "Packages" / entry.sourceAlias : contentRoot;
}

using StagedMountStores = FlatMap<fs::path, std::unique_ptr<AssetDatabase::AssetStore_TextJsonl>>;

// The staged manifest of the mount at `mountRoot`, loaded on first use. Null when it does not load.
AssetDatabase::AssetStore_TextJsonl* StagedMountStore(const fs::path& mountRoot, StagedMountStores& stores,
                                                      JobSystem::WorkStealingThreadPool* manifestParsePool,
                                                      std::string& error)
{
    auto& store = stores.GetOrInsert(mountRoot);
    if (!store)
    {
        store = std::make_unique<AssetDatabase::AssetStore_TextJsonl>(manifestParsePool);
        if (!store->LoadFromFile(mountRoot / "Assets" / ".assetmanifest", &error))
            return nullptr;
    }
    return store.get();
}

// One payload that the export ships, and where the editor's own cooks of it land.
struct PackagedPayload
{
    // The payload in the staged mount's own Tex/, which is where the packaged game's read-only
    // mount of that content looks (its cache root defaults to the content itself).
    fs::path Destination;
    // The GUID in the payload's name, and the asset whose derived cache holds the editor's cooks under that
    // name. The bake reuses an artifact found there and publishes one it encodes there; a mounted package's
    // cache is only read. Creation permission must not choose a path.
    GUID ArtifactGuid;
    GUID CacheOwner;
    TextureCookInputs Inputs;
    TextureCookOutput Output = TextureCookOutput::Uncompressed;
    bool Hdr = false;
    // Names the source in messages and in the cook's warnings.
    std::string SourceName;
};

// Ships `payload`: reused from the staging tree or the source mount's derived cache when a valid
// pair is there under the same name, else cooked from `sourceBytes` (encoded as `extension`).
bool StagePackagedPayload(const PackagedPayload& payload, std::span<const uint8> sourceBytes,
                          const std::string& extension, const AssetRegistry& sourceRegistry,
                          TextureCookWorkers* encodeWorkers, const std::function<bool()>& cancelRequested,
                          TexturePackageCookStats& stats, std::string& error)
{
    const auto cacheRoot = sourceRegistry.TryGetCacheRoot(payload.CacheOwner);
    const bool sourceCooks = cacheRoot && sourceRegistry.GetDerivedArtifactPolicy(payload.CacheOwner).CooksOnMiss;
    const fs::path sourceCacheFile =
        cacheRoot ? *cacheRoot / AssetDatabase::kTextureCacheDirectoryName / payload.Destination.filename() : fs::path{};
    // A normal map's variance companion travels with it (TextureAsset::LoadPackagedTexture).
    const bool withCompanion = HasNormalVarianceCompanion(payload.Inputs, payload.Output);
    ByteBuffer cooked;
    ByteBuffer companion;
    bool inSourceCache = false;
    bool reused = ReadArtifactPair(payload.Destination, withCompanion, payload.Output, payload.Inputs, payload.Hdr,
                                   cooked, companion);
    if (!reused && cacheRoot)
        reused = inSourceCache = ReadArtifactPair(sourceCacheFile, withCompanion, payload.Output, payload.Inputs,
                                                  payload.Hdr, cooked, companion);
    if (!reused)
    {
        Logger::Log::Info("Build: Baking texture '{}' ({})", payload.SourceName,
                          PathToUtf8(payload.Destination.filename()));
        std::vector<uint8> encoded;
        std::vector<uint8> encodedCompanion;
        if (!CookTexture(sourceBytes.data(), sourceBytes.size(), payload.SourceName, extension, payload.Inputs,
                         payload.Output, encoded, error, cancelRequested, encodeWorkers, &encodedCompanion))
        {
            if (error != kTextureCookCancelledError)
                error = "Texture bake failed for '" + payload.SourceName + "': " + error;
            return false;
        }
        cooked = ByteBuffer::CopyOf(encoded);
        companion = ByteBuffer::CopyOf(encodedCompanion);
        if (!ValidArtifact(cooked, payload.Output, payload.Inputs, payload.Hdr) ||
            (withCompanion && !ValidVarianceCompanion(companion)))
        {
            error = "Cooked texture failed validation: " + payload.SourceName;
            return false;
        }
    }
    if (cancelRequested && cancelRequested())
    {
        error = kTextureCookCancelledError;
        return false;
    }
    if (!PublishArtifactPair(payload.Destination, cooked, companion, error))
        return false;
    std::string cacheError;
    if (sourceCooks && !inSourceCache)
    {
        // The editor removes superseded artifacts only when it cooks, and one that
        // adopts this artifact does not cook.
        if (PublishArtifactPair(sourceCacheFile, cooked, companion, cacheError))
            RemoveSupersededTextureCookArtifacts(sourceCacheFile, payload.ArtifactGuid, payload.Output);
        else
            Logger::Log::Warning("Build: {}; the editor cooks '{}' again on its next load", cacheError,
                                 payload.SourceName);
    }
    ++stats.Artifacts;
    stats.ReusedArtifacts += reused ? 1 : 0;
    stats.Bytes += cooked.Size() + companion.Size();
    return true;
}

// The uses that the converted materials of `model` give each of its embedded images, by the rule
// that the editor's material binds apply (TextureService::WidenEmbeddedImageUse). An image that no
// material binds has no use.
std::vector<EmbeddedImageUses> CollectEmbeddedTextureUses(const GUID& modelGuid, const ModelAsset& model)
{
    const Vector<EmbeddedImage>& images = model.GetEmbeddedImages();
    std::vector<EmbeddedImageUses> collected(images.size());
    for (const auto& converted : Engine::Renderer::ModelMaterialBridge::ConvertAll(modelGuid, model.GetMaterials()))
    {
        const MaterialDocument& document = converted.document;
        for (const auto& [slot, reference] : document.textures)
        {
            const std::optional<uint32> index = EmbeddedImageIndex(reference);
            if (!index || *index >= images.size() || images[*index].Data.Size() == 0)
                continue;
            const StringId slotName = HashStringId(slot);
            const size_t image = *index;
            const bool linearData = IsLinearTextureSlot(slotName);
            std::optional<EmbeddedTextureUses>& uses =
                collected[image][static_cast<size_t>(EmbeddedTextureClassOfSlot(slotName, linearData))];
            if (!uses)
                uses.emplace();
            AddEmbeddedTextureUse(*uses, slotName, linearData, document.MaskCutoff(),
                                  std::string(TextureExtensionFromMime(images[image].MimeType)));
        }
    }
    return collected;
}

// Ships the payload of the embedded `image` of the model `modelGuid` for the slots of `uses`, named as the
// editor's cook names it. `sourceName` names the image in messages.
bool StageEmbeddedImage(const fs::path& mountRoot, const GUID& modelGuid, const EmbeddedImage& image,
                        const EmbeddedTextureUses& uses, const std::string& sourceName,
                        const AssetRegistry& sourceRegistry, FlatSet<std::string>& staged,
                        TextureCookWorkers* encodeWorkers, const std::function<bool()>& cancelRequested,
                        TexturePackageCookStats& stats, std::string& error)
{
    const std::string extension(TextureExtensionFromMime(image.MimeType));
    PackagedPayload payload;
    payload.SourceName = sourceName;
    if (!ResolveEmbeddedTextureCookInputs(uses, extension, payload.Inputs, error))
    {
        error = "Invalid texture import policy for '" + sourceName + "': " + error;
        return false;
    }
    payload.Hdr = extension == ".hdr";
    // Every target this export serves samples BC, as for a texture file.
    payload.Output = ResolveTextureCookOutput(payload.Inputs.Settings, payload.Hdr, /*deviceSupportsBC=*/true,
                                              IsTextureCookEncoderAvailable());
    if (!NeedsTextureCook(payload.Inputs, payload.Output))
        return true;
    payload.ArtifactGuid = EmbeddedTextureKey(image.ContentHash, image.Data.Size(), uses);
    // The editor cooks into the cache of the model's record, whose GUID a rename in this session keeps.
    payload.CacheOwner = sourceRegistry.ResolveRecordGuid(modelGuid);
    payload.Destination = mountRoot / AssetDatabase::kTextureCacheDirectoryName /
                          TextureCookArtifactName(payload.ArtifactGuid, image.ContentHash, payload.Inputs,
                                                  payload.Output);
    ++stats.Textures;
    return !staged.Insert(PathToUtf8(payload.Destination)) ||
           StagePackagedPayload(payload, image.Data, extension, sourceRegistry, encodeWorkers, cancelRequested, stats,
                                error);
}

// Ships the cooked form of each embedded image of the model `entry` that a material of the model
// binds, named as the editor's cook names it, and records the images' uses in the model's staged
// record, where the Player reads them (TextureService::RecordedEmbeddedImageUses).
bool StageModelEmbeddedTextures(const fs::path& mountRoot, const AssetManifestEntry& entry,
                                AssetDatabase::AssetStore_TextJsonl& store, const AssetRegistry& sourceRegistry,
                                FlatSet<std::string>& staged, TextureCookWorkers* encodeWorkers,
                                const std::function<bool()>& cancelRequested, TexturePackageCookStats& stats,
                                std::string& error)
{
    // The source, as the editor loads it: its import settings decide which images the file yields.
    ModelAsset model(entry.guid, entry.sourcePath);
    if (!model.Load())
    {
        Logger::Log::Warning("Build: Model '{}' does not load, so the package has no cooked textures for its images",
                             PathToUtf8(entry.outputPath));
        return true;
    }
    const Vector<EmbeddedImage>& images = model.GetEmbeddedImages();
    const std::vector<EmbeddedImageUses> imageUses = CollectEmbeddedTextureUses(entry.guid, model);
    bool bindsAnImage = false;
    for (size_t index = 0; index < images.size(); ++index)
    {
        for (const std::optional<EmbeddedTextureUses>& uses : imageUses[index])
        {
            if (!uses)
                continue;
            bindsAnImage = true;
            const std::string name = PathToUtf8(entry.outputPath) + " image " + std::to_string(index);
            if (!StageEmbeddedImage(mountRoot, entry.guid, images[index], *uses, name, sourceRegistry, staged,
                                    encodeWorkers, cancelRequested, stats, error))
                return false;
        }
    }
    if (!bindsAnImage)
        return true;
    AssetDatabase::AssetRecord record;
    if (!store.TryGetAsset(entry.guid, record))
    {
        error = "Model missing from staged asset manifest: " + PathToUtf8(entry.outputPath);
        return false;
    }
    record.kv[kModelEmbeddedTextureUsesMetaKey] = FormatModelEmbeddedTextureUses(imageUses);
    return store.UpsertAsset(record, &error);
}
} // namespace

bool StagePackagedTextureCooks(const fs::path& contentRoot,
                              const AssetManifest& manifest,
                              const AssetRegistry& sourceRegistry,
                              TextureCookWorkers* encodeWorkers,
                              JobSystem::WorkStealingThreadPool* manifestParsePool,
                              const std::function<bool()>& cancelRequested,
                              TexturePackageCookStats& stats,
                              std::vector<fs::path>& replacedSources,
                              std::string& error)
{
    stats = {};
    replacedSources.clear();
    error.clear();
    const auto cancelled = [&] { return cancelRequested && cancelRequested(); };
    StagedMountStores stores;
    FlatSet<std::string> staged;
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
            if (entry.type == AssetType::Model && !entry.guid.IsNull())
            {
                const fs::path mountRoot = StagedMountRoot(contentRoot, entry);
                AssetDatabase::AssetStore_TextJsonl* store =
                    StagedMountStore(mountRoot, stores, manifestParsePool, error);
                if (!store || !StageModelEmbeddedTextures(mountRoot, entry, *store, sourceRegistry, staged,
                                                          encodeWorkers, cancelRequested, stats, error))
                    return false;
                continue;
            }
            const std::string extension = LowerCaseExtension(entry.outputPath);
            if (!IsTextureCookSourceExtension(extension))
                continue; // KTX and SVG use their native loading paths.
            if (entry.type != AssetType::Texture || entry.guid.IsNull())
            {
                ++stats.SkippedTextures;
                Logger::Log::Warning("Build: Texture '{}' has no registered texture identity; shipping raw pixels without a prebuilt cook",
                                     PathToUtf8(entry.outputPath));
                continue;
            }

            const fs::path mountRoot = StagedMountRoot(contentRoot, entry);
            const fs::path assetRoot = mountRoot / "Assets";
            AssetDatabase::AssetStore_TextJsonl* store = StagedMountStore(mountRoot, stores, manifestParsePool, error);
            if (!store)
                return false;
            AssetDatabase::AssetRecord record;
            if (!store->TryGetAsset(entry.guid, record))
            {
                error = "Texture missing from staged asset manifest: " + PathToUtf8(entry.outputPath);
                return false;
            }
            const fs::path source = (assetRoot / PathFromUtf8(record.path)).lexically_normal();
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
            // No material or render graph binds an unclassified texture, so a reader can open its source by
            // path rather than through TextureAsset. Its source ships beside the payload.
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
            // The editor cooks under the GUID of the asset's record, which a rename in this session keeps.
            const GUID recordGuid = sourceRegistry.ResolveRecordGuid(entry.guid);
            // The Mask demotion reads the source's alpha from the record, as the export removes most sources.
            if (auto alpha = TextureAlphaMetaValue(sourceBytes.Data(), sourceBytes.Size(), extension))
                record.kv[kTexturePackagedAlphaMetaKey] = std::move(*alpha);
            else
                record.kv.erase(kTexturePackagedAlphaMetaKey);
            PackagedPayload payload;
            payload.SourceName = PathToUtf8(entry.outputPath);
            payload.ArtifactGuid = recordGuid;
            payload.CacheOwner = recordGuid;
            payload.Inputs = inputs;
            payload.Output = output;
            payload.Hdr = hdr;
            const auto filename = TextureCookArtifactName(recordGuid, sourceHash, inputs, output);
            record.kv[kTexturePackagedMetaKey] = filename;
            payload.Destination = mountRoot / AssetDatabase::kTextureCacheDirectoryName / filename;
            if (staged.Insert(PathToUtf8(payload.Destination)) &&
                !StagePackagedPayload(payload, sourceBytes, extension, sourceRegistry, encodeWorkers,
                                      cancelRequested, stats, error))
                return false;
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
        {
            fs::path extended;
            std::error_code removeError;
            if (!fs::remove(FileSystem::SystemPathOf(source, extended), removeError) && removeError)
            {
                error = "Could not remove the staged texture source " + PathToUtf8(source) + ": " +
                        FileSystem::SystemReason(removeError) + ". Close programs that use the file, then export again";
                return false;
            }
        }
        return true;
    }
    catch (const fs::filesystem_error& e)
    {
        error = "Texture package staging failed: " + std::string(e.what());
        return false;
    }
}
} // namespace GameEngine
