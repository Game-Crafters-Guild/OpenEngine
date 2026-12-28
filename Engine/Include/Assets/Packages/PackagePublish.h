#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace GameEngine
{

class AssetRegistry;

// Original identity to publish for a package file that was moved from another
// source (the extraction flow). The manifest entry for the package path gets
// GUID = AssetRegistry::DeriveGuidForSourcePath(OriginalAlias, OriginalRelPath)
// — the GUID the file had under its pre-extraction mount — instead of the
// package's own current GUID, so existing scene references keep resolving.
struct PackagePublishRemapEntry
{
    std::string OriginalAlias;   // e.g. "project"
    std::string OriginalRelPath; // e.g. "textures/eztree/leaf.png"
};

// Keyed by the canonical package-relative path of the file's NEW location
// (forward slashes; matched case-insensitively against the package store).
using PackagePublishRemap = std::unordered_map<std::string, PackagePublishRemapEntry>;

// What the people who use a package get with a new manifest, against the manifest that is on the disk. Each path is
// relative to the assets folder of the package, and each list is sorted.
struct PackagePublishChanges
{
    struct RenamedAsset
    {
        std::string From;
        std::string To;
    };

    bool IsFirstManifest = false; // no manifest is on the disk, so Added has each asset
    std::vector<std::string> Added;
    std::vector<std::string> Removed; // what uses one of these loses it
    std::vector<RenamedAsset> Renamed;
    std::vector<std::string> WithOtherSettings; // the type or an import setting is another one
    // A GUID from before a rename leads to another asset, or it leads to one for the first time or not any more.
    bool HasOtherRedirects = false;

    bool IsEmpty() const
    {
        return !IsFirstManifest && Added.empty() && Removed.empty() && Renamed.empty() && WithOtherSettings.empty() &&
               !HasOtherRedirects;
    }

    // All changes in one line, with the first names of each list. "no changes" when there are none.
    std::string Describe() const;
};

struct PackagePublishResult
{
    bool Success = false;
    size_t EntryCount = 0;    // records written to the manifest
    size_t RemappedCount = 0; // records whose GUID came from the remap
    size_t VanishedCount = 0; // records dropped because their file is not on disk
    std::filesystem::path ManifestPath;
    PackagePublishChanges Changes;
    std::vector<std::string> Errors;   // each says why nothing is written, and what to do
    std::vector<std::string> Warnings; // e.g. remap keys that matched no package asset
};

// What PublishPackageAssetManifest would do now, with the same errors and warnings. Writes nothing and logs nothing.
PackagePublishResult PreviewPackagePublish(const AssetRegistry& registry, std::string_view packageAlias,
                                           const PackagePublishRemap& extractionRemap = {});

// Publish (or republish) `<packageAssetsRoot>/.assetmanifest` for a MOUNTED
// MUTABLE package: snapshots the package's current identity ({guid, path,
// type, kv} per asset, vanished files excluded) from its authoritative store
// and writes it as a stored-identity manifest — the same AssetStore_TextJsonl
// schema the build pipeline stages and MakePackageMount consumes.
//
// - GUIDs are emitted VERBATIM (current identity), except paths named in
//   `extractionRemap`, which emit their pre-extraction derived GUID instead.
//   A republish of an already-published package needs no remap: the mount
//   merged the manifest GUIDs into the working store, so "current" identity
//   already IS the published identity.
// - Idempotent: same package state → byte-identical manifest (deterministic
//   GUID-sorted snapshot rewrite).
// - Loud on collision: two package files emitting the same GUID (e.g. a bad
//   remap), or a file of another mounted source with the GUID of a package
//   file (e.g. a copy of the package), fails the publish with no file written.
// - Refused while a file of the package has no record, because the people who
//   use the package would get another GUID for it.
// - The redirects of the published files go into the manifest, as in the
//   manifest of an exported game: a file that was renamed before the first
//   publish had several GUIDs, and what uses the file can have each of them.
// - A record whose file is not on disk is dropped with a warning, never
//   published: the manifest is a committed identity contract that ships to
//   other machines, and nothing downstream re-checks it (the mount-time merge
//   trusts every entry), so publish is the only place a dangling entry can be
//   caught.
// - Refused while the package's startup scan runs (WaitForStartupScan).
// - Refused when the manifest on the disk gives other paths than the one that
//   the mount read: the GUIDs of another author's publish are not in the table.
// - From the first publish on the package takes its GUIDs from the manifest, as
//   after the next start, so a rename in the same session keeps the GUID. The
//   table names the manifest and the version in the present package.json, so
//   the next start does not take the author's own publish for an update.
//
// The target package must be mounted and mutable (not IsImmutable/IsReadOnly):
// shipped and git-cache mounts are published artifacts, not publish sources.
// A package of the engine is the exception, in an editor that was built from
// the engine's source: its manifest there is the table of its mount, and the
// publish gives each new file of the source tree a row and takes the row of
// each file that is gone.
PackagePublishResult PublishPackageAssetManifest(AssetRegistry& registry,
                                                 std::string_view packageAlias,
                                                 const PackagePublishRemap& extractionRemap = {});

} // namespace GameEngine
