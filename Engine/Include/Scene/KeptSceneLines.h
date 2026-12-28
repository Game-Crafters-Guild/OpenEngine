#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

class ISceneAssetResolver;

/// The lines of a scene or prefab file that the world does not hold and that a save writes again: the comments, the
/// [include], [resource] and [embed] sections, and each section of a type that the engine does not know, for example of
/// a newer engine or of another tool.
struct KeptSceneLines
{
    /// The file that the lines come from. The path of an [include] line is relative to it.
    std::filesystem::path File;
    /// The lines in the order of the file. A comment stands above the section header that it belongs to.
    std::string Text;
};

/// The kept lines of `file`, or nullopt when it cannot be read, does not start with a [scene] or [prefab] header, or has
/// a section header without its ']', which no load reads.
/// With a `resolver`, an [embed] section without an identity gets the one that a load of the file gives it. That
/// identity depends on the asset at the path, so read the lines while the file is there.
std::optional<KeptSceneLines> ReadKeptSceneLines(const std::filesystem::path& file, ISceneAssetResolver* resolver);

/// Why `target` cannot become the file of the open scene, in words for the user, or an empty text when it can:
/// - The scene reads `target` when it opens: as an include, as a subscene, or through one of its prefabs or subscenes.
///   The save would replace what is in it, and the new file would use itself.
/// - From the folder of `target`, the path of an include has a character that no line can hold.
/// The prefabs and subscenes are those of `world` now, so one that was placed after the load counts too. The includes
/// are those of `kept`.
std::string DescribeSaveAsRefusal(ECS::World& world, const KeptSceneLines& kept, const std::filesystem::path& target,
                                  ISceneAssetResolver* resolver);

} // namespace GameEngine::Scene
