#pragma once

#include "Engine/Rendering/GIReferencePathTracer.h"
#include "Mathematics/Vector2.h"
#include "Types/Color.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{

/// Quality tier for GI validation budgets and gate thresholds.
enum class GIGateTier : uint8_t
{
    T0 = 0,
    T1 = 1,
    T2 = 2,
    T3 = 3,
};

/// Per-pixel gather contract resolution size.
/// Keys the M8 memory limit on T3 (344 MiB at quarter size, 416 MiB at half size).
enum class GIGateResolutionSize : uint8_t
{
    Quarter = 0,
    Half = 1,
};

/// Quality preset within a tier.
/// On T3, High runs at half size (M8 = 416 MiB), sets M7 to 4.0 ms (4.10 ms animated day),
/// and enables the M9 <= 2% small-emitter noise gate.
enum class GIGatePreset : uint8_t
{
    Standard = 0,
    High = 1,
};

/// Configuration selecting a tier budget column from GI design sections 0.2, 2.17, and 5.1.
struct GIGateConfig
{
    GIGateTier Tier = GIGateTier::T3;
    GIGateResolutionSize ResolutionSize = GIGateResolutionSize::Quarter;
    /// True when the T3 half-resolution standard fork of design 2.17 applies (M7 = 2.9 / 3.0 ms).
    bool HalfResFork = false;
    GIGatePreset Preset = GIGatePreset::Standard;
};

/// Evaluation outcome of a single GI gate check.
enum class GIGateCheckStatus : uint8_t
{
    NotEvaluated = 0,
    Passed = 1,
    Failed = 2,
    ReportedOnly = 3,
};

/// Per-tier GI quality, stability, responsiveness, frame-time, and memory budgets.
struct GIGateThresholds
{
    double M1Max = 0.0;
    double M1cMax = 0.0;
    double M2Min = 0.0;
    double M2Max = 0.0;
    /// Empty when thin-wall (5 cm) leak is report-only on this tier.
    std::optional<double> M3ThinWallMax;
    double M3ThickWallMax = 0.0;
    /// Empty when this tier has no world radiance cells.
    std::optional<double> M3cMax;
    double M4Max = 0.0;
    uint32_t M4WindowFrames = 0u;
    double M4bMaxRatio = 0.0;
    double M4cMaxRatio = 0.0;
    uint32_t M5FirstBounceMaxFrames = 0u;
    uint32_t M5cAllBouncesMaxFrames = 0u;
    uint32_t M5bCutRecoveryMaxFrames = 0u;
    double M6FastDayMaxDegrees = 0.0;
    double M6SlowDayMaxDegrees = 0.0;
    double M7StillMs = 0.0;
    double M7AnimatedDayMs = 0.0;
    double M8MemoryMiB = 0.0;
    double M8bRaySceneOnlyMiB = 0.0;
    double M9SmallEmitterHighPresetMax = 0.0;
    double M10FallbackWarnThreshold = 0.0;
};

/// Luminance error (M1), opponent-chroma error (M1c), and energy ratio (M2) against a reference.
struct GIIrradianceErrorResult
{
    double M1LuminanceError = 0.0;
    double M1cChromaError = 0.0;
    double M2EnergyRatio = 0.0;
    double CandidateLuminanceSum = 0.0;
    double ReferenceLuminanceSum = 0.0;
    uint64_t ValidPixelCount = 0u;
    uint64_t NonFinitePixelCount = 0u;
    bool Valid = false;
};

/// Sealed dark-room to lit-room irradiance leak ratio (M3 / M3c).
struct GILeakRatioResult
{
    double LeakRatio = 0.0;
    double DarkRoomMean = 0.0;
    double LitRoomMean = 0.0;
    uint64_t DarkSampleCount = 0u;
    uint64_t LitSampleCount = 0u;
    bool Valid = false;
};

/// Temporal relative standard deviation summary across frames (M4).
struct GITemporalStabilityResult
{
    double Percentile95 = 0.0;
    double MaxRelativeStdDev = 0.0;
    double MeanRelativeStdDev = 0.0;
    uint64_t ValidPixelCount = 0u;
    uint32_t FrameCount = 0u;
    bool Valid = false;
};

