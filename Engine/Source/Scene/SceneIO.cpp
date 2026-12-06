#include "Scene/SceneIO.h"

#include "AssetCore/PathNormalization.h"
#include "FileSystem/SharedFileRead.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/SceneEntityTag.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Scene/DrivenFields.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabOverrideWriter.h"
#include "Scene/PrefabPlacement.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/SceneSectionHeader.h"
#include "Scene/SceneValue.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Fnv1a.h"
#include "Types/FormatNumber.h"
#include "Types/InlineVector.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringHash.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{
// A save drops a never-preserved row's text only while the entity, and for a field row its
// component, is still in the world. A row with no entity stands until a save.
static bool NeverPreservedSkipIsOutstanding(const ECS::World& world, const SceneDegradation::Skip& skip)
{
    if (!skip.entityHandle.IsValid())
        return true;
    if (!world.IsValid(skip.entityHandle))
        return false;
    return skip.componentType == 0 || world.HasComponent(skip.entityHandle, skip.componentType);
}

bool SkipIsOutstanding(const ECS::World& world, const SceneDegradation::Skip& skip)
{
    // The instance removes the child, so a line under it has no effect and a save drops it.
    if (skip.kind == SceneDegradation::SkipKind::UnderRemovedEntity)
        return false;
    if (!skip.preserved)
        return NeverPreservedSkipIsOutstanding(world, skip);

    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return false;
    const std::vector<ECS::PreservedField>* fields = store->FieldsFor(skip.entityHandle);
    if (!fields)
        return false;

    // Matched on the AUTHORED spellings the census and the store both carry, case-insensitively,
    // for the same reason DiscardField is: the authored key is what the inspector displays and
    // what the user discards by.
    for (const ECS::PreservedField& f : *fields)
    {
        if (EqualsIgnoreCase(f.Component, skip.component) && EqualsIgnoreCase(f.Field, skip.field))
            return true;
    }
    return false;
}

std::size_t OutstandingSkipCount(const ECS::World& world, const SceneDegradation& census)
{
    std::size_t n = 0;
    for (const SceneDegradation::Skip& s : census.skips)
        n += SkipIsOutstanding(world, s) ? 1u : 0u;
    return n;
}

namespace
{
// Identity an [embed] block had before `guid=` existed: derived from the containing
// scene's GUID, so renaming the scene moved every embed with it. Two callers must
// agree on it byte for byte — the load fallback for files that predate the attribute,
// and the save path, which persists exactly this value on first write so already-saved
// references keep resolving. Frozen: changing it orphans every unmigrated embed.
GUID DeriveLegacyEmbedGuid(ISceneAssetResolver* resolver,
                           const std::filesystem::path& sceneFile,
                           std::string_view embedId)
{
    GUID sceneGuid = GUID::Null();
    if (resolver)
        sceneGuid = resolver->GetOrCreateAssetGuid(sceneFile);
    if (sceneGuid.IsNull())
    {
        sceneGuid = GUID::Derive(GUID::Null(),
                                 AssetPaths::NormalizeForRegistryKey(sceneFile.lexically_normal()));
    }
    return GUID::Derive(sceneGuid, "embed:" + std::string(embedId));
}

// Insert `name="value"` immediately before a section header's closing bracket,
// leaving the rest of the authored line — attribute order, spacing, trailing
// text — untouched. Returns the line unchanged if it has no closing bracket.
std::string InsertHeaderAttribute(const std::string& headerLine,
                                  std::string_view name,
                                  std::string_view value)
{
    const size_t close = headerLine.rfind(']');
    if (close == std::string::npos)
        return headerLine;

    std::string out = headerLine.substr(0, close);
    out += ' ';
    out += name;
    out += "=\"";
    out += value;
    out += '"';
    out += headerLine.substr(close);
    return out;
}
} // namespace

bool TryResolveResourceIdToAssetReference(const SceneReadContext& ctx,
                                          std::string_view resourceId,
                                          AssetReference& outRef,
                                          std::string* outError)
{
    if (!ctx.SceneFile)
    {
        if (outError)
            *outError = "No active scene load context";
        return false;
    }

    // Resources
    if (auto pit = ctx.ResourceAbsPathById.find(std::string(resourceId));
        pit != ctx.ResourceAbsPathById.end())
    {
        const std::filesystem::path& absPath = pit->second;
        const std::string guidStr = (ctx.ResourceGuidById.count(std::string(resourceId)) > 0)
                                        ? ctx.ResourceGuidById.at(std::string(resourceId))
                                        : std::string{};

        GUID guid = GUID::Null();
        if (!guidStr.empty())
        {
            try
            {
                guid = GUID(guidStr);
                if (ctx.Resolver)
                    guid = ctx.Resolver->ResolveGuid(guid);
            }
            catch (...)
            {
                guid = GUID::Null();
            }
        }
        if (guid.IsNull() && !absPath.empty())
        {
            if (ctx.Resolver)
            {
                guid = ctx.Resolver->GetOrCreateAssetGuid(absPath);
            }
            else
            {
                // Tests/tools can still get stable identity without the registry.
                // NormalizeForRegistryKey gives the same GUID across platforms
                // for the same logical path (NFC + Unicode case fold).
                guid = GUID::Derive(GUID::Null(),
                                    AssetPaths::NormalizeForRegistryKey(absPath.lexically_normal()));
            }
        }

        if (ctx.Resolver && !guid.IsNull())
        {
            std::filesystem::path canonicalPath;
            AssetType canonicalType = AssetType::Unknown;
            if (ctx.Resolver->TryGetPathAndType(guid, canonicalPath, canonicalType))
            {
                outRef = AssetReference(guid, canonicalType, canonicalPath.string());
                return true;
            }
        }

        // Infer type from extension (fallback when metadata isn't available).
        if (!absPath.empty())
        {
            const auto ext = absPath.extension().string();
            const AssetType type = GetAssetTypeFromExtension(ext);
            outRef = AssetReference(guid, type, absPath.string());
            if (outRef.guid.IsNull() || outRef.type == AssetType::Unknown)
            {
                if (outError)
                    *outError = "Failed to resolve asset reference (unknown type or guid)";
                return false;
            }
            return true;
        }

        if (outError)
            *outError = "Failed to resolve asset reference";
        return false;
    }

    // Embeds
    if (auto eit = ctx.EmbedsById.find(std::string(resourceId));
        eit != ctx.EmbedsById.end())
    {
        const std::string typeLower = ToLowerAscii(eit->second.Type);
        AssetType type = AssetType::Unknown;
        if (typeLower == "material")
            type = AssetType::Material;
        else if (typeLower == "scene")
            type = AssetType::Scene;
        else if (typeLower == "shader")
            type = AssetType::Shader;
        else if (typeLower == "renderpipeline" || typeLower == "render_pipeline")
            type = AssetType::RenderPipeline;
        else if (typeLower == "font")
            type = AssetType::Font;

        if (type == AssetType::Unknown)
        {
            if (outError)
                *outError = "Embed '" + std::string(resourceId) + "' has unsupported asset type '" + eit->second.Type + "'";
            return false;
        }

        // Persisted identity wins: it is what already-saved references baked, and it
        // survives a rename of the containing scene. Only files that predate the
        // attribute fall back to deriving from the scene GUID.
        // A malformed guid= parses to null (GUID's string constructor zero-fills
        // rather than throwing), so the IsNull test covers both "absent" and
        // "unparseable" and lands both on the legacy derivation.
        GUID embedGuid = GUID::Null();
        if (!eit->second.Guid.empty())
        {
            embedGuid = GUID(eit->second.Guid);
            if (ctx.Resolver && !embedGuid.IsNull())
                embedGuid = ctx.Resolver->ResolveGuid(embedGuid);
        }
        if (embedGuid.IsNull())
            embedGuid = DeriveLegacyEmbedGuid(ctx.Resolver, *ctx.SceneFile, resourceId);

        // If a materializer is available, ensure we create/register a real asset for this embed.
        if (ctx.EmbedMaterializer)
        {
            if (auto it = ctx.EmbedCache.find(embedGuid); it != ctx.EmbedCache.end())
            {
                outRef = it->second;
                return true;
            }

            // An embed enters the cache only after it is built, so an embed that its own lines reach
            // while it is built is refused here instead of being built again without end.
            if (!ctx.EmbedsInMaterialization.Insert(embedGuid))
            {
                if (outError)
                    *outError = "Embed '" + std::string(resourceId) +
                                "' names itself through its own lines, directly or through another embed.";
                return false;
            }
            const bool materialized = ctx.EmbedMaterializer->Materialize(ctx,
                                                                         embedGuid,
                                                                         resourceId,
                                                                         type,
                                                                         eit->second.Type,
                                                                         eit->second.Properties,
                                                                         outRef,
                                                                         outError);
            ctx.EmbedsInMaterialization.Erase(embedGuid);
            if (!materialized)
            {
                if (outError && outError->empty())
                    *outError = "Failed to materialize embed asset";
                return false;
            }
            ctx.EmbedCache.emplace(embedGuid, outRef);
            return true;
        }

        // Fallback: stable identity + type only (not materialized).
        outRef = AssetReference(embedGuid, type, ("<embed:" + std::string(resourceId) + ">"));
        return true;
    }

    if (outError)
        *outError = "Unknown resource/embed id";
    return false;
}

bool TryGetEmbedDefinition(const SceneReadContext& ctx,
                           std::string_view embedId,
                           std::string& outType,
                           std::unordered_map<std::string, std::string>& outProperties,
                           std::string* outError)
{
    outType.clear();
    outProperties.clear();

    auto it = ctx.EmbedsById.find(std::string(embedId));
    if (it == ctx.EmbedsById.end())
    {
        if (outError)
            *outError = "Unknown embed id";
        return false;
    }

    outType = it->second.Type;
    outProperties = it->second.Properties;
    return true;
}

namespace
{
// `path` spelled relative to the asset root when it lies inside the root (the root
// itself is "."), with both paths in their canonical form (links resolved, letter
// case as on disk). Otherwise, or when the root is empty, returns `path` as a generic string.
std::string RelativizeToAssetRoot(const std::filesystem::path& path,
                                  const std::filesystem::path& assetRoot)
{
    if (path.empty())
        return {};
    if (assetRoot.empty())
        return path.generic_string();

    std::error_code error;
    const std::filesystem::path canonicalPath = std::filesystem::weakly_canonical(path, error);
    if (error)
        return path.generic_string();
    const std::filesystem::path canonicalRoot = std::filesystem::weakly_canonical(assetRoot, error);
    if (error)
        return path.generic_string();
    if (canonicalPath.lexically_relative(canonicalRoot) == ".")
        return ".";
    const std::filesystem::path relative = RelativePathUnderRoot(canonicalPath, canonicalRoot);
    return relative.empty() ? path.generic_string() : relative.generic_string();
}

// Map an authored asset path to the file that supplies it. The resolver owns the
// mount search (project first, then the other registered sources; an `alias:`
// prefix pins one), so a scene shipped on the editor mount binds its editor-mount
// assets while a project asset at the same relative path still wins. Without a
// resolver, or when it cannot name a candidate at all, the path anchors to the
// asset root, then to the owner file's directory — the shape tools and tests
// without an AssetManager-backed resolver take, since a resolver that has one
// answers with its project-root candidate even on a miss.
std::filesystem::path ResolveAuthoredAssetPath(const SceneReadContext& ctx,
                                               const std::filesystem::path& ownerFile,
                                               const std::filesystem::path& authoredPath)
{
    if (authoredPath.is_absolute())
        return authoredPath;
    if (ctx.Resolver)
    {
        const std::filesystem::path supplied = ctx.Resolver->ResolveAssetPath(authoredPath);
        if (!supplied.empty())
            return supplied.lexically_normal();
    }
    if (!ctx.AssetRoot.empty())
        return (ctx.AssetRoot / authoredPath).lexically_normal();
    if (!ownerFile.empty())
        return (ownerFile.parent_path() / authoredPath).lexically_normal();
    return authoredPath;
}

// Resolve an authored path string to an absolute path using the save
// context's asset root (or the scene file's directory as a fallback).
std::filesystem::path AbsolutizeAuthoredPath(const SceneWriteContext& ctx, std::string_view authoredPath)
{
    std::filesystem::path p((std::string(authoredPath)));
    if (p.is_absolute())
        return p;
    if (!ctx.AssetRoot.empty())
        return (ctx.AssetRoot / p).lexically_normal();
    if (ctx.SceneFile)
        return (ctx.SceneFile->parent_path() / p).lexically_normal();
    return p;
}

// Resolve a GUID from an authored path via the save context's
// resolver. Returns empty string when no resolver is bound or the path
// can't be resolved. When `mintIfUnknown` is true, a path that the
// registry doesn't know is allocated a fresh GUID via
// GetOrCreateAssetGuid — this commits a registry mutation as a side
// effect of save, so callers opt in deliberately.
//
// Two sites share this: FormatAssetReferenceForSave (mintIfUnknown=false,
// per-property heal preserves authored data) and the [resource] save
// pass (mintIfUnknown=true, declared resources are expected to bind
// even for paths the registry didn't observe yet).
std::string HealGuidFromAuthoredPath(const SceneWriteContext& ctx, std::string_view authoredPath, bool mintIfUnknown)
{
    if (authoredPath.empty() || !ctx.Resolver)
        return {};
    ISceneAssetResolver* resolver = ctx.Resolver;

    const auto abs = AbsolutizeAuthoredPath(ctx, authoredPath);
    GUID g = GUID::Null();
    AssetType t = AssetType::Unknown;
    if (resolver->TryGetGuidAndType(abs, g, t) && !g.IsNull())
        return resolver->ResolveGuid(g).ToString();

    if (mintIfUnknown)
    {
        const GUID minted = resolver->GetOrCreateAssetGuid(abs);
        if (!minted.IsNull())
            return resolver->ResolveGuid(minted).ToString();
    }
    return {};
}

// The path the scene authored for `guid` when the load could not bind it (UnresolvedComponentStore),
// or empty. Components keep the GUID alone, so without this a save of a scene with a missing asset
// writes `[guid=...]` and the path that would heal the reference once the asset returns is gone.
std::string_view RecordedUnresolvedReferencePath(const SceneWriteContext& ctx, const GUID& guid)
{
    if (!ctx.Unresolved || guid.IsNull())
        return {};
    const std::string* path = ctx.Unresolved->FindUnresolvedReference(guid.ToString());
    return path ? std::string_view(*path) : std::string_view{};
}
} // namespace

// The [resource] path a prefab instance's source GUID writes as: the asset database's path for the
// GUID (redirects chased), relative to the asset root. False when there is no asset database or it
// does not know the GUID; the saver then has no path to write.
bool ResolvePrefabSourceForSave(const SceneWriteContext& ctx, const GUID& source, std::string& outPath)
{
    if (!ctx.Resolver || source.IsNull())
        return false;
    std::filesystem::path absolutePath;
    AssetType type = AssetType::Unknown;
    if (!ctx.Resolver->TryGetPathAndType(ctx.Resolver->ResolveGuid(source), absolutePath, type))
        return false;
    outPath = RelativizeToAssetRoot(absolutePath, ctx.AssetRoot);
    return true;
}

std::string FormatAssetReferenceForSave(const SceneWriteContext& ctx,
                                        const GUID& guid,
                                        std::string_view authoredPath)
{
    if (authoredPath.empty())
        authoredPath = RecordedUnresolvedReferencePath(ctx, guid);

    // Both inputs empty is a cleared slot: its clear form `0`, which TryResolveAssetReference reads
    // back as a null reference. A plain save skips the line instead (SceneWriteContext::WriteEveryField).
    if (guid.IsNull() && authoredPath.empty())
        return std::string("0");

    std::string outPath;
    std::string outGuid;

    if (ctx.Resolver)
    {
        ISceneAssetResolver* resolver = ctx.Resolver;
        const auto& assetRoot = ctx.AssetRoot;

        // Healing pass 1: trust the guid if the resolver knows it.
        if (!guid.IsNull())
        {
            const GUID canonical = resolver->ResolveGuid(guid);
            std::filesystem::path canonicalPath;
            AssetType canonicalType = AssetType::Unknown;
            if (resolver->TryGetPathAndType(canonical, canonicalPath, canonicalType))
            {
                outPath = RelativizeToAssetRoot(canonicalPath, assetRoot);
                outGuid = canonical.ToString();
                return FormatAssetRef(outPath, outGuid);
            }
            outGuid = canonical.ToString();
        }

        // Healing pass 2: guid unknown but path was authored — derive guid
        // from path via the registry. mintIfUnknown=false because per-property
        // saves should preserve authored data; if the registry doesn't know
        // the path (e.g. a freshly-pasted asset awaiting scan) we keep the
        // path as-is and emit it without a guid.
        if (!authoredPath.empty())
        {
            const auto abs = AbsolutizeAuthoredPath(ctx, authoredPath);
            const std::string healed = HealGuidFromAuthoredPath(ctx, authoredPath, /*mintIfUnknown=*/false);
            if (!healed.empty())
            {
                outPath = RelativizeToAssetRoot(abs, assetRoot);
                outGuid = healed;
                return FormatAssetRef(outPath, outGuid);
            }
            outPath = RelativizeToAssetRoot(abs, assetRoot);
        }
    }
    else
    {
        // No resolver: emit whichever fields the caller supplied as-is.
        if (!authoredPath.empty())
            outPath = std::string(authoredPath);
        if (!guid.IsNull())
            outGuid = guid.ToString();
    }

    return FormatAssetRef(outPath, outGuid);
}

bool TryResolveAssetReference(const SceneReadContext& ctx,
                              const SceneValue& value,
                              AssetType expectedType,
                              AssetReference& outRef,
                              std::string* outError)
{
    auto resolveByGuidThenPath = [&](const GUID& parsedGuid,
                                     std::string_view authoredPath) -> bool
    {
        // Path 1: GUID known to the registry — done.
        if (!parsedGuid.IsNull() && ctx.Resolver)
        {
            const GUID canonical = ctx.Resolver->ResolveGuid(parsedGuid);
            std::filesystem::path canonicalPath;
            AssetType canonicalType = AssetType::Unknown;
            if (ctx.Resolver->TryGetPathAndType(canonical, canonicalPath, canonicalType))
            {
                outRef = AssetReference(canonical,
                                        expectedType != AssetType::Unknown ? expectedType : canonicalType,
                                        canonicalPath.string());
                return true;
            }
        }

        // Path 2 (cross-project recovery): GUID unknown but the authored path names a
        // file on some mount.
        if (!authoredPath.empty() && ctx.Resolver)
        {
            const std::filesystem::path abs =
                ResolveAuthoredAssetPath(ctx, ctx.SceneFile ? *ctx.SceneFile : std::filesystem::path{},
                                         std::filesystem::path(std::string(authoredPath)));
            const GUID derived = ctx.Resolver->GetOrCreateAssetGuid(abs);
            if (!derived.IsNull())
            {
                outRef = AssetReference(derived, expectedType, abs.string());
                return true;
            }
        }

        // Path 3 (no resolver, or resolver couldn't bind either guid or path):
        // build a degraded ref from whatever we have. Returning false here would
        // fail the entire scene load just because one asset reference is stale,
        // so we keep the guid+path that was authored and let the asset manager
        // surface a load error per-asset later.
        //
        // Recordless GUIDs still follow redirects: derived subasset identities
        // (embedded clips, bridge materials) never have records of their own,
        // so a rename-healed subasset reference always reaches this fallback —
        // the cascade redirect is the only thing that can carry it forward to
        // the identity the reloaded container re-derives. A GUID a redirect
        // moved is healthy, not broken; only genuinely unknown GUIDs warn.
        //
        // The component keeps the GUID alone, so a genuinely unknown GUID is recorded
        // on the target world with its authored path: a save writes the path back, the
        // reference heals through Path 2 once the file returns, and the editor's
        // Missing Assets panel names the path.
        if (!parsedGuid.IsNull())
        {
            GUID degraded = parsedGuid;
            if (ctx.Resolver)
            {
                const GUID chased = ctx.Resolver->ResolveGuid(parsedGuid);
                if (!chased.IsNull() && chased != parsedGuid)
                {
                    degraded = chased;
                }
                else
                {
                    Logger::Log::Warning(
                        "Scene: AssetReference {} (path '{}') is unknown to the registry; "
                        "loading as degraded reference. Asset will fail to materialize until "
                        "the registry rebinds it.",
                        parsedGuid.ToString(),
                        authoredPath);
                }
            }
            if (degraded == parsedGuid && ctx.TargetWorld)
                ctx.TargetWorld->GetUnresolvedComponents().NoteUnresolvedReference(parsedGuid.ToString(),
                                                                                   std::string(authoredPath));
            outRef = AssetReference(degraded, expectedType, std::string(authoredPath));
            return true;
        }
        if (outError)
            *outError = "AssetReference: cannot resolve — no GUID and no usable path";
        return false;
    };

    switch (value.Kind)
    {
    case SceneValueKind::String:
    {
        // Legacy bare GUID string (current dominant form).
        try
        {
            const GUID g(value.StringValue);
            return resolveByGuidThenPath(g, "");
        }
        catch (...)
        {
            if (outError)
                *outError = "AssetReference: string value is not a valid GUID: '" + value.StringValue + "'";
            return false;
        }
    }
    case SceneValueKind::AssetRef:
    {
        const std::string_view path = AssetRefPath(value);
        const std::string_view guidStr = AssetRefGuid(value);
        GUID g = GUID::Null();
        if (!guidStr.empty())
        {
            try { g = GUID(std::string(guidStr)); }
            catch (...)
            {
                if (outError)
                    *outError = std::string("AssetReference: invalid guid '") + std::string(guidStr) + "'";
                return false;
            }
        }
        return resolveByGuidThenPath(g, path);
    }
    case SceneValueKind::ResourceRef:
        return TryResolveResourceIdToAssetReference(ctx, value.StringValue, outRef, outError);
    case SceneValueKind::Int:
    case SceneValueKind::Float:
    {
        long long intValue = 0;
        if (!TryReadIntValue(value, intValue))
        {
            if (outError)
                *outError = "AssetReference: unsupported value kind";
            return false;
        }
        if (intValue == 0)
        {
            // Sentinel: integer 0 is the "clear this slot" form for asset
            // properties; emitted by schemas that want to null out a
            // previously-assigned ref without writing a synthetic GUID.
            outRef = AssetReference{};
            return true;
        }
        if (outError)
            *outError = "AssetReference: integer value must be 0 (clear) — got " + std::to_string(intValue);
        return false;
    }
    default:
        if (outError)
            *outError = "AssetReference: unsupported value kind";
        return false;
    }
}

static std::atomic<uint64_t> g_AdditiveImportCounter{0};

bool ReadTextFile(const std::filesystem::path& p, std::string& out)
{
    return ReadFileTextShared(p, out);
}

bool WriteTextFileAtomic(const std::filesystem::path& p, const std::string& text)
{
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    const std::filesystem::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!f.is_open())
            return false;
        f.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!f.good())
            return false;
    }
    return FileSystem::PublishFile(tmp, p);
}

static bool IsBlankLine(const std::string& line)
{
    return TrimWhitespaceView(line).empty();
}

// A run of blank and ';' comment lines before a section header belongs to that header.
static bool IsBlankOrCommentLine(const std::string& line)
{
    const std::string_view text = TrimWhitespaceView(line);
    return text.empty() || text.front() == ';';
}

// The writer puts one blank line between two sections, so a kept block holds none at its ends.
static void TrimBlankLines(std::vector<std::string>& lines)
{
    while (!lines.empty() && IsBlankLine(lines.back()))
        lines.pop_back();
    lines.erase(lines.begin(), std::find_if_not(lines.begin(), lines.end(), IsBlankLine));
}

// A line of the document that is not blank and not a comment, trimmed.
struct SceneLine
{
    int number = 0;
    std::string_view text;
};

struct Section
{
    std::string type; // lowered: scene, prefab, resource, entity, prefab(instance), subscene
    SectionAttributes attrs;
    std::span<const SceneLine> bodyLines;
    int headerLine = 0;
};

// A trimmed line that is not empty and reads as "[...]".
static bool IsSectionHeaderLine(std::string_view t)
{
    return t.front() == '[' && t.back() == ']';
}

// ParseSectionHeader for the save path: the attributes in a map by lowered key, the last of a
// repeated key kept.
static bool ParseSectionHeader(std::string_view line, std::string& outType,
                               FastHashMap<std::string, std::string, StringHash, std::equal_to<>>& outAttrs)
{
    SectionAttributes attrs;
    if (!ParseSectionHeader(line, outType, attrs))
        return false;
    for (const SectionAttribute& attribute : attrs)
        outAttrs[ToLowerAscii(attribute.key)] = attribute.value;
    return true;
}

// The writer puts the [scene] header on the first line, far shorter than this. A file whose header
// starts later is not an autosave backup.
constexpr std::size_t kBackupOfReadBytes = 4096;

