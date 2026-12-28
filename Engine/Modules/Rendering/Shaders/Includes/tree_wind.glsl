// Tree wind displacement for the EZ Tree wind modifier and the selection mask.
// Reads aUV0 and aUV1 of the including stage when HAS_UV0 and HAS_UV1 are defined.
// EZ-Tree upstream: MIT License, Copyright (c) 2024 Daniel Greenheck.

float TreeWindHash(vec3 p)
{
    return fract(sin(dot(p, vec3(12.9898, 78.233, 37.719))) * 43758.5453);
}

// The material and the selection pass supply the same local position, UV streams and deformation clock.
vec3 TreeWindPosition(vec3 position, vec4 strength, vec4 parameters, float seconds, float instanceIndex)
{
    if (strength.w < 0.5)
        return position;

    float heightScale = max(parameters.z, 0.001);
    float height01 = clamp((position.y - parameters.w) / heightScale, 0.0, 1.0);
    float trunkWeight = height01 * height01 * (3.0 - 2.0 * height01);
    float branchWeight = pow(height01, 1.35);

    float time = seconds * max(parameters.x, 0.0);
    float spatialScale = max(parameters.y, 0.001);
    float spatial = (position.x * 0.21 + position.y * 0.13 + position.z * 0.17) / spatialScale;
    // Each card shares one flutter phase across its vertices. Larger waves follow the instance.
    float treeSeed = TreeWindHash(vec3(instanceIndex * 0.031));
#ifdef HAS_UV1
    float leafSeed = fract(aUV1.x + instanceIndex * 0.031);
#else
    float leafSeed = treeSeed;
#endif

#ifdef HAS_UV0
    vec2 leafUv = fract(aUV0);
    vec2 fromCenter = abs(leafUv - vec2(0.5)) * 2.0;
    float edgeFlutter = smoothstep(0.25, 0.95, max(fromCenter.x, fromCenter.y));
#else
    float edgeFlutter = 0.35;
#endif

    vec3 wind = strength.xyz;
    float windMagnitude = length(wind);
    if (windMagnitude <= 0.0001)
        return position;

    vec3 windDir = wind / windMagnitude;
    vec3 lateralDir = normalize(vec3(-windDir.z, 0.0, windDir.x) + vec3(0.0001, 0.0, 0.0));

    float slowGust = sin(time * 0.37 + spatial * 0.55 + treeSeed * 6.2831);
    float mainWave = sin(time + spatial + slowGust * 0.45);
    float secondaryWave = sin(time * 1.91 + position.x * 0.19 - position.z * 0.23 + treeSeed * 12.566);
    float ripple = sin(time * 5.2 + position.y * 0.61 + leafSeed * 18.849);

    float trunkSway = (mainWave * 0.72 + secondaryWave * 0.28) * trunkWeight * 0.32;
    float branchSway = (secondaryWave * 0.55 + slowGust * 0.45) * branchWeight * 0.35;
    float leafFlutter = ripple * edgeFlutter * branchWeight * 0.34;

    vec3 displacement = wind * trunkSway;
    displacement += lateralDir * windMagnitude * branchSway;
    displacement += (windDir + lateralDir * 0.45) * windMagnitude * leafFlutter;
    displacement.y += windMagnitude * leafFlutter * 0.12;

    return position + displacement;
}
