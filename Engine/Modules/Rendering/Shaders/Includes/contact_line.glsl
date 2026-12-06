#ifndef GE_CONTACT_LINE_GLSL
#define GE_CONTACT_LINE_GLSL

// A bright line where a surface meets the scene behind it, such as foam where water touches a bank.
// Rule: the value is the average of the line's profile exp(-|gap| / width) over the pixel, with the gap linear
// across the pixel, so a line thinner than a pixel keeps its area and does not light one pixel at full strength.

// The line's strength, 0 to 1, at a pixel where the scene lies `gap` meters of eye depth behind the surface (a
// negative gap is in front of it). `width` (> 0) is the gap in meters where the line falls to 1/e.
// `gapDerivatives` is vec2(dFdx(gap), dFdy(gap)): the meters the gap changes along each screen axis per pixel.
float GE_ContactLine(float gap, float width, vec2 gapDerivatives)
{
    // Over the pixel the gap is the sum of two uniform spans: a trapezoid with an outer and a plateau half-width.
    // The short span has a floor of width / 32, which keeps the closed form accurate in fp32.
    vec2 spans = abs(gapDerivatives);
    float shortSpan = max(min(spans.x, spans.y), width * (1.0 / 32.0));
    float longSpan = max(max(spans.x, spans.y), shortSpan);
    float outer = 0.5 * (longSpan + shortSpan);
    float plateau = 0.5 * (longSpan - shortSpan);
    float g = abs(gap);
    // The second difference of the profile's second integral over the trapezoid: an exact linear part plus
    // four exponentials.
    float linear = 2.0 * (max(outer - g, 0.0) - max(plateau - g, 0.0));
    vec4 falloff = exp(abs(vec4(g + outer, g - outer, g + plateau, g - plateau)) * (-1.0 / width));
    float exponential = (falloff.x + falloff.y) - (falloff.z + falloff.w);
    return clamp(width * (linear + width * exponential) / (longSpan * shortSpan), 0.0, 1.0);
}

#endif // GE_CONTACT_LINE_GLSL