std::string ReadSceneBackupOf(const std::filesystem::path& sceneFilePath)
{
    std::ifstream in(sceneFilePath, std::ios::binary);
    std::string head(kBackupOfReadBytes, '\0');
    in.read(head.data(), static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<std::size_t>(in.gcount()));
    for (const std::string_view lineView : Split(head, '\n'))
    {
        const std::string line(lineView);
        if (IsBlankOrCommentLine(line))
            continue;
        Section header;
        if (!ParseSectionHeader(line, header.type, header.attrs) || header.type != "scene")
            return {};
        return std::string(FindAttribute(header.attrs, "backup_of").value_or(std::string_view{}));
    }
    return {};
}


static void SplitCommaSeparatedTags(std::string_view blob, std::vector<std::string>& out)
{
    out.clear();
    size_t start = 0;
    while (start <= blob.size())
    {
        const size_t comma = blob.find(',', start);
        const size_t end = (comma == std::string::npos) ? blob.size() : comma;
        std::string_view tag(blob.data() + start, end - start);
        tag = TrimWhitespaceView(tag);
        if (!tag.empty())
            out.emplace_back(tag);
        if (comma == std::string::npos)
            break;
        start = comma + 1;
    }
}

static void SplitSemicolonSeparatedTags(std::string_view blob, std::vector<std::string>& out)
{
    out.clear();
    size_t start = 0;
    while (start <= blob.size())
    {
        const size_t semi = blob.find(';', start);
        const size_t end = (semi == std::string::npos) ? blob.size() : semi;
        std::string_view tag(blob.data() + start, end - start);
        tag = TrimWhitespaceView(tag);
        if (!tag.empty())
            out.emplace_back(tag);
        if (semi == std::string::npos)
            break;
        start = semi + 1;
    }
}

// The parts of "Component.prop = value" as written, each trimmed. A reader lowers the names it keeps:
// schema and registry matching key off the lowered form.
struct ComponentLine
{
    std::string_view component;
    std::string_view property;
    std::string_view value;
};

static bool ReadComponentLine(std::string_view line, ComponentLine& out)
{
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos)
        return false;
    const std::string_view left = TrimLineSpace(line.substr(0, eq));
    const std::string_view right = TrimLineSpace(line.substr(eq + 1));
    const size_t dot = left.find('.');
    if (dot == std::string_view::npos)
        return false;

    // Multi-dot locators are ambiguous: `LocalPack.LocalTag.Value` is a
    // namespace-QUALIFIED managed blob component ("LocalPack.LocalTag") with
    // field "Value", while `Anim.states.idle` is component "Anim" with a nested
    // property path. Resolve by asking the reflection registry, longest
    // component prefix first; only a REGISTERED qualified name wins. Unresolved
    // multi-dot lines keep the first-dot split so the preservation path
    // round-trips them byte-stably.
    if (left.find('.', dot + 1) != std::string_view::npos)
    {
        size_t split = left.rfind('.');
        while (split != std::string_view::npos && split > dot)
        {
            const std::string_view candidate = TrimLineSpace(left.substr(0, split));
            if (ECS::ComponentFieldRegistry::FindByName(ToLowerAscii(candidate)) != 0)
            {
                out = {candidate, TrimLineSpace(left.substr(split + 1)), right};
                return !out.component.empty() && !out.property.empty();
            }
            split = left.rfind('.', split - 1);
        }
    }

    out = {TrimLineSpace(left.substr(0, dot)), TrimLineSpace(left.substr(dot + 1)), right};
    return !out.component.empty() && !out.property.empty();
}

// ReadComponentLine for the callers that build a line and read it back: the names lowered.
static bool ParseComponentLine(std::string_view line, std::string& outComp, std::string& outProp,
                               std::string& outValue)
{
    ComponentLine parts;
    if (!ReadComponentLine(line, parts))
        return false;
    outComp = ToLowerAscii(parts.component);
    outProp = ToLowerAscii(parts.property);
    outValue = parts.value;
    return true;
}

// Reads a line that is a bare identifier as a component with no fields: the line such a component
// writes. Apply adds a registered one and keeps any other one. A line that is not an identifier stays
// unread. outCompAuthored is the name as written.
static bool ParseBareComponentLine(std::string_view line, std::string_view& outCompAuthored)
{
    const std::string_view name = TrimLineSpace(line);
    if (name.empty() || IsAsciiDigit(name.front()))
        return false;
    for (const char c : name)
    {
        if (!IsAsciiAlphanumeric(c) && c != '_')
            return false;
    }
    outCompAuthored = name;
    return true;
}

// Find-or-append the ComponentProps entry of the component `authoredName` names, compared without
// case: properties of a component spread across the file land in one entry. A new entry keeps the
// lowered name and the authored spelling for the preservation path.
static SceneDoc::ComponentProps& FindOrAppendComponent(SceneDoc::ComponentProperties& comps,
                                                       std::string_view authoredName)
{
    for (auto& c : comps)
    {
        if (EqualsIgnoreCase(c.name, authoredName))
            return c;
    }
    comps.push_back(SceneDoc::ComponentProps{ToLowerAscii(authoredName), std::string(authoredName), {}});
    return comps.back();
}

// Set a property on a component, compared without case and kept lowered; a repeated property of one
// component overwrites the entry (last write wins).
static void SetComponentProp(SceneDoc::ComponentProps& comp, std::string_view authoredProp,
                             SceneDoc::PropValue value)
{
    for (auto& kv : comp.props)
    {
        if (EqualsIgnoreCase(kv.first, authoredProp))
        {
            kv.second = std::move(value);
            return;
        }
    }
    comp.props.emplace_back(ToLowerAscii(authoredProp), std::move(value));
}

static bool ParsePropertyLine(std::string_view line, std::string_view& outKey, std::string_view& outValue)
{
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos)
        return false;
    outKey = TrimLineSpace(line.substr(0, eq));
    outValue = TrimLineSpace(line.substr(eq + 1));
    return !outKey.empty();
}

// True when `address` reads as an override address: ids joined by '.', none empty and none holding
// '~', '/' or a space. The empty address, the root's, reads too.
static bool IsValidOverrideAddress(std::string_view address)
{
    for (const std::string_view id : Split(address, '.'))
    {
        if (id.empty() || id.find_first_of("~/ \t") != std::string_view::npos)
            return false;
    }
    return true;
}

static std::string AddressNotReadMessage(int lineNo, std::string_view address)
{
    return "Line " + std::to_string(lineNo) + ": the address \"" + std::string(address) +
           "\" does not read. An address is the ids from the instance's root to the entity, joined by '.', "
           "as in lid.handle.";
}

// The refusal of a line that writes the root's empty address with its separator ("/Name.value").
static std::string RootAddressMessage(int lineNo)
{
    return "Line " + std::to_string(lineNo) +
           ": the root's lines take no address. Write the line without the '/' in front.";
}

// A [blueprint] section, which migrate_blueprints_to_prefabs.py turns into [prefab], is refused with the
// script's name.
static std::string BlueprintSectionMessage(int headerLine)
{
    return "Unknown section [blueprint] at line " + std::to_string(headerLine) +
           ". Rename it to [prefab] and the source file to .prefab, or run "
           "migrate_blueprints_to_prefabs.py on the project.";
}

// Separates an override's address from its component line ("lid/MeshRenderer.material").
constexpr char kAddressSeparator = '/';

// The refusal of a line that writes the separator twice ("lid//Name.value"), with the key as it reads with
// one separator.
static std::string DoubledSeparatorMessage(int lineNo, std::string_view written, std::string_view address,
                                           std::string_view field)
{
    return std::format("Line {}: '{}' has two '/'. Write {}{}{}.", lineNo, written, address, kAddressSeparator,
                       field);
}

// `text` with `address` and the separator in front; the root's (empty) address adds nothing.
std::string Addressed(std::string_view address, std::string_view text)
{
    std::string line;
    line.reserve(address.size() + 1 + text.size());
    if (!address.empty())
        line.append(address).append(1, kAddressSeparator);
    return line.append(text);
}

// Reads one body line of a [prefab] section into `section`: a changed field, an added or a removed
// component, or a removed entity. A component name on a line of its own is refused with the fix;
// any other line that does not read as a component line is kept as unread for the load report.
static bool ParseOverrideLine(std::string_view line, int lineNo, SceneDoc::PrefabInstanceSection& section,
                              std::string* outError)
{
    constexpr std::string_view kRemovedEntityWord = "entity";
    const char sign = line[0];
    if (sign == '-' || sign == '+')
    {
        const std::string_view rest = TrimLineSpace(line.substr(1));
        if (sign == '-' && rest == kRemovedEntityWord)
        {
            if (outError)
                *outError = "Line " + std::to_string(lineNo) +
                            ": '-entity' names no entity. Write -entity address, as in -entity lid.handle.";
            return false;
        }
        const std::size_t wordEnd = rest.find_first_of(" \t");
        if (sign == '-' && wordEnd != std::string_view::npos && rest.substr(0, wordEnd) == kRemovedEntityWord)
        {
            const std::string_view address = TrimLineSpace(rest.substr(kRemovedEntityWord.size()));
            if (address.empty() || !IsValidOverrideAddress(address))
            {
                if (outError)
                    *outError = AddressNotReadMessage(lineNo, address);
                return false;
            }
            section.removedEntities.push_back({std::string(address), lineNo});
            return true;
        }

        SceneDoc::PrefabInstanceSection::AddressedComponent component{};
        component.line = lineNo;
        component.authoredName = rest;
        if (const std::size_t slash = rest.find('/'); slash != std::string::npos)
        {
            if (slash == 0)
            {
                if (outError)
                    *outError = RootAddressMessage(lineNo);
                return false;
            }
            component.address = TrimLineSpace(rest.substr(0, slash));
            component.authoredName = TrimLineSpace(rest.substr(slash + 1));
        }
        if (!IsValidOverrideAddress(component.address))
        {
            if (outError)
                *outError = AddressNotReadMessage(lineNo, component.address);
            return false;
        }
        if (component.authoredName.empty() || component.authoredName.find_first_of("=. \t/") != std::string::npos)
        {
            if (outError)
                *outError = "Line " + std::to_string(lineNo) + ": '" + std::string(line) +
                            "' does not name a component. Write " + sign + "Component, or " + sign +
                            "address/Component for an entity under the root.";
            return false;
        }
        component.name = ToLowerAscii(component.authoredName);
        (sign == '+' ? section.addedComponents : section.removedComponents).push_back(std::move(component));
        return true;
    }

    const std::size_t eq = line.find('=');
    if (eq == std::string_view::npos && line.find('.', line.find('/') + 1) == std::string_view::npos)
    {
        if (outError)
            *outError = "Line " + std::to_string(lineNo) + ": '" + std::string(line) +
                        "' names a component on a line of its own. Write +" + std::string(line) +
                        " to add the component to the instance.";
        return false;
    }

    // '/' never occurs in "Component.field", so the first '/' left of the '=' ends the address.
    std::string_view address;
    std::string_view componentLine = line;
    if (const std::size_t slash = line.find('/');
        slash != std::string_view::npos && slash < eq && eq != std::string_view::npos)
    {
        if (slash == 0)
        {
            if (outError)
                *outError = RootAddressMessage(lineNo);
            return false;
        }
        address = TrimLineSpace(line.substr(0, slash));
        componentLine = TrimLineSpace(line.substr(slash + 1));
        if (!IsValidOverrideAddress(address))
        {
            if (outError)
                *outError = AddressNotReadMessage(lineNo, address);
            return false;
        }
        // A second separator ("lid//Name.value") is refused with the key written with one.
        if (componentLine.empty() || componentLine.front() == kAddressSeparator)
        {
            if (outError)
            {
                const std::size_t fieldStart = line.find_first_not_of(kAddressSeparator, slash);
                *outError = DoubledSeparatorMessage(lineNo, TrimLineSpace(line.substr(0, eq)), address,
                                                    TrimLineSpace(line.substr(fieldStart, eq - fieldStart)));
            }
            return false;
        }
    }
    ComponentLine parts;
    if (!ReadComponentLine(componentLine, parts))
    {
        section.unreadLines.emplace_back(lineNo, line);
        return true;
    }
    auto fields = std::find_if(section.changedFields.begin(), section.changedFields.end(),
                               [address](const auto& f) { return f.address == address; });
    if (fields == section.changedFields.end())
        fields = section.changedFields.insert(section.changedFields.end(),
                                              SceneDoc::PrefabInstanceSection::AddressedFields{std::string(address), {}});
    SetComponentProp(FindOrAppendComponent(fields->components, parts.component), parts.property,
                     SceneDoc::PropValue{std::string(parts.value), lineNo, std::string(parts.property)});
    return true;
}

// A section that both adds and removes one component at one address says two things at once; it
// is refused with both lines.
static bool RefuseAddAndRemoveOfOneComponent(const SceneDoc::PrefabInstanceSection& section, std::string* outError,
                                             int* outErrorLine)
{
    for (const auto& added : section.addedComponents)
    {
        for (const auto& removed : section.removedComponents)
        {
            if (added.address != removed.address || added.name != removed.name)
                continue;
            if (outError)
                *outError = "Line " + std::to_string(added.line) + " adds " + added.authoredName + " to " +
                            (added.address.empty() ? std::string("the root") : "\"" + added.address + "\"") +
                            " and line " + std::to_string(removed.line) + " removes it. Keep one of the two lines.";
            if (outErrorLine)
                *outErrorLine = std::max(added.line, removed.line);
            return false;
        }
    }
    return true;
}

// The end of a parse error that states its own fix. The error of an include of the file adds the step once, after
// its own fix.
constexpr std::string_view kThenLoadAgain = ", then load again";

bool ParseDocument(const std::filesystem::path& filePath,
                   const std::string& text,
                   SceneDoc& out,
                   std::string* outError,
                   int* outErrorLine)
{
    if (outErrorLine)
        *outErrorLine = 0;

    // The lines as views of `text`, split at '\n' as std::getline splits them. The vector holds all of
    // them before a section takes a span of it, so the spans stay valid.
    const std::string_view textView = text;
    std::vector<SceneLine> lines;
    lines.reserve(static_cast<std::size_t>(std::count(textView.begin(), textView.end(), '\n')) + 1);
    int lineNo = 0;
    std::size_t headerCount = 0;
    for (std::size_t lineStart = 0; lineStart < textView.size();)
    {
        const std::size_t lineEnd = std::min(textView.find('\n', lineStart), textView.size());
        ++lineNo;
        const std::string_view t = TrimLineSpace(textView.substr(lineStart, lineEnd - lineStart));
        lineStart = lineEnd + 1;
        if (t.empty() || t.front() == ';')
            continue;
        lines.push_back({lineNo, t});
        headerCount += IsSectionHeaderLine(t) ? 1 : 0;
    }

    std::vector<Section> sections;
    sections.reserve(headerCount);
    for (const SceneLine& line : lines)
    {
        const std::string_view t = line.text;
        if (IsSectionHeaderLine(t))
        {
            Section section{};
            if (!ParseSectionHeader(t, section.type, section.attrs))
            {
                if (outError)
                    *outError = "Invalid section header at line " + std::to_string(line.number);
                if (outErrorLine)
                    *outErrorLine = line.number;
                return false;
            }
            section.headerLine = line.number;
            section.bodyLines = std::span<const SceneLine>(&line + 1, 0);
            sections.push_back(std::move(section));
            continue;
        }
        if (sections.empty())
        {
            if (outError)
                *outError = "Content before header at line " + std::to_string(line.number);
            if (outErrorLine)
                *outErrorLine = line.number;
            return false;
        }
        std::span<const SceneLine>& body = sections.back().bodyLines;
        body = std::span<const SceneLine>(body.data(), body.size() + 1);
    }

    if (sections.empty())
    {
        if (outError)
            *outError = "Empty scene file";
        return false;
    }

    // Header must be first section: [scene] or [prefab]
    {
        const Section& h = sections.front();
        if (h.type != "scene" && h.type != "prefab")
        {
            if (outError)
                *outError = h.type == "blueprint" ? BlueprintSectionMessage(h.headerLine)
                                                  : "First section must be [scene] or [prefab]";
            if (outErrorLine)
                *outErrorLine = h.headerLine;
            return false;
        }
        out.isPrefab = (h.type == "prefab");
        const std::optional<std::string_view> version = FindAttribute(h.attrs, "version");
        if (!version)
        {
            if (outError)
                *outError = "Missing version in header";
            if (outErrorLine)
                *outErrorLine = h.headerLine;
            return false;
        }
        int parsedVersion = 0;
        if (!ParseInteger(*version, parsedVersion, outError))
        {
            if (outErrorLine)
                *outErrorLine = h.headerLine;
            return false;
        }
        out.version = parsedVersion;
        const std::optional<std::string_view> name = FindAttribute(h.attrs, "name");
        out.name = name ? std::string(*name) : filePath.stem().string();
        if (const std::optional<std::string_view> tick = FindAttribute(h.attrs, "simulation_tick"); tick && !out.isPrefab)
        {
            out.simulationTick = ParseUnsigned(*tick);
            if (!out.simulationTick)
            {
                if (outError)
                    *outError = "simulation_tick in the header must be a whole number of 0 or more";
                if (outErrorLine)
                    *outErrorLine = h.headerLine;
                return false;
            }
        }
    }

    out.entities.reserve(out.entities.size() +
                         static_cast<std::size_t>(std::count_if(sections.begin(), sections.end(),
                                                                [](const Section& s) { return s.type == "entity"; })));
    for (size_t si = 1; si < sections.size(); ++si)
    {
        const Section& s = sections[si];
        if (s.type == "include")
        {
            const std::optional<std::string_view> path = FindAttribute(s.attrs, "path");
            if (!path || path->empty())
            {
                if (outError)
                    *outError = "Missing include path at line " + std::to_string(s.headerLine);
                if (outErrorLine)
                    *outErrorLine = s.headerLine;
                return false;
            }
            // A scene file can hold any bytes: a path that is not UTF-8 stops the parse and does not throw.
            std::optional<std::filesystem::path> includePath = PathFromUtf8IfValid(*path);
            if (!includePath)
            {
                if (outError)
                    *outError = "Line " + std::to_string(s.headerLine) +
                                ": the path of the [include] is not valid UTF-8 text; save " +
                                PathToUtf8(filePath.filename()) + " as UTF-8 text" + std::string(kThenLoadAgain);
                if (outErrorLine)
                    *outErrorLine = s.headerLine;
                return false;
            }
            // A zero character ends the name that the system opens, so the line would read another file.
            if (ContainsControlCharacter(*path))
            {
                if (outError)
                    *outError = "Line " + std::to_string(s.headerLine) +
                                ": the path of the [include] holds a control character; remove it from the path" +
                                std::string(kThenLoadAgain);
                if (outErrorLine)
                    *outErrorLine = s.headerLine;
                return false;
            }
            SceneDoc::Include inc{};
            inc.path = std::move(*includePath);
            if (inc.path.is_relative())
                inc.path = (filePath.parent_path() / inc.path).lexically_normal();
            inc.line = s.headerLine;
            out.includes.push_back(std::move(inc));
            continue;
        }
        if (s.type == "resource")
        {
            SceneDoc::Resource r{};
            const std::optional<std::string_view> id = FindAttribute(s.attrs, "id");
            const std::optional<std::string_view> path = FindAttribute(s.attrs, "path");
            if (!id || !path)
                continue;
            r.id = *id;
            r.path = *path;
            if (const std::optional<std::string_view> guid = FindAttribute(s.attrs, "guid"))
                r.guid = *guid;
            r.headerLine = s.headerLine;
            if (out.resources.find(r.id) != out.resources.end())
            {
                if (outError)
                    *outError = "Duplicate resource id '" + r.id + "' at line " + std::to_string(s.headerLine);
                if (outErrorLine)
                    *outErrorLine = s.headerLine;
                return false;
            }
            out.resources[r.id] = std::move(r);
            continue;
        }
        if (s.type == "embed")
        {
            SceneDoc::Embed e{};
            const std::optional<std::string_view> id = FindAttribute(s.attrs, "id");
            const std::optional<std::string_view> type = FindAttribute(s.attrs, "type");
            if (!id || !type)
            {
                if (outError)
                    *outError = "Embed missing id/type at line " + std::to_string(s.headerLine);
                if (outErrorLine)
                    *outErrorLine = s.headerLine;
                return false;
            }
            e.id = *id;
            e.type = *type;
            if (const std::optional<std::string_view> guid = FindAttribute(s.attrs, "guid"))
                e.guid = *guid;
            e.headerLine = s.headerLine;
            if (out.embeds.find(e.id) != out.embeds.end())
            {
                if (outError)
                    *outError = "Duplicate embed id '" + e.id + "' at line " + std::to_string(s.headerLine);
                if (outErrorLine)
                    *outErrorLine = s.headerLine;
                return false;
            }
            for (const auto& [lineNumber, textLine] : s.bodyLines)
            {
                std::string_view key, value;
                if (!ParsePropertyLine(textLine, key, value))
                    continue;
                // The key stays as written: a material property name is case-sensitive.
                e.properties[std::string(key)] = SceneDoc::PropValue{std::string(value), lineNumber};
            }
            out.embeds[e.id] = std::move(e);
            continue;
        }
        if (s.type == "entity")
        {
            SceneDoc::Entity e{};
            const std::optional<std::string_view> id = FindAttribute(s.attrs, "id");
            if (!id)
                continue;
            e.id = *id;
            e.headerLine = s.headerLine;
            if (const std::optional<std::string_view> parent = FindAttribute(s.attrs, "parent"); parent && !parent->empty())
                e.parent = std::string(*parent);

            for (const auto& [ln, l] : s.bodyLines)
            {
                ComponentLine parts;
                if (!ReadComponentLine(l, parts))
                {
                    std::string_view bareName;
                    if (ParseBareComponentLine(l, bareName))
                        FindOrAppendComponent(e.components, bareName);
                    else
                        e.unreadLines.emplace_back(ln, l);
                    continue;
                }
                SetComponentProp(FindOrAppendComponent(e.components, parts.component), parts.property,
                                 SceneDoc::PropValue{std::string(parts.value), ln, std::string(parts.property)});
            }

            out.entities.push_back(std::move(e));
            continue;
        }
        if (s.type == "prefab")
        {
            // Prefab instance section in a scene
            SceneDoc::PrefabInstanceSection instance{};
            const std::optional<std::string_view> id = FindAttribute(s.attrs, "id");
            const std::optional<std::string_view> source = FindAttribute(s.attrs, "source");
            if (!id || !source)
            {
                if (outError)
                    *outError = "Line " + std::to_string(s.headerLine) +
                                ": a [prefab] section needs id and source: [prefab id=\"...\" source=\"...\"]";
                if (outErrorLine)
                    *outErrorLine = s.headerLine;
                return false;
            }
            instance.id = *id;
            instance.sourceResourceId = *source;
            instance.headerLine = s.headerLine;
            if (const std::optional<std::string_view> parent = FindAttribute(s.attrs, "parent"); parent && !parent->empty())
                instance.parent = std::string(*parent);

            for (const auto& [ln, l] : s.bodyLines)
            {
                if (!ParseOverrideLine(l, ln, instance, outError))
                {
                    if (outErrorLine)
                        *outErrorLine = ln;
                    return false;
                }
            }
            if (!RefuseAddAndRemoveOfOneComponent(instance, outError, outErrorLine))
                return false;

            out.prefabInstances.push_back(std::move(instance));
            continue;
        }
        if (s.type == "subscene")
        {
            SceneDoc::Subscene ss{};
            const std::optional<std::string_view> id = FindAttribute(s.attrs, "id");
            const std::optional<std::string_view> source = FindAttribute(s.attrs, "source");
            if (!id || !source)
                continue;
            ss.id = *id;
            ss.sourceResourceId = *source;
            ss.headerLine = s.headerLine;
            for (const auto& [ln, l] : s.bodyLines)
            {
                // offset = (x, y, z)
                if (StartsWithIgnoreCase(l, "offset"))
                {
                    const size_t eq = l.find('=');
                    if (eq != std::string::npos)
                    {
                        Float3 f3{};
                        if (!ParseFloat3(l.substr(eq + 1), f3))
                        {
                            if (outError)
                                *outError = "Invalid subscene offset in '" + ss.id + "' at line " + std::to_string(ln);
                            if (outErrorLine)
                                *outErrorLine = ln;
                            return false;
                        }
                        ss.offset = Mathematics::Vector3(f3.X, f3.Y, f3.Z);
                        ss.hasOffset = true;
                    }
                }
                if (StartsWithIgnoreCase(l, "enabled"))
                {
                    const size_t eq = l.find('=');
                    if (eq != std::string::npos)
                    {
                        SceneValue v{};
                        std::string perr;
                        if (!ParseValue(l.substr(eq + 1), v, &perr))
                        {
                            if (outError)
                                *outError = "Invalid subscene enabled in '" + ss.id + "' at line " + std::to_string(ln) + ": " + perr;
                            if (outErrorLine)
                                *outErrorLine = ln;
                            return false;
                        }
                        long long enabledInt = 0;
                        if (v.Kind == SceneValueKind::Bool)
                            ss.enabled = v.BoolValue;
                        else if (TryReadIntValue(v, enabledInt))
                            ss.enabled = (enabledInt != 0);
                        else
                        {
                            if (outError)
                                *outError = "Subscene enabled must be true/false in '" + ss.id + "' at line " + std::to_string(ln);
                            if (outErrorLine)
                                *outErrorLine = ln;
                            return false;
                        }
                    }
                }
            }
            out.subscenes.push_back(std::move(ss));
            continue;
        }
        if (s.type == "hierarchy_ui")
        {
            if (out.hasHierarchyUi)
                continue;
            out.hasHierarchyUi = true;
            for (const auto& [ln, l] : s.bodyLines)
            {
                (void)ln;
                std::string_view key, val;
                if (!ParsePropertyLine(l, key, val))
                    continue;
                const std::string k = ToLowerAscii(key);
                std::string valDecoded;
                if (!val.empty() && val.front() == '"')
                {
                    if (!ParseQuotedString(val, valDecoded))
                        valDecoded = val;
                }
                else
                    valDecoded = val;

                if (k == "expanded")
                    SplitCommaSeparatedTags(valDecoded, out.hierarchyUi.expandedSceneEntityTags);
                else if (k == "selection")
                    SplitSemicolonSeparatedTags(valDecoded, out.hierarchyUi.selectionSceneEntityTagsOrdered);
            }
            continue;
        }
        if (s.type == "editor_camera")
        {
            if (out.hasEditorCamera)
                continue;
            out.hasEditorCamera = true;
            for (const auto& [lineNumber, textLine] : s.bodyLines)
            {
                (void)lineNumber;
                std::string_view key, value;
                if (!ParsePropertyLine(textLine, key, value))
                    continue;
                const std::string name = ToLowerAscii(key);
                std::string decoded;
                if (!value.empty() && value.front() == '"')
                {
                    if (!ParseQuotedString(value, decoded))
                        decoded = value;
                }
                else
                    decoded = value;

                if (name == "pos_x") ParseStrictDecimal(decoded, out.editorCamera.Position.X);
                else if (name == "pos_y") ParseStrictDecimal(decoded, out.editorCamera.Position.Y);
                else if (name == "pos_z") ParseStrictDecimal(decoded, out.editorCamera.Position.Z);
                else if (name == "yaw_deg") ParseStrictDecimalFloat(decoded, out.editorCamera.YawDeg);
                else if (name == "pitch_deg") ParseStrictDecimalFloat(decoded, out.editorCamera.PitchDeg);
                else if (name == "distance") ParseStrictDecimalFloat(decoded, out.editorCamera.Distance);
                else if (name == "is_2d")
                {
                    std::string lower = ToLowerAscii(decoded);
                    out.editorCamera.Is2D = (lower == "true" || lower == "1");
                }
            }
            continue;
        }

        // Other section kinds belong to other readers ([editor_tilemap]); [blueprint] is the
        // instance section's old name, refused with the conversion that fixes the file.
        if (s.type == "blueprint")
        {
            if (outError)
                *outError = BlueprintSectionMessage(s.headerLine);
            if (outErrorLine)
                *outErrorLine = s.headerLine;
            return false;
        }
    }

    return true;
}

