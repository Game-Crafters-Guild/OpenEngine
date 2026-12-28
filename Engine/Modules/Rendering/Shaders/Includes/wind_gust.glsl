// The scene wind's gust function on the GPU: WindGustStrength of Wind/Source/WindGust.h and the simplex noise
// of Noise/Gradient/SimplexNoise2D.h, in the same expression order. WindTests compiles the marked block
// as C++ (GlslShim.h) and compares it with the C++ at sampled points, so the block is written without
// swizzles and its float literals carry `f`.
#ifndef GE_WIND_GUST_GLSL
#define GE_WIND_GUST_GLSL

// GE_SHARED_WIND_GUST_BEGIN
float WindFlooredMod(float x, float modulus)
{
    return x - modulus * floor(x / modulus);
}

float WindPermute(float x)
{
    return WindFlooredMod((x * 34.0f + 1.0f) * x, 289.0f);
}

// One simplex corner: the radial falloff to the fourth power times the dot of the corner's gradient
// (picked by `hash`) with the offset (dx, dy) from the corner.
float WindSimplexCorner(float hash, float dx, float dy)
{
    float falloff = max(0.5f - (dx * dx + dy * dy), 0.0f);
    falloff = falloff * falloff;
    falloff = falloff * falloff;
    float gradientX = 2.0f * fract(hash * 0.024390243902439f) - 1.0f;
    float gradientY = abs(gradientX) - 0.5f;
    float gradientXCentered = gradientX - floor(gradientX + 0.5f);
    falloff *= 1.79284291400159f - 0.85373472095314f * (gradientXCentered * gradientXCentered + gradientY * gradientY);
    return falloff * (gradientXCentered * dx + gradientY * dy);
}

// 2D simplex noise in about [-1, 1].
float WindSimplexNoise2D(vec2 v)
{
    float skew = v.x * 0.366025403784439f + v.y * 0.366025403784439f;
    float cellX = floor(v.x + skew);
    float cellY = floor(v.y + skew);
    float unskew = cellX * 0.211324865405187f + cellY * 0.211324865405187f;
    float x0 = v.x - cellX + unskew;
    float y0 = v.y - cellY + unskew;

    float middleX = x0 > y0 ? 1.0f : 0.0f;
    float middleY = x0 > y0 ? 0.0f : 1.0f;
    float x1 = x0 + 0.211324865405187f - middleX;
    float y1 = y0 + 0.211324865405187f - middleY;
    float x2 = x0 + -0.577350269189626f;
    float y2 = y0 + -0.577350269189626f;

    cellX = WindFlooredMod(cellX, 289.0f);
    cellY = WindFlooredMod(cellY, 289.0f);
    float hash0 = WindPermute(WindPermute(cellY) + cellX);
    float hash1 = WindPermute(WindPermute(cellY + middleY) + cellX + middleX);
    float hash2 = WindPermute(WindPermute(cellY + 1.0f) + cellX + 1.0f);

    return 130.0f * (WindSimplexCorner(hash0, x0, y0) + WindSimplexCorner(hash1, x1, y1) +
                     WindSimplexCorner(hash2, x2, y2));
}

// The seed as an offset in the noise domain: seed 0 is no offset.
// GE_SHARED_WIND_SEED_OFFSET_BEGIN
vec2 WindGustSeedOffset(float seed)
{
    return vec2(seed * 31.7f, seed * -17.3f);
}

// GE_SHARED_WIND_SEED_OFFSET_END

// The broad gusts: four octaves of simplex noise, each turned by 30 degrees, scaled by 1.93 and at half
// the amplitude of the one before, in [0, 1].
float WindBroadGusts(vec2 point, float seed)
{
    point = point + WindGustSeedOffset(seed);
    float sum = 0.0f;
    float amplitude = 0.5f;
    for (int octave = 0; octave < 4; ++octave)
    {
        sum += amplitude * WindSimplexNoise2D(point);
        point = vec2(0.86f * 1.93f * point.x - 0.50f * 1.93f * point.y,
                     0.50f * 1.93f * point.x + 0.86f * 1.93f * point.y);
        amplitude *= 0.5f;
    }
    return sum * 0.5f + 0.5f;
}

// The gust strength in [0, 1] at `point`, a ground position (world X, Z) in gust sizes, when the air
// has moved `travel` gust sizes.
// The second component lets grass reuse the detail sample for flutter.
vec2 WindGustStrengthAndDetail(vec2 point, vec2 travel, float seed)
{
    float broad = WindBroadGusts(point - travel, seed);
    vec2 detailPoint = point * 3.1f - travel * 1.7f + vec2(17.0f, -9.0f) + WindGustSeedOffset(seed);
    float detail = WindSimplexNoise2D(detailPoint);
    return vec2(clamp(0.28f + broad * 0.62f + detail * 0.10f, 0.0f, 1.0f), detail);
}

float WindGustStrength(vec2 point, vec2 travel, float seed)
{
    return WindGustStrengthAndDetail(point, travel, seed).x;
}
// The same normalized response as WindQuery::GustFactor. Callers that animate
// flutter reuse the detail sample instead of sampling the gust twice.
const float kWindGustMean = 0.590f;
const float kWindGustHalfRange = 0.212f;
float WindGustFactor(float strength, float gustiness)
{
    return 1.0f + gustiness * clamp((strength - kWindGustMean) / kWindGustHalfRange, -1.0f, 1.0f);
}
// GE_SHARED_WIND_GUST_END

#endif // GE_WIND_GUST_GLSL
