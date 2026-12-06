// The sky light at a point: the environment's irradiance read, the table's term for the point's sun
// angle and height, and the cube read shaped by it (GE_SkyLightIrradiance). The includer declares
// ge_irradianceCube (a samplerCube, or the macro over one) before it includes this file.
#ifndef GE_SKY_LIGHT_GLSL
#define GE_SKY_LIGHT_GLSL

#include "compat_profile.glsl" // GE_TAP_LOD0
#include "env_data_ubo.glsl"

// The ground darkening, applied at the read so the cubes stay lossless for surfaces with their own horizon.
// `upShare` is the unit direction's cosine to the up whose horizon darkens it.
float GE_EnvironmentGroundVisibility(float upShare, float participation)
{
    float lowerHemisphere = smoothstep(0.0, 0.25, -upShare);
    float darkness = clamp(Env.lowerHemisphereDarkness, 0.0, 1.0)
                   * clamp(participation, 0.0, 1.0);
    return 1.0 - darkness * lowerHemisphere;
}

// Env.iblIntensity is folded HERE, not on the GE_EvaluateIBL returns, so only env-SOURCED
// radiance scales with the sky's intensity: the engine forces the intensity to 0 whenever no
// environment source has active content, and a tail multiply would zero the authored
// AmbientLight floor in exactly the no-sky scenes it exists for, and scale the screen-space
// refraction grab. Pinned by IblShaderContractTests.
vec3 GE_SampleEnvironmentIrradiance(vec3 directionWS, float groundParticipation)
{
    vec3 direction = normalize(directionWS);
    return GE_TAP_LOD0(ge_irradianceCube, direction).rgb
         * GE_EnvironmentGroundVisibility(dot(direction, Env.iblUp.xyz), groundParticipation)
         * Env.iblIntensity;
}

// The sky light at a point: a sphere's point reads the cubes turned to the bake eye's up, times its term over the
// bake eye's (GE_SkyLightShaped); a flat planet's point adds its height's share (GE_SkyLightLifted). A material
// variant compiles one kind; the ocean spray compiles both and selects one at run time.
#if defined(GE_SKY_LIGHT_BY_HEIGHT)
#if defined(GE_SKY_LIGHT_SPHERE) && defined(GE_SKY_LIGHT_FLAT_HEIGHT)
#define GE_SKY_LIGHT_EITHER_PLANET
#endif
struct GE_SkyLight
{
    bool planet;       // false: no table, the cubes read as they are
#if defined(GE_SKY_LIGHT_EITHER_PLANET)
    bool flatPlanet;   // a flat planet: the world's frame, one sun angle, the height along +Y
#endif
#if defined(GE_SKY_LIGHT_SPHERE)
    vec3 turnAxis;     // a sphere: cross(up, the bake eye's up), the turn from the point's frame to the eye's
    float turnCosine;  // a sphere: dot(up, the bake eye's up)
#endif
    vec3 up;           // the point's local up
    vec3 groundTarget; // the table's ground row at the point's sun angle, E / pi in the cubes' units
    vec3 heightTarget; // the table at the point's sun angle and height
    vec3 bakeGround;   // the table's ground row at the bake eye's sun angle
    vec3 bakeTarget;   // the table at the bake eye's sun angle and the cubes' bake height
#if defined(GE_SKY_LIGHT_SPHERE)
    bool flatSky;      // the cubes' own sky is under the night floor
#endif
};

// The Rec. 709 luminance weights the night floor (Env.skyLightSun.w) is a luminance in.
const vec3 kSkyLightLuminance = vec3(0.2126, 0.7152, 0.0722);
// The least a channel of the bake eye's term divides by: a channel of 0 does not divide by 0, and the bound takes it.
const float kSkyLightTermMin = 1.0e-30;

#if defined(GE_SKY_LIGHT_SPHERE)
// The planet light's share of this view's sky light, 0 to 1 (ge_skyLight.x of the per-view block); 1 in a shader
// with no full per-view block (the ocean spray).
float GE_SkyLightViewShare()
{
#if defined(GE_VIEW_PARAMS_DECLARED) && !defined(GE_VIEWPARAMS_CORE_ONLY) && !defined(GE_VIEWPARAMS_OMIT_PROJ)
    return ge_skyLight.x;
#else
    return 1.0;
#endif
}