namespace
{
enum class ParentCycleMark : std::uint8_t
{
    None,
    Visiting,
    Visited
};

struct EntityValidationEntry
{
    int HeaderLine = 0;
    std::optional<std::string_view> Parent;
    ParentCycleMark Mark = ParentCycleMark::None;
};

using EntityValidationMap = FastHashMap<std::string_view, EntityValidationEntry, StringHash, std::equal_to<>>;

enum class BadValueSyntax : std::uint8_t
{
    Fatal,
    DeferToApply
};

enum class PropertyOwnerKind : std::uint8_t
{
    Entity,
    PrefabInstance,
    Embed
};

// Non-owning description of a property location; formatted into a string only when validation fails.
struct PropertyReferenceContext
{
    PropertyOwnerKind OwnerKind = PropertyOwnerKind::Entity;
    std::string_view OwnerId;
    std::string_view ComponentName;
    std::string_view PropertyName;
};

// Records `entityId` as used by the section on `headerLine`. False, with the cause and the fix, when an
// earlier section already uses it: entity and prefab-instance ids share one namespace.
bool ClaimEntityId(EntityValidationMap& entitiesById, std::string_view entityId, int headerLine,
                   const std::optional<std::string>& parent, std::string* outError, int* outErrorLine)
{
    const EntityValidationEntry entry{
        headerLine, parent.has_value() ? std::optional<std::string_view>(*parent) : std::nullopt,
        ParentCycleMark::None};
    const auto [existingIt, inserted] = entitiesById.emplace(entityId, entry);
    if (inserted)
        return true;
    if (outError)
        *outError = "Duplicate entity id \"" + std::string(entityId) + "\". Line " +
                    std::to_string(existingIt->second.HeaderLine) +
                    " already uses this id. Give one of the two entities a different id.";
    if (outErrorLine)
        *outErrorLine = headerLine;
    return false;
}

bool VisitParentChain(EntityValidationMap& entitiesById, EntityValidationEntry& entry)
{
    if (entry.Mark == ParentCycleMark::Visited)
        return true;
    if (entry.Mark == ParentCycleMark::Visiting)
        return false;
    entry.Mark = ParentCycleMark::Visiting;
    if (entry.Parent.has_value())
    {
        const auto parentIt = entitiesById.find(*entry.Parent);
        if (parentIt != entitiesById.end())
        {
            if (!VisitParentChain(entitiesById, parentIt->second))
                return false;
        }
    }
    entry.Mark = ParentCycleMark::Visited;
    return true;
}

bool HasResourceOrEmbedId(const SceneDoc& doc, std::string_view resourceId)
{
    return doc.resources.find(resourceId) != doc.resources.end() ||
           doc.embeds.find(resourceId) != doc.embeds.end();
}

std::string FormatPropertyReferenceContext(const PropertyReferenceContext& context)
{
    switch (context.OwnerKind)
    {
    case PropertyOwnerKind::Entity:
        return std::format("entity '{}' {}.{}", context.OwnerId, context.ComponentName, context.PropertyName);
    case PropertyOwnerKind::PrefabInstance:
        return std::format("prefab instance '{}' {}.{}", context.OwnerId, context.ComponentName, context.PropertyName);
    case PropertyOwnerKind::Embed:
        return std::format("embed '{}' {}", context.OwnerId, context.PropertyName);
    }
    return {};
}

bool WalkValueReferences(const SceneValue& value, const EntityValidationMap& entitiesById, const SceneDoc& doc,
                         const PropertyReferenceContext& context, int line, std::string* outError, int* outErrorLine)
{
    if (value.Kind == SceneValueKind::EntityRef)
    {
        if (entitiesById.find(value.StringValue) == entitiesById.end())
        {
            if (outError)
                *outError = "Dangling entity reference '$" + value.StringValue + "' in " +
                            FormatPropertyReferenceContext(context) + " at line " + std::to_string(line);
            if (outErrorLine)
                *outErrorLine = line;
            return false;
        }
    }
    else if (value.Kind == SceneValueKind::ResourceRef)
    {
        if (!HasResourceOrEmbedId(doc, value.StringValue))
        {
            if (outError)
                *outError = "Dangling resource reference '#" + value.StringValue + "' in " +
                            FormatPropertyReferenceContext(context) + " at line " + std::to_string(line);
            if (outErrorLine)
                *outErrorLine = line;
            return false;
        }
    }

    for (const SceneValue& child : value.Items)
    {
        if (!WalkValueReferences(child, entitiesById, doc, context, line, outError, outErrorLine))
            return false;
    }
    return true;
}

// ParseValue produces EntityRef only from '$' and ResourceRef only from '#', and parses any
// trimmed double-quoted token as String with no nested references.
bool ValidatePropertyValueReferences(const SceneDoc::PropValue& propertyValue, const PropertyReferenceContext& context,
                                     BadValueSyntax onBadSyntax, const EntityValidationMap& entitiesById,
                                     const SceneDoc& doc, std::string* outError, int* outErrorLine)
{
    if (onBadSyntax == BadValueSyntax::DeferToApply &&
        propertyValue.value.find_first_of("$#") == std::string::npos)
        return true;

    const std::string_view trimmed = TrimLineSpace(propertyValue.value);
    if (trimmed.size() >= 2 && trimmed.front() == '"' && trimmed.back() == '"')
        return true;

    if (trimmed.size() >= 2 && (trimmed.front() == '$' || trimmed.front() == '#'))
    {
        const std::string_view referenceId = TrimLineSpace(trimmed.substr(1));
        if (IsIdentifier(referenceId))
        {
            if (trimmed.front() == '$')
            {
                if (entitiesById.find(referenceId) != entitiesById.end())
                    return true;
                if (outError)
                    *outError = "Dangling entity reference '$" + std::string(referenceId) + "' in " +
                                FormatPropertyReferenceContext(context) + " at line " +
                                std::to_string(propertyValue.line);
                if (outErrorLine)
                    *outErrorLine = propertyValue.line;
                return false;
            }
            if (HasResourceOrEmbedId(doc, referenceId))
                return true;
            if (outError)
                *outError = "Dangling resource reference '#" + std::string(referenceId) + "' in " +
                            FormatPropertyReferenceContext(context) + " at line " +
                            std::to_string(propertyValue.line);
            if (outErrorLine)
                *outErrorLine = propertyValue.line;
            return false;
        }
    }

    SceneValue parsedValue{};
    std::string parseError;
    if (!ParseValue(propertyValue.value, parsedValue, onBadSyntax == BadValueSyntax::Fatal ? &parseError : nullptr))
    {
        if (onBadSyntax == BadValueSyntax::DeferToApply)
            return true;
        if (outError)
            *outError = "Invalid value syntax for " + FormatPropertyReferenceContext(context) + " at line " +
                        std::to_string(propertyValue.line) + ": " + parseError;
        if (outErrorLine)
            *outErrorLine = propertyValue.line;
        return false;
    }

    return WalkValueReferences(parsedValue, entitiesById, doc, context, propertyValue.line, outError, outErrorLine);
}

// Room for the lines of one component block, on the stack, so that the block checks of a read allocate nothing.
constexpr std::size_t kBlockLinesOnStack = 128;
using BlockLines = std::array<std::pair<std::string_view, std::string_view>, kBlockLinesOnStack>;

// False, with the owner, the cause, the fix and the line, when the built-in block check of `component`
// (FindBuiltInBlockCheck) refuses the whole block. A block longer than `linesOnStack` copies its lines to the heap.
bool ValidateComponentBlock(BlockLines& linesOnStack, const SceneDoc::ComponentProps& component,
                            PropertyOwnerKind ownerKind, std::string_view ownerId, std::string* outError,
                            int* outErrorLine)
{
    const SceneBlockCheck check = FindBuiltInBlockCheck(component.name);
    if (!check)
        return true;

    std::vector<std::pair<std::string_view, std::string_view>> longBlock;
    std::span<std::pair<std::string_view, std::string_view>> lines;
    if (component.props.size() <= linesOnStack.size())
    {
        lines = std::span(linesOnStack).first(component.props.size());
    }
    else
    {
        longBlock.resize(component.props.size());
        lines = longBlock;
    }
    for (std::size_t lineIndex = 0; lineIndex < lines.size(); ++lineIndex)
        lines[lineIndex] = {component.props[lineIndex].first, component.props[lineIndex].second.value};

    std::string error;
    std::size_t failedIndex = 0;
    if (check(lines, &error, &failedIndex))
        return true;
    if (outError)
        *outError = std::format("{} '{}': {}", ownerKind == PropertyOwnerKind::Entity ? "Entity" : "Prefab instance",
                                ownerId, error);
    if (outErrorLine)
        *outErrorLine = failedIndex < component.props.size() ? component.props[failedIndex].second.line : 0;
    return false;
}
} // namespace

// False, with the line and the fix, when `id` holds a separator, or is longer than a prefab file
// allows.
static bool ValidateEntityId(const std::string& id, int headerLine, bool inPrefab, std::string* outError,
                             int* outErrorLine)
{
    const std::size_t separator = id.find_first_of(kIdSeparators);
    if (separator != std::string::npos)
    {
        std::string renamed = id;
        std::replace_if(renamed.begin(), renamed.end(),
                        [](char c) { return kIdSeparators.find(c) != std::string_view::npos; }, '_');
        if (outError)
            *outError = "Entity id \"" + id + "\" at line " + std::to_string(headerLine) + " holds '" +
                        id[separator] +
                        "'. An id never holds '.', '/' or '~': '.' joins ids in a scene identity and in an "
                        "address, '/' separates an address from its component line, and '~' separates the "
                        "hash from the id in a long scene identity. Rename it, for example to \"" +
                        renamed + "\".";
        if (outErrorLine)
            *outErrorLine = headerLine;
        return false;
    }
    if (inPrefab && id.size() > kMaxPrefabIdLength)
    {
        if (outError)
            *outError = "Entity id \"" + id + "\" at line " + std::to_string(headerLine) + " is " +
                        std::to_string(id.size()) + " characters. An id in a prefab file is at most " +
                        std::to_string(kMaxPrefabIdLength) +
                        " characters, so a long scene identity keeps it whole. Shorten the id to " +
                        std::to_string(kMaxPrefabIdLength) + " characters.";
        if (outErrorLine)
            *outErrorLine = headerLine;
        return false;
    }
    return true;
}

// A prefab file holds exactly one root, the [entity] or [prefab] section with id "root" and no
// parent, and no subscene. False with the lines and the fix otherwise.
static bool ValidatePrefabShape(const SceneDoc& doc, std::string* outError, int* outErrorLine)
{
    if (!doc.subscenes.empty())
    {
        if (outError)
            *outError = "Line " + std::to_string(doc.subscenes.front().headerLine) +
                        ": a prefab holds entities and prefab instances; move the subscene into a scene.";
        if (outErrorLine)
            *outErrorLine = doc.subscenes.front().headerLine;
        return false;
    }

    std::vector<std::pair<int, std::string>> roots; // {header line, id}, in file order
    for (const auto& e : doc.entities)
    {
        if (!e.parent)
            roots.emplace_back(e.headerLine, e.id);
    }
    for (const auto& b : doc.prefabInstances)
    {
        if (!b.parent)
            roots.emplace_back(b.headerLine, b.id);
    }
    std::sort(roots.begin(), roots.end());

    if (roots.empty())
    {
        if (outError)
            *outError = "Prefab file has no root. Add one [entity id=\"root\"] with no parent, or one "
                        "[prefab id=\"root\" source=...] for a variant.";
        if (outErrorLine)
            *outErrorLine = 1;
        return false;
    }
    if (roots.size() > 1)
    {
        const auto& second = roots[0].second == kPrefabRootId ? roots[1] : roots[0];
        if (outError)
            *outError = "Prefab file has " + (roots.size() == 2 ? std::string("two") : std::to_string(roots.size())) +
                        " roots, \"" + roots[0].second + "\" at line " + std::to_string(roots[0].first) +
                        " and \"" + roots[1].second + "\" at line " + std::to_string(roots[1].first) +
                        ". A prefab has exactly one root, the entity with id \"root\": give \"" + second.second +
                        "\" a parent, for example parent=\"root\".";
        if (outErrorLine)
            *outErrorLine = second.first;
        return false;
    }
    if (roots.front().second != kPrefabRootId)
    {
        if (outError)
            *outError = "The root of a prefab has the id \"root\"; \"" + roots.front().second + "\" at line " +
                        std::to_string(roots.front().first) +
                        " has no parent. Rename it to \"root\", or give it a parent.";
        if (outErrorLine)
            *outErrorLine = roots.front().first;
        return false;
    }
    return true;
}

// True when `parent` names an entity of one of the document's prefab instances: the instance's id
// (its root), the id, '.', and the entity's address ("crate2.lid"), or a long scene identity in its
// hashed form. The load resolves it once the instance is placed.
static bool NamesInstanceMember(const SceneDoc& doc, std::string_view parent)
{
    if (parent.find('~') != std::string_view::npos)
        return true;
    const std::size_t dot = parent.find('.');
    if (dot != std::string_view::npos && dot + 1 == parent.size())
        return false;
    const std::string_view instanceId = parent.substr(0, dot);
    return std::any_of(doc.prefabInstances.begin(), doc.prefabInstances.end(),
                       [instanceId](const auto& b) { return b.id == instanceId; });
}

bool ValidateDocument(const SceneDoc& doc, std::string* outError, int* outErrorLine)
{
    if (outErrorLine)
        *outErrorLine = 0;

    if (doc.version != 1)
    {
        if (outError)
            *outError = "Unsupported version";
        return false;
    }

    for (const SceneDoc::Entity& entity : doc.entities)
    {
        if (!ValidateEntityId(entity.id, entity.headerLine, doc.isPrefab, outError, outErrorLine))
            return false;
    }
    for (const SceneDoc::PrefabInstanceSection& prefabInstance : doc.prefabInstances)
    {
        if (!ValidateEntityId(prefabInstance.id, prefabInstance.headerLine, doc.isPrefab, outError, outErrorLine))
            return false;
    }
    for (const SceneDoc::Subscene& subscene : doc.subscenes)
    {
        if (!ValidateEntityId(subscene.id, subscene.headerLine, doc.isPrefab, outError, outErrorLine))
            return false;
    }
    if (doc.isPrefab && !ValidatePrefabShape(doc, outError, outErrorLine))
        return false;

    // Embed/resource ids must not collide (both are referenced as #id).
    for (const auto& [embedId, embed] : doc.embeds)
    {
        if (doc.resources.find(embedId) != doc.resources.end())
        {
            if (outError)
                *outError = "Duplicate id '" + embedId + "' used for both [resource] and [embed]";
            if (outErrorLine)
                *outErrorLine = embed.headerLine;
            return false;
        }
    }

    // id -> header line, optional parent view, and cycle mark for every entity and prefab instance.
    EntityValidationMap entitiesById;
    entitiesById.reserve(doc.entities.size() + doc.prefabInstances.size());
    for (const SceneDoc::Entity& entity : doc.entities)
    {
        if (!entity.id.empty() &&
            !ClaimEntityId(entitiesById, entity.id, entity.headerLine, entity.parent, outError, outErrorLine))
            return false;
    }
    for (const SceneDoc::PrefabInstanceSection& prefabInstance : doc.prefabInstances)
    {
        if (!prefabInstance.id.empty() &&
            !ClaimEntityId(entitiesById, prefabInstance.id, prefabInstance.headerLine, prefabInstance.parent, outError,
                           outErrorLine))
            return false;
    }

    // Parent refs name an entity or an instance of the same file, or an entity inside one of its
    // instances (NamesInstanceMember), which the load links once the instance is placed.
    for (const SceneDoc::Entity& entity : doc.entities)
    {
        if (entity.parent && *entity.parent == entity.id)
        {
            if (outError)
                *outError = "Entity '" + entity.id + "' cannot parent itself";
            if (outErrorLine)
                *outErrorLine = entity.headerLine;
            return false;
        }
        if (entity.parent && entitiesById.find(*entity.parent) == entitiesById.end() &&
            !NamesInstanceMember(doc, *entity.parent))
        {
            if (outError)
                *outError = "Missing parent '" + *entity.parent + "' for entity '" + entity.id + "'";
            if (outErrorLine)
                *outErrorLine = entity.headerLine;
            return false;
        }
    }
    for (const SceneDoc::PrefabInstanceSection& prefabInstance : doc.prefabInstances)
    {
        if (prefabInstance.parent && *prefabInstance.parent == prefabInstance.id)
        {
            if (outError)
                *outError = "Prefab instance '" + prefabInstance.id + "' cannot parent itself";
            if (outErrorLine)
                *outErrorLine = prefabInstance.headerLine;
            return false;
        }
        if (prefabInstance.parent && entitiesById.find(*prefabInstance.parent) == entitiesById.end() &&
            !NamesInstanceMember(doc, *prefabInstance.parent))
        {
            if (outError)
                *outError = "Missing parent '" + *prefabInstance.parent + "' for prefab instance '" +
                            prefabInstance.id + "'";
            if (outErrorLine)
                *outErrorLine = prefabInstance.headerLine;
            return false;
        }
        if (!prefabInstance.sourceResourceId.empty() &&
            doc.resources.find(prefabInstance.sourceResourceId) == doc.resources.end())
        {
            if (outError)
            {
                *outError = "Missing resource '" + prefabInstance.sourceResourceId + "' for prefab instance '" +
                            prefabInstance.id + "'";
                if (prefabInstance.sourceResourceId.starts_with('#'))
                    *outError += ". A source names a [resource] id without '#': source=\"" +
                                 prefabInstance.sourceResourceId.substr(1) + "\"";
            }
            if (outErrorLine)
                *outErrorLine = prefabInstance.headerLine;
            return false;
        }
    }
    for (const SceneDoc::Subscene& subscene : doc.subscenes)
    {
        if (!subscene.sourceResourceId.empty() &&
            doc.resources.find(subscene.sourceResourceId) == doc.resources.end())
        {
            if (outError)
                *outError = "Missing resource '" + subscene.sourceResourceId + "' for subscene '" + subscene.id + "'";
            if (outErrorLine)
                *outErrorLine = subscene.headerLine;
            return false;
        }
    }

    // Cycle detection for base entities and prefab instance roots.
    for (auto& item : entitiesById)
    {
        if (!VisitParentChain(entitiesById, item.second))
        {
            if (outError)
                *outError = "Cycle detected in parent chain";
            if (outErrorLine)
                *outErrorLine = 0;
            return false;
        }
    }

    // Entity and prefab-instance properties are applied tolerantly, so syntax errors defer to apply. Embed
    // properties have no tolerant apply path, so syntax errors stop validation. Dangling entity and resource
    // references stop validation for every owner, and so does a component block that its built-in block check
    // refuses whole.
    BlockLines blockLines;
    for (const SceneDoc::Entity& entity : doc.entities)
    {
        for (const SceneDoc::ComponentProps& component : entity.components)
        {
            if (!ValidateComponentBlock(blockLines, component, PropertyOwnerKind::Entity, entity.id, outError,
                                        outErrorLine))
                return false;
            for (const auto& [propertyName, propertyValue] : component.props)
            {
                const PropertyReferenceContext context{
                    PropertyOwnerKind::Entity, entity.id, component.name, propertyName};
                if (!ValidatePropertyValueReferences(propertyValue, context, BadValueSyntax::DeferToApply, entitiesById,
                                                     doc, outError, outErrorLine))
                    return false;
            }
        }
    }
    for (const SceneDoc::PrefabInstanceSection& prefabInstance : doc.prefabInstances)
    {
        for (const SceneDoc::PrefabInstanceSection::AddressedFields& fields : prefabInstance.changedFields)
        {
            for (const SceneDoc::ComponentProps& component : fields.components)
            {
                if (!ValidateComponentBlock(blockLines, component, PropertyOwnerKind::PrefabInstance, prefabInstance.id,
                                            outError, outErrorLine))
                    return false;
                for (const auto& [propertyName, propertyValue] : component.props)
                {
                    const PropertyReferenceContext context{
                        PropertyOwnerKind::PrefabInstance, prefabInstance.id, component.name, propertyName};
                    if (!ValidatePropertyValueReferences(propertyValue, context, BadValueSyntax::DeferToApply,
                                                         entitiesById, doc, outError, outErrorLine))
                        return false;
                }
            }
        }
    }
    for (const auto& item : doc.embeds)
    {
        const auto& embed = item.second;
        for (const auto& [propertyName, propertyValue] : embed.properties)
        {
            const PropertyReferenceContext context{PropertyOwnerKind::Embed, embed.id, {}, propertyName};
            if (!ValidatePropertyValueReferences(propertyValue, context, BadValueSyntax::Fatal, entitiesById, doc,
                                                 outError, outErrorLine))
                return false;
        }
    }

    return true;
}

Components::SceneEntityTag MakeTag(const std::string& s)
{
    Components::SceneEntityTag t{};
    std::memset(t.value, 0, sizeof(t.value));
    const size_t maxCopy = sizeof(t.value) - 1;
    const size_t toCopy = std::min(maxCopy, s.size());
    std::memcpy(t.value, s.data(), toCopy);
    t.value[toCopy] = '\0';
    return t;
}

static std::string GetTagString(const Components::SceneEntityTag& t)
{
    return std::string(t.View());
}

// The prefix of a scene id that SceneEntityFallbackId writes.
constexpr std::string_view kFallbackSceneIdPrefix = "e_";

std::string SceneEntityFallbackId(ECS::EntityHandle entity)
{
    return std::string(kFallbackSceneIdPrefix) + std::to_string(entity.Index);
}

