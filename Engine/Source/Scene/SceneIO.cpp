#include "Scene/SceneIO.h"

#include "AssetCore/PathNormalization.h"
#include "../Assets/AssetPathSyntax.h"
#include "FileSystem/SharedFileRead.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/PrefabInstance.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostParent.h"
#include "Components/SceneLostPrefab.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/SceneKeys.h"
#include "ECS/Components.h"
#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Memory/ScratchScope.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/DrivenFields.h"
#include "Scene/HierarchyPlaces.h"
#include "Scene/LostPartParent.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabOverrideWriter.h"
#include "Scene/PrefabPlacement.h"
#include "Scene/PreservedSceneText.h"
#include "Scene/SavedAssetPathTexts.h"
#include "Scene/SavedComponentSchemas.h"
#include "Scene/SavedEntityIds.h"
#include "Scene/SavedEntityOrder.h"
#include "Scene/SavedSceneFileTesting.h"
#include "Scene/SavedSections.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneFileIds.h"
#include "Scene/SceneMarkupComponents.h"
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
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <memory_resource>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::Scene
{
SceneDegradation::SaveEffect SceneDegradation::Skip::GetSaveEffect() const
{
    // A line of another file comes first: its kept text is in the world too, and a save compares it with the prefab, or
    // writes nothing of the subscene's objects.
    if (isInSubscene || GetAssetTypeFromExtension(PathToUtf8(file.extension())) == AssetType::Prefab)
        return SaveEffect::LeavesInItsFile;
    return preserved ? SaveEffect::WritesBack : SaveEffect::Removes;
}

std::size_t SceneDegradation::CountOf(SaveEffect effect) const
{
    return static_cast<std::size_t>(std::ranges::count(skips, effect, &Skip::GetSaveEffect));
}

std::string SceneDegradation::DescribeSave() const
{
    if (skips.empty())
        return {};
    std::vector<std::string> parts;
    if (const std::size_t count = CountOf(SaveEffect::Removes); count > 0)
        parts.push_back(std::format("removes {} of them from the scene file", count));
    if (const std::size_t count = CountOf(SaveEffect::WritesBack); count > 0)
        parts.push_back(std::format("writes {} of them back unchanged", count));
    if (const std::size_t count = CountOf(SaveEffect::LeavesInItsFile); count > 0)
        parts.push_back(std::format("leaves {} of them unchanged in the file of a prefab or a subscene", count));
    std::string sentence = "Saving ";
    for (std::size_t index = 0; index < parts.size(); ++index)
    {
        if (index > 0)
            sentence += index + 1 == parts.size() ? " and " : ", ";
        sentence += parts[index];
    }
    return sentence.append(".");
}

// What a save of the scene does with one line, for the log.
static std::string_view SaveEffectText(SceneDegradation::SaveEffect effect)
{
    switch (effect)
    {
    case SceneDegradation::SaveEffect::WritesBack:
        return "a save writes it back";
    case SceneDegradation::SaveEffect::Removes:
        return "a save does not keep it";
    case SceneDegradation::SaveEffect::LeavesInItsFile:
        return "a save of the scene does not change that file";
    }
    return {};
}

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

// True for the root of a subscene, and for the root of an instance whose prefab did not load: an id that starts with
// the id of the root and a dot names an object of that file, and it can be one that is not there.
static bool CanLackObjects(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.HasComponent<Components::SceneSubsceneInstance>(entity) ||
           world.HasComponent<Components::SceneLostPrefab>(entity);
}

// The id that `field` names in its subscene, from the dot on, when `field` is a kept link into one (KeepRefusedLine):
// its one named entity is the subscene, or the instance whose prefab did not load. Empty for each other kept line, also
// for one that waits for its field: it can be a text that only starts like the id of a subscene, for example
// "village.intro".
static std::string IdInSubscene(const ECS::PreservedField& field)
{
    std::string id;
    if (field.AwaitsField || field.NamedEntities.size() != 1 || !ParseQuotedString(field.RawText, id))
        return {};
    const std::string& subsceneId = field.NamedEntities.front().first;
    return id.size() > subsceneId.size() && id.starts_with(subsceneId) && id[subsceneId.size()] == '.'
               ? id.substr(subsceneId.size())
               : std::string();
}

// Whether `field` is a kept link into a subscene that is no longer in the world. A save leaves such a line out.
static bool HasLostItsSubscene(const ECS::World& world, const ECS::PreservedField& field)
{
    return !IdInSubscene(field).empty() && !CanLackObjects(world, field.NamedEntities.front().second);
}

bool NamesNoObject(const ECS::PreservedField& field)
{
    return !field.AwaitsField && field.NamedEntities.size() == 1 && !field.NamedEntities.front().second.IsValid() &&
           IdInSubscene(field).empty();
}

bool SkipIsOutstanding(const ECS::World& world, const SceneDegradation::Skip& skip)
{
    // The instance removes the child, so a line under it has no effect and a save drops it.
    if (skip.kind == SceneDegradation::SkipKind::UnderRemovedEntity)
        return false;
    if (skip.kind == SceneDegradation::SkipKind::LostFile)
        return CanLackObjects(world, skip.entityHandle);
    if (skip.kind == SceneDegradation::SkipKind::LostParent)
        return FindLostParent(world, skip.entityHandle) != nullptr;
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
            return !HasLostItsSubscene(world, f);
    }
    return false;
}

std::size_t OutstandingSkipCount(const ECS::World& world, const SceneDegradation& census,
                                 std::optional<SceneDegradation::SaveEffect> effect)
{
    std::size_t n = 0;
    for (const SceneDegradation::Skip& s : census.skips)
        n += (!effect || s.GetSaveEffect() == *effect) && SkipIsOutstanding(world, s) ? 1u : 0u;
    return n;
}

GUID DeriveEmbedGuid(ISceneAssetResolver* resolver, const std::filesystem::path& sceneFile, std::string_view embedId)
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

