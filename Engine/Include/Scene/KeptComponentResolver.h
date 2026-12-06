#pragma once

#include <cstddef>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{
/// Applies the scene components a load kept aside because no registered type had their name
/// (`World::GetUnresolvedComponents`), for every entry whose type is registered now: a C# or C++
/// module that loaded after the scene did. Each entry applies as a scene load applies a component
/// block, with the asset resolver and roots of a runtime scene load, and then leaves the store, so the
/// next save writes it through the reflected path. An entry whose type is still unknown, or whose
/// component cannot be created, stays kept for a later load.
/// A line that the load kept because its component had no field of that name applies the same way
/// once the component has the field (a module reload added it), on top of the live values of the
/// other fields. A line whose value the field refuses stays as a preserved field, which the save
/// writes back, and logs one warning; a line whose field is still missing stays kept and logs nothing.
/// Kept components of destroyed entities are dropped. Then, as a scene load does, the engine's prefab library
/// holds for `world` the prefabs that the PrefabRef fields of the applied components name, and
/// rebuilds each resident prefab template that kept a component whose type is registered now.
/// Main thread only; idempotent.
/// @return The number of components applied; applied field lines do not count.
std::size_t ResolveKeptComponents(ECS::World& world);
} // namespace GameEngine::Scene