// True for an id that a save generates: SceneEntityFallbackId (e_5123), or that id with the suffix that
// AllocateUniqueSceneEntityId adds on a collision (e_5123_2). A load does not copy such an id into Name.
static bool LooksLikeAutoGeneratedNumericSceneId(std::string_view id)
{
    if (!id.starts_with(kFallbackSceneIdPrefix))
        return false;
    const std::string_view number = id.substr(kFallbackSceneIdPrefix.size());
    const std::size_t suffix = number.find('_');
    if (suffix == std::string_view::npos)
        return ParseUnsigned(number).has_value();
    return ParseUnsigned(number.substr(0, suffix)).has_value() && ParseUnsigned(number.substr(suffix + 1)).has_value();
}

std::string SlugifyDisplayNameForSceneEntityId(std::string_view raw)
{
    std::string s;
    s.reserve(raw.size());
    bool lastWasUnderscore = false;
    for (char ch : raw)
    {
        if (IsAsciiAlphanumeric(ch))
        {
            s += ch;
            lastWasUnderscore = false;
        }
        else if (ch == ' ' || ch == '-' || ch == '.' || ch == '/')
        {
            if (!s.empty() && !lastWasUnderscore)
            {
                s += '_';
                lastWasUnderscore = true;
            }
        }
    }
    while (!s.empty() && s.back() == '_')
        s.pop_back();
    return ToLowerAscii(s);
}

std::string AllocateUniqueSceneEntityId(const std::string& preferred,
                                        FastHashSet<std::string, StringHash, std::equal_to<>>& used)
{
    std::string base = preferred.empty() ? std::string("entity") : preferred;
    if (base.empty())
        base = "entity";
    std::string candidate = base;
    for (int suffix = 2; used.count(candidate) != 0; ++suffix)
        candidate = base + "_" + std::to_string(suffix);
    used.insert(candidate);
    return candidate;
}

static void EnsureTags(ECS::World& world, const std::vector<ECS::EntityHandle>& entities)
{
    // First pass: the first entity to claim a given id keeps it. `used` ends up holding every id
    // that is taken, so ids generated below never collide with an existing tag that appears later.
    // An entity with no tag — or whose tag duplicates one an earlier entity already claimed (e.g. a
    // Duplicate/Clone that copied the original's SceneEntityTag) — is queued for reassignment, so
    // saved scenes never contain duplicate entity ids (which the loader rejects).
    FastHashSet<std::string, StringHash, std::equal_to<>> used;
    used.reserve(entities.size() * 2u);
    FastHashSet<ECS::EntityIndex> needsId;
    needsId.reserve(entities.size());
    for (auto h : entities)
    {
        // Runtime-only entities are never written, so they need no scene id — and
        // minting one is an archetype move per entity per save, on a population the
        // generators churn.
        if (world.HasComponent<Components::RuntimeOnlyEntity>(h))
            continue;
        const auto* tag = world.GetComponent<Components::SceneEntityTag>(h);
        const std::string s = tag ? GetTagString(*tag) : std::string();
        if (!s.empty() && used.insert(s).second)
            continue;
        needsId.insert(h.Index);
    }

    for (auto h : entities)
    {
        if (needsId.find(h.Index) == needsId.end())
            continue;

        std::string newId;
        if (const auto* name = world.GetComponent<Components::Name>(h))
        {
            if (name->value[0] != '\0')
            {
                const std::string slug = SlugifyDisplayNameForSceneEntityId(name->View());
                if (!slug.empty())
                    newId = AllocateUniqueSceneEntityId(slug, used);
            }
        }
        if (newId.empty())
        {
            newId = SceneEntityFallbackId(h);
            if (used.count(newId))
                newId = AllocateUniqueSceneEntityId(newId, used);
            else
                used.insert(newId);
        }

        // Overwrite a duplicate tag in place; add one when the entity had none.
        if (auto* tag = world.GetComponentForWrite<Components::SceneEntityTag>(h))
            *tag = MakeTag(newId);
        else
            world.AddComponentImmediate(h, MakeTag(newId));
    }
}

// Editor hierarchy sorts siblings by HierarchyOrder then entity id. Re-dense orders per parent group
// (0,10,20,...) before writing .scene so sibling order survives round-trip; WriteSceneFile emits
// entity blocks depth-first sorted by HierarchyOrder (see SortEntitiesDepthFirstForSave).
static void NormalizeHierarchySiblingOrderForSave(ECS::World& world, const std::vector<ECS::EntityHandle>& entities)
{
    FastHashSet<ECS::EntityIndex> alive;
    alive.reserve(entities.size() * 2u);
    for (auto h : entities)
        alive.insert(h.Index);

    FastHashMap<ECS::EntityIndex, std::vector<ECS::EntityHandle>> childrenByParent;
    childrenByParent.reserve(entities.size());
    std::vector<ECS::EntityHandle> roots;
    roots.reserve(entities.size() / 4u + 1u);

    for (auto h : entities)
    {
        // Runtime-only entities are not written, so they must not consume ordinals:
        // they would make an authored sibling's saved order depend on how many
        // pieces a generator happened to emit, rewriting the file on a change the
        // user never made and cannot see.
        if (world.HasComponent<Components::RuntimeOnlyEntity>(h))
            continue;
        if (const auto* par = world.GetComponent<Components::Parent>(h))
        {
            if (par->Entity.IsValid() && world.IsValid(par->Entity) && alive.count(par->Entity.Index) != 0)
            {
                childrenByParent[par->Entity.Index].push_back(h);
                continue;
            }
        }
        roots.push_back(h);
    }

    auto orderLess = [&](ECS::EntityHandle a, ECS::EntityHandle b) -> bool {
        std::int32_t oa = 0;
        std::int32_t ob = 0;
        if (const auto* o = world.GetComponent<Components::HierarchyOrder>(a))
            oa = o->order;
        if (const auto* o = world.GetComponent<Components::HierarchyOrder>(b))
            ob = o->order;
        if (oa != ob)
            return oa < ob;
        return a < b;
    };

    auto sortGroup = [&](std::vector<ECS::EntityHandle>& v) { std::stable_sort(v.begin(), v.end(), orderLess); };

    sortGroup(roots);
    for (auto& kv : childrenByParent)
        sortGroup(kv.second);

    auto assignDense = [&](const std::vector<ECS::EntityHandle>& group) {
        for (size_t i = 0; i < group.size(); ++i)
        {
            Components::HierarchyOrder ho{};
            ho.order = static_cast<std::int32_t>(static_cast<int>(i) * 10);
            world.AddComponentImmediate(group[i], ho);
        }
    };

    assignDense(roots);
    for (auto& kv : childrenByParent)
        assignDense(kv.second);
}

// Reorder entity handles depth-first pre-order (parent before descendants, siblings sorted by HierarchyOrder/id).
// Used after NormalizeHierarchySiblingOrderForSave so the written .scene reflects the Hierarchy panel ordering
// rather than lexical tag sorting.
static void DepthFirstPreorderAppend(
    ECS::EntityHandle h,
    const FastHashMap<ECS::EntityIndex, std::vector<ECS::EntityHandle>>& childrenByParent,
    std::vector<ECS::EntityHandle>& out)
{
    out.push_back(h);
    auto it = childrenByParent.find(h.Index);
    if (it == childrenByParent.end())
        return;
    for (ECS::EntityHandle child : it->second)
        DepthFirstPreorderAppend(child, childrenByParent, out);
}

static void SortEntitiesDepthFirstForSave(ECS::World& world, std::vector<ECS::EntityHandle>& entities)
{
    if (entities.size() <= 1)
        return;

    FastHashSet<ECS::EntityIndex> alive;
    alive.reserve(entities.size() * 2u);
    for (auto h : entities)
        alive.insert(h.Index);

    FastHashMap<ECS::EntityIndex, std::vector<ECS::EntityHandle>> childrenByParent;
    childrenByParent.reserve(entities.size());
    std::vector<ECS::EntityHandle> roots;
    roots.reserve(entities.size() / 4u + 1u);

    for (auto h : entities)
    {
        if (const auto* par = world.GetComponent<Components::Parent>(h))
        {
            if (par->Entity.IsValid() && world.IsValid(par->Entity) && alive.count(par->Entity.Index) != 0)
            {
                childrenByParent[par->Entity.Index].push_back(h);
                continue;
            }
        }
        roots.push_back(h);
    }

    auto orderLess = [&](ECS::EntityHandle a, ECS::EntityHandle b) -> bool {
        std::int32_t oa = 0;
        std::int32_t ob = 0;
        if (const auto* o = world.GetComponent<Components::HierarchyOrder>(a))
            oa = o->order;
        if (const auto* o = world.GetComponent<Components::HierarchyOrder>(b))
            ob = o->order;
        if (oa != ob)
            return oa < ob;
        return a < b;
    };
    auto sortGroup = [&](std::vector<ECS::EntityHandle>& v) {
        std::stable_sort(v.begin(), v.end(), orderLess);
    };

    sortGroup(roots);
    for (auto& kv : childrenByParent)
        sortGroup(kv.second);

    std::vector<ECS::EntityHandle> out;
    out.reserve(entities.size());
    for (ECS::EntityHandle r : roots)
        DepthFirstPreorderAppend(r, childrenByParent, out);

    if (out.size() != entities.size())
    {
        // Unusual graphs (cycles, inconsistent parenting); append leftovers deterministically.
        FastHashSet<ECS::EntityIndex> seenIdx;
        seenIdx.reserve(out.size());
        for (auto h : out)
            seenIdx.insert(h.Index);

        std::vector<ECS::EntityHandle> missing;
        missing.reserve(entities.size() - out.size());
        for (auto h : entities)
            if (!seenIdx.count(h.Index))
                missing.push_back(h);
        std::stable_sort(missing.begin(), missing.end(),
                           [](ECS::EntityHandle a, ECS::EntityHandle b) {
                               return a < b;
                           });
        out.insert(out.end(), missing.begin(), missing.end());
    }

    entities = std::move(out);
}

std::filesystem::path ResolveResourcePath(const SceneReadContext& ctx,
                                          const std::filesystem::path& ownerFile,
                                          const SceneDoc::Resource& r)
{
    std::filesystem::path p;
    if (!r.guid.empty())
    {
        if (ctx.Resolver)
        {
            try
            {
                GUID g(r.guid);
                g = ctx.Resolver->ResolveGuid(g);
                std::filesystem::path resolvedPath;
                AssetType resolvedType = AssetType::Unknown;
                if (ctx.Resolver->TryGetPathAndType(g, resolvedPath, resolvedType))
                    p = resolvedPath;
            }
            catch (...)
            {
            }
        }
    }
    if (p.empty() && !r.path.empty())
    {
        // Resource paths are relative to a mount root, searched in mount order.
        p = ResolveAuthoredAssetPath(ctx, ownerFile, std::filesystem::path(r.path));
    }
    return p;
}

// A prefab or subscene instance whose [resource] file the load cannot read. The error belongs to
// `ownerFile` at the instance's line, which is where the load stopped. The message says which of the
// three causes it is, names the path the loader searched (relative to `projectRoot` when it lies
// inside it), names both lines involved (the instance and the [resource] that declares the path),
// and says what to change. The resolved absolute path goes to the Debug log only.
void ReportUnreadableResource(std::string_view kind, const SceneDoc::Resource& r,
                              const std::filesystem::path& resolvedPath,
                              const std::filesystem::path& projectRoot,
                              const std::filesystem::path& ownerFile, int instanceLine,
                              std::string* outError, std::filesystem::path* outErrorFile,
                              int* outErrorLine)
{
    const std::filesystem::path relative = RelativePathUnderRoot(resolvedPath, projectRoot);
    const std::string searched = (relative.empty() ? resolvedPath : relative).generic_string();
    const std::string instance = ToLowerAscii(kind) + " on line " + std::to_string(instanceLine);
    const std::string declaringLine = "line " + std::to_string(r.headerLine);
    const std::string uses = " The " + instance + " uses resource \"" + r.id + "\", which " +
                             declaringLine + " declares. ";
    const std::string orRemove = ", or remove the " + instance + ", then open the scene again.";
    // A resource that resolved to no file at all: name it as the scene spells it, the path or the
    // guid of a guid-only resource.
    const std::string named = r.path.empty() ? "guid " + r.guid : r.path;
    std::error_code ec;
    std::string message;
    if (resolvedPath.empty())
        message = std::string(kind) + " file not found: " + named + " matches no file in the project." + uses +
                  "Change " + declaringLine + " to name an existing " + ToLowerAscii(kind) + orRemove;
    else if (!std::filesystem::exists(resolvedPath, ec))
        message = std::string(kind) + " file not found at " + searched + "." + uses + "Restore the file, change " +
                  declaringLine + orRemove;
    else
        message = std::string(kind) + " file could not be read at " + searched + "." + uses +
                  "Make the file readable, change " + declaringLine + orRemove;

    // Resolution detail only: the message travels in the error record, and the
    // caller that owns the failed load logs it once.
    Logger::Log::Debug("Scene: the {} in '{}' resolved resource \"{}\" to '{}'.", instance, ownerFile.string(),
                       r.id, resolvedPath.string());
    if (outError)
        *outError = std::move(message);
    if (outErrorFile)
        *outErrorFile = ownerFile;
    if (outErrorLine)
        *outErrorLine = instanceLine;
}

std::string NotAPrefabMessage(const SceneDoc::PrefabInstanceSection& section)
{
    return "The prefab instance \"" + section.id + "\" on line " + std::to_string(section.headerLine) +
           " uses resource \"" + section.sourceResourceId + "\", which is a scene, not a prefab. Point the "
           "resource at a .prefab file, or place the scene with [subscene].";
}

std::string PrefabCycleMessage(const std::vector<std::filesystem::path>& chain, const std::filesystem::path& closing,
                               const SceneDoc::PrefabInstanceSection& section)
{
    std::string loop;
    for (const auto& file : chain)
        loop += file.filename().string() + " places ";
    loop += closing.filename().string();
    return "Prefab cycle: " + loop + ". Remove the prefab instance on line " + std::to_string(section.headerLine) +
           ", which closes the loop.";
}

// The root folder of an asset source, as the include bound compares it: as spelled, in the form in which two paths
// compare on this platform's default volume, and as the file system names it (`..` and links resolved), in the form
// in which two resolved paths compare. `onDisk` names a file in an error.
struct IncludeRoot
{
    std::filesystem::path spelledForm;
    std::filesystem::path onDisk;
    std::filesystem::path onDiskForm;
};

// The asset source roots that the resolver of `options` names. Empty when the read has no resolver.
static std::vector<IncludeRoot> IncludeRoots(const SceneReadOptions& options)
{
    std::vector<IncludeRoot> roots;
    if (!options.AssetResolver)
        return roots;
    for (const std::filesystem::path& root : options.AssetResolver->GetSourceRoots())
    {
        if (root.empty())
            continue;
        std::filesystem::path onDisk = FileSystem::PathAsOnDisk(root);
        std::filesystem::path onDiskForm = FoldPathCase(onDisk, kResolvedPathLetterCase);
        roots.push_back({FoldPathCaseForCompare(root.lexically_normal()), std::move(onDisk), std::move(onDiskForm)});
    }
    return roots;
}

// Where the file that an [include] names lies, once its `..` and links resolve.
enum class IncludePlace
{
    InSources,
    Outside,
    OutsideThroughALink,       // the path as spelled is in a source, so a link in it (a folder or the file) leads out
    Unresolved                 // the resolve does not reach a file that is there, or cannot tell whether one is there
};

// Whether `onDisk`, the resolve of `path`, names the file that a read of `path` opens; true when no file is there.
// A resolve that stops early keeps a part of the path, and a link in that part, unresolved.
static bool ResolveReachesFile(const std::filesystem::path& path, const std::filesystem::path& onDisk)
{
    std::error_code error;
    const std::filesystem::path named = std::filesystem::canonical(FileSystem::ExtendedLengthPath(onDisk), error);
    if (!error)
        return named == onDisk;
    std::filesystem::path extended;
    std::error_code existsError;
    return !std::filesystem::exists(FileSystem::SystemPathOf(path, extended), existsError) && !existsError;
}

// The place of the file at `path`, whose resolve is `onDisk`, against `roots`. A read with no root has no bound; a
// file that the resolve does not reach has no place, because the bound refuses what it cannot see. The part of
// `onDisk` that does not resolve (Windows, past the path limit) compares by kResolvedPathLetterCase.
static IncludePlace PlaceOfInclude(const std::filesystem::path& path, const std::filesystem::path& onDisk,
                                   const std::vector<IncludeRoot>& roots)
{
    if (roots.empty())
        return IncludePlace::InSources;
    if (!ResolveReachesFile(path, onDisk))
        return IncludePlace::Unresolved;
    const std::filesystem::path resolved = FoldPathCase(onDisk, kResolvedPathLetterCase);
    if (std::any_of(roots.begin(), roots.end(), [&resolved](const IncludeRoot& root)
                    { return !RelativePathUnderRoot(resolved, root.onDiskForm).empty(); }))
        return IncludePlace::InSources;
    const std::filesystem::path spelled = FoldPathCaseForCompare(path.lexically_normal());
    return std::any_of(roots.begin(), roots.end(), [&spelled](const IncludeRoot& root)
                       { return !RelativePathUnderRoot(spelled, root.spelledForm).empty(); })
               ? IncludePlace::OutsideThroughALink
               : IncludePlace::Outside;
}

// A file of an include chain: its path as the include names it, which the errors show, and its identity
// (IncludeIdentity), resolved once. The top file's identity is empty until the walk reaches its first include.
struct IncludeLink
{
    std::filesystem::path File;
    std::filesystem::path Identity;
};

// The include expansion of one document: the read's options, the files being expanded, outermost first, the
// identity of every file that an include of the document merged, and the asset source roots, taken at the first
// include: a document without an [include] reads no source list and no disk for them.
struct IncludeWalk
{
    const SceneReadOptions& options;
    std::optional<std::vector<IncludeRoot>> roots;
    std::vector<IncludeLink> chain;
    FastHashSet<std::string, StringHash, std::equal_to<>> merged;
};

// The most files one include chain holds, the top file included: a bound on a long chain of distinct files. A
// folder link to its own parent folder gives one file a new spelling at each level, but one identity, so the cycle
// check finds it at its first repeat.
constexpr std::size_t kMaxIncludeChainFiles = 32;

// The identity of a file in an include walk, from `onDisk`, the resolve of the path that the read opens: spellings
// of one file in another letter case, by another separator or through a link give one identity on every volume. A
// part that does not resolve compares by kResolvedPathLetterCase.
static std::filesystem::path IncludeIdentity(const std::filesystem::path& onDisk)
{
    return FoldPathCase(onDisk.lexically_normal(), kResolvedPathLetterCase);
}

// The position in `chain` of the file whose identity is `identity`, or the end of `chain`.
static std::vector<IncludeLink>::const_iterator FindInChain(const std::vector<IncludeLink>& chain,
                                                            const std::filesystem::path& identity)
{
    return std::find_if(chain.begin(), chain.end(),
                        [&identity](const IncludeLink& link) { return link.Identity == identity; });
}

// `file` as an include error names it: relative to the project root when the file is in it, else relative to the
// asset source root that holds it, else by its file name. The log keeps the text, so it names no other folder of
// the machine. The walk takes its roots before its first error.
static std::string IncludeErrorPath(const IncludeWalk& walk, const std::filesystem::path& file)
{
    if (const std::filesystem::path relative = RelativePathUnderRoot(file, walk.options.ProjectRoot); !relative.empty())
        return PathToUtf8(relative);
    if (walk.roots)
    {
        const std::filesystem::path onDisk = FileSystem::PathAsOnDisk(file);
        const std::filesystem::path onDiskForm = FoldPathCase(onDisk, kResolvedPathLetterCase);
        for (const IncludeRoot& root : *walk.roots)
        {
            const std::filesystem::path relative = RelativePathUnderRoot(onDiskForm, root.onDiskForm);
            if (relative.empty())
                continue;
            // The compare form can differ in letter case: the name takes as many trailing elements of `onDisk`. A
            // path iterator steps forward only.
            const auto skipped =
                std::distance(onDisk.begin(), onDisk.end()) - std::distance(relative.begin(), relative.end());
            std::filesystem::path named;
            std::ptrdiff_t index = 0;
            for (const std::filesystem::path& element : onDisk)
            {
                if (index++ >= skipped)
                    named /= element;
            }
            return PathToUtf8(named);
        }
    }
    return PathToUtf8(file.filename());
}

// The start of each error of the include `inc` of `includer`: "The [include] on line <n> of <includer> names
// <included>".
static std::string IncludeNames(const IncludeWalk& walk, const std::filesystem::path& includer,
                                const SceneDoc::Include& inc)
{
    return "The [include] on line " + std::to_string(inc.line) + " of " + IncludeErrorPath(walk, includer) +
           " names " + IncludeErrorPath(walk, inc.path);
}

// The files of the walk's chain from `first` on, then `last`: "A.scene includes B.scene includes C.scene".
static std::string IncludeChainText(const IncludeWalk& walk, std::vector<IncludeLink>::const_iterator first,
                                    const std::filesystem::path& last)
{
    std::string text;
    for (auto link = first; link != walk.chain.end(); ++link)
        text += IncludeErrorPath(walk, link->File) + " includes ";
    return text + IncludeErrorPath(walk, last);
}

static std::string IncludeCycleMessage(const IncludeWalk& walk, std::vector<IncludeLink>::const_iterator first,
                                       const std::filesystem::path& closing, const std::string& includer, int line)
{
    return "Include cycle: " + IncludeChainText(walk, first, closing) + ". Remove the [include] on line " +
           std::to_string(line) + " of " + includer + ", which closes the loop.";
}

// The error of the include `inc` of `includer` whose file is at `place`, not in the asset sources.
static std::string IncludePlaceMessage(const IncludeWalk& walk, const std::filesystem::path& includer,
                                       const SceneDoc::Include& inc, IncludePlace place)
{
    if (place == IncludePlace::Unresolved)
        return IncludeNames(walk, includer, inc) +
               ", whose place on disk cannot be resolved, so the load cannot tell whether it is in the project's "
               "assets or its packages. Name a file in the project's assets or in a package by a path that goes "
               "through no link, or remove the [include], then load again.";
    return IncludeNames(walk, includer, inc) +
           (place == IncludePlace::OutsideThroughALink
                ? ", which leads through a link to " +
                      IncludeErrorPath(walk, FileSystem::PathAsOnDisk(inc.path)) + ", outside"
                : std::string(", which is outside")) +
           " the project's assets and its packages. Move the file into the project's assets or into a package, or "
           "remove the [include], then load again.";
}

