#pragma once

#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"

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
// Returns empty path on failure (4096 attempts exhausted).
std::filesystem::path MakeUniqueFilePath(const std::filesystem::path& dir,
                                         const std::string& baseStem,
                                         const std::string& extensionWithDot);

// The path of `fileName` in `dir`, or of "Stem (1).ext", "Stem (2).ext" and on while that is taken, as a
// paste names a copy. A path in `reserved` counts as taken, so a batch names each file once. Empty when
// 9999 numbers are taken.
std::filesystem::path MakeNumberedFilePath(const std::filesystem::path& dir, const std::filesystem::path& fileName,
                                           std::span<const std::filesystem::path> reserved = {});

struct AssetFileResult
{
    std::filesystem::path path; // Empty on failure.
};

// Create a new asset file as one undo step and register it. Creates parent directories if needed. Does NOT refresh any
// UI. When nothing could be written the path is empty, one error names the file, the folder, the cause and the fix,
// and no step is recorded.
AssetFileResult CreateAssetFile(const std::filesystem::path& dir,
                                const std::string& baseName,
                                const std::string& extension,
                                const std::function<std::string(const std::string& resolvedStem)>& contentFn,
                                const std::string& undoLabel,
                                UndoRedoService* undo,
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

/// Permute on-disk .material files so physical slot i receives the content that was at slot
/// `displayOrderTopToBottom[i]` before the operation. `displayOrderTopToBottom` is the inspector
/// list order (top = index 0); it must be a permutation of 0..matCount-1. All slots must have
/// file-backed materials. Reloads affected materials and clears the material compiler cache.
bool ApplyModelMaterialSlotDisplayOrderToFiles(const std::filesystem::path& modelFilePath,
                                               const GUID& modelGuid,
                                               const std::vector<uint32_t>& displayOrderTopToBottom,
                                               AssetManager& assets);

} // namespace GameEngine::Editor
