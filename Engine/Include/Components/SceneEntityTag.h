#pragma once

#include "Memory/ProcessLifetimeName.h"

#include <cstddef>
#include <string_view>

namespace GameEngine::Components
{
// Stable per-entity identifier for persistence in human-readable .scene/.prefab files.
// It holds the whole id of an object, of any length: an object of a subscene has the ids of all subscenes above it.
// [DoNotSerialize] — SceneIO manages the tag via the entity `id=` header attribute, not as a reflected field.
// @ge-engine-internal scene loading
struct SceneEntityTag
{
    // The entity's scene identity, not a feature: it has no off state.
    static constexpr bool NotToggleable = true;

    Memory::ProcessLifetimeText value; // [DoNotSerialize] @ge-readonly MakeSceneEntityTag

    [[nodiscard]] std::string_view View() const { return value.View(); }
};

/// A SceneEntityTag that holds `id`. The text of an id stays for the life of the process, once for each id: give the
/// objects of a scene their ids at a load or an edit, and none to what a game makes again and again: a save gives those
/// one in the file. A copy or an added scene can later get the id of an object that is gone, so keep a handle of the
/// object and not its id.
[[nodiscard]] inline SceneEntityTag MakeSceneEntityTag(std::string_view id)
{
    return {Memory::ProcessLifetimeText(id)};
}

/// The first id of the path `id`: "lamp" of "lamp.bulb", and the whole of "lamp". For an object of a subscene and for a
/// part of an instance it is the id that the scene gives to the subscene or to the instance.
[[nodiscard]] inline std::string_view FirstIdOf(std::string_view id)
{
    const std::size_t dot = id.find('.');
    return id.substr(0, dot);
}

/// True when the object with the tag `tag` came with the subscene whose root has the tag `root`: `tag` starts with
/// `root` and a dot. An object of the scene's own under a subscene has a tag of its own.
[[nodiscard]] inline bool IsTagOfSubscene(std::string_view tag, std::string_view root)
{
    return tag.size() > root.size() && tag[root.size()] == '.' && tag.starts_with(root);
}

} // namespace GameEngine::Components
