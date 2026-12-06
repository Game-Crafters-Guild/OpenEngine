#version 450

// Writes the flat outputs of the shipped glare vertex stage.
// One texel for each draw: rgb = the transmittance to the sun, a = the glare's scale.

layout(location = 1) flat in vec3 vSunTransmittance;
layout(location = 2) flat in float vSunGlareScale;

layout(location = 0) out vec4 oReport;

void main()
{
    oReport = vec4(vSunTransmittance, vSunGlareScale);
}
