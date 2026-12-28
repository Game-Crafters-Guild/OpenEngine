// Resolve the blade's resting lean, bend and flutter from the shared gust samples.
// The includer supplies TerrainParamsEntry, WindParams, the volume buffer and wind_gust.glsl.
#ifndef GRASS_WIND_GLSL
#define GRASS_WIND_GLSL

// The authored direction deflected across the wind by the cross noise. `flow` moves the noise with time;
// with vec2(0) the deflection changes with position only.
vec2 windDeflectedDir(vec2 dir, vec2 p, float gustScale, vec2 flow, float seed)
{
    float cross = WindSimplexNoise2D(p * gustScale * 1.7 - flow * 0.85 + vec2(-31.0, 23.0)
                         + WindGustSeedOffset(seed));
    vec2 crossDir = vec2(-dir.y, dir.x);
    return normalize(dir + crossDir * (cross * 0.55));
}

// In still air keep the meadow's static lean. Only the site changes this pose.
// The same pose applies as the horizontal speed of a global profile approaches zero.
vec2 restingLeanDir(vec2 site)
{
    const float kRestAngle = -2.5;
    const float kRestGustScale = 0.05;
    const float kRestSeed = 3.0;
    return windDeflectedDir(vec2(cos(kRestAngle), sin(kRestAngle)), site, kRestGustScale, vec2(0.0), kRestSeed);
}

#include "TerrainGrass/grass_blade_wind.glsl"

// Read each height knot directly from the uniform buffer. The ground knot precedes
// a layer at zero, so a layer at exactly the sample height wins.
vec3 GrassVelocityAtHeight(uint endpoint, float height)
{
    vec4 low = WindParams.Scene[endpoint].Profile[0];
    uint count = WindParams.Scene[endpoint].LayerCount;
    for (uint i = 1u; i <= count; ++i)
    {
        vec4 high = WindParams.Scene[endpoint].Profile[i];
        if (height < high.z)
            return height <= low.z ? low.xwy : mix(low.xwy, high.xwy, (height - low.z) / (high.z - low.z));
        low = high;
    }
    return low.xwy;
}

// Overlay globals store four extra knots in the unused shape fields. Bracket the
// requested height with those knots and the ground without building a local array.
void GrassBracketLayer(vec3 layer, float height, inout vec4 low, inout vec4 high)
{
    if (layer.z <= height)
    {
        if (low.z > height || layer.z >= low.z)
            low = vec4(layer, 0.0);
    }
    else if (high.z <= height || layer.z < high.z)
        high = vec4(layer, 0.0);
}

vec3 GrassOverlayAtHeight(GrassWindVolume v, float height)
{
    vec4 low = vec4(v.VelocityWeight.xz, 0.0, v.VelocityWeight.y);
    vec4 high = low;
    if (v.Gust.w >= 1.0) GrassBracketLayer(v.AxisXExtent.xyz, height, low, high);
    if (v.Gust.w >= 2.0) GrassBracketLayer(v.AxisYExtent.xyz, height, low, high);
    if (v.Gust.w >= 3.0) GrassBracketLayer(v.AxisZExtent.xyz, height, low, high);
    if (v.Gust.w >= 4.0) GrassBracketLayer(v.CenterShape.xyz, height, low, high);
    if (low.z > height) return high.xwy;
    if (high.z <= height) return low.xwy;
    return mix(low.xwy, high.xwy, (height - low.z) / (high.z - low.z));
}

// WindFrame::AxesAt includes vertical flow and the fade toward either pole.
vec3 GrassWorldVelocity(vec3 local, vec3 up)
{
    vec3 east = cross(up, vec3(0.0, 1.0, 0.0));
    return east * local.x + cross(east, up) * local.z + up * local.y;
}

// Keep the air velocity used by gameplay separate from the blade's response.
// Reuse the detail octave of the moving gust for flutter.
vec2 GrassWeatherResponse(float sway, float flutterAmount, float flutterSpeed, vec2 site, float timeSeconds,
                          vec2 velocity, vec2 travel, float scale, float seed, float gustiness,
                          out float pulse, out vec2 resting, out float restWeight)
{
    pulse = 0.0;
    resting = vec2(0.0);
    float speed = length(velocity);
    // Fade just the resting pose out of calm. Air speed and gusts are unchanged.
    const float kFullRestHeadingSpeed = 0.5; // m/s
    restWeight = smoothstep(0.0, kFullRestHeadingSpeed, speed);
    if (speed <= 0.0)
        return vec2(0.0);
    vec2 dir = velocity / speed;
    resting = windDeflectedDir(dir, site, scale, vec2(0.0), seed);
    if (sway <= 0.0)
        return vec2(0.0);

    // Crosswind turns the moving bend even when the blade has no flutter.
    float strength = speed * grassWindResponse(sway, true);
    vec2 moving = windDeflectedDir(dir, site, scale, travel, seed);
    float flutter = 0.0;
    if (gustiness > 0.0 || flutterAmount > 0.0)
    {
        vec2 gust = WindGustStrengthAndDetail(site * scale, travel, seed);
        pulse = WindGustFactor(gust.x, gustiness) - 1.0;
        if (flutterAmount > 0.0)
        {
            float phase = WindSimplexNoise2D(site * 0.37 + WindGustSeedOffset(seed)
                                           + timeSeconds * max(0.0, flutterSpeed));
            flutter = flutterAmount * min(strength, 1.0) * (gust.y + phase * 0.35);
        }
    }
    return (moving - dir) * (strength * (1.0 + pulse) * 0.45 * kWindGustMean) + moving * flutter;
}

