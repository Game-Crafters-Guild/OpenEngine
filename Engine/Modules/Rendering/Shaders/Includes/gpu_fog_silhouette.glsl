// The radial silhouette of a procedural fog or particle quad (gpu_fog_shape.glsl), apart from its noise: the
// falloff of the radial mask, the quad axes that one pixel covers whole, and the falloff's mean along those axes.
#ifndef GE_GPU_FOG_SILHOUETTE_GLSL
#define GE_GPU_FOG_SILHOUETTE_GLSL

// The silhouette of a radial mask value (1 at the quad's centre, 0 on its inscribed circle): the mask to the
// material's power, softened over its edge softness.
float GPUFogSilhouetteFalloff(float radial, float power, float softness)
{
    radial = pow(radial, max(power, 0.001));
    float edgeSoftness = clamp(softness, 0.0, 1.0);
    if (edgeSoftness > 0.0)
        radial = smoothstep(0.0, edgeSoftness, radial);
    return radial;
}

// The UV change per pixel at which a pixel covers the whole quad along that axis: the vertex stage draws a sprite
// thinner than a pixel one pixel wide (GE_ParticleHeldSize).
const float kParticleHeldUvPerPixel = 0.99;

// The quad axes (u, v) that one pixel covers whole, from the UV's change per pixel along screen x and y.
bvec2 ParticleHeldAxes(vec2 uvPerPixelX, vec2 uvPerPixelY)
{
    vec2 uvPerPixel = vec2(length(vec2(uvPerPixelX.x, uvPerPixelY.x)), length(vec2(uvPerPixelX.y, uvPerPixelY.y)));
    return greaterThanEqual(uvPerPixel, vec2(kParticleHeldUvPerPixel));
}

const int GE_GPU_FOG_HELD_SILHOUETTE_TAPS = 16;
const float GE_GPU_FOG_HALF_PI = 1.5707963;

// The silhouette that a pixel covering the whole quad along an axis shows (`held` true on that axis): the
// falloff's mean along each held axis, at the centred UV `centered` (-1 to 1) along the other. The pixel then
// shows the same share of the sprite at every sub-pixel offset. Call it only with at least one axis held.
float GPUFogHeldSilhouette(vec2 centered, bvec2 held, float power, float softness)
{
    float sum = 0.0;
    if (all(held))
    {
        // The mean over the quad [-1, 1] x [-1, 1] of a radial falloff: pi / 2 times the integral over
        // [0, 1] of falloff(1 - r) r dr.
        for (int i = 0; i < GE_GPU_FOG_HELD_SILHOUETTE_TAPS; ++i)
        {
            float r = (float(i) + 0.5) / float(GE_GPU_FOG_HELD_SILHOUETTE_TAPS);
            sum += GPUFogSilhouetteFalloff(1.0 - r, power, softness) * r;
        }
        return GE_GPU_FOG_HALF_PI * sum / float(GE_GPU_FOG_HELD_SILHOUETTE_TAPS);
    }
    // The mean along one axis, at the other axis's coordinate: the integral over [0, 1], by symmetry.
    float across = held.x ? centered.y : centered.x;
    for (int i = 0; i < GE_GPU_FOG_HELD_SILHOUETTE_TAPS; ++i)
    {
        float t = (float(i) + 0.5) / float(GE_GPU_FOG_HELD_SILHOUETTE_TAPS);
        sum += GPUFogSilhouetteFalloff(clamp(1.0 - length(vec2(t, across)), 0.0, 1.0), power, softness);
    }
    return sum / float(GE_GPU_FOG_HELD_SILHOUETTE_TAPS);
}

#endif // GE_GPU_FOG_SILHOUETTE_GLSL
