#pragma once

#include <filesystem>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{

// Where one scene save writes its payload files: the saved scene's zones folder. A payload file in the zones folder of
// another scene of the document (the open scene in a Save As, or a scene it was saved from) moves there as a new file.
// A payload file outside those folders (a shared height layer, an included scene's file) stays in place.
class ScenePayloadRoot
{
public:
    // A save of `savedScenePath`, by a document whose scene file before the save is `openScenePath` (none for an
    // untitled scene, the same path for a Save or an autosave) and that was saved from the scenes whose zones folders
    // are `formerZonesFolders` (ScenePayloadMoves::FormerZonesFolders).
    ScenePayloadRoot(const std::filesystem::path& savedScenePath,
                     const std::optional<std::filesystem::path>& openScenePath,
                     std::span<const std::filesystem::path> formerZonesFolders);

    // The save does not write `files`: another program changed them, and the strokes for them stay unsaved.
    void Leave(std::vector<std::filesystem::path> files) { m_FilesToLeave = std::move(files); }
    bool Leaves(const std::filesystem::path& currentFile) const;

    const std::filesystem::path& SavedScenePath() const { return m_SavedScenePath; }

    // The file that the save writes for a payload whose file is `currentFile`. A payload with no file yet (empty
    // `currentFile`) gets `newFileName` in the saved scene's zones folder; a payload that Moves gets a new file name
    // there, so the save never writes a file that it did not make.
    std::filesystem::path FileFor(const std::filesystem::path& currentFile,
                                  const std::filesystem::path& newFileName) const;

    // True when `currentFile` is in the zones folder of another scene that the document holds (the constructor). Only a
    // payload of the open scene moves: a save writes no reference of a subscene's entity (Scene::IsEntityOfSubscene).
    bool Moves(const std::filesystem::path& currentFile) const;

    // True when `currentFile` is in the saved scene's zones folder, the folder where a save of this scene writes its
    // own payload files.
    bool IsInZonesFolder(const std::filesystem::path& currentFile) const;

    // True when `currentFile` is a file of a package that the saved scene does not own: it is not in the scene's zones
    // folder. Each project that has the package shows that file, so a save gives unsaved strokes a new file.
    bool BelongsToPackage(const std::filesystem::path& currentFile) const;

private:
    std::filesystem::path m_SavedScenePath;
    std::filesystem::path m_ZonesFolder;
    std::vector<std::filesystem::path> m_MovedFolders; // the zones folders whose payload files move
    std::vector<std::filesystem::path> m_FilesToLeave;
};

} // namespace GameEngine::Editor
