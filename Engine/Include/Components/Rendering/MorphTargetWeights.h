#pragma once

#include "Types/Types.h"

#include <type_traits>

namespace GameEngine
{
namespace Components
{

// @ge-no-add  data helper, not user-addable in the editor
struct MorphTargetWeights
{
    static constexpr uint32 kMaxWeights = 64u;

    uint32 weightCount = 0;
    // MorphTargetSystem compares these in each frame with the weights of the mesh that it made, so a write of a weight
    // needs no other mark.
    float weights[kMaxWeights] = {};

    // MorphTargetSystem writes the fields below. An undo and the end of Play can put old values back, so the system
    // tests each of them before it uses it.
    uint32 sourceMeshId = 0;           // @ge-hidden
    uint64 sourceMeshGpuHandleId = 0;  // @ge-hidden
    uint64 runtimeMeshGpuHandleId = 0; // @ge-hidden

    uint8 sourceModelGuid[16] = {0};  // @ge-hidden
    uint8 runtimeModelGuid[16] = {0}; // @ge-hidden
};

static_assert(std::is_trivially_copyable_v<MorphTargetWeights>, "MorphTargetWeights must be trivially copyable for ECS");
static_assert(std::is_standard_layout_v<MorphTargetWeights>, "MorphTargetWeights must be standard layout for ECS");

} // namespace Components
} // namespace GameEngine
