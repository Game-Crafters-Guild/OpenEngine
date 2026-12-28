#ifndef GE_VOLUMETRIC_CLOUDS_DETAIL_NOISE_GLSL
#define GE_VOLUMETRIC_CLOUDS_DETAIL_NOISE_GLSL

// The detail (erosion) noise of the volumetric clouds, and nothing else: the bake of its volume, the clouds' density and
// the compute probe share it.

#include "volumetric_clouds_worley.glsl"

const int kDetailNoiseResolution = 32;
// The mean of a channel of the baked volume: what a reader takes that leaves the volume unread.
const float kDetailNoiseMean = 0.5;

const ivec3 kDetailNoiseCells[3] = ivec3[3](
    ivec3(5, 10, 15),
    ivec3(10, 20, 30),
    ivec3(15, 30, 45));

/// The three channels at a texel of the volume, before the normalize pass stretches each to [0,1].
vec3 VcDetailNoise(ivec3 texel)
{
    vec3 samplePos = vec3(texel) / float(kDetailNoiseResolution);
    vec3 noise;
    for (int channel = 0; channel < 3; ++channel)
    {
        ivec3 cells = kDetailNoiseCells[channel];
        noise[channel] = VcLayeredWorley(samplePos, cells.x, cells.y, cells.z, 100.0 + float(channel) * 71.0);
    }
    return noise;
}

#endif // GE_VOLUMETRIC_CLOUDS_DETAIL_NOISE_GLSL
