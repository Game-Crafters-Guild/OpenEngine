#ifndef GE_EYE_FACING_BASIS_GLSL
#define GE_EYE_FACING_BASIS_GLSL

// The basis of a quad that turns to face an eye point: a particle that faces the camera position and
// a far form's card. Left-handed, as the engine's view.

// `v` at unit length, or `fallback` when `v` has no length.
vec3 GE_SafeUnit(vec3 v, vec3 fallback)
{
    float length2 = dot(v, v);
    return length2 > 1e-10 ? v * inversesqrt(length2) : fallback;
}

// Columns: right, up and toward the eye. `toEye` points from the quad's center toward the eye.
// `camera` holds the drawing camera's right, up and toward-the-viewer axes in the same frame; the
// quad keeps the camera's up where it can and takes the camera's axes where `toEye` gives none.
mat3 GE_EyeFacingBasis(vec3 toEye, mat3 camera)
{
    vec3 towardEye = GE_SafeUnit(toEye, camera[2]);
    vec3 right = GE_SafeUnit(cross(towardEye, camera[1]), camera[0]);
    vec3 up = GE_SafeUnit(cross(right, towardEye), camera[1]);
    return mat3(right, up, towardEye);
}

#endif // GE_EYE_FACING_BASIS_GLSL