// The two table entries at `sunCos`: `lower` is the first, `weight` the share of the next. Entry i
// holds s * |s|, s even over [-GE_SKY_IRRADIANCE_TABLE_SUN_COSINE_FLOOR_ROOT, 1] (Rendering/Sky/SkyIrradianceTable.h).
void GE_SkyLightSunEntries(float sunCos, out int lower, out float weight)
{
    const float kFloorRoot = GE_SKY_IRRADIANCE_TABLE_SUN_COSINE_FLOOR_ROOT;
    float s = sign(sunCos) * sqrt(abs(sunCos));
    const int kLast = GE_SKY_IRRADIANCE_TABLE_ENTRIES - 1;
    float position = clamp((s + kFloorRoot) / (1.0 + kFloorRoot), 0.0, 1.0) * float(kLast);
    lower = min(int(position), kLast - 1);
    weight = position - float(lower);
}

// Row `row` of the table between the entries GE_SkyLightSunEntries gives.
vec3 GE_SkyLightTableRow(int row, int lower, float weight)
{
    int cell = row * GE_SKY_IRRADIANCE_TABLE_ENTRIES + lower;
    return mix(Env.skyLightIrradiance[cell].rgb, Env.skyLightIrradiance[cell + 1].rgb, weight);
}

#endif // GE_SKY_LIGHT_SPHERE

// Row j holds the height thickness * (j / 7)^2 over the bake's 1 m lift; above the top, the top row.
// `row` is the lower of the two rows at `heightShare`, `fraction` the share of the upper one.
void GE_SkyLightHeightRows(float heightShare, out int row, out float fraction)
{
    const int kLastRow = GE_SKY_IRRADIANCE_TABLE_HEIGHTS - 1;
    float rowPosition = sqrt(clamp(heightShare, 0.0, 1.0)) * float(kLastRow);
    row = min(int(rowPosition), kLastRow - 1);
    fraction = rowPosition - float(row);
}

// The table at the bake eye's sun cosine and `heightShare`: the column the CPU writes (SkyIrradianceColumnAt),
// read between its rows as a sphere's point reads the table's rows.
vec3 GE_SkyLightColumnAt(float heightShare)
{
    int row;
    float fraction;
    GE_SkyLightHeightRows(heightShare, row, fraction);
    return mix(Env.skyLightColumn[row].rgb, Env.skyLightColumn[row + 1].rgb, fraction);
}

#if defined(GE_SKY_LIGHT_SPHERE)
// `v` turned by the shortest arc that takes the unit `from` to the unit `to`, with
// axis = cross(from, to) and cosine = dot(from, to); singular only at to = -from.
vec3 GE_SkyLightTurn(vec3 v, vec3 axis, float cosine)
{
    return v * cosine + cross(axis, v) + axis * (dot(axis, v) / max(1.0 + cosine, 1e-6));
}

// The world direction a sphere's point reads the cubes in: `directionWS` turned from the point's up to
// the bake eye's. The cubes are on world axes, so the turn is the whole mapping.
vec3 GE_SkyLightToCube(GE_SkyLight light, vec3 directionWS)
{
    return GE_SkyLightTurn(directionWS, light.turnAxis, light.turnCosine);
}

#endif // GE_SKY_LIGHT_SPHERE