/// One frame in a camera-motion sequence for reprojected M4b evaluation.
/// Motion vector convention: `MotionVectors[y * Width + x] = (x_curr - x_prev, y_curr - y_prev)`
/// in pixel units, so pixel `(x, y)` reprojects to `(x - mv.x, y - mv.y)` in the previous frame.
/// `MotionVectors` and `ValidReprojectionMask` are required on every frame after index 0; index 0
/// may leave them empty. `ValidReprojectionMask` (non-zero = included) must exclude both
/// current-frame disoccluded pixels and pixels whose previous-frame 2x2 bilinear sample footprint
/// crosses a depth discontinuity so fractional motion never blends across a hard depth edge.
struct GIMotionFrame
{
    uint32_t Width = 0u;
    uint32_t Height = 0u;
    std::span<const ColorLinear> Pixels;
    std::span<const Mathematics::Vector2> MotionVectors;
    std::span<const uint8_t> ValidReprojectionMask;
};

/// Ratio of a candidate stability metric to a held-still baseline (M4b).
struct GIRatioMetricResult
{
    double Ratio = 0.0;
    double Numerator = 0.0;
    double Denominator = 0.0;
    uint64_t TestValidSampleCount = 0u;
    uint64_t StillValidSampleCount = 0u;
    bool Valid = false;
};

/// Piecewise linearly detrended temporal stability relative to still M4 (M4c).
struct GIMovingSunStabilityResult
{
    double DetrendedPercentile95 = 0.0;
    double RatioToStillM4 = 0.0;
    uint32_t SegmentCount = 0u;
    uint64_t ValidPixelCount = 0u;
    bool Valid = false;
};

/// Frame count required for a signal to cross a target fraction of a step (M5 / M5c).
struct GIStepResponseResult
{
    uint32_t FramesToThreshold = 0u;
    bool ReachedThreshold = false;
    bool Valid = false;
};

/// Far-cut frame-1 error bound and recovery frame count to within 2x steady M1 (M5b).
struct GICutRecoveryResult
{
    bool Frame1NotWorseThanSkyOnly = false;
    uint32_t RecoveryFrames = 0u;
    bool ReachedRecovery = false;
    bool Valid = false;
};

/// Worst-tile animated-sun lag in degrees and worst per-pixel post-shift residual M1 (M6).
struct GISunLagResult
{
    double MaxLagDegrees = 0.0;
    uint32_t WorstLagFrames = 0u;
    uint32_t WorstLagTileIndex = 0u;
    double WorstPostShiftResidualM1 = 0.0;
    uint32_t WorstResidualTileIndex = 0u;
    uint32_t EvaluatedTileCount = 0u;
    bool Valid = false;
};

/// Per-view total GI memory (M8) and GI-only ray-scene memory (M8b) budget evaluation.
struct GIMemoryBudgetResult
{
    double ViewTotalMiB = 0.0;
    double RaySceneOnlyMiB = 0.0;
    double ViewTotalLimitMiB = 0.0;
    double RaySceneOnlyLimitMiB = 0.0;
    bool M8Passed = false;
    bool M8bPassed = false;
    bool AllPassed = false;
};

/// Share of shaded fragments falling back to the coarse volume (M10).
struct GIFallbackShareResult
{
    double FallbackShare = 0.0;
    uint64_t FallbackFragments = 0u;
    uint64_t TotalFragments = 0u;
    bool NeedsFragmentFallbackTest = false;
    bool Valid = false;
};

/// Predicted temporal M4 stability from single-frame variance and EMA history cap N.
struct GIGatherNoisePrediction
{
    double SingleFrameRelativeStdDevP95 = 0.0;
    double PredictedM4 = 0.0;
    double EmaReductionFactor = 0.0;
    double TierM4Limit = 0.0;
    double PruneLimit = 0.0;
    uint64_t ValidPixelCount = 0u;
    uint32_t RealizationCount = 0u;
    bool PassesGate = false;
    bool ExceedsPruneLimit = false;
    bool Valid = false;
};

