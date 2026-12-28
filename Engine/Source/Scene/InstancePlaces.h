#pragma once

// Tells the parts of a prefab instance from the objects that a person put under it, by the rule of a save. Private to
// the scene IO sources.

#include "Scene/PrefabLibrary.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

// The place of an entity in a prefab instance above it.
struct InstancePlace
{
    std::size_t Instance = 0; // of the instances that StartAt was called for
    std::string Address;      // the address that the entity has there, empty for the root
    // The prefab has this part under the part that the parent is. False for an entity with the identity of a part that
    // is away from its place.
    bool IsPart = true;
};

// Finds the places in the instances of one subtree, parents before children.
class InstancePlaces
{
public:
    explicit InstancePlaces(const ECS::World& world);

    // The place of `root`, where an instance of `prefab` starts that is no part of another one. `prefab` is null when
    // it is not loaded. The identity is then all that is known.
    InstancePlace StartAt(ECS::EntityHandle root, const PrefabTemplate* prefab);

    // The place of a child of the entity at `parent`, by the child's scene identity. No value when the child is an
    // object of its own there. A '.' in an identity does not tell a part: an object of another instance, of an added
    // scene or of a subscene has one too. Each address goes to one entity.
    std::optional<InstancePlace> PlaceUnder(const InstancePlace& parent, std::string_view identity);

private:
    struct Instance
    {
        std::string Id;
        const PrefabTemplate* Prefab = nullptr;
        FastHashSet<std::string_view, StringHash, std::equal_to<>> Addresses; // of the prefab
        FastHashSet<std::string, StringHash, std::equal_to<>> Taken;
    };

    const ECS::World& m_World;
    std::vector<Instance> m_Instances;
};

} // namespace GameEngine::Scene
