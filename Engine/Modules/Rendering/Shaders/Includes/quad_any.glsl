#ifndef GE_QUAD_ANY_GLSL
#define GE_QUAD_ANY_GLSL

// A decision that is the same for the four fragments of a 2x2 quad. Fragment stage only: it uses fine derivatives.

// True in all four fragments of a quad where `value` is true in one of them. The fine derivatives of a 0 or 1 value
// give the maximum of the row, then of the quad. Call it in uniform control flow; a helper fragment's value counts.
bool GE_QuadAny(bool value)
{
    float pixel = value ? 1.0 : 0.0;
    float row = min(pixel + abs(dFdxFine(pixel)), 1.0);
    return row + abs(dFdyFine(row)) > 0.5;
}

#endif // GE_QUAD_ANY_GLSL