/// Measured memory byte counts for M8 and M8b gate evaluation.
struct GIMemoryUsageSample
{
    uint64_t ViewTotalBytes = 0u;
    uint64_t RaySceneOnlyBytes = 0u;
};

/// Measured fragment counts for M10 fallback-share evaluation.
struct GIFallbackCountsSample
{
    uint64_t FallbackFragments = 0u;
    uint64_t TotalFragments = 0u;
};

/// Collection of measured GI gate inputs evaluated together against a tier's thresholds.
struct GIGateSample
{
    std::optional<GIIrradianceErrorResult> Irradiance;
    std::optional<GILeakRatioResult> ThinWallLeak;
    std::optional<GILeakRatioResult> ThickWallLeak;
    std::optional<GILeakRatioResult> CellLeak;
    std::optional<GITemporalStabilityResult> TemporalStability;
    std::optional<GIRatioMetricResult> MotionStability;
    std::optional<GIMovingSunStabilityResult> MovingSunStability;
    std::optional<GIStepResponseResult> FirstBounceResponse;
    std::optional<GIStepResponseResult> AllBouncesResponse;
    std::optional<GICutRecoveryResult> CutRecovery;
    std::optional<GISunLagResult> SunLagFastDay;
    std::optional<GISunLagResult> SunLagSlowDay;
    std::optional<double> StillGpuTimeMs;
    std::optional<double> AnimatedDayGpuTimeMs;
    std::optional<GIMemoryUsageSample> MemoryUsage;
    std::optional<double> SmallEmitterNoise;
    std::optional<GIFallbackCountsSample> FallbackCounts;
};

/// Structured pass/fail report across all evaluated GI gate measures.
struct GIGateReport
{
    GIGateConfig Config{};
    GIGateThresholds Thresholds{};
    GIGateCheckStatus M1 = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M1c = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M2 = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M3ThinWall = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M3ThickWall = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M3c = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M4 = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M4b = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M4c = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M5 = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M5c = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M5b = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M6FastDay = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M6SlowDay = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M7Still = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M7AnimatedDay = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M8 = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M8b = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M9 = GIGateCheckStatus::NotEvaluated;
    GIGateCheckStatus M10 = GIGateCheckStatus::NotEvaluated;
    GIMemoryBudgetResult MemoryBudget{};
    GIFallbackShareResult FallbackShare{};
    uint32_t EvaluatedCount = 0u;
    uint32_t PassedCount = 0u;
    uint32_t FailedCount = 0u;
    uint32_t ReportedOnlyCount = 0u;
    bool AllPassed = false;
};

/// Streaming O(pixelCount) Welford accumulator for M4 temporal stability.
/// Accepts one frame at a time so 640-1,280 frames at 2560x1440 fit in ~56 MiB.
class GIM4StreamingAccumulator
{
  public:
    GIM4StreamingAccumulator() = default;

    /// Initializes per-pixel Welford state for a `width` x `height` frame and optional mask.
    bool Initialize(uint32_t width, uint32_t height, std::span<const uint8_t> pixelMask = {});

    /// Accumulates one linear luminance frame (`width * height` floats).
    bool AddFrame(std::span<const float> frameLuminance);

    /// Accumulates one linear RGB frame (`width * height` pixels) using Rec.709 luminance.
    bool AddFrame(std::span<const ColorLinear> framePixels);

    /// Finalizes the 95th-percentile temporal relative standard deviation across accumulated frames.
    GITemporalStabilityResult Finalize() const;

    uint32_t GetFrameCount() const { return m_FrameCount; }
    bool IsValid() const { return m_Initialized && !m_Invalidated; }

  private:
    bool ValidateAddFrame(size_t inputSize);