namespace
{
// The identity that a load of `sceneFile` gives the [embed] section `embedId`, whose header has the attribute
// guid=`authoredGuid`. The attribute wins: a rename of the scene does not change it. A section without one, or with
// one that does not parse (GUID's string constructor gives null), has the derived identity.
GUID ResolveEmbedGuid(ISceneAssetResolver* resolver, const std::filesystem::path& sceneFile, std::string_view embedId,
                      const std::string& authoredGuid)
{
    GUID guid(authoredGuid);
    if (resolver && !guid.IsNull())
        guid = resolver->ResolveGuid(guid);
    return guid.IsNull() ? DeriveEmbedGuid(resolver, sceneFile, embedId) : guid;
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
                outRef = AssetReference(guid, canonicalType, PathToNativeUtf8(canonicalPath));
                return true;
            }
        }

        // Infer type from extension (fallback when metadata isn't available).
        if (!absPath.empty())
        {
            const auto ext = PathToNativeUtf8(absPath.extension());
            const AssetType type = GetAssetTypeFromExtension(ext);
            outRef = AssetReference(guid, type, PathToNativeUtf8(absPath));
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

        const GUID embedGuid = ResolveEmbedGuid(ctx.Resolver, *ctx.SceneFile, resourceId, eit->second.Guid);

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
// `path` as a save writes it, relative to ctx.AssetRoot (SavedAssetPathTexts::RelativeText). A context of a save
// reads the texts of that save; another context resolves the path on disk now.
std::string RelativizeToAssetRoot(const SceneWriteContext& ctx, const std::filesystem::path& path)
{
    if (ctx.AssetPathTexts)
        return ctx.AssetPathTexts->RelativeText(path);
    return SavedAssetPathTexts(ctx.AssetRoot).RelativeText(path);
}

// Map an authored asset path to the file that supplies it. The resolver owns the
// mount search (project first, then the other registered sources; an `alias:`
// prefix pins one), so a scene shipped on the editor mount binds its editor-mount
// assets while a project asset at the same relative path still wins. Without a
// resolver, or when it cannot name a candidate at all, the path anchors to the
// asset root, then to the owner file's directory — the shape tools and tests
// without an AssetManager-backed resolver take, since a resolver that has one
// answers with its project-root candidate even on a miss. A path that AssetPathSyntax refuses gives empty.
std::filesystem::path ResolveAuthoredAssetPath(const SceneReadContext& ctx,
                                               const std::filesystem::path& ownerFile,
                                               const std::filesystem::path& authoredPath)
{
    if (authoredPath.is_absolute())
        return authoredPath;
    if (AssetPathSyntax::WarnIfColonAfterPrefix(authoredPath))
        return {};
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
// Text that is not UTF-8, or a path that AssetPathSyntax refuses, names no file: the result is empty.
std::filesystem::path AbsolutizeAuthoredPath(const SceneWriteContext& ctx, std::string_view authoredPath)
{
    std::filesystem::path p = PathFromUtf8IfValid(authoredPath).value_or(std::filesystem::path{});
    if (p.empty() || p.is_absolute())
        return p;
    if (AssetPathSyntax::WarnIfColonAfterPrefix(p))
        return {};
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
    if (abs.empty())
        return {};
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
    outPath = RelativizeToAssetRoot(ctx, absolutePath);
    return true;
}

// FormatAssetRef for a line of a save. The save records a path that the line cannot hold.
static std::string FormatSavedAssetRef(const SceneWriteContext& ctx, const std::string& path, const std::string& guid)
{
    if (ctx.AssetPathTexts && !FitsQuotedValue(path))
        ctx.AssetPathTexts->RecordPathLeftOut(path, !guid.empty());
    return FormatAssetRef(path, guid);
}

std::string FormatAssetReferenceForSave(const SceneWriteContext& ctx,
                                        const GUID& guid,
                                        std::string_view authoredPath)
{
    if (const std::string* embedId = ctx.EmbedIdByGuid ? ctx.EmbedIdByGuid->Find(guid) : nullptr)
        return "#" + *embedId;
    // The text of a reference to an asset that the database knows follows from its GUID alone.
    if (ctx.AssetPathTexts)
    {
        if (const std::string* known = ctx.AssetPathTexts->FindReference(guid))
            return *known;
    }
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

        // Healing pass 1: trust the guid if the resolver knows it.
        if (!guid.IsNull())
        {
            const GUID canonical = resolver->ResolveGuid(guid);
            std::filesystem::path canonicalPath;
            AssetType canonicalType = AssetType::Unknown;
            if (resolver->TryGetPathAndType(canonical, canonicalPath, canonicalType))
            {
                std::string known =
                    FormatSavedAssetRef(ctx, RelativizeToAssetRoot(ctx, canonicalPath), canonical.ToString());
                if (ctx.AssetPathTexts)
                    ctx.AssetPathTexts->KeepReference(guid, known);
                return known;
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
            const std::string healed = ctx.KeepMissingIdentity
                                           ? std::string()
                                           : HealGuidFromAuthoredPath(ctx, authoredPath, /*mintIfUnknown=*/false);
            if (!healed.empty())
            {
                outPath = RelativizeToAssetRoot(ctx, abs);
                outGuid = healed;
                return FormatSavedAssetRef(ctx, outPath, outGuid);
            }
            // A refused path names no file: the save keeps the text that the scene authored.
            if (abs.empty() && PathFromUtf8IfValid(authoredPath))
                outPath = std::string(authoredPath);
            else
                outPath = RelativizeToAssetRoot(ctx, abs);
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

    return FormatSavedAssetRef(ctx, outPath, outGuid);
}

// True when something supplies the asset `guid` at `path`: the asset database lists it, or the game's content or the disk
// has the file. A game lists a cooked texture and has no source file for it.
static bool HasAsset(const ISceneAssetResolver& resolver, const GUID& guid, const std::filesystem::path& path)
{
    std::filesystem::path listedPath;
    AssetType type = AssetType::Unknown;
    return resolver.TryGetPathAndType(guid, listedPath, type) || FileSystem::ContentOrDiskHasFile(path);
}

// Records on the target world that no asset has `guid`, with the path that the scene text gives for it. The log names
// the asset when the world has no record of it yet, so it names each one once.
static void NoteMissingAsset(const SceneReadContext& ctx, const GUID& guid, std::string_view path)
{
    if (ctx.TargetWorld)
    {
        ECS::UnresolvedComponentStore& store = ctx.TargetWorld->GetUnresolvedComponents();
        const bool isKnown = store.FindUnresolvedReference(guid.ToString()) != nullptr;
        store.NoteUnresolvedReference(guid.ToString(), std::string(path));
        if (isKnown)
            return;
    }
    if (ctx.Resolver)
        Logger::Log::Warning("Scene: the asset {} is missing. The scene keeps the reference and finds the asset again "
                             "when it comes back.",
                             path.empty() ? guid.ToString() : std::format("'{}' ({})", path, guid.ToString()));
}

// Tells the resolver that a reference with the unknown `guid` uses the asset `found` at `path`. When `found` has that
// GUID, only the record of the file was missing, and it is the asset that was meant.
static void NoteFoundByPath(const SceneReadContext& ctx, const GUID& guid, std::string_view path, const GUID& found)
{
    // A save copies the lines of an [embed] as they are, so nothing that a person does in the editor settles them.
    const bool isInEmbed = !ctx.EmbedsInMaterialization.Empty();
    if (isInEmbed || guid.IsNull() || found == guid || found == ctx.Resolver->ResolveGuid(guid))
        return;
    const bool hasFile = ctx.SceneFile && !ctx.IsCopyOfScene;
    ctx.Resolver->NoteReferenceFoundByPath({.UserFile = hasFile ? *ctx.SceneFile : std::filesystem::path(),
                                            .Guid = guid,
                                            .Path = std::string(path),
                                            .Found = found,
                                            .Places = ctx.CountsPlaces ? 1u : 0u});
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
                                        PathToNativeUtf8(canonicalPath));
                return true;
            }
        }

        // Path 2 (cross-project recovery): GUID unknown but the authored path names a
        // file on some mount. The resolver of a running game gives a GUID to any path, so
        // a reference with a GUID of its own takes it only when the asset is there: the
        // GUID of a missing asset is what finds the asset when it comes back.
        const std::optional<std::filesystem::path> authored = PathFromUtf8IfValid(authoredPath);
        if (authored && !authored->empty() && ctx.Resolver)
        {
            const std::filesystem::path abs =
                ResolveAuthoredAssetPath(ctx, ctx.SceneFile ? *ctx.SceneFile : std::filesystem::path{}, *authored);
            const GUID derived = abs.empty() ? GUID::Null() : ctx.Resolver->GetOrCreateAssetGuid(abs);
            if (!derived.IsNull() && (parsedGuid.IsNull() || HasAsset(*ctx.Resolver, derived, abs)))
            {
                NoteFoundByPath(ctx, parsedGuid, authoredPath, derived);
                outRef = AssetReference(derived, expectedType, PathToNativeUtf8(abs));
                return true;
            }
            if (ctx.MissingAssetFiles)
                ctx.MissingAssetFiles->push_back(abs);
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
            const GUID chased = ctx.Resolver ? ctx.Resolver->ResolveGuid(parsedGuid) : GUID::Null();
            const bool isMoved = !chased.IsNull() && chased != parsedGuid;
            if (!isMoved)
                NoteMissingAsset(ctx, parsedGuid, authoredPath);
            outRef = AssetReference(isMoved ? chased : parsedGuid, expectedType, std::string(authoredPath));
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

// The prefix of the ids of a scene that comes beside the entities of `world`: "import_N.", with the first N that none of
// them has. The text of an id stays for the life of the process, so a zone that a game adds again and again needs the ids
// of a zone that is gone, not new ones.
static std::string IdPrefixOfAddedScene(ECS::World& world)
{
    constexpr std::string_view kAddedScene = "import_";
    FastHashSet<uint64_t> taken;
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
        [&taken, kAddedScene](ECS::EntityHandle, const Components::SceneEntityTag& tag)
        {
            const std::string_view first = Components::FirstIdOf(tag.View());
            if (!first.starts_with(kAddedScene))
                return;
            if (const std::optional<uint64_t> number = ParseUnsigned(first.substr(kAddedScene.size())))
                taken.insert(*number);
        });
    uint64_t number = 1;
    while (taken.contains(number))
        ++number;
    return std::format("{}{}.", kAddedScene, number);
}

bool ReadTextFile(const std::filesystem::path& p, std::string& out)
{
    return ReadFileTextShared(p, out);
}

bool WriteTextFileAtomic(const std::filesystem::path& p, const std::string& text, std::string* reason)
{
    std::error_code ec;
    std::filesystem::create_directories(FileSystem::ExtendedLengthPath(p.parent_path()), ec);
    if (!FileSystem::ReplaceFileContents(p, text, reason))
        return false;
    // Each write has a temporary file of its own name, so a good write removes the temporary file of a writer that died.
    FileSystem::RemoveOrphanedTemporarySiblingsOf(p);
    return true;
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

// The [scene] header is in the first bytes of a file, below the comments above it. A file whose header starts later
// gives no attribute.
constexpr std::size_t kHeaderReadBytes = 4096;

// The value of `key` in the [scene] header of a file. Empty text when no file is there, or when the file has no such
// header or attribute. nullopt when a file is there that does not open or read now.
static std::optional<std::string> ReadSceneHeaderAttribute(const std::filesystem::path& sceneFilePath,
                                                           std::string_view key)
{
    SharedFileReader reader(sceneFilePath);
    std::string head(kHeaderReadBytes, '\0');
    const int64 got = reader.IsOpen() ? reader.Read(head.data(), head.size()) : -1;
    if (got < 0)
    {
        // A backup that a save of a web page lost is no regular file until it comes back, but its name is taken.
        std::filesystem::path extended;
        std::error_code ec;
        const bool isFolder = std::filesystem::is_directory(FileSystem::SystemPathOf(sceneFilePath, extended), ec);
        if (!isFolder && FileSystem::IsNameTaken(sceneFilePath))
            return std::nullopt;
        return std::string{};
    }
    head.resize(static_cast<std::size_t>(got));
    for (const std::string_view lineView : Split(head, '\n'))
    {
        const std::string line(lineView);
        if (IsBlankOrCommentLine(line))
            continue;
        Section header;
        if (!ParseSectionHeader(line, header.type, header.attrs) || header.type != "scene")
            return std::string{};
        return std::string(FindAttribute(header.attrs, key).value_or(std::string_view{}));
    }
    return std::string{};
}

std::optional<std::string> ReadSceneBackupOf(const std::filesystem::path& sceneFilePath)
{
    return ReadSceneHeaderAttribute(sceneFilePath, "backup_of");
}

std::string ReadSceneHeaderName(const std::filesystem::path& sceneFilePath)
{
    return ReadSceneHeaderAttribute(sceneFilePath, "name").value_or(std::string{});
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

// True for identifiers with "::" between them, or in front of the first one: "Health", "Combat::Health", "::Health".
static bool IsComponentName(std::string_view name)
{
    constexpr std::string_view kScope = "::";
    if (name.starts_with(kScope))
        name.remove_prefix(kScope.size());
    while (true)
    {
        const size_t scope = name.find(kScope);
        const std::string_view part = name.substr(0, scope);
        if (part.empty() || IsAsciiDigit(part.front()) ||
            !std::ranges::all_of(part, [](char c) { return IsAsciiAlphanumeric(c) || c == '_'; }))
            return false;
        if (scope == std::string_view::npos)
            return true;
        name.remove_prefix(scope + kScope.size());
    }
}

// Reads a line that is only a component name as a component with no fields: the line such a component
// writes. Apply adds a registered one and keeps any other one. Any other line stays unread.
// outCompAuthored is the name as written.
static bool ParseBareComponentLine(std::string_view line, std::string_view& outCompAuthored)
{
    const std::string_view name = TrimLineSpace(line);
    if (!IsComponentName(name))
        return false;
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

// Index only long entity sections. The key views point into the input text. Vector growth can move
// components and properties, so each entry stores the property's position within its component.
struct EntityPropertyIndex
{
    struct Key
    {
        std::string_view Component;
        std::string_view Property;

        bool operator==(const Key& other) const
        {
            return EqualsIgnoreCase(Property, other.Property) && EqualsIgnoreCase(Component, other.Component);
        }
    };

    using Hash = decltype([](const Key& key) {
        const auto seed = Hashing::Fnv1a64IgnoreCase(key.Component);
        return static_cast<size_t>(Hashing::Fnv1a64IgnoreCase(key.Property, seed));
    });

    Memory::ScratchScope Scratch;
    std::pmr::unordered_map<Key, size_t, Hash> Positions{&Scratch.Resource()};
};

// Keep the first position of a field and the last value, spelling and source line.
static void SetComponentProp(SceneDoc::ComponentProps& comp, const ComponentLine& parts, int line,
                             EntityPropertyIndex* index = nullptr)
{
    SceneDoc::PropValue value{std::string(parts.value), line, std::string(parts.property)};
    if (index)
    {
        const EntityPropertyIndex::Key key{parts.component, parts.property};
        auto [it, inserted] = index->Positions.try_emplace(key, comp.props.size());
        if (!inserted)
        {
            comp.props[it->second].second = std::move(value);
            return;
        }
    }
    else
    {
        for (auto& kv : comp.props)
        {
            if (EqualsIgnoreCase(kv.first, parts.property))
            {
                kv.second = std::move(value);
                return;
            }
        }
    }
    comp.props.emplace_back(ToLowerAscii(parts.property), std::move(value));
}

// Collect short sections as views before allocating their owning vectors. Each component's
// fields form a chain of one-based indices into Fields. Zero ends the chain. Indices survive
// a spill. The component's first spelling and each field's last spelling survive a repeat.
struct EntityFields
{
    struct Group
    {
        std::string_view Name;
        size_t Count;
        size_t Last;
    };
    struct Field
    {
        std::string_view Name;
        std::string_view Value;
        int Line;
        size_t Owner;
        size_t Previous;
    };

    // In a large scene, fewer than 1 in 10,000 entities had more than 8 components.
    // Keeping 16 fields inline leaves room above the average of 10 per entity.
    InlineVector<Group, 8> Groups;
    InlineVector<Field, 16> Fields;

    void Add(const ComponentLine& parts, int line)
    {
        size_t index = 0;
        while (index < Groups.Size() && !EqualsIgnoreCase(Groups[index].Name, parts.component))
            ++index;
        if (index == Groups.Size())
            Groups.PushBack({parts.component, 0, 0});
        if (parts.property.empty())
            return;

        Group& group = Groups[index];
        for (size_t at = group.Last; at; at = Fields[at - 1].Previous)
        {
            Field& field = Fields[at - 1];
            if (EqualsIgnoreCase(field.Name, parts.property))
            {
                field.Name = parts.property;
                field.Value = parts.value;
                field.Line = line;
                return;
            }
        }
        Fields.PushBack({parts.property, parts.value, line, index, group.Last});
        group.Last = Fields.Size();
        ++group.Count;
    }

    void Write(SceneDoc::ComponentProperties& components)
    {
        components.reserve(Groups.Size());
        for (const auto& group : Groups)
        {
            components.push_back({ToLowerAscii(group.Name), std::string(group.Name), {}});
            components.back().props.reserve(group.Count);
        }
        for (const auto& field : Fields)
        {
            SceneDoc::PropValue value{std::string(field.Value), field.Line, std::string(field.Name)};
            components[field.Owner].props.emplace_back(ToLowerAscii(field.Name), std::move(value));
        }
        Groups.Clear();
        Fields.Clear();
    }
};

// The line of a [subscene] section with its place among its siblings: the one that an [entity] section has.
constexpr std::string_view kSubscenePlaceKey = "HierarchyOrder.order";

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
// '/' or a space. The empty address, the root's, reads too.
static bool IsValidOverrideAddress(std::string_view address)
{
    for (const std::string_view id : Split(address, '.'))
    {
        if (id.empty() || id.find_first_of("/ \t") != std::string_view::npos)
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

// The end of each message whose cause can be a file of an older engine.
constexpr std::string_view kConvertProjectAdvice =
    "For a project of an older engine, run convert_project.py on the project";

// A [blueprint] section, which convert_project.py turns into [prefab], is refused with the script's name.
static std::string BlueprintSectionMessage(int headerLine)
{
    return "Unknown section [blueprint] at line " + std::to_string(headerLine) +
           ". Rename it to [prefab] and the source file to .prefab, or run "
           "convert_project.py on the project.";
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
// component, or a removed entity. Any other line, such as the name of a component alone, is kept as unread for the
// load report.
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

    // '/' never occurs in "Component.field", so the first '/' left of the '=' ends the address.
    const std::size_t eq = line.find('=');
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
    SetComponentProp(FindOrAppendComponent(fields->components, parts.component), parts, lineNo);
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

// False, with the fix, when a section that places a file has no id or no source.
static bool HasIdAndSource(const Section& section, std::optional<std::string_view> id,
                           std::optional<std::string_view> source, std::string* outError, int* outErrorLine)
{
    if (id && !id->empty() && source && !source->empty())
        return true;
    if (outError)
        *outError = std::format("Line {0}: a [{1}] section needs id and source: [{1} id=\"...\" source=\"...\"]",
                                section.headerLine, section.type);
    if (outErrorLine)
        *outErrorLine = section.headerLine;
    return false;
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
        // A header without its end is no line of the section before it: the lines below it belong to its own object.
        if (LacksSectionHeaderEnd(t))
        {
            if (outError)
                *outError = std::format("The section header at line {} does not end with ']'. Correct the line{}",
                                        line.number, kThenLoadAgain);
            if (outErrorLine)
                *outErrorLine = line.number;
            return false;
        }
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
        out.name = name ? std::string(*name) : PathToNativeUtf8(filePath.stem());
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

    // A save writes a section of an unknown type again, after the ones of the world. A load that read it would take the
    // old values, so no code below sees such a section.
    std::erase_if(sections, [](const Section& section) { return !IsKnownSectionType(section.type); });

    EntityFields shortFields;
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
            if (!id || id->empty())
            {
                if (outError)
                    *outError =
                        std::format("Line {}: an [entity] section needs an id: [entity id=\"...\"]", s.headerLine);
                if (outErrorLine)
                    *outErrorLine = s.headerLine;
                return false;
            }
            e.id = *id;
            e.headerLine = s.headerLine;
            if (const std::optional<std::string_view> parent = FindAttribute(s.attrs, "parent"); parent && !parent->empty())
                e.parent = std::string(*parent);

            // Skip map setup for short sections. At 64 distinct fields a single component takes 2,016 linear comparisons.
            constexpr size_t kIndexMinLines = 64;
            std::optional<EntityPropertyIndex> index;
            if (s.bodyLines.size() >= kIndexMinLines)
                index.emplace().Positions.reserve(s.bodyLines.size());
            for (const auto& [ln, l] : s.bodyLines)
            {
                ComponentLine parts{};
                if (!ReadComponentLine(l, parts))
                {
                    std::string_view bareName;
                    if (!ParseBareComponentLine(l, bareName))
                    {
                        e.unreadLines.emplace_back(ln, l);
                        continue;
                    }
                    parts = {bareName, {}, {}};
                }
                if (!index)
                {
                    shortFields.Add(parts, ln);
                    continue;
                }
                auto& component = FindOrAppendComponent(e.components, parts.component);
                if (!parts.property.empty())
                    SetComponentProp(component, parts, ln, &*index);
            }
            if (!index)
                shortFields.Write(e.components);

            out.entities.push_back(std::move(e));
            continue;
        }
        if (s.type == "prefab")
        {
            // Prefab instance section in a scene
            SceneDoc::PrefabInstanceSection instance{};
            const std::optional<std::string_view> id = FindAttribute(s.attrs, "id");
            const std::optional<std::string_view> source = FindAttribute(s.attrs, "source");
            if (!HasIdAndSource(s, id, source, outError, outErrorLine))
                return false;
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
            if (!HasIdAndSource(s, id, source, outError, outErrorLine))
                return false;
            ss.id = *id;
            ss.sourceResourceId = *source;
            if (const auto parent = FindAttribute(s.attrs, "parent"); parent && !parent->empty())
                ss.parent = std::string(*parent);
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
                std::string_view key, value;
                if (ParsePropertyLine(l, key, value) && EqualsIgnoreCase(key, kSubscenePlaceKey))
                {
                    std::string reason;
                    std::int32_t place = 0;
                    if (!ParseInteger(value, place, &reason))
                    {
                        if (outError)
                            *outError = std::format("The place of the subscene '{}' at line {} does not read: {}. Write a "
                                                    "whole number, or remove the line",
                                                    ss.id, ln, reason);
                        if (outErrorLine)
                            *outErrorLine = ln;
                        return false;
                    }
                    ss.place = place;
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

        // [blueprint] is the instance section's old name, refused with the conversion that fixes the file.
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

bool HasResourceOrEmbedId(const SceneDoc& doc, std::string_view resourceId)
{
    return doc.resources.find(resourceId) != doc.resources.end() ||
           doc.embeds.find(resourceId) != doc.embeds.end();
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

// The Name that a section's `components` give its object, in quotes, or `unnamed` when they give none.
std::string NameInSection(const SceneDoc::ComponentProperties& components, std::string_view unnamed)
{
    for (const SceneDoc::ComponentProps& component : components)
    {
        if (component.name != "name")
            continue;
        for (const auto& [property, value] : component.props)
        {
            std::string name;
            if (property == "value" && ParseQuotedString(value.value, name) && !name.empty())
                return "\"" + name + "\"";
        }
    }
    return std::string(unnamed);
}

// Names the first two objects of `doc` that have the id `entityId`, with their lines, and a free id for the second one.
// The instances come first, so an instance keeps its id when the other object is an entity: a parent and a field
// that name a part of an instance start with that id. The subscenes come last, because no parent names one.
std::string DuplicateEntityIdMessage(const SceneDoc& doc, std::string_view entityId)
{
    std::vector<std::pair<std::string, int>> objects; // the text that names it, its header line
    FastHashSet<std::string, StringHash, std::equal_to<>> used;
    for (const SceneDoc::PrefabInstanceSection& instance : doc.prefabInstances)
    {
        used.insert(instance.id);
        if (instance.id != entityId)
            continue;
        const auto root = std::find_if(instance.changedFields.begin(), instance.changedFields.end(),
                                       [](const auto& fields) { return fields.address.empty(); });
        objects.emplace_back(root != instance.changedFields.end()
                                 ? NameInSection(root->components, "a prefab instance")
                                 : std::string("a prefab instance"),
                             instance.headerLine);
    }
    for (const SceneDoc::Entity& entity : doc.entities)
    {
        used.insert(entity.id);
        if (entity.id == entityId)
            objects.emplace_back(NameInSection(entity.components, "an entity"), entity.headerLine);
    }
    const bool isSubsceneSecond = objects.size() < 2;
    for (const SceneDoc::Subscene& subscene : doc.subscenes)
    {
        used.insert(subscene.id);
        if (subscene.id == entityId)
            objects.emplace_back("a subscene", subscene.headerLine);
    }
    const std::string id(entityId);
    const std::string freeId = AllocateUniqueSceneEntityId(id, used);
    const std::string firstLine = std::to_string(objects[0].second);
    const std::string secondLine = std::to_string(objects[1].second);
    const std::string more = objects.size() > 2
                                 ? " " + FormatCount(objects.size() - 2, "more has it too.", "more have it too.")
                                 : std::string();
    // The id of an object of a subscene starts with the id of the subscene.
    const std::string changeLinks =
        isSubsceneSecond ? std::format(" In each field and each parent that names an object of the subscene on line "
                                       "{}, change \"{}.\" to \"{}.\".",
                                       secondLine, id, freeId)
                         : std::string();
    return "Two objects have the id \"" + id + "\": " + objects[0].first + " on line " + firstLine + " and " +
           objects[1].first + " on line " + secondLine + "." + more + " Change the id on line " + secondLine +
           " to \"" + freeId + "\" in a text editor. A parent or a reference that uses the old id then means the " +
           "object on line " + firstLine + "." + changeLinks;
}

// Records `entityId` as used by the section of `doc` on `headerLine`. False, with the cause and the fix, when an
// earlier section already uses it: the ids of entities, prefab instances and subscenes share one namespace.
bool ClaimEntityId(const SceneDoc& doc, EntityValidationMap& entitiesById, std::string_view entityId, int headerLine,
                   const std::optional<std::string>& parent, std::string* outError, int* outErrorLine)
{
    const EntityValidationEntry entry{
        parent.has_value() ? std::optional<std::string_view>(*parent) : std::nullopt, ParentCycleMark::None};
    if (entitiesById.emplace(entityId, entry).second)
        return true;
    if (outError)
        *outError = DuplicateEntityIdMessage(doc, entityId);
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
        // A part of an instance ("lamp.bulb") leads on to the parent of the instance.
        const auto parentIt = entitiesById.find(Components::FirstIdOf(*entry.Parent));
        if (parentIt != entitiesById.end())
        {
            if (!VisitParentChain(entitiesById, parentIt->second))
                return false;
        }
    }
    entry.Mark = ParentCycleMark::Visited;
    return true;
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

// False, with the line and the fix, when `id` holds a separator.
static bool ValidateEntityId(const std::string& id, int headerLine, std::string* outError, int* outErrorLine)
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
                        "'. An id never holds '.', '/' or '~': '.' joins ids in a scene identity and in an address, "
                        "'/' separates an address from its component line, and '~' is kept for marks of the file "
                        "format. Rename it, for example to \"" +
                        renamed + "\".";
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

bool NamesInstanceMember(const InstanceIdSet& instanceIds, std::string_view parent)
{
    const std::size_t dot = parent.find('.');
    if (dot != std::string_view::npos && dot + 1 == parent.size())
        return false;
    return instanceIds.contains(parent.substr(0, dot));
}

static std::string MissingParentMessage(std::string_view parent, std::string_view child)
{
    return std::format("Missing parent '{}' for {}. Write the id of an object of this file, or the id of a prefab "
                       "instance or a subscene, '.' and the address of its part. {}.",
                       parent, child, kConvertProjectAdvice);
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
        if (!ValidateEntityId(entity.id, entity.headerLine, outError, outErrorLine))
            return false;
    }
    for (const SceneDoc::PrefabInstanceSection& prefabInstance : doc.prefabInstances)
    {
        if (!ValidateEntityId(prefabInstance.id, prefabInstance.headerLine, outError, outErrorLine))
            return false;
    }
    for (const SceneDoc::Subscene& subscene : doc.subscenes)
    {
        if (!ValidateEntityId(subscene.id, subscene.headerLine, outError, outErrorLine))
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

    // id -> optional parent view and cycle mark for every entity and prefab instance, the instances first
    // (DuplicateEntityIdMessage).
    EntityValidationMap entitiesById;
    entitiesById.reserve(doc.entities.size() + doc.prefabInstances.size());
    for (const SceneDoc::PrefabInstanceSection& prefabInstance : doc.prefabInstances)
    {
        if (!ClaimEntityId(doc, entitiesById, prefabInstance.id, prefabInstance.headerLine, prefabInstance.parent,
                           outError, outErrorLine))
            return false;
    }
    for (const SceneDoc::Entity& entity : doc.entities)
    {
        if (!ClaimEntityId(doc, entitiesById, entity.id, entity.headerLine, entity.parent, outError, outErrorLine))
            return false;
    }

    // Parent refs name an entity, an instance or a subscene of the same file, or an entity inside one of its
    // instances or subscenes (NamesInstanceMember), which the load links once that one is placed.
    InstanceIdSet instanceIds;
    instanceIds.reserve(doc.prefabInstances.size() + doc.subscenes.size());
    for (const SceneDoc::PrefabInstanceSection& prefabInstance : doc.prefabInstances)
        instanceIds.insert(prefabInstance.id);
    for (const SceneDoc::Subscene& subscene : doc.subscenes)
        instanceIds.insert(subscene.id);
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
            !NamesInstanceMember(instanceIds, *entity.parent))
        {
            if (outError)
                *outError = MissingParentMessage(*entity.parent, "entity '" + entity.id + "'");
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
            !NamesInstanceMember(instanceIds, *prefabInstance.parent))
        {
            if (outError)
                *outError = MissingParentMessage(*prefabInstance.parent, "prefab instance '" + prefabInstance.id + "'");
            if (outErrorLine)
                *outErrorLine = prefabInstance.headerLine;
            return false;
        }
        if (doc.resources.find(prefabInstance.sourceResourceId) == doc.resources.end())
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
        if (doc.resources.find(subscene.sourceResourceId) == doc.resources.end())
        {
            if (outError)
                *outError = "Missing resource '" + subscene.sourceResourceId + "' for subscene '" + subscene.id + "'";
            if (outErrorLine)
                *outErrorLine = subscene.headerLine;
            return false;
        }
        if (subscene.parent && !NamesObjectOfSubscene(doc, *subscene.parent))
        {
            if (outError)
                *outError = "Missing parent '" + *subscene.parent + "' for subscene '" + subscene.id +
                            "'. A subscene can only be under another subscene of the file";
            if (outErrorLine)
                *outErrorLine = subscene.headerLine;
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

    // After the $ references, which name no subscene.
    for (const SceneDoc::Subscene& subscene : doc.subscenes)
    {
        if (!ClaimEntityId(doc, entitiesById, subscene.id, subscene.headerLine, subscene.parent, outError,
                           outErrorLine))
            return false;
    }

    // A part of an instance and an object of a subscene are under its root, so a parent that names one leads on to it.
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

    return true;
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

std::string AllocateUniqueSceneEntityId(std::string_view preferred,
                                        FastHashSet<std::string, StringHash, std::equal_to<>>& used)
{
    const std::string base(preferred.empty() ? std::string_view("entity") : preferred);
    std::string candidate = base;
    for (int number = 2; used.count(candidate) != 0; ++number)
        candidate = base + "_" + std::to_string(number);
    used.insert(candidate);
    return candidate;
}

// The id of the object of the scene that `id` starts with: for a part, the root of its instance or subscene.
static std::string_view IdOfRoot(std::string_view id)
{
    const std::size_t dot = id.find('.');
    return id.substr(0, dot);
}

// Adds to `ids` the start of each quoted text of `value` up to its first '.': an object, a subscene or an instance.
static void AddQuotedIds(std::string_view value, FastHashSet<std::string, StringHash, std::equal_to<>>& ids)
{
    for (std::size_t open = value.find('"'); open != std::string_view::npos;)
    {
        const std::size_t close = value.find('"', open + 1);
        if (close == std::string_view::npos)
            return;
        const std::string_view text = value.substr(open + 1, close - open - 1);
        ids.emplace(IdOfRoot(text));
        open = value.find('"', close + 1);
    }
}

void ReserveKeptIds(const ECS::World& world, FastHashSet<std::string, StringHash, std::equal_to<>>& used)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return;
    for (const auto& [entity, components] : store->Map())
        for (const ECS::PreservedComponent& component : components)
            for (const auto& [property, value] : component.Props)
                AddQuotedIds(value, used);
    for (const auto& [entity, fields] : store->FieldMap())
        for (const ECS::PreservedField& field : fields)
            AddQuotedIds(field.RawText, used);
}

// Gives each entity that a save writes an id of its own in `tagByEntity`, which starts with the ids of the world and of
// its last save.
static void EnsureTags(const ECS::World& world, const std::vector<ECS::EntityHandle>& entities,
                       FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity)
{
    // First pass: the first entity to claim a given id keeps it. `used` ends up holding every id
    // that is taken, so ids generated below never collide with an existing tag that appears later.
    // An entity with no tag, or with the tag of an earlier one (code that copies the bytes of an entity
    // makes it), gets a new id. So a saved scene has no id twice, which the loader refuses.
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
        const auto tag = tagByEntity.find(h);
        if (tag != tagByEntity.end() && !tag->second.empty() && used.insert(tag->second).second)
            continue;
        needsId.insert(h.Index);
    }
    if (!needsId.empty())
        ReserveKeptIds(world, used);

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
            newId = AllocateUniqueSceneEntityId(SceneEntityFallbackId(h), used);
        tagByEntity[h] = std::move(newId);
    }
}

// Every live entity of `world`, in the order of its archetypes.
static std::vector<ECS::EntityHandle> CollectSceneEntities(ECS::World& world)
{
    std::vector<ECS::EntityHandle> entities;
    for (auto* archetype : world.GetAllArchetypes())
    {
        if (!archetype)
            continue;
        for (const ECS::EntityHandle entity : archetype->CollectEntities())
        {
            if (entity.IsValid() && world.IsValid(entity))
                entities.push_back(entity);
        }
    }
    return entities;
}

// The id that a file gets for each of `entities`: the ones of the world and of its last save, and with `ensureTags` a
// new one for each entity without one (EnsureTags). Sorts `entities` as StartFromSavedEntityIds does.
static FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> IdsForSave(
    const ECS::World& world, std::vector<ECS::EntityHandle>& entities, bool ensureTags)
{
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> ids;
    ids.reserve(entities.size());
    for (const ECS::EntityHandle entity : entities)
    {
        if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity))
            ids[entity] = std::string(tag->View());
    }
    StartFromSavedEntityIds(world, entities, ids);
    if (ensureTags)
        EnsureTags(world, entities, ids);
    return ids;
}

FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> IdsOfNextSave(ECS::World& world)
{
    std::vector<ECS::EntityHandle> entities = CollectSceneEntities(world);
    return IdsForSave(world, entities, true);
}

// True for a save that a person makes of the open document. A game save and an autosave copy a world that goes on.
static bool IsDocumentSave(const SceneWriteOptions& options)
{
    return options.backupOf.empty() && !options.writeSimulationTick;
}

// Gives the entities of the world the ids that the file has for them, so that the next save writes the same ids. Only
// for a document save: a game that goes on finds its scene objects by their ids, and an object it spawned has none.
static void WriteTagsBack(ECS::World& world, const std::vector<ECS::EntityHandle>& entities,
                          const FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash>& tagByEntity)
{
    for (const ECS::EntityHandle h : entities)
    {
        const auto tag = tagByEntity.find(h);
        if (tag == tagByEntity.end())
            continue;
        const auto* current = world.GetComponent<Components::SceneEntityTag>(h);
        if (!current || current->View() != tag->second)
            world.AddComponentImmediate(h, Components::MakeSceneEntityTag(tag->second));
    }
}

std::filesystem::path ResolveResourcePath(const SceneReadContext& ctx,
                                          const std::filesystem::path& ownerFile,
                                          const SceneDoc::Resource& r)
{
    std::filesystem::path p;
    if (ctx.Resolver && !r.guid.empty())
    {
        std::filesystem::path resolvedPath;
        AssetType resolvedType = AssetType::Unknown;
        if (ctx.Resolver->TryGetPathAndType(ctx.Resolver->ResolveGuid(GUID(r.guid)), resolvedPath, resolvedType))
            p = std::move(resolvedPath);
    }
    const std::optional<std::filesystem::path> authored = PathFromUtf8IfValid(r.path);
    if (p.empty() && authored && !authored->empty())
    {
        // Resource paths are relative to a mount root, searched in mount order.
        p = ResolveAuthoredAssetPath(ctx, ownerFile, *authored);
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
    const std::string searched = PathToUtf8(relative.empty() ? resolvedPath : relative);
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
    Logger::Log::Debug("Scene: the {} in '{}' resolved resource \"{}\" to '{}'.", instance, PathToNativeUtf8(ownerFile),
                       r.id, PathToNativeUtf8(resolvedPath));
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
        loop += PathToNativeUtf8(file.filename()) + " places ";
    loop += PathToNativeUtf8(closing.filename());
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

bool IsSameIncludeFile(const std::filesystem::path& first, const std::filesystem::path& second)
{
    return IncludeIdentity(FileSystem::PathAsOnDisk(first)) == IncludeIdentity(FileSystem::PathAsOnDisk(second));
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

        // Merge embeds. The identity of an embed comes from the file that holds it, so each file that includes it names
        // one asset, also after a save under another name.
        for (auto& kv : included.embeds)
        {
            const std::string& id = kv.first;
            kv.second.guid =
                ResolveEmbedGuid(walk.options.AssetResolver, inc.path, id, kv.second.guid).ToString();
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

// The ids of the sections that a save keeps, with those of the files that the saved file includes.
struct KeptSectionIds
{
    // The [embed] ids that a line can name, by the identity that a load gives each one.
    FlatMap<GUID, std::string> EmbedByGuid;
    // Each [embed] id, and each [resource] id of an included file.
    std::vector<std::string> All;
};

// `sectionHeaders` are the header lines of the [include] and [embed] sections of `file`. An include that cannot be read
// adds nothing, and no later one does: a load of the file stops there and names it.
static KeptSectionIds ReadKeptSectionIds(const std::filesystem::path& file, const std::string& sectionHeaders,
                                         ISceneAssetResolver* resolver)
{
    KeptSectionIds ids;
    SceneDoc doc;
    if (!ParseDocument(file, "[prefab version=1]\n" + sectionHeaders, doc, nullptr))
        return ids;
    SceneReadOptions options;
    options.AssetResolver = resolver;
    ExpandDocumentIncludes(file, options, doc, nullptr, nullptr, nullptr);
    for (const auto& [id, embed] : doc.embeds)
    {
        ids.All.push_back(id);
        if (IsIdentifier(id))
            ids.EmbedByGuid.InsertOrAssign(ResolveEmbedGuid(resolver, file, id, embed.guid), id);
    }
    for (const auto& [id, resource] : doc.resources)
        ids.All.push_back(id);
    return ids;
}

// The lines that `schema` writes for the component now, made without a save.
static std::vector<std::string> SerializedLines(const ECS::World& world, ECS::EntityHandle entity,
                                                const ISceneComponentSchema& schema, bool everyField = false)
{
    SceneWriteContext context = SceneWriteContext::WithoutWorld();
    context.WriteReferencesAsHandles = true;
    context.WriteEveryField = everyField;
    std::vector<std::string> lines;
    schema.Serialize(world, entity, context, lines);
    return lines;
}

// The value that `schema` writes for this field now, made without a save. Nothing when the component emits
// no line for it (it failed to materialize, or the serializer omits the value), which is the loader's
// signal that there is nothing for a save to substitute the authored text into — so the text cannot be
// preserved.
static std::optional<std::string> SerializedFieldValue(const ECS::World& world, ECS::EntityHandle h,
                                                       const ISceneComponentSchema& schema,
                                                       const std::string& loweredProp)
{
    for (const std::string& l : SerializedLines(world, h, schema))
    {
        std::string comp, prop, value;
        if (ParseComponentLine(l, comp, prop, value) && prop == loweredProp)
            return value;
    }
    return std::nullopt;
}

// The size of the reflected field of `typeId` with the name `property`, matched case-insensitively. 0 for a component
// with no field table entry for it (a hand-written schema) and for the key of an element of an array: the line then goes
// to the serialized-string tier.
static std::uint32_t ReflectedFieldSize(ECS::ComponentTypeId typeId, std::string_view property)
{
    const ECS::FieldInfo* field = ECS::FieldNamedByKey(typeId, property);
    return field ? field->Size : 0;
}

// The load-report message of the entity field `component`.`field` whose line names the id `id`, which
// the id map of the apply did not hold. The field reads back empty; the caller says what a save does.
static std::string UnknownEntityMessage(std::string_view component, std::string_view field, std::string_view id)
{
    return std::format("{}.{} names the entity '{}', which was not found when the line applied, so the field is "
                       "empty: set the field to an entity of the scene, or clear it. {}",
                       component, field, id, kConvertProjectAdvice);
}

// The subscene of the scene, or the instance whose prefab did not load, that has the object `id`, with its id: the
// start of `id` up to the first dot. None for the id of another object, and before the subscenes are placed.
static std::optional<std::pair<std::string, ECS::EntityHandle>> SubsceneOfId(const SceneReadContext& ctx,
                                                                             std::string_view id)
{
    std::string subsceneId(IdOfRoot(id));
    if (!ctx.TargetWorld || !ctx.EntityIdMap || subsceneId.size() == id.size())
        return std::nullopt;
    const auto root = ctx.EntityIdMap->find(ctx.EntityIdPrefix + subsceneId);
    if (root == ctx.EntityIdMap->end() || !CanLackObjects(*ctx.TargetWorld, root->second))
        return std::nullopt;
    return std::pair(std::move(subsceneId), root->second);
}

void RecordNamedEntity(const SceneReadContext& ctx, std::string_view value,
                       std::vector<std::pair<std::string, ECS::EntityHandle>>& namedEntities)
{
    if (std::vector<std::string_view> items; SplitListItems(value, items))
    {
        for (const std::string_view item : items)
            RecordNamedEntity(ctx, item, namedEntities);
        return;
    }
    std::string id;
    ECS::EntityHandle named;
    if (!ctx.EntityIdMap || !ParseQuotedString(value, id) || id.empty() || !TryResolveEntityReference(ctx, value, named))
        return;
    if (named.IsValid())
        namedEntities.emplace_back(std::move(id), named);
    else if (auto subscene = SubsceneOfId(ctx, id))
        namedEntities.push_back(*std::move(subscene));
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

void KeepAwaitedField(ECS::World& world, ECS::EntityHandle h, ECS::PreservedField field)
{
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    if (ECS::PreservedField* existing = store.FindAwaitedField(h, field.TypeId, field.Field))
        *existing = std::move(field);
    else
        store.AddField(h, std::move(field));
}

// Takes from `entity` as it is now what a save compares for `field`, a kept line of the string tier.
static void CaptureFallbackText(const ECS::World& world, ECS::EntityHandle entity, const ISceneComponentSchema& schema,
                                ECS::PreservedField& field)
{
    field.FallbackText = SerializedFieldValue(world, entity, schema, ToLowerAscii(field.Field)).value_or(std::string());
    if (!world.CaptureComponentBytes(entity, field.TypeId, field.FallbackBytes))
        field.FallbackBytes.clear();
}

// Whether a write has changed the field of `field`, a kept line of the string tier, since the load.
static bool IsTextFieldSuperseded(const ECS::World& world, ECS::EntityHandle entity, const ECS::PreservedField& field)
{
    const ISceneComponentSchema* schema = SceneSchemaRegistry::SchemaForComponentType(field.TypeId);
    const bool bytesHoldTheValue = !schema || !schema->KeepsValuesInStore();
    std::vector<std::uint8_t> live;
    if (bytesHoldTheValue && world.CaptureComponentBytes(entity, field.TypeId, live) && live == field.FallbackBytes)
        return false;
    if (!schema)
        return true;
    const std::string property = ToLowerAscii(field.Field);
    const std::optional<std::string> value = SerializedFieldValue(world, entity, *schema, property);
    return !value || !schema->IsSameFieldValue(property, *value, field.FallbackText);
}

bool IsKeptValueReplaced(const ECS::World& world, ECS::EntityHandle entity, const ECS::PreservedField& line)
{
    return line.FieldSize != 0 ? ECS::IsPreservedFieldSuperseded(world, entity, line)
                               : IsTextFieldSuperseded(world, entity, line);
}

// Ends the kept line of each field that `block` has a line for: the later line takes its place, whether it
// applies or not. An instance overrides a field whose line in the prefab could not be read.
static void DiscardKeptLinesOf(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                               const SceneDoc::ComponentProps& block)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store || !store->FieldsFor(entity))
        return;
    for (const auto& [property, value] : block.props)
        (void)world.GetUnresolvedComponents().DiscardField(entity, typeId, property);
}

void KeepUnappliedLine(ECS::World& world, ECS::EntityHandle entity, ECS::PreservedField line)
{
    line.AwaitsField = false;
    // The field did not take the line, so the line is text only: a save writes it as it is (IdInSubscene).
    line.NamedEntities.clear();
    // The fallback is the field's bytes now, after the apply: a later write to the field changes them.
    line.FieldSize = ReflectedFieldSize(line.TypeId, line.Field);
    if (line.FieldSize != 0)
    {
        std::vector<std::uint8_t> fallback;
        if (ECS::CapturePreservedFieldBytes(world, entity, line, fallback))
            line.FallbackBytes = std::move(fallback);
        else
            line.FieldSize = 0;
    }
    if (line.FieldSize == 0)
    {
        if (const ISceneComponentSchema* schema = SceneSchemaRegistry::SchemaForComponentType(line.TypeId))
            CaptureFallbackText(world, entity, *schema, line);
    }
    world.GetUnresolvedComponents().AddField(entity, std::move(line));
}

// The component type of the load-report row of a line that did not apply. A row with a type stands while the entity has
// that component; when the load leaves the entity without it, the row has no type and stands while the entity lives.
static ECS::ComponentTypeId RowComponentType(const ECS::World& world, ECS::EntityHandle entity,
                                             ECS::ComponentTypeId typeId)
{
    return world.HasComponent(entity, typeId) ? typeId : 0;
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
            field.RawText = WithAssetReferences(ctx, prop->second.value);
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
                ownerFile, authored ? prop->second.line : 0, kept, h,
                RowComponentType(world, h, typeId)});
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

// What the load report says about the unread `line`. An [entity] section reads the name of a component alone, but not
// one with the address of a part, which belongs in the section of an instance.
static std::string UnreadLineMessage(const std::string& line)
{
    const std::string quoted = QuoteUnreadLine(line);
    const std::size_t slash = line.find(kAddressSeparator);
    const bool hasValidAddress =
        slash == std::string::npos ||
        (slash != 0 && IsValidOverrideAddress(TrimLineSpace(std::string_view(line).substr(0, slash))));
    std::string_view name;
    if (hasValidAddress && ParseBareComponentLine(std::string_view(line).substr(slash + 1), name))
        return std::format("'{}' is only the name of a component and changes nothing: write +{} in the section of the "
                           "prefab instance to add the component, or delete the line",
                           quoted, quoted);
    return std::format("'{}' is not an assignment: write it as Component.field = value, or delete the line", quoted);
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
            entityId, {}, {}, UnreadLineMessage(text), ownerFile, line, /*preserved=*/false, h});
    std::stable_sort(degradation->skips.begin() + static_cast<std::ptrdiff_t>(firstRow), degradation->skips.end(),
                     [](const SceneDegradation::Skip& a, const SceneDegradation::Skip& b)
                     { return a.line < b.line; });
}

// Whether the component of `schema` writes a line for `property` when it has its defaults. The component is added in a
// world of its own, because an add brings the components that it requires.
static bool DefaultComponentWritesLine(const ISceneComponentSchema& schema, const std::string& property)
{
    ECS::World scratch;
    const ECS::EntityHandle entity = scratch.CreateEntity();
    std::string error;
    return schema.AddDefault(scratch, entity, &error) &&
           SerializedFieldValue(scratch, entity, schema, property).has_value();
}

// The field of `line` as the file spells it; the document's key has lower-case letters.
static const std::string& AuthoredField(const std::pair<std::string, SceneDoc::PropValue>& line)
{
    return !line.second.originalKey.empty() ? line.second.originalKey : line.first;
}

std::string DescribeKeptLink(const ECS::World& world, const ECS::PreservedField& field)
{
    if (NamesNoObject(field))
        return std::format("No object had the id '{}' when the scene opened. The link is kept, and a save writes it "
                           "back. Set the field, or discard the link. {}.",
                           field.NamedEntities.front().first, kConvertProjectAdvice);
    const std::string idInSubscene = IdInSubscene(field);
    if (idInSubscene.empty())
        return {};
    if (HasLostItsSubscene(world, field))
        return "The subscene or the prefab instance of this link is no longer in the scene. The next save leaves the "
               "link out.";
    if (world.HasComponent<Components::SceneLostPrefab>(field.NamedEntities.front().second))
        return std::format("The prefab of the instance '{0}' did not load, so there is no '{0}{1}'. The link is kept. "
                           "Repair the prefab and open the scene again, or set the field.",
                           field.NamedEntities.front().first, idInSubscene);
    return std::format("The subscene '{0}' had no object with the id '{0}{1}' when the scene opened. "
                       "The link is kept. Open the scene again, set the field, or repair the file of the subscene. "
                       "{2}.",
                       field.NamedEntities.front().first, idInSubscene, kConvertProjectAdvice);
}

std::string DescribeLostParent(const ECS::World& world, ECS::EntityHandle entity)
{
    const Components::SceneLostParent* lost = FindLostParent(world, entity);
    if (!lost)
        return {};
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(lost->Above);
    return LostParentMessage(world, entity, JoinPath(tag ? tag->View() : std::string_view(), lost->Path.View()));
}

// True when `id` named an object of the scope of `ctx` that is deleted since, or an object of a subscene that is: the
// map then has its id with an invalid handle.
static bool NamesDeletedObject(const SceneReadContext& ctx, std::string_view id)
{
    const auto isDeleted = [&ctx](std::string_view named)
    {
        const auto entry = ctx.EntityIdMap->find(ctx.EntityIdPrefix + std::string(named));
        return entry != ctx.EntityIdMap->end() && !entry->second.IsValid();
    };
    return ctx.EntityIdMap && (isDeleted(id) || isDeleted(IdOfRoot(id)));
}

// Records the row of `line`, a line of `component` that the load did not apply, with `message`, and keeps the line's
// text for a save that writes the line's field, or for a link that names no object. Call it when the other lines of the
// block are applied: the field then holds what the load gave it in place of the line.
static void KeepRefusedLine(ECS::World& world, const SceneReadContext& ctx, const ISceneComponentSchema& schema,
                            ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                            const SceneDoc::ComponentProps& component,
                            const std::pair<std::string, SceneDoc::PropValue>& line, std::string message,
                            const std::string& entityId, const std::filesystem::path& ownerFile,
                            SceneDegradation* degradation)
{
    const auto& [property, authored] = line;
    const std::string& authoredComponent = !component.originalName.empty() ? component.originalName : component.name;
    const std::string& authoredProperty = AuthoredField(line);

    ECS::PreservedField kept;
    kept.Component = authoredComponent;
    kept.Field = authoredProperty;
    kept.RawText = authored.value;
    kept.TypeId = typeId;

    // The line is kept against its component. When no line of the block added the component, the load adds it with its
    // defaults, but only for a line that a save can keep. An enable-state tag is not added: to have it is its value.
    std::string addError;
    if (typeId != 0 && !world.HasComponent(entity, typeId) && !ECS::ComponentRegistry::IsEnableStateTag(typeId) &&
        DefaultComponentWritesLine(schema, property))
        (void)schema.AddDefault(world, entity, &addError);

    // The fallback is a byte range of this field alone, so nothing that happens to the entity or its neighbors
    // afterwards disturbs it. A component with no reflected field table leaves FieldSize 0 (the string tier).
    kept.FieldSize = ReflectedFieldSize(kept.TypeId, property);
    if (kept.FieldSize != 0)
    {
        std::vector<std::uint8_t> fallback;
        if (ECS::CapturePreservedFieldBytes(world, entity, kept, fallback))
            kept.FallbackBytes = std::move(fallback);
        else
            kept.FieldSize = 0; // component absent or shorter than its table claims
    }
    if (kept.FieldSize == 0)
        CaptureFallbackText(world, entity, schema, kept);

    // An empty link writes no line, and a save puts the kept one in its place (InsertKeptLine). The subscene is kept with
    // the line, so that a save follows its id and leaves the line out when the subscene is gone.
    std::string id;
    if (const ECS::FieldInfo* field = ECS::FieldNamedByKey(typeId, property);
        kept.FieldSize == sizeof(ECS::EntityHandle) && field->Type == ECS::FieldTypeId::EntityHandle &&
        ParseQuotedString(authored.value, id) && !id.empty() && !NamesDeletedObject(ctx, id) &&
        !SerializedLines(world, entity, schema).empty())
    {
        RecordNamedEntity(ctx, authored.value, kept.NamedEntities);
        if (kept.NamedEntities.empty())
            kept.NamedEntities.emplace_back(id, ECS::EntityHandle{});
        if (const std::string link = DescribeKeptLink(world, kept); !link.empty())
            message = std::format("{}.{} names the entity '{}'. {}", authoredComponent, authoredProperty, id, link);
    }

    // No line to substitute into means the text cannot survive a save; say so in the census
    // rather than implying a round-trip that will not happen.
    const bool preserved = kept.TypeId != 0 && (!kept.NamedEntities.empty() ||
                                                SerializedFieldValue(world, entity, schema, property).has_value());
    if (preserved)
        world.GetUnresolvedComponents().AddField(entity, std::move(kept));

    if (degradation)
        degradation->skips.push_back(SceneDegradation::Skip{entityId, authoredComponent, authoredProperty,
                                                            std::move(message), ownerFile, authored.line, preserved,
                                                            entity, RowComponentType(world, entity, typeId)});
}

// Adds each line of `component` that names no entity of the scene to `refusedLines`, in the order of the block. Call it
// after the block applied. The report of a block has the ids without their lines, so each line applies again alone.
static void RefuseLinesOfUnknownEntities(ECS::World& world, const SceneReadContext& ctx,
                                         const ISceneComponentSchema& schema, ECS::EntityHandle entity,
                                         const SceneDoc::ComponentProps& component,
                                         std::vector<RefusedLine>& refusedLines)
{
    const std::string& authoredComponent = !component.originalName.empty() ? component.originalName : component.name;
    std::vector<std::string> unknownFields; // the block reported them already
    std::vector<std::string> unknownEntityIds;
    ctx.UnknownFields = &unknownFields;
    ctx.UnknownEntityIds = &unknownEntityIds;
    for (std::size_t index = 0; index < component.props.size(); ++index)
    {
        if (std::ranges::find(refusedLines, index, &RefusedLine::Index) != refusedLines.end())
            continue;
        const auto& line = component.props[index];
        std::string error;
        unknownEntityIds.clear();
        (void)schema.ApplyProperty(world, entity, ctx, line.first, line.second.value, &error);
        if (!unknownEntityIds.empty())
            refusedLines.push_back(
                {index, UnknownEntityMessage(authoredComponent, AuthoredField(line), unknownEntityIds.front())});
    }
    ctx.UnknownFields = nullptr;
    ctx.UnknownEntityIds = nullptr;
    std::ranges::sort(refusedLines, {}, &RefusedLine::Index);
}

bool ApplySceneLines(ECS::World& world, ECS::EntityHandle entity, const ISceneComponentSchema& schema,
                     std::string_view component, std::span<const std::pair<std::string, std::string>> lines,
                     std::vector<std::string>& outUnknownFields, std::string& outError)
{
    std::unordered_map<std::string, ECS::EntityHandle> entityById;
    for (const auto& [named, id] : IdsOfNextSave(world))
        entityById.emplace(id, named);
    SceneDoc::ComponentProps block{ToLowerAscii(component), std::string(component), {}};
    for (const auto& [field, value] : lines)
        block.props.push_back({ToLowerAscii(field), {value, 0, field}});
    std::vector<std::pair<std::string_view, std::string_view>> pairs;
    pairs.reserve(block.props.size());
    for (const auto& [field, value] : block.props)
        pairs.emplace_back(field, value.value);

    std::vector<std::string> unknownEntityIds;
    SceneReadContext context{};
    context.EntityIdMap = &entityById;
    context.TargetWorld = &world;
    context.UnknownFields = &outUnknownFields;
    context.UnknownEntityIds = &unknownEntityIds;
    std::size_t failedIndex = 0;
    if (!schema.ApplyProperties(world, entity, context, pairs, &outError, &failedIndex))
        return false;
    // A kept line whose field the component does not have still waits for it.
    std::erase_if(block.props, [&outUnknownFields](const auto& line)
                  { return std::ranges::find(outUnknownFields, line.first) != outUnknownFields.end(); });
    const ECS::ComponentTypeId typeId = schema.GetOwnedComponentType();
    DiscardKeptLinesOf(world, entity, typeId, block);
    if (unknownEntityIds.empty())
        return true;
    std::vector<RefusedLine> links;
    RefuseLinesOfUnknownEntities(world, context, schema, entity, block, links);
    for (RefusedLine& link : links)
        KeepRefusedLine(world, context, schema, entity, typeId, block, block.props[link.Index], std::move(link.Error),
                        {}, {}, nullptr);
    return true;
}

// What the lines of one component block did not give.
struct BlockRefusal
{
    std::string FirstField; // the authored name of the first field whose line was refused, or empty
    std::vector<std::string> UnknownEntityIds;
};

// A component block that named an entity which was not in the world yet: an object of a subscene.
struct ComponentBlockToRepeat
{
    const ISceneComponentSchema* Schema = nullptr; // null for a component whose type is not registered
    ECS::EntityHandle Entity;
    SceneDoc::ComponentProps Lines;
    std::string EntityId;
    int HeaderLine = 0;
    bool Overrides = false; // the entity had the component before the block, for example from its prefab
    std::vector<std::string> UnknownEntityIds;
};

// Apply one component's authored properties, tolerating individual failures.
//
// The grouped apply runs first and is the only path a clean scene takes. When it fails, the lines that the schema
// refuses from their keys alone (FindLinesRefusedByKey), or for their values, get a row each and keep their text for a
// save that writes their field. The other lines apply as a block.
//
// The second apply is what makes the good data survive: the grouped apply parses into a scratch byte buffer and
// discards it on the first bad value, so a single unknown enumerator would otherwise cost the component EVERY one of
// its fields, not just the offending one. It is a block again, because some lines apply only together.
//
// A line for a field that the component does not have is not a refused line.
static BlockRefusal ApplyComponentPropertiesTolerantly(ECS::World& world, const SceneReadContext& ctx,
                                                       const ISceneComponentSchema& schema, ECS::EntityHandle h,
                                                       ECS::ComponentTypeId typeId,
                                                       const SceneDoc::ComponentProps& comp,
                                                       const std::string& entityId,
                                                       const std::filesystem::path& ownerFile,
                                                       SceneDegradation* degradation)
{
    Memory::ScratchScope scratch;
    std::pmr::vector<std::pair<std::string_view, std::string_view>> pairs(&scratch.Resource());
    pairs.reserve(comp.props.size());
    for (const auto& propKv : comp.props)
        pairs.emplace_back(propKv.first, propKv.second.value);

    // A property name the component has no field for comes back through ctx.UnknownFields and goes
    // to the load report (KeepUnknownFields); the rest of the block still applies. An entity id that
    // names no entity of the scene comes back through ctx.UnknownEntityIds (RefuseLinesOfUnknownEntities).
    std::vector<std::string> unknownFields;
    std::vector<std::string> unknownEntityIds;
    ctx.UnknownFields = &unknownFields;
    ctx.UnknownEntityIds = &unknownEntityIds;
    std::string err;
    std::size_t failedIndex = 0;
    if (schema.ApplyProperties(world, h, ctx, pairs, &err, &failedIndex) && unknownEntityIds.empty())
    {
        ctx.UnknownFields = nullptr;
        KeepUnknownFields(world, ctx, unknownFields, comp, entityId, ownerFile, h, typeId, degradation);
        ctx.UnknownEntityIds = nullptr;
        return {{}, std::move(unknownEntityIds)};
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
        BlockRefusal rest = ApplyComponentPropertiesTolerantly(world, ctx, schema, h, typeId, withoutRefused, entityId,
                                                               ownerFile, degradation);
        for (const std::size_t index : refused)
            KeepRefusedLine(world, ctx, schema, h, typeId, comp, comp.props[index], refusal, entityId, ownerFile,
                            degradation);
        return {AuthoredField(comp.props[refused.front()]), std::move(rest.UnknownEntityIds)};
    }

    std::vector<RefusedLine> refusedLines = ApplyAcceptedLines(schema, world, h, ctx, pairs);
    ctx.UnknownFields = nullptr;
    ctx.UnknownEntityIds = nullptr;
    if (!unknownEntityIds.empty())
        RefuseLinesOfUnknownEntities(world, ctx, schema, h, comp, refusedLines);
    for (auto& [index, message] : refusedLines)
        KeepRefusedLine(world, ctx, schema, h, typeId, comp, comp.props[index], std::move(message), entityId,
                        ownerFile, degradation);
    ctx.UnknownEntityIds = &unknownEntityIds;
    KeepUnknownFields(world, ctx, unknownFields, comp, entityId, ownerFile, h, typeId, degradation);
    ctx.UnknownEntityIds = nullptr;
    return {refusedLines.empty() ? std::string() : AuthoredField(comp.props[refusedLines.front().Index]),
            std::move(unknownEntityIds)};
}

// Removes from `lines` each line of which `entity` loses nothing when a save writes `savedLines`: a default value, a
// second spelling of a field that a save writes, or a value that a line of the save replaced. A line whose value goes
// to a store beside the component stays, because the bytes do not show it.
static void RemoveLinesThatALoadOfTheSaveGives(const ECS::World& world, ECS::EntityHandle entity,
                                               const ISceneComponentSchema& schema, ECS::ComponentTypeId typeId,
                                               const SceneReadContext& ctx,
                                               const std::vector<std::string>& savedLines,
                                               std::vector<const std::pair<std::string, SceneDoc::PropValue>*>& lines)
{
    if (lines.empty() || schema.KeepsValuesInStore())
        return;
    ECS::World scratch;
    const ECS::EntityHandle loaded = scratch.CreateEntity();
    std::string error;
    if (!schema.AddDefault(scratch, loaded, &error))
        return;
    for (const std::string& line : savedLines)
    {
        std::string name, property, value;
        if (ParseComponentLine(line, name, property, value))
            schema.ApplyProperty(scratch, loaded, ctx, property, value, &error);
    }
    std::vector<std::uint8_t> held;
    std::vector<std::uint8_t> saved;
    if (!world.CaptureComponentBytes(entity, typeId, held) || !scratch.CaptureComponentBytes(loaded, typeId, saved) ||
        held.size() != saved.size())
        return;
    std::vector<std::uint8_t> written;
    std::erase_if(lines, [&](const auto* line) {
        if (!scratch.ApplyComponentBytesImmediate(loaded, typeId, saved) ||
            !schema.ApplyProperty(scratch, loaded, ctx, line->first, line->second.value, &error) ||
            !scratch.CaptureComponentBytes(loaded, typeId, written))
            return false;
        // The line can also write the field of another line: only a field that the save gives another value is lost.
        for (std::size_t index = 0; index < saved.size(); ++index)
            if (written[index] != saved[index] && held[index] != saved[index])
                return false;
        return true;
    });
}

// Gives a row to each line of `component` that applied, but whose value a save loses. The load refused the line of
// `refusedField` in the same block, and a line can depend on it: a save writes the radius of a planet only when the
// domain of the terrain is a sphere, so a refused domain takes the radius out of the file. `firstRow` is the first row
// of the block. `overrides` says that the entity had the component before the block, for example from its prefab: a
// save then compares every field, and each line that it does not write counts, because the prefab can have any value.
static void RecordLinesThatASaveLoses(const ECS::World& world, const SceneReadContext& ctx,
                                      const ISceneComponentSchema& schema, ECS::EntityHandle entity,
                                      ECS::ComponentTypeId typeId, const SceneDoc::ComponentProps& component,
                                      std::string_view refusedField, bool overrides, const std::string& entityId,
                                      const std::filesystem::path& ownerFile, std::size_t firstRow,
                                      SceneDegradation& degradation)
{
    if (!world.HasComponent(entity, typeId))
        return;
    const std::vector<std::string> savedLines = SerializedLines(world, entity, schema, /*everyField=*/overrides);
    FlatSet<std::string> accounted; // the fields that a save writes or that have a row
    for (const std::string& line : savedLines)
    {
        std::string name, property, value;
        if (ParseComponentLine(line, name, property, value))
            accounted.Insert(property);
    }
    for (std::size_t row = firstRow; row < degradation.skips.size(); ++row)
        accounted.Insert(ToLowerAscii(degradation.skips[row].field));

    std::vector<const std::pair<std::string, SceneDoc::PropValue>*> lost;
    for (const auto& line : component.props)
        if (!accounted.Contains(line.first))
            lost.push_back(&line);
    if (!overrides)
        RemoveLinesThatALoadOfTheSaveGives(world, entity, schema, typeId, ctx, savedLines, lost);

    const std::string& authoredComponent = !component.originalName.empty() ? component.originalName : component.name;
    for (const auto* line : lost)
        degradation.skips.push_back(SceneDegradation::Skip{
            entityId, authoredComponent, AuthoredField(*line),
            std::format("a save leaves this line out while the line '{}.{}' does not apply: correct that line first",
                        authoredComponent, refusedField),
            ownerFile, line->second.line, /*preserved=*/false, entity, typeId});
}

// Records in `kept` the entity that each quoted value of its lines names in the load's scope (`ctx`),
// so that an apply after the type registers resolves the value as this load would.
static void RecordNamedEntities(const SceneReadContext& ctx, ECS::PreservedComponent& kept)
{
    for (const auto& [property, value] : kept.Props)
        RecordNamedEntity(ctx, value, kept.NamedEntities);
}

// The reason that the last error about each name that is not clear gave, by the name in lower case. Main thread only.
static FlatMap<std::string, std::string>& ReportedUnclearNames()
{
    static FlatMap<std::string, std::string> s;
    return s;
}

bool IsUnclearNameReported(std::string_view name, std::string_view reason)
{
    const std::string* reported = ReportedUnclearNames().Find(ToLowerAscii(name));
    return reported && *reported == reason;
}

void ReportUnclearComponentName(std::string_view name, std::string_view reason, std::string_view entityLabel)
{
    ReportedUnclearNames().InsertOrAssign(ToLowerAscii(name), std::string(reason));
    Logger::Log::Error("The scene names '{}', and {}. Write the full name in the file, or rename one component. The "
                       "lines of '{}' (first on '{}') do nothing until then, and a save writes them back",
                       name, reason, name, entityLabel);
}

// Whether an entity of `world` keeps a component with the name `name`, in any letter case.
static bool KeepsComponentNamed(const ECS::World& world, std::string_view name)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store)
        return false;
    for (const auto& [entity, components] : store->Map())
        for (const ECS::PreservedComponent& kept : components)
            if (EqualsIgnoreCase(kept.Name, name))
                return true;
    return false;
}

// A component block whose name resolves to no schema. Four cases: a short name that several components of the game
// have is not clear -> PRESERVE it, with one error for the name; the others are told apart through the field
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
    const std::string unclear = SceneSchemaRegistry::DescribeUnclearName(compName);
    const ECS::ComponentTypeId tid = ECS::ComponentFieldRegistry::FindByName(compName);
    const bool isUnsaved = tid != 0 && ECS::ComponentFieldRegistry::IsComponentDoNotSerialize(tid);
    const ISceneComponentSchema* owner = tid != 0 ? SceneSchemaRegistry::FindForComponentType(tid) : nullptr;
    // FindByName also takes the end of a full name, which a scene does not: such a block names no component.
    if (!unclear.empty() || (!isUnsaved && !owner))
    {
        ECS::PreservedComponent pc;
        pc.Name = authoredName;
        pc.Props.reserve(comp.props.size());
        for (const auto& propKv : comp.props)
            pc.Props.emplace_back(!propKv.second.originalKey.empty() ? propKv.second.originalKey
                                                                     : propKv.first,
                                  WithAssetReferences(ctx, propKv.second.value));
        std::vector<std::string> unknownEntityIds;
        ctx.UnknownEntityIds = &unknownEntityIds;
        RecordNamedEntities(ctx, pc);
        ctx.UnknownEntityIds = nullptr;
        if (ctx.BlocksToRepeat && !unknownEntityIds.empty())
            ctx.BlocksToRepeat->push_back({nullptr, h, comp, entityId, 0, false, std::move(unknownEntityIds)});
        if (!unclear.empty())
        {
            if (!KeepsComponentNamed(world, authoredName))
                ReportUnclearComponentName(authoredName, unclear, entityId);
            world.GetUnresolvedComponents().Add(h, std::move(pc));
            return;
        }
        if (const std::string_view savedName = SceneSchemaRegistry::SchemaTokenForComponentType(tid);
            !savedName.empty())
        {
            Logger::Log::Warning("Scene: no component has the full name '{}' (on '{}'): its values are kept and do "
                                 "nothing. If you mean '{}', write that name in the scene",
                                 pc.Name, entityId, savedName);
            world.GetUnresolvedComponents().Add(h, std::move(pc));
            return;
        }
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
    if (isUnsaved)
    {
        Logger::Log::Debug("Scene: dropping non-serializable component '{}' in '{}'", compName,
                           PathToNativeUtf8(ownerFile));
        return;
    }
    Logger::Log::Warning("Scene: dropping '{}' on '{}' in '{}': this build saves the component as '{}', "
                         "whose block carries its data; resave the scene to clear the stale block",
                         authoredName, entityId, PathToNativeUtf8(ownerFile), owner->GetComponentName());
}

// The key of the line that carries a component's switch, "Token.enabled = false". The parser
// lowercases keys, so "Token.Enabled" reads the same.
constexpr std::string_view kComponentSwitchKey = "enabled";

// SetReadsEditorOnlyComponents. The host sets it at its start, before its first scene read, and sets it back to true
// at its end.
static std::atomic<bool> s_ReadsEditorOnlyComponents{true};

void SetReadsEditorOnlyComponents(bool reads)
{
    s_ReadsEditorOnlyComponents.store(reads, std::memory_order_relaxed);
}

bool ReadsEditorOnlyComponents()
{
    return s_ReadsEditorOnlyComponents.load(std::memory_order_relaxed);
}

bool GameReadSkipsComponent(ECS::ComponentTypeId typeId)
{
    return !ReadsEditorOnlyComponents() &&
           ECS::ComponentFieldRegistry::IsComponentEditorOnly(typeId);
}

// True when `entity` carries a Markup component block.
static bool EntityCarriesMarkup(const SceneDoc::Entity& entity)
{
    return std::ranges::any_of(entity.components, [](const SceneDoc::ComponentProps& comp) {
        return IsMarkupComponent(comp.name);
    });
}

// Applies one authored component block. A component that switches through its
// ECS::ComponentDisabled tag (ComponentRegistry::SwitchesThroughDisabledTag) has its switch line
// taken out before the schema sees the block and applied once the component exists, so every
// schema reads the switch the same way and none has to know about it. A switch line whose value
// is not a bool stays in the block for the schema to refuse and the census to record. A block
// with no properties gives the component its defaults. One with the switch does that only when the
// entity does not have the component.
// `overrides` says that the entity had the component before the block.
static void ApplyBlock(ECS::World& world, const SceneReadContext& ctx, const ISceneComponentSchema& schema,
                       ECS::EntityHandle h, const SceneDoc::ComponentProps& authored, const std::string& entityId,
                       const std::filesystem::path& ownerFile, int headerLine, bool overrides,
                       SceneDegradation* degradation)
{
    const ECS::ComponentTypeId typeId = schema.GetOwnedComponentType();
    DiscardKeptLinesOf(world, h, typeId, authored);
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

    // A block with no properties gives the component its defaults. A block whose switch line was taken
    // adds the component when it is not there: the switch is the component's own state, so the component
    // exists even when every other line of its block is refused, and a refused line has a component to be
    // preserved against. A component that is there keeps its values: a prefab instance that switches a
    // component off names the switch alone. Only a block nothing else will materialize records the failure as a
    // drop — a component that cannot even be default-constructed has no text to preserve.
    if (authored.props.empty() || (enabled && !world.HasComponent(h, typeId)))
    {
        std::string addErr;
        if (!schema.AddDefault(world, h, &addErr) && block->props.empty() && degradation)
            degradation->skips.push_back(SceneDegradation::Skip{
                entityId, !authored.originalName.empty() ? authored.originalName : authored.name, {},
                addErr, ownerFile, headerLine, /*preserved=*/false, h});
    }
    if (!block->props.empty())
    {
        const std::size_t firstRow = degradation ? degradation->skips.size() : 0;
        BlockRefusal refusal = ApplyComponentPropertiesTolerantly(world, ctx, schema, h, typeId, *block, entityId,
                                                                  ownerFile, degradation);
        if (degradation && !refusal.FirstField.empty())
            RecordLinesThatASaveLoses(world, ctx, schema, h, typeId, *block, refusal.FirstField, overrides, entityId,
                                      ownerFile, firstRow, *degradation);
        if (ctx.BlocksToRepeat && !refusal.UnknownEntityIds.empty())
            ctx.BlocksToRepeat->push_back(
                {&schema, h, authored, entityId, headerLine, overrides, std::move(refusal.UnknownEntityIds)});
    }

    if (enabled && world.HasComponent(h, typeId))
        world.SetComponentEnabledImmediate(h, typeId, *enabled);
}

// ApplyBlock for the first apply of a block. In a game (GameReadSkipsComponent), the block of an editor-only component
// adds nothing and records nothing.
void ApplyComponentBlock(ECS::World& world, const SceneReadContext& ctx,
                         const ISceneComponentSchema& schema, ECS::EntityHandle h,
                         const SceneDoc::ComponentProps& authored, const std::string& entityId,
                         const std::filesystem::path& ownerFile, int headerLine,
                         SceneDegradation* degradation)
{
    const ECS::ComponentTypeId typeId = schema.GetOwnedComponentType();
    if (GameReadSkipsComponent(typeId))
        return;
    ApplyBlock(world, ctx, schema, h, authored, entityId, ownerFile, headerLine, world.HasComponent(h, typeId),
               degradation);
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

bool IsOlderBlock(std::span<const SceneDoc::ComponentProps> blocks, const SceneDoc::ComponentProps& block,
                  const ISceneComponentSchema& schema)
{
    if (IsFullComponentName(block.name))
        return false;
    return std::ranges::any_of(blocks,
                               [&schema](const SceneDoc::ComponentProps& other)
                               {
                                   if (!IsFullComponentName(other.name))
                                       return false;
                                   const ISceneComponentSchema* named = SceneSchemaRegistry::Find(other.name);
                                   return named && named->GetOwnedComponentType() == schema.GetOwnedComponentType();
                               });
}

void RecordOlderBlock(SceneDegradation* degradation, const std::string& entityId, const SceneDoc::ComponentProps& block,
                      const ISceneComponentSchema& schema, const std::filesystem::path& ownerFile, int line,
                      ECS::EntityHandle entity)
{
    if (!degradation)
        return;
    const std::string fullName = SceneSchemaRegistry::FullComponentName(schema.GetOwnedComponentType());
    const std::string& name = block.originalName.empty() ? block.name : block.originalName;
    degradation->skips.push_back(SceneDegradation::Skip{
        entityId, name, {},
        "the entity also has lines of '" + fullName + "', the same component, and they are newer. The lines of '" +
            name + "' are not read. Delete them, or write their values under '" + fullName + "'.",
        ownerFile, line, /*preserved=*/false, entity});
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
    const bool skipMarkupOwned = !ReadsEditorOnlyComponents() && EntityCarriesMarkup(e);
    const std::size_t firstRow = degradation ? degradation->skips.size() : 0;
    // A Name line that the load refuses is kept against the name that the entity gets in its place, so that name
    // comes first.
    if (std::ranges::any_of(e.components, [](const SceneDoc::ComponentProps& comp) { return comp.name == "name"; }))
        ApplyFallbackName(world, ctx, h, fallbackName, entityId);
    for (const auto& comp : e.components)
    {
        const std::string& compName = comp.name;
        if (skipMarkupOwned && IsMarkupOwnedComponent(compName))
            continue;
        const auto* schema = SceneSchemaRegistry::Find(compName);
        if (!schema)
        {
            PreserveOrDropUnhandledComponent(world, ctx, h, comp, entityId, ownerFile);
            continue;
        }

        if (IsOlderBlock(e.components, comp, *schema))
            RecordOlderBlock(degradation, entityId, comp, *schema, ownerFile,
                             comp.props.empty() ? e.headerLine : comp.props.front().second.line, h);
        else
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
        world.AddComponentImmediate(h, Components::MakeSceneEntityTag(fullId));
    }
    return true;
}

// Applies the component lines and the parent links of the entities that CreateSceneEntities made, from
// out.created[firstCreated] on. It runs after the scene's prefab instances are placed, so an entity
// field or a parent that names an instance member resolves against out.idToEntity like any other id.
static void ApplySceneEntities(ECS::World& world,
                               const SceneReadContext& ctx,
                               const std::filesystem::path& ownerFile,
                               const SceneDoc& doc,
                               const std::string& idPrefix,
                               std::size_t firstCreated,
                               const Instantiated& out,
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
        if (e.parent)
            LinkToParent(world, {h, e.id, *e.parent, e.headerLine, idPrefix + e.id}, applyCtx, doc, ownerFile,
                         degradation);
        else
            world.RemoveComponentImmediate<Components::Parent>(h);
    }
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

// True when `memberAddress` is `address` or the address of an entity under it.
bool IsAtOrUnder(std::string_view memberAddress, std::string_view address)
{
    return memberAddress.starts_with(address) &&
           (memberAddress.size() == address.size() || memberAddress[address.size()] == '.');
}

// The last id of a path or of a scene identity: the text after the last '.'.
std::string_view LastIdOf(std::string_view pathOrTag)
{
    const std::size_t separator = pathOrTag.rfind('.');
    return separator == std::string_view::npos ? pathOrTag : pathOrTag.substr(separator + 1);
}

// True when `tag` is the scene identity of an entity inside a prefab instance.
bool IsMemberTag(std::string_view tag)
{
    return tag.find('.') != std::string_view::npos;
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

// Moves the objects of `inst` by `offset`. An object under one with a Transform moves with it. One under an object that
// has none, such as the root of a subscene in the subscene, stands at its own place in the world. The Transform of an
// object that lost its parent is relative to that parent.
static void ApplyOffset(ECS::World& world, const Instantiated& inst, const Mathematics::Vector3& offset)
{
    for (const ECS::EntityHandle entity : inst.created)
    {
        const auto* parent = world.GetComponent<Components::Parent>(entity);
        if ((parent && world.HasComponent<Components::Transform>(parent->Entity)) ||
            world.HasComponent<Components::SceneLostParent>(entity))
            continue;
        if (auto* transform = world.GetComponentForWrite<Components::Transform>(entity))
            transform->Translate(offset.x, offset.y, offset.z);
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

// Puts the load-report rows `now`, of a second apply of the lines `lines` of `file`, in the places of the first ones,
// which are among the rows [first, end). A line without a row in `now` applied, so its first row goes. A line that only
// the second apply refused, because its schema asks the named entity, gets its row at the end of the range.
static void ReplaceRowsOfLines(std::vector<SceneDegradation::Skip>& rows, std::size_t first, std::size_t end,
                               const std::filesystem::path& file, const FlatSet<int>& lines,
                               std::vector<SceneDegradation::Skip>& now)
{
    FlatMap<int, SceneDegradation::Skip*> nowByLine;
    for (SceneDegradation::Skip& row : now)
        nowByLine.InsertOrAssign(row.line, &row);
    std::size_t kept = first;
    for (std::size_t index = first; index < end; ++index)
    {
        SceneDegradation::Skip* row = &rows[index];
        if (row->file == file && lines.Contains(row->line))
        {
            SceneDegradation::Skip** const replacement = nowByLine.Find(row->line);
            if (!replacement)
                continue;
            row = *replacement;
            nowByLine.Erase(row->line);
        }
        if (row != &rows[kept])
            rows[kept] = std::move(*row);
        ++kept;
    }
    rows.erase(rows.begin() + static_cast<std::ptrdiff_t>(kept), rows.begin() + static_cast<std::ptrdiff_t>(end));
    for (SceneDegradation::Skip& row : now)
        if (nowByLine.Contains(row.line))
            rows.insert(rows.begin() + static_cast<std::ptrdiff_t>(kept++), std::move(row));
}

// Gives the kept lines of `block`, a block whose type is not registered, the entities that they name now. The last
// component of its name on the entity keeps them, and UnresolvedComponentStore::Add can have put them into the one of a
// prefab. They get a component of their own then: an id in them can name another entity in the file of the prefab.
static void AddNamedEntities(ECS::World& world, const SceneReadContext& ctx,
                             const ComponentBlockToRepeat& block)
{
    const auto entry = world.GetUnresolvedComponents().Map().find(block.Entity);
    if (entry == world.GetUnresolvedComponents().Map().end())
        return;
    std::vector<ECS::PreservedComponent>& components = entry->second;
    const auto kept = std::find_if(components.rbegin(), components.rend(),
                                   [&block](const ECS::PreservedComponent& component)
                                   { return EqualsIgnoreCase(component.Name, block.Lines.name); });
    // A later line with the full name of a component can have taken the kept lines (TakeKeptComponentsAs).
    if (kept == components.rend())
        return;
    ECS::PreservedComponent own;
    own.Name = kept->Name;
    for (const auto& [property, line] : block.Lines.props)
    {
        const auto held = std::ranges::find_if(kept->Props, [&property](const auto& other)
                                               { return EqualsIgnoreCase(other.first, property); });
        if (held == kept->Props.end())
            continue;
        own.Props.push_back(std::move(*held));
        kept->Props.erase(held);
    }
    RecordNamedEntities(ctx, own);
    if (kept->Props.empty())
        *kept = std::move(own);
    else
        components.push_back(std::move(own));
}

// Applies again each of `blocks`, of `sceneFile`, that names an entity of `ctx` or an id of a subscene: its first apply
// did not know the subscenes. The load-report rows of the first apply are among the rows [firstRow, endRow).
static void RepeatBlocks(ECS::World& world, const SceneReadContext& ctx, const std::filesystem::path& sceneFile,
                         const std::vector<ComponentBlockToRepeat>& blocks, std::size_t firstRow, std::size_t endRow,
                         SceneDegradation* degradation)
{
    SceneDegradation repeated;
    FlatSet<int> repeatedLines;
    for (const ComponentBlockToRepeat& block : blocks)
    {
        if (std::ranges::none_of(block.UnknownEntityIds, [&ctx](const std::string& id)
                                 { return ctx.EntityIdMap->contains(ctx.EntityIdPrefix + id) ||
                                          SubsceneOfId(ctx, id); }))
            continue;
        if (!block.Schema)
        {
            AddNamedEntities(world, ctx, block);
            continue;
        }
        ApplyBlock(world, ctx, *block.Schema, block.Entity, block.Lines, block.EntityId, sceneFile, block.HeaderLine,
                   block.Overrides, &repeated);
        for (const auto& [property, value] : block.Lines.props)
            repeatedLines.Insert(value.line);
    }
    if (degradation)
        ReplaceRowsOfLines(degradation->skips, firstRow, endRow, sceneFile, repeatedLines, repeated.skips);
}

std::string FaultText(const SceneIOError& fault, const std::filesystem::path& projectRoot)
{
    if (fault.file.empty())
        return fault.message;
    const std::filesystem::path relative = RelativePathUnderRoot(fault.file, projectRoot);
    return PathToUtf8(relative.empty() ? fault.file : relative) +
           (fault.line > 0 ? ":" + std::to_string(fault.line) : std::string()) + ": " + fault.message;
}

void ReportLostFile(std::string_view effect, const SceneIOError& fault, const std::string& id, ECS::EntityHandle root,
                    const std::filesystem::path& ownerFile, int line, const std::filesystem::path& projectRoot,
                    SceneDegradation* degradation)
{
    if (!degradation)
        return;
    SceneDegradation::Skip row;
    row.entityId = id;
    row.message = std::string(effect) + FaultText(fault, projectRoot);
    row.file = ownerFile;
    row.line = line;
    row.preserved = true;
    row.entityHandle = root;
    row.kind = SceneDegradation::SkipKind::LostFile;
    degradation->skips.push_back(std::move(row));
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
                                SceneDegradation* degradation);

// Places each [subscene] of `doc`: a root entity, with the objects of its file under it. `idsOfSubscenes` gets the ids
// of each one. False when the world has no room for more entities.
static bool PlaceSubscenes(ECS::World& world, const SceneReadContext& sceneCtx,
                           const std::filesystem::path& sceneFilePath, const SceneDoc& doc,
                           const SceneLoadOptions& options, const std::string& idPrefix, PrefabPlacement& placement,
                           Instantiated& out, EntityByFileName& idsOfSubscenes, const LoadFailure& failure,
                           SceneDegradation* degradation)
{
    for (const auto& ss : doc.subscenes)
    {
        auto rit = doc.resources.find(ss.sourceResourceId);
        if (rit == doc.resources.end())
            continue;

        // Represent the subscene instance itself as a root entity (useful for editor hierarchy + re-serialization).
        ECS::EntityHandle subsceneRoot = world.CreateEntity();
        if (!subsceneRoot.IsValid())
            return failure.Fail(sceneFilePath, ss.headerLine,
                                "The subscene \"" + ss.id + "\" is not placed: " + world.DescribeCreateRefusal());
        const std::string subsceneId = idPrefix + ss.id;
        world.AddComponentImmediate(subsceneRoot, Components::MakeSceneEntityTag(subsceneId));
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
            if (ss.place)
                world.AddComponentImmediate(subsceneRoot, Components::HierarchyOrder{*ss.place});
            if (!ss.enabled)
                world.AddComponentImmediate(subsceneRoot, ECS::Disabled{});
        }
        out.created.push_back(subsceneRoot);
        idsOfSubscenes.emplace(subsceneId, subsceneRoot);
        if (ss.parent)
            sceneCtx.ChildrenToLink->push_back({subsceneRoot, ss.id, *ss.parent, ss.headerLine, subsceneId});

        if (ss.readError)
        {
            ReportLostFile("the subscene has no objects, because its file did not load: ", *ss.readError, subsceneId,
                           subsceneRoot, sceneFilePath, ss.headerLine, options.Read.ProjectRoot, degradation);
            continue;
        }
        const std::filesystem::path subPath = sceneCtx.ResourceAbsPathById.at(ss.sourceResourceId).lexically_normal();
        const std::shared_ptr<const SceneDoc>* source = placement.files->Sources.Find(PathToUtf8(subPath));
        assert(source && "The read has a source or a readError for each subscene");

        Instantiated subInst{};
        const std::size_t firstRow = degradation ? degradation->skips.size() : 0;
        const bool subsceneLoaded = LoadParsedIntoWorld(world, subPath, **source, options, subsceneId + ".", placement,
                                                        subInst, failure.message, failure.file, failure.line,
                                                        degradation);
        out.created.insert(out.created.end(), subInst.created.begin(), subInst.created.end());
        if (!subsceneLoaded)
            return false;
        if (degradation)
            for (SceneDegradation::Skip& row : std::span(degradation->skips).subspan(firstRow))
                row.isInSubscene = true;
        if (ss.hasOffset)
            ApplyOffset(world, subInst, ss.offset);
        // By its own file alone: an object with no place follows none of the scene's own objects under the subscene.
        PlaceLoadedEntities(world, {subInst.created, subInst.partsBegin, subInst.partsEnd}, /*addedBehind=*/nullptr);
        ParentRootsTo(world, subInst, subsceneRoot);
        idsOfSubscenes.merge(subInst.idToEntity);
    }
    return true;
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
    if (options.Read.AssetResolver)
        options.Read.AssetResolver->ForgetReferencesFoundByPath(sceneFilePath);
    SceneReadContext localCtx = MakeDocumentLoadContext(world, sceneFilePath, doc, options);
    localCtx.CountsPlaces = true;
    const bool isDocument = &doc == &placement.files->Scene; // else a subscene of it
    localCtx.IsCopyOfScene = isDocument && !options.Read.CopyOf.empty() && options.Read.CopyOf != sceneFilePath;
    std::vector<ComponentBlockToRepeat> blocksToRepeat;
    std::vector<ChildInFile> childrenToLink;
    if (!doc.subscenes.empty())
    {
        localCtx.BlocksToRepeat = &blocksToRepeat;
        localCtx.ChildrenToLink = &childrenToLink;
    }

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
    ApplySceneEntities(world, localCtx, sceneFilePath, doc, idPrefix, firstCreated, out, degradation);
    // The load report lists the rows of the scene's own entities ahead of the rows of its instances.
    if (degradation)
    {
        std::vector<SceneDegradation::Skip>& skips = degradation->skips;
        std::rotate(skips.begin() + static_cast<std::ptrdiff_t>(instanceRows),
                    skips.begin() + static_cast<std::ptrdiff_t>(entityRows), skips.end());
    }
    const std::size_t subsceneRows = degradation ? degradation->skips.size() : 0;

    EntityByFileName idsOfSubscenes;
    if (!PlaceSubscenes(world, localCtx, sceneFilePath, doc, options, idPrefix, placement, out, idsOfSubscenes,
                        LoadFailure{outError, outErrorFile, outErrorLine}, degradation))
        return false;

    if (!blocksToRepeat.empty() || !childrenToLink.empty())
    {
        EntityByFileName ids = out.idToEntity;
        ids.insert(idsOfSubscenes.begin(), idsOfSubscenes.end());
        localCtx.BlocksToRepeat = nullptr;
        localCtx.ChildrenToLink = nullptr;
        localCtx.CountsPlaces = false;
        localCtx.EntityIdMap = &ids;
        localCtx.EntityIdPrefix = idPrefix;
        const std::size_t linkRows = degradation ? degradation->skips.size() : 0;
        for (ChildInFile& child : childrenToLink)
            LinkToParent(world, std::move(child), localCtx, doc, sceneFilePath, degradation);
        // The rows of the scene's own children stay ahead of the rows of its subscenes.
        if (degradation)
            std::rotate(degradation->skips.begin() + static_cast<std::ptrdiff_t>(subsceneRows),
                        degradation->skips.begin() + static_cast<std::ptrdiff_t>(linkRows), degradation->skips.end());
        RepeatBlocks(world, localCtx, sceneFilePath, blocksToRepeat, instanceRows, subsceneRows, degradation);
    }
    // A scene with this one as a subscene knows the ids of the inner subscenes too.
    out.idToEntity.merge(idsOfSubscenes);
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
    FlatMap<std::string, SceneIOError> faults; // why each source with a fault is no source, by its absolute path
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
        loop += PathToNativeUtf8(file.filename()) + " places ";
    loop += PathToNativeUtf8(closing.filename());
    return "Scene cycle: " + loop + ". Remove the subscene \"" + subscene.id + "\" on line " +
           std::to_string(subscene.headerLine) + ", which closes the loop.";
}

// Reads into the read's files the source at `path`, which line `line` of `file` names through `resource`,
// once per path. `fresh` is the source when this call read it, else null. Null, with the error set, when the source
// cannot be read, parsed or validated, or when an earlier call found a fault in a source that it names.
static const SceneDoc* ReadSource(SourceRead& read, std::string_view kind, const std::filesystem::path& file,
                                  const SceneDoc::Resource& resource, const std::filesystem::path& path, int line,
                                  SceneDoc*& fresh)
{
    fresh = nullptr;
    const std::string key = PathToUtf8(path);
    if (const SceneIOError* fault = read.faults.Find(key))
    {
        read.error = *fault;
        return nullptr;
    }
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
        read.faults.InsertOrAssign(key, read.error);
        return nullptr;
    }
    RecordResourcePaths(read.resolveContext, path, *source);
    read.files.Sources.InsertOrAssign(key, source);
    fresh = source.get();
    return fresh;
}

static bool ReadDocumentSources(SourceRead& read, const std::filesystem::path& file, SceneDoc& doc);

// Reads the sources that `source` names: the file at `path`, which this read added. The next section that names the
// file finds its fault too.
static bool ReadSourcesOf(SourceRead& read, const std::filesystem::path& path, SceneDoc& source)
{
    read.chain.push_back(path);
    const bool sourcesRead = ReadDocumentSources(read, path, source);
    read.chain.pop_back();
    if (!sourcesRead)
        read.faults.InsertOrAssign(PathToUtf8(path), read.error);
    return sourcesRead;
}

// Reads the source of the [prefab] section `section` of `file`, then the sources that it names. False,
// with the error set, when the source cannot be read, is not a prefab, or places a file on the chain.
static bool ReadPrefabSource(SourceRead& read, const std::filesystem::path& file, const SceneDoc& doc,
                             const SceneDoc::PrefabInstanceSection& section)
{
    const auto rit = doc.resources.find(section.sourceResourceId);
    if (rit == doc.resources.end())
        return true;
    const std::filesystem::path path = doc.resolvedResourcePaths.Find(section.sourceResourceId)->lexically_normal();
    SceneDoc* fresh = nullptr;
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
    return !fresh || ReadSourcesOf(read, path, *fresh);
}

// Reads the source of the [subscene] section `subscene` of `file`, then the sources that it names.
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
    SceneDoc* fresh = nullptr;
    const SceneDoc* source = ReadSource(read, "Subscene", file, rit->second, path, subscene.headerLine, fresh);
    if (!source)
        return false;
    return !fresh || ReadSourcesOf(read, path, *fresh);
}

// Reads into the read's files each prefab and subscene source that `doc` (the file `file`) names, and the sources that
// those name. A section whose source has a fault keeps it, and the read goes on. False, with the error set, only for a
// prefab that another file places: without one of its prefabs it is no prefab, and its instances have no parts.
static bool ReadDocumentSources(SourceRead& read, const std::filesystem::path& file, SceneDoc& doc)
{
    const bool isPlacedPrefab = doc.isPrefab && read.chain.size() > 1;
    for (SceneDoc::PrefabInstanceSection& section : doc.prefabInstances)
    {
        if (ReadPrefabSource(read, file, doc, section))
            continue;
        if (isPlacedPrefab)
            return false;
        section.readError = std::exchange(read.error, SceneIOError{});
    }
    for (SceneDoc::Subscene& subscene : doc.subscenes)
    {
        if (!ReadSubsceneSource(read, file, doc, subscene))
            subscene.readError = std::exchange(read.error, SceneIOError{});
    }
    return true;
}

// The fault of a source that `doc` itself names.
static const SceneIOError* FindFaultOfSource(const SceneDoc& doc)
{
    for (const SceneDoc::PrefabInstanceSection& section : doc.prefabInstances)
        if (section.readError)
            return &*section.readError;
    for (const SceneDoc::Subscene& subscene : doc.subscenes)
        if (subscene.readError)
            return &*subscene.readError;
    return nullptr;
}

const SceneIOError* FindLostFile(const SceneDocument& document)
{
    if (!document.Files)
        return nullptr;
    if (const SceneIOError* fault = FindFaultOfSource(document.Files->Scene))
        return fault;
    for (const auto& [path, source] : document.Files->Sources)
        if (const SceneIOError* fault = FindFaultOfSource(*source))
            return fault;
    return nullptr;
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
        Logger::Log::Debug("Scene: '{}' stopped at read.", PathToNativeUtf8(sceneFilePath));
        return result;
    }
    markPhase(result.Timings.ReadMs);

    auto files = std::make_shared<SceneDocumentFiles>();
    files->ReadOptions = options;
    SceneDoc& doc = files->Scene;
    SceneIOError error{sceneFilePath};
    // The parse makes each [include] path absolute: from the folder of the scene, also in a copy of it.
    if (!ParseDocument(options.CopyOf.empty() ? sceneFilePath : options.CopyOf, text, doc, &error.message, &error.line))
    {
        Logger::Log::Debug("Scene: '{}' stopped at parse, line {}.", PathToNativeUtf8(sceneFilePath), error.line);
        result.Error = std::move(error);
        return result;
    }

    {
        std::filesystem::path errFile;
        if (!ExpandDocumentIncludes(sceneFilePath, options, doc, &error.message, &errFile, &error.line))
        {
            if (!errFile.empty())
                error.file = errFile;
            Logger::Log::Debug("Scene: '{}' stopped at include expansion, {}:{}.", PathToNativeUtf8(sceneFilePath),
                               PathToNativeUtf8(error.file), error.line);
            result.Error = std::move(error);
            return result;
        }
    }
    markPhase(result.Timings.ParseMs);

    if (!ValidateDocument(doc, &error.message, &error.line))
    {
        Logger::Log::Debug("Scene: '{}' stopped at validation, line {}.", PathToNativeUtf8(sceneFilePath), error.line);
        result.Error = std::move(error);
        return result;
    }
    markPhase(result.Timings.ValidateMs);

    SourceRead sourceRead{options, MakeResolveContext(options), *files, {ChainPath(sceneFilePath)}, error, {}};
    RecordResourcePaths(sourceRead.resolveContext, sceneFilePath, doc);
    (void)ReadDocumentSources(sourceRead, sceneFilePath, doc); // false for a prefab that another file places only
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

// The number of entities of the instance `section` of `doc`, whose prefab this builds once. An instance whose prefab
// did not read or cannot be built has its root alone.
static std::size_t CountInstanceEntities(SceneEntityCounter& counter, const std::filesystem::path& sceneFilePath,
                                         const SceneDoc& doc, const SceneDoc::PrefabInstanceSection& section,
                                         std::optional<SceneReadContext>& ownerContext)
{
    constexpr std::size_t kRootAlone = 1;
    if (section.readError)
        return kRootAlone;
    const std::filesystem::path& path = *doc.resolvedResourcePaths.Find(section.sourceResourceId);
    const std::string pathKey = PathToUtf8(path.lexically_normal());
    if (const auto counted = counter.PrefabCountByPath.find(pathKey); counted != counter.PrefabCountByPath.end())
        return counted->second;
    if (!ownerContext)
        ownerContext = MakeDocumentLoadContext(counter.World, sceneFilePath, doc, counter.Options);
    std::size_t count = kRootAlone;
    SceneIOError fault;
    if (!ResolveInstanceEntityCount(counter.Placement, *ownerContext, sceneFilePath, doc, section, count,
                                    LoadFailure{&fault.message, &fault.file, &fault.line}))
        counter.Placement.unbuiltPrefabs.InsertOrAssign(pathKey, std::move(fault));
    counter.PrefabCountByPath.emplace(pathKey, count);
    return count;
}

// Builds every prefab template of `doc` and its subscenes and sums the entities that the load creates, before the first
// one. Each distinct prefab and subscene is resolved once.
static SceneEntityCount CountParsedSceneEntities(SceneEntityCounter& counter,
                                                 const std::filesystem::path& sceneFilePath, const SceneDoc& doc)
{
    SceneEntityCount total{};
    AddEntityCount(total, doc.entities.size());

    std::optional<SceneReadContext> ownerContext;
    FastHashMap<std::string_view, std::size_t, StringHash, std::equal_to<>> countByResourceId;
    countByResourceId.reserve(doc.resources.size());
    for (const SceneDoc::PrefabInstanceSection& section : doc.prefabInstances)
    {
        auto counted = countByResourceId.find(section.sourceResourceId);
        if (counted == countByResourceId.end())
            counted = countByResourceId
                          .emplace(section.sourceResourceId,
                                   CountInstanceEntities(counter, sceneFilePath, doc, section, ownerContext))
                          .first;
        AddEntityCount(total, counted->second);
    }

    for (const SceneDoc::Subscene& subscene : doc.subscenes)
    {
        // Every subscene creates a root entity, also one without objects.
        AddEntityCount(total, 1u);
        if (subscene.readError)
            continue;
        const std::filesystem::path path =
            doc.resolvedResourcePaths.Find(subscene.sourceResourceId)->lexically_normal();
        const std::string key = PathToUtf8(path);
        auto counted = counter.SubsceneCountByPath.find(key);
        if (counted == counter.SubsceneCountByPath.end())
        {
            const SceneEntityCount count =
                CountParsedSceneEntities(counter, path, **counter.Placement.files->Sources.Find(key));
            counted = counter.SubsceneCountByPath.emplace(key, count).first;
        }
        AddEntityCount(total, counted->second);
    }
    return total;
}

static std::string FormatSceneEntityCount(SceneEntityCount count)
{
    return count.Overflowed ? "more than " + FormatCount(count.Total, "entity", "entities")
                            : FormatCount(count.Total, "entity", "entities");
}

// True when a cleared world holds the counted entities.
static bool FitsInClearedWorld(const ECS::World& world, SceneEntityCount required)
{
    return !required.Overflowed && required.Total <= world.GetEntityLimit();
}

// The refusal of a scene whose counted entities do not fit in `world`.
static std::string SceneEntityLimitMessage(const ECS::World& world, SceneEntityCount required)
{
    const std::string countText = FormatSceneEntityCount(required);
    if (!FitsInClearedWorld(world, required))
        return "The scene is not loaded (" + countText + "): " + world.DescribeEntityLimit();
    return "The scene needs " + countText + ", and the world has room for " +
           FormatGroupedInteger(world.GetEntityRoom()) + " more. Unload a scene, or remove objects from this one.";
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

    SceneDegradation& degradation = result.Degradation;
    PrefabPlacement placement{world, loadOptions, &degradation};
    placement.files = document.Files.get();
    placement.usesLibrary = true;
    // The engine's library on the main thread (its thread rule); a library of this load's own
    // otherwise, which the spawns never see.
    EngineCore& engine = EngineCore::GetInstance();
    PrefabLibrary* const engineLibrary = engine.IsMainThread() ? engine.TryGetPrefabLibrary() : nullptr;
    placement.library = engineLibrary;

    // The check runs before the clear, so that a refused scene leaves the world as it was. The count builds the
    // templates in the library's world, and the placement below uses them.
    SceneEntityCounter entityCounter{world, loadOptions, placement, {}, {}};
    const SceneEntityCount requiredEntities = CountParsedSceneEntities(entityCounter, sceneFilePath, doc);

    // CheckEntityRoom compares with the room beside the world's entities, and logs a refusal for the world.
    const std::uint64_t requiredCount = requiredEntities.Overflowed
                                            ? std::numeric_limits<std::uint64_t>::max()
                                            : static_cast<std::uint64_t>(requiredEntities.Total);
    const bool fits =
        options.ClearWorldFirst ? FitsInClearedWorld(world, requiredEntities) : world.CheckEntityRoom(requiredCount);
    if (!fits)
    {
        result.Error = SceneIOError{sceneFilePath, 0, SceneEntityLimitMessage(world, requiredEntities)};
        Logger::Log::Debug("Scene: '{}' refused before instantiation ({}). The world is as it was and holds {}.",
                           PathToNativeUtf8(sceneFilePath), FormatSceneEntityCount(requiredEntities),
                           FormatCount(world.GetEntityCount(), "entity", "entities"));
        return result;
    }
    double checksMs = 0.0;
    markPhase(checksMs);

    if (options.ClearWorldFirst)
    {
        if (options.BeforeClear)
            options.BeforeClear();
        world.Clear();
        // The references that count for the open scene, under no file: those of a component that waited for its script,
        // and those of a scene that was read from its backup.
        if (loadOptions.Read.AssetResolver)
            loadOptions.Read.AssetResolver->ForgetReferencesFoundByPath({});
        markPhase(result.Timings.ClearMs);
    }

    // An additive load keeps the world's tick; a scene saved with no tick keeps it too.
    if (options.ClearWorldFirst && doc.simulationTick)
        world.GetSimulationClock().Restore(*doc.simulationTick);

    Instantiated inst{};
    const std::optional<HierarchyEnd> addedBehind =
        options.ClearWorldFirst ? std::optional<HierarchyEnd>() : FindHierarchyEnd(world);
    const std::string idPrefix = options.ClearWorldFirst ? std::string() : IdPrefixOfAddedScene(world);
    ECS::UnresolvedComponentStore::ReferencePathTable openPaths;
    if (const auto* known = options.ClearWorldFirst ? nullptr : world.TryGetUnresolvedComponents())
        openPaths = known->ReferencePaths();
    SceneIOError stop{sceneFilePath, 0, {}, options.ClearWorldFirst};
    const bool loaded = LoadParsedIntoWorld(world, sceneFilePath, doc, loadOptions, idPrefix, placement, inst,
                                            &stop.message, &stop.file, &stop.line, &degradation);
    if (placement.library)
        TakeMissingAssetPaths(world, placement.library->GetWorld());
    // An added scene, also one that fails, does not change the paths that the open scenes save.
    for (const auto& [guid, path] : openPaths)
        world.GetUnresolvedComponents().NoteUnresolvedReference(guid, path);
    if (!loaded)
    {
        // The memory for the objects ended. A part of a scene is no scene, so none of it stays.
        if (options.ClearWorldFirst)
            world.Clear();
        else
            world.DestroyEntitiesImmediate(inst.created);
        degradation.skips.clear();
        result.Error = std::move(stop);
        Logger::Log::Debug("Scene: '{}' stopped at instantiation, {}:{}. The world was {}cleared and holds {}.",
                           PathToNativeUtf8(sceneFilePath), PathToNativeUtf8(result.Error->file), result.Error->line,
                           options.ClearWorldFirst ? "" : "not ",
                           FormatCount(world.GetEntityCount(), "entity", "entities"));
        return result;
    }

    PlaceLoadedEntities(world, {inst.created, inst.partsBegin, inst.partsEnd}, addedBehind ? &*addedBehind : nullptr);
    if (engineLibrary)
        HoldReferencedPrefabs(*engineLibrary, world, loadOptions, inst.created);

    // The load succeeded, so every caller is about to treat this world as the scene. When a line of the
    // file did not apply, that is only true with an asterisk — say so once, loudly, with the
    // count and enough specifics to act on. The full census goes to the result; this log line is
    // what a user who never reads a census actually sees.
    if (degradation.IsDegraded())
    {
        constexpr std::size_t kMaxLoggedSkips = 10;
        Logger::Log::Error("Scene: '{}' loaded with {} line(s) that did not apply (a value that could not be read, "
                           "a reference that did not resolve, a parent that is not there, a field the component does "
                           "not have, a line that is not an assignment, or a prefab or subscene whose file did not "
                           "load). {} Everything else loaded; each line below says how to fix it.",
                           PathToNativeUtf8(sceneFilePath), degradation.skips.size(), degradation.DescribeSave());
        const std::size_t shown = std::min(kMaxLoggedSkips, degradation.skips.size());
        for (std::size_t i = 0; i < shown; ++i)
        {
            const SceneDegradation::Skip& s = degradation.skips[i];
            Logger::Log::Error("  [{}/{}] entity '{}'{}{}{}{} at {}:{} — {} ({})", i + 1,
                               degradation.skips.size(), s.entityId, s.component.empty() ? "" : ", ",
                               s.component, s.field.empty() ? "" : ".", s.field, PathToNativeUtf8(s.file), s.line,
                               s.message, SaveEffectText(s.GetSaveEffect()));
        }
        if (degradation.skips.size() > shown)
            Logger::Log::Error("  ... and {} more", degradation.skips.size() - shown);
    }

    world.ProcessCommands();
    // An object below one that is switched off is off for a query that comes before the systems of this frame.
    ECS::DisabledInHierarchySystem{}.Update(world, 0.0f);

    markPhase(result.Timings.InstantiateMs);
    result.Timings.InstantiateMs += checksMs;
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

// Puts "Token.enabled = false" for each token of `switchedOff` ahead of the component's own lines, whatever schema
// writes those; a component that is on writes no switch line. A type with no ECS::ComponentDisabled tag writes none
// either: one that keeps its own Enabled field carries its value in that field's line, and one declared NotToggleable
// has no on/off state.
static void InsertSwitchLines(std::span<const std::string_view> switchedOff, std::vector<std::string>& lines)
{
    for (const std::string_view token : switchedOff)
    {
        const auto first = std::find_if(lines.begin(), lines.end(), [token](const std::string& line)
                                        { return LineBelongsToComponent(line, token); });
        lines.insert(first, std::string(token) + ".enabled = false");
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

// The lower-case names of the fields that a save writes after `field` of the component `typeId` of `entity`. A schema of
// its own writes in an order that the field table does not have. None when no save writes `field`.
static std::vector<std::string> FieldsWrittenAfter(const ECS::World& world, ECS::EntityHandle entity,
                                                   ECS::ComponentTypeId typeId, const std::string& field)
{
    std::vector<std::string> later;
    const ISceneComponentSchema* schema = SceneSchemaRegistry::SchemaForComponentType(typeId);
    if (!schema)
        return later;
    bool isAfter = false;
    for (const std::string& line : SerializedLines(world, entity, *schema, /*everyField=*/true))
    {
        std::string component, property, value;
        if (!ParseComponentLine(line, component, property, value))
            continue;
        if (isAfter)
            later.push_back(std::move(property));
        else
            isAfter = property == field;
    }
    return later;
}

// Puts the line `keptLine` of the kept field `kept`, which has no line in `lines`, where a save writes the field: before
// the lines of the fields that come after it in the component, so that no line moves when the field gets its value back.
// The line of a field that the component does not have goes after the last line of the component. The name alone, which
// says that the component is there without a line, goes when the line of a field of the component comes.
// Text with no line of the component, or with a line of the field, gets nothing. True when the line went in.
static bool InsertKeptLine(const ECS::World& world, ECS::EntityHandle entity, const ECS::PreservedField& kept,
                           const std::string& keptLine, const std::string& wantComp, const std::string& wantField,
                           std::vector<std::string>& lines)
{
    std::vector<std::string> later;
    if (!kept.AwaitsField)
        later = FieldsWrittenAfter(world, entity, kept.TypeId, wantField);
    std::optional<std::size_t> behindTheLast;
    std::optional<std::size_t> beforeALaterField;
    for (std::size_t lineIndex = 0; lineIndex < lines.size(); ++lineIndex)
    {
        std::string component, property, value;
        if (ParseComponentLine(lines[lineIndex], component, property, value))
        {
            if (component != wantComp)
                continue;
            if (property == wantField)
                return false;
            if (!beforeALaterField && std::ranges::find(later, property) != later.end())
                beforeALaterField = lineIndex;
        }
        else if (ToLowerAscii(TrimLineSpace(lines[lineIndex])) != wantComp)
        {
            continue;
        }
        else if (!kept.AwaitsField)
        {
            lines[lineIndex] = keptLine;
            return true;
        }
        behindTheLast = lineIndex + 1;
    }
    if (!behindTheLast)
        return false;
    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(beforeALaterField.value_or(*behindTheLast)), keptLine);
    return true;
}

// The name of the component of `kept` in a save now: as authored, while it is still the name of the component. A module
// that loads or leaves after the kept line was read can change it.
static std::string SavedComponentName(const ECS::PreservedField& kept)
{
    const std::string_view name = SceneSchemaRegistry::SchemaTokenForComponentType(kept.TypeId);
    return name.empty() || EqualsIgnoreCase(name, kept.Component) ? kept.Component : std::string(name);
}

std::optional<std::string> KeptTextForSave(const ECS::World& world, const SceneWriteContext& context,
                                           const ECS::PreservedField& field)
{
    if (HasLostItsSubscene(world, field))
        return std::nullopt;
    const std::string idInSubscene = context.EntityTagById ? IdInSubscene(field) : std::string();
    if (idInSubscene.empty())
        return field.RawText;
    const auto& [id, subscene] = field.NamedEntities.front();
    const auto saved = context.EntityTagById->find(subscene);
    if (saved == context.EntityTagById->end())
        return std::nullopt;
    return saved->second == id ? field.RawText : FormatQuoted(saved->second + idInSubscene);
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
void ApplyPreservedFieldOverrides(const ECS::World& world, const SceneWriteContext& context, ECS::EntityHandle entity,
                                  std::vector<std::string>& lines)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    const std::vector<ECS::PreservedField>* fields = store ? store->FieldsFor(entity) : nullptr;
    if (!fields)
        return;

    for (const ECS::PreservedField& pf : *fields)
    {
        const std::string component = SavedComponentName(pf);
        const std::string wantComp = ToLowerAscii(component);
        const std::string wantField = ToLowerAscii(pf.Field);
        const std::optional<std::string> keptText = KeptTextForSave(world, context, pf);
        if (!keptText)
            continue;
        const std::string keptLine = component + "." + pf.Field + " = " + *keptText;
        // A reflected field whose value writes no line (an empty entity field) gets the kept line until a
        // write to the field.
        const bool heldByBytes = pf.FieldSize != 0 && !ECS::IsPreservedFieldSuperseded(world, entity, pf);
        if ((pf.AwaitsField || heldByBytes) && InsertKeptLine(world, entity, pf, keptLine, wantComp, wantField, lines))
            continue;
        for (std::string& l : lines)
        {
            std::string comp, prop, value;
            if (!ParseComponentLine(l, comp, prop, value) || comp != wantComp || prop != wantField)
                continue;

            // Written since the load: that value is the truth now. Reflected: the field's own bytes, and
            // nothing else, decide this.
            if (IsKeptValueReplaced(world, entity, pf))
                break;

            l = keptLine;
            break;
        }
    }
}

std::string FormatEntityReferenceForSave(const SceneWriteContext& ctx, ECS::EntityHandle handle)
{
#if !defined(NDEBUG)
    if (!ctx.StoredTemplateLinesOf.empty())
    {
        Logger::Log::Error("{}: Serialize writes an entity reference; return false from LinesFollowComponentBytes",
                           ctx.StoredTemplateLinesOf);
        Logger::Log::Flush();
    }
    assert(ctx.StoredTemplateLinesOf.empty() &&
           "Serialize writes an entity reference; return false from LinesFollowComponentBytes");
#endif
    if (!handle.IsValid())
        return {};
    if (ctx.WriteReferencesAsHandles)
        return FormatQuoted(handle.ToString());
    if (!ctx.EntityTagById)
        return {};
    auto it = ctx.EntityTagById->find(handle);
    if (it == ctx.EntityTagById->end())
        return {}; // referenced entity is not part of this save -> drop the link
    return FormatQuoted(it->second);
}

std::string FormatEntityFieldForSave(const SceneWriteContext& ctx, ECS::EntityHandle handle)
{
    std::string reference = FormatEntityReferenceForSave(ctx, handle);
    const bool isEmptyLink = reference.empty() && (!handle.IsValid() || ctx.HasTagOfEachEntity);
    return isEmptyLink && ctx.WriteEveryField ? FormatQuoted({}) : reference;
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
    if (it != ctx.EntityIdMap->end() && it->second.IsValid())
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

std::optional<std::string> DescribeComponentOfRefusedModule(const ECS::World& world, ECS::EntityHandle entity)
{
    const ECS::Archetype* archetype = world.GetEntityArchetype(entity);
    if (!archetype)
        return std::nullopt;
    for (const ECS::ComponentTypeId type : archetype->GetSignature().GetComponents())
    {
        if (const ECS::ComponentRegistry::ComponentInfo* purged = ECS::ComponentRegistry::GetPurgedComponentInfo(type))
            return std::format("entity '{}' holds the component '{}' of the native module '{}', and no loaded build of "
                               "the module has this component, so the file would lose its values. Repair the module so "
                               "that it loads with this component",
                               DescribeEntity(world, entity), purged->Name, purged->Module.ModuleId);
    }
    return std::nullopt;
}

// The reason that no file can hold `world`, or nullopt. The entities of `notInThisFile` are the ones that the engine
// made, and the ones that come from the file of a subscene.
static std::optional<std::string> DescribeRefusedSave(
    const ECS::World& world, const FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash>& notInThisFile)
{
    for (const ECS::Archetype* archetype : world.GetAllArchetypes())
    {
        if (!archetype || archetype->GetEntityCount() == 0)
            continue;
        // The entities of one archetype have the same components.
        const ECS::EntityHandle first = archetype->GetTable().GetChunks().front().GetEntityHandles()[0];
        if (!DescribeComponentOfRefusedModule(world, first))
            continue;
        for (const ECS::EntityHandle entity : archetype->CollectEntities())
        {
            if (!notInThisFile.contains(entity))
                return *DescribeComponentOfRefusedModule(world, entity) +
                       ", or remove the component, then save again. If this project does not have the module or its "
                       "package, remove the component";
        }
    }
    return std::nullopt;
}

// Why a save that writes the parts of each instance (SceneWriteOptions::preservePrefabInstances) cannot write
// `entities`, or nullopt.
static std::optional<std::string> DescribeInstanceWithoutParts(const ECS::World& world,
                                                               std::span<const ECS::EntityHandle> entities)
{
    for (const ECS::EntityHandle entity : entities)
    {
        if (const auto* lost = world.GetComponent<Components::SceneLostPrefab>(entity))
            return std::format("'{}' is an instance of a prefab that did not load, so its parts cannot be written. "
                               "Repair the prefab and open the scene again, or save the instances as sections "
                               "(SceneWriteOptions::preservePrefabInstances). {}",
                               DescribeEntity(world, entity), lost->Reason.View());
    }
    return std::nullopt;
}

// `file`, with the part of its folder that is also above or at `folder` on the disk spelled as `folder` spells it: one
// folder can have two texts, by the letter case, a link or a short name. The part below it gets the letter case of the
// disk, and a link in it keeps its name.
static std::filesystem::path SpelledAsFolder(const std::filesystem::path& file, const std::filesystem::path& folder)
{
    for (std::filesystem::path above = file.parent_path();; above = above.parent_path())
    {
        for (std::filesystem::path shared = folder;; shared = shared.parent_path())
        {
            if (above == shared || IsSameIncludeFile(above, shared))
            {
                const std::filesystem::path below = file.lexically_relative(above);
                const std::filesystem::path onDisk =
                    FileSystem::PathAsOnDisk(file).lexically_relative(FileSystem::PathAsOnDisk(above));
                const bool sameNames =
                    AssetPaths::NormalizeForRegistryKey(onDisk) == AssetPaths::NormalizeForRegistryKey(below);
                return shared / (sameNames ? onDisk : below);
            }
            if (shared == shared.parent_path())
                break;
        }
        if (above == above.parent_path())
            return file;
    }
}

std::optional<std::string> MovedIncludePath(const std::filesystem::path& to, std::string_view line,
                                            const std::filesystem::path& from)
{
    const std::filesystem::path fromFolder = ChainPath(from).parent_path();
    const std::filesystem::path toFolder = ChainPath(to).parent_path();
    Section header;
    if (fromFolder == toFolder || !ParseSectionHeader(line, header.type, header.attrs) || header.type != "include")
        return std::nullopt;
    const std::optional<std::string_view> path = FindAttribute(header.attrs, "path");
    const std::optional<std::filesystem::path> written = path ? PathFromUtf8IfValid(*path) : std::nullopt;
    if (!written || written->is_absolute())
        return std::nullopt;
    const std::filesystem::path included = SpelledAsFolder((fromFolder / *written).lexically_normal(), toFolder);
    const std::filesystem::path relative = included.lexically_relative(toFolder); // empty between two drives
    if (relative == written->lexically_normal())
        return std::nullopt;
    return PathToUtf8(relative.empty() ? included : relative);
}

static SceneIOResult RefuseAssetWithoutIdentity(const std::filesystem::path& sceneFilePath, const std::string& path)
{
    return SceneIOResult{SceneIOError{
        sceneFilePath, 0,
        std::format("the path of the asset '{}' has a quotation mark or a control character, and no scene or prefab "
                    "file can hold it. Rename the file or the folder",
                    path)}};
}

static void AppendLines(std::string& out, const std::vector<std::string>& lines)
{
    for (const std::string& line : lines)
        out.append(line).append(1, '\n');
}

// Appends ` name="value"` to a section header, or nothing for an empty value.
static void AppendHeaderAttribute(std::string& out, std::string_view name, std::string_view value)
{
    if (!value.empty())
        out.append(1, ' ').append(name).append("=\"").append(value).append(1, '"');
}

// A load skips a [resource] without a path, so the line has an empty path where it cannot hold the real one. The load
// then finds the file by its GUID, and so does the next save: the line gets a path again after a rename of the file.
static void AppendResourceLine(std::string& out, const SceneWriteContext& ctx, const SceneDoc::Resource& resource)
{
    std::string path = resource.path;
    if (path.empty())
    {
        SceneReadContext byGuid{};
        byGuid.Resolver = ctx.Resolver;
        path = RelativizeToAssetRoot(ctx, ResolveResourcePath(byGuid, *ctx.SceneFile, resource));
    }
    if (!FitsQuotedValue(path))
    {
        ctx.AssetPathTexts->RecordPathLeftOut(path, !resource.guid.empty());
        path.clear();
    }
    out.append("[resource id=\"").append(resource.id).append("\" path=\"").append(path).append(1, '"');
    AppendHeaderAttribute(out, "guid", resource.guid);
    out.append("]\n");
}

// The parent of `entity` when the engine made it, else an invalid handle. The parent is in no file, so a section that
// names it would not load. The entities of `excluded` are no test for this: they hold the roots of prefab instances and
// subscenes, which are in the file as sections of their own.
static ECS::EntityHandle FindRuntimeOnlyParent(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* parent = world.GetComponent<Components::Parent>(entity);
    const bool isMadeByTheEngine = parent && parent->Entity.IsValid() && world.IsValid(parent->Entity) &&
                                   world.HasComponent<Components::RuntimeOnlyEntity>(parent->Entity);
    return isMadeByTheEngine ? parent->Entity : ECS::EntityHandle{};
}

// Appends the [entity] section of each entity of `entities` that is not in `excluded`, and records it in `sections`.
// Returns why the file cannot hold one of them, or nullopt.
static std::optional<std::string> AppendEntitySections(
    ECS::World& world, std::span<const ECS::EntityHandle> entities,
    const FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash>& excluded, const SceneTagMap& tagByEntity,
    const SceneWriteContext& context, SavedComponentSchemas& schemas, const PreservedSceneText& preserved,
    std::vector<SavedSection>& sections, std::string& out)
{
    std::vector<std::string> lines;
    for (const ECS::EntityHandle entity : entities)
    {
        if (excluded.contains(entity))
            continue;
        const auto tag = tagByEntity.find(entity);
        const std::string id = tag != tagByEntity.end() ? tag->second : SceneEntityFallbackId(entity);
        if (const ECS::EntityHandle parent = FindRuntimeOnlyParent(world, entity); parent.IsValid())
            return "Cannot save: entity '" + id + "' is parented under generated entity '" +
                   DescribeEntity(world, parent) +
                   "', which is never written to the scene. Re-parent it under the entity that "
                   "generates those pieces.";

        std::string parentId = SavedParentId(world, entity, tagByEntity);
        out.append(preserved.FindCommentsBefore("entity", id));
        out.append("[entity id=\"").append(id).append(1, '"');
        AppendHeaderAttribute(out, "parent", parentId);
        out.append("]\n");
        sections.push_back({entity, id, std::move(parentId), SavedSectionKind::Entity});

        lines.clear();
        if (const ECS::Archetype* archetype = world.GetEntityArchetype(entity))
        {
            const SavedComponentSchemas::EntitySchemas& chosen = schemas.FindForArchetype(*archetype);
            for (const ISceneComponentSchema* schema : chosen.Schemas)
                schema->Serialize(world, entity, context, lines);
            InsertSwitchLines(chosen.SwitchedOff, lines);
        }
        SerializePreservedComponents(world, entity, lines);
        ApplyPreservedFieldOverrides(world, context, entity, lines);
        RemoveDrivenLines(context, world, entity, lines);
        AppendLines(out, lines);
        out.append(1, '\n');
    }
    return std::nullopt;
}

// The error of a save that gets no memory. A save makes it first, because the failure leaves no memory for a text.
// "out of memory" needs no allocation, for a save that has none at its start.
static SceneIOResult NoMemoryRefusal(const std::filesystem::path& file)
{
    SceneIOResult refusal{SceneIOError{{}, 0, "out of memory"}};
    try
    {
        refusal.Error->file = file;
        refusal.Error->message = kNoMemoryToSave;
    }
    catch (const std::bad_alloc&)
    {
    }
    return refusal;
}

// Bytes of an [entity] section in a large scene: a guess that is near lets the text of the file grow in few steps.
constexpr std::size_t kUsualEntitySectionBytes = 640;

// The entities that a save writes a section for, in the order of the file: `entities` without the `excluded` ones, then
// the prefab instances and the subscenes.
static SectionsInFile ListSections(const std::vector<ECS::EntityHandle>& entities,
                                   const FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash>& excluded,
                                   const std::vector<SavedPrefabInstance>& instances, const SavedSubscenes& subscenes)
{
    SectionsInFile file;
    file.Entities.reserve(entities.size());
    for (const ECS::EntityHandle entity : entities)
    {
        if (!excluded.contains(entity))
            file.Entities.push_back(entity);
    }
    for (const SavedPrefabInstance& instance : instances)
        file.PrefabInstances.push_back(instance.h);
    for (const SavedSubscene& subscene : subscenes.All)
        file.Subscenes.push_back(subscene.h);
    return file;
}

// MakeSceneFileText, which turns the std::bad_alloc of this function into an error. The text grows in a string and not
// in a stream: a stream that gets no memory drops the rest of the text and goes on.
static SceneIOResult BuildSceneFileText(ECS::World& world, const std::filesystem::path& sceneFilePath,
                                        const KeptSceneLines& kept, const SceneWriteOptions& options,
                                        SceneTextUse use, std::string& outText)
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
    SavedAssetPathTexts assetPathTexts(saveCtx.AssetRoot);
    saveCtx.AssetPathTexts = &assetPathTexts;
    saveCtx.Resolver = options.assetResolver;
    saveCtx.Unresolved = world.TryGetUnresolvedComponents();
    saveCtx.IsGameSave = options.writeSimulationTick && !options.writePrefabHeader;
    std::vector<DrivenLineLeftOut> linesLeftOut;
    saveCtx.LinesLeftOut = &linesLeftOut;

    std::vector<ECS::EntityHandle> entities = CollectSceneEntities(world);
    // The ids that the file gets.
    FastHashMap<ECS::EntityHandle, std::string, ECS::EntityHandleHash> tagByEntity =
        IdsForSave(world, entities, options.ensureSceneEntityTags);

    SavedSubscenes subscenes;
    if (options.preserveSubscenes)
        subscenes = CollectSubscenes(world, entities, tagByEntity);
    const std::vector<SavedSibling> siblings = OrderEntitiesForSave(world, subscenes, entities);

    // Let EntityHandle fields serialize a stable reference to any of these entities.
    saveCtx.EntityTagById = &tagByEntity;
    saveCtx.HasTagOfEachEntity = true;

    const PreservedSceneText preserved = ParsePreservedSceneText(kept.Text);
    std::string out;
    out.reserve(entities.size() * kUsualEntitySectionBytes);
    out.append(preserved.Preamble);

    std::string sectionHeaders;
    for (const std::string& include : preserved.Includes)
        sectionHeaders.append(include).append(1, '\n');
    for (const PreservedSceneText::EmbedSection& embed : preserved.Embeds)
        sectionHeaders.append(embed.HeaderLine).append(1, '\n');
    // Without the sections of the old file, a line cannot name a material of them.
    const bool keepsSections = options.preservePrefabInstances || options.preserveSubscenes;
    const KeptSectionIds keptIds =
        keepsSections ? ReadKeptSectionIds(kept.File, sectionHeaders, saveCtx.Resolver) : KeptSectionIds{};
    saveCtx.EmbedIdByGuid = &keptIds.EmbedByGuid;

    if (options.writePrefabHeader)
        out.append("[prefab version=1]\n\n");
    else
    {
        // Without a name, a load takes that of the file, the same one.
        const std::string name = PathToNativeUtf8(sceneFilePath.stem());
        out.append("[scene");
        if (FitsQuotedValue(name))
            AppendHeaderAttribute(out, "name", name);
        out.append(" version=1");
        if (options.writeSimulationTick)
            out.append(" simulation_tick=").append(std::to_string(world.GetSimulationClock().GetTick()));
        AppendHeaderAttribute(out, "backup_of", options.backupOf);
        out.append("]\n\n");
    }
    SavedComponentSchemas componentSchemas;

    // If requested, re-serialize prefab instances back to [prefab] sections (plus [resource] lines),
    // rather than flattening all instantiated entities.
    std::vector<SavedPrefabInstance> prefabRoots;
    PrefabTemplates prefabTemplates(options);
    SubsceneFaults subsceneFaults;
    std::vector<SavedSection> sections; // the header of each section written, for the check at the end
    sections.reserve(entities.size());
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> excluded; // instance roots and members, subscene roots and children, runtime-only entities
    SavedPlaces placesToWrite; // filled when the sections are known
    saveCtx.PlacesToWrite = &placesToWrite;

    // Runtime-only entities (HLOD proxies, spline placement pieces, terrain collider
    // tiles) are engine-created and reconstructed at runtime; they must never be written
    // to the scene, mirroring the prefab/subscene root exclusion below. Both emission
    // arms below consult `excluded`, so this holds whatever the preserve-* options say.
    for (auto h : entities)
    {
        if (world.HasComponent<Components::RuntimeOnlyEntity>(h))
            excluded.insert(h);
    }

    // The objects of a subscene stay in its own file.
    for (const auto& [object, root] : subscenes.RootByObject)
        excluded.insert(object);
    std::optional<std::string> refusedWorld = DescribeRefusedSave(world, excluded);
    if (!refusedWorld && !options.preservePrefabInstances)
        refusedWorld = DescribeInstanceWithoutParts(world, entities);
    if (refusedWorld)
        return SceneIOResult{SceneIOError{sceneFilePath, 0, std::move(*refusedWorld)}};

    if (keepsSections)
    {
        subsceneFaults = FindSubsceneFaults(world, entities, subscenes, tagByEntity);
        // Nobody watches an autosave or a game save, and a save that writes no file loses more than one move.
        if (subsceneFaults.Refusal.empty() && subsceneFaults.LostMoveCount > 0 && IsDocumentSave(options))
            subsceneFaults.Refusal = subsceneFaults.LostMove + ". " + subsceneFaults.UndoLostMove;
        if (!subsceneFaults.Refusal.empty())
            return SceneIOResult{SceneIOError{sceneFilePath, 0, std::move(subsceneFaults.Refusal)}};

        SceneIOError collectError;
        if (!CollectPrefabInstances(world, entities, options, saveCtx, sceneFilePath, tagByEntity, excluded,
                                    prefabTemplates, prefabRoots, collectError))
            return SceneIOResult{std::move(collectError)};
        // A spawn gives its world no path of a missing asset, and the parts of a spawned prefab write their own lines.
        if (prefabTemplates.world)
        {
            TakeMissingAssetPaths(world, *prefabTemplates.world);
            saveCtx.Unresolved = world.TryGetUnresolvedComponents();
        }

        // The ids of the [resource] lines that the file keeps, by GUID or path.
        SceneTextMap preservedResourceIdByKey;
        FastHashSet<std::string, StringHash, std::equal_to<>> usedIds;
        for (const PreservedSceneText::ResourceSection& resource : preserved.Resources)
        {
            if (resource.Id.empty())
                continue;
            usedIds.insert(resource.Id);
            preservedResourceIdByKey.try_emplace(resource.Key, resource.Id);
        }

        // Emit resources for prefab instances (deduped by guid/path).
        struct ResourceKey
        {
            std::string key;  // guid if present else path (with prefix)
            std::string path; // original path (as-authored)
            std::string guid; // optional
        };
        std::vector<ResourceKey> resourceKeys;
        resourceKeys.reserve(prefabRoots.size() + subscenes.All.size());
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
            for (SavedSubscene& sr : subscenes.All)
            {
                // A scene may name its subscene by the path alone. The line that this save adds gets a GUID, also for a
                // file that the asset database does not list yet, and the key has it, so the next save into the same
                // file finds the line. A line of the file with the path alone stays as it is.
                if (sr.sourceGuid.empty() && !preservedResourceIdByKey.contains("path:" + sr.sourcePath))
                    sr.sourceGuid = HealGuidFromAuthoredPath(saveCtx, sr.sourcePath, /*mintIfUnknown=*/true);
                const std::string k = !sr.sourceGuid.empty() ? ("guid:" + sr.sourceGuid) : ("path:" + sr.sourcePath);
                if (!seen.insert(k).second)
                    continue;
                resourceKeys.push_back(ResourceKey{k, sr.sourcePath, sr.sourceGuid});
            }
            std::sort(resourceKeys.begin(), resourceKeys.end(), [](const ResourceKey& a, const ResourceKey& b) { return a.key < b.key; });
        }

        // Determine resource ids, reusing the ids of the kept lines.
        FastHashMap<std::string, std::string, StringHash, std::equal_to<>> resourceIdByKey;
        resourceIdByKey.reserve(resourceKeys.size());
        // A load refuses a file in which a new resource has the id of an embed, or of a section of an included file.
        usedIds.insert(keptIds.All.begin(), keptIds.All.end());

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
            resourceIdByKey[rk.key] = it != preservedResourceIdByKey.end() ? it->second : allocId();
        }

        // Emit preserved includes.
        for (const std::string& include : preserved.Includes)
        {
            std::string type;
            SectionAttributes attributes;
            if (ParseSectionHeader(include, type, attributes))
                out.append(preserved.FindCommentsBefore(
                    "include:path", FindAttribute(attributes, "path").value_or(std::string_view{})));
            const std::optional<std::string> movedPath =
                options.backupOf.empty() ? MovedIncludePath(sceneFilePath, include, kept.File) : std::nullopt;
            out.append(movedPath ? "[include path=\"" + *movedPath + "\"]" : include).append(1, '\n');
        }
        if (!preserved.Includes.empty())
            out.append(1, '\n');

        // Emit resources: keep any existing resource lines, then add missing required ones.
        FastHashSet<std::string, StringHash, std::equal_to<>> emittedKeys;
        emittedKeys.reserve(preserved.Resources.size() + resourceKeys.size());
        for (const PreservedSceneText::ResourceSection& resource : preserved.Resources)
        {
            out.append(preserved.FindCommentsBefore("resource", resource.Key));
            if (!resource.LineWithoutId.empty())
            {
                // No reference can name it, so an object that uses the same asset still gets a line with an id.
                out.append(resource.LineWithoutId).append(1, '\n');
                continue;
            }
            AppendResourceLine(out, saveCtx, SceneDoc::Resource{resource.Id, resource.Path, resource.Guid});
            emittedKeys.insert(resource.Key);
        }
        for (const auto& rk : resourceKeys)
        {
            if (emittedKeys.find(rk.key) != emittedKeys.end())
                continue;
            out.append(preserved.FindCommentsBefore("resource", rk.key));
            AppendResourceLine(out, saveCtx, SceneDoc::Resource{resourceIdByKey[rk.key], rk.path, rk.guid});
            emittedKeys.insert(rk.key);
        }
        if (!preserved.Resources.empty() || !resourceKeys.empty())
            out.append(1, '\n');
        // A load refuses the whole file for one resource that it cannot find.
        if (const std::string& path = assetPathTexts.GetPathWithoutIdentity(); !path.empty())
            return RefuseAssetWithoutIdentity(sceneFilePath, path);

        // Emit embeds verbatim: they are not represented in the ECS world. ReadKeptSceneLines gave each header the
        // identity that the world holds, so the next save finds the block of its references, also after a save under
        // another name.
        for (const PreservedSceneText::EmbedSection& embed : preserved.Embeds)
        {
            if (!embed.Id.empty())
                out.append(preserved.FindCommentsBefore("embed", embed.Id));
            out.append(embed.HeaderLine).append(1, '\n').append(embed.Body).append(1, '\n');
        }

        placesToWrite = FindPlacesToWrite(world, NumberEntitiesForSave(world, subscenes, prefabRoots, siblings),
                                          ListSections(entities, excluded, prefabRoots, subscenes));

        // Emit non-instanced entities first (depth-first hierarchy order matching the editor Hierarchy panel).
        if (std::optional<std::string> refusal = AppendEntitySections(world, entities, excluded, tagByEntity, saveCtx,
                                                                      componentSchemas, preserved, sections, out))
            return SceneIOResult{SceneIOError{sceneFilePath, 0, std::move(*refusal)}};

        // Emit prefab instance sections. Each body is what the instance changes in its prefab.
        for (const SavedPrefabInstance& instance : prefabRoots)
        {
            sections.push_back({instance.h, instance.id, instance.parentId, SavedSectionKind::PrefabInstance});
            const std::string rkKey =
                !instance.sourceGuid.empty() ? ("guid:" + instance.sourceGuid) : ("path:" + instance.sourcePath);
            const std::string sourceId = resourceIdByKey.count(rkKey) ? resourceIdByKey[rkKey] : std::string{};

            out.append(preserved.FindCommentsBefore("prefab", instance.id));
            out.append("[prefab id=\"").append(instance.id).append(1, '"');
            AppendHeaderAttribute(out, "source", sourceId);
            AppendHeaderAttribute(out, "parent", instance.parentId);
            out.append("]\n");
            WritePrefabInstanceBody(world, instance, prefabTemplates, saveCtx, componentSchemas, out);
            out.append(1, '\n');
        }

        // Emit subscene instance sections.
        for (const SavedSubscene& sr : subscenes.All)
        {
            sections.push_back({sr.h, sr.id, sr.parentId, SavedSectionKind::Subscene});
            const std::string rkKey = !sr.sourceGuid.empty() ? ("guid:" + sr.sourceGuid) : ("path:" + sr.sourcePath);
            const std::string sourceId = resourceIdByKey.count(rkKey) ? resourceIdByKey[rkKey] : std::string{};

            out.append(preserved.FindCommentsBefore("subscene", sr.id));
            out.append("[subscene id=\"").append(sr.id).append(1, '"');
            AppendHeaderAttribute(out, "source", sourceId);
            AppendHeaderAttribute(out, "parent", sr.parentId);
            out.append("]\n");

            if (sr.hasOffset)
                out.append("offset = ").append(FormatFloat3(sr.ox, sr.oy, sr.oz)).append(1, '\n');
            if (!sr.enabled)
                out.append("enabled = false\n");
            if (const auto place = placesToWrite.find(sr.h); place != placesToWrite.end())
                out.append(kSubscenePlaceKey).append(" = ").append(std::to_string(place->second)).append(1, '\n');
            out.append(1, '\n');
        }
    }
    else
    {
        TakenIds taken(tagByEntity);
        for (auto h : entities)
        {
            if (excluded.count(h) == 0)
                AssignSceneLevelIdIfNeeded(world, h, tagByEntity, taken);
        }
        placesToWrite = FindPlacesToWrite(world, NumberEntitiesForSave(world, subscenes, prefabRoots, siblings),
                                          ListSections(entities, excluded, prefabRoots, subscenes));

        // This form of a file keeps no comments of its sections.
        if (std::optional<std::string> refusal =
                AppendEntitySections(world, entities, excluded, tagByEntity, saveCtx, componentSchemas,
                                     PreservedSceneText{}, sections, out))
            return SceneIOResult{SceneIOError{sceneFilePath, 0, std::move(*refusal)}};
    }

    if (std::optional<std::string> refusal = DescribeRefusedSections(world, sections))
        return SceneIOResult{SceneIOError{sceneFilePath, 0, std::move(*refusal)}};
    // Nobody watches an autosave or a game save, and one that writes no file loses more than the asset of a component.
    if (IsDocumentSave(options))
    {
        if (const std::string& path = assetPathTexts.GetPathWithoutIdentity(); !path.empty())
            return RefuseAssetWithoutIdentity(sceneFilePath, path);
        if (const std::string leftOut = assetPathTexts.DescribePathsLeftOut(); !leftOut.empty())
            Logger::Log::Warning("Scene: '{}' or a prefab in it uses an asset whose path has a quotation mark or a "
                                 "control character. The file names the asset by its GUID alone: {}. Rename the file "
                                 "or the folder.",
                                 PathToNativeUtf8(sceneFilePath), leftOut);
    }
    if (subsceneFaults.LostMoveCount > 0)
    {
        const std::size_t more = subsceneFaults.LostMoveCount - 1;
        Logger::Log::Warning("Scene: this save of '{}' leaves out a move that a scene file cannot hold: {}.{}",
                             PathToNativeUtf8(sceneFilePath), subsceneFaults.LostMove,
                             more > 0 ? " " + FormatCount(more, "more move is left out.", "more moves are left out.")
                                      : std::string());
    }

    for (const std::string& section : preserved.UnknownSections)
        out.append(section).append(1, '\n');

    // The comments of a section that this save does not write go to the end of the file.
    std::string commentsAtEnd;
    const std::string_view hierarchyComments = preserved.FindCommentsBefore("hierarchy_ui", kNoSectionId);
    const std::string_view cameraComments = preserved.FindCommentsBefore("editor_camera", kNoSectionId);
    if (options.hierarchyUi)
    {
        out.append(1, '\n').append(hierarchyComments).append("[hierarchy_ui]\n");
        std::vector<std::string> sorted = options.hierarchyUi->expandedSceneEntityTags;
        std::sort(sorted.begin(), sorted.end());
        out.append("expanded = ").append(FormatQuoted(Join(sorted, ","))).append(1, '\n');
        out.append("selection = ")
            .append(FormatQuoted(Join(options.hierarchyUi->selectionSceneEntityTagsOrdered, ";")))
            .append(1, '\n');
    }
    else
    {
        commentsAtEnd.append(hierarchyComments);
    }

    if (options.editorCamera)
    {
        const SceneEditorCamera& c = *options.editorCamera;
        out.append(1, '\n').append(cameraComments).append("[editor_camera]\n");
        out.append("pos_x = ").append(FormatDouble(c.Position.X)).append(1, '\n');
        out.append("pos_y = ").append(FormatDouble(c.Position.Y)).append(1, '\n');
        out.append("pos_z = ").append(FormatDouble(c.Position.Z)).append(1, '\n');
        out.append(std::format("yaw_deg = {:g}\npitch_deg = {:g}\ndistance = {:g}\n", c.YawDeg, c.PitchDeg, c.Distance));
        out.append(c.Is2D ? "is_2d = true\n" : "is_2d = false\n");
    }
    else
    {
        commentsAtEnd.append(cameraComments);
    }

    commentsAtEnd.append(preserved.CommentsAtEnd);
    if (!commentsAtEnd.empty())
    {
        if (!out.ends_with("\n\n"))
            out.append(1, '\n');
        out.append(commentsAtEnd);
    }

    // The [include] lines of a backup are those of its scene.
    const bool hasLinesOfTheScene = !options.backupOf.empty() && !kept.File.empty();
    QuoteUnknownFileIds(sceneFilePath, hasLinesOfTheScene ? kept.File : sceneFilePath,
                        {.AssetResolver = options.assetResolver, .AssetRootOverride = options.assetRootOverride}, out);

    if (use == SceneTextUse::File)
    {
        if (IsDocumentSave(options))
            WriteTagsBack(world, entities, tagByEntity);
        else
            KeepSavedEntityIds(world, tagByEntity);
    }

    outText = std::move(out);
    return SceneIOResult{std::nullopt, std::move(linesLeftOut)};
}

SceneIOResult MakeSceneFileText(ECS::World& world, const std::filesystem::path& sceneFilePath,
                                const KeptSceneLines& kept, const SceneWriteOptions& options, SceneTextUse use,
                                std::string& outText)
{
    SceneIOResult noMemory = NoMemoryRefusal(sceneFilePath);
    try
    {
        return BuildSceneFileText(world, sceneFilePath, kept, options, use, outText);
    }
    catch (const std::bad_alloc&)
    {
        return noMemory;
    }
}

static std::atomic<SavedSceneFileCheck> s_SavedSceneFileCheck = nullptr;

SavedSceneFileCheck SetSavedSceneFileCheckForTesting(SavedSceneFileCheck check)
{
    return s_SavedSceneFileCheck.exchange(check);
}

// The asset database of the engine. Empty in a program with no engine.
static std::optional<AssetManagerSceneResolver> MakeEngineAssetResolver()
{
    EngineCore& engine = EngineCore::GetInstance();
    AssetManager* assets = engine.TryGetAssetManager();
    if (!assets)
        return std::nullopt;
    return std::optional<AssetManagerSceneResolver>(std::in_place, *assets, engine.GetResolvedAssetRoot(),
                                                    AssetManagerSceneResolver::UnknownFile::AssignGuid);
}

SceneIOResult WriteSceneFile(ECS::World& world,
                             const std::filesystem::path& sceneFilePath,
                             const SceneWriteOptions& requested)
{
    SceneIOResult noMemory = NoMemoryRefusal(sceneFilePath);
    try
    {
        SceneWriteOptions options = requested;
        std::optional<AssetManagerSceneResolver> engineAssets =
            requested.assetResolver ? std::nullopt : MakeEngineAssetResolver();
        if (engineAssets)
            options.assetResolver = &*engineAssets;

        KeptSceneLines inPlace;
        if (!options.keptLines)
            inPlace = ReadKeptSceneLines(sceneFilePath, options.assetResolver).value_or(KeptSceneLines{});
        std::string text;
        SceneIOResult made = MakeSceneFileText(world, sceneFilePath, options.keptLines ? *options.keptLines : inPlace,
                                               options, SceneTextUse::File, text);
        if (!made)
            return made;
        if (std::string reason; !WriteTextFileAtomic(sceneFilePath, text, &reason))
        {
            Logger::Log::Error("Scene: failed to write '{}': {}", PathToNativeUtf8(sceneFilePath), reason);
            // No full stop at the end: the editor puts the text into a sentence.
            return SceneIOResult{SceneIOError{sceneFilePath, 0,
                                              "Failed to write file: " + reason +
                                                  ". Make sure that its folder exists, that the file and the folder "
                                                  "are writable, that no other program holds the file and that the "
                                                  "disk has free space"}};
        }
        // The file has the GUIDs of the assets that the world uses now. A backup leaves the scene's own file as it is.
        if (options.assetResolver && options.backupOf.empty())
            options.assetResolver->ForgetReferencesFoundByPath(sceneFilePath);
        if (const SavedSceneFileCheck check = s_SavedSceneFileCheck)
            check(sceneFilePath, options);
        made.WrittenText = std::move(text);
        return made;
    }
    catch (const std::bad_alloc&)
    {
        return noMemory;
    }
}

bool IsSavedGame(const std::filesystem::path& sceneFilePath)
{
    return !ReadSceneHeaderAttribute(sceneFilePath, "simulation_tick").value_or(std::string{}).empty();
}

} // namespace GameEngine::Scene
