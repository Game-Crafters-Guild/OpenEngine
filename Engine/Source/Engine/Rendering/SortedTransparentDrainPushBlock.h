// The C++ side of the DrainPC push-constant block in sorted_transparent_drain.comp.

#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"

#include <cstddef>
#include <cstdint>

namespace GameEngine::Engine::Renderer
{

// Same member order and offsets as the shader block. The size is a multiple of
// the block's 16-byte vec3 alignment, so every backend reads all of it.
struct SortedTransparentDrainPC
{
    Mathematics::Vector3 CameraPos;
    uint32_t LiveCount;
    Mathematics::Vector3 CameraForward;
    uint32_t RunCount;
    Mathematics::Vector3Int OriginSector;
    uint32_t Pad0;
};
static_assert(sizeof(SortedTransparentDrainPC) == 48, "must match the drain shader's push-constant block");
static_assert(offsetof(SortedTransparentDrainPC, CameraForward) == 16, "DrainPC.uCameraForward offset drift");
static_assert(offsetof(SortedTransparentDrainPC, OriginSector) == 32, "DrainPC.uOriginSector offset drift");

} // namespace GameEngine::Engine::Renderer
