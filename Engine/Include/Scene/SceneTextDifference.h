#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

struct KeptSceneLines;
struct SceneWriteOptions;

/// The first place where a save would write another text than a scene file has.
struct SceneTextDifference
{
    std::string Section;    // the header line of the section, such as [entity id="lamp"]
    std::string LineInFile; // empty when the file has no such line
    std::string LineInSave; // empty when the save writes no such line
    std::string NoSave;     // why a save writes no text at all; the other texts are empty then
};

/// Compares `fileText`, a text of the scene file `sceneFilePath`, with the text that a save of `world` would write there
/// now. Nothing when both hold the same objects. The name in the [scene] header, blank lines and the sections
/// [hierarchy_ui] and [editor_camera] do not count. `kept` has the lines of `fileText` and not those of the file on the
/// disk, which can have another text now, so `options.keptLines` is not read. It writes no file. In `world` it writes only
/// the order values of siblings, as each save does. Main thread.
std::optional<SceneTextDifference> FindUnsavedChange(ECS::World& world, const std::filesystem::path& sceneFilePath,
                                                     std::string_view fileText, const KeptSceneLines& kept,
                                                     const SceneWriteOptions& options);

} // namespace GameEngine::Scene
