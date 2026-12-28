#ifndef GE_VOLUMETRIC_CLOUDS_INSCATTER_GLSL
#define GE_VOLUMETRIC_CLOUDS_INSCATTER_GLSL

// The light that one point of a volumetric cloud sends toward the camera, and nothing else: the march reads the
// densities and adds the result up. It reads its arguments alone, so the compute probe and the march share it.

const int kCloudScatterOrders = 4;
// What each further order of scattering keeps of the order before it: its light, its extinction (light that has
// scattered often comes from all sides and goes deeper) and the sharpness of its phase lobes.
const float kCloudOrderEnergy = 0.5;
const float kCloudOrderExtinction = 0.4;
const float kCloudOrderPhase = 0.5;
// How far the thin rim of a cloud is darkened where the sun stands behind the viewer: light leaves a rim before
// it scatters back.
const float kCloudRimStrength = 0.35;
// The sky's light on a point, by the way it comes: from overhead, through all the cloud above; from the side, past most
// of it; and from below and from the horizon, which no cloud overhead covers. The last keeps the base of a deep cloud
// from going black.
const float kCloudSkyOverhead = 0.5;
const float kCloudSkySide = 0.25;
const float kCloudSkySideExtinction = 0.2;
const float kCloudSkyBelow = 0.25;

struct CloudLightPoint
{
    float sunDepth;   // optical depth between the point and the sun
    float skyDepth;   // optical depth between the point and the open sky overhead
    float localDepth; // optical depth of the cloud around the point
    float cosAngle;   // cosine of the angle between the view ray and the direction to the sun
};

struct CloudLightLook
{
    float darknessThreshold; // the least share of the sun that a point receives; the further orders replace it
    float phaseForward;
    float phaseBack;
    float phaseBase;
    float phaseFactor;
    float multipleScattering; // 0 = single scattering, 1 = all orders
};

float GE_CloudHenyeyGreenstein(float a, float g)
{
    float g2 = g * g;
    return (1.0 - g2) / (4.0 * 3.1415 * pow(1.0 + g2 - 2.0 * g * a, 1.5));
}

float GE_CloudPhase(float a, float sharpness, CloudLightLook look)
{
    float blend = 0.5;
    float hgBlend = GE_CloudHenyeyGreenstein(a, look.phaseForward * sharpness) * (1.0 - blend) +
                    GE_CloudHenyeyGreenstein(a, -look.phaseBack * sharpness) * blend;
    return look.phaseBase + hgBlend * look.phaseFactor;
}

/// x = the share of the sun's light that the point sends to the camera, y = the share of the sky's light.
vec2 GE_CloudInScatter(CloudLightPoint p, CloudLightLook look)
{
    float single = exp(-p.sunDepth);
    float sun = (look.darknessThreshold + single * (1.0 - look.darknessThreshold)) * GE_CloudPhase(p.cosAngle, 1.0, look);
    if (look.multipleScattering > 0.0)
    {
        float energy = 1.0;
        float extinction = 1.0;
        float sharpness = 1.0;
        float energySum = 0.0;
        float orders = 0.0;
        for (int order = 0; order < kCloudScatterOrders; ++order)
        {
            orders += energy * exp(-p.sunDepth * extinction) * GE_CloudPhase(p.cosAngle, sharpness, look);
            energySum += energy;
            energy *= kCloudOrderEnergy;
            extinction *= kCloudOrderExtinction;
            sharpness *= kCloudOrderPhase;
        }
        float rim = kCloudRimStrength * exp(-p.localDepth) * clamp(0.5 - 0.5 * p.cosAngle, 0.0, 1.0);
        sun = mix(sun, orders / energySum * (1.0 - rim), look.multipleScattering);
    }
    float sky = kCloudSkyOverhead * exp(-p.skyDepth) + kCloudSkySide * exp(-p.skyDepth * kCloudSkySideExtinction) +
                kCloudSkyBelow;
    return vec2(sun, sky);
}

#endif // GE_VOLUMETRIC_CLOUDS_INSCATTER_GLSL
