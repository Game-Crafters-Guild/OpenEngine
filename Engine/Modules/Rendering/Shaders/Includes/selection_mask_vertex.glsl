// The mask uses the same UVs as the material before it transforms UV0 for the cutout.
layout(location = 0) in vec3 aPos;
layout(location = 2) in vec2 aUV0;
#define HAS_UV0
#ifdef HAS_UV1
layout(location = 5) in vec2 aUV1;
#endif
#ifdef GE_MASK_ALPHA
layout(location = 0) out vec2 vUV0;
#endif

#include "Includes/tree_wind.glsl"

layout(push_constant) uniform PC
{
    mat4 uVPM;
    vec4 uMaskParams;   // x alpha cutoff, yz UV scale, w skin palette offset
    vec4 uMaskExtra;    // xy UV offset, z time seconds, w instance seed
    vec4 uWindStrength; // xyz local wind, w enabled
    vec4 uWindParams;   // x frequency, y spatial scale, z height, w base Y
} pc;

void main()
{
#ifdef GE_MASK_ALPHA
    vUV0 = aUV0 * pc.uMaskParams.yz + pc.uMaskExtra.xy;
#endif
    vec3 position = TreeWindPosition(aPos, pc.uWindStrength, pc.uWindParams,
                                     pc.uMaskExtra.z, pc.uMaskExtra.w);
    gl_Position = pc.uVPM * vec4(position, 1.0);
}