// Expands the includes of `doc`, the file `ownerFile`, whose identity is `ownerIdentity`: empty for the top file,
// which the walk resolves at its first include.
static bool ExpandIncludes(const std::filesystem::path& ownerFile, const std::filesystem::path& ownerIdentity,
                           SceneDoc& doc, IncludeWalk& walk, std::string* outError, std::filesystem::path* outErrorFile,
                           int* outErrorLine)
{
    walk.chain.push_back({ownerFile.lexically_normal(), ownerIdentity});
    for (const auto& inc : doc.includes)
    {
        if (!walk.roots)
            walk.roots = IncludeRoots(walk.options);
        if (walk.chain.back().Identity.empty())
            walk.chain.back().Identity = IncludeIdentity(FileSystem::PathAsOnDisk(ownerFile));
        const std::filesystem::path onDisk = FileSystem::PathAsOnDisk(inc.path);
        if (const IncludePlace place = PlaceOfInclude(inc.path, onDisk, *walk.roots); place != IncludePlace::InSources)
        {
            if (outError)
                *outError = IncludePlaceMessage(walk, ownerFile, inc, place);
            if (outErrorFile)
                *outErrorFile = ownerFile;
            if (outErrorLine)
                *outErrorLine = inc.line;
            return false;
        }
        const std::filesystem::path includedPath = inc.path.lexically_normal();
        const std::filesystem::path identity = IncludeIdentity(onDisk);
        if (const auto first = FindInChain(walk.chain, identity); first != walk.chain.end())
        {
            if (outError)
                *outError = IncludeCycleMessage(walk, first, includedPath,
                                                IncludeErrorPath(walk, ownerFile), inc.line);
            if (outErrorFile)
                *outErrorFile = ownerFile;
            if (outErrorLine)
                *outErrorLine = inc.line;
            return false;
        }
        if (walk.chain.size() >= kMaxIncludeChainFiles)
        {
            if (outError)
                *outError = IncludeNames(walk, ownerFile, inc) + ", past the limit of " +
                            std::to_string(kMaxIncludeChainFiles) + " files in one include chain: " +
                            IncludeChainText(walk, walk.chain.begin(), includedPath) +
                            ". Each file of the chain is a different file: include the shared files from fewer "
                            "levels.";
            if (outErrorFile)
                *outErrorFile = ownerFile;
            if (outErrorLine)
                *outErrorLine = inc.line;
            return false;
        }
        // A file that two includes of the document name is merged once, so its sections exist once.
        if (!walk.merged.insert(PathToUtf8(identity)).second)
            continue;

        std::string text;
        if (!ReadTextFile(inc.path, text))
        {
            if (outError)
                *outError = IncludeNames(walk, ownerFile, inc) +
                            ", which cannot be read. Restore the file, or remove the [include], then load again.";
            if (outErrorFile)
                *outErrorFile = ownerFile;
            if (outErrorLine)
                *outErrorLine = inc.line;
            return false;
        }

        SceneDoc included{};
        std::string err;
        int parseLine = 0;
        if (!ParseDocument(inc.path, text, included, &err, &parseLine))
        {
            if (err.ends_with(kThenLoadAgain))
                err.resize(err.size() - kThenLoadAgain.size());
            if (outError)
                *outError = IncludeNames(walk, ownerFile, inc) + ", which cannot be parsed: " + err +
                            ". Correct the file, or remove the [include], then load again.";
            if (outErrorFile)
                *outErrorFile = parseLine != 0 ? inc.path : ownerFile;
            if (outErrorLine)
                *outErrorLine = parseLine != 0 ? parseLine : inc.line;
            return false;
        }

        // Spec: includes only merge resources/embeds (no entities/prefabs/subscenes).
        if (!included.entities.empty() || !included.prefabInstances.empty() || !included.subscenes.empty())
        {
            const int ln = !included.entities.empty() ? included.entities.front().headerLine :
                           !included.prefabInstances.empty() ? included.prefabInstances.front().headerLine :
                                                                  included.subscenes.front().headerLine;
            if (outError)
                *outError = IncludeNames(walk, ownerFile, inc) + ", which has entity content on line " +
                            std::to_string(ln) +
                            ": an [include] merges only [resource] and [embed] sections. Move that content into a "
                            "scene or prefab file, or remove the [include].";
            if (outErrorFile)
                *outErrorFile = inc.path;
            if (outErrorLine)
                *outErrorLine = ln;
            return false;
        }

        if (!ExpandIncludes(inc.path, identity, included, walk, &err, outErrorFile, outErrorLine))
        {
            if (outError)
                *outError = err;
            return false;
        }
        doc.includedFiles.push_back(inc.path);
        doc.includedFiles.insert(doc.includedFiles.end(), included.includedFiles.begin(), included.includedFiles.end());

        // Merge resources
        for (auto& kv : included.resources)
        {
            const std::string& id = kv.first;
            if (doc.resources.find(id) != doc.resources.end())
            {
                if (outError)
                    *outError = IncludeNames(walk, ownerFile, inc) + ", which declares [resource] id \"" + id +
                                "\" again: " + IncludeErrorPath(walk, ownerFile) +
                                " or an earlier include already declares it. Rename the id in one of the files, or "
                                "remove one [include].";
                if (outErrorFile)
                    *outErrorFile = ownerFile;
                if (outErrorLine)
                    *outErrorLine = inc.line;
                return false;
            }
            doc.resources.emplace(id, std::move(kv.second));
        }

        // Merge embeds
        for (auto& kv : included.embeds)
        {
            const std::string& id = kv.first;
            if (doc.embeds.find(id) != doc.embeds.end())
            {
                if (outError)
                    *outError = IncludeNames(walk, ownerFile, inc) + ", which declares [embed] id \"" + id +
                                "\" again: " + IncludeErrorPath(walk, ownerFile) +
                                " or an earlier include already declares it. Rename the id in one of the files, or "
                                "remove one [include].";
                if (outErrorFile)
                    *outErrorFile = ownerFile;
                if (outErrorLine)
                    *outErrorLine = inc.line;
                return false;
            }
            doc.embeds.emplace(id, std::move(kv.second));
        }
    }

    walk.chain.pop_back();
    return true;
}

bool ExpandDocumentIncludes(const std::filesystem::path& file, const SceneReadOptions& options, SceneDoc& doc,
                            std::string* outError, std::filesystem::path* outErrorFile, int* outErrorLine)
{
    IncludeWalk walk{options, std::nullopt, {}, {}};
    return ExpandIncludes(file, {}, doc, walk, outError, outErrorFile, outErrorLine);
}

// Whether a save would emit a line for this field at all. False when the component emits none (it
// failed to materialize, or the serializer omits the value), which is the loader's signal that there
// is nothing for a save to substitute the authored text into — so the text cannot be preserved.
static bool FieldHasSerializedLine(const ECS::World& world, ECS::EntityHandle h,
                                   const ISceneComponentSchema& schema,
                                   const std::string& loweredProp)
{
    const SceneWriteContext stubCtx = SceneWriteContext::WithoutWorld();
    std::vector<std::string> lines;
    schema.Serialize(world, h, stubCtx, lines);
    for (const std::string& l : lines)
    {
        std::string comp, prop, value;
        if (ParseComponentLine(l, comp, prop, value) && prop == loweredProp)
            return true;
    }
    return false;
}

// Where a reflected field lives inside its component, matched case-insensitively against the
// authored property key. Size 0 means the component has no reflected field table entry for it (a
// hand-written schema), which sends the override to the serialized-string tier instead.
static bool FindReflectedFieldSpan(ECS::ComponentTypeId typeId, const std::string& loweredProp,
                                   std::uint32_t& outOffset, std::uint32_t& outSize)
{
    outOffset = 0;
    outSize = 0;
    if (typeId == 0)
        return false;
    for (const ECS::FieldInfo& f : ECS::ComponentFieldRegistry::Get(typeId))
    {
        if (ToLowerAscii(std::string(f.Name)) != loweredProp)
            continue;
        outOffset = f.Offset;
        outSize = f.Size;
        return f.Size != 0;
    }
    return false;
}

// The load-report message of the entity field `component`.`field` whose line names the id `id`, which
// the id map of the apply did not hold. The field reads back empty; the caller says what a save does.
static std::string UnknownEntityMessage(std::string_view component, std::string_view field, std::string_view id)
{
    return std::format("{}.{} names the entity '{}', which was not found when the line applied, so the field is "
                       "empty: set the field to an entity of the scene, or clear it",
                       component, field, id);
}

// Records in `namedEntities` the entity that the quoted `value` names in the load's scope (`ctx`), so
// that an apply after the load resolves the value as this load would.
static void RecordNamedEntity(const SceneReadContext& ctx, std::string_view value,
                              std::vector<std::pair<std::string, ECS::EntityHandle>>& namedEntities)
{
    std::string id;
    ECS::EntityHandle named;
    if (ctx.EntityIdMap && ParseQuotedString(value, id) && !id.empty() &&
        TryResolveEntityReference(ctx, value, named) && named.IsValid())
        namedEntities.emplace_back(std::move(id), named);
}

// The load report's message for a kept line whose field the component `typeId` does not have, with the
// field whose name is nearest when one is near.
static std::string KeptUnknownFieldMessage(ECS::ComponentTypeId typeId, std::string_view component,
                                           std::string_view field)
{
    return std::format("{} has no field named '{}'{}: a save keeps the line, and the value applies when the module "
                       "that owns {} adds that field. If the name is wrong, correct the spelling or delete the line",
                       component, field, NearestFieldSuffix(typeId, field), component);
}

// Keeps `field` in the world's preserved fields, in the place of a kept line of the same field.
static void KeepAwaitedField(ECS::World& world, ECS::EntityHandle h, ECS::PreservedField field)
{
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    if (ECS::PreservedField* existing = store.FindAwaitedField(h, field.TypeId, field.Field))
        *existing = std::move(field);
    else
        store.AddField(h, std::move(field));
}

void KeepUnappliedLine(ECS::World& world, ECS::EntityHandle entity, ECS::PreservedField line)
{
    line.AwaitsField = false;
    // The fallback is the field's bytes now, after the apply: a later write to the field changes them.
    if (FindReflectedFieldSpan(line.TypeId, ToLowerAscii(line.Field), line.FieldOffset, line.FieldSize))
    {
        std::vector<std::uint8_t> fallback;
        if (ECS::CapturePreservedFieldBytes(world, entity, line, fallback))
            line.FallbackBytes = std::move(fallback);
        else
            line.FieldSize = 0;
    }
    world.GetUnresolvedComponents().AddField(entity, std::move(line));
}

// Records each line that names no field of its component in the load report. The line is also kept
// when a reloadable module owns the component and the entity holds it: a save writes it back.
// An engine component cannot gain a field in a session, so a save drops its line.
static void KeepUnknownFields(ECS::World& world, const SceneReadContext& ctx,
                              const std::vector<std::string>& unknownFields,
                              const SceneDoc::ComponentProps& comp, const std::string& entityId,
                              const std::filesystem::path& ownerFile, ECS::EntityHandle h,
                              ECS::ComponentTypeId typeId, SceneDegradation* degradation)
{
    const std::string& authoredComp = !comp.originalName.empty() ? comp.originalName : comp.name;
    for (const std::string& key : unknownFields)
    {
        const auto prop = std::find_if(comp.props.begin(), comp.props.end(),
                                       [&key](const auto& propKv) { return propKv.first == key; });
        const bool authored = prop != comp.props.end();
        const std::string authoredProp =
            authored && !prop->second.originalKey.empty() ? prop->second.originalKey : key;
        const bool kept = authored && ECS::ComponentRegistry::IsOwnedByReloadableModule(typeId) &&
                          world.HasComponent(h, typeId);
        if (kept)
        {
            ECS::PreservedField field;
            field.Component = authoredComp;
            field.Field = authoredProp;
            field.RawText = prop->second.value;
            field.TypeId = typeId;
            field.AwaitsField = true;
            RecordNamedEntity(ctx, field.RawText, field.NamedEntities);
            KeepAwaitedField(world, h, std::move(field));
        }
        if (degradation)
            degradation->skips.push_back(SceneDegradation::Skip{
                entityId, authoredComp, authoredProp,
                kept ? KeptUnknownFieldMessage(typeId, authoredComp, authoredProp)
                     : UnknownFieldMessage(authoredComp, authoredProp),
                ownerFile, authored ? prop->second.line : 0, kept, h, typeId});
    }
}

// The most of an unread line a load-report row quotes; the file and line point at the rest.
constexpr std::size_t kMaxQuotedLineBytes = 80;

// The start of `text` a row quotes: the whole line when it is short, else its first
// kMaxQuotedLineBytes bytes, cut before a UTF-8 continuation byte, and "...".
static std::string QuoteUnreadLine(const std::string& text)
{
    if (text.size() <= kMaxQuotedLineBytes)
        return text;
    std::size_t cut = kMaxQuotedLineBytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u)
        --cut;
    return text.substr(0, cut) + "...";
}

// Record each body line the parser could not read as an assignment, then put the entity's rows,
// from `firstRow` on, in line order. A save drops an unread line.
void RecordUnreadLines(const SceneDoc::UnreadLines& unreadLines, const std::string& entityId,
                       const std::filesystem::path& ownerFile, ECS::EntityHandle h,
                       std::size_t firstRow, SceneDegradation* degradation)
{
    if (!degradation)
        return;
    for (const auto& [line, text] : unreadLines)
        degradation->skips.push_back(SceneDegradation::Skip{
            entityId, {}, {},
            "'" + QuoteUnreadLine(text) +
                "' is not an assignment: write it as Component.field = value, or delete the line",
            ownerFile, line, /*preserved=*/false, h});
    std::stable_sort(degradation->skips.begin() + static_cast<std::ptrdiff_t>(firstRow), degradation->skips.end(),
                     [](const SceneDegradation::Skip& a, const SceneDegradation::Skip& b)
                     { return a.line < b.line; });
}

// Records the row of `line`, a line of `component` that the load did not apply, with `message`, and keeps the line's
// text for a save that writes the line's field. The field holds now what the load gave it in place of the line.
static void KeepRefusedLine(ECS::World& world, const ISceneComponentSchema& schema, ECS::EntityHandle entity,
                            ECS::ComponentTypeId typeId, const SceneDoc::ComponentProps& component,
                            const std::pair<std::string, SceneDoc::PropValue>& line, std::string message,
                            const std::string& entityId, const std::filesystem::path& ownerFile,
                            SceneDegradation* degradation)
{
    const auto& [property, authored] = line;
    const std::string& authoredComponent = !component.originalName.empty() ? component.originalName : component.name;
    const std::string authoredProperty = !authored.originalKey.empty() ? authored.originalKey : property;

    ECS::PreservedField kept;
    kept.Component = authoredComponent;
    kept.Field = authoredProperty;
    kept.RawText = authored.value;
    kept.TypeId = ECS::ComponentFieldRegistry::FindByName(component.name);

    // The fallback is a byte range of this field alone, so nothing that happens to the entity or its neighbors
    // afterwards disturbs it. A component with no reflected field table leaves FieldSize 0 and falls to the string
    // tier, whose sample can only be taken later, from a real save context.
    if (FindReflectedFieldSpan(kept.TypeId, property, kept.FieldOffset, kept.FieldSize))
    {
        std::vector<std::uint8_t> fallback;
        if (ECS::CapturePreservedFieldBytes(world, entity, kept, fallback))
            kept.FallbackBytes = std::move(fallback);
        else
            kept.FieldSize = 0; // component absent or shorter than its table claims
    }

    // No line to substitute into means the text cannot survive a save; say so in the census
    // rather than implying a round-trip that will not happen.
    const bool preserved = kept.TypeId != 0 && FieldHasSerializedLine(world, entity, schema, property);
    if (preserved)
        world.GetUnresolvedComponents().AddField(entity, std::move(kept));

    if (degradation)
        degradation->skips.push_back(SceneDegradation::Skip{entityId, authoredComponent, authoredProperty,
                                                            std::move(message), ownerFile, authored.line, preserved,
                                                            entity, typeId});
}

// Apply one component's authored properties, tolerating individual failures.
//
// The grouped apply runs first and is the only path a clean scene takes. When it fails, the lines that the schema
// refuses from their keys alone (FindLinesRefusedByKey) get a row each and the other lines apply as a block; else each
// line applies alone, and a line that fails gets a row and keeps its text for a save that writes its field.
//
// Re-applying individually is what makes the good data survive: the grouped apply parses into a
// scratch byte buffer and discards it on the first bad value, so a single unknown enumerator would
// otherwise cost the component EVERY one of its fields, not just the offending one.
static void ApplyComponentPropertiesTolerantly(ECS::World& world, const SceneReadContext& ctx,
                                               const ISceneComponentSchema& schema, ECS::EntityHandle h,
                                               ECS::ComponentTypeId typeId, const SceneDoc::ComponentProps& comp,
                                               const std::string& entityId,
                                               const std::filesystem::path& ownerFile,
                                               SceneDegradation* degradation)
{
    std::vector<std::pair<std::string_view, std::string_view>> pairs;
    pairs.reserve(comp.props.size());
    for (const auto& propKv : comp.props)
        pairs.emplace_back(propKv.first, propKv.second.value);

    // A property name the component has no field for comes back through ctx.UnknownFields and goes
    // to the load report (KeepUnknownFields); the rest of the block still applies. An entity id that
    // names no entity of the scene comes back through ctx.UnknownEntityIds, and the pass below finds its line.
    std::vector<std::string> unknownFields;
    std::vector<std::string> unknownEntityIds;
    ctx.UnknownFields = &unknownFields;
    ctx.UnknownEntityIds = &unknownEntityIds;
    std::string err;
    std::size_t failedIndex = 0;
    if (schema.ApplyProperties(world, h, ctx, pairs, &err, &failedIndex) && unknownEntityIds.empty())
    {
        ctx.UnknownFields = nullptr;
        ctx.UnknownEntityIds = nullptr;
        KeepUnknownFields(world, ctx, unknownFields, comp, entityId, ownerFile, h, typeId, degradation);
        return;
    }

    // A group refused for the keys of its lines read no value and wrote nothing. The block without the refused
    // lines holds no line that the schema refuses by key, so the call below goes one level down only. Each refused
    // line gets its row and its kept text after that call, when its field holds what the load gave it.
    std::string refusal;
    if (const std::vector<std::size_t> refused = schema.FindLinesRefusedByKey(pairs, &refusal); !refused.empty())
    {
        ctx.UnknownFields = nullptr;
        ctx.UnknownEntityIds = nullptr;
        SceneDoc::ComponentProps withoutRefused{comp.name, comp.originalName, {}};
        for (std::size_t index = 0; index < comp.props.size(); ++index)
        {
            if (std::ranges::find(refused, index) == refused.end())
                withoutRefused.props.push_back(comp.props[index]);
        }
        ApplyComponentPropertiesTolerantly(world, ctx, schema, h, typeId, withoutRefused, entityId, ownerFile,
                                           degradation);
        for (const std::size_t index : refused)
            KeepRefusedLine(world, schema, h, typeId, comp, comp.props[index], refusal, entityId, ownerFile,
                            degradation);
        return;
    }

    // The grouped apply stopped at a malformed value or met an unknown entity id; the pass below meets
    // every unknown name again.
    unknownFields.clear();
    const std::string& authoredComp = !comp.originalName.empty() ? comp.originalName : comp.name;
    for (const auto& propKv : comp.props)
    {
        unknownEntityIds.clear();
        std::string propErr;
        const bool applied = schema.ApplyProperty(world, h, ctx, propKv.first, propKv.second.value, &propErr);
        if (applied && unknownEntityIds.empty())
            continue;
        if (applied)
            propErr = UnknownEntityMessage(
                authoredComp, !propKv.second.originalKey.empty() ? propKv.second.originalKey : propKv.first,
                unknownEntityIds.front());
        KeepRefusedLine(world, schema, h, typeId, comp, propKv, std::move(propErr), entityId, ownerFile, degradation);
    }
    ctx.UnknownFields = nullptr;
    ctx.UnknownEntityIds = nullptr;
    KeepUnknownFields(world, ctx, unknownFields, comp, entityId, ownerFile, h, typeId, degradation);
}

// Records in `kept` the entity that each quoted value of its lines names in the load's scope (`ctx`),
// so that an apply after the type registers resolves the value as this load would.
static void RecordNamedEntities(const SceneReadContext& ctx, ECS::PreservedComponent& kept)
{
    for (const auto& [property, value] : kept.Props)
        RecordNamedEntity(ctx, value, kept.NamedEntities);
}

// A component block whose name resolves to no schema. Three cases, told apart through the field
// registry: a name resolving to no registered type is genuinely unknown (a user module not loaded
// yet, or a foreign component) -> PRESERVE verbatim so a save round-trips it and the editor
// re-applies it once the type registers; a registered [DoNotSerialize] type (worldtransform,
// meshgpudata) -> DROP; a reflected type a hand-written schema writes under another token (a
// SplineComponent block beside the Spline block, both written by a build whose reflection fallback
// did not know the token owned the type) -> DROP with a warning, since the token's block carries the
// data and the next save no longer emits this one.
void PreserveOrDropUnhandledComponent(ECS::World& world, const SceneReadContext& ctx, ECS::EntityHandle h,
                                      const SceneDoc::ComponentProps& comp,
                                      const std::string& entityId,
                                      const std::filesystem::path& ownerFile)
{
    const std::string& compName = comp.name;
    // Preservation and messages echo the AUTHORED spelling: the lowered form is a matching key,
    // and re-emitting it would case-normalize the user's file.
    const std::string& authoredName = !comp.originalName.empty() ? comp.originalName : compName;
    const ECS::ComponentTypeId tid = ECS::ComponentFieldRegistry::FindByName(compName);
    if (tid == 0)
    {
        ECS::PreservedComponent pc;
        pc.Name = authoredName;
        pc.Props.reserve(comp.props.size());
        for (const auto& propKv : comp.props)
            pc.Props.emplace_back(!propKv.second.originalKey.empty() ? propKv.second.originalKey
                                                                     : propKv.first,
                                  propKv.second.value);
        RecordNamedEntities(ctx, pc);
#if GE_ENABLE_SCRIPTING
        Logger::Log::Warning("Scene: no registered type is named '{}' (on '{}'): its values are kept and "
                             "applied when a module that registers it loads; until then it does nothing, and if "
                             "no module does, remove it from the scene",
                             pc.Name, entityId);
#else
        // A C# component can never register in a build without C# scripting, so "remove it"
        // would delete authored data a scripting build still reads.
        Logger::Log::Warning("Scene: no registered type is named '{}' (on '{}'): its values are kept in the scene "
                             "and it does nothing in this build, which has no C# scripting. A C# component: open "
                             "the scene in an editor built with scripting to edit it. A native component: it "
                             "applies when a module that registers it loads",
                             pc.Name, entityId);
#endif
        world.GetUnresolvedComponents().Add(h, std::move(pc));
        return;
    }
    if (ECS::ComponentFieldRegistry::IsComponentDoNotSerialize(tid))
    {
        Logger::Log::Debug("Scene: dropping non-serializable component '{}' in '{}'", compName,
                           ownerFile.string());
        return;
    }
    const ISceneComponentSchema* owner = SceneSchemaRegistry::FindForComponentType(tid);
    Logger::Log::Warning("Scene: dropping '{}' on '{}' in '{}': this build saves the component as '{}', "
                         "whose block carries its data; resave the scene to clear the stale block",
                         authoredName, entityId, ownerFile.string(),
                         owner ? owner->GetComponentName() : std::string_view{});
}

// The key of the line that carries a component's switch, "Token.enabled = false". The parser
// lowercases keys, so "Token.Enabled" reads the same.
constexpr std::string_view kComponentSwitchKey = "enabled";

// Applies one authored component block. A component that switches through its
// ECS::ComponentDisabled tag (ComponentRegistry::SwitchesThroughDisabledTag) has its switch line
// taken out before the schema sees the block and applied once the component exists, so every
// schema reads the switch the same way and none has to know about it. A switch line whose value
// is not a bool stays in the block for the schema to refuse and the census to record. A block
// with no properties, or none left once the switch line is out, adds the component's defaults.
void ApplyComponentBlock(ECS::World& world, const SceneReadContext& ctx,
                         const ISceneComponentSchema& schema, ECS::EntityHandle h,
                         const SceneDoc::ComponentProps& authored, const std::string& entityId,
                         const std::filesystem::path& ownerFile, int headerLine,
                         SceneDegradation* degradation)
{
    const ECS::ComponentTypeId typeId = SceneSchemaRegistry::ComponentTypeForSchema(schema);
    std::optional<bool> enabled;
    SceneDoc::ComponentProps withoutSwitch;
    const SceneDoc::ComponentProps* block = &authored;
    if (ECS::ComponentRegistry::SwitchesThroughDisabledTag(typeId))
    {
        for (std::size_t i = 0; i < authored.props.size(); ++i)
        {
            if (authored.props[i].first != kComponentSwitchKey)
                continue;
            SceneValue parsed;
            if (ParseValue(authored.props[i].second.value, parsed) && parsed.Kind == SceneValueKind::Bool)
            {
                enabled = parsed.BoolValue;
                withoutSwitch = authored;
                withoutSwitch.props.erase(withoutSwitch.props.begin() + static_cast<std::ptrdiff_t>(i));
                block = &withoutSwitch;
            }
            break;
        }
    }

    // A block with no properties adds the component's defaults, and so does a block whose switch
    // line was taken: the switch is the component's own state, so the component exists even when
    // every other line of its block is refused, and a refused line has a component to be
    // preserved against. Only a block nothing else will materialize records the failure as a
    // drop — a component that cannot even be default-constructed has no text to preserve.
    if (block->props.empty() || (enabled && !world.HasComponent(h, typeId)))
    {
        std::string addErr;
        if (!schema.AddDefault(world, h, &addErr) && block->props.empty() && degradation)
            degradation->skips.push_back(SceneDegradation::Skip{
                entityId, !authored.originalName.empty() ? authored.originalName : authored.name, {},
                addErr, ownerFile, headerLine, /*preserved=*/false, h});
    }
    if (!block->props.empty())
        ApplyComponentPropertiesTolerantly(world, ctx, schema, h, typeId, *block, entityId, ownerFile, degradation);

    if (enabled && world.HasComponent(h, typeId))
        world.SetComponentEnabledImmediate(h, typeId, *enabled);
}

// Fills an absent or empty Name from `fallbackName` (the scene id, or the prefab's local id) through
// the Name schema. An auto-generated id (e_123) gets no Name: the hierarchy shows "Entity <id>". An
// empty `fallbackName` asks for no name.
void ApplyFallbackName(ECS::World& world, const SceneReadContext& ctx, ECS::EntityHandle h,
                       std::string_view fallbackName, const std::string& entityId)
{
    if (fallbackName.empty() || LooksLikeAutoGeneratedNumericSceneId(fallbackName))
        return;
    const auto* nameSchema = SceneSchemaRegistry::Find("Name");
    if (!nameSchema || nameSchema->IsPresent(world, h))
        return;
    std::string err;
    const std::string quotedId = "\"" + std::string(fallbackName) + "\"";
    if (!nameSchema->ApplyProperty(world, h, ctx, "value", quotedId, &err))
    {
        // Soft-fail: a malformed id at this point would mean the entity loads without a Name
        // fallback. Log and continue.
        Logger::Log::Warning("Scene: failed to set fallback Name for '{}': {}", entityId, err);
    }
}

