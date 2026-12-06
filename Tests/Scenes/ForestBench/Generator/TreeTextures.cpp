#include "TreeTextures.h"

#include "ForestRandom.h"

#include "Image/Encode.h"
#include "Mathematics/Transcendental.h"
#include "Mathematics/Vector2.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace GameEngine::ForestBench
{
namespace
{

using Mathematics::Vector2;

// One pixel of an RGBA8 PNG image, in the byte order Image::EncodePng reads.
struct Pixel
{
    std::uint8_t Red = 0;
    std::uint8_t Green = 0;
    std::uint8_t Blue = 0;
    std::uint8_t Alpha = 0;
};

constexpr std::uint32_t kBarkSize = 64;
constexpr std::uint32_t kLeafSize = 256;
// A safety bound: the coverage targets of the content are reached with far fewer leaves.
constexpr std::uint32_t kMaximumLeafCount = 512;
// A squared ellipse distance above 1 is outside every leaf.
constexpr float kOutside = 2.0f;

// Bark: a base color scaled by a brightness of kStripeBase + kStripeDepth * sin(column * kStripeFrequency),
// plus grain of up to kGrainAmplitude.
constexpr Pixel kBarkColor = {90, 65, 45, 255};
constexpr float kStripeBase = 0.8f;
constexpr float kStripeDepth = 0.2f;
constexpr float kStripeFrequency = 0.9f;
constexpr float kGrainAmplitude = 0.05f;

// Leaves: a color scaled by the leaf's shade, darker by up to kLeafEdgeDarkening at the leaf's edge.
// Pixels outside every leaf keep a leaf-like color under alpha 0, so filtering at the edge stays green.
constexpr Pixel kLeafColor = {60, 120, 40, 255};
constexpr Pixel kClearColor = {50, 90, 35, 0};
constexpr float kLeafEdgeDarkening = 0.3f;

struct Leaf
{
    Vector2 Center;
    float Cosine = 1.0f;
    float Sine = 0.0f;
    float Length = 0.0f;
    float Width = 0.0f;
    float Shade = 1.0f;
};

// `color` with red, green and blue scaled by `brightness` (0 to 1) and truncated to bytes.
Pixel Scaled(const Pixel& color, float brightness)
{
    return {static_cast<std::uint8_t>(static_cast<float>(color.Red) * brightness),
            static_cast<std::uint8_t>(static_cast<float>(color.Green) * brightness),
            static_cast<std::uint8_t>(static_cast<float>(color.Blue) * brightness), color.Alpha};
}

std::vector<std::uint8_t> EncodePixels(const std::vector<Pixel>& pixels, std::uint32_t size)
{
    static_assert(sizeof(Pixel) == 4, "a Pixel is the 4 bytes of one RGBA8 texel");
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(pixels.data());
    return Image::EncodePng({bytes, pixels.size() * sizeof(Pixel)}, size, size);
}

Leaf DrawLeaf(ForestRandom& random)
{
    constexpr float kSize = static_cast<float>(kLeafSize);
    Leaf leaf;
    const float centerX = random.Range(0.12f, 0.88f) * kSize;
    const float centerY = random.Range(0.12f, 0.88f) * kSize;
    leaf.Center = Vector2(centerX, centerY);
    const float angle = random.Range(0.0f, std::numbers::pi_v<float>);
    leaf.Cosine = Math::Cos(angle);
    leaf.Sine = Math::Sin(angle);
    leaf.Length = random.Range(0.12f, 0.20f) * kSize;
    leaf.Width = random.Range(0.05f, 0.08f) * kSize;
    leaf.Shade = random.Range(0.75f, 1.0f);
    return leaf;
}

// The pixel column or row nearest to `value`, inside the image.
int ClampToImage(float value)
{
    return static_cast<int>(std::clamp(value, 0.0f, static_cast<float>(kLeafSize - 1)));
}

// Draws `leaf` into the per-pixel nearest-leaf distance and shade; returns the pixels it newly covers.
std::uint32_t RasterizeLeaf(const Leaf& leaf, std::vector<float>& distance, std::vector<float>& shade)
{
    const int minX = ClampToImage(std::floor(leaf.Center.x - leaf.Length));
    const int maxX = ClampToImage(std::ceil(leaf.Center.x + leaf.Length));
    const int minY = ClampToImage(std::floor(leaf.Center.y - leaf.Length));
    const int maxY = ClampToImage(std::ceil(leaf.Center.y + leaf.Length));
    std::uint32_t newlyCovered = 0;
    for (int y = minY; y <= maxY; ++y)
    {
        for (int x = minX; x <= maxX; ++x)
        {
            const float dx = static_cast<float>(x) - leaf.Center.x;
            const float dy = static_cast<float>(y) - leaf.Center.y;
            const float along = (dx * leaf.Cosine + dy * leaf.Sine) / leaf.Length;
            const float across = (dy * leaf.Cosine - dx * leaf.Sine) / leaf.Width;
            const float squared = along * along + across * across;
            const std::size_t pixel = static_cast<std::size_t>(y) * kLeafSize + static_cast<std::size_t>(x);
            if (squared > 1.0f || squared >= distance[pixel])
                continue;
            if (distance[pixel] > 1.0f)
                ++newlyCovered;
            distance[pixel] = squared;
            shade[pixel] = leaf.Shade;
        }
    }
    return newlyCovered;
}

} // namespace

std::vector<std::uint8_t> MakeBarkTexturePng(std::uint64_t seed)
{
    constexpr std::uint64_t kGrainStream = 0;
    ForestRandom random(seed, kGrainStream);
    std::vector<Pixel> pixels(kBarkSize * kBarkSize);
    for (std::uint32_t y = 0; y < kBarkSize; ++y)
    {
        for (std::uint32_t x = 0; x < kBarkSize; ++x)
        {
            const float grain = random.Range(-kGrainAmplitude, kGrainAmplitude);
            const float stripe = Math::Sin(static_cast<float>(x) * kStripeFrequency);
            const float brightness = kStripeBase + kStripeDepth * stripe + grain;
            pixels[y * kBarkSize + x] = Scaled(kBarkColor, brightness);
        }
    }
    return EncodePixels(pixels, kBarkSize);
}

LeafTexture MakeLeafTexture(std::uint64_t seed, float minimumCoverage)
{
    constexpr std::uint64_t kLeafStream = 0;
    constexpr std::uint32_t kPixelCount = kLeafSize * kLeafSize;
    ForestRandom random(seed, kLeafStream);
    std::vector<float> distance(kPixelCount, kOutside);
    std::vector<float> shade(kPixelCount, 0.0f);
    std::uint32_t covered = 0;
    for (std::uint32_t leaf = 0; leaf < kMaximumLeafCount; ++leaf)
    {
        if (static_cast<float>(covered) >= minimumCoverage * static_cast<float>(kPixelCount))
            break;
        covered += RasterizeLeaf(DrawLeaf(random), distance, shade);
    }

    std::vector<Pixel> pixels(kPixelCount, kClearColor);
    for (std::uint32_t pixel = 0; pixel < kPixelCount; ++pixel)
    {
        if (distance[pixel] <= 1.0f)
            pixels[pixel] = Scaled(kLeafColor, shade[pixel] * (1.0f - kLeafEdgeDarkening * distance[pixel]));
    }
    return {EncodePixels(pixels, kLeafSize), static_cast<float>(covered) / static_cast<float>(kPixelCount)};
}

} // namespace GameEngine::ForestBench