    uint32_t m_Width = 0u;
    uint32_t m_Height = 0u;
    size_t m_PixelCount = 0u;
    uint32_t m_FrameCount = 0u;
    bool m_Initialized = false;
    bool m_Invalidated = false;
    std::vector<uint8_t> m_PixelMask;
    std::vector<double> m_Mean;
    std::vector<double> m_M2;
};

/// Streaming O(pixelCount) piecewise-OLS accumulator for M4c moving-sun stability.
/// Accumulates bivariate Welford statistics per `segmentLength`-frame block one frame at a time.
class GIM4cStreamingAccumulator
{
  public:
    GIM4cStreamingAccumulator() = default;

    /// Initializes per-pixel segment accumulators for `width` x `height` frames and `segmentLength` >= 3.
    bool Initialize(uint32_t width, uint32_t height, uint32_t segmentLength = 64u,
                    std::span<const uint8_t> pixelMask = {});

    /// Accumulates one linear luminance frame (`width * height` floats).
    bool AddFrame(std::span<const float> frameLuminance);

    /// Accumulates one linear RGB frame (`width * height` pixels) using Rec.709 luminance.
    bool AddFrame(std::span<const ColorLinear> framePixels);

    /// Finalizes detrended P95 residual noise across all completed segments relative to `stillM4`.
    GIMovingSunStabilityResult Finalize(double stillM4) const;

    uint32_t GetFrameCount() const { return m_FrameCount; }
    uint32_t GetCompletedSegmentCount() const { return m_CompletedSegments; }
    bool IsValid() const { return m_Initialized && !m_Invalidated; }

  private:
    struct PixelSegmentState
    {
        double TotalSum = 0.0;
        double TotalSsr = 0.0;
        double SegMean = 0.0;
        double SegM2 = 0.0;
        double SegCov = 0.0;
    };

    bool ValidateAddFrame(size_t inputSize);
    void UpdatePixel(size_t index, double value, double invNextStep, double deltaTPrev);
    void FinishFrame();

    uint32_t m_Width = 0u;
    uint32_t m_Height = 0u;
    size_t m_PixelCount = 0u;
    uint32_t m_SegmentLength = 64u;
    uint32_t m_FrameInSegment = 0u;
    uint32_t m_FrameCount = 0u;
    uint32_t m_CompletedSegments = 0u;
    double m_VarT = 0.0;
    bool m_Initialized = false;
    bool m_Invalidated = false;
    std::vector<uint8_t> m_PixelMask;
    std::vector<PixelSegmentState> m_Pixels;
};

// Bars from the GI design (gi-after-release-design.md), section 5.1; each is an assumption of that table.
// T3 High preset M7 (4.0 ms still / 4.10 ms animated day) and half-size M8 (416 MiB) come from sections 0.2 and 2.17.
// T1 and T0 M7AnimatedDayMs copy their still values (2.5 ms and 1.5 ms; section 2.17).
GIGateThresholds GetGIGateThresholds(const GIGateConfig& config);

/// Computes Rec.709 luminance error (M1), opponent-chroma (R-Y, B-Y) L1 error (M1c), and energy ratio (M2).
/// An empty `pixelMask` includes every pixel; any non-finite included pixel invalidates the result.
GIIrradianceErrorResult EvaluateIrradianceError(std::span<const ColorLinear> candidateRgb,
                                                std::span<const ColorLinear> referenceRgb,
                                                std::span<const uint8_t> pixelMask = {});

/// Validates matching readback dimensions and evaluates M1, M1c, and M2 against `reference`.
GIIrradianceErrorResult EvaluateIrradianceAgainstReference(
    const GIReferenceReadbackResult& candidate, const GIReferenceReadbackResult& reference,
    std::span<const uint8_t> pixelMask = {});

/// Computes the mean of per-point relative luminance errors: mean_i(|Y_cand[i] - Y_ref[i]| / Y_ref[i]).
/// Returns NaN when inputs are empty, mismatched, non-finite, or any point has non-positive reference luminance.
double EvaluateAirPointMeanRelativeError(std::span<const ColorLinear> candidatePoints,
                                         std::span<const ColorLinear> referencePoints);

