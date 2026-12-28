#pragma once

#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "AssetCore/AssetReloadInvalidator.h"
#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Events/Event.h"

namespace GameEngine {
class AssetManager;
namespace ECS { class World; }
namespace Editor {
class UndoRedoService;
} // namespace Editor
} // namespace GameEngine

namespace GameEngine::Editor
{

// Generate a unique file path in `dir` by appending numeric suffixes to `baseStem`
// until no conflict is found. `baseStem` and `extensionWithDot` are UTF-8.
// Returns empty path on failure (4096 names are taken, or the folder may not be searched).
std::filesystem::path MakeUniqueFilePath(const std::filesystem::path& dir,
                                         const std::string& baseStem,
                                         const std::string& extensionWithDot);

// Creates an empty file at the path that MakeUniqueFilePath names, and gives that path. A name that another program or window
// takes at the same moment counts as taken. Empty on a failure, with its cause in `error`.
std::filesystem::path CreateUniqueFile(const std::filesystem::path& dir, const std::string& baseStem,
                                       const std::string& extensionWithDot, std::error_code& error);

// The path of `fileName` in `dir`, or of "Stem (1).ext", "Stem (2).ext" and on while that is taken, as a
// paste names a copy. A path in `reserved` counts as taken, so a batch names each file once. Empty when
// 9999 numbers are taken, or when the folder may not be searched.
std::filesystem::path MakeNumberedFilePath(const std::filesystem::path& dir, const std::filesystem::path& fileName,
                                           std::span<const std::filesystem::path> reserved = {});

// Copies the file or the folder `from` to the free path `to`, which the user gets as new assets: each file has the date
// of now, so no cached thumbnail of an older file counts as its picture, and the user can write it. The copy of a link
// is a copy of what it points at. False when the copy fails, also because another program made an item at `to`: the log
// and `reason` (when not null) have the cause, and nothing of the copy stays.
bool CopyAsNewAsset(const std::filesystem::path& from, const std::filesystem::path& to, std::string* reason = nullptr);

struct AssetFileResult
{
    std::filesystem::path path; // Empty on failure.
};

// Create a new asset file as one undo step and register it. Creates parent directories if needed. Does NOT refresh any
// UI. When nothing could be written the path is empty, one error names the file, the folder, the cause and the fix,
// and no step is recorded. A null `undo` records none: a create of several files does that (RecordCreatedFiles).
AssetFileResult CreateAssetFile(const std::filesystem::path& dir,
                                const std::string& baseName,
                                const std::string& extension,
                                const std::function<std::string(const std::string& resolvedStem)>& contentFn,
                                const std::string& undoLabel,
                                UndoRedoService* undo,
                                AssetManager* assets);

// Records the create of `files`, which are written and belong together, as one undo step. Nothing when `undo` is null.
void RecordCreatedFiles(const std::string& undoLabel, std::vector<std::filesystem::path> files, UndoRedoService* undo,
                        AssetManager* assets);

// Makes the folder `baseName` in `dir`, or "<baseName> (2)", "(3)" and on while that name is taken. Records no undo
// step and refreshes no UI. When it cannot, the path is empty and one error that starts with `label` names the folder,
// the cause and the fix.
AssetFileResult CreateFolder(const std::filesystem::path& dir, std::string_view baseName, std::string_view label);

// What the user reads when a create of `what` (the item the user chose, "AI Program") wrote nothing in `folder`:
// the item, the folder by its quoted name, and where the cause is. The error that the create logs holds the cause and fix.
std::string DescribeFailedCreate(std::string_view what, const std::filesystem::path& folder);

// Tells the user that `what` was not created in `folder`: a notice at the top of the Scene View, or the editor's
// one-button notice when no Scene View is on screen. Every create that a user starts reports a failure here, after
// the create logged its cause. Main thread only.
void ReportFailedCreate(std::string_view what, const std::filesystem::path& folder);

// Create a default PBR material file. Encapsulates MaterialDocument + JSON serialization
// so callers don't need <nlohmann/json.hpp> or MaterialAsset.h.
AssetFileResult CreateDefaultMaterialFile(const std::filesystem::path& dir,
                                          const std::string& baseName,
                                          UndoRedoService* undo,
                                          AssetManager* assets);

// Create a default navigation grid asset (.navgrid) with default GridSettings and empty cost/blocked data. When it
// cannot, the path is empty and one error names the file, the folder, the cause and the fix.
AssetFileResult CreateDefaultNavGridFile(const std::filesystem::path& dir,
                                         const std::string& baseName,
                                         UndoRedoService* undo,
                                         AssetManager* assets);

// Export .material files for a model's derived materials.
// Creates files in modelFilePath.parent_path()/Materials/, registers with the asset system,
// and updates MeshRenderer components on the provided entities to use file-backed GUIDs.
void ExportModelMaterials(const std::filesystem::path& modelFilePath,
                          const GUID& modelGuid,
                          const std::vector<ECS::EntityHandle>& entities,
                          ECS::World& world,
                          AssetManager& assets);

// ExportModelMaterials remembers the file of each slot of a model it exported, so that a placement of the model again
// in the session reads none of them. While held, the watch makes it forget a model's files when the model reloads or
// leaves memory (a reimport can give its slots other materials), when the model or one of its files is renamed or
// moved (a new model at the old path can get the model's id), and when one of the files is deleted or leaves memory.
// Destroy it before `assets`.
struct ExportedMaterialsWatch
{
    AssetReloadInvalidator Models;
    AssetReloadInvalidator Materials;
    EventSubscription Renames;
};
[[nodiscard]] ExportedMaterialsWatch WatchExportedMaterials(AssetManager& assets);

} // namespace GameEngine::Editor
