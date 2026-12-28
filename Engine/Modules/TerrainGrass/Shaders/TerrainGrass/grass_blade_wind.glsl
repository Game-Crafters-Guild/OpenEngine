// One blade's wind for one frame: terrain_grass_wind.comp writes it once per blade, and every vertex of
// the blade reads it in terrain_grass_vertex_modifier.glsl. GrassBladeWindGPU is the C++ mirror.
// The includer includes grass_clump.glsl first (kGrassGustLevels).
#ifndef GRASS_BLADE_WIND_GLSL
#define GRASS_BLADE_WIND_GLSL

// The host tests compile this block as C++: the `f` suffixes keep its literals float (GlslShim.h).
// GE_SHARED_GRASS_BLADE_WIND_BEGIN
struct GrassBladeWind
{
    vec2 Lean;           // the lean vector at this frame's clock: the resting lean, the gust response and the flutter
    float Gate;          // the wind strength after the volumes, clamped to [0, 1]
    uint GustAndRestDir; // bits 0-10: the gust level; bits 16-31: the resting lean direction as an angle
    vec2 PrevLean;       // the lean vector at the clock of the view's previous frame (the motion pass reads it)
};

const uint kGrassBladeWindRestDirShift = 16u;
const float kGrassBladeWindRestDirSteps = 65536.0f;
const float kGrassBladeWindTwoPi = 6.28318530718f;

// The gust is kept at the level GrassPackFarLodAndGust packs it to, so the packed gust does not change.
// The resting direction is used only where the lean plane has no direction.
uint GrassPackBladeWindGustAndRestDir(float gust, vec2 restDir)
{
    uint gustLevel = uint(floor(clamp(gust, 0.0f, 1.0f) * float(kGrassGustLevels) + 0.5f));
    float turns = fract(atan(restDir.y, restDir.x) / kGrassBladeWindTwoPi);
    uint angle = uint(floor(turns * kGrassBladeWindRestDirSteps + 0.5f)) & 0xFFFFu;
    return gustLevel | (angle << kGrassBladeWindRestDirShift);
}

float GrassBladeWindGust(GrassBladeWind wind)
{
    return float(wind.GustAndRestDir & kGrassGustLevels) / float(kGrassGustLevels);
}

vec2 GrassBladeWindRestDir(GrassBladeWind wind)
{
    float angle = float(wind.GustAndRestDir >> kGrassBladeWindRestDirShift)
        * (kGrassBladeWindTwoPi / kGrassBladeWindRestDirSteps);
    return vec2(cos(angle), sin(angle));
}
// GE_SHARED_GRASS_BLADE_WIND_END

#endif // GRASS_BLADE_WIND_GLSL
