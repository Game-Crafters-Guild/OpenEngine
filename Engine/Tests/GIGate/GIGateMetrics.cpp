#include "GIGateMetrics.h"

#include "Types/ColorUtils.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace GameEngine::Engine::Renderer
{

namespace
{

constexpr double kDenominatorEpsilon = 1.0e-12;
constexpr double kBoundaryTolerance = 1.0e-12;
constexpr double kResidualTieTolerance = 1.0e-15;
constexpr double kBytesPerMiB = 1024.0 * 1024.0;
constexpr double kPruneMultiplier = 3.0;
constexpr double kPercentile95 = 0.95;

bool IsFiniteRgb(const ColorLinear& color)
{
    return std::isfinite(color.r) && std::isfinite(color.g) && std::isfinite(color.b);
}

bool IsFiniteNonNegative(double value)
{
    return std::isfinite(value) && value >= 0.0;
}

double ComputeRec709Luminance(const ColorLinear& color)
{
    return static_cast<double>(ColorUtils::LinearRec709Luminance(color));
}

bool ComputeCheckedPixelCount(uint32_t width, uint32_t height, size_t& outPixelCount)
{
    outPixelCount = 0u;
    if (width == 0u || height == 0u)
        return false;
    const uint64_t pixelCount64 = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (pixelCount64 == 0u ||
        pixelCount64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
    {
        return false;
    }
    outPixelCount = static_cast<size_t>(pixelCount64);
    return true;
}

bool ValidateMask(std::span<const uint8_t> pixelMask, size_t pixelCount)
{
    return pixelMask.empty() || pixelMask.size() == pixelCount;
}

bool IsPixelIncluded(std::span<const uint8_t> pixelMask, size_t index)
{
    return pixelMask.empty() || pixelMask[index] != 0u;
}

bool UsesHalfResolutionMemory(const GIGateConfig& config)
{
    if (config.Tier != GIGateTier::T3)
        return false;
    return config.ResolutionSize == GIGateResolutionSize::Half || config.HalfResFork ||
           config.Preset == GIGatePreset::High;
}

double ComputeSortedPercentile(std::span<const double> sortedValues, double percentile)
{
    if (sortedValues.empty())
        return 0.0;
    if (sortedValues.size() == 1u)
        return sortedValues[0];
    const double pos = percentile * static_cast<double>(sortedValues.size() - 1u);
    const auto loIdx = static_cast<size_t>(std::floor(pos));
    const size_t hiIdx = std::min(loIdx + 1u, sortedValues.size() - 1u);
    const double frac = pos - static_cast<double>(loIdx);
    return (1.0 - frac) * sortedValues[loIdx] + frac * sortedValues[hiIdx];
}

struct MeanLuminanceStats
{
    double Mean = 0.0;
    uint64_t Count = 0u;
    bool Valid = false;
};

MeanLuminanceStats ComputeMaskedMeanLuminance(std::span<const ColorLinear> pixels,
                                              std::span<const uint8_t> pixelMask)
{
    MeanLuminanceStats stats{};
    if (pixels.empty() || !ValidateMask(pixelMask, pixels.size()))
        return stats;

    double sum = 0.0;
    uint64_t count = 0u;
    for (size_t i = 0u; i < pixels.size(); ++i)
    {
        if (!IsPixelIncluded(pixelMask, i))
            continue;
        if (!IsFiniteRgb(pixels[i]))
            return stats;
        const double luma = ComputeRec709Luminance(pixels[i]);
        if (!std::isfinite(luma) || luma < 0.0)
            return stats;
        sum += luma;
        ++count;
    }
    if (count == 0u)
        return stats;
    stats.Mean = sum / static_cast<double>(count);
    stats.Count = count;
    stats.Valid = std::isfinite(stats.Mean);
    return stats;
}

bool ExtractFrameLuminance(std::span<const ColorLinear> pixels, float* outLuminance,
                           bool requireNonNegative)
{
    for (size_t p = 0u; p < pixels.size(); ++p)
    {
        if (!IsFiniteRgb(pixels[p]))
            return false;
        const float luma = ColorUtils::LinearRec709Luminance(pixels[p]);
        if (!std::isfinite(luma) || (requireNonNegative && luma < 0.0f))
            return false;
        outLuminance[p] = luma;
    }
    return true;
}

bool SampleBilinearLuminance(std::span<const ColorLinear> pixels, uint32_t width, uint32_t height,
                             double px, double py, double& outLuma)
{
    outLuma = 0.0;
    const auto x0 = static_cast<uint32_t>(std::floor(px));
    const auto y0 = static_cast<uint32_t>(std::floor(py));
    const uint32_t x1 = std::min(x0 + 1u, width - 1u);
    const uint32_t y1 = std::min(y0 + 1u, height - 1u);
    const double tx = px - static_cast<double>(x0);
    const double ty = py - static_cast<double>(y0);

    const double w00 = (1.0 - tx) * (1.0 - ty);
    const double w10 = tx * (1.0 - ty);
    const double w01 = (1.0 - tx) * ty;
    const double w11 = tx * ty;

    const auto sampleCorner = [&](uint32_t cx, uint32_t cy, double weight, double& accum) -> bool
    {
        if (weight <= 0.0)
            return true;
        const ColorLinear& c = pixels[static_cast<size_t>(cy) * width + cx];
        if (!IsFiniteRgb(c))
            return false;
        const double luma = ComputeRec709Luminance(c);
        if (!std::isfinite(luma))
            return false;
        accum += weight * luma;
        return true;
    };

    double value = 0.0;
    if (!sampleCorner(x0, y0, w00, value) || !sampleCorner(x1, y0, w10, value) ||
        !sampleCorner(x0, y1, w01, value) || !sampleCorner(x1, y1, w11, value))
    {
        return false;
    }
    if (!std::isfinite(value))
        return false;
    outLuma = value;
    return true;
}

void RecordCheckStatus(GIGateReport& report, GIGateCheckStatus& field, GIGateCheckStatus status)
{
    field = status;
    if (status == GIGateCheckStatus::NotEvaluated)
        return;
    ++report.EvaluatedCount;
    if (status == GIGateCheckStatus::Passed)
        ++report.PassedCount;
    else if (status == GIGateCheckStatus::Failed)
        ++report.FailedCount;
    else if (status == GIGateCheckStatus::ReportedOnly)
        ++report.ReportedOnlyCount;
}

}  // namespace

// ============================================================================
// Streaming Accumulators (O(pixelCount) memory)
// ============================================================================

bool GIM4StreamingAccumulator::Initialize(uint32_t width, uint32_t height,
                                          std::span<const uint8_t> pixelMask)
{
    m_Width = 0u;
    m_Height = 0u;
    m_PixelCount = 0u;
    m_FrameCount = 0u;
    m_Initialized = false;
    m_Invalidated = false;
    m_PixelMask.clear();
    m_Mean.clear();
    m_M2.clear();

    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(width, height, pixelCount) || !ValidateMask(pixelMask, pixelCount))
        return false;

    m_Width = width;
    m_Height = height;
    m_PixelCount = pixelCount;
    if (!pixelMask.empty())
        m_PixelMask.assign(pixelMask.begin(), pixelMask.end());
    m_Mean.assign(pixelCount, 0.0);
    m_M2.assign(pixelCount, 0.0);
    m_Initialized = true;
    return true;
}

bool GIM4StreamingAccumulator::ValidateAddFrame(size_t inputSize)
{
    if (!m_Initialized || m_Invalidated)
        return false;
    if (inputSize != m_PixelCount || m_FrameCount == std::numeric_limits<uint32_t>::max())
    {
        m_Invalidated = true;
        return false;
    }
    return true;
}

bool GIM4StreamingAccumulator::AddFrame(std::span<const float> frameLuminance)
{
    if (!ValidateAddFrame(frameLuminance.size()))
        return false;

    const uint32_t nextCount = m_FrameCount + 1u;
    const double invCount = 1.0 / static_cast<double>(nextCount);
    const std::span<const uint8_t> mask(m_PixelMask);
    for (size_t p = 0u; p < m_PixelCount; ++p)
    {
        if (!IsPixelIncluded(mask, p))
            continue;
        const double val = static_cast<double>(frameLuminance[p]);
        if (!std::isfinite(val))
        {
            m_Invalidated = true;
            return false;
        }
        const double delta = val - m_Mean[p];
        m_Mean[p] += delta * invCount;
        m_M2[p] += delta * (val - m_Mean[p]);
    }
    m_FrameCount = nextCount;
    return true;
}

bool GIM4StreamingAccumulator::AddFrame(std::span<const ColorLinear> framePixels)
{
    if (!ValidateAddFrame(framePixels.size()))
        return false;

    const uint32_t nextCount = m_FrameCount + 1u;
    const double invCount = 1.0 / static_cast<double>(nextCount);
    const std::span<const uint8_t> mask(m_PixelMask);
    for (size_t p = 0u; p < m_PixelCount; ++p)
    {
        if (!IsPixelIncluded(mask, p))
            continue;
        if (!IsFiniteRgb(framePixels[p]))
        {
            m_Invalidated = true;
            return false;
        }
        const double val = ComputeRec709Luminance(framePixels[p]);
        if (!std::isfinite(val))
        {
            m_Invalidated = true;
            return false;
        }
        const double delta = val - m_Mean[p];
        m_Mean[p] += delta * invCount;
        m_M2[p] += delta * (val - m_Mean[p]);
    }
    m_FrameCount = nextCount;
    return true;
}

GITemporalStabilityResult GIM4StreamingAccumulator::Finalize() const
{
    GITemporalStabilityResult result{};
    if (!m_Initialized || m_Invalidated || m_FrameCount < 2u)
        return result;

    std::vector<double> relStdDevs;
    relStdDevs.reserve(m_PixelCount);
    double sumRelStdDev = 0.0;
    double maxRelStdDev = 0.0;
    const double denomFrames = static_cast<double>(m_FrameCount - 1u);
    const std::span<const uint8_t> mask(m_PixelMask);

    for (size_t p = 0u; p < m_PixelCount; ++p)
    {
        if (!IsPixelIncluded(mask, p))
            continue;
        const double mean = m_Mean[p];
        if (!std::isfinite(mean) || !std::isfinite(m_M2[p]))
            return {};
        if (mean <= kDenominatorEpsilon)
            continue;
        const double relStdDev = std::sqrt(std::max(m_M2[p], 0.0) / denomFrames) / mean;
        if (!std::isfinite(relStdDev))
            return {};
        relStdDevs.push_back(relStdDev);
        sumRelStdDev += relStdDev;
        maxRelStdDev = std::max(maxRelStdDev, relStdDev);
    }

    if (relStdDevs.empty())
        return result;

    std::sort(relStdDevs.begin(), relStdDevs.end());
    result.Percentile95 = ComputeSortedPercentile(relStdDevs, kPercentile95);
    result.MaxRelativeStdDev = maxRelStdDev;
    result.MeanRelativeStdDev = sumRelStdDev / static_cast<double>(relStdDevs.size());
    result.ValidPixelCount = static_cast<uint64_t>(relStdDevs.size());
    result.FrameCount = m_FrameCount;
    result.Valid = std::isfinite(result.Percentile95);
    return result;
}

bool GIM4cStreamingAccumulator::Initialize(uint32_t width, uint32_t height, uint32_t segmentLength,
                                           std::span<const uint8_t> pixelMask)
{
    m_Width = 0u;
    m_Height = 0u;
    m_PixelCount = 0u;
    m_SegmentLength = 64u;
    m_FrameInSegment = 0u;
    m_FrameCount = 0u;
    m_CompletedSegments = 0u;
    m_VarT = 0.0;
    m_Initialized = false;
    m_Invalidated = false;
    m_PixelMask.clear();
    m_Pixels.clear();

    if (segmentLength < 3u)
        return false;
    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(width, height, pixelCount) || !ValidateMask(pixelMask, pixelCount))
        return false;

    const double segLenD = static_cast<double>(segmentLength);
    const double varT = segLenD * (segLenD * segLenD - 1.0) / 12.0;
    if (!std::isfinite(varT) || varT <= kDenominatorEpsilon)
        return false;

    m_Width = width;
    m_Height = height;
    m_PixelCount = pixelCount;
    m_SegmentLength = segmentLength;
    m_VarT = varT;
    if (!pixelMask.empty())
        m_PixelMask.assign(pixelMask.begin(), pixelMask.end());
    m_Pixels.assign(pixelCount, PixelSegmentState{});
    m_Initialized = true;
    return true;
}

