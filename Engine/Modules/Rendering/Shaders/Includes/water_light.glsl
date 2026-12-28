// The light that comes down through the water above a point. Water takes a share of the sun's and the sky's light, per
// channel and meter of their way through it; a local light and emission never crossed the surface and keep all of
// theirs. The functions read no resource, so a pass over the finished scene can call them too.
#ifndef GE_WATER_LIGHT_GLSL
#define GE_WATER_LIGHT_GLSL

// The dry boxes a world's water light reads, RenderServices.h kMaxWaterLightDryBoxes.
#define GE_WATER_LIGHT_DRY_BOXES 4

// The refractive index of air over water: how far a ray's sine shrinks as it goes under.
const float kWaterLightAirOverWater = 1.0 / 1.333;
// The mean cosine of an overcast sky's light under a flat surface, with the surface's Fresnel loss.
const float kWaterLightSkyCosine = 0.86;
// Meters around a dry box that count as its air: rounding must not decide where a floor or a wall lies on a face.
const float kWaterLightDryBoxMargin = 0.02;

struct GE_WaterLight
{
    vec3 attenuation; // the share of the light lost, per meter of its way and channel (a rate: exp(-a * meters))
    float depth;      // meters of water straight above the point; 0 over the surface
};

// The water above the point that is shaded. The forward adapter sets it before it evaluates any light.
GE_WaterLight ge_waterLight = GE_WaterLight(vec3(0.0), 0.0);

// The meters of water straight above a world position. The air of a dry box is no water: a point in one stands under
// the water over the box's ceiling. A box with no height holds no point.
float GE_WaterDepthAbove(vec3 positionWS, float surfaceY, vec4 dryMin[GE_WATER_LIGHT_DRY_BOXES],
                         vec4 dryMax[GE_WATER_LIGHT_DRY_BOXES])
{
    float top = positionWS.y;
    for (int box = 0; box < GE_WATER_LIGHT_DRY_BOXES; ++box)
    {
        if (dryMin[box].y < dryMax[box].y && all(greaterThan(positionWS, dryMin[box].xyz - kWaterLightDryBoxMargin)) &&
            all(lessThan(positionWS, dryMax[box].xyz + kWaterLightDryBoxMargin)))
            top = max(top, dryMax[box].y);
    }
    return max(surfaceY - top, 0.0);
}

// The share of a directional light that reaches the point. `towardLightUp` is the height of the unit direction toward
// the light over the surface. Under the surface its way is never more than about 1.5 times the depth.
vec3 GE_WaterSunShare(GE_WaterLight water, float towardLightUp)
{
    if (water.depth <= 0.0)
        return vec3(1.0);
    float refractedSine2 = (1.0 - towardLightUp * towardLightUp) * kWaterLightAirOverWater * kWaterLightAirOverWater;
    return exp(-water.attenuation * (water.depth / sqrt(1.0 - refractedSine2)));
}

// The share of the sky's light that reaches the point.
vec3 GE_WaterSkyShare(GE_WaterLight water)
{
    if (water.depth <= 0.0)
        return vec3(1.0);
    return exp(-water.attenuation * (water.depth / kWaterLightSkyCosine));
}

#endif // GE_WATER_LIGHT_GLSL
