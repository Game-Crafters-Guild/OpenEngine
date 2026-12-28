#pragma once

#include "ECS/Entity.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/ProcessLifetimeName.h"

namespace GameEngine::Components
{

// The parent that the scene file gives an object of the scene, when that parent is an object of a subscene, or a part
// of an instance whose prefab did not load, and was not there at the load. The load switches the object off and puts it
// under the nearest object above that is there, with the Transform of the file, which is relative to the lost parent.
// While the object is as the load left it (Scene::FindLostParent), a save writes the parent, the Transform and the
// switch of the file again.
//
// It is a component, and no kept line of ECS::UnresolvedComponentStore, because a parent is no line of a component, and
// a component goes with its object through Play, an undo, a duplicate and a copy into another world. No save writes it
// as a component.
// @ge-no-add  written by the scene loader, not user-addable in the editor
// [DoNotSerialize] a save writes the parent in the header of the object's section
// @ge-engine-internal scene loading
struct SceneLostParent
{
    static constexpr bool NotToggleable = true;

    ECS::EntityHandle Above{}; // the object that the load put it under
    // From Above to the lost parent, with dots, as the file has it.
    Memory::ProcessLifetimeText Path; // [DoNotSerialize] @ge-readonly LinkToParent
    // The Transform of the file, or the default one of an object that has none.
    Mathematics::WorldPosition Position{};
    Mathematics::Matrix3x3 Basis{};
    bool IsOffInFile = false; // the object's own switch in the file
};

} // namespace GameEngine::Components
