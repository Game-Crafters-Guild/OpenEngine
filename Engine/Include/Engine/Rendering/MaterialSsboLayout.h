#pragma once

#include "Engine/Rendering/Material.h"
#include "Rendering/Materials/MaterialParamsLayout.h"

#include <cstdint>

namespace GameEngine::Engine::Renderer
{

// One MaterialParams SSBO row (set 0, binding 13), the GLSL `MaterialData`: the param block, 8 texture
// indices, 8 x 2 UV rows, the packed sampler uint and the normal-variance index. The param size comes
// from the shared field list (material_params.glsl): a hardcoded size misaligns every texture index.
inline constexpr uint32_t kMaterialParamBytes = GameEngine::kMaterialParamBlockBytes;
inline constexpr uint32_t kTextureIndexBytes = kTextureSlotArraySize * sizeof(uint32_t);
inline constexpr uint32_t kTextureSTBytes = kTextureSlotArraySize * 8 * sizeof(float); // two affine rows per slot
inline constexpr uint32_t kSamplerIndicesOffset = kMaterialParamBytes + kTextureIndexBytes + kTextureSTBytes;
// Not a material slot: the texture service writes it when the normal slot binds, black otherwise.
inline constexpr uint32_t kNormalVarianceIndexOffset = kSamplerIndicesOffset + sizeof(uint32_t);
// std430 rounds the MaterialData array stride up to vec4 alignment, so the two tail
// uints own a full 16-byte block (8 used + 8 pad).
inline constexpr uint32_t kMaterialEntryStride = kSamplerIndicesOffset + 16;
static_assert(kMaterialEntryStride % 16 == 0, "MaterialData std430 array stride must be 16-byte aligned");
static_assert(kNormalVarianceIndexOffset + sizeof(uint32_t) <= kMaterialEntryStride,
              "the normal-variance index must fit in the tail block");

// Writes identity UV transforms for every slot of a zeroed row. TextureST[8] and TextureST2[8] are split
// arrays, not interleaved: identity is row0.x = 1 in the first and row1.y = 1 in the second.
inline void WriteIdentityTextureTransforms(uint8_t* rowPtr)
{
    float* stPtr = reinterpret_cast<float*>(rowPtr + kMaterialParamBytes + kTextureIndexBytes);
    for (uint32_t s = 0; s < kTextureSlotArraySize; ++s)
    {
        stPtr[s * 4 + 0] = 1.0f;                           // TextureST[s].x  (row0)
        stPtr[(kTextureSlotArraySize + s) * 4 + 1] = 1.0f; // TextureST2[s].y (row1)
    }
}

} // namespace GameEngine::Engine::Renderer
