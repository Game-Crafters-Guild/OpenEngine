#pragma once

#include "Memory/ProcessLifetimeName.h"

namespace GameEngine::Components
{

// The root of a prefab instance whose prefab did not load: the file is not there, or it or a prefab in it has a fault.
// The instance has no parts then. Its root stands at its place, so that a person sees it and the objects under it stay.
// ECS::UnresolvedComponentStore keeps the lines of the instance, and a save writes them again with what a person
// changed on the root (Scene/LostPrefab.h). The parts are back when the scene opens with the repaired prefab.
//
// The root has no PrefabInstance: a reader of that one expects the parts, and would take each for a part that the
// instance removes. No save writes this component.
// @ge-no-add  written by the scene loader, not user-addable in the editor
// [DoNotSerialize] a save writes the [prefab] section of the instance
// @ge-engine-internal scene loading
struct SceneLostPrefab
{
    static constexpr bool NotToggleable = true;

    // The file and the GUID of the prefab, as the [resource] line of the scene has them. One of them can be empty.
    Memory::ProcessLifetimeText SourcePath; // [DoNotSerialize] @ge-readonly
    Memory::ProcessLifetimeText SourceGuid; // [DoNotSerialize] @ge-readonly
    Memory::ProcessLifetimeText Reason;     // [DoNotSerialize] @ge-readonly why the prefab did not load
};

} // namespace GameEngine::Components
