// The WindField overlay buffer. A center is its offset from the origin of the blade
// frame that the terrain extraction passes, so a center and a blade position share one frame.
// GE_SHARED_GRASS_WIND_VOLUMES_BEGIN
struct GrassWindVolume
{
    vec4 CenterShape;
    vec4 AxisXExtent;
    vec4 AxisYExtent;
    vec4 AxisZExtent;
    vec4 VelocityWeight;
    vec4 Gust;
    vec4 Mode;
};

struct GrassResolvedWind
{
    vec3 velocity;
    vec3 instant;
};

float grassVolumeWeight(GrassWindVolume v, vec3 position)
{
    if (v.CenterShape.w == -1.0f) return v.VelocityWeight.w;
    if (v.CenterShape.w == -2.0f || v.VelocityWeight.w <= 0.0f) return 0.0f;
    vec3 delta = position - vec3(v.CenterShape.x, v.CenterShape.y, v.CenterShape.z);
    float x = dot(delta, vec3(v.AxisXExtent.x, v.AxisXExtent.y, v.AxisXExtent.z));
    float y = dot(delta, vec3(v.AxisYExtent.x, v.AxisYExtent.y, v.AxisYExtent.z));
    float z = dot(delta, vec3(v.AxisZExtent.x, v.AxisZExtent.y, v.AxisZExtent.z));
    float hx = max(v.AxisXExtent.w, 0.001f);
    float hy = max(v.AxisYExtent.w, 0.001f);
    float hz = max(v.AxisZExtent.w, 0.001f);
    float dist;
    if (v.CenterShape.w == 1.0f)
    {
        vec3 a = vec3(x / hx, y / hy, z / hz);
        vec3 b = vec3(x / (hx * hx), y / (hy * hy), z / (hz * hz));
        float k1 = sqrt(dot(a, a)), k2 = sqrt(dot(b, b));
        dist = max(0.0f, k1 > 0.0f && k2 > 0.0f ? k1 * (k1 - 1.0f) / k2 : 0.0f);
    }
    else if (v.CenterShape.w == 2.0f || v.CenterShape.w == 3.0f)
    {
        float radius = max(hx, hz);
        float core = max(0.0f, hy - (v.CenterShape.w == 2.0f ? radius : 0.0f));
        float qy = max(abs(y) - core, 0.0f);
        float q = sqrt(x * x + z * z);
        if (v.CenterShape.w == 2.0f)
            dist = max(0.0f, sqrt(q * q + qy * qy) - radius);
        else
        {
            float dx = max(q - radius, 0.0f);
            dist = sqrt(dx * dx + qy * qy);
        }
    }
    else
    {
        vec3 d = vec3(max(abs(x) - hx, 0.0f), max(abs(y) - hy, 0.0f), max(abs(z) - hz, 0.0f));
        dist = sqrt(dot(d, d));
    }
    if (dist <= 0.0f) return v.VelocityWeight.w;
    if (v.Gust.w <= 0.0f || dist >= v.Gust.w) return 0.0f;
    float t = 1.0f - dist / v.Gust.w;
    return v.VelocityWeight.w * t * t * (3.0f - 2.0f * t);
}

// A zero-speed additive volume shelters the point just like an override.
float grassVolumeKeep(GrassWindVolume v, float w)
{
    bool calm = v.VelocityWeight.x == 0.0f && v.VelocityWeight.y == 0.0f && v.VelocityWeight.z == 0.0f;
    return v.Mode.x == 1.0f || calm ? 1.0f - w : 1.0f;
}

GrassResolvedWind grassBlendVolume(GrassResolvedWind wind, GrassWindVolume v, float w, float pulse, float response)
{
    vec3 target = vec3(v.VelocityWeight.x, v.VelocityWeight.y, v.VelocityWeight.z);
    float keep = grassVolumeKeep(v, w);
    target = target * response;
    wind.velocity = wind.velocity * keep + target * w;
    wind.instant = wind.instant * keep + target * (w * (1.0f + pulse));
    return wind;
}
// GE_SHARED_GRASS_WIND_VOLUMES_END

// The includer defines the set and the bindings (terrain_grass_wind.comp): this frame's volumes, and the volumes
// of the view's previous rendered frame, which the previous lean reads.
layout(std430, set = GRASS_WIND_VOLUMES_SET, binding = GRASS_WIND_VOLUMES_BINDING) readonly buffer GrassWindVolumes
{
    GrassWindVolume grassWindVolumes[];
};

layout(std430, set = GRASS_WIND_VOLUMES_SET, binding = GRASS_PREVIOUS_WIND_VOLUMES_BINDING) readonly buffer
    GrassPreviousWindVolumes
{
    GrassWindVolume grassPreviousWindVolumes[];
};

// GE_SHARED_GRASS_WIND_APPLY_BEGIN
// The terrain strength controls how grass bends in global wind. A local draft
// has its own speed, even in a still field. Packing a global as a profile changes neither.
const float kVegetationReferenceSpeed = 8.0f;
float grassWindResponse(float strength, bool globalVolume)
{
    return (globalVolume ? max(strength, 0.0f) : 1.0f) / kVegetationReferenceSpeed;
}
// GE_SHARED_GRASS_WIND_APPLY_END
