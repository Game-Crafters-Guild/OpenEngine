#ifndef GE_VOLUMETRIC_CLOUDS_SUN_SAMPLES_GLSL
#define GE_VOLUMETRIC_CLOUDS_SUN_SAMPLES_GLSL

// Where the march of the volumetric clouds reads the cloud between a point and the sun, and nothing else: the march and
// the compute probe share it.

// Of the layer's thickness: how far toward the sun a cloud shades a point. A low sun shines through the layer for many
// times its thickness, and a few samples spread over all of that way miss the cloud around the point.
const float kCloudSunReach = 1.0;

/// x = how far from the point the sample lies, y = the length of the stretch that it stands for, both in meters along
/// the way to the sun. The stretches grow with the distance, so of several samples the first ones meet the cloud around
/// the point. A single one lies in the middle of the way.
vec2 GE_CloudSunSample(int index, int count, float way, float thickness)
{
    float reach = min(way, thickness * kCloudSunReach);
    vec2 ends = vec2(float(index), float(index + 1)) / float(count);
    ends = ends * ends * reach;
    return vec2(0.5 * (ends.x + ends.y), ends.y - ends.x);
}

#endif // GE_VOLUMETRIC_CLOUDS_SUN_SAMPLES_GLSL
