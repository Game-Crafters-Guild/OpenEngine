// The world position of the view's render origin, the origin of vPosRel, the LightBuffer and the local-light
// shadow matrices. It is a whole sector times a power of two, so it is exact in fp32; in sector (0,0,0) it is zero.
// GE_ViewOrigin needs ge_renderOrigin (view_params.glsl) in scope.

#ifndef GE_VIEW_ORIGIN_GLSL
#define GE_VIEW_ORIGIN_GLSL

// The world position of a view's render origin, in meters, from its ge_renderOrigin field.
vec3 GE_ViewOriginOf(vec4 renderOrigin)
{
    return renderOrigin.xyz * renderOrigin.w;
}

// The world position of the view's render origin, in meters. A macro, so that a pass whose ViewParams block has
// an instance name can include this file and call GE_ViewOriginOf with its own field.
#define GE_ViewOrigin() GE_ViewOriginOf(ge_renderOrigin)

#endif // GE_VIEW_ORIGIN_GLSL
