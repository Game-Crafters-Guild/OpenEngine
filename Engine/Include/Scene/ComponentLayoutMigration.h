#pragma once

#include <span>

namespace GameEngine::ECS
{
class World;
struct ComponentLayoutChange;
struct StoredComponent;
} // namespace GameEngine::ECS

namespace GameEngine::Scene
{
/// Gives every live world the layout of `change` (World::MigrateComponentLayoutAcrossWorlds) and keeps, for the open
/// scene `world`, the values that the new layout has no place for: those of a field that is gone, or that has another
/// type, size or letter case. Each stays as the line that a save writes for it (`World::GetUnresolvedComponents`), so
/// the scene then holds what its file holds when it is saved before the reload and opened after it:
/// - Scene::ResolveKeptComponents sets the value again once the component has the field, read in its new type.
/// - A save writes the line back while the field is away.
/// A member of a prefab instance keeps only the values that override its prefab, each with an override record, so an
/// override that equals the default stays one. The other values come back from the prefab.
/// Call it after the new field table is registered. A change that only adds or moves fields keeps nothing.
/// Main thread only.
/// @return True when a world had the component.
bool MigrateLayoutKeepingValues(ECS::World& world, const ECS::ComponentLayoutChange& change);

/// The same for values that a restore (an undo step, Stop) gives back: `stored` are the components that the restore
/// wrote to `world`. A stored value whose field is gone since its capture, or has another type or size, takes the place
/// of the line that the world keeps for the field. A line that is the text of the same value stays, also when no load
/// could read it. A member of a prefab instance keeps a value that is not equal to the one that its prefab had before
/// the reload. A component whose scene schema is written by hand keeps nothing, and the log names its fields.
/// A field that is there with another type or size gets its default, or the value of the prefab, as at a reload.
/// Call it after the bytes and the captured lines are back (ECS::RestoreKeptLine), with
/// ECS::StoredRestoreLog::KeepsValuesInScene set in the log of the restore. Main thread only.
/// @return True when a component has such a field: call Scene::ResolveKeptComponents then, which gives the field the
/// value of its line.
bool KeepStoredValues(ECS::World& world, std::span<const ECS::StoredComponent> stored);
} // namespace GameEngine::Scene
