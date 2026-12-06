#include "FarMatchMeasures.h"

#include "Mathematics/HalfFloat.h"
#include "Types/Color.h"
#include "Types/ColorUtils.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>

// The diffuse share of a normal distribution of standard_pbr.glsl, as C++. The block uses only scalar GLSL built-ins,
// and the standard library's max and sqrt have their semantics in float.
namespace GameEngine::Engine::Renderer::NormalDistributionShader
{
using std::max;
using std::sqrt;
#include "NormalDistributionDiffuseExtracted.h"
} // namespace GameEngine::Engine::Renderer::NormalDistributionShader

namespace GameEngine::Engine::Renderer
{

namespace
{

using Mathematics::Vector3;

constexpr uint32 kChannels = 4u;
constexpr uint32 kHalfBytesPerSample = 8u;
// The largest value of an 8-bit channel: a channel byte over this is its value in [0, 1].
constexpr float kUnorm8Max = 255.0f;

float Srgb8ToLinear(uint8 value)
{
    return ColorSRGB(static_cast<float>(value) / kUnorm8Max, 0.0f, 0.0f).ToLinear().r;
}

float HalfAt(std::span<const uint8> bytes, std::size_t offset)
{
    uint16_t bits = 0;
    std::memcpy(&bits, bytes.data() + offset, sizeof(bits));
    return Mathematics::HalfToFloat(bits);
}

// The texels of `image` in its outline.
Vector<uint8> CoveredMask(const FarResolvedImage& image)
{
    Vector<uint8> mask(image.Coverage.size(), uint8(0));
    for (std::size_t texel = 0; texel < mask.size(); ++texel)
        mask[texel] = image.Coverage[texel] >= kFarOutlineLevel ? 1u : 0u;
    return mask;
}

// Each texel of a `size` x `size` image takes the largest value of its 3 x 3 neighborhood, clamped at the image's edge:
// for a mask, a dilation by one texel in each of the eight directions.
template <typename Value>
Vector<Value> Max3x3(const Vector<Value>& values, uint32 size)
{
    Vector<Value> grown(values.size(), Value(0));
    for (uint32 y = 0; y < size; ++y)
        for (uint32 x = 0; x < size; ++x)
        {
            Value largest = Value(0);
            for (uint32 ny = y > 0 ? y - 1 : 0; ny <= std::min(y + 1, size - 1); ++ny)
                for (uint32 nx = x > 0 ? x - 1 : 0; nx <= std::min(x + 1, size - 1); ++nx)
                    largest = std::max(largest, values[ny * size + nx]);
            grown[y * size + x] = largest;
        }
    return grown;
}

// The luminance of `image` weighted by coverage over every texel with coverage above 0; 0 when it covers nothing.
float CoverageWeightedLuminance(const FarResolvedImage& image)
{
    double sum = 0.0, weight = 0.0;
    for (std::size_t texel = 0; texel < image.Coverage.size(); ++texel)
    {
        const float coverage = image.Coverage[texel];
        if (coverage <= 0.0f)
            continue;
        const Vector3& color = image.LinearColor[texel];
        sum += coverage * ColorUtils::LinearRec709Luminance(ColorLinear(color.x, color.y, color.z));
        weight += coverage;
    }
    return weight > 0.0 ? static_cast<float>(sum / weight) : 0.0f;
}

FarNormalResponse CoveredNormalResponse(const FarResolvedImage& image, const Vector<uint8>& mask, uint32 covered)
{
    FarNormalResponse response;
    if (covered == 0)
        return response;
    double above = 0.0, side = 0.0, below = 0.0, front = 0.0;
    for (std::size_t texel = 0; texel < mask.size(); ++texel)
        if (mask[texel])
        {
            const FarNormalResponse& share = image.DiffuseShare[texel];
            above += share.Above;
            side += share.Side;
            below += share.Below;
            front += share.Front;
        }
    response.Above = static_cast<float>(above / covered);
    response.Side = static_cast<float>(side / covered);
    response.Below = static_cast<float>(below / covered);
    response.Front = static_cast<float>(front / covered);
    return response;
}

// The diffuse share of one sample, in the image's frame: the clamped cosine of the unit normal `unit` for a capture of
// meshes; for a capture of normals that spread, the diffuse function of their unnormalized mean `mapped`. `toEye` is
// the unit direction toward the image's eye.
FarNormalResponse SampleDiffuseShare(const Vector3& mapped, const Vector3& unit, const Vector3& toEye,
                                     bool normalDistribution)
{
    FarNormalResponse share;
    if (normalDistribution)
    {
        const float meanLength = std::min(mapped.Length(), 1.0f);
        share.Above = FarNormalDistributionDiffuse(meanLength, mapped.y);
        share.Side = FarNormalDistributionDiffuse(meanLength, mapped.x);
        share.Below = FarNormalDistributionDiffuse(meanLength, -mapped.y);
        share.Front = FarNormalDistributionDiffuse(meanLength, Vector3::Dot(mapped, toEye));
        return share;
    }
    share.Above = std::max(0.0f, unit.y);
    share.Side = std::max(0.0f, unit.x);
    share.Below = std::max(0.0f, -unit.y);
    share.Front = std::max(0.0f, Vector3::Dot(unit, toEye));
    return share;
}

float CoverageSum(const FarResolvedImage& image)
{
    double sum = 0.0;
    for (const float coverage : image.Coverage)
        sum += coverage;
    return static_cast<float>(sum);
}

float ThinPartsKept(const FarResolvedImage& reference, const FarResolvedImage& candidate)
{
    const Vector<float> nearCandidate = Max3x3(candidate.Coverage, candidate.Size);
    double thin = 0.0, kept = 0.0;
    for (std::size_t texel = 0; texel < reference.Coverage.size(); ++texel)
    {
        const float coverage = reference.Coverage[texel];
        if (coverage <= 0.0f || coverage > kFarCoverageCutoff)
            continue;
        thin += coverage;
        kept += std::min(coverage, nearCandidate[texel]);
    }
    return thin > 0.0 ? static_cast<float>(kept / thin) : 1.0f;
}

} // namespace

FarResolvedImage::FarResolvedImage(uint32 size)
    : Size(size), Coverage(size * size, 0.0f), LinearColor(size * size), Normal(size * size), MeanNormal(size * size),
      Depth(size * size, 1.0f), Roughness(size * size, 1.0f), Occlusion(size * size, 1.0f),
      Transmission(size * size, 0.0f), DiffuseShare(size * size)
{
}

float FarNormalDistributionDiffuse(float meanLength, float meanDotLight)
{
    return NormalDistributionShader::GE_NormalDistributionDiffuse(meanLength, meanDotLight);
}

float FoldFarNormalVariance(float roughness, float meanLength)
{
    if (meanLength <= 1.0e-4f)
        return 1.0f;
    const float variance = std::max(0.0f, (1.0f - meanLength) / meanLength);
    return std::min(1.0f, std::sqrt(roughness * roughness + variance));
}

FarResolvedImage ResolveFarCapture(const FarCaptureSamples& samples, uint32 originX, uint32 originY, uint32 size,
                                   const FarFrameAxes& axes)
{
    const std::size_t lastSample =
        static_cast<std::size_t>(originY + size * kFarCaptureSupersample - 1u) * samples.Width + originX +
        size * kFarCaptureSupersample - 1u;
    const bool surfaces = !samples.NormalDepth.empty() || !samples.Surface.empty();
    assert(size == 0 || (originX + size * kFarCaptureSupersample <= samples.Width &&
                         (lastSample + 1u) * kChannels <= samples.Color.size() &&
                         (!surfaces || ((lastSample + 1u) * kChannels <= samples.Surface.size() &&
                                        (lastSample + 1u) * kHalfBytesPerSample <= samples.NormalDepth.size()))));
    (void)lastSample;

    FarResolvedImage image(size);
    const Vector3 fallbackNormal = axes.Forward * -1.0f;
    for (uint32 y = 0; y < size; ++y)
        for (uint32 x = 0; x < size; ++x)
        {
            Vector3 linearColor, normal;
            float depth = 0.0f, roughness = 0.0f, occlusion = 0.0f, transmission = 0.0f;
            FarNormalResponse diffuse;
            float covered = 0.0f;
            for (uint32 sy = 0; sy < kFarCaptureSupersample; ++sy)
                for (uint32 sx = 0; sx < kFarCaptureSupersample; ++sx)
                {
                    const std::size_t sample =
                        static_cast<std::size_t>(originY + y * kFarCaptureSupersample + sy) * samples.Width +
                        originX + x * kFarCaptureSupersample + sx;
                    const float alpha = static_cast<float>(samples.Color[sample * kChannels + 3]) / kUnorm8Max;
                    if (alpha <= 0.0f)
                        continue;
                    covered += alpha;
                    linearColor = linearColor + Vector3(Srgb8ToLinear(samples.Color[sample * kChannels + 0]),
                                                        Srgb8ToLinear(samples.Color[sample * kChannels + 1]),
                                                        Srgb8ToLinear(samples.Color[sample * kChannels + 2])) *
                                                    alpha;
                    if (!surfaces)
                        continue;
                    const std::size_t half = sample * kHalfBytesPerSample;
                    const Vector3 captured(HalfAt(samples.NormalDepth, half), HalfAt(samples.NormalDepth, half + 2),
                                           HalfAt(samples.NormalDepth, half + 4));
                    const Vector3 mapped = axes.Right * captured.x + axes.Up * captured.y + axes.Forward * captured.z;
                    const Vector3 unit = mapped.NormalizeOr(fallbackNormal);
                    normal = normal + unit * alpha;
                    const FarNormalResponse share =
                        SampleDiffuseShare(mapped, unit, fallbackNormal, samples.NormalDistribution);
                    diffuse.Above += alpha * share.Above;
                    diffuse.Side += alpha * share.Side;
                    diffuse.Below += alpha * share.Below;
                    diffuse.Front += alpha * share.Front;
                    depth += alpha * HalfAt(samples.NormalDepth, half + 6);
                    roughness += alpha * static_cast<float>(samples.Surface[sample * kChannels + 0]) / kUnorm8Max;
                    occlusion += alpha * static_cast<float>(samples.Surface[sample * kChannels + 2]) / kUnorm8Max;
                    transmission += alpha * static_cast<float>(samples.Surface[sample * kChannels + 3]) / kUnorm8Max;
                }
            const uint32 index = y * size + x;
            image.Normal[index] = fallbackNormal;
            image.MeanNormal[index] = fallbackNormal;
            if (covered <= 0.0f)
                continue;
            const float weight = 1.0f / covered;
            image.Coverage[index] = covered / static_cast<float>(kFarCaptureSupersample * kFarCaptureSupersample);
            image.LinearColor[index] = linearColor * weight;
            if (!surfaces)
                continue;
            const Vector3 mean = normal * weight;
            image.MeanNormal[index] = mean;
            image.Normal[index] = mean.NormalizeOr(fallbackNormal);
            image.Depth[index] = depth * weight;
            image.Roughness[index] = FoldFarNormalVariance(roughness * weight, mean.Length());
            image.Occlusion[index] = occlusion * weight;
            image.Transmission[index] = transmission * weight;
            image.DiffuseShare[index] = {diffuse.Above * weight, diffuse.Side * weight, diffuse.Below * weight,
                                         diffuse.Front * weight};
        }
    return image;
}

float FarMatchScore::NormalResponseDifference() const
{
    const float differences[] = {CandidateResponse.Above - ReferenceResponse.Above,
                                 CandidateResponse.Side - ReferenceResponse.Side,
                                 CandidateResponse.Below - ReferenceResponse.Below,
                                 CandidateResponse.Front - ReferenceResponse.Front};
    float largest = 0.0f;
    for (const float difference : differences)
        if (std::fabs(difference) > std::fabs(largest))
            largest = difference;
    return largest;
}

float FarMatchScore::LuminanceDifference() const
{
    return ReferenceLuminance > 0.0f ? CandidateLuminance / ReferenceLuminance - 1.0f : 0.0f;
}

float FarMatchScore::Density() const
{
    return ReferenceCoverage > 0.0f ? CandidateCoverage / ReferenceCoverage - 1.0f : 0.0f;
}

FarMatchScore ScoreFarMatch(const FarResolvedImage& reference, const FarResolvedImage& candidate)
{
    assert(reference.Size == candidate.Size);
    const uint32 size = reference.Size;
    const Vector<uint8> a = CoveredMask(reference);
    const Vector<uint8> b = CoveredMask(candidate);
    const Vector<uint8> grownA = Max3x3(a, size);
    const Vector<uint8> grownB = Max3x3(b, size);

    FarMatchScore score;
    uint32 unionCount = 0, intersection = 0, aOutsideB = 0, bOutsideA = 0;
    for (std::size_t texel = 0; texel < a.size(); ++texel)
    {
        score.ReferenceCovered += a[texel];
        score.CandidateCovered += b[texel];
        unionCount += (a[texel] | b[texel]);
        intersection += (a[texel] & b[texel]);
        aOutsideB += (a[texel] & (grownB[texel] ^ 1u));
        bOutsideA += (b[texel] & (grownA[texel] ^ 1u));
    }
    score.Overlap = unionCount > 0 ? static_cast<float>(intersection) / static_cast<float>(unionCount) : 1.0f;
    score.TolerantOverlap =
        unionCount > 0 ? 1.0f - static_cast<float>(aOutsideB + bOutsideA) / static_cast<float>(unionCount) : 1.0f;
    score.ReferenceLuminance = CoverageWeightedLuminance(reference);
    score.CandidateLuminance = CoverageWeightedLuminance(candidate);
    score.ReferenceResponse = CoveredNormalResponse(reference, a, score.ReferenceCovered);
    score.CandidateResponse = CoveredNormalResponse(candidate, b, score.CandidateCovered);
    score.ReferenceCoverage = CoverageSum(reference);
    score.CandidateCoverage = CoverageSum(candidate);
    score.ThinPartsKept = ThinPartsKept(reference, candidate);
    return score;
}

} // namespace GameEngine::Engine::Renderer