bool GIM4cStreamingAccumulator::ValidateAddFrame(size_t inputSize)
{
    if (!m_Initialized || m_Invalidated)
        return false;
    if (inputSize != m_PixelCount || m_FrameCount == std::numeric_limits<uint32_t>::max())
    {
        m_Invalidated = true;
        return false;
    }
    return true;
}

void GIM4cStreamingAccumulator::UpdatePixel(size_t index, double value, double invNextStep,
                                            double deltaTPrev)
{
    PixelSegmentState& state = m_Pixels[index];
    if (m_FrameInSegment == 0u)
    {
        state.SegMean = value;
        state.SegM2 = 0.0;
        state.SegCov = 0.0;
        return;
    }
    const double deltaYOld = value - state.SegMean;
    state.SegMean += deltaYOld * invNextStep;
    const double deltaYNew = value - state.SegMean;
    state.SegM2 += deltaYOld * deltaYNew;
    state.SegCov += deltaTPrev * deltaYNew;
}

void GIM4cStreamingAccumulator::FinishFrame()
{
    ++m_FrameCount;
    ++m_FrameInSegment;
    if (m_FrameInSegment < m_SegmentLength)
        return;

    const double segLenD = static_cast<double>(m_SegmentLength);
    const std::span<const uint8_t> mask(m_PixelMask);
    for (size_t p = 0u; p < m_PixelCount; ++p)
    {
        if (!IsPixelIncluded(mask, p))
            continue;
        PixelSegmentState& state = m_Pixels[p];
        const double slope = state.SegCov / m_VarT;
        const double segSsr = std::max(state.SegM2 - slope * state.SegCov, 0.0);
        state.TotalSum += state.SegMean * segLenD;
        state.TotalSsr += segSsr;
        state.SegMean = 0.0;
        state.SegM2 = 0.0;
        state.SegCov = 0.0;
    }
    ++m_CompletedSegments;
    m_FrameInSegment = 0u;
}

bool GIM4cStreamingAccumulator::AddFrame(std::span<const float> frameLuminance)
{
    if (!ValidateAddFrame(frameLuminance.size()))
        return false;

    const uint32_t nextStep = m_FrameInSegment + 1u;
    const double invNextStep = 1.0 / static_cast<double>(nextStep);
    const double deltaTPrev = 0.5 * static_cast<double>(nextStep);
    const std::span<const uint8_t> mask(m_PixelMask);

    for (size_t p = 0u; p < m_PixelCount; ++p)
    {
        if (!IsPixelIncluded(mask, p))
            continue;
        const double val = static_cast<double>(frameLuminance[p]);
        if (!std::isfinite(val))
        {
            m_Invalidated = true;
            return false;
        }
        UpdatePixel(p, val, invNextStep, deltaTPrev);
    }
    FinishFrame();
    return true;
}

bool GIM4cStreamingAccumulator::AddFrame(std::span<const ColorLinear> framePixels)
{
    if (!ValidateAddFrame(framePixels.size()))
        return false;

    const uint32_t nextStep = m_FrameInSegment + 1u;
    const double invNextStep = 1.0 / static_cast<double>(nextStep);
    const double deltaTPrev = 0.5 * static_cast<double>(nextStep);
    const std::span<const uint8_t> mask(m_PixelMask);

    for (size_t p = 0u; p < m_PixelCount; ++p)
    {
        if (!IsPixelIncluded(mask, p))
            continue;
        if (!IsFiniteRgb(framePixels[p]))
        {
            m_Invalidated = true;
            return false;
        }
        const double val = ComputeRec709Luminance(framePixels[p]);
        if (!std::isfinite(val))
        {
            m_Invalidated = true;
            return false;
        }
        UpdatePixel(p, val, invNextStep, deltaTPrev);
    }
    FinishFrame();
    return true;
}