// Applies every component authored on one entity. Cannot fail: a component or property this binary
// cannot apply is recorded in `degradation` and skipped, never propagated as a load failure.
void ApplyEntityComponents(ECS::World& world,
                           const SceneReadContext& ctx,
                           const std::filesystem::path& ownerFile,
                           ECS::EntityHandle h,
                           const SceneDoc::Entity& e,
                           const std::string& entityId,
                           std::string_view fallbackName,
                           SceneDegradation* degradation)
{
    const std::size_t firstRow = degradation ? degradation->skips.size() : 0;
    for (const auto& comp : e.components)
    {
        const std::string& compName = comp.name;
        const auto* schema = SceneSchemaRegistry::Find(compName);
        if (!schema)
        {
            PreserveOrDropUnhandledComponent(world, ctx, h, comp, entityId, ownerFile);
            continue;
        }

        ApplyComponentBlock(world, ctx, *schema, h, comp, entityId, ownerFile, e.headerLine, degradation);
    }
    RecordUnreadLines(e.unreadLines, entityId, ownerFile, h, firstRow, degradation);

    ApplyFallbackName(world, ctx, h, fallbackName, entityId);
}

// Creates the scene's own entities with their ids and scene identities, before any line applies, so
// that a line can name any of them, ahead of it or behind it.
static bool CreateSceneEntities(ECS::World& world,
                                const std::filesystem::path& ownerFile,
                                const SceneDoc& doc,
                                const std::string& idPrefix,
                                Instantiated& out,
                                std::string* outError,
                                std::filesystem::path* outErrorFile,
                                int* outErrorLine)
{
    for (const auto& e : doc.entities)
    {
        const std::string fullId = idPrefix.empty() ? e.id : (idPrefix + e.id);
        ECS::EntityHandle h = world.CreateEntity();
        if (!h.IsValid())
        {
            if (outError)
                *outError = "The entity \"" + fullId + "\" is not created: " + world.DescribeCreateRefusal();
            if (outErrorFile)
                *outErrorFile = ownerFile;
            if (outErrorLine)
                *outErrorLine = e.headerLine;
            return false;
        }
        out.created.push_back(h);
        out.idToEntity[fullId] = h;
        world.AddComponentImmediate(h, MakeTag(fullId));
    }
    return true;
}

// Applies the component lines and the parent links of the entities that CreateSceneEntities made, from
// out.created[firstCreated] on. It runs after the scene's prefab instances are placed, so an entity
// field or a parent that names an instance member resolves against out.idToEntity like any other id.
static bool ApplySceneEntities(ECS::World& world,
                               const SceneReadContext& ctx,
                               const std::filesystem::path& ownerFile,
                               const SceneDoc& doc,
                               const std::string& idPrefix,
                               std::size_t firstCreated,
                               Instantiated& out,
                               std::string* outError,
                               std::filesystem::path* outErrorFile,
                               int* outErrorLine,
                               SceneDegradation* degradation)
{
    SceneReadContext applyCtx = ctx;
    applyCtx.EntityIdMap = &out.idToEntity;
    applyCtx.EntityIdPrefix = idPrefix;
    for (size_t i = 0; i < doc.entities.size(); ++i)
    {
        const SceneDoc::Entity& e = doc.entities[i];
        const std::string fullId = idPrefix.empty() ? e.id : (idPrefix + e.id);
        ApplyEntityComponents(world, applyCtx, ownerFile, out.created[firstCreated + i], e, fullId, fullId,
                              degradation);
    }

    for (size_t i = 0; i < doc.entities.size(); ++i)
    {
        const SceneDoc::Entity& e = doc.entities[i];
        const ECS::EntityHandle h = out.created[firstCreated + i];
        if (!e.parent)
        {
            world.RemoveComponentImmediate<Components::Parent>(h);
            continue;
        }
        const std::string parentId = idPrefix + *e.parent;
        auto it = out.idToEntity.find(parentId);
        if (it == out.idToEntity.end())
        {
            if (outError)
                *outError = "Missing parent '" + parentId + "'";
            if (outErrorFile)
                *outErrorFile = ownerFile;
            if (outErrorLine)
                *outErrorLine = e.headerLine;
            return false;
        }
        Components::Parent p{};
        p.Entity = it->second;
        world.AddComponentImmediate(h, p);
    }
    return true;
}

// Joins a path or an address and an id with '.'; an empty head leaves the id alone.
std::string JoinPath(std::string_view head, std::string_view id)
{
    if (head.empty())
        return std::string(id);
    if (id.empty())
        return std::string(head);
    std::string joined;
    joined.reserve(head.size() + 1 + id.size());
    joined.append(head).append(1, '.').append(id);
    return joined;
}

// The last id of a path or of a scene identity: the text after '~' in the hashed form, else after
// the last '.'.
std::string_view LastIdOf(std::string_view pathOrTag)
{
    if (const std::size_t tilde = pathOrTag.rfind('~'); tilde != std::string_view::npos)
        return pathOrTag.substr(tilde + 1);
    if (const std::size_t dot = pathOrTag.rfind('.'); dot != std::string_view::npos)
        return pathOrTag.substr(dot + 1);
    return pathOrTag;
}

// The scene identity of the entity at `path` (the instance id and the entity's address, joined by
// '.'): the path itself when SceneEntityTag holds it, else 16 hex digits of the path's hash, '~'
// and the entity's own id.
std::string SceneTagForPath(std::string_view path)
{
    if (path.size() <= kMaxSceneTagLength)
        return std::string(path);
    return std::format("{:016x}~{}", Hashing::Fnv1a64(path), LastIdOf(path));
}

// True when `tag` is the scene identity of an entity inside a prefab instance.
bool IsMemberTag(std::string_view tag)
{
    return tag.find_first_of(".~") != std::string_view::npos;
}

std::string DescribeEntity(const ECS::World& world, ECS::EntityHandle entity)
{
    if (const auto* name = world.GetComponent<Components::Name>(entity); name && name->value[0] != '\0')
        return std::string(name->View());
    return "entity " + entity.ToString();
}

// A context that resolves resource paths, with no world and no document tables.
static SceneReadContext MakeResolveContext(const SceneReadOptions& options)
{
    SceneReadContext context{};
    context.Resolver = options.AssetResolver;
    context.AssetRoot = !options.AssetRootOverride.empty()
                            ? options.AssetRootOverride
                            : (context.Resolver ? context.Resolver->GetAssetRoot() : std::filesystem::path{});
    return context;
}

// The tables a document's lines resolve against: its resources and its embeds. A file that a read
// recorded keeps the resource paths that the read resolved.
SceneReadContext MakeDocumentLoadContext(ECS::World& world, const std::filesystem::path& file,
                                         const SceneDoc& doc, const SceneLoadOptions& options)
{
    SceneReadContext ctx = MakeResolveContext(options.Read);
    ctx.SceneFile = &file;
    ctx.TargetWorld = &world;
    ctx.EmbedMaterializer = options.EmbedMaterializer;
    ctx.ResourceAbsPathById.reserve(doc.resources.size());
    ctx.ResourceGuidById.reserve(doc.resources.size());
    for (const auto& kv : doc.resources)
    {
        const std::filesystem::path* recorded = doc.resolvedResourcePaths.Find(kv.first);
        ctx.ResourceAbsPathById[kv.first] = recorded ? *recorded : ResolveResourcePath(ctx, file, kv.second);
        ctx.ResourceGuidById[kv.first] = kv.second.guid;
    }
    ctx.EmbedsById.reserve(doc.embeds.size());
    for (const auto& kv : doc.embeds)
    {
        SceneReadContext::EmbedDef e{};
        e.Type = kv.second.type;
        e.Guid = kv.second.guid;
        e.Properties.reserve(kv.second.properties.size());
        for (const auto& pkv : kv.second.properties)
            e.Properties[pkv.first] = pkv.second.value;
        ctx.EmbedsById.emplace(kv.first, std::move(e));
    }
    return ctx;
}

static void ApplyOffsetToRoots(ECS::World& world, const Instantiated& inst, const Mathematics::Vector3& offset)
{
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> createdIds;
    createdIds.reserve(inst.created.size());
    for (auto h : inst.created)
        createdIds.insert(h);

    for (auto h : inst.created)
    {
        auto* parent = world.GetComponent<Components::Parent>(h);
        const bool hasLocalParent = parent && parent->Entity.IsValid() && createdIds.count(parent->Entity) > 0;
        if (hasLocalParent)
            continue;
        auto* t = world.GetComponentForWrite<Components::Transform>(h);
        if (!t)
            continue;
        t->Translate(offset.x, offset.y, offset.z);
    }
}

static void ParentRootsTo(ECS::World& world, const Instantiated& inst, ECS::EntityHandle parentEntity)
{
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> createdIds;
    createdIds.reserve(inst.created.size());
    for (auto h : inst.created)
        createdIds.insert(h);

    for (auto h : inst.created)
    {
        auto* parent = world.GetComponent<Components::Parent>(h);
        const bool hasLocalParent = parent && parent->Entity.IsValid() && createdIds.count(parent->Entity) > 0;
        if (hasLocalParent)
            continue;

        Components::Parent p{};
        p.Entity = parentEntity;
        world.AddComponentImmediate(h, p);
    }
}

static bool LoadParsedIntoWorld(ECS::World& world,
                                const std::filesystem::path& sceneFilePath,
                                const SceneDoc& doc,
                                const SceneLoadOptions& options,
                                const std::string& idPrefix,
                                PrefabPlacement& placement,
                                Instantiated& out,
                                std::string* outError,
                                std::filesystem::path* outErrorFile,
                                int* outErrorLine,
                                SceneDegradation* degradation)
{
    // Build the per-load context. Threaded through schema dispatch and
    // SceneIO helpers (TryResolveAssetReference et al) by const reference.
    SceneReadContext localCtx = MakeDocumentLoadContext(world, sceneFilePath, doc, options);

    // The scene's own entities, then its prefab instances, then the lines of its own entities: an entity
    // field or a parent of a scene entity can name an instance member.
    const std::size_t firstCreated = out.created.size();
    if (!CreateSceneEntities(world, sceneFilePath, doc, idPrefix, out, outError, outErrorFile, outErrorLine))
        return false;

    const std::size_t instanceRows = degradation ? degradation->skips.size() : 0;
    if (!PlaceSceneInstances(placement, localCtx, sceneFilePath, doc, idPrefix, out,
                             LoadFailure{outError, outErrorFile, outErrorLine}))
        return false;

    const std::size_t entityRows = degradation ? degradation->skips.size() : 0;
    if (!ApplySceneEntities(world, localCtx, sceneFilePath, doc, idPrefix, firstCreated, out, outError, outErrorFile,
                            outErrorLine, degradation))
        return false;
    // The load report lists the rows of the scene's own entities ahead of the rows of its instances.
    if (degradation)
    {
        std::vector<SceneDegradation::Skip>& skips = degradation->skips;
        std::rotate(skips.begin() + static_cast<std::ptrdiff_t>(instanceRows),
                    skips.begin() + static_cast<std::ptrdiff_t>(entityRows), skips.end());
    }

    // Subscenes
    for (const auto& ss : doc.subscenes)
    {
        auto rit = doc.resources.find(ss.sourceResourceId);
        if (rit == doc.resources.end())
            continue;

        // Represent the subscene instance itself as a root entity (useful for editor hierarchy + re-serialization).
        ECS::EntityHandle subsceneRoot = world.CreateEntity();
        if (!subsceneRoot.IsValid())
        {
            if (outError)
                *outError = "The subscene \"" + ss.id + "\" is not placed: " + world.DescribeCreateRefusal();
            if (outErrorFile)
                *outErrorFile = sceneFilePath;
            if (outErrorLine)
                *outErrorLine = ss.headerLine;
            return false;
        }
        world.AddComponentImmediate(subsceneRoot, MakeTag(idPrefix + ss.id));
        {
            Components::SceneSubsceneInstance inst{};
            std::memset(inst.sourcePath, 0, sizeof(inst.sourcePath));
            std::memset(inst.sourceGuid, 0, sizeof(inst.sourceGuid));
            const auto& res = rit->second;
            const size_t maxPath = sizeof(inst.sourcePath) - 1;
            const size_t maxGuid = sizeof(inst.sourceGuid) - 1;
            if (!res.path.empty())
            {
                const size_t n = std::min(maxPath, res.path.size());
                std::memcpy(inst.sourcePath, res.path.data(), n);
                inst.sourcePath[n] = '\0';
            }
            if (!res.guid.empty())
            {
                const size_t n = std::min(maxGuid, res.guid.size());
                std::memcpy(inst.sourceGuid, res.guid.data(), n);
                inst.sourceGuid[n] = '\0';
            }
            inst.hasOffset = ss.hasOffset;
            inst.offsetX = ss.offset.x;
            inst.offsetY = ss.offset.y;
            inst.offsetZ = ss.offset.z;
            world.AddComponentImmediate(subsceneRoot, inst);
            if (!ss.enabled)
                ECS::Entity(&world, subsceneRoot).SetEnabled<Components::SceneSubsceneInstance>(false);
        }
        out.created.push_back(subsceneRoot);
        out.idToEntity[idPrefix + ss.id] = subsceneRoot;

        if (!ss.enabled)
            continue;

        const std::filesystem::path subPath = localCtx.ResourceAbsPathById.at(ss.sourceResourceId).lexically_normal();
        const auto* source = placement.files->Sources.Find(subPath.generic_string());
        if (!source)
        {
            ReportUnreadableResource("Subscene", rit->second, subPath, options.Read.ProjectRoot, sceneFilePath,
                                     ss.headerLine, outError, outErrorFile, outErrorLine);
            return false;
        }
        const SceneDoc& subDoc = **source;

        Instantiated subInst{};
        const std::string subPrefix = idPrefix + ss.id + ".";
        if (!LoadParsedIntoWorld(world, subPath, subDoc, options, subPrefix, placement, subInst, outError, outErrorFile, outErrorLine, degradation))
            return false;
        if (ss.hasOffset)
            ApplyOffsetToRoots(world, subInst, ss.offset);
        ParentRootsTo(world, subInst, subsceneRoot);

        out.created.insert(out.created.end(), subInst.created.begin(), subInst.created.end());
        out.idToEntity.insert(subInst.idToEntity.begin(), subInst.idToEntity.end());
    }

    return true;
}

// The state of one ReadSceneDocument call while it reads the sources that the scene names.
struct SourceRead
{
    const SceneReadOptions& options;
    SceneReadContext resolveContext; // resolves resource paths; no world and no document tables
    SceneDocumentFiles& files;
    std::vector<std::filesystem::path> chain; // the scene, then the prefab and subscene files being read
    SceneIOError& error;
};

// Records into `doc` the absolute path of each of its resources, so that nothing resolves them again.
static void RecordResourcePaths(const SceneReadContext& resolveContext, const std::filesystem::path& file,
                                SceneDoc& doc)
{
    doc.resolvedResourcePaths.Reserve(doc.resources.size());
    for (const auto& [id, resource] : doc.resources)
        doc.resolvedResourcePaths.InsertOrAssign(id, ResolveResourcePath(resolveContext, file, resource));
}

static std::string SubsceneCycleMessage(const std::vector<std::filesystem::path>& chain,
                                        const std::filesystem::path& closing, const SceneDoc::Subscene& subscene)
{
    std::string loop;
    for (const auto& file : chain)
        loop += file.filename().string() + " places ";
    loop += closing.filename().string();
    return "Scene cycle: " + loop + ". Remove the subscene \"" + subscene.id + "\" on line " +
           std::to_string(subscene.headerLine) + ", which closes the loop.";
}

// Reads into the read's files the source at `path`, which line `line` of `file` names through `resource`,
// once per path. `fresh` is true when this call read it. Null, with the error set, when the source cannot
// be read, parsed or validated.
static const SceneDoc* ReadSource(SourceRead& read, std::string_view kind, const std::filesystem::path& file,
                                  const SceneDoc::Resource& resource, const std::filesystem::path& path, int line,
                                  bool& fresh)
{
    fresh = false;
    const std::string key = path.generic_string();
    if (const auto* found = read.files.Sources.Find(key))
        return found->get();

    std::string text;
    if (path.empty() || !ReadTextFile(path, text))
    {
        ReportUnreadableResource(kind, resource, path, read.options.ProjectRoot, file, line, &read.error.message,
                                 &read.error.file, &read.error.line);
        return nullptr;
    }
    auto source = std::make_shared<SceneDoc>();
    std::filesystem::path errorFile = path;
    if (!ParseDocument(path, text, *source, &read.error.message, &read.error.line) ||
        !ExpandDocumentIncludes(path, read.options, *source, &read.error.message, &errorFile,
                                &read.error.line) ||
        !ValidateDocument(*source, &read.error.message, &read.error.line))
    {
        read.error.file = errorFile;
        return nullptr;
    }
    RecordResourcePaths(read.resolveContext, path, *source);
    read.files.Sources.InsertOrAssign(key, source);
    fresh = true;
    return source.get();
}

static bool ReadDocumentSources(SourceRead& read, const std::filesystem::path& file, const SceneDoc& doc);

// Reads the source of the [prefab] section `section` of `file`, then the sources that it names. False,
// with the error set, when the source cannot be read, is not a prefab, or places a file on the chain.
static bool ReadPrefabSource(SourceRead& read, const std::filesystem::path& file, const SceneDoc& doc,
                             const SceneDoc::PrefabInstanceSection& section)
{
    const auto rit = doc.resources.find(section.sourceResourceId);
    if (rit == doc.resources.end())
        return true;
    const std::filesystem::path path = doc.resolvedResourcePaths.Find(section.sourceResourceId)->lexically_normal();
    bool fresh = false;
    const SceneDoc* source = ReadSource(read, "Prefab", file, rit->second, path, section.headerLine, fresh);
    if (!source)
        return false;
    if (!source->isPrefab)
    {
        read.error = SceneIOError{file, section.headerLine, NotAPrefabMessage(section)};
        return false;
    }
    if (const auto first = std::find(read.chain.begin(), read.chain.end(), path); first != read.chain.end())
    {
        const std::vector<std::filesystem::path> loop(first, read.chain.end());
        read.error = SceneIOError{file, section.headerLine, PrefabCycleMessage(loop, path, section)};
        return false;
    }
    if (!fresh)
        return true;
    read.chain.push_back(path);
    const bool sourcesRead = ReadDocumentSources(read, path, *source);
    read.chain.pop_back();
    return sourcesRead;
}

// Reads the source of the enabled [subscene] section `subscene` of `file`, then the sources that it names.
// False, with the error set, when the source cannot be read or places a file on the chain.
static bool ReadSubsceneSource(SourceRead& read, const std::filesystem::path& file, const SceneDoc& doc,
                               const SceneDoc::Subscene& subscene)
{
    const auto rit = doc.resources.find(subscene.sourceResourceId);
    if (rit == doc.resources.end())
        return true;
    const std::filesystem::path path = doc.resolvedResourcePaths.Find(subscene.sourceResourceId)->lexically_normal();
    if (const auto first = std::find(read.chain.begin(), read.chain.end(), path); first != read.chain.end())
    {
        const std::vector<std::filesystem::path> loop(first, read.chain.end());
        read.error = SceneIOError{file, subscene.headerLine, SubsceneCycleMessage(loop, path, subscene)};
        return false;
    }
    bool fresh = false;
    const SceneDoc* source = ReadSource(read, "Subscene", file, rit->second, path, subscene.headerLine, fresh);
    if (!source)
        return false;
    if (!fresh)
        return true;
    read.chain.push_back(path);
    const bool sourcesRead = ReadDocumentSources(read, path, *source);
    read.chain.pop_back();
    return sourcesRead;
}

// Reads into the read's files each prefab and enabled subscene source that `doc` (the file `file`) names,
// and the sources that those name.
static bool ReadDocumentSources(SourceRead& read, const std::filesystem::path& file, const SceneDoc& doc)
{
    for (const SceneDoc::PrefabInstanceSection& section : doc.prefabInstances)
    {
        if (!ReadPrefabSource(read, file, doc, section))
            return false;
    }
    for (const SceneDoc::Subscene& subscene : doc.subscenes)
    {
        if (subscene.enabled && !ReadSubsceneSource(read, file, doc, subscene))
            return false;
    }
    return true;
}

// The scene file as the chain spells a source path: absolute and lexically normal.
static std::filesystem::path ChainPath(const std::filesystem::path& sceneFilePath)
{
    std::error_code ec;
    const std::filesystem::path absolute = std::filesystem::absolute(sceneFilePath, ec);
    return (ec ? sceneFilePath : absolute).lexically_normal();
}

SceneReadResult ReadSceneDocument(const std::filesystem::path& sceneFilePath, const SceneReadOptions& options)
{
    SceneReadResult result;
    using PhaseClock = std::chrono::steady_clock;
    auto phaseStart = PhaseClock::now();
    // Closes the phase that just ran and opens the next one.
    auto markPhase = [&phaseStart](double& out) {
        const auto now = PhaseClock::now();
        out = std::chrono::duration<double, std::milli>(now - phaseStart).count();
        phaseStart = now;
    };

    std::string text;
    if (sceneFilePath.empty() || !ReadTextFile(sceneFilePath, text))
    {
        result.Error = SceneIOError{sceneFilePath, 0, "Failed to read file"};
        Logger::Log::Debug("Scene: '{}' stopped at read.", sceneFilePath.string());
        return result;
    }
    markPhase(result.Timings.ReadMs);

    auto files = std::make_shared<SceneDocumentFiles>();
    files->ReadOptions = options;
    SceneDoc& doc = files->Scene;
    SceneIOError error{sceneFilePath};
    if (!ParseDocument(sceneFilePath, text, doc, &error.message, &error.line))
    {
        Logger::Log::Debug("Scene: '{}' stopped at parse, line {}.", sceneFilePath.string(), error.line);
        result.Error = std::move(error);
        return result;
    }

    {
        std::filesystem::path errFile;
        if (!ExpandDocumentIncludes(sceneFilePath, options, doc, &error.message, &errFile, &error.line))
        {
            if (!errFile.empty())
                error.file = errFile;
            Logger::Log::Debug("Scene: '{}' stopped at include expansion, {}:{}.", sceneFilePath.string(),
                               error.file.string(), error.line);
            result.Error = std::move(error);
            return result;
        }
    }
    markPhase(result.Timings.ParseMs);

    if (!ValidateDocument(doc, &error.message, &error.line))
    {
        Logger::Log::Debug("Scene: '{}' stopped at validation, line {}.", sceneFilePath.string(), error.line);
        result.Error = std::move(error);
        return result;
    }
    markPhase(result.Timings.ValidateMs);

    SourceRead sourceRead{options, MakeResolveContext(options), *files, {ChainPath(sceneFilePath)}, error};
    RecordResourcePaths(sourceRead.resolveContext, sceneFilePath, doc);
    if (!ReadDocumentSources(sourceRead, sceneFilePath, doc))
    {
        Logger::Log::Debug("Scene: '{}' stopped at a source, {}:{}.", sceneFilePath.string(), error.file.string(),
                           error.line);
        result.Error = std::move(error);
        return result;
    }
    markPhase(result.Timings.SourcesMs);

    result.Document.Path = sceneFilePath;
    if (doc.hasHierarchyUi)
        result.Document.HierarchyUi = doc.hierarchyUi;
    if (doc.hasEditorCamera)
        result.Document.EditorCamera = doc.editorCamera;
    result.Document.Files = std::move(files);
    return result;
}

// Total entities a scene document creates, saturated at max size_t when nested subscenes overflow.
struct SceneEntityCount
{
    std::size_t Total = 0;
    bool Overflowed = false;
};

static void AddEntityCount(SceneEntityCount& target, std::size_t amount)
{
    if (target.Overflowed)
        return;
    constexpr std::size_t kMaxCount = std::numeric_limits<std::size_t>::max();
    if (amount > kMaxCount - target.Total)
    {
        target.Total = kMaxCount;
        target.Overflowed = true;
        return;
    }
    target.Total += amount;
}

static void AddEntityCount(SceneEntityCount& target, SceneEntityCount amount)
{
    if (amount.Overflowed)
    {
        target.Total = std::numeric_limits<std::size_t>::max();
        target.Overflowed = true;
        return;
    }
    AddEntityCount(target, amount.Total);
}

// Memoized state for counting entities across a scene, its prefab templates and its subscenes.
struct SceneEntityCounter
{
    ECS::World& World;
    const SceneLoadOptions& Options;
    PrefabPlacement& Placement;
    FastHashMap<std::string, std::size_t, StringHash, std::equal_to<>> PrefabCountByPath;
    FastHashMap<std::string, SceneEntityCount, StringHash, std::equal_to<>> SubsceneCountByPath;
};

