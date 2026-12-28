// The reactive mask: the Rec.709 luminance, at the pre-exposure, that late transparents add to a pixel. They
// blend it like their colour and draw no motion vectors, so the TAA resolve takes their share of the pixel from
// this frame (TemporalReactiveMask). The share is a ratio at one pre-exposure: day and night alike.
#ifndef GE_REACTIVE_MASK_GLSL
#define GE_REACTIVE_MASK_GLSL

#include "karis_weight.glsl"

// The luminance a fragment of `storedColor` writes into the mask.
float GE_ReactiveLight(vec3 storedColor)
{
    return max(GE_KarisLuma(storedColor), 0.0);
}

// The share of the pixel's light, in [0, 1], that late transparents add over the history: the history under them is
// the surface they cover. `storedPixelColor` is this frame's colour at the mask's coordinate and footprint. A pixel
// they do not make brighter keeps its history weight; a pixel no late transparent touched keeps it bit for bit.
float GE_ReactiveShare(float reactiveLight, vec3 storedPixelColor, vec3 storedHistory)
{
    if (reactiveLight <= 0.0)
        return 0.0;
    float pixelLight = GE_ReactiveLight(storedPixelColor);
    float addedLight = min(reactiveLight, pixelLight - GE_ReactiveLight(storedHistory));
    return clamp(addedLight / max(pixelLight, 1e-6), 0.0, 1.0);
}

#endif // GE_REACTIVE_MASK_GLSL