GIMovingSunStabilityResult GIM4cStreamingAccumulator::Finalize(double stillM4) const
{
    GIMovingSunStabilityResult result{};
    if (!m_Initialized || m_Invalidated || m_CompletedSegments == 0u)
        return result;
    if (!std::isfinite(stillM4) || stillM4 <= kDenominatorEpsilon)
        return result;

    const uint64_t usedFrames =
        static_cast<uint64_t>(m_CompletedSegments) * static_cast<uint64_t>(m_SegmentLength);
    const uint64_t dof =
        static_cast<uint64_t>(m_CompletedSegments) * static_cast<uint64_t>(m_SegmentLength - 2u);
    if (usedFrames == 0u || dof == 0u)
        return result;

    std::vector<double> relResiduals;
    relResiduals.reserve(m_PixelCount);
    const std::span<const uint8_t> mask(m_PixelMask);

    for (size_t p = 0u; p < m_PixelCount; ++p)
    {
        if (!IsPixelIncluded(mask, p))
            continue;
        const PixelSegmentState& state = m_Pixels[p];
        if (!std::isfinite(state.TotalSum) || !std::isfinite(state.TotalSsr))
            return {};
        const double overallMean = state.TotalSum / static_cast<double>(usedFrames);
        if (overallMean <= kDenominatorEpsilon)
            continue;
        const double relResidual =
            std::sqrt(std::max(state.TotalSsr, 0.0) / static_cast<double>(dof)) / overallMean;
        if (!std::isfinite(relResidual))
            return {};
        relResiduals.push_back(relResidual);
    }

    if (relResiduals.empty())
        return result;

    std::sort(relResiduals.begin(), relResiduals.end());
    result.DetrendedPercentile95 = ComputeSortedPercentile(relResiduals, kPercentile95);
    result.RatioToStillM4 = result.DetrendedPercentile95 / stillM4;
    result.SegmentCount = m_CompletedSegments;
    result.ValidPixelCount = static_cast<uint64_t>(relResiduals.size());
    result.Valid =
        std::isfinite(result.DetrendedPercentile95) && std::isfinite(result.RatioToStillM4);
    return result;
}

// ============================================================================
// Tier Budget Tables and Gate Evaluators
// ============================================================================

// Bars from the GI design (gi-after-release-design.md), section 5.1; each is an assumption of that table.
GIGateThresholds GetGIGateThresholds(const GIGateConfig& config)
{
    GIGateThresholds thresholds{};
    thresholds.M4bMaxRatio = 1.5;
    thresholds.M4cMaxRatio = 1.5;
    thresholds.M9SmallEmitterHighPresetMax = 0.02;
    thresholds.M10FallbackWarnThreshold = 0.10;

    switch (config.Tier)
    {
        case GIGateTier::T3:
            thresholds.M1Max = 0.10;
            thresholds.M1cMax = 0.05;
            thresholds.M2Min = 0.90;
            thresholds.M2Max = 1.10;
            thresholds.M3ThinWallMax = 0.02;
            thresholds.M3ThickWallMax = 0.02;
            thresholds.M3cMax = 0.02;
            thresholds.M4Max = 0.005;
            thresholds.M4WindowFrames = 640u;
            thresholds.M5FirstBounceMaxFrames = 15u;
            thresholds.M5cAllBouncesMaxFrames = 60u;
            thresholds.M5bCutRecoveryMaxFrames = 15u;
            thresholds.M6FastDayMaxDegrees = 2.0;
            thresholds.M6SlowDayMaxDegrees = 0.25;
            if (config.Preset == GIGatePreset::High)
            {
                // High preset (sections 0.2 and 2.17): half size, 4.0 ms still, 4.10 ms animated day.
                thresholds.M7StillMs = 4.0;
                thresholds.M7AnimatedDayMs = 4.10;
            }
            else if (config.HalfResFork)
            {
                // Standard T3 half-resolution fork (sections 2.17 and 5.1): 2.9 ms still, 3.0 ms animated day.
                thresholds.M7StillMs = 2.9;
                thresholds.M7AnimatedDayMs = 3.0;
            }
            else
            {
                thresholds.M7StillMs = 2.5;
                thresholds.M7AnimatedDayMs = 2.60;
            }
            // M8 keys to the contract resolution size (344 MiB quarter, 416 MiB half; sections 0.2, 2.17, 5.1).
            thresholds.M8MemoryMiB = UsesHalfResolutionMemory(config) ? 416.0 : 344.0;
            thresholds.M8bRaySceneOnlyMiB = 48.0;
            break;

        case GIGateTier::T2:
            thresholds.M1Max = 0.15;
            thresholds.M1cMax = 0.07;
            thresholds.M2Min = 0.90;
            thresholds.M2Max = 1.10;
            thresholds.M3ThinWallMax = 0.02;
            thresholds.M3ThickWallMax = 0.02;
            thresholds.M3cMax = 0.02;
            thresholds.M4Max = 0.010;
            thresholds.M4WindowFrames = 1280u;
            thresholds.M5FirstBounceMaxFrames = 30u;
            thresholds.M5cAllBouncesMaxFrames = 100u;
            thresholds.M5bCutRecoveryMaxFrames = 30u;
            thresholds.M6FastDayMaxDegrees = 2.0;
            thresholds.M6SlowDayMaxDegrees = 0.25;
            thresholds.M7StillMs = 3.0;
            thresholds.M7AnimatedDayMs = 3.11;
            thresholds.M8MemoryMiB = 200.0;
            thresholds.M8bRaySceneOnlyMiB = 48.0;
            break;

        case GIGateTier::T1:
            thresholds.M1Max = 0.25;
            thresholds.M1cMax = 0.12;
            thresholds.M2Min = 0.85;
            thresholds.M2Max = 1.15;
            thresholds.M3ThinWallMax = 0.05;
            thresholds.M3ThickWallMax = 0.05;
            thresholds.M3cMax = 0.02;
            thresholds.M4Max = 0.005;
            thresholds.M4WindowFrames = 1280u;
            thresholds.M5FirstBounceMaxFrames = 60u;
            thresholds.M5cAllBouncesMaxFrames = 160u;
            thresholds.M5bCutRecoveryMaxFrames = 60u;
            thresholds.M6FastDayMaxDegrees = 2.0;
            thresholds.M6SlowDayMaxDegrees = 0.25;
            thresholds.M7StillMs = 2.5;
            // Copies still M7 (section 5.1 gives no separate animated-day bar; section 2.17 stays within 2.5 ms).
            thresholds.M7AnimatedDayMs = 2.5;
            thresholds.M8MemoryMiB = 120.0;
            thresholds.M8bRaySceneOnlyMiB = 24.0;
            break;

        case GIGateTier::T0:
            thresholds.M1Max = 0.30;
            thresholds.M1cMax = 0.15;
            thresholds.M2Min = 0.85;
            thresholds.M2Max = 1.15;
            thresholds.M3ThinWallMax = std::nullopt;
            thresholds.M3ThickWallMax = 0.05;
            thresholds.M3cMax = std::nullopt;
            thresholds.M4Max = 0.005;
            thresholds.M4WindowFrames = 1280u;
            thresholds.M5FirstBounceMaxFrames = 120u;
            thresholds.M5cAllBouncesMaxFrames = 320u;
            thresholds.M5bCutRecoveryMaxFrames = 120u;
            thresholds.M6FastDayMaxDegrees = 4.0;
            thresholds.M6SlowDayMaxDegrees = 0.50;
            thresholds.M7StillMs = 1.5;
            // Copies still M7 (section 5.1 gives no separate animated-day bar; section 2.17 lists 1.50 ms).
            thresholds.M7AnimatedDayMs = 1.5;
            thresholds.M8MemoryMiB = 64.0;
            thresholds.M8bRaySceneOnlyMiB = 32.0;
            break;
    }

    return thresholds;
}

