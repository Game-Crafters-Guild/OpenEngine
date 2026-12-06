#pragma once

#include "Types/Color.h"
#include "Types/Types.h"

namespace GameEngine {
namespace Components {

// Per-volume optical vignette (LDR stack, applied post-tonemap next to the CAS/LUT stage).
// Attach to the same entity as a PostProcessVolume. The falloff is the natural vignetting
// of a lens: light falls as cos^n of the field angle. Intensity 0 or Smoothness 0 is a pass-through.
struct VignetteEffect {
    bool    Enabled  {true};
    // Off pins the effect off wherever its volume applies: a value the volume blend reads.
    static constexpr bool KeepsOwnEnabledField = true;
    // Relative execution order among reorderable LDR post FX.
    int32   StackOrder{0};
    // Corner darkening amount (0 = pass-through). Sets the field angle at the frame corner:
    // with Rounded off, 1 puts the corner at 56.3 degrees.
    float32 Intensity{0.0f};
    // Falloff steepness: the cosine power is 20 x Smoothness, so the default 0.2 is the cos^4
    // law of a real lens. Larger values darken more of the frame, and darken it more.
    float32 Smoothness{0.2f};
    // Aspect-correct the falloff to a circle; otherwise it follows the screen aspect (elliptical).
    bool    Rounded  {false};
    // Linear transmission of the edge per channel as the light falls, each in [0, 1]: black is plain
    // darkening, white turns the vignette off in that channel. The alpha is not used.
    ColorLinear Color{0.0f, 0.0f, 0.0f};
};

} // namespace Components
} // namespace GameEngine
