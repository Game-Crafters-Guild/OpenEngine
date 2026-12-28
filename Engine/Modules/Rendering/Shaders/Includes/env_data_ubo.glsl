// The engine's per-frame environment block, std140, ImageBasedLightingFeature's EnvDataGpu
// (kEnvDataBytes). The one declaration of its layout: every shader that reads it includes this file.
// The includer sets GE_ENV_DATA_BINDING before the include when the block is not at set 0 binding 21.

#ifndef GE_ENV_DATA_UBO_GLSL
#define GE_ENV_DATA_UBO_GLSL

#ifndef GE_ENV_DATA_BINDING
#define GE_ENV_DATA_BINDING 21
#endif

#include "sky_irradiance_table_layout.glsl"

// A variant that corrects the sky light by height: a flat planet's (MaterialKeyword::SkyLightFlatHeight) or a
// sphere's (SkyLightSphere). Without it the block ends at iblUp, and the cubes are read as they are.
#if defined(GE_SKY_LIGHT_FLAT_HEIGHT) || defined(GE_SKY_LIGHT_SPHERE)
#define GE_SKY_LIGHT_BY_HEIGHT
#endif

// The reflected resource name is the instance "Env": the C++ binder registers the buffer under "Env".
layout(std140, set = 0, binding = GE_ENV_DATA_BINDING) uniform EnvDataUBO {
    float iblIntensity;     // linear radiance scale on env-SOURCED radiance only, pre-exposure.
                            // Folded inside GE_SampleEnvironmentIrradiance/Prefilter — never on
                            // the GE_EvaluateIBL returns (ibl.glsl).
    float prefilterMaxMip;  // = mipCount - 1, the highest valid specular mip INDEX
    float localBoxProjection;
    float lowerHemisphereDarkness;
    vec4 localProbePosition; // relative to the origin of localReflectionSector
    vec4 localBoxCenter;     // relative to the origin of localReflectionSector
    vec4 localBoxHalfExtentsWS;
    vec4 localBoxAxisXWS;
    vec4 localBoxAxisYWS;
    vec4 localBoxAxisZWS;
    vec4 ambientTintSky;      // scene-linear RGB in .rgb (.a unused); white = identity
    vec4 ambientTintEquator;
    vec4 ambientTintGround;
    // The authored ambient floor (AmbientLight): scene-linear RGB, premultiplied by intensity / 203.
    // ambientFloorParams.x is the mode (0 = off, 1 = flat, 2 = gradient), .y affectSpecular (0/1);
    // mode 0 makes GE_AmbientFloor return exactly vec3(0).
    vec4 ambientFloorSky;
    vec4 ambientFloorEquator;
    vec4 ambientFloorGround;
    vec4 ambientFloorParams;
    // xyz = the sector of the box center (integers stored as float), w unused. One block serves every
    // view of the frame, so each view subtracts its own render origin (GE_LocalReflectionToView).
    vec4 localReflectionSector;
    // xyz = the sky bake eye's unit up, +Y on a flat world: the cubes' ground lies under it. w is 1 where an
    // environment source has content, at any iblIntensity, else 0: a color that stands in for the environment
    // shows only at 0.
    vec4 iblUp;
#if defined(GE_SKY_LIGHT_BY_HEIGHT)
    // GE_SkyLightAt reads the sky light fields.
    // skyLightPlanet: x, y, z are the planet's center. w is its radius; 0 turns the sky light table off.
    vec4 skyLightPlanet;
    // skyLightSun: x, y, z are the sun's direction. w is the luminance of the cubes' read at the bake eye's
    // up under which their sky is night, and the least luminance a sphere's bake eye's term divides by.
    vec4 skyLightSun;
    // skyLightFrame: x, y, z are the bake eye's local up (the cubes are on world axes). w is the atmosphere's
    // thickness in meters.
    vec4 skyLightFrame;
    // skyLightFlatPlanet: x is 1 on a flat planet, else 0. y is the sea level's world y. z is the bake height
    // in meters (over the sea level on a flat planet, over the radius on a sphere); both kinds read it. w is not used.
    vec4 skyLightFlatPlanet;
    // skyLightColumn: the table at the bake eye's sun cosine, one cell per height row. Each cell is the
    // irradiance divided by pi, in the cubes' units.
    vec4 skyLightColumn[GE_SKY_IRRADIANCE_TABLE_HEIGHTS];
#endif
#if defined(GE_SKY_LIGHT_SPHERE)
    // skyLightIrradiance: the table, read only by a sphere's sky light. Each cell is the irradiance divided
    // by pi, in the cubes' units. It is the last member, so the block without it keeps every offset.
    vec4 skyLightIrradiance[GE_SKY_IRRADIANCE_TABLE_CELLS];
#endif
} Env;

#endif