GIIrradianceErrorResult EvaluateIrradianceError(std::span<const ColorLinear> candidateRgb,
                                                std::span<const ColorLinear> referenceRgb,
                                                std::span<const uint8_t> pixelMask)
{
    GIIrradianceErrorResult result{};
    if (candidateRgb.empty() || candidateRgb.size() != referenceRgb.size())
        return result;
    if (!ValidateMask(pixelMask, candidateRgb.size()))
        return result;

    double absLumaDiffSum = 0.0;
    double absChromaDiffSum = 0.0;
    double candLumaSum = 0.0;
    double refLumaSum = 0.0;
    bool sawNegativeRefLuma = false;

    for (size_t i = 0u; i < candidateRgb.size(); ++i)
    {
        if (!IsPixelIncluded(pixelMask, i))
            continue;
        const ColorLinear& cand = candidateRgb[i];
        const ColorLinear& ref = referenceRgb[i];
        if (!IsFiniteRgb(cand) || !IsFiniteRgb(ref))
        {
            ++result.NonFinitePixelCount;
            continue;
        }

        const double yCand = ComputeRec709Luminance(cand);
        const double yRef = ComputeRec709Luminance(ref);
        if (!std::isfinite(yCand) || !std::isfinite(yRef))
        {
            ++result.NonFinitePixelCount;
            continue;
        }
        if (yRef < 0.0)
            sawNegativeRefLuma = true;

        const double crCand = static_cast<double>(cand.r) - yCand;
        const double cbCand = static_cast<double>(cand.b) - yCand;
        const double crRef = static_cast<double>(ref.r) - yRef;
        const double cbRef = static_cast<double>(ref.b) - yRef;

        absLumaDiffSum += std::fabs(yCand - yRef);
        absChromaDiffSum += std::fabs(crCand - crRef) + std::fabs(cbCand - cbRef);
        candLumaSum += yCand;
        refLumaSum += yRef;
        ++result.ValidPixelCount;
    }

    result.CandidateLuminanceSum = candLumaSum;
    result.ReferenceLuminanceSum = refLumaSum;

    if (result.NonFinitePixelCount > 0u || result.ValidPixelCount == 0u || sawNegativeRefLuma ||
        refLumaSum <= kDenominatorEpsilon)
    {
        return result;
    }

    result.M1LuminanceError = absLumaDiffSum / refLumaSum;
    result.M1cChromaError = absChromaDiffSum / refLumaSum;
    result.M2EnergyRatio = candLumaSum / refLumaSum;
    result.Valid = std::isfinite(result.M1LuminanceError) &&
                   std::isfinite(result.M1cChromaError) &&
                   std::isfinite(result.M2EnergyRatio);
    return result;
}

GIIrradianceErrorResult EvaluateIrradianceAgainstReference(
    const GIReferenceReadbackResult& candidate, const GIReferenceReadbackResult& reference,
    std::span<const uint8_t> pixelMask)
{
    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(candidate.Width, candidate.Height, pixelCount) ||
        candidate.Width != reference.Width || candidate.Height != reference.Height)
    {
        return {};
    }
    if (candidate.Pixels.size() != pixelCount || reference.Pixels.size() != pixelCount)
        return {};
    return EvaluateIrradianceError(candidate.Pixels, reference.Pixels, pixelMask);
}

double EvaluateAirPointMeanRelativeError(std::span<const ColorLinear> candidatePoints,
                                         std::span<const ColorLinear> referencePoints)
{
    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    if (candidatePoints.empty() || candidatePoints.size() != referencePoints.size())
        return nanVal;

    double relErrorSum = 0.0;
    for (size_t i = 0u; i < candidatePoints.size(); ++i)
    {
        const ColorLinear& cand = candidatePoints[i];
        const ColorLinear& ref = referencePoints[i];
        if (!IsFiniteRgb(cand) || !IsFiniteRgb(ref))
            return nanVal;
        const double yCand = ComputeRec709Luminance(cand);
        const double yRef = ComputeRec709Luminance(ref);
        if (!std::isfinite(yCand) || !std::isfinite(yRef) || yCand < 0.0 ||
            yRef <= kDenominatorEpsilon)
        {
            return nanVal;
        }
        relErrorSum += std::fabs(yCand - yRef) / yRef;
    }

    const double meanRelError = relErrorSum / static_cast<double>(candidatePoints.size());
    return std::isfinite(meanRelError) ? meanRelError : nanVal;
}

GILeakRatioResult EvaluateLeakRatio(double darkRoomMean, double litRoomMean)
{
    GILeakRatioResult result{};
    result.DarkRoomMean = darkRoomMean;
    result.LitRoomMean = litRoomMean;
    if (!std::isfinite(darkRoomMean) || !std::isfinite(litRoomMean) ||
        darkRoomMean < 0.0 || litRoomMean <= kDenominatorEpsilon)
    {
        return result;
    }
    result.LeakRatio = darkRoomMean / litRoomMean;
    result.DarkSampleCount = 1u;
    result.LitSampleCount = 1u;
    result.Valid = std::isfinite(result.LeakRatio);
    return result;
}

GILeakRatioResult EvaluateLeakRatioFromImages(std::span<const ColorLinear> darkRoomPixels,
                                              std::span<const ColorLinear> litRoomPixels,
                                              std::span<const uint8_t> darkMask,
                                              std::span<const uint8_t> litMask)
{
    GILeakRatioResult result{};
    const MeanLuminanceStats darkStats = ComputeMaskedMeanLuminance(darkRoomPixels, darkMask);
    const MeanLuminanceStats litStats = ComputeMaskedMeanLuminance(litRoomPixels, litMask);
    if (!darkStats.Valid || !litStats.Valid)
        return result;

    result = EvaluateLeakRatio(darkStats.Mean, litStats.Mean);
    result.DarkSampleCount = darkStats.Count;
    result.LitSampleCount = litStats.Count;
    return result;
}

GITemporalStabilityResult EvaluateTemporalStabilityM4(std::span<const float> frameLuminanceSeries,
                                                      uint32_t width, uint32_t height,
                                                      std::span<const uint8_t> pixelMask)
{
    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(width, height, pixelCount))
        return {};
    if (frameLuminanceSeries.empty() || (frameLuminanceSeries.size() % pixelCount) != 0u)
        return {};
    const size_t frameCount = frameLuminanceSeries.size() / pixelCount;
    if (frameCount < 2u || frameCount > static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
        return {};

    GIM4StreamingAccumulator accum;
    if (!accum.Initialize(width, height, pixelMask))
        return {};
    for (size_t f = 0u; f < frameCount; ++f)
    {
        if (!accum.AddFrame(frameLuminanceSeries.subspan(f * pixelCount, pixelCount)))
            return {};
    }
    return accum.Finalize();
}

GITemporalStabilityResult EvaluateTemporalStabilityFromReadbacks(
    std::span<const GIReferenceReadbackResult> frames, std::span<const uint8_t> pixelMask)
{
    if (frames.size() < 2u)
        return {};
    const uint32_t width = frames[0].Width;
    const uint32_t height = frames[0].Height;
    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(width, height, pixelCount))
        return {};

    for (const GIReferenceReadbackResult& frame : frames)
    {
        if (frame.Width != width || frame.Height != height || frame.Pixels.size() != pixelCount)
            return {};
    }

    GIM4StreamingAccumulator accum;
    if (!accum.Initialize(width, height, pixelMask))
        return {};
    for (const GIReferenceReadbackResult& frame : frames)
    {
        if (!accum.AddFrame(frame.Pixels))
            return {};
    }
    return accum.Finalize();
}

GIRatioMetricResult EvaluateMotionStabilityRatioM4b(double movingFrameDiff,
                                                    double heldStillFrameDiff)
{
    GIRatioMetricResult result{};
    result.Numerator = movingFrameDiff;
    result.Denominator = heldStillFrameDiff;
    if (!std::isfinite(movingFrameDiff) || !std::isfinite(heldStillFrameDiff) ||
        movingFrameDiff < 0.0 || heldStillFrameDiff <= kDenominatorEpsilon)
    {
        return result;
    }
    result.Ratio = movingFrameDiff / heldStillFrameDiff;
    result.Valid = std::isfinite(result.Ratio);
    return result;
}

bool ComputeReprojectedMeanFrameDiff(std::span<const GIMotionFrame> frames, double& outMeanDiff,
                                     uint64_t* outValidSampleCount)
{
    outMeanDiff = 0.0;
    if (outValidSampleCount != nullptr)
        *outValidSampleCount = 0u;
    if (frames.size() < 2u)
        return false;

    const uint32_t width = frames[0].Width;
    const uint32_t height = frames[0].Height;
    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(width, height, pixelCount))
        return false;

    for (size_t f = 0u; f < frames.size(); ++f)
    {
        const GIMotionFrame& frame = frames[f];
        if (frame.Width != width || frame.Height != height || frame.Pixels.size() != pixelCount)
            return false;
        if (f > 0u &&
            (frame.MotionVectors.size() != pixelCount ||
             frame.ValidReprojectionMask.size() != pixelCount))
        {
            return false;
        }
    }

    const double maxPrevX = static_cast<double>(width - 1u);
    const double maxPrevY = static_cast<double>(height - 1u);
    double diffSum = 0.0;
    uint64_t validSamples = 0u;

    for (size_t f = 1u; f < frames.size(); ++f)
    {
        const GIMotionFrame& curr = frames[f];
        const GIMotionFrame& prev = frames[f - 1u];
        for (uint32_t y = 0u; y < height; ++y)
        {
            const size_t rowBase = static_cast<size_t>(y) * width;
            for (uint32_t x = 0u; x < width; ++x)
            {
                const size_t idx = rowBase + x;
                if (curr.ValidReprojectionMask[idx] == 0u)
                    continue;
                const Mathematics::Vector2& mv = curr.MotionVectors[idx];
                if (!std::isfinite(mv.x) || !std::isfinite(mv.y))
                    return false;
                const double prevX = static_cast<double>(x) - static_cast<double>(mv.x);
                const double prevY = static_cast<double>(y) - static_cast<double>(mv.y);
                if (prevX < 0.0 || prevY < 0.0 || prevX > maxPrevX || prevY > maxPrevY)
                    continue;

                const ColorLinear& currColor = curr.Pixels[idx];
                if (!IsFiniteRgb(currColor))
                    return false;
                const double currLuma = ComputeRec709Luminance(currColor);
                double prevLuma = 0.0;
                if (!std::isfinite(currLuma) ||
                    !SampleBilinearLuminance(prev.Pixels, width, height, prevX, prevY, prevLuma))
                {
                    return false;
                }
                diffSum += std::fabs(currLuma - prevLuma);
                ++validSamples;
            }
        }
    }

    if (validSamples == 0u)
        return false;
    outMeanDiff = diffSum / static_cast<double>(validSamples);
    if (outValidSampleCount != nullptr)
        *outValidSampleCount = validSamples;
    return std::isfinite(outMeanDiff);
}

