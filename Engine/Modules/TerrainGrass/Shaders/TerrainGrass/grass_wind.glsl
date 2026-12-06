// The grass wind field (the simplex noise, the gust field and the resting lean) and GrassResolveBladeWind,
// which resolves one blade's wind record from it. The includer declares TerrainParamsEntry and includes
// grass_clump.glsl and grass_wind_volumes.glsl first.
#ifndef GRASS_WIND_GLSL
#define GRASS_WIND_GLSL

vec3 permute3(vec3 x)
{
    return mod(((x * 34.0) + 1.0) * x, 289.0);
}

float snoise(vec2 v)
{
    const vec4 C = vec4(0.211324865405187, 0.366025403784439,
                       -0.577350269189626, 0.024390243902439);
    vec2 i = floor(v + dot(v, C.yy));
    vec2 x0 = v - i + dot(i, C.xx);
    vec2 i1 = (x0.x > x0.y) ? vec2(1.0, 0.0) : vec2(0.0, 1.0);
    vec4 x12 = x0.xyxy + C.xxzz;
    x12.xy -= i1;

    i = mod(i, 289.0);
    vec3 p = permute3(permute3(i.y + vec3(0.0, i1.y, 1.0))
        + i.x + vec3(0.0, i1.x, 1.0));

    vec3 m = max(0.5 - vec3(dot(x0, x0), dot(x12.xy, x12.xy),
        dot(x12.zw, x12.zw)), 0.0);
    m = m * m;
    m = m * m;

    vec3 x = 2.0 * fract(p * C.www) - 1.0;
    vec3 h = abs(x) - 0.5;
    vec3 ox = floor(x + 0.5);
    vec3 a0 = x - ox;
    m *= 1.79284291400159 - 0.85373472095314 * (a0 * a0 + h * h);

    vec3 g;
    g.x = a0.x * x0.x + h.x * x0.y;
    g.yz = a0.yz * x12.xz + h.yz * x12.yw;
    return 130.0 * dot(m, g);
}

const mat2 kWindRot = mat2(0.86, 0.50, -0.50, 0.86) * 1.93;

// The per-terrain wind seed as an offset in the scaled noise domain. Every wind noise field takes it, so
// terrains with different seeds get uncorrelated wind; seed 0 gives the field with no offset.
// The host tests compile this block as C++: the `f` suffixes keep its literals float (GlslShim.h).
// GE_SHARED_WIND_SEED_OFFSET_BEGIN
vec2 windSeedOffset(float seed)
{
    return vec2(seed * 31.7f, seed * -17.3f);
}
// GE_SHARED_WIND_SEED_OFFSET_END

float sfbm(vec2 p, float seed)
{
    p += windSeedOffset(seed);
    float v = 0.0;
    float a = 0.5;
    for (int i = 0; i < 4; ++i)
    {
        v += a * snoise(p);
        p = kWindRot * p;
        a *= 0.5;
    }
    return v * 0.5 + 0.5;
}

struct WindField
{
    vec2 dir;
    float strength;
    float detail;
};

// The authored direction deflected across the wind by the cross noise. `flow` moves the noise with time;
// with vec2(0) the deflection changes with position only.
vec2 windDeflectedDir(vec2 dir, vec2 p, float gustScale, vec2 flow, float seed)
{
    float cross = snoise(p * gustScale * 1.7 - flow * 0.85 + vec2(-31.0, 23.0)
                         + windSeedOffset(seed));
    vec2 crossDir = vec2(-dir.y, dir.x);
    return normalize(dir + crossDir * (cross * 0.55));
}

// timeSeconds is the view's animation clock (ViewTemporalHistory::ResolveDeformationClock); Time.cpp caps
// its step per frame. Never drive the wind from wall time: after a stall, one frame shows the whole gap.
WindField sampleWindField(TerrainParamsEntry tp, vec2 p, float timeSeconds)
{
    vec2 dir = vec2(cos(tp.GrassWindDirection), sin(tp.GrassWindDirection));
    vec2 flow = dir * (timeSeconds * tp.GrassWindGustSpeed);

    float gustScale = max(tp.GrassWindGustScale, 0.0001);
    float broad = sfbm(p * gustScale - flow, tp.GrassWindSeed);
    float detail = snoise(p * gustScale * 3.1 - flow * 1.7 + vec2(17.0, -9.0)
                          + windSeedOffset(tp.GrassWindSeed));

    WindField w;
    w.dir = windDeflectedDir(dir, p, gustScale, flow, tp.GrassWindSeed);
    w.strength = clamp(0.28 + broad * 0.62 + detail * 0.10, 0.0, 1.0);
    w.detail = detail;
    return w;
}

// The resting lean direction: the cross-noise deflection at flow = 0, so it changes with position and
// never per frame. The field moves also at WindStrength 0, and a resting lean that followed it would
// flicker on every blade.
vec2 restingLeanDir(TerrainParamsEntry tp, vec2 p)
{
    vec2 dir = vec2(cos(tp.GrassWindDirection), sin(tp.GrassWindDirection));
    return windDeflectedDir(dir, p, max(tp.GrassWindGustScale, 0.0001), vec2(0.0),
                            tp.GrassWindSeed);
}

#include "TerrainGrass/grass_blade_wind.glsl"

// The wind of the blade rooted at `site` (world XZ) and `rootY`, at the animation clock `timeSeconds`.
// The volumes apply first, so the gust field, the resting lean and the gate see the same wind.
GrassBladeWind GrassResolveBladeWind(TerrainParamsEntry tp, vec2 site, float rootY, float timeSeconds)
{
    tp = grassApplyWindVolumes(tp, vec3(site.x, rootY, site.y));
    WindField wind = sampleWindField(tp, site, timeSeconds);
    vec2 leanDirStatic = restingLeanDir(tp, site);
    float flutterPhase =
        snoise(site * 0.37 + windSeedOffset(tp.GrassWindSeed)
               + timeSeconds * max(0.0, tp.GrassWindFlutterSpeed));
    float windStrength = max(0.0, tp.GrassWindStrength) * 0.45;
    // Flutter carries the authored strength, so a field at WindStrength 0 does not move. The surface's
    // wind shading uses the same gate: identity at strength >= 1, zero at 0.
    float windGate = clamp(tp.GrassWindStrength, 0.0, 1.0);

    GrassBladeWind bladeWind;
    // The resting lean follows the static direction; the gust and the flutter follow the animated one.
    // Zero resolved wind keeps the grass still, also inside calm volumes.
    bladeWind.Lean = leanDirStatic * tp.GrassWindRestingLean
        + wind.dir * (wind.strength * windStrength
                      + tp.GrassWindFlutterAmount * windGate * (wind.detail + flutterPhase * 0.35));
    bladeWind.Gate = windGate;
    bladeWind.GustAndRestDir = GrassPackBladeWindGustAndRestDir(wind.strength, leanDirStatic);
    return bladeWind;
}

#endif // GRASS_WIND_GLSL