// Resolves every prefab template in `doc` and its enabled subscenes and sums the entities the load
// creates, before creating the first entity. Each distinct prefab and subscene is resolved once.
static bool CountParsedSceneEntities(SceneEntityCounter& counter,
                                     const std::filesystem::path& sceneFilePath,
                                     const SceneDoc& doc,
                                     SceneEntityCount& outCount,
                                     const LoadFailure& failure)
{
    SceneEntityCount total{};
    AddEntityCount(total, doc.entities.size());

    if (!doc.prefabInstances.empty())
    {
        std::optional<SceneReadContext> ownerContext;
        FastHashMap<std::string_view, std::size_t, StringHash, std::equal_to<>> countByResourceId;
        countByResourceId.reserve(doc.resources.size());
        for (const SceneDoc::PrefabInstanceSection& section : doc.prefabInstances)
        {
            if (const auto cachedForResource = countByResourceId.find(section.sourceResourceId);
                cachedForResource != countByResourceId.end())
            {
                AddEntityCount(total, cachedForResource->second);
                continue;
            }
            const std::filesystem::path* recordedPath = doc.resolvedResourcePaths.Find(section.sourceResourceId);
            if (!recordedPath && doc.resources.find(section.sourceResourceId) == doc.resources.end())
                continue;
            const std::string pathKey =
                recordedPath ? recordedPath->lexically_normal().generic_string() : std::string{};
            if (!pathKey.empty())
            {
                if (const auto cachedForPath = counter.PrefabCountByPath.find(pathKey);
                    cachedForPath != counter.PrefabCountByPath.end())
                {
                    countByResourceId.insert_or_assign(section.sourceResourceId, cachedForPath->second);
                    AddEntityCount(total, cachedForPath->second);
                    continue;
                }
            }
            if (!ownerContext)
                ownerContext = MakeDocumentLoadContext(counter.World, sceneFilePath, doc, counter.Options);
            std::size_t instanceCount = 0;
            if (!ResolveInstanceEntityCount(counter.Placement, *ownerContext, sceneFilePath, doc, section,
                                            instanceCount, failure))
                return false;
            if (!pathKey.empty())
                counter.PrefabCountByPath.insert_or_assign(pathKey, instanceCount);
            countByResourceId.insert_or_assign(section.sourceResourceId, instanceCount);
            AddEntityCount(total, instanceCount);
        }
    }

    for (const SceneDoc::Subscene& subscene : doc.subscenes)
    {
        const auto resourceEntry = doc.resources.find(subscene.sourceResourceId);
        if (resourceEntry == doc.resources.end())
            continue;

        // Every subscene creates a root entity, whether enabled or disabled.
        AddEntityCount(total, 1u);
        if (!subscene.enabled)
            continue;

        const std::filesystem::path* recordedPath = doc.resolvedResourcePaths.Find(subscene.sourceResourceId);
        const std::filesystem::path subscenePath =
            recordedPath
                ? recordedPath->lexically_normal()
                : ResolveResourcePath(MakeResolveContext(counter.Options.Read), sceneFilePath, resourceEntry->second)
                      .lexically_normal();
        const std::string subsceneKey = subscenePath.generic_string();
        if (const auto cachedSubscene = counter.SubsceneCountByPath.find(subsceneKey);
            cachedSubscene != counter.SubsceneCountByPath.end())
        {
            AddEntityCount(total, cachedSubscene->second);
            continue;
        }
        const auto* source = counter.Placement.files ? counter.Placement.files->Sources.Find(subsceneKey) : nullptr;
        if (!source)
        {
            ReportUnreadableResource("Subscene", resourceEntry->second, subscenePath, counter.Options.Read.ProjectRoot,
                                     sceneFilePath, subscene.headerLine, failure.message, failure.file, failure.line);
            return false;
        }
        SceneEntityCount subsceneCount{};
        if (!CountParsedSceneEntities(counter, subscenePath, **source, subsceneCount, failure))
            return false;
        counter.SubsceneCountByPath.insert_or_assign(subsceneKey, subsceneCount);
        AddEntityCount(total, subsceneCount);
    }

    outCount = total;
    return true;
}

static std::string FormatSceneEntityCount(SceneEntityCount count)
{
    return count.Overflowed ? "more than " + FormatCount(count.Total, "entity", "entities")
                            : FormatCount(count.Total, "entity", "entities");
}

// The refusal of a scene whose counted entities exceed the room left in `world`.
static std::string SceneEntityLimitMessage(const ECS::World& world,
                                           SceneEntityCount required,
                                           std::size_t room,
                                           bool worldIsEmpty)
{
    const std::string countText = FormatSceneEntityCount(required);
    if (worldIsEmpty || required.Overflowed || required.Total > world.GetEntityLimit())
        return "The scene is not loaded (" + countText + "): " + world.DescribeEntityLimit();
    return "The scene needs " + countText + ", and the world has room for " + FormatGroupedInteger(room) +
           " more. Unload a scene, or remove objects from this one.";
}

SceneInstantiateResult InstantiateSceneDocument(ECS::World& world,
                                                const SceneDocument& document,
                                                const SceneInstantiateOptions& options)
{
    SceneInstantiateResult result;
    const std::filesystem::path& sceneFilePath = document.Path;
    if (!document.Files)
    {
        result.Error = SceneIOError{sceneFilePath, 0, "The document holds no files: its read failed"};
        return result;
    }
    EnsureBuiltInSchemasRegistered();
    const SceneDoc& doc = document.Files->Scene;
    const SceneLoadOptions loadOptions{document.Files->ReadOptions, options.EmbedMaterializer};

    using PhaseClock = std::chrono::steady_clock;
    auto phaseStart = PhaseClock::now();
    // Closes the phase that just ran and opens the next one.
    auto markPhase = [&phaseStart](double& out) {
        const auto now = PhaseClock::now();
        out = std::chrono::duration<double, std::milli>(now - phaseStart).count();
        phaseStart = now;
    };

    // The read checked every file, so the clear runs before template resolution and entity counting.
    std::string err;
    bool worldCleared = false;
    if (options.ClearWorldFirst)
    {
        world.Clear();
        worldCleared = true;
        markPhase(result.Timings.ClearMs);
    }

    std::filesystem::path loadErrFile;
    int loadErrLine = 0;
    SceneDegradation& degradation = result.Degradation;
    PrefabPlacement placement{world, loadOptions, &degradation};
    placement.files = document.Files.get();
    placement.usesLibrary = true;
    // The engine's library on the main thread (its thread rule); a library of this load's own
    // otherwise, which the spawns never see.
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* const engineLibrary = engine.IsMainThread() ? engine.TryGetPrefabLibrary() : nullptr;
    placement.library = engineLibrary;

    SceneEntityCount requiredEntities{};
    SceneEntityCounter entityCounter{world, loadOptions, placement, {}, {}};
    const LoadFailure countFailure{&err, &loadErrFile, &loadErrLine};
    if (!CountParsedSceneEntities(entityCounter, sceneFilePath, doc, requiredEntities, countFailure))
    {
        result.Error = SceneIOError{loadErrFile.empty() ? sceneFilePath : loadErrFile, loadErrLine, err, worldCleared};
        Logger::Log::Debug("Scene: '{}' stopped at template resolution, {}:{}. The world was {}cleared and holds {}.",
                           sceneFilePath.string(), result.Error->file.string(), loadErrLine,
                           worldCleared ? "" : "not ",
                           FormatCount(world.GetEntityCount(), "entity", "entities"));
        return result;
    }

    const std::uint64_t requiredCount = requiredEntities.Overflowed
                                            ? std::numeric_limits<std::uint64_t>::max()
                                            : static_cast<std::uint64_t>(requiredEntities.Total);
    if (!world.CheckEntityRoom(requiredCount))
    {
        const std::size_t room = world.GetEntityRoom();
        const bool worldIsEmpty = options.ClearWorldFirst || world.GetEntityIndexBound() == 0u;
        result.Error = SceneIOError{sceneFilePath, 0,
                                    SceneEntityLimitMessage(world, requiredEntities, room, worldIsEmpty), worldCleared};
        Logger::Log::Debug("Scene: '{}' refused before instantiation ({}). The world was {}cleared and holds {}.",
                           sceneFilePath.string(), FormatSceneEntityCount(requiredEntities),
                           worldCleared ? "" : "not ",
                           FormatCount(world.GetEntityCount(), "entity", "entities"));
        return result;
    }

    // An additive load keeps the world's tick; a scene saved with no tick keeps it too.
    if (options.ClearWorldFirst && doc.simulationTick)
        world.GetSimulationClock().Restore(*doc.simulationTick);

    Instantiated inst{};
    std::string idPrefix;
    if (!options.ClearWorldFirst)
    {
        const uint64_t additiveImportNumber = ++g_AdditiveImportCounter;
        idPrefix = "import_" + std::to_string(additiveImportNumber) + ".";
    }
    if (!LoadParsedIntoWorld(world, sceneFilePath, doc, loadOptions, idPrefix, placement, inst, &err, &loadErrFile,
                             &loadErrLine, &degradation))
    {
        result.Error = SceneIOError{loadErrFile.empty() ? sceneFilePath : loadErrFile, loadErrLine, err, worldCleared};
        Logger::Log::Debug("Scene: '{}' stopped at instantiation, {}:{}. The world was {}cleared and holds {}.",
                           sceneFilePath.string(), result.Error->file.string(), loadErrLine,
                           worldCleared ? "" : "not ",
                           FormatCount(world.GetEntityCount(), "entity", "entities"));
        return result;
    }

    if (engineLibrary)
        HoldReferencedPrefabs(*engineLibrary, world, loadOptions, inst.created);

    // The load succeeded, so every caller is about to treat this world as the scene. When a line of the
    // file did not apply, that is only true with an asterisk — say so once, loudly, with the
    // count and enough specifics to act on. The full census goes to the result; this log line is
    // what a user who never reads a census actually sees.
    if (degradation.IsDegraded())
    {
        constexpr std::size_t kMaxLoggedSkips = 10;
        const std::size_t dropped = degradation.DroppedCount();
        Logger::Log::Error("Scene: '{}' loaded with {} line(s) that did not apply (a value that could not be read, "
                           "a reference that did not resolve, a field the component does not have, or a line "
                           "that is not an assignment). A save writes {} of them back as written and does not "
                           "keep {}. Everything else loaded; each line below says how to fix it.",
                           sceneFilePath.string(), degradation.skips.size(),
                           degradation.skips.size() - dropped, dropped);
        const std::size_t shown = std::min(kMaxLoggedSkips, degradation.skips.size());
        for (std::size_t i = 0; i < shown; ++i)
        {
            const SceneDegradation::Skip& s = degradation.skips[i];
            Logger::Log::Error("  [{}/{}] entity '{}'{}{}{}{} at {}:{} — {}{}", i + 1,
                               degradation.skips.size(), s.entityId, s.component.empty() ? "" : ", ",
                               s.component, s.field.empty() ? "" : ".", s.field, s.file.string(), s.line,
                               s.message, s.preserved ? " (a save writes it back)" : " (a save does not keep it)");
        }
        if (degradation.skips.size() > shown)
            Logger::Log::Error("  ... and {} more", degradation.skips.size() - shown);
    }

    world.ProcessCommands();

    markPhase(result.Timings.InstantiateMs);
    return result;
}

SceneInstantiateResult ReadSceneInto(ECS::World& world,
                                     const std::filesystem::path& sceneFilePath,
                                     const SceneReadOptions& readOptions,
                                     const SceneInstantiateOptions& instantiateOptions)
{
    SceneReadResult read = ReadSceneDocument(sceneFilePath, readOptions);
    if (!read)
    {
        SceneInstantiateResult failed;
        failed.Error = std::move(read.Error);
        failed.Timings = read.Timings;
        return failed;
    }
    SceneInstantiateResult instantiated = InstantiateSceneDocument(world, read.Document, instantiateOptions);
    instantiated.Timings.ReadMs = read.Timings.ReadMs;
    instantiated.Timings.ParseMs = read.Timings.ParseMs;
    instantiated.Timings.ValidateMs = read.Timings.ValidateMs;
    instantiated.Timings.SourcesMs = read.Timings.SourcesMs;
    return instantiated;
}

// Append serialized lines for every reflected component on `entity` that has no hand-written schema
// (the reflection fallback). Engine + user components lacking a built-in schema flow through here;
// components a built-in schema already wrote are skipped by ReflectionSchemaForUnhandledType.
static void SerializeReflectedComponents(const ECS::World& world, ECS::EntityHandle entity,
                                         const SceneWriteContext& ctx, std::vector<std::string>& lines)
{
    auto* arch = world.GetEntityArchetype(entity);
    if (!arch)
        return;
    for (ECS::ComponentTypeId tid : arch->GetSignature().GetComponents())
    {
        if (const ISceneComponentSchema* s = SceneSchemaRegistry::ReflectionSchemaForUnhandledType(tid))
            s->Serialize(world, entity, ctx, lines);
    }
}

// Whether a saved line belongs to a component token ("Token.prop = value").
static bool LineBelongsToComponent(const std::string& line, std::string_view token)
{
    return line.size() > token.size() && line[token.size()] == '.' && StartsWithIgnoreCase(line, token);
}

// Every component of `entity` switched off through its ECS::ComponentDisabled tag saves as
// "Token.enabled = false" ahead of its own lines, whatever schema writes those; a component that is
// on writes no switch line. A type with no tag (ComponentRegistry::SwitchesThroughDisabledTag is
// false) writes none either: one that keeps its own Enabled field carries its value in that field's
// line, and one declared NotToggleable has no on/off state.
static void SerializeSwitchedOffComponents(const ECS::World& world, ECS::EntityHandle entity,
                                           std::vector<std::string>& lines)
{
    auto* arch = world.GetEntityArchetype(entity);
    if (!arch)
        return;
    const auto& signature = arch->GetSignature();
    for (ECS::ComponentTypeId typeId : signature.GetComponents())
    {
        const ECS::ComponentRegistry::ComponentInfo* info = ECS::ComponentRegistry::GetComponentInfo(typeId);
        if (!info || !signature.Contains(ECS::ComponentDisabledTypeId(info->Name)))
            continue;
        if (!ECS::ComponentRegistry::SwitchesThroughDisabledTag(typeId))
            continue;
        const std::string_view token = SceneSchemaRegistry::SchemaTokenForComponentType(typeId);
        if (token.empty())
            continue;
        std::string line(token);
        line += ".enabled = false";
        const auto first = std::find_if(lines.begin(), lines.end(), [token](const std::string& l) {
            return LineBelongsToComponent(l, token);
        });
        lines.insert(first, std::move(line));
    }
}

// Re-emit components that were unknown (type not registered) at load time and have not yet been
// re-applied. They live in the World's side-table, not in any archetype, so the reflected-save
// path above can never see them — this verbatim re-emit is what prevents data loss when a user
// module is still compiling. Format mirrors ReflectionSceneSchema: one "Name.prop = value" line
// per property, or a bare "Name" line for a property-less addition.
static void SerializePreservedComponents(const ECS::World& world, ECS::EntityHandle entity,
                                         std::vector<std::string>& lines)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return;
    auto it = store->Map().find(entity);
    if (it == store->Map().end())
        return;
    for (const ECS::PreservedComponent& pc : it->second)
    {
        if (pc.Props.empty())
        {
            lines.push_back(pc.Name);
        }
        else
        {
            for (const auto& [prop, value] : pc.Props)
            {
                std::string& line = lines.emplace_back();
                line.reserve(pc.Name.size() + prop.size() + value.size() + 4);
                line += pc.Name; line += '.'; line += prop; line += " = "; line += value;
            }
        }
    }
}

// Puts a kept line that has no line of its field in `lines` after the last line of its component.
// Text with no line of the component, or with a line of the field, gets nothing. True when the line went in.
static bool InsertKeptLine(const ECS::PreservedField& pf, const std::string& wantComp,
                           const std::string& wantField, std::vector<std::string>& lines)
{
    std::size_t last = lines.size();
    for (std::size_t lineIndex = 0; lineIndex < lines.size(); ++lineIndex)
    {
        std::string component, property, value;
        if (ParseComponentLine(lines[lineIndex], component, property, value))
        {
            if (component != wantComp)
                continue;
            if (property == wantField)
                return false;
        }
        else if (ToLowerAscii(TrimLineSpace(lines[lineIndex])) != wantComp)
        {
            continue;
        }
        last = lineIndex;
    }
    if (last == lines.size())
        return false;
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(last + 1),
                 pf.Component + "." + pf.Field + " = " + pf.RawText);
    return true;
}

// Put back the authored text of fields this binary could not parse at load time.
//
// A line that the component wrote for the field carries the value the field fell back to, so the
// authored text goes into that line, in place. A field with no line (a field the component lacks, or a
// value that writes no line) gets the text after the component's last line (InsertKeptLine). Substituting rather
// than appending is required, not cosmetic: the parser coalesces repeated keys last-write-wins, so an
// appended line would shadow the real one and a stale value would win forever.
//
// An override still stands only while the FIELD still holds what it fell back to. For a reflected
// field that is a byte comparison over the field's own span; for a hand-written schema, which has no
// field table to give a span, it is a comparison of what the field serializes to.
//
// Field-scoped is the whole point. Coarser signals — a component column's change version, a
// per-component dirty flag — are tripped by things that did not touch this field at all: adding any
// component to the entity relocates its row, and editing a SIBLING field writes the same component.
// Both then retire a live override and the next save writes the fallback over the user's unreadable
// data, which is the loss this table exists to prevent.
void ApplyPreservedFieldOverrides(ECS::World& world, ECS::EntityHandle entity,
                                  std::vector<std::string>& lines)
{
    if (!world.TryGetUnresolvedComponents() || world.TryGetUnresolvedComponents()->FieldsEmpty())
        return;
    std::vector<ECS::PreservedField>* fields =
        world.GetUnresolvedComponents().FieldsForMutable(entity);
    if (!fields)
        return;

    for (ECS::PreservedField& pf : *fields)
    {
        const std::string wantComp = ToLowerAscii(pf.Component);
        const std::string wantField = ToLowerAscii(pf.Field);
        // A reflected field whose value writes no line (an empty entity field) gets the kept line until a
        // write to the field.
        const bool heldByBytes = pf.FieldSize != 0 && !ECS::IsPreservedFieldSuperseded(world, entity, pf);
        if ((pf.AwaitsField || heldByBytes) && InsertKeptLine(pf, wantComp, wantField, lines))
            continue;
        for (std::string& l : lines)
        {
            std::string comp, prop, value;
            if (!ParseComponentLine(l, comp, prop, value) || comp != wantComp || prop != wantField)
                continue;

            if (pf.FieldSize != 0)
            {
                // Reflected: the field's own bytes, and nothing else, decide this.
                if (ECS::IsPreservedFieldSuperseded(world, entity, pf))
                    break; // written since the load — that value is the truth now
            }
            else if (!pf.FallbackTextCaptured)
            {
                // String tier, first save: this is the earliest a real save context exists, so it is
                // the earliest the fallback's serialized form can be known at all.
                pf.FallbackText = value;
                pf.FallbackTextCaptured = true;
            }
            else if (value != pf.FallbackText)
            {
                break; // written since the first save
            }

            l.assign(pf.Component).append(1, '.').append(pf.Field).append(" = ").append(pf.RawText);
            break;
        }
    }
}

std::string FormatEntityReferenceForSave(const SceneWriteContext& ctx, ECS::EntityHandle handle)
{
    if (!handle.IsValid() || !ctx.EntityTagById)
        return {};
    auto it = ctx.EntityTagById->find(handle);
    if (it == ctx.EntityTagById->end())
        return {}; // referenced entity is not part of this save -> drop the link
    return FormatQuoted(it->second);
}

bool TryResolveEntityReference(const SceneReadContext& ctx, std::string_view value, ECS::EntityHandle& out)
{
    out = ECS::EntityHandle{};
    std::string id;
    if (!ParseQuotedString(value, id))
        return false; // malformed (expected a quoted entity-id string)
    if (id.empty() || !ctx.EntityIdMap)
        return true; // empty/clear reference -> leave invalid
    auto it = ctx.EntityIdMap->find(ctx.EntityIdPrefix + id);
    if (it != ctx.EntityIdMap->end())
        out = it->second;
    else if (ctx.UnknownEntityIds)
        ctx.UnknownEntityIds->push_back(std::move(id));
    return true; // unknown id -> leave invalid
}

std::vector<std::string> SerializeEntityLines(ECS::World& world, ECS::EntityHandle entity)
{
    const SceneWriteContext context = SceneWriteContext::ForWorld(world);
    std::vector<std::string> lines;
    for (const ISceneComponentSchema* schema : SceneSchemaRegistry::GetAllSorted())
    {
        if (schema)
            schema->Serialize(world, entity, context, lines);
    }
    SerializeReflectedComponents(world, entity, context, lines);
    RemoveDrivenLines(context, world, entity, lines);
    return lines;
}

