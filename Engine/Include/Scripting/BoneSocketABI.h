#pragma once

#include "Scripting/ECSABI.h"
#include "Scripting/ScriptingABI.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Pick up, drop and swap a held item between bone sockets (BoneSocketApi in C#). Main thread only, outside a job. A
// refused call changes nothing, returns GE_Result_InvalidArg (GE_Result_Fail off the main thread) and leaves the fix in
// GE_GetLastScriptError.

// The state of a bone socket (BoneSocketStatus): Attached when it follows its bone.
typedef enum GE_BoneSocketState
{
    GE_BoneSocketState_Pending = 0,
    GE_BoneSocketState_Attached = 1,
    GE_BoneSocketState_NoCharacter = 2,
    GE_BoneSocketState_NoBone = 3,
    GE_BoneSocketState_NoPose = 4
} GE_BoneSocketState;

// Puts `itemId` under the live socket `socketId` at `grip`, cuts its history and sets *outSocketState (or null); the
// item is at the socket when the call returns only when the socket is Attached and a hierarchy pass has composed it;
// otherwise it takes its place from the next resolve pass. bone-sockets.mdx lists the refusals.
GE_API GE_Result GE_CDECL GE_BoneSocket_Hold(GE_Handle worldHandle,
                                             GE_ECS_Entity itemId,
                                             GE_ECS_Entity socketId,
                                             const GE_ECS_Transform* grip,
                                             uint8_t* outSocketState);

// Drops `itemId`: moves it under `newParentId` (0: the scene root) with the world pose of its current Transform and
// cuts its subtree's motion history. Refused for an entity that is not alive, an item with a BoneSocket and a loop.
GE_API GE_Result GE_CDECL GE_BoneSocket_Release(GE_Handle worldHandle, GE_ECS_Entity itemId, GE_ECS_Entity newParentId);

#ifdef __cplusplus
} // extern "C"
#endif