// No table (radius 0): the identity frame and scale 1. Without GE_SKY_LIGHT_SPHERE only a flat planet's
// block selects the table, and a sphere's block reads the cubes as they are. Without GE_SKY_LIGHT_FLAT_HEIGHT
// the block is a sphere's whenever its radius is set (ImageBasedLightingFeature::DecideSkyLightPassKeyword).
GE_SkyLight GE_SkyLightAt(vec3 positionWS)
{
    GE_SkyLight light;
#if defined(GE_SKY_LIGHT_SPHERE)
    light.planet = Env.skyLightPlanet.w > 0.0;
#if defined(GE_SKY_LIGHT_EITHER_PLANET)
    light.flatPlanet = Env.skyLightFlatPlanet.x > 0.0;
#endif
    light.turnAxis = vec3(0.0);
    light.turnCosine = 1.0;
#else
    light.planet = Env.skyLightFlatPlanet.x > 0.0;
#endif
    light.up = vec3(0.0, 1.0, 0.0);
    light.groundTarget = vec3(1.0);
    light.heightTarget = vec3(1.0);
    light.bakeGround = vec3(1.0);
    light.bakeTarget = vec3(1.0);
#if defined(GE_SKY_LIGHT_SPHERE)
    light.flatSky = false;
#endif
    if (!light.planet)
        return light;
    // The bake eye's term reads the column as a point's term reads the table, so a point at the bake eye reads the cubes.
    light.bakeGround = Env.skyLightColumn[0].rgb;
    light.bakeTarget = GE_SkyLightColumnAt((Env.skyLightFlatPlanet.z - GE_SKY_IRRADIANCE_TABLE_LIFT) / Env.skyLightFrame.w);
#if defined(GE_SKY_LIGHT_FLAT_HEIGHT)
#if defined(GE_SKY_LIGHT_EITHER_PLANET)
    if (light.flatPlanet)
#endif
    {
        // Every point has the bake eye's sun cosine: the point's term reads the column at its own height.
        float heightShare = (positionWS.y - Env.skyLightFlatPlanet.y - GE_SKY_IRRADIANCE_TABLE_LIFT) / Env.skyLightFrame.w;
        light.groundTarget = light.bakeGround;
        light.heightTarget = GE_SkyLightColumnAt(heightShare);
        return light;
    }
#endif
#if defined(GE_SKY_LIGHT_SPHERE)
    vec3 fromCenter = positionWS - Env.skyLightPlanet.xyz;
    // One reciprocal square root gives the point's up and its distance from the center.
    float squaredRadius = dot(fromCenter, fromCenter);
    float inverseRadius = inversesqrt(squaredRadius);
    vec3 up = fromCenter * inverseRadius;
    light.up = up;
    light.turnAxis = cross(up, Env.skyLightFrame.xyz);
    light.turnCosine = dot(up, Env.skyLightFrame.xyz);
    // The same texel for every pixel: the cubes' irradiance on level ground at the bake eye.
    vec3 cubeUp = GE_TAP_LOD0(ge_irradianceCube, Env.skyLightFrame.xyz).rgb;
    light.flatSky = dot(cubeUp, kSkyLightLuminance) < Env.skyLightSun.w;
    int entry;
    float entryWeight;
    GE_SkyLightSunEntries(dot(up, Env.skyLightSun.xyz), entry, entryWeight);
    float heightShare = (squaredRadius * inverseRadius - Env.skyLightPlanet.w - GE_SKY_IRRADIANCE_TABLE_LIFT) / Env.skyLightFrame.w;
    int row;
    float fraction;
    GE_SkyLightHeightRows(heightShare, row, fraction);
    light.groundTarget = GE_SkyLightTableRow(0, entry, entryWeight);
    // Row 0 is the ground row: a point under the first height row does not read it again.
    vec3 lowerRow = light.groundTarget;
    if (row > 0)
        lowerRow = GE_SkyLightTableRow(row, entry, entryWeight);
    light.heightTarget = mix(lowerRow, GE_SkyLightTableRow(row + 1, entry, entryWeight), fraction);
    return light;
#endif
}

// A direction's share of the point's up: 0 straight down, 1 straight up.
float GE_SkyLightUpShare(GE_SkyLight light, vec3 directionWS)
{
    return 0.5 + 0.5 * dot(normalize(directionWS), light.up);
}

// The table's term at the point for a direction with `upShare`: the ground row toward the ground, the point's
// height toward the sky. At height 0 both rows are the ground row, bit for bit.
vec3 GE_SkyLightTarget(GE_SkyLight light, float upShare)
{
    return light.groundTarget + (light.heightTarget - light.groundTarget) * upShare;
}

// The table's term at the bake eye for a direction with `upShare`: the light the cubes hold.
vec3 GE_SkyLightBakeTarget(GE_SkyLight light, float upShare)
{
    return light.bakeGround + (light.bakeTarget - light.bakeGround) * upShare;
}

// The bound on a scaled cube read over the direction's own term (kSkyLightShapeMax,
// Rendering/Sky/SkyIrradianceTable.h): a day sky's brightest direction stays under it.
const float kSkyLightShapeMax = 8.0;