GIRatioMetricResult EvaluateReprojectedMotionStabilityM4b(
    std::span<const GIMotionFrame> movingFrames, std::span<const GIMotionFrame> heldStillFrames)
{
    double movingDiff = 0.0;
    double stillDiff = 0.0;
    uint64_t testValidSamples = 0u;
    uint64_t stillValidSamples = 0u;
    if (!ComputeReprojectedMeanFrameDiff(movingFrames, movingDiff, &testValidSamples) ||
        !ComputeReprojectedMeanFrameDiff(heldStillFrames, stillDiff, &stillValidSamples) ||
        testValidSamples == 0u || stillValidSamples == 0u)
    {
        return {};
    }
    GIRatioMetricResult result = EvaluateMotionStabilityRatioM4b(movingDiff, stillDiff);
    result.TestValidSampleCount = testValidSamples;
    result.StillValidSampleCount = stillValidSamples;
    return result;
}

GIMovingSunStabilityResult EvaluateMovingSunStabilityM4c(
    std::span<const float> frameLuminanceSeries, uint32_t width, uint32_t height,
    double stillM4, uint32_t segmentLength, std::span<const uint8_t> pixelMask)
{
    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(width, height, pixelCount))
        return {};
    if (frameLuminanceSeries.empty() || (frameLuminanceSeries.size() % pixelCount) != 0u)
        return {};
    const size_t frameCount = frameLuminanceSeries.size() / pixelCount;
    if (frameCount < static_cast<size_t>(segmentLength) ||
        frameCount > static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
    {
        return {};
    }

    GIM4cStreamingAccumulator accum;
    if (!accum.Initialize(width, height, segmentLength, pixelMask))
        return {};
    for (size_t f = 0u; f < frameCount; ++f)
    {
        if (!accum.AddFrame(frameLuminanceSeries.subspan(f * pixelCount, pixelCount)))
            return {};
    }
    return accum.Finalize(stillM4);
}

GIMovingSunStabilityResult EvaluateMovingSunStabilityFromReadbacks(
    std::span<const GIReferenceReadbackResult> frames, double stillM4, uint32_t segmentLength,
    std::span<const uint8_t> pixelMask)
{
    if (frames.size() < static_cast<size_t>(segmentLength))
        return {};
    const uint32_t width = frames[0].Width;
    const uint32_t height = frames[0].Height;
    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(width, height, pixelCount))
        return {};

    for (const GIReferenceReadbackResult& frame : frames)
    {
        if (frame.Width != width || frame.Height != height || frame.Pixels.size() != pixelCount)
            return {};
    }

    GIM4cStreamingAccumulator accum;
    if (!accum.Initialize(width, height, segmentLength, pixelMask))
        return {};
    for (const GIReferenceReadbackResult& frame : frames)
    {
        if (!accum.AddFrame(frame.Pixels))
            return {};
    }
    return accum.Finalize(stillM4);
}

GIStepResponseResult EvaluateStepResponseFrames(std::span<const double> postStepSeries,
                                                double baselineVal, double targetVal,
                                                double thresholdFraction)
{
    GIStepResponseResult result{};
    if (postStepSeries.empty() ||
        postStepSeries.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
    {
        return result;
    }
    if (!std::isfinite(baselineVal) || !std::isfinite(targetVal) || !std::isfinite(thresholdFraction))
        return result;
    if (thresholdFraction <= 0.0 || thresholdFraction > 1.0)
        return result;
    const double stepDelta = targetVal - baselineVal;
    if (!std::isfinite(stepDelta) || std::fabs(stepDelta) <= kDenominatorEpsilon)
        return result;

    for (double value : postStepSeries)
    {
        if (!std::isfinite(value))
            return result;
    }

    result.Valid = true;
    for (size_t i = 0u; i < postStepSeries.size(); ++i)
    {
        const double progress = (postStepSeries[i] - baselineVal) / stepDelta;
        if (progress + kBoundaryTolerance >= thresholdFraction)
        {
            result.FramesToThreshold = static_cast<uint32_t>(i + 1u);
            result.ReachedThreshold = true;
            return result;
        }
    }

    result.FramesToThreshold = static_cast<uint32_t>(postStepSeries.size());
    result.ReachedThreshold = false;
    return result;
}

GIStepResponseResult EvaluateStepResponseFromReadbacks(
    std::span<const GIReferenceReadbackResult> postStepFrames, double baselineLuminance,
    double targetLuminance, double thresholdFraction)
{
    if (postStepFrames.empty())
        return {};

    std::vector<double> meanSeries;
    meanSeries.reserve(postStepFrames.size());
    for (const GIReferenceReadbackResult& frame : postStepFrames)
    {
        const MeanLuminanceStats stats = ComputeMaskedMeanLuminance(frame.Pixels, {});
        if (!stats.Valid)
            return {};
        meanSeries.push_back(stats.Mean);
    }
    return EvaluateStepResponseFrames(meanSeries, baselineLuminance, targetLuminance,
                                      thresholdFraction);
}

GICutRecoveryResult EvaluateCutRecoveryM5b(double skyOnlyError,
                                           std::span<const double> postCutM1Series,
                                           double steadyM1)
{
    GICutRecoveryResult result{};
    if (postCutM1Series.empty() ||
        postCutM1Series.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max()))
    {
        return result;
    }
    if (!std::isfinite(skyOnlyError) || !std::isfinite(steadyM1))
        return result;
    if (skyOnlyError < 0.0 || steadyM1 <= kDenominatorEpsilon)
        return result;

    for (double value : postCutM1Series)
    {
        if (!std::isfinite(value) || value < 0.0)
            return result;
    }

    result.Valid = true;
    result.Frame1NotWorseThanSkyOnly = (postCutM1Series[0] <= skyOnlyError + kBoundaryTolerance);

    const double recoveryBound = 2.0 * steadyM1 + kBoundaryTolerance;
    for (size_t i = 0u; i < postCutM1Series.size(); ++i)
    {
        if (postCutM1Series[i] <= recoveryBound)
        {
            result.RecoveryFrames = static_cast<uint32_t>(i + 1u);
            result.ReachedRecovery = true;
            return result;
        }
    }

    result.RecoveryFrames = static_cast<uint32_t>(postCutM1Series.size());
    result.ReachedRecovery = false;
    return result;
}

GICutRecoveryResult EvaluateCutRecoveryFromReadbacks(
    const GIReferenceReadbackResult& skyOnlyBaseline, const GIReferenceReadbackResult& reference,
    std::span<const GIReferenceReadbackResult> postCutFrames, double steadyM1,
    std::span<const uint8_t> pixelMask)
{
    if (postCutFrames.empty())
        return {};
    const GIIrradianceErrorResult skyErr =
        EvaluateIrradianceAgainstReference(skyOnlyBaseline, reference, pixelMask);
    if (!skyErr.Valid)
        return {};

    std::vector<double> m1Series;
    m1Series.reserve(postCutFrames.size());
    for (const GIReferenceReadbackResult& frame : postCutFrames)
    {
        const GIIrradianceErrorResult frameErr =
            EvaluateIrradianceAgainstReference(frame, reference, pixelMask);
        if (!frameErr.Valid)
            return {};
        m1Series.push_back(frameErr.M1LuminanceError);
    }
    return EvaluateCutRecoveryM5b(skyErr.M1LuminanceError, m1Series, steadyM1);
}