/// Computes the dark-room to lit-room leak ratio from room mean luminances.
GILeakRatioResult EvaluateLeakRatio(double darkRoomMean, double litRoomMean);

/// Computes the dark-room to lit-room leak ratio from linear RGB image buffers and optional pixel masks.
GILeakRatioResult EvaluateLeakRatioFromImages(std::span<const ColorLinear> darkRoomPixels,
                                              std::span<const ColorLinear> litRoomPixels,
                                              std::span<const uint8_t> darkMask = {},
                                              std::span<const uint8_t> litMask = {});

/// Computes 95th-percentile temporal relative standard deviation (stddev / mean) across frame-major luminance frames.
GITemporalStabilityResult EvaluateTemporalStabilityM4(std::span<const float> frameLuminanceSeries,
                                                      uint32_t width, uint32_t height,
                                                      std::span<const uint8_t> pixelMask = {});

/// Streams readback frames through `GIM4StreamingAccumulator` to compute M4 without packing all frames at once.
GITemporalStabilityResult EvaluateTemporalStabilityFromReadbacks(
    std::span<const GIReferenceReadbackResult> frames, std::span<const uint8_t> pixelMask = {});

/// Computes the ratio of a reprojected moving-camera frame difference to a held-still baseline (M4b).
GIRatioMetricResult EvaluateMotionStabilityRatioM4b(double movingFrameDiff,
                                                    double heldStillFrameDiff);

/// Computes mean absolute luminance difference between each frame and the bilinearly reprojected
/// previous frame over valid in-bounds pixels selected by `GIMotionFrame::ValidReprojectionMask`.
bool ComputeReprojectedMeanFrameDiff(std::span<const GIMotionFrame> frames, double& outMeanDiff,
                                     uint64_t* outValidSampleCount = nullptr);

/// Computes M4b as the ratio of reprojected consecutive frame difference on `movingFrames`
/// to reprojected consecutive frame difference on `heldStillFrames`, reporting both valid sample counts.
GIRatioMetricResult EvaluateReprojectedMotionStabilityM4b(
    std::span<const GIMotionFrame> movingFrames, std::span<const GIMotionFrame> heldStillFrames);

/// Fits an ordinary least-squares line per `segmentLength`-frame block and compares 95th-percentile residual noise to `stillM4`.
GIMovingSunStabilityResult EvaluateMovingSunStabilityM4c(
    std::span<const float> frameLuminanceSeries, uint32_t width, uint32_t height,
    double stillM4, uint32_t segmentLength = 64u, std::span<const uint8_t> pixelMask = {});

/// Streams readback frames through `GIM4cStreamingAccumulator` to compute M4c without packing all frames at once.
GIMovingSunStabilityResult EvaluateMovingSunStabilityFromReadbacks(
    std::span<const GIReferenceReadbackResult> frames, double stillM4, uint32_t segmentLength = 64u,
    std::span<const uint8_t> pixelMask = {});

/// Evaluates step-response frames (M5 / M5c).
/// `postStepSeries[0]` is frame 1 after the step event (`baselineVal` is the pre-step frame 0 value).
/// Returns the 1-based frame count (`index + 1`) where `postStepSeries` first reaches `thresholdFraction`
/// of `(targetVal - baselineVal)`.
GIStepResponseResult EvaluateStepResponseFrames(std::span<const double> postStepSeries,
                                                double baselineVal, double targetVal,
                                                double thresholdFraction = 0.90);

/// Evaluates step-response frames (M5 / M5c) from the mean luminance of sequential post-step readbacks.
/// `postStepFrames[0]` is frame 1 after the step event.
GIStepResponseResult EvaluateStepResponseFromReadbacks(
    std::span<const GIReferenceReadbackResult> postStepFrames, double baselineLuminance,
    double targetLuminance, double thresholdFraction = 0.90);

