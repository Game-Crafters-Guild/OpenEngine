#pragma once

#include "ECS/ECS.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{
/// The run of the editor and the world that a copy is from, as texts to compare. In another editor the number of an
/// entity or of a mesh names something else, and in another scene of this editor the number of an entity does.
struct ClipboardOrigin
{
    std::string Session;
    std::string World;

    static ClipboardOrigin Of(const ECS::World& world);
};

/// Takes out of `values`, the bytes of a copied component `typeId`, what is not in `world`, and returns the name of
/// each field that loses its copied value. A field with one link to an entity gets the link that `entity` has now, and
/// a link in a list is empty. The mesh of a model from another editor loses its handle, and the bind finds it again. A
/// mesh without a model, which an object made, is left out of each other scene too, and the result names it.
std::vector<std::string> LeaveOutWhatIsNotHere(const ECS::World& world, ECS::EntityHandle entity,
                                               ECS::ComponentTypeId typeId, const ClipboardOrigin& origin,
                                               std::span<std::uint8_t> values);

} // namespace GameEngine::Editor