#if defined(GE_SKY_LIGHT_SPHERE)
// A sphere's cube read times the point's term over the bake eye's term, at most kSkyLightShapeMax times the
// point's term per channel. At the bake eye the two terms are one, so the read is the cubes while the bake eye's
// term's luminance is over the night floor; under it, one factor scales the three channels.
vec3 GE_SkyLightShaped(GE_SkyLight light, vec3 directionWS, vec3 cubeRead)
{
    float upShare = GE_SkyLightUpShare(light, directionWS);
    vec3 target = GE_SkyLightTarget(light, upShare);
    vec3 bake = GE_SkyLightBakeTarget(light, upShare);
    float floorShare = min(dot(bake, kSkyLightLuminance) / Env.skyLightSun.w, 1.0);
    return min(cubeRead * (target / max(bake, vec3(kSkyLightTermMin))) * floorShare,
               target * (kSkyLightShapeMax * Env.iblIntensity));
}

#endif // GE_SKY_LIGHT_SPHERE

#if defined(GE_SKY_LIGHT_FLAT_HEIGHT)
// A flat planet's cube read, baked at Env.skyLightFlatPlanet.z over the sea level, plus its share of the
// table's change from the bake height to the point's, for the direction. At the bake height the share is
// 0: the cubes, bit for bit. The night floor bounds the bake term by its luminance, one factor for the three channels.
vec3 GE_SkyLightLifted(GE_SkyLight light, vec3 directionWS, vec3 cubeRead)
{
    float upShare = GE_SkyLightUpShare(light, directionWS);
    vec3 bake = GE_SkyLightBakeTarget(light, upShare);
    float floorShare = min(dot(bake, kSkyLightLuminance) / Env.skyLightSun.w, 1.0);
    vec3 share = (GE_SkyLightTarget(light, upShare) - bake) / max(bake, vec3(kSkyLightTermMin)) * floorShare;
    return cubeRead + cubeRead * min(share, vec3(kSkyLightShapeMax - 1.0));
}

#endif // GE_SKY_LIGHT_FLAT_HEIGHT

vec3 GE_SkyLightIrradiance(GE_SkyLight light, vec3 directionWS, float groundParticipation)
{
    if (!light.planet)
        return GE_SampleEnvironmentIrradiance(directionWS, groundParticipation);
#if defined(GE_SKY_LIGHT_EITHER_PLANET)
    if (light.flatPlanet)
        return GE_SkyLightLifted(light, directionWS, GE_SampleEnvironmentIrradiance(directionWS, groundParticipation));
#endif
#if defined(GE_SKY_LIGHT_SPHERE)
    vec3 planetLight;
    if (light.flatSky)
    {
        planetLight = GE_SkyLightTarget(light, GE_SkyLightUpShare(light, directionWS)) * Env.iblIntensity;
    }
    else
    {
        // The cube read in the turned direction, darkened under the point's own horizon.
        vec3 direction = normalize(directionWS);
        vec3 cubeRead = GE_TAP_LOD0(ge_irradianceCube, GE_SkyLightToCube(light, direction)).rgb
                      * GE_EnvironmentGroundVisibility(dot(direction, light.up), groundParticipation) * Env.iblIntensity;
        planetLight = GE_SkyLightShaped(light, directionWS, cubeRead);
    }
    // Under the band's top the view hands over from the plain light (share 0) to the planet light (share 1).
    float share = GE_SkyLightViewShare();
    if (share < 1.0)
        planetLight = mix(GE_SampleEnvironmentIrradiance(directionWS, groundParticipation), planetLight, share);
    return planetLight;
#else
    return GE_SkyLightLifted(light, directionWS, GE_SampleEnvironmentIrradiance(directionWS, groundParticipation));
#endif
}

#else
// No height correction: no sky light field of the block, the cubes as they are.
struct GE_SkyLight
{
    bool planet; // always false
};

GE_SkyLight GE_SkyLightAt(vec3 positionWS)
{
    GE_SkyLight light;
    light.planet = false;
    return light;
}

vec3 GE_SkyLightIrradiance(GE_SkyLight light, vec3 directionWS, float groundParticipation)
{
    return GE_SampleEnvironmentIrradiance(directionWS, groundParticipation);
}

#endif // GE_SKY_LIGHT_BY_HEIGHT

#endif // GE_SKY_LIGHT_GLSL
