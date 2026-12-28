// The pattern coordinate of a render-origin sector: the arm of a world-anchored pattern that the relative position
// cannot carry. Stand-alone: it needs no binding, so every stage can include it.
// C++ reference: Mathematics::SectorOriginPatternCoordinate (WorldPosition.h).

#ifndef GE_WORLD_PATTERN_GLSL
#define GE_WORLD_PATTERN_GLSL

#include "instance_sector.glsl"

// fract(sector * GE_SECTOR_SIZE * tilesPerMeter) on one axis. Add it last to `relative * tilesPerMeter`. The product
// is exact in 32-bit integers, so the result is Mathematics::SectorOriginPatternCoordinate within one rounding of
// the conversion to float. Below 2^-19 tiles per meter it uses the float product, which errs by up to 1.2e-4 of a tile.
float GE_SectorOriginPatternCoordinate(int sector, float tilesPerMeter)
{
    const int kMantissaBits = 23;
    const int kExponentBias = 127;
    int bits = floatBitsToInt(tilesPerMeter);
    int biasedExponent = (bits >> kMantissaBits) & 0xFF;
    int fractionBits = kExponentBias + kMantissaBits - GE_SECTOR_SIZE_LOG2 - biasedExponent;
    if (fractionBits <= 0)
        return 0.0;
    if (fractionBits > 32)
        return fract(float(sector) * GE_SECTOR_SIZE * tilesPerMeter);
    uint mantissa = uint(bits & 0x7FFFFF) | 0x800000u;
    int signedSector = bits < 0 ? -sector : sector;
    uint fractionMask = fractionBits == 32 ? 0xFFFFFFFFu : (1u << uint(fractionBits)) - 1u;
    uint fraction = (uint(signedSector) * mantissa) & fractionMask;
    return ldexp(float(fraction), -fractionBits);
}

// GE_SectorOriginPatternCoordinate on each axis of `sector`.
vec3 GE_SectorOriginPatternCoordinate3(ivec3 sector, float tilesPerMeter)
{
    return vec3(GE_SectorOriginPatternCoordinate(sector.x, tilesPerMeter),
                GE_SectorOriginPatternCoordinate(sector.y, tilesPerMeter),
                GE_SectorOriginPatternCoordinate(sector.z, tilesPerMeter));
}

#endif // GE_WORLD_PATTERN_GLSL