vec2 GrassWindEndpoint(TerrainParamsEntry tp, vec3 root, float timeSeconds, bool previous,
                       out float gust, out float gate, out vec2 restDir)
{
    uint endpoint = previous ? 1u : 0u;
    float scale = WindParams.Scene[endpoint].GustScale;
    bool hasScene = scale > 0.0;
    bool hasVolumes = (WindParams.VolumeMask & (previous ? 2u : 1u)) != 0u;
    if (!hasScene && !hasVolumes)
    {
        restDir = restingLeanDir(root.xz);
        gust = 0.0;
        gate = 0.0;
        return restDir * tp.GrassWindRestingLean;
    }

    vec4 planet = WindParams.Scene[endpoint].Planet;
    vec3 up = vec3(0.0);
    float height = root.y;
    if (planet.w >= 0.0)
    {
        vec3 offset = root - planet.xyz;
        float radius = length(offset);
        height = radius - planet.w;
        if (radius > 0.0)
            up = offset / radius;
    }
    GrassResolvedWind wind = GrassResolvedWind(vec3(0.0), vec3(0.0));
    vec2 flutter = vec2(0.0);
    if (hasScene)
    {
        vec3 velocity = GrassVelocityAtHeight(endpoint, height);
        if (planet.w >= 0.0)
            velocity = GrassWorldVelocity(velocity, up);
        float pulse;
        float restWeight;
        flutter = GrassWeatherResponse(tp.GrassWindStrength, tp.GrassWindFlutterAmount, tp.GrassWindFlutterSpeed,
            root.xz, timeSeconds, velocity.xz, WindParams.Scene[endpoint].Travel, scale, WindParams.Scene[endpoint].Seed,
            WindParams.Scene[endpoint].Gustiness, pulse, restDir, restWeight);
        if (restWeight < 1.0)
            restDir = mix(restingLeanDir(root.xz), restDir, restWeight);
        wind.velocity = velocity * grassWindResponse(tp.GrassWindStrength, true);
        wind.instant = wind.velocity * (1.0 + pulse);
    }
    else
        restDir = restingLeanDir(root.xz);

    if (hasVolumes)
    {
        int count = previous ? grassPreviousWindVolumes.length() : grassWindVolumes.length();
        for (int i = 0; i < count; ++i)
        {
            GrassWindVolume v = previous ? grassPreviousWindVolumes[i] : grassWindVolumes[i];
            float w = grassVolumeWeight(v, root);
            if (w <= 0.0)
                continue;
            bool globalVolume = v.CenterShape.w == -1.0;
            float pulse = 0.0;
            vec2 response = vec2(0.0);
            if (globalVolume)
            {
                vec3 velocity = GrassOverlayAtHeight(v, height);
                if (planet.w >= 0.0)
                    velocity = GrassWorldVelocity(velocity, up);
                v.VelocityWeight.xyz = velocity;
                vec2 resting;
                float restWeight;
                response = GrassWeatherResponse(tp.GrassWindStrength, tp.GrassWindFlutterAmount,
                    tp.GrassWindFlutterSpeed, root.xz, timeSeconds, velocity.xz, v.Mode.yz,
                    1.0 / v.Gust.z, v.Mode.w, v.Gust.x, pulse, resting, restWeight);
                if (v.Mode.x == 1.0)
                {
                    if (restWeight < 1.0)
                        resting = mix(restingLeanDir(root.xz), resting, restWeight);
                    restDir = mix(restDir, resting, w);
                }
            }
            else if (v.Gust.x > 0.0 && dot(v.VelocityWeight.xz, v.VelocityWeight.xz) > 0.0)
            {
                float strength = WindGustStrength(root.xz / max(v.Gust.z, 0.001), v.Mode.yz, v.Mode.w);
                pulse = WindGustFactor(strength, v.Gust.x) - 1.0;
            }
            flutter = flutter * grassVolumeKeep(v, w) + response * w;
            wind = grassBlendVolume(wind, v, w, pulse, grassWindResponse(tp.GrassWindStrength, globalVolume));
        }
    }

    vec2 lean = restDir * tp.GrassWindRestingLean + flutter;
    vec2 instant = wind.instant.xz;
    float magnitude = length(wind.velocity.xz);
    gust = magnitude > 0.0 ? clamp(kWindGustMean * length(instant) / magnitude, 0.0, 1.0) : 0.0;
    gate = clamp(magnitude, 0.0, 1.0);
    return lean + instant * (0.45 * kWindGustMean);
}

// The view's previous frame uses its own wind settings, scene profile, volumes
// and clock. Only resolve it when a draw exports a previous motion endpoint.
GrassBladeWind GrassResolveBladeWind(TerrainParamsEntry terrain, TerrainParamsEntry previousTerrain, vec2 site,
                                     float rootY, float timeSeconds, float prevTimeSeconds, bool resolvePrevious)
{
    vec3 root = vec3(site.x, rootY, site.y);
    float gust;
    vec2 restDir;
    GrassBladeWind bladeWind;
    bladeWind.Lean = GrassWindEndpoint(terrain, root, timeSeconds,
                                      false, gust, bladeWind.Gate, restDir);
    // Opposing winds can cancel. Only the packed fallback angle needs a direction.
    if (dot(restDir, restDir) < 1.0e-8)
        restDir = restingLeanDir(site);
    bladeWind.GustAndRestDir = GrassPackBladeWindGustAndRestDir(gust, restDir);
    bladeWind.PrevLean = bladeWind.Lean;
    if (resolvePrevious)
    {
        float prevGate;
        bladeWind.PrevLean = GrassWindEndpoint(previousTerrain, root, prevTimeSeconds,
                                              true, gust, prevGate, restDir);
    }
    return bladeWind;
}

#endif // GRASS_WIND_GLSL