GISunLagResult EvaluateSunLagM6(std::span<const float> candidateLuminanceSeries,
                                std::span<const float> referenceLuminanceSeries, uint32_t width,
                                uint32_t height, double degreesPerFrame, uint32_t maxLagFrames,
                                uint32_t tileSize)
{
    GISunLagResult result{};
    if (tileSize == 0u || candidateLuminanceSeries.empty() ||
        candidateLuminanceSeries.size() != referenceLuminanceSeries.size())
    {
        return result;
    }
    if (!std::isfinite(degreesPerFrame) || degreesPerFrame <= 0.0)
        return result;
    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(width, height, pixelCount))
        return result;
    if ((candidateLuminanceSeries.size() % pixelCount) != 0u)
        return result;
    const size_t frameCount = candidateLuminanceSeries.size() / pixelCount;
    if (frameCount <= static_cast<size_t>(maxLagFrames))
        return result;

    for (size_t i = 0u; i < candidateLuminanceSeries.size(); ++i)
    {
        if (!std::isfinite(candidateLuminanceSeries[i]) ||
            !std::isfinite(referenceLuminanceSeries[i]) ||
            referenceLuminanceSeries[i] < 0.0f)
        {
            return result;
        }
    }

    const uint32_t tilesX = 1u + (width - 1u) / tileSize;
    const uint32_t tilesY = 1u + (height - 1u) / tileSize;
    const uint64_t tileCount64 = static_cast<uint64_t>(tilesX) * static_cast<uint64_t>(tilesY);
    if (tileCount64 == 0u ||
        tileCount64 > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()))
    {
        return result;
    }

    const size_t startFrame = static_cast<size_t>(maxLagFrames);
    for (uint32_t ty = 0u; ty < tilesY; ++ty)
    {
        const uint32_t yStart = ty * tileSize;
        const uint32_t yEnd = static_cast<uint32_t>(std::min<uint64_t>(
            static_cast<uint64_t>(yStart) + static_cast<uint64_t>(tileSize), height));
        for (uint32_t tx = 0u; tx < tilesX; ++tx)
        {
            const uint32_t xStart = tx * tileSize;
            const uint32_t xEnd = static_cast<uint32_t>(std::min<uint64_t>(
                static_cast<uint64_t>(xStart) + static_cast<uint64_t>(tileSize), width));
            const uint32_t tileIdx = ty * tilesX + tx;

            bool foundLag = false;
            uint32_t bestLag = 0u;
            double bestResidual = std::numeric_limits<double>::infinity();

            for (uint32_t lag = 0u; lag <= maxLagFrames; ++lag)
            {
                double absDiffSum = 0.0;
                double refSum = 0.0;
                for (size_t f = startFrame; f < frameCount; ++f)
                {
                    const size_t candBase = f * pixelCount;
                    const size_t refBase = (f - static_cast<size_t>(lag)) * pixelCount;
                    for (uint32_t y = yStart; y < yEnd; ++y)
                    {
                        const size_t rowBase = static_cast<size_t>(y) * width;
                        for (uint32_t x = xStart; x < xEnd; ++x)
                        {
                            const size_t p = rowBase + x;
                            const double candVal =
                                static_cast<double>(candidateLuminanceSeries[candBase + p]);
                            const double refVal =
                                static_cast<double>(referenceLuminanceSeries[refBase + p]);
                            absDiffSum += std::fabs(candVal - refVal);
                            refSum += refVal;
                        }
                    }
                }
                if (refSum <= kDenominatorEpsilon)
                    continue;
                const double residualM1 = absDiffSum / refSum;
                if (!foundLag || residualM1 + kResidualTieTolerance < bestResidual)
                {
                    foundLag = true;
                    bestLag = lag;
                    bestResidual = residualM1;
                }
            }

            if (!foundLag)
                continue;

            if (result.EvaluatedTileCount == 0u || bestLag > result.WorstLagFrames)
            {
                result.WorstLagFrames = bestLag;
                result.WorstLagTileIndex = tileIdx;
            }
            if (result.EvaluatedTileCount == 0u || bestResidual > result.WorstPostShiftResidualM1)
            {
                result.WorstPostShiftResidualM1 = bestResidual;
                result.WorstResidualTileIndex = tileIdx;
            }
            ++result.EvaluatedTileCount;
        }
    }

    if (result.EvaluatedTileCount == 0u)
        return result;

    result.MaxLagDegrees = static_cast<double>(result.WorstLagFrames) * degreesPerFrame;
    result.Valid =
        std::isfinite(result.MaxLagDegrees) && std::isfinite(result.WorstPostShiftResidualM1);
    return result;
}

GISunLagResult EvaluateSunLagFromReadbacks(std::span<const GIReferenceReadbackResult> candidateFrames,
                                           std::span<const GIReferenceReadbackResult> referenceFrames,
                                           double degreesPerFrame, uint32_t maxLagFrames,
                                           uint32_t tileSize)
{
    GISunLagResult result{};
    if (tileSize == 0u || candidateFrames.empty() ||
        candidateFrames.size() != referenceFrames.size())
    {
        return result;
    }
    if (!std::isfinite(degreesPerFrame) || degreesPerFrame <= 0.0)
        return result;

    const uint32_t width = candidateFrames[0].Width;
    const uint32_t height = candidateFrames[0].Height;
    size_t pixelCount = 0u;
    if (!ComputeCheckedPixelCount(width, height, pixelCount))
        return result;

    const size_t frameCount = candidateFrames.size();
    if (frameCount <= static_cast<size_t>(maxLagFrames))
        return result;

    for (size_t f = 0u; f < frameCount; ++f)
    {
        const GIReferenceReadbackResult& cand = candidateFrames[f];
        const GIReferenceReadbackResult& ref = referenceFrames[f];
        if (cand.Width != width || cand.Height != height || cand.Pixels.size() != pixelCount ||
            ref.Width != width || ref.Height != height || ref.Pixels.size() != pixelCount)
        {
            return result;
        }
    }

    const uint32_t tilesX = 1u + (width - 1u) / tileSize;
    const uint32_t tilesY = 1u + (height - 1u) / tileSize;
    const uint64_t tileCount64 = static_cast<uint64_t>(tilesX) * static_cast<uint64_t>(tilesY);
    if (tileCount64 == 0u ||
        tileCount64 > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()))
    {
        return result;
    }

    const uint64_t lagCount64 = static_cast<uint64_t>(maxLagFrames) + 1ull;
    if (lagCount64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) / pixelCount ||
        lagCount64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) / tileCount64)
    {
        return result;
    }
    const auto lagCount = static_cast<size_t>(lagCount64);
    const auto tileCount = static_cast<size_t>(tileCount64);

    struct TileLagAccum
    {
        double AbsDiffSum = 0.0;
        double RefSum = 0.0;
    };

    // Bounded ring holds (maxLagFrames + 1) reference frames plus one current candidate frame.
    std::vector<float> refRing(lagCount * pixelCount, 0.0f);
    std::vector<float> candCurr(pixelCount, 0.0f);
    std::vector<TileLagAccum> tileLagSums(tileCount * lagCount);

    for (size_t f = 0u; f < frameCount; ++f)
    {
        const size_t refWriteSlot = f % lagCount;
        if (!ExtractFrameLuminance(candidateFrames[f].Pixels, candCurr.data(), false) ||
            !ExtractFrameLuminance(referenceFrames[f].Pixels,
                                   refRing.data() + refWriteSlot * pixelCount, true))
        {
            return result;
        }
        if (f < static_cast<size_t>(maxLagFrames))
            continue;

        for (uint32_t ty = 0u; ty < tilesY; ++ty)
        {
            const uint32_t yStart = ty * tileSize;
            const uint32_t yEnd = static_cast<uint32_t>(std::min<uint64_t>(
                static_cast<uint64_t>(yStart) + static_cast<uint64_t>(tileSize), height));
            for (uint32_t tx = 0u; tx < tilesX; ++tx)
            {
                const uint32_t xStart = tx * tileSize;
                const uint32_t xEnd = static_cast<uint32_t>(std::min<uint64_t>(
                    static_cast<uint64_t>(xStart) + static_cast<uint64_t>(tileSize), width));
                const uint32_t tileIdx = ty * tilesX + tx;
                const size_t tileLagBase = static_cast<size_t>(tileIdx) * lagCount;

                for (size_t lag = 0u; lag < lagCount; ++lag)
                {
                    const size_t refSlot = (f - lag) % lagCount;
                    const float* refFrame = refRing.data() + refSlot * pixelCount;
                    TileLagAccum& accum = tileLagSums[tileLagBase + lag];
                    for (uint32_t y = yStart; y < yEnd; ++y)
                    {
                        const size_t rowBase = static_cast<size_t>(y) * width;
                        for (uint32_t x = xStart; x < xEnd; ++x)
                        {
                            const size_t p = rowBase + x;
                            const double candVal = static_cast<double>(candCurr[p]);
                            const double refVal = static_cast<double>(refFrame[p]);
                            accum.AbsDiffSum += std::fabs(candVal - refVal);
                            accum.RefSum += refVal;
                        }
                    }
                }
            }
        }
    }

    for (size_t tileIdx = 0u; tileIdx < tileCount; ++tileIdx)
    {
        const size_t tileLagBase = tileIdx * lagCount;
        bool foundLag = false;
        uint32_t bestLag = 0u;
        double bestResidual = std::numeric_limits<double>::infinity();

        for (size_t lag = 0u; lag < lagCount; ++lag)
        {
            const TileLagAccum& accum = tileLagSums[tileLagBase + lag];
            if (accum.RefSum <= kDenominatorEpsilon)
                continue;
            const double residualM1 = accum.AbsDiffSum / accum.RefSum;
            if (!foundLag || residualM1 + kResidualTieTolerance < bestResidual)
            {
                foundLag = true;
                bestLag = static_cast<uint32_t>(lag);
                bestResidual = residualM1;
            }
        }

        if (!foundLag)
            continue;

        const auto tileIdx32 = static_cast<uint32_t>(tileIdx);
        if (result.EvaluatedTileCount == 0u || bestLag > result.WorstLagFrames)
        {
            result.WorstLagFrames = bestLag;
            result.WorstLagTileIndex = tileIdx32;
        }
        if (result.EvaluatedTileCount == 0u || bestResidual > result.WorstPostShiftResidualM1)
        {
            result.WorstPostShiftResidualM1 = bestResidual;
            result.WorstResidualTileIndex = tileIdx32;
        }
        ++result.EvaluatedTileCount;
    }

    if (result.EvaluatedTileCount == 0u)
        return result;

    result.MaxLagDegrees = static_cast<double>(result.WorstLagFrames) * degreesPerFrame;
    result.Valid =
        std::isfinite(result.MaxLagDegrees) && std::isfinite(result.WorstPostShiftResidualM1);
    return result;
}

