// The sky's radiance along one view ray: the march the sky-view LUT and the sky irradiance table
// share. The includer declares uAtmos (sky_atmosphere_ubo.glsl), uTransmittanceLUT and
// uMultiscatterLUT before this file. Result: absolute scene-linear radiance, never pre-exposed.

#ifndef GE_SKY_VIEW_MARCH_GLSL
#define GE_SKY_VIEW_MARCH_GLSL

const float kSkyMarchPi = 3.14159265359;

// A source's in-scatter at a march sample, per unit length: single scattering with the source's
// transmittance to the top of the atmosphere (0 in the planet's shadow) and the aerosol and Rayleigh
// phases, plus Hillaire's multiple scattering, whose LUT is per unit white source and keyed by the
// source's zenith, so the sun and the moon read the same LUT.
vec3 GE_SkySourceInScatter(vec3 rayDir, vec3 upP, float r, float h, vec3 sigmaS_Ray, vec3 sigmaS_Mie,
                           vec3 srcDir, vec3 srcRadiance)
{
    float srcZenith = dot(upP, srcDir);
    vec3 transToSrc = GE_SkyTransmittanceToTop(uTransmittanceLUT, r, srcZenith,
                                               uAtmos.planetRadius, uAtmos.atmosphereRadius);
    float mu = dot(rayDir, srcDir);
    float phaseRay = 3.0 / (16.0 * kSkyMarchPi) * (1.0 + mu * mu);
    float phaseMie = GE_SkyAerosolPhase(mu);
    vec3 single = (sigmaS_Ray * phaseRay + sigmaS_Mie * phaseMie) * transToSrc;
    vec2 msSize = vec2(textureSize(uMultiscatterLUT, 0));
    vec3 msSample = textureLod(uMultiscatterLUT,
        GE_SkyMultiscatterLutUv(srcZenith, h / (uAtmos.atmosphereRadius - uAtmos.planetRadius), msSize),
        0.0).rgb;
    return (single + (sigmaS_Ray + sigmaS_Mie) * msSample) * srcRadiance;
}

// The radiance that reaches camPos along rayDir from the sun and the moon. A source takes part
// only while its flag is set; a ray that misses the atmosphere returns 0.
vec3 GE_SkyViewMarch(vec3 camPos, vec3 rayDir,
                     bool sunActive, vec3 sunDir, vec3 sunRadiance,
                     bool moonActive, vec3 moonDir, vec3 moonRadiance)
{
    vec3 planetCenter = uAtmos.planetCenter;
    float t0, t1;
    if (!GE_RaySphereIntersect(camPos, rayDir, planetCenter, uAtmos.atmosphereRadius, t0, t1))
        return vec3(0.0);

    float tStart = max(0.0, t0);
    float tEnd = t1;

    // Terminate the march at the planet surface for grazing rays that clip the sphere.
    float tg0, tg1;
    if (GE_RaySphereIntersect(camPos, rayDir, planetCenter, uAtmos.planetRadius, tg0, tg1) && tg0 > 0.0)
    {
        tEnd = min(tEnd, tg0);
    }

    // Steps grow quadratically along the ray (Hillaire 2020's variable sample distribution): short
    // where the ray leaves the camera through the dense aerosol near the ground, long in the thin air
    // above. Even steps put a low ray's whole first kilometres of haze into one step.
    const int kNumSteps = 64;
    float span = tEnd - tStart;

    vec3 accumScattering = vec3(0.0);
    vec3 accumTransmittance = vec3(1.0);

    for (int i = 0; i < kNumSteps; i++)
    {
        float u0 = float(i) / float(kNumSteps);
        float u1 = float(i + 1) / float(kNumSteps);
        float s0 = tStart + span * u0 * u0;
        float dt = span * (u1 * u1 - u0 * u0);
        float t = s0 + 0.5 * dt;
        vec3 p = camPos + rayDir * t;
        float r = length(p - planetCenter);
        float h = r - uAtmos.planetRadius;

        if (h < 0.0) break;

        GE_SkyMedium medium = GE_SkyMediumAt(h);
        vec3 sigmaS_Ray = medium.scatterRayleigh;
        vec3 sigmaS_Mie = medium.scatterMie;
        vec3 sigmaE = medium.extinction;

        vec3 stepTrans = exp(-sigmaE * dt);

        // The sources' light reaching the sample, single and multiple scattering.
        vec3 upP = (p - planetCenter) / r;
        vec3 inScatter = vec3(0.0);
        if (sunActive)
            inScatter += GE_SkySourceInScatter(rayDir, upP, r, h, sigmaS_Ray, sigmaS_Mie, sunDir, sunRadiance);
        if (moonActive)
            inScatter += GE_SkySourceInScatter(rayDir, upP, r, h, sigmaS_Ray, sigmaS_Mie, moonDir, moonRadiance);

        // Hillaire 2020's energy-conserving step integral: the in-scatter source is held
        // constant over the step and integrated against the transmittance from the
        // step's start, integral_0^dt exp(-sigmaE s) ds = (1 - stepTrans) / sigmaE, then
        // the path transmittance advances.
        accumScattering += accumTransmittance * (inScatter - inScatter * stepTrans) / max(sigmaE, vec3(1e-9));
        accumTransmittance *= stepTrans;
    }
    return accumScattering;
}

#endif
