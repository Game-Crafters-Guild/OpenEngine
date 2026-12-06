#pragma once

#include <cstddef>
#include <cstdint>

// C++ mirror of the per-view ViewParams UBO (std140, 464 B, set 0 binding 7).
// The field list lives in Shaders/Includes/view_params_fields.glsl and is shared
// verbatim with the canonical GLSL block (view_params.glsl) and every truncated
// prefix the packaged Forward+/post-FX shaders declare, so the layout is defined
// exactly once. Both CPU producers — the per-view upload (ViewParamsUploadNode)
// and the RenderServices identity fallback — build this struct.

namespace GameEngine::Rendering
{

struct ViewParamsUBO
{
#define GE_VP_MAT4(name) float name[16];
#define GE_VP_VEC4(name) float name[4];
#include "../../../Shaders/Includes/view_params_fields.glsl"
#undef GE_VP_MAT4
#undef GE_VP_VEC4
};

// std140 layout lock. The field list is a GPU ABI shared verbatim with the GLSL
// block; pinning size + every interior offset turns an accidental
// reorder/insert — which would silently desync the shader's std140 reads — into
// a compile error here. The packaged shaders' prefixes are additionally checked
// against these offsets by ShaderReflectionDiffTests.
static_assert(sizeof(ViewParamsUBO) == 464, "ViewParamsUBO must be 464 bytes (std140)");
static_assert(offsetof(ViewParamsUBO, ge_invProj) == 0, "ge_invProj offset moved");
static_assert(offsetof(ViewParamsUBO, ge_viewRel) == 64, "ge_viewRel offset moved");
static_assert(offsetof(ViewParamsUBO, ge_depthTerms) == 128, "ge_depthTerms offset moved");
static_assert(offsetof(ViewParamsUBO, ge_viewRanges) == 144, "ge_viewRanges offset moved");
static_assert(offsetof(ViewParamsUBO, ge_cameraPosRel) == 160, "ge_cameraPosRel offset moved");
static_assert(offsetof(ViewParamsUBO, ge_screenSize) == 176, "ge_screenSize offset moved");
static_assert(offsetof(ViewParamsUBO, ge_proj) == 192, "ge_proj offset moved");
static_assert(offsetof(ViewParamsUBO, ge_mipBiasParams) == 256, "ge_mipBiasParams offset moved");
static_assert(offsetof(ViewParamsUBO, ge_invViewRel) == 272, "ge_invViewRel offset moved");
static_assert(offsetof(ViewParamsUBO, ge_prevViewProjRel) == 336, "ge_prevViewProjRel offset moved");
static_assert(offsetof(ViewParamsUBO, ge_taaJitter) == 400, "ge_taaJitter offset moved");
static_assert(offsetof(ViewParamsUBO, ge_exposureParams) == 416, "ge_exposureParams offset moved");
static_assert(offsetof(ViewParamsUBO, ge_renderOrigin) == 432, "ge_renderOrigin offset moved");
static_assert(offsetof(ViewParamsUBO, ge_skyLight) == 448, "ge_skyLight offset moved");

} // namespace GameEngine::Rendering