GIMemoryBudgetResult EvaluateMemoryBudget(uint64_t viewTotalBytes, uint64_t raySceneOnlyBytes,
                                          GIGateTier tier, GIGateResolutionSize resolutionSize)
{
    const GIGateThresholds thresholds = GetGIGateThresholds(GIGateConfig{tier, resolutionSize});
    GIMemoryBudgetResult result{};
    result.ViewTotalMiB = static_cast<double>(viewTotalBytes) / kBytesPerMiB;
    result.RaySceneOnlyMiB = static_cast<double>(raySceneOnlyBytes) / kBytesPerMiB;
    result.ViewTotalLimitMiB = thresholds.M8MemoryMiB;
    result.RaySceneOnlyLimitMiB = thresholds.M8bRaySceneOnlyMiB;
    result.M8Passed = (result.ViewTotalMiB <= result.ViewTotalLimitMiB + kBoundaryTolerance);
    result.M8bPassed = (result.RaySceneOnlyMiB <= result.RaySceneOnlyLimitMiB + kBoundaryTolerance);
    result.AllPassed = result.M8Passed && result.M8bPassed;
    return result;
}

GIFallbackShareResult EvaluateFallbackShareM10(uint64_t fallbackFragments, uint64_t totalFragments,
                                               GIGateTier tier)
{
    GIFallbackShareResult result{};
    result.FallbackFragments = fallbackFragments;
    result.TotalFragments = totalFragments;
    if (totalFragments == 0u || fallbackFragments > totalFragments)
        return result;

    const GIGateThresholds thresholds = GetGIGateThresholds(GIGateConfig{tier});
    result.FallbackShare = static_cast<double>(fallbackFragments) / static_cast<double>(totalFragments);
    result.NeedsFragmentFallbackTest = (result.FallbackShare > thresholds.M10FallbackWarnThreshold);
    result.Valid = std::isfinite(result.FallbackShare);
    return result;
}

GIGatherNoisePrediction EvaluateGatherArmNoisePrediction(
    const GITemporalStabilityResult& singleFrameStats, uint32_t temporalHistoryCap,
    GIGateTier tier)
{
    GIGatherNoisePrediction result{};
    if (temporalHistoryCap == 0u || !singleFrameStats.Valid)
        return result;

    const GIGateThresholds thresholds = GetGIGateThresholds(GIGateConfig{tier});
    const double varianceDivisor =
        static_cast<double>(2ull * static_cast<uint64_t>(temporalHistoryCap) - 1ull);
    const double reductionFactor = 1.0 / std::sqrt(varianceDivisor);

    result.SingleFrameRelativeStdDevP95 = singleFrameStats.Percentile95;
    result.EmaReductionFactor = reductionFactor;
    result.PredictedM4 = singleFrameStats.Percentile95 * reductionFactor;
    result.TierM4Limit = thresholds.M4Max;
    result.PruneLimit = kPruneMultiplier * thresholds.M4Max;
    result.ValidPixelCount = singleFrameStats.ValidPixelCount;
    result.RealizationCount = singleFrameStats.FrameCount;
    result.PassesGate = (result.PredictedM4 <= result.TierM4Limit + kBoundaryTolerance);
    result.ExceedsPruneLimit = (result.PredictedM4 > result.PruneLimit);
    result.Valid = std::isfinite(result.PredictedM4);
    return result;
}

GIGatherNoisePrediction EvaluateGatherArmNoisePrediction(std::span<const float> singleFrameSamples,
                                                         uint32_t width, uint32_t height,
                                                         std::span<const uint8_t> pixelMask,
                                                         uint32_t temporalHistoryCap,
                                                         GIGateTier tier)
{
    if (temporalHistoryCap == 0u)
        return {};
    const GITemporalStabilityResult singleFrameStats =
        EvaluateTemporalStabilityM4(singleFrameSamples, width, height, pixelMask);
    return EvaluateGatherArmNoisePrediction(singleFrameStats, temporalHistoryCap, tier);
}

GIGatherNoisePrediction PredictGatherArmNoiseFromReadbacks(
    std::span<const GIReferenceReadbackResult> singleFrameRealizations, uint32_t temporalHistoryCap,
    GIGateTier tier, std::span<const uint8_t> pixelMask)
{
    if (temporalHistoryCap == 0u)
        return {};
    const GITemporalStabilityResult singleFrameStats =
        EvaluateTemporalStabilityFromReadbacks(singleFrameRealizations, pixelMask);
    return EvaluateGatherArmNoisePrediction(singleFrameStats, temporalHistoryCap, tier);
}

