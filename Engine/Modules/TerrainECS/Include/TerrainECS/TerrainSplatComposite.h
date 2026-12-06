#pragma once

#include "Types/Types.h"

#include <algorithm>
#include <array>

namespace GameEngine::TerrainECS
{

// `byte / 255.0f` for each byte value of a splat channel.
inline std::array<float32, 256> MakeSplatByteWeights()
{
    std::array<float32, 256> weights{};
    for (uint32 byte = 0; byte < weights.size(); ++byte)
        weights[byte] = static_cast<float32>(byte) / 255.0f;
    return weights;
}

// The weight of each byte value, read in place of the division: the same quotients.
inline const std::array<float32, 256> kSplatByteWeights = MakeSplatByteWeights();

// Write one material's weight into an RGBA8 splat texel.
//
// The two arms are the shipped paint semantics, so surface rules and paint cannot drift:
// a rule row IS a paint write whose strength was computed from its conditions.
//
// It sits in a header rather than in the bake TU for the same reason the rule evaluator
// does — it is the part the GPU splat kernel has to reproduce expression for expression
// (terrain_surface_rules.glsl GE_CompositeSplatTexel), and a mirror is far easier to hold
// against a function than against a lambda nested in a texel walk.
//
// THE TEXEL IS THE STATE. Every call reads the bytes the previous call wrote, so a stack
// of rows composites through the uint8 quantization rather than in float — which is what
// makes the GPU mirror byte-comparable rather than approximately equal.
inline void CompositeSplatTexel(uint8* pixel, uint32 layerIdx, float32 weight, bool replace)
{
    if (replace)
    {
        // An all-zero texel is the implicit base: the first material at 255.
        // A zero weight leaves every texel as it is.
        if (weight > 0.0f && pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 0 && pixel[3] == 0)
            pixel[0] = 255;

        // The ramp weight is the replacement FRACTION: every channel
        // lerps from what the mix already held toward its pure-layer
        // value, which preserves the weight sum and makes the edge
        // exactly as soft as the falloff. The target channel must
        // lerp like the rest — writing the ramp into it absolutely
        // drops the weight that layer already had, stepping at the
        // ramp's zero crossing wherever the surrounding splat
        // already contains the painted layer.
        for (uint32 i = 0; i < 4; ++i)
        {
            const float32 target = (i == layerIdx) ? 255.0f : 0.0f;
            pixel[i] = static_cast<uint8>(std::clamp(
                pixel[i] * (1.0f - weight) + target * weight, 0.0f, 255.0f));
        }
        return;
    }

    // Add the raw weight, and scale the texel down only when its byte sum passes 255: a zero weight
    // leaves the texel as it is. A texel under 255 keeps its remainder for FillSplatRemainder, so the
    // result is continuous in every row's weight.
    const uint32 bytesBefore = static_cast<uint32>(pixel[0]) + pixel[1] + pixel[2] + pixel[3];
    const bool scaleDown = static_cast<float32>(bytesBefore) + weight * 255.0f > 255.0f;
    float32 weights[4];
    for (uint32 i = 0; i < 4; ++i)
        weights[i] = kSplatByteWeights[pixel[i]];

    weights[layerIdx] += weight;

    if (!scaleDown)
    {
        // The divisor is 1 and x / 1 is x, so each channel only scales by 255.
        for (uint32 i = 0; i < 4; ++i)
            pixel[i] = static_cast<uint8>(std::clamp(weights[i] * 255.0f, 0.0f, 255.0f));
        return;
    }
    float32 total = 0.0f;
    for (float32 wt : weights)
        total += wt;
    const float32 divisor = std::max(total, 1.0f);
    uint32 sum = 0;
    uint32 largest = 0;
    for (uint32 i = 0; i < 4; ++i)
    {
        pixel[i] = static_cast<uint8>(std::clamp(weights[i] / divisor * 255.0f, 0.0f, 255.0f));
        sum += pixel[i];
        if (pixel[i] > pixel[largest])
            largest = i;
    }
    // A scaled-down texel is fully covered: the bytes the truncation lost go to its largest channel.
    if (sum < 255u)
        pixel[largest] = static_cast<uint8>(pixel[largest] + (255u - sum));
}

// Give the uncovered remainder of a written splat texel to channel 0, the implicit base that an
// all-zero texel already reads as. Run once per texel after the last write of a bake, so that a
// written texel sums to 255. An all-zero texel stays zero: it is the unbaked base.
inline void FillSplatRemainder(uint8* pixel)
{
    const uint32 sum = static_cast<uint32>(pixel[0]) + pixel[1] + pixel[2] + pixel[3];
    if (sum > 0u && sum < 255u)
        pixel[0] = static_cast<uint8>(pixel[0] + (255u - sum));
}

} // namespace GameEngine::TerrainECS
