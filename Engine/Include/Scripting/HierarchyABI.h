#pragma once

#include "Scripting/ScriptingABI.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The parent of an entity and the cut of its motion history (HierarchyApi in C#). Main thread only, outside a job. A
// refused call changes nothing, returns GE_Result_InvalidArg (GE_Result_Fail off the main thread) and leaves the fix in
// GE_GetLastScriptError.

// Moves `entity` under `parent` (0: the scene root). keepWorldPose nonzero keeps the world pose of the last hierarchy
// pass; zero keeps the local Transform. Refused for an entity or a parent that is not alive, a parent under the entity
// and a parent whose chain is deeper than the hierarchy's depth limit.
GE_API GE_Result GE_CDECL GE_Hierarchy_SetParent(GE_Handle worldHandle,
                                                 GE_ECS_Entity entityId,
                                                 GE_ECS_Entity parentId,
                                                 int32_t keepWorldPose);

// Marks `rootId` and its subtree as moved by a jump: the next frame draws them at their new place with no motion, and
// an emitter under them spawns at its new place only. Call it in the step or the frame of a teleport or a cut. Refused
// for an entity that is not alive.
GE_API GE_Result GE_CDECL GE_Hierarchy_CutTransformHistory(GE_Handle worldHandle, GE_ECS_Entity rootId);

#ifdef __cplusplus
} // extern "C"
#endif
