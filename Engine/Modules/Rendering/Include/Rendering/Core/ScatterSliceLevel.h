#pragma once

#include <cstddef>
#include <cstdint>

namespace GameEngine::Rendering
{

/// The level inputs of one slice of draw_command_scatter.comp: the record at binding 14 of the
/// slice's descriptor set (std430). The field list is Shaders/Includes/scatter_slice_level_fields.glsl,
/// which the shader's block includes too, so both languages read one definition.
struct ScatterSliceLevel
{
#define GE_SLICE_LEVEL_FLOAT(name) float name;
#define GE_SLICE_LEVEL_UINT(name) uint32_t name;
#include "../../../Shaders/Includes/scatter_slice_level_fields.glsl"
#undef GE_SLICE_LEVEL_FLOAT
#undef GE_SLICE_LEVEL_UINT
};

// The std430 offsets of the shader's block. ShaderReflectionDiffTests checks them against the compiled shader.
static_assert(sizeof(ScatterSliceLevel) == 52, "ScatterSliceLevel must be 52 bytes (std430)");
static_assert(offsetof(ScatterSliceLevel, projScaleY) == 0, "projScaleY offset moved");
static_assert(offsetof(ScatterSliceLevel, lodBiasGlobal) == 4, "lodBiasGlobal offset moved");
static_assert(offsetof(ScatterSliceLevel, forceLod) == 8, "forceLod offset moved");
static_assert(offsetof(ScatterSliceLevel, smallCullCoverage) == 12, "smallCullCoverage offset moved");
static_assert(offsetof(ScatterSliceLevel, sseThresholdToCoverage) == 16, "sseThresholdToCoverage offset moved");
static_assert(offsetof(ScatterSliceLevel, sseThresholdToCoverageTight) == 20, "sseThresholdToCoverageTight offset moved");
static_assert(offsetof(ScatterSliceLevel, lodHysteresisBand) == 24, "lodHysteresisBand offset moved");
static_assert(offsetof(ScatterSliceLevel, densityToCoverage) == 28, "densityToCoverage offset moved");
static_assert(offsetof(ScatterSliceLevel, densityToRadius) == 32, "densityToRadius offset moved");
static_assert(offsetof(ScatterSliceLevel, clipWPerDistance) == 36, "clipWPerDistance offset moved");
static_assert(offsetof(ScatterSliceLevel, clipWConstant) == 40, "clipWConstant offset moved");
static_assert(offsetof(ScatterSliceLevel, pixelsToCoverage) == 44, "pixelsToCoverage offset moved");
static_assert(offsetof(ScatterSliceLevel, farTexelWorldSize) == 48, "farTexelWorldSize offset moved");

} // namespace GameEngine::Rendering