GIGateReport EvaluateGIGateReport(const GIGateSample& sample, const GIGateConfig& config)
{
    GIGateReport report{};
    report.Config = config;
    report.Thresholds = GetGIGateThresholds(config);
    const GIGateThresholds& limits = report.Thresholds;

    if (sample.Irradiance.has_value())
    {
        const GIIrradianceErrorResult& err = *sample.Irradiance;
        RecordCheckStatus(report, report.M1,
                          (err.Valid && IsFiniteNonNegative(err.M1LuminanceError) &&
                           err.M1LuminanceError <= limits.M1Max + kBoundaryTolerance)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
        RecordCheckStatus(report, report.M1c,
                          (err.Valid && IsFiniteNonNegative(err.M1cChromaError) &&
                           err.M1cChromaError <= limits.M1cMax + kBoundaryTolerance)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
        RecordCheckStatus(report, report.M2,
                          (err.Valid && std::isfinite(err.M2EnergyRatio) &&
                           err.M2EnergyRatio >= limits.M2Min - kBoundaryTolerance &&
                           err.M2EnergyRatio <= limits.M2Max + kBoundaryTolerance)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
    }

    if (sample.ThinWallLeak.has_value())
    {
        const GILeakRatioResult& leak = *sample.ThinWallLeak;
        if (!leak.Valid || !IsFiniteNonNegative(leak.LeakRatio))
        {
            RecordCheckStatus(report, report.M3ThinWall, GIGateCheckStatus::Failed);
        }
        else if (limits.M3ThinWallMax.has_value())
        {
            RecordCheckStatus(report, report.M3ThinWall,
                              (leak.LeakRatio <= *limits.M3ThinWallMax + kBoundaryTolerance)
                                  ? GIGateCheckStatus::Passed
                                  : GIGateCheckStatus::Failed);
        }
        else
        {
            RecordCheckStatus(report, report.M3ThinWall, GIGateCheckStatus::ReportedOnly);
        }
    }

    if (sample.ThickWallLeak.has_value())
    {
        const GILeakRatioResult& leak = *sample.ThickWallLeak;
        RecordCheckStatus(report, report.M3ThickWall,
                          (leak.Valid && IsFiniteNonNegative(leak.LeakRatio) &&
                           leak.LeakRatio <= limits.M3ThickWallMax + kBoundaryTolerance)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
    }

    if (sample.CellLeak.has_value())
    {
        const GILeakRatioResult& leak = *sample.CellLeak;
        if (!leak.Valid || !IsFiniteNonNegative(leak.LeakRatio))
        {
            RecordCheckStatus(report, report.M3c, GIGateCheckStatus::Failed);
        }
        else if (limits.M3cMax.has_value())
        {
            RecordCheckStatus(report, report.M3c,
                              (leak.LeakRatio <= *limits.M3cMax + kBoundaryTolerance)
                                  ? GIGateCheckStatus::Passed
                                  : GIGateCheckStatus::Failed);
        }
        else
        {
            RecordCheckStatus(report, report.M3c, GIGateCheckStatus::ReportedOnly);
        }
    }

    if (sample.TemporalStability.has_value())
    {
        const GITemporalStabilityResult& m4 = *sample.TemporalStability;
        RecordCheckStatus(report, report.M4,
                          (m4.Valid && m4.FrameCount >= limits.M4WindowFrames &&
                           IsFiniteNonNegative(m4.Percentile95) &&
                           m4.Percentile95 <= limits.M4Max + kBoundaryTolerance)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
    }

    if (sample.MotionStability.has_value())
    {
        const GIRatioMetricResult& m4b = *sample.MotionStability;
        RecordCheckStatus(report, report.M4b,
                          (m4b.Valid && IsFiniteNonNegative(m4b.Ratio) &&
                           m4b.Ratio <= limits.M4bMaxRatio + kBoundaryTolerance)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
    }

    if (sample.MovingSunStability.has_value())
    {
        const GIMovingSunStabilityResult& m4c = *sample.MovingSunStability;
        RecordCheckStatus(report, report.M4c,
                          (m4c.Valid && IsFiniteNonNegative(m4c.RatioToStillM4) &&
                           m4c.RatioToStillM4 <= limits.M4cMaxRatio + kBoundaryTolerance)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
    }

    if (sample.FirstBounceResponse.has_value())
    {
        const GIStepResponseResult& m5 = *sample.FirstBounceResponse;
        RecordCheckStatus(report, report.M5,
                          (m5.Valid && m5.ReachedThreshold &&
                           m5.FramesToThreshold <= limits.M5FirstBounceMaxFrames)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
    }

    if (sample.AllBouncesResponse.has_value())
    {
        const GIStepResponseResult& m5c = *sample.AllBouncesResponse;
        RecordCheckStatus(report, report.M5c,
                          (m5c.Valid && m5c.ReachedThreshold &&
                           m5c.FramesToThreshold <= limits.M5cAllBouncesMaxFrames)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
    }

    if (sample.CutRecovery.has_value())
    {
        const GICutRecoveryResult& m5b = *sample.CutRecovery;
        RecordCheckStatus(report, report.M5b,
                          (m5b.Valid && m5b.Frame1NotWorseThanSkyOnly && m5b.ReachedRecovery &&
                           m5b.RecoveryFrames <= limits.M5bCutRecoveryMaxFrames)
                              ? GIGateCheckStatus::Passed
                              : GIGateCheckStatus::Failed);
    }

    if (sample.SunLagFastDay.has_value())
    {
        const GISunLagResult& m6 = *sample.SunLagFastDay;
        const bool ok = m6.Valid && IsFiniteNonNegative(m6.MaxLagDegrees) &&
                        IsFiniteNonNegative(m6.WorstPostShiftResidualM1) &&
                        m6.MaxLagDegrees <= limits.M6FastDayMaxDegrees + kBoundaryTolerance &&
                        m6.WorstPostShiftResidualM1 <= limits.M1Max + kBoundaryTolerance;
        RecordCheckStatus(report, report.M6FastDay,
                          ok ? GIGateCheckStatus::Passed : GIGateCheckStatus::Failed);
    }

    if (sample.SunLagSlowDay.has_value())
    {
        const GISunLagResult& m6 = *sample.SunLagSlowDay;
        const bool ok = m6.Valid && IsFiniteNonNegative(m6.MaxLagDegrees) &&
                        IsFiniteNonNegative(m6.WorstPostShiftResidualM1) &&
                        m6.MaxLagDegrees <= limits.M6SlowDayMaxDegrees + kBoundaryTolerance &&
                        m6.WorstPostShiftResidualM1 <= limits.M1Max + kBoundaryTolerance;
        RecordCheckStatus(report, report.M6SlowDay,
                          ok ? GIGateCheckStatus::Passed : GIGateCheckStatus::Failed);
    }

    if (sample.StillGpuTimeMs.has_value())
    {
        const double ms = *sample.StillGpuTimeMs;
        const bool ok = IsFiniteNonNegative(ms) && ms <= limits.M7StillMs + kBoundaryTolerance;
        RecordCheckStatus(report, report.M7Still,
                          ok ? GIGateCheckStatus::Passed : GIGateCheckStatus::Failed);
    }

    if (sample.AnimatedDayGpuTimeMs.has_value())
    {
        const double ms = *sample.AnimatedDayGpuTimeMs;
        const bool ok =
            IsFiniteNonNegative(ms) && ms <= limits.M7AnimatedDayMs + kBoundaryTolerance;
        RecordCheckStatus(report, report.M7AnimatedDay,
                          ok ? GIGateCheckStatus::Passed : GIGateCheckStatus::Failed);
    }

    if (sample.MemoryUsage.has_value())
    {
        const GIGateResolutionSize effectiveResolutionSize =
            UsesHalfResolutionMemory(config) ? GIGateResolutionSize::Half
                                             : GIGateResolutionSize::Quarter;
        report.MemoryBudget = EvaluateMemoryBudget(sample.MemoryUsage->ViewTotalBytes,
                                                   sample.MemoryUsage->RaySceneOnlyBytes,
                                                   config.Tier, effectiveResolutionSize);
        RecordCheckStatus(report, report.M8,
                          report.MemoryBudget.M8Passed ? GIGateCheckStatus::Passed
                                                       : GIGateCheckStatus::Failed);
        RecordCheckStatus(report, report.M8b,
                          report.MemoryBudget.M8bPassed ? GIGateCheckStatus::Passed
                                                        : GIGateCheckStatus::Failed);
    }

    if (sample.SmallEmitterNoise.has_value())
    {
        const double noise = *sample.SmallEmitterNoise;
        if (!IsFiniteNonNegative(noise))
        {
            RecordCheckStatus(report, report.M9, GIGateCheckStatus::Failed);
        }
        else if (config.Tier == GIGateTier::T3 && config.Preset == GIGatePreset::High)
        {
            RecordCheckStatus(report, report.M9,
                              (noise <= limits.M9SmallEmitterHighPresetMax + kBoundaryTolerance)
                                  ? GIGateCheckStatus::Passed
                                  : GIGateCheckStatus::Failed);
        }
        else
        {
            RecordCheckStatus(report, report.M9, GIGateCheckStatus::ReportedOnly);
        }
    }

    if (sample.FallbackCounts.has_value())
    {
        report.FallbackShare = EvaluateFallbackShareM10(sample.FallbackCounts->FallbackFragments,
                                                        sample.FallbackCounts->TotalFragments,
                                                        config.Tier);
        if (!report.FallbackShare.Valid)
        {
            RecordCheckStatus(report, report.M10, GIGateCheckStatus::Failed);
        }
        else
        {
            RecordCheckStatus(report, report.M10, GIGateCheckStatus::ReportedOnly);
        }
    }

    report.AllPassed = (report.EvaluatedCount > 0u && report.FailedCount == 0u);
    return report;
}

}  // namespace GameEngine::Engine::Renderer
