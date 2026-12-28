#include "Assets/Packages/PackagePublish.h"

#include "AssetCore/FoldedPathIndex.h"
#include "AssetCore/PathNormalization.h"
#include "AssetCore/SubassetDeriveKeys.h"
#include "AssetDatabase/AssetStore_TextJsonl.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetSourceAlias.h"
#include "Assets/Packages/PackageManifest.h"
#include "Assets/Packages/PackageResolver.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <optional>
#include <system_error>
#include <unordered_set>

namespace GameEngine
{

namespace
{

// Store paths have the names of the disk; remap keys come from tooling and can
// have other letters. Match both through the registry's cross-platform key fold
// so the same logical path always pairs up.
std::string RemapMatchKey(std::string_view path)
{
    return AssetPaths::NormalizeForRegistryKey(
        AssetDatabase::AssetStore_TextJsonl::NormalizeCanonicalPath(std::string(path)));
}

// The first names of a list, for one sentence.
std::string FirstNames(std::vector<std::string> names)
{
    constexpr size_t kMaxNames = 3;
    std::sort(names.begin(), names.end());
    const size_t more = names.size() - std::min(names.size(), kMaxNames);
    names.resize(names.size() - more);
    return Join(names, ", ") + (more > 0 ? std::format(" and {} more", more) : std::string());
}

using FoldedPaths = std::unordered_map<std::string, std::filesystem::path>;

// Whether the folder has the file of a row. The manifest of a package can have its paths in small letters, so on a disk
// that tells letters apart the folder is read once into `foldedPaths`, at the first path that finds no file.
bool IsFileIn(const std::filesystem::path& folder, const std::string& recordPath,
              std::optional<FoldedPaths>& foldedPaths)
{
    std::error_code ec;
    const std::optional<std::filesystem::path> path = PathFromUtf8IfValid(recordPath);
    if (!path)
        return false;
    if (std::filesystem::is_regular_file(folder / *path, ec))
        return true;
    if (!FileSystem::IsCaseSensitive())
        return false;
    if (!foldedPaths)
        foldedPaths = AssetPaths::BuildFoldedPathIndex(folder);
    return foldedPaths->contains(ToLowerAscii(PathToUtf8(*path)));
}

// A package of the engine whose source tree this editor was built from. Its mount reads a copy beside the editor, and
// its table is the manifest in the source tree (MakeEnginePackageMount).
bool IsEnginePackageWithSource(const AssetSourceDesc& source)
{
    return source.IsImmutable && !source.IsReadOnly && source.StoreIsSharedAcrossProcesses;
}

// Why the package cannot be published from its present mount; empty when it can.
std::string DescribeUnfitMount(const AssetRegistry& registry, std::string_view alias,
                               const std::optional<AssetSourceDesc>& source)
{
    // A project with a manifest in its assets folder opens as an exported game, which nobody can edit.
    if (source && IsReservedPackageAlias(source->Alias))
        return std::format("'{}' is not a package. Give the name in the package.json of a package.", alias);
    if (!source)
        return std::format("package '{}' is not mounted. Enable it in the Package Manager, and open the project again.",
                           alias);
    if ((source->IsImmutable || source->IsReadOnly) && !IsEnginePackageWithSource(*source))
        return std::format("package '{}' is read-only here. The authors of a package from git publish it, in a project "
                           "that has the folder of the package. A package of the engine is published by an editor that "
                           "was built from the engine's source on this computer.",
                           alias);
    if (registry.IsStartupScanRunning(alias))
        return std::format("the editor still reads the files of package '{}'. Publish it when the scan has ended.",
                           alias);
    return {};
}

bool IsWriteProtected(const std::filesystem::path& file)
{
    std::error_code ec;
    const std::filesystem::file_status status = std::filesystem::status(file, ec);
    return std::filesystem::exists(status) &&
           (status.permissions() & std::filesystem::perms::owner_write) == std::filesystem::perms::none;
}

// A copy of a package has the GUIDs of the first one, and a project with both finds one of the two files only.
void RefuseSharedGuids(const AssetRegistry& registry, const AssetSourceDesc& package,
                       const std::unordered_map<GUID, std::string>& publishedPaths, PackagePublishResult& result)
{
    for (const AssetSourceDesc& source : registry.GetRegisteredSources())
    {
        if (source.Alias == package.Alias)
            continue;
        std::vector<std::string> shared;
        std::optional<FoldedPaths> foldedPaths;
        (void)registry.VisitSourceStoreRecords(source.Alias,
                                               [&](const AssetDatabase::AssetRecord& rec)
                                               {
                                                   const auto it = publishedPaths.find(rec.guid);
                                                   if (it != publishedPaths.end() && !rec.missing &&
                                                       IsFileIn(source.Root, rec.path, foldedPaths))
                                                       shared.push_back(it->second);
                                               });
        if (!shared.empty())
            result.Errors.push_back(std::format(
                "files of package '{}' have the GUIDs of files in '{}': {}. One of the two is a copy. Remove it from "
                "the project, or give the files of a copied package GUIDs of their own: close the project, delete "
                "'AssetDatabase.assetdb', '.Cache' and 'Assets/.assetmanifest' in the folder of the copy, and open the "
                "project again. The files of the copy then have the default import settings. A scene, prefab or "
                "material in the copy still uses the files of the first package, so assign the files of the copy "
                "there.",
                package.Alias, source.Alias, FirstNames(std::move(shared))));
    }
}

void Compare(const AssetDatabase::IAssetStore& current, const AssetDatabase::IAssetStore& next,
             PackagePublishChanges& changes)
{
    for (const AssetDatabase::AssetRecord& rec : next.EnumerateAssets())
    {
        AssetDatabase::AssetRecord before{};
        if (!current.TryGetAsset(rec.guid, before))
        {
            changes.Added.push_back(rec.path);
            continue;
        }
        if (before.path != rec.path)
            changes.Renamed.push_back({before.path, rec.path});
        before.path = rec.path;
        if (!(before == rec))
            changes.WithOtherSettings.push_back(rec.path);
    }
    for (const AssetDatabase::AssetRecord& rec : current.EnumerateAssets())
    {
        if (AssetDatabase::AssetRecord after{}; !next.TryGetAsset(rec.guid, after))
            changes.Removed.push_back(rec.path);
    }
    std::ranges::sort(changes.Added);
    std::ranges::sort(changes.Removed);
    std::ranges::sort(changes.Renamed, {}, &PackagePublishChanges::RenamedAsset::From);
    std::ranges::sort(changes.WithOtherSettings);
    const std::vector<AssetDatabase::RedirectRecord> redirects = next.EnumerateRedirects();
    changes.HasOtherRedirects =
        !changes.IsFirstManifest &&
        (redirects.size() != current.EnumerateRedirects().size() ||
         std::ranges::any_of(redirects, [&current](const AssetDatabase::RedirectRecord& redirect)
                             { return current.ResolveRedirect(redirect.from) != redirect.to; }));
}

// The manifest that the users of the package have now. For a package of the engine these are the rows of its table: it
// writes each import setting there by itself, and the file can be one save behind.
void ReadCurrentManifest(const AssetRegistry& registry, const AssetSourceDesc& source,
                         AssetDatabase::IAssetStore& current, PackagePublishResult& result)
{
    if (IsEnginePackageWithSource(source))
    {
        (void)registry.VisitSourceStoreRecords(source.Alias, [&current](const AssetDatabase::AssetRecord& rec)
                                               { (void)current.UpsertAsset(rec); });
        return;
    }
    std::error_code ec;
    result.Changes.IsFirstManifest = !std::filesystem::exists(result.ManifestPath, ec);
    if (std::string error; !result.Changes.IsFirstManifest && !current.LoadFromFile(result.ManifestPath, &error))
        result.Errors.push_back(std::format("cannot read '{}': {}. Take the file from version control, or delete it, "
                                            "and publish again.",
                                            PathToUtf8(result.ManifestPath), error));
    // What another author published since then has GUIDs that the table of this mount does not know.
    else if (!result.Changes.IsFirstManifest && !registry.HasPublishedPaths(source.Alias, current))
        result.Errors.push_back(std::format("'{}' has changed since the project opened, for example by a pull. Open "
                                            "the project again, then publish.",
                                            PathToUtf8(result.ManifestPath)));
}

// No scan reads the source tree of an engine package, so a new file there gets its row here: the GUID that a scan gives
// a file of a package, and the type. A file that was renamed keeps the GUID of its first path, so a new file at that
// path gets the next free one.
void AddNewFiles(const AssetRegistry& registry, const AssetSourceDesc& source, const std::vector<std::string>& files,
                 AssetDatabase::IAssetStore& manifest, PackagePublishResult& result)
{
    const std::filesystem::path folder = result.ManifestPath.parent_path();
    for (const std::string& file : files)
    {
        AssetDatabase::AssetRecord record{};
        record.guid = AssetRegistry::DeriveGuidForSourcePath(source.Alias, file);
        for (AssetDatabase::AssetRecord other{}; manifest.TryGetAsset(record.guid, other);)
            record.guid = GUID::Derive(record.guid, file);
        record.path = file;
        record.type = registry.ClassifyAssetType(folder / PathFromUtf8(file));
        (void)manifest.UpsertAsset(record);
        ++result.EntryCount;
    }
    if (!files.empty())
        result.Warnings.push_back(std::format("the editor uses a copy of package '{}'. Build the editor again to get "
                                              "the new files in it.",
                                              source.Alias));
}

// What uses a file that was renamed before the first publish, or a part of it, can have one of several GUIDs. The
// redirects in the table of the package do not reach a project that gets the package from git.
void AddRedirects(const AssetRegistry& registry, std::string_view packageAlias, AssetDatabase::IAssetStore& manifest)
{
    std::unordered_set<GUID> published;
    // The file of a rename in this session keeps its GUID until the project closes, and a scene is saved with the one
    // that the new path derives.
    std::unordered_map<GUID, GUID> publishedBySaved;
    const auto add = [&](const GUID& guid, const GUID& saved)
    {
        published.insert(guid);
        if (saved != guid)
            publishedBySaved.emplace(saved, guid);
    };
    for (const AssetDatabase::AssetRecord& rec : manifest.EnumerateAssets())
    {
        const GUID saved = registry.ResolveGuid(rec.guid);
        add(rec.guid, saved);
        const auto keys = rec.kv.find(kSubassetDeriveKeysKvKey);
        if (keys == rec.kv.end())
            continue;
        for (const String& key : SplitSubassetDeriveKeys(keys->second))
            add(GUID::Derive(rec.guid, key), GUID::Derive(saved, key));
    }
    for (const auto& [saved, guid] : publishedBySaved)
        (void)manifest.AddRedirect(saved, guid);
    for (const AssetDatabase::RedirectRecord& redirect : registry.ListSourceRedirects(packageAlias))
    {
        GUID guid = registry.ResolveGuid(redirect.from);
        if (const auto it = publishedBySaved.find(guid); it != publishedBySaved.end())
            guid = it->second;
        if (published.contains(guid) && !published.contains(redirect.from))
            (void)manifest.AddRedirect(redirect.from, guid);
    }
}

struct PublishDraft
{
    AssetDatabase::AssetStore_TextJsonl Manifest{nullptr}; // Written and never loaded, so no parse pool.
    std::string PackageVersion;
};

// The number that the author gave the package, also after the project opened: the next start compares it with the one
// in the table.
void ReadPackageVersion(const AssetSourceDesc& source, PublishDraft& draft, PackagePublishResult& result)
{
    PackageManifest package;
    std::string error;
    if (TryLoadPackageManifest(source.AuthoritativeDbFile.parent_path() / "package.json", package, error))
        draft.PackageVersion = package.Version.ToString();
    else
        result.Errors.push_back(error + ". Repair the file, and publish again.");
}

// Fills `draft` with what to publish. Success is true when nothing stops the publish.
PackagePublishResult BuildManifest(const AssetRegistry& registry, std::string_view packageAlias,
                                   const PackagePublishRemap& extractionRemap, PublishDraft& draft)
{
    AssetDatabase::AssetStore_TextJsonl& manifest = draft.Manifest;
    PackagePublishResult result;
    std::optional<AssetSourceDesc> source;
    const std::string registeredAlias = AssetPathSyntax::NormalizeAssetSourceAlias(packageAlias);
    for (const AssetSourceDesc& desc : registry.GetRegisteredSources())
    {
        if (desc.Alias == registeredAlias)
        {
            source = desc;
            break;
        }
    }
    if (std::string unfit = DescribeUnfitMount(registry, packageAlias, source); !unfit.empty())
    {
        result.Errors.push_back(std::move(unfit));
        return result;
    }
    const bool isEnginePackage = IsEnginePackageWithSource(*source);
    result.ManifestPath = isEnginePackage ? source->AuthoritativeDbFile : source->Root / ".assetmanifest";
    const std::filesystem::path folder = result.ManifestPath.parent_path();
    // The manifest can come from version control after the package mounted.
    if (AssetDatabase::AssetStore_TextJsonl::IsFileOfNewerVersion(result.ManifestPath))
    {
        result.Errors.push_back(AssetDatabase::AssetStore_TextJsonl::DescribeNewerVersion(result.ManifestPath));
        return result;
    }
    if (IsWriteProtected(result.ManifestPath))
        result.Errors.push_back(std::format("'{}' is write-protected. Check it out in version control, or remove the "
                                            "protection, and publish again.",
                                            PathToUtf8(result.ManifestPath)));
    if (!isEnginePackage)
        ReadPackageVersion(*source, draft, result);
    std::vector<std::string> unread = registry.FindFilesWithoutRecord(packageAlias, folder);
    if (!unread.empty() && !isEnginePackage)
        result.Errors.push_back(std::format("package '{}' has files that the editor has not read, so they have no GUID "
                                            "yet: {}. Open the project again, then publish.",
                                            packageAlias, FirstNames(std::move(unread))));

    // Fold the remap keys once for case-robust matching.
    std::unordered_map<std::string, const PackagePublishRemapEntry*> remapByKey;
    remapByKey.reserve(extractionRemap.size());
    for (const auto& [rel, entry] : extractionRemap)
        remapByKey.emplace(RemapMatchKey(rel), &entry);
    std::unordered_map<std::string, size_t> remapHits; // matched fold-keys → count

    // Snapshot the package's current identity from its authoritative store.
    //
    // Disk is the authority for what is in the package, not the journal flag:
    // under derived identity the journal carries identity only and a vanished
    // file's tombstone rests in the per-machine cache (§5-A residence
    // contract), so `missing` reads false for a ghost and the record would sail
    // into the manifest. The manifest is git-committed and mounts as STORED
    // identity, where nothing revisits the question — so the existence check
    // belongs here, at the one step that decides what the contract says. The
    // journal flag stays in the predicate because for a stored mount it is that
    // mount's own answer, and a record it calls a tombstone is not publishable
    // identity even if a file has since reappeared at the path unregistered.
    std::unordered_map<GUID, std::string> emittedPathByGuid; // collision detection
    std::optional<FoldedPaths> foldedPaths;
    bool visited = registry.VisitSourceStoreRecords(
        packageAlias,
        [&](const AssetDatabase::AssetRecord& rec)
        {
            if (rec.guid.IsNull() || rec.path.empty() || rec.missing)
                return;

            if (!IsFileIn(folder, rec.path, foldedPaths))
            {
                ++result.VanishedCount;
                result.Warnings.push_back("'" + rec.path + "' has a record but no file in package '" +
                                          std::string(packageAlias) + "'; not published");
                return;
            }

            AssetDatabase::AssetRecord out = rec;
            // In a package without a manifest, a start that skips an unchanged file leaves its row under the GUID from
            // before a rename. The editor uses a copy of a package of the engine, so it has no file of `folder`.
            const GUID registered =
                isEnginePackage ? GUID::Null() : registry.FindRegisteredGuid(folder / PathFromUtf8(rec.path));
            if (!registered.IsNull())
                out.guid = registered;
            // The manifest gives the file the path that it has now.
            out.kv.erase(AssetRegistry::kRenamedFromKvKey);
            const std::string matchKey = RemapMatchKey(rec.path);
            if (auto it = remapByKey.find(matchKey); it != remapByKey.end())
            {
                const GUID original = AssetRegistry::DeriveGuidForSourcePath(
                    it->second->OriginalAlias, it->second->OriginalRelPath);
                if (original.IsNull())
                {
                    result.Errors.push_back("remap for '" + rec.path + "' has invalid original identity '" +
                                            it->second->OriginalAlias + "/" + it->second->OriginalRelPath + "'");
                    return;
                }
                out.guid = original;
                ++remapHits[matchKey];
                ++result.RemappedCount;
            }

            if (auto [pos, inserted] = emittedPathByGuid.emplace(out.guid, out.path); !inserted)
            {
                result.Errors.push_back("GUID collision: '" + out.path + "' and '" + pos->second +
                                        "' both publish as " + out.guid.ToString());
                return;
            }

            (void)manifest.UpsertAsset(out, nullptr);
            ++result.EntryCount;
        });
    if (!visited)
    {
        result.Errors.push_back("package '" + std::string(packageAlias) +
                                "' has no authoritative store to publish from");
    }

    // Remap keys that matched nothing are almost certainly extraction-tooling
    // typos — surface them loudly instead of silently publishing wrong identity.
    for (const auto& [rel, entry] : extractionRemap)
    {
        if (!remapHits.contains(RemapMatchKey(rel)))
        {
            result.Warnings.push_back("remap entry '" + rel + "' matched no asset in package '" +
                                      std::string(packageAlias) + "'");
        }
    }
    if (isEnginePackage)
        AddNewFiles(registry, *source, unread, manifest, result);
    else
        AddRedirects(registry, packageAlias, manifest);
    RefuseSharedGuids(registry, *source, emittedPathByGuid, result);
    AssetDatabase::AssetStore_TextJsonl current(nullptr);
    ReadCurrentManifest(registry, *source, current, result);
    if (result.Errors.empty())
        Compare(current, manifest, result.Changes);
    result.Success = result.Errors.empty();
    return result;
}

} // namespace

std::string PackagePublishChanges::Describe() const
{
    std::vector<std::string> parts;
    if (IsFirstManifest)
        parts.push_back("the first manifest");
    const auto add = [&parts](const std::vector<std::string>& paths, std::string_view change)
    {
        if (!paths.empty())
            parts.push_back(std::format("{} {} ({})", FormatCount(paths.size(), "asset", "assets"), change,
                                        FirstNames(paths)));
    };
    std::vector<std::string> renames;
    for (const RenamedAsset& asset : Renamed)
        renames.push_back(asset.From + " to " + asset.To);
    add(Added, "added");
    add(Removed, "removed");
    add(renames, "renamed");
    add(WithOtherSettings, "with other import settings");
    if (HasOtherRedirects)
        parts.push_back("other redirects of renamed assets");
    return parts.empty() ? "no changes" : Join(parts, ", ");
}

PackagePublishResult PreviewPackagePublish(const AssetRegistry& registry, std::string_view packageAlias,
                                           const PackagePublishRemap& extractionRemap)
{
    PublishDraft draft;
    return BuildManifest(registry, packageAlias, extractionRemap, draft);
}

PackagePublishResult PublishPackageAssetManifest(AssetRegistry& registry,
                                                 std::string_view packageAlias,
                                                 const PackagePublishRemap& extractionRemap)
{
    PublishDraft draft;
    PackagePublishResult result = BuildManifest(registry, packageAlias, extractionRemap, draft);
    for (const std::string& warning : result.Warnings)
        Logger::Log::Warning("PackagePublish: {}", warning);

    // A deterministic, GUID-sorted full rewrite. Same state in → same bytes
    // out, which is what makes republishing idempotent.
    std::string err;
    if (result.Success && !registry.SavePublishedManifest(packageAlias, draft.Manifest, result.ManifestPath,
                                                          draft.PackageVersion, &err))
    {
        result.Success = false;
        result.Errors.push_back("failed to write '" + PathToUtf8(result.ManifestPath) + "': " + err);
    }
    if (!result.Success)
    {
        for (const std::string& error : result.Errors)
            Logger::Log::Error("PackagePublish: nothing was written: {}", error);
        return result;
    }

    Logger::Log::Info("PackagePublish: published '{}' with {}: {}", PathToUtf8(result.ManifestPath),
                      FormatCount(result.EntryCount, "asset", "assets"), result.Changes.Describe());
    return result;
}

} // namespace GameEngine
