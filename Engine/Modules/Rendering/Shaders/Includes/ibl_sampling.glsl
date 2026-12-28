// Hammersley low-discrepancy sequence and GGX half-vector importance sampling shared by the
// image-based lighting bake passes (BRDF table, specular prefilter, diffuse convolution).
#ifndef GE_IBL_SAMPLING_GLSL
#define GE_IBL_SAMPLING_GLSL

const float kIblSamplingPi = 3.141592653589793;

// Van der Corput base-2 radical inverse in [0, 1).
float RadicalInverse_VdC(uint bits)
{
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10; // / 0x100000000
}

// 2D Hammersley point `sampleIndex` of `sampleCount`, in [0, 1)^2.
vec2 Hammersley(uint sampleIndex, uint sampleCount)
{
    return vec2(float(sampleIndex) / float(sampleCount), RadicalInverse_VdC(sampleIndex));
}

// GGX importance-sampled half vector in the frame of unit `normal` (alpha = roughness^2).
vec3 ImportanceSampleGGX(vec2 xi, float roughness, vec3 normal)
{
    float alpha = roughness * roughness;
    float phi = 2.0 * kIblSamplingPi * xi.x;
    float denominator = 1.0 + (alpha * alpha - 1.0) * xi.y;
    float cosTheta = sqrt((1.0 - xi.y) / denominator);
    // Not sqrt(1 - cosTheta^2): at alpha = 0 an inexact quotient one unit in the last place below 1
    // gives a sine near 3e-4. This form is 0 at alpha = 0.
    float sinTheta = sqrt(alpha * alpha * xi.y / denominator);

    vec3 halfLocal = vec3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);

    vec3 up = abs(normal.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    vec3 tangent = normalize(cross(up, normal));
    vec3 bitangent = cross(normal, tangent);
    return normalize(tangent * halfLocal.x + bitangent * halfLocal.y + normal * halfLocal.z);
}

#endif // GE_IBL_SAMPLING_GLSL
