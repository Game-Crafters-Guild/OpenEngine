#pragma once

#include <cstddef>
#include <functional>

namespace GameEngine
{
class EventSubscription;
}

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
/// A line that was kept because its component has no field of that name (a load read it, or a reload took the
/// field away: Scene::MigrateLayoutKeepingValues) applies the same way once the component has the field, on top
/// of the live values of the other fields. A line whose value the field refuses stays as a preserved field, which
/// the save writes back, and logs one warning; a line whose field is still missing stays kept and logs nothing.
/// The kept data of a deleted entity that an undo can bring back stays as it is; a destroy for good drops it, as a
/// clear of the world does. Before the apply, the engine's prefab library rebuilds each resident prefab template whose
/// files have a value that the reload lets it read now (PrefabLibrary::RebuildTemplatesAfterReload), and gives the
/// instances that hold it the new generation. After the apply, as a scene load does, the library holds for `world` the
/// prefabs that the PrefabRef fields of the applied components name.
/// The notices come last, so a listener reads the settled world: SubscribeKeptDataApplied, then
/// SubscribePrefabInstancesChanged for each world whose prefab instances the rebuild changed.
/// Main thread only; idempotent.
/// @return The number of components applied. Applied field lines do not count, and neither does a component that an
/// instance takes with the new generation of its prefab.
std::size_t ResolveKeptComponents(ECS::World& world);

/// Calls `onApplied` on the main thread after ResolveKeptComponents gave an entity of a world a kept component or a
/// kept field line. A call that applies nothing calls nothing. The calls stop when the returned subscription is
/// destroyed.
[[nodiscard]] EventSubscription SubscribeKeptDataApplied(std::function<void(ECS::World&)> onApplied);
} // namespace GameEngine::Scene