/// Evaluates far-cut recovery (M5b).
/// `postCutM1Series[0]` is frame 1 after the cut. Verifies `postCutM1Series[0] <= skyOnlyError`
/// and returns the 1-based frame count (`index + 1`) where M1 first reaches `<= 2 * steadyM1`.
GICutRecoveryResult EvaluateCutRecoveryM5b(double skyOnlyError,
                                           std::span<const double> postCutM1Series,
                                           double steadyM1);

/// Evaluates far-cut frame-1 error and recovery frames (M5b) from sequential post-cut readbacks.
/// `postCutFrames[0]` is frame 1 after the cut.
GICutRecoveryResult EvaluateCutRecoveryFromReadbacks(
    const GIReferenceReadbackResult& skyOnlyBaseline, const GIReferenceReadbackResult& reference,
    std::span<const GIReferenceReadbackResult> postCutFrames, double steadyM1,
    std::span<const uint8_t> pixelMask = {});

/// Finds each `tileSize` x `tileSize` tile's best-fit lag in [0, `maxLagFrames`] over frame-major
/// per-pixel luminance frames (`frames * width * height`) and reports worst lag and worst per-pixel
/// post-shift residual M1 (`sum_{f, p in tile} |Y_cand(f, p) - Y_ref(f - lag, p)| / sum Y_ref`).
GISunLagResult EvaluateSunLagM6(std::span<const float> candidateLuminanceSeries,
                                std::span<const float> referenceLuminanceSeries, uint32_t width,
                                uint32_t height, double degreesPerFrame, uint32_t maxLagFrames,
                                uint32_t tileSize = 64u);

/// Streams readbacks through a bounded `(maxLagFrames + 1)`-frame reference ring buffer to evaluate
/// worst-tile animated-sun lag and per-pixel post-shift residual M1 (M6) in O(maxLagFrames * pixelCount) memory.
GISunLagResult EvaluateSunLagFromReadbacks(std::span<const GIReferenceReadbackResult> candidateFrames,
                                           std::span<const GIReferenceReadbackResult> referenceFrames,
                                           double degreesPerFrame, uint32_t maxLagFrames,
                                           uint32_t tileSize = 64u);

/// Evaluates per-view total GI memory (M8, keyed to `resolutionSize` on T3) and GI-only ray-scene memory (M8b).
GIMemoryBudgetResult EvaluateMemoryBudget(
    uint64_t viewTotalBytes, uint64_t raySceneOnlyBytes, GIGateTier tier,
    GIGateResolutionSize resolutionSize = GIGateResolutionSize::Quarter);

/// Evaluates coarse-volume fallback fragment share (M10) and flags when above the tier threshold.
GIFallbackShareResult EvaluateFallbackShareM10(uint64_t fallbackFragments, uint64_t totalFragments,
                                               GIGateTier tier = GIGateTier::T3);

/// Predicts temporal M4 noise from single-frame temporal statistics using the EMA factor 1 / sqrt(2 * N - 1).
GIGatherNoisePrediction EvaluateGatherArmNoisePrediction(
    const GITemporalStabilityResult& singleFrameStats, uint32_t temporalHistoryCap,
    GIGateTier tier);

/// Predicts temporal M4 noise from independent single-frame luminance realizations.
GIGatherNoisePrediction EvaluateGatherArmNoisePrediction(std::span<const float> singleFrameSamples,
                                                         uint32_t width, uint32_t height,
                                                         std::span<const uint8_t> pixelMask,
                                                         uint32_t temporalHistoryCap,
                                                         GIGateTier tier);

/// Streams independent single-frame readback realizations and predicts temporal M4 noise for cap N.
GIGatherNoisePrediction PredictGatherArmNoiseFromReadbacks(
    std::span<const GIReferenceReadbackResult> singleFrameRealizations, uint32_t temporalHistoryCap,
    GIGateTier tier, std::span<const uint8_t> pixelMask = {});

/// Evaluates every populated field of `sample` against the configured tier thresholds.
/// Enforces `TemporalStability->FrameCount >= Thresholds.M4WindowFrames` for M4.
GIGateReport EvaluateGIGateReport(const GIGateSample& sample, const GIGateConfig& config);

}  // namespace GameEngine::Engine::Renderer