SceneIOResult WriteSceneFile(ECS::World& world,
                             const std::filesystem::path& sceneFilePath,
                             const SceneWriteOptions& options)
{
    if (sceneFilePath.empty())
        return SceneIOResult{SceneIOError{sceneFilePath, 0, "Failed to write file"}};

    EnsureBuiltInSchemasRegistered();

    // Build the save context, threaded by const reference through schema
    // Serialize calls and SceneIO helpers (FormatAssetReferenceForSave et al).
    SceneWriteContext saveCtx = SceneWriteContext::ForWorld(world);
    saveCtx.SceneFile = &sceneFilePath;
    saveCtx.AssetRoot = !options.assetRootOverride.empty()
                            ? options.assetRootOverride
                            : (options.assetResolver ? options.assetResolver->GetAssetRoot() : std::filesystem::path{});
    saveCtx.Resolver = options.assetResolver;
    saveCtx.Unresolved = world.TryGetUnresolvedComponents();
    saveCtx.IsGameSave = options.writeSimulationTick && !options.writePrefabHeader;
    std::vector<DrivenLineLeftOut> linesLeftOut;
    saveCtx.LinesLeftOut = &linesLeftOut;

    // Collect entities
    std::vector<ECS::EntityHandle> entities;
    {
        auto arches = world.GetAllArchetypes();
        for (auto* a : arches)
        {
            if (!a)
                continue;
            for (const auto& h : a->CollectEntities())
            {
                if (h.IsValid() && world.IsValid(h))
                    entities.push_back(h);
            }
        }
    }

    if (options.ensureSceneEntityTags)
    {
        EnsureTags(world, entities);
    }

    NormalizeHierarchySiblingOrderForSave(world, entities);
    SortEntitiesDepthFirstForSave(world, entities);

    // Build tag map
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> tagByEntity;
    tagByEntity.reserve(entities.size());
    for (auto h : entities)
    {
        if (auto* tag = world.GetComponent<Components::SceneEntityTag>(h))
            tagByEntity[h] = GetTagString(*tag);
    }
    // Let EntityHandle fields serialize a stable reference to any of these entities.
    saveCtx.EntityTagById = &tagByEntity;

    std::ostringstream out;

    // The file whose comments, includes, resources and embeds the save carries over.
    const std::filesystem::path& preservedSource = options.preserveFrom.empty() ? sceneFilePath : options.preserveFrom;

    // Preserve comments (best-effort) by carrying over contiguous ';' comment blocks immediately preceding
    // section headers from the existing file. This is not a perfect AST-preserving rewrite, but it keeps
    // most human-authored commentary stable across saves.
    FastHashMap<std::string, std::vector<std::string>, StringHash, std::equal_to<>> commentsBeforeSection;
    std::vector<std::string> commentsAtEnd;
    {
        std::string existing;
        if (ReadTextFile(preservedSource, existing))
        {
            std::istringstream in(existing);
            std::string line;
            std::vector<std::string> pending;
            std::vector<std::string> leading;
            bool beforeFirstSection = true;

            auto makeKey = [](const std::string& type, const FastHashMap<std::string, std::string, StringHash, std::equal_to<>>& attrs) -> std::string
            {
                if (type == "resource")
                {
                    if (auto it = attrs.find("guid"); it != attrs.end() && !it->second.empty())
                        return "resource:guid:" + it->second;
                    if (auto it = attrs.find("path"); it != attrs.end() && !it->second.empty())
                        return "resource:path:" + it->second;
                }
                if (type == "include")
                {
                    if (auto it = attrs.find("path"); it != attrs.end() && !it->second.empty())
                        return "include:path:" + it->second;
                }
                if ((type == "scene" || type == "prefab") && attrs.find("version") != attrs.end())
                    return type + ":__header__";
                auto it = attrs.find("id");
                if (it != attrs.end() && !it->second.empty())
                    return type + ":" + it->second;
                return type + ":__noid__";
            };

            while (std::getline(in, line))
            {
                const std::string_view t = TrimLineSpace(line);
                if (t.empty() || (!t.empty() && t.front() == ';'))
                {
                    pending.push_back(line);
                    if (beforeFirstSection)
                        leading.push_back(line);
                    continue;
                }
                if (t.front() == '[' && t.back() == ']')
                {
                    beforeFirstSection = false;
                    std::string type;
                    FastHashMap<std::string, std::string, StringHash, std::equal_to<>> attrs;
                    if (ParseSectionHeader(t, type, attrs))
                    {
                        const std::string key = makeKey(type, attrs);
                        TrimBlankLines(pending);
                        if (!pending.empty() && commentsBeforeSection.find(key) == commentsBeforeSection.end())
                            commentsBeforeSection.emplace(key, pending);
                    }
                    pending.clear();
                    continue;
                }

                // Any other content breaks the pending "immediately preceding header" block.
                beforeFirstSection = false;
                pending.clear();
            }

            // The comment block after the last section stays at the end of the file.
            if (!beforeFirstSection)
            {
                TrimBlankLines(pending);
                commentsAtEnd = std::move(pending);
            }

            // Emit file preamble (comments before first header) if present.
            TrimBlankLines(leading);
            if (!leading.empty())
            {
                for (const auto& l : leading)
                    out << l << "\n";
                out << "\n";
            }
        }
    }

    // Preserve include/resource/embed sections that are not represented in the ECS world.
    // These are copied from the existing on-disk file (if any) to keep authoring data stable.
    struct PreservedResourceSection
    {
        std::string key;  // "guid:..." or "path:..."
        std::string id;
        std::string path;
        std::string guid;
    };
    struct PreservedEmbedBlock
    {
        std::string id;
        std::string guid; // as authored; empty means the block predates persisted identity
        std::string headerLine;
        std::vector<std::string> bodyLines; // raw lines up to the last line that is not blank and not a ';' comment
    };

    std::vector<std::string> preservedIncludes;
    std::vector<PreservedResourceSection> preservedResources;
    FastHashMap<std::string, std::string, StringHash, std::equal_to<>> preservedResourceIdByKey;
    FastHashSet<std::string, StringHash, std::equal_to<>> preservedResourceIds;
    std::vector<PreservedEmbedBlock> preservedEmbeds;

    {
        std::string existing;
        if (ReadTextFile(preservedSource, existing))
        {
            std::vector<std::string> lines;
            {
                std::istringstream in(existing);
                std::string line;
                while (std::getline(in, line))
                    lines.push_back(line);
            }

            auto isHeaderLine = [&](const std::string& l) -> bool
            {
                const std::string_view t = TrimLineSpace(l);
                return !t.empty() && t.front() == '[' && t.back() == ']';
            };

            auto makeResourceKey = [](const FastHashMap<std::string, std::string, StringHash, std::equal_to<>>& attrs) -> std::string
            {
                auto itGuid = attrs.find("guid");
                if (itGuid != attrs.end() && !itGuid->second.empty())
                    return "guid:" + itGuid->second;
                auto itPath = attrs.find("path");
                if (itPath != attrs.end() && !itPath->second.empty())
                    return "path:" + itPath->second;
                return "path:";
            };

            for (size_t i = 0; i < lines.size(); ++i)
            {
                if (!isHeaderLine(lines[i]))
                    continue;

                std::string type;
                FastHashMap<std::string, std::string, StringHash, std::equal_to<>> attrs;
                if (!ParseSectionHeader(TrimLineSpace(lines[i]), type, attrs))
                    continue;

                if (type == "include")
                {
                    preservedIncludes.emplace_back(TrimLineSpace(lines[i]));
                    continue;
                }
                if (type == "resource")
                {
                    const std::string key = makeResourceKey(attrs);
                    auto itId = attrs.find("id");
                    auto itPath = attrs.find("path");
                    auto itGuid = attrs.find("guid");
                    if (itId != attrs.end() && !itId->second.empty())
                    {
                        PreservedResourceSection r{};
                        r.key = key;
                        r.id = itId->second;
                        r.path = (itPath != attrs.end()) ? itPath->second : std::string{};
                        r.guid = (itGuid != attrs.end()) ? itGuid->second : std::string{};
                        preservedResources.push_back(r);
                        if (preservedResourceIdByKey.find(key) == preservedResourceIdByKey.end())
                            preservedResourceIdByKey[key] = r.id;
                        preservedResourceIds.insert(r.id);
                    }
                    continue;
                }
                if (type == "embed")
                {
                    PreservedEmbedBlock b{};
                    auto itId = attrs.find("id");
                    b.id = (itId != attrs.end()) ? itId->second : std::string{};
                    if (auto itGuid = attrs.find("guid"); itGuid != attrs.end())
                        b.guid = itGuid->second;
                    b.headerLine = TrimLineSpace(lines[i]);
                    size_t j = i + 1;
                    for (; j < lines.size(); ++j)
                    {
                        if (isHeaderLine(lines[j]))
                            break;
                        b.bodyLines.push_back(lines[j]);
                    }
                    while (!b.bodyLines.empty() && IsBlankOrCommentLine(b.bodyLines.back()))
                        b.bodyLines.pop_back();
                    preservedEmbeds.push_back(std::move(b));
                    i = j - 1;
                    continue;
                }

                // Skip bodies of other section types.
                size_t j = i + 1;
                for (; j < lines.size(); ++j)
                {
                    if (isHeaderLine(lines[j]))
                        break;
                }
                i = j - 1;
            }
        }
    }

    if (options.writePrefabHeader)
        out << "[prefab version=1]\n\n";
    else
    {
        out << "[scene name=\"" << sceneFilePath.stem().string() << "\" version=1";
        if (options.writeSimulationTick)
            out << " simulation_tick=" << world.GetSimulationClock().GetTick();
        if (!options.backupOf.empty())
            out << " backup_of=\"" << options.backupOf << "\"";
        out << "]\n\n";
    }
    const auto schemas = SceneSchemaRegistry::GetAllSorted();

    // If requested, re-serialize prefab instances back to [prefab] sections (plus [resource] lines),
    // rather than flattening all instantiated entities.
    std::vector<SavedPrefabInstance> prefabRoots;
    PrefabTemplates prefabTemplates(options);
    struct SubsceneRoot
    {
        ECS::EntityHandle h{};
        std::string id;         // SceneEntityTag of subscene root (instance id)
        std::string sourcePath; // as-authored resource path
        std::string sourceGuid; // optional
        bool hasOffset = false;
        float ox = 0, oy = 0, oz = 0;
        bool enabled = true;
    };
    std::vector<SubsceneRoot> subsceneRoots;
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> excluded; // instance roots and members, subscene roots and children, runtime-only entities

    // Runtime-only entities (HLOD proxies, spline placement pieces, terrain collider
    // tiles) are engine-created and reconstructed at runtime; they must never be written
    // to the scene, mirroring the prefab/subscene root exclusion below. Both emission
    // arms below consult `excluded`, so this holds whatever the preserve-* options say.
    for (auto h : entities)
    {
        if (world.HasComponent<Components::RuntimeOnlyEntity>(h))
            excluded.insert(h);
    }

    // An entity parented to a runtime-only one would emit a parent= naming no block
    // in the file, and the loader hard-rejects a missing parent — a scene that fails
    // to open, silently. Refuse the save and name the fix, as the instanced-parent
    // cases do. Keyed on the tag rather than on `excluded`, which also holds
    // prefab and subscene roots: those ARE written, as their own sections, and
    // parenting under one is legal.
    const auto RuntimeOnlyParentOf = [&world](ECS::EntityHandle h) -> ECS::EntityHandle
    {
        const auto* p = world.GetComponent<Components::Parent>(h);
        if (p && p->Entity.IsValid() && world.IsValid(p->Entity) &&
            world.HasComponent<Components::RuntimeOnlyEntity>(p->Entity))
        {
            return p->Entity;
        }
        return {};
    };

    if (options.preservePrefabInstances || options.preserveSubscenes)
    {
        if (options.preserveSubscenes)
        {
            for (auto h : entities)
            {
                const auto* ss = world.GetComponent<Components::SceneSubsceneInstance>(h);
                if (!ss)
                    continue;
                const std::string id = tagByEntity.count(h) ? tagByEntity[h] : SceneEntityFallbackId(h);
                SubsceneRoot r{};
                r.h = h;
                r.id = id;
                r.sourcePath = std::string(ss->SourcePath());
                r.sourceGuid = std::string(ss->SourceGuid());
                r.hasOffset = ss->hasOffset;
                r.ox = ss->offsetX;
                r.oy = ss->offsetY;
                r.oz = ss->offsetZ;
                r.enabled = !world.HasComponent<ECS::ComponentDisabled<Components::SceneSubsceneInstance>>(h);
                subsceneRoots.push_back(std::move(r));
            }
        }

        // Exclude subscene roots and their prefixed children from normal [entity] blocks.
        for (const auto& sr : subsceneRoots)
        {
            excluded.insert(sr.h);
            const std::string prefix = sr.id + ".";
            for (auto h : entities)
            {
                auto it = tagByEntity.find(h);
                if (it == tagByEntity.end())
                    continue;
                if (it->second.starts_with(prefix))
                    excluded.insert(h);
            }
        }

        SceneIOError collectError;
        if (!CollectPrefabInstances(world, entities, options, saveCtx, sceneFilePath, tagByEntity, excluded,
                                    prefabTemplates, prefabRoots, collectError))
            return SceneIOResult{std::move(collectError)};

        // Emit resources for prefab instances (deduped by guid/path).
        struct ResourceKey
        {
            std::string key;  // guid if present else path (with prefix)
            std::string path; // original path (as-authored)
            std::string guid; // optional
        };
        std::vector<ResourceKey> resourceKeys;
        resourceKeys.reserve(prefabRoots.size() + subsceneRoots.size());
        {
            FastHashSet<std::string, StringHash, std::equal_to<>> seen;
            for (const auto& instance : prefabRoots)
            {
                const std::string k =
                    !instance.sourceGuid.empty() ? ("guid:" + instance.sourceGuid) : ("path:" + instance.sourcePath);
                if (!seen.insert(k).second)
                    continue;
                resourceKeys.push_back(ResourceKey{k, instance.sourcePath, instance.sourceGuid});
            }
            for (const auto& sr : subsceneRoots)
            {
                const std::string k = !sr.sourceGuid.empty() ? ("guid:" + sr.sourceGuid) : ("path:" + sr.sourcePath);
                if (!seen.insert(k).second)
                    continue;
                resourceKeys.push_back(ResourceKey{k, sr.sourcePath, sr.sourceGuid});
            }
            std::sort(resourceKeys.begin(), resourceKeys.end(), [](const ResourceKey& a, const ResourceKey& b) { return a.key < b.key; });
        }

        // Determine resource ids, reusing any existing ids from the previous file (keyed by guid/path).
        FastHashMap<std::string, std::string, StringHash, std::equal_to<>> resourceIdByKey;
        resourceIdByKey.reserve(resourceKeys.size());
        FastHashSet<std::string, StringHash, std::equal_to<>> usedIds = preservedResourceIds;

        auto allocId = [&]() -> std::string
        {
            for (int n = 1;; ++n)
            {
                const std::string id = "res_" + std::to_string(n);
                if (usedIds.find(id) == usedIds.end())
                {
                    usedIds.insert(id);
                    return id;
                }
            }
        };

        for (const auto& rk : resourceKeys)
        {
            auto it = preservedResourceIdByKey.find(rk.key);
            if (it != preservedResourceIdByKey.end())
            {
                resourceIdByKey[rk.key] = it->second;
                usedIds.insert(it->second);
            }
            else
            {
                resourceIdByKey[rk.key] = allocId();
            }
        }

        // Emit preserved includes.
        for (const auto& inc : preservedIncludes)
        {
            std::string type;
            FastHashMap<std::string, std::string, StringHash, std::equal_to<>> attrs;
            if (ParseSectionHeader(inc, type, attrs))
            {
                if (auto itPath = attrs.find("path"); itPath != attrs.end())
                {
                    const std::string ckey = "include:path:" + itPath->second;
                    if (auto it = commentsBeforeSection.find(ckey); it != commentsBeforeSection.end())
                    {
                        for (const auto& l : it->second)
                            out << l << "\n";
                    }
                }
            }
            out << inc << "\n";
        }
        if (!preservedIncludes.empty())
            out << "\n";

        // Emit resources: keep any existing resource lines, then add missing required ones.
        FastHashSet<std::string, StringHash, std::equal_to<>> emittedKeys;
        emittedKeys.reserve(preservedResources.size() + resourceKeys.size());
        for (const auto& pr : preservedResources)
        {
            const std::string ckey = !pr.guid.empty() ? ("resource:guid:" + pr.guid) : ("resource:path:" + pr.path);
            if (auto it = commentsBeforeSection.find(ckey); it != commentsBeforeSection.end())
            {
                for (const auto& l : it->second)
                    out << l << "\n";
            }
            out << "[resource id=\"" << pr.id << "\"";
            if (!pr.path.empty())
                out << " path=\"" << pr.path << "\"";
            if (!pr.guid.empty())
                out << " guid=\"" << pr.guid << "\"";
            out << "]\n";
            emittedKeys.insert(pr.key);
        }
        for (const auto& rk : resourceKeys)
        {
            if (emittedKeys.find(rk.key) != emittedKeys.end())
                continue;
            const std::string ckey = !rk.guid.empty() ? ("resource:guid:" + rk.guid) : ("resource:path:" + rk.path);
            if (auto it = commentsBeforeSection.find(ckey); it != commentsBeforeSection.end())
            {
                for (const auto& l : it->second)
                    out << l << "\n";
            }

            // If we didn't already have a GUID in the authoring file, try to
            // resolve one via the registry. mintIfUnknown=true because the
            // [resource] section is a stable indirection target — every
            // entry should round-trip through reload, so we mint a fresh
            // guid for paths the registry hasn't observed yet (e.g. assets
            // imported in this session before scan completion).
            std::string guidOut = rk.guid;
            if (guidOut.empty())
                guidOut = HealGuidFromAuthoredPath(saveCtx, rk.path, /*mintIfUnknown=*/true);

            out << "[resource id=\"" << resourceIdByKey[rk.key] << "\"";
            if (!rk.path.empty())
                out << " path=\"" << rk.path << "\"";
            if (!guidOut.empty())
                out << " guid=\"" << guidOut << "\"";
            out << "]\n";
            emittedKeys.insert(rk.key);
        }
        if (!preservedResources.empty() || !resourceKeys.empty())
            out << "\n";

        // Emit embeds verbatim (they are not represented in the ECS world), except
        // that a block without a persisted identity gains one. The value written is
        // the identity this very file resolved to on load, so the first save after
        // this feature migrates the embed in place without moving it; from then on
        // the identity is a property of the block rather than of the scene's path.
        //
        // Only with a resolver bound: the derivation reproduces the identity a load
        // saw only if both agree on where the scene's GUID comes from. Stamping a
        // path-derived GUID into a file the editor loads registry-backed would
        // freeze the wrong identity, so a resolver-less save leaves the block
        // unmigrated (which is what it did before this attribute existed).
        for (const auto& eb : preservedEmbeds)
        {
            if (!eb.id.empty())
            {
                if (auto it = commentsBeforeSection.find("embed:" + eb.id); it != commentsBeforeSection.end())
                {
                    for (const auto& l : it->second)
                        out << l << "\n";
                }
            }
            if (eb.guid.empty() && !eb.id.empty() && saveCtx.Resolver)
            {
                const GUID legacyGuid = DeriveLegacyEmbedGuid(saveCtx.Resolver, sceneFilePath, eb.id);
                out << InsertHeaderAttribute(eb.headerLine, "guid", legacyGuid.ToString()) << "\n";
            }
            else
            {
                out << eb.headerLine << "\n";
            }
            for (const auto& l : eb.bodyLines)
                out << l << "\n";
            out << "\n";
        }

        // Sort prefab instances so an instance whose parent belongs to another comes after it.
        std::vector<size_t> sorted;
        sorted.reserve(prefabRoots.size());
        enum class Mark : uint8_t
        {
            None,
            Temp,
            Perm
        };
        std::vector<Mark> marks(prefabRoots.size(), Mark::None);
        std::function<bool(size_t)> dfs = [&](size_t i) -> bool
        {
            if (marks[i] == Mark::Perm)
                return true;
            if (marks[i] == Mark::Temp)
                return false;
            marks[i] = Mark::Temp;
            if (const auto parentInstance = prefabRoots[i].parentInstance)
            {
                if (!dfs(*parentInstance))
                    return false;
            }
            marks[i] = Mark::Perm;
            sorted.push_back(i);
            return true;
        };
        for (size_t i = 0; i < prefabRoots.size(); ++i)
        {
            if (marks[i] == Mark::None)
            {
                if (!dfs(i))
                {
                    return SceneIOResult{SceneIOError{sceneFilePath, 0, "Cycle detected in prefab instance parenting (cannot save)"}};
                }
            }
        }
        std::reverse(sorted.begin(), sorted.end());

        // Emit non-instanced entities first (depth-first hierarchy order matching the editor Hierarchy panel).
        std::vector<std::string> lines;
        for (auto h : entities)
        {
            lines.clear();
            if (excluded.count(h) > 0)
                continue;

            const std::string id = tagByEntity.count(h) ? tagByEntity[h] : SceneEntityFallbackId(h);

            if (const ECS::EntityHandle generatedParent = RuntimeOnlyParentOf(h); generatedParent.IsValid())
            {
                return SceneIOResult{SceneIOError{sceneFilePath, 0,
                         "Cannot save: entity '" + id + "' is parented under generated entity '" +
                             DescribeEntity(world, generatedParent) +
                             "', which is never written to the scene. Re-parent it under the entity that "
                             "generates those pieces."}};
            }

            // Parent
            std::string parentStr;
            if (auto* p = world.GetComponent<Components::Parent>(h))
            {
                auto it = tagByEntity.find(p->Entity);
                if (p->Entity.IsValid() && it != tagByEntity.end())
                    parentStr = it->second;
            }

            // Disallow parenting under a subscene's entity (cannot be represented in file). An entity
            // under a prefab instance's member is an entity added on the instance, written here.
            if (!parentStr.empty())
            {
                for (const auto& sr : subsceneRoots)
                {
                    const std::string pref = sr.id + ".";
                    if (parentStr.starts_with(pref))
                    {
                        return SceneIOResult{SceneIOError{sceneFilePath, 0, "Cannot save: entity '" + id + "' is parented under subscene-instanced entity '" + parentStr + "'"}};
                    }
                }
            }

            if (auto it = commentsBeforeSection.find("entity:" + id); it != commentsBeforeSection.end())
            {
                for (const auto& l : it->second)
                    out << l << "\n";
            }
            out << "[entity id=\"" << id << "\"";
            if (!parentStr.empty())
                out << " parent=\"" << parentStr << "\"";
            out << "]\n";

            for (const auto* schema : schemas)
            {
                if (schema)
                    schema->Serialize(world, h, saveCtx, lines);
            }
            SerializeReflectedComponents(world, h, saveCtx, lines);
            SerializeSwitchedOffComponents(world, h, lines);
            SerializePreservedComponents(world, h, lines);
            ApplyPreservedFieldOverrides(world, h, lines);
            RemoveDrivenLines(saveCtx, world, h, lines);
            for (const auto& l : lines)
                out << l << "\n";
            out << "\n";
        }

        // Emit prefab instance sections. Each body is what the instance changes in its prefab.
        for (size_t si : sorted)
        {
            const SavedPrefabInstance& instance = prefabRoots[si];
            const std::string rkKey =
                !instance.sourceGuid.empty() ? ("guid:" + instance.sourceGuid) : ("path:" + instance.sourcePath);
            const std::string sourceId = resourceIdByKey.count(rkKey) ? resourceIdByKey[rkKey] : std::string{};

            if (auto it = commentsBeforeSection.find("prefab:" + instance.id); it != commentsBeforeSection.end())
            {
                for (const auto& l : it->second)
                    out << l << "\n";
            }
            out << "[prefab id=\"" << instance.id << "\"";
            if (!sourceId.empty())
                out << " source=\"" << sourceId << "\"";
            if (!instance.parentId.empty())
                out << " parent=\"" << instance.parentId << "\"";
            out << "]\n";
            std::string body;
            WritePrefabInstanceBody(world, instance, prefabTemplates, saveCtx, schemas, body);
            out << body << "\n";
        }

        // Emit subscene instance sections (deterministic by id).
        std::sort(subsceneRoots.begin(), subsceneRoots.end(), [](const SubsceneRoot& a, const SubsceneRoot& b) { return a.id < b.id; });
        for (const auto& sr : subsceneRoots)
        {
            const std::string rkKey = !sr.sourceGuid.empty() ? ("guid:" + sr.sourceGuid) : ("path:" + sr.sourcePath);
            const std::string sourceId = resourceIdByKey.count(rkKey) ? resourceIdByKey[rkKey] : std::string{};

            if (auto it = commentsBeforeSection.find("subscene:" + sr.id); it != commentsBeforeSection.end())
            {
                for (const auto& l : it->second)
                    out << l << "\n";
            }
            out << "[subscene id=\"" << sr.id << "\"";
            if (!sourceId.empty())
                out << " source=\"" << sourceId << "\"";
            out << "]\n";

            if (sr.hasOffset)
                out << "offset = " << FormatFloat3(sr.ox, sr.oy, sr.oz) << "\n";
            if (!sr.enabled)
                out << "enabled = false\n";
            out << "\n";
        }
    }
    else
    {
        FastHashSet<std::string, StringHash, std::equal_to<>> usedTags;
        usedTags.reserve(tagByEntity.size());
        for (const auto& [entityId, tag] : tagByEntity)
            usedTags.insert(tag);
        for (auto h : entities)
        {
            if (excluded.count(h) == 0)
                AssignSceneLevelIdIfNeeded(world, h, tagByEntity, usedTags);
        }

        std::vector<std::string> lines;
        for (auto h : entities)
        {
            lines.clear();
            if (excluded.count(h) > 0)
                continue;

            const std::string id = tagByEntity.count(h) ? tagByEntity[h] : SceneEntityFallbackId(h);

            if (const ECS::EntityHandle generatedParent = RuntimeOnlyParentOf(h); generatedParent.IsValid())
            {
                return SceneIOResult{SceneIOError{sceneFilePath, 0,
                         "Cannot save: entity '" + id + "' is parented under generated entity '" +
                             DescribeEntity(world, generatedParent) +
                             "', which is never written to the scene. Re-parent it under the entity that "
                             "generates those pieces."}};
            }

            // Parent
            std::string parentStr;
            if (auto* p = world.GetComponent<Components::Parent>(h))
            {
                auto it = tagByEntity.find(p->Entity);
                if (p->Entity.IsValid() && it != tagByEntity.end())
                    parentStr = it->second;
            }

            out << "[entity id=\"" << id << "\"";
            if (!parentStr.empty())
                out << " parent=\"" << parentStr << "\"";
            out << "]\n";

            for (const auto* schema : schemas)
            {
                if (schema)
                    schema->Serialize(world, h, saveCtx, lines);
            }
            SerializeReflectedComponents(world, h, saveCtx, lines);
            SerializeSwitchedOffComponents(world, h, lines);
            SerializePreservedComponents(world, h, lines);
            ApplyPreservedFieldOverrides(world, h, lines);
            RemoveDrivenLines(saveCtx, world, h, lines);
            for (const auto& l : lines)
                out << l << "\n";
            out << "\n";
        }
    }

    if (options.hierarchyUi)
    {
        out << "\n[hierarchy_ui]\n";
        std::vector<std::string> sorted = options.hierarchyUi->expandedSceneEntityTags;
        std::sort(sorted.begin(), sorted.end());
        out << "expanded = " << FormatQuoted(Join(sorted, ",")) << "\n";
        out << "selection = " << FormatQuoted(Join(options.hierarchyUi->selectionSceneEntityTagsOrdered, ";")) << "\n";
    }

    if (options.editorCamera)
    {
        const SceneEditorCamera& c = *options.editorCamera;
        out << "\n[editor_camera]\n";
        out << "pos_x = " << FormatDouble(c.Position.X) << "\n";
        out << "pos_y = " << FormatDouble(c.Position.Y) << "\n";
        out << "pos_z = " << FormatDouble(c.Position.Z) << "\n";
        out << "yaw_deg = " << c.YawDeg << "\n";
        out << "pitch_deg = " << c.PitchDeg << "\n";
        out << "distance = " << c.Distance << "\n";
        out << "is_2d = " << (c.Is2D ? "true" : "false") << "\n";
    }

    std::string text = out.str();
    if (!commentsAtEnd.empty())
    {
        if (!text.ends_with("\n\n"))
            text += '\n';
        for (const std::string& commentLine : commentsAtEnd)
            text += commentLine + '\n';
    }
    if (!WriteTextFileAtomic(sceneFilePath, text))
    {
        Logger::Log::Error("Scene: failed to write '{}'", sceneFilePath.string());
        return SceneIOResult{SceneIOError{sceneFilePath, 0, "Failed to write file"}};
    }
    return SceneIOResult{std::nullopt, std::move(linesLeftOut)};
}

} // namespace GameEngine::Scene
