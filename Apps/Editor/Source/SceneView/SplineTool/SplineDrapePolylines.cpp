#include "SceneView/SplineTool/SplineDrapePolylines.h"

#include "Mathematics/Interpolation.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"
#include "Placement/CenterlineSampling.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Placement/TileLayout.h"
#include "Scene/SceneRaycast.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace GameEngine::Editor::SceneTools
{
using Mathematics::Vector3;

namespace
{

// One sample of a draped polyline at its authored place `at`, in meters from the anchor, before its ray.
CenterSample AuthoredSample(const Vector3& at)
{
    CenterSample sample;
    sample.Pos = at;
    sample.Normal = Vector3(0.0f, 1.0f, 0.0f);
    sample.SurfaceValid = false;
    return sample;
}

// The samples of a polyline of `count` samples (two or more) in the order of their rays: both ends, then the middle,
// then the middles between those before them.
void OrderSamples(uint32_t count, std::vector<uint32_t>& outOrder)
{
    outOrder.clear();
    outOrder.reserve(count);
    outOrder.push_back(0u);
    outOrder.push_back(count - 1u);
    for (uint32_t step = std::bit_floor(count - 1u); step > 0u; step /= 2u)
    {
        // The multiples of 2 * step have their rays already.
        for (uint32_t sample = step; sample < count - 1u; sample += 2u * step)
            outOrder.push_back(sample);
    }
}

bool IsOnSurface(const CenterSample& sample)
{
    return sample.SurfaceValid;
}

// The shared conform-miss rule on one polyline: a miss holds the nearest measured altitude. Then
// every sample takes the lift. A polyline with no measured sample keeps its authored altitudes
// and takes no lift: it has no surface to ride above.
void FinishDrapedPolyline(std::vector<CenterSample>& samples, std::vector<Vector3>& outPoints)
{
    outPoints.clear();
    const bool anyMeasured = std::any_of(samples.begin(), samples.end(), IsOnSurface);
    HoldSurfaceAcrossGaps(samples);
    outPoints.reserve(samples.size());
    for (const CenterSample& sample : samples)
        outPoints.push_back(anyMeasured
                                ? Vector3(sample.Pos.x, sample.Pos.y + kDrapeSurfaceLiftMetres, sample.Pos.z)
                                : sample.Pos);
}

} // namespace

bool DrapeRayDown(ECS::World& world,
                  const Mathematics::WorldPosition& anchor,
                  const Vector3& framePoint,
                  float& outFrameY,
                  SplineRecipes::ConformMissTally* tally,
                  Components::SplineConformTarget target)
{
    Vector3 hit;
    if (!SplineRecipes::ConformRayDown(world, anchor, framePoint, hit, nullptr, tally, target))
        return false;
    outFrameY = hit.y;
    return true;
}

uint32_t SplineDrapeSampleCount(const Spline::SplineData& data, const Mathematics::Matrix4x4& frameM)
{
    const float localArcLength = data.TotalArcLength;
    if (localArcLength <= 0.0f)
        return 0u;

    // Sampling density follows the WORLD arc length (SplineData arc lengths
    // are entity-local), at the drape's own step and budget — deliberately
    // coarser than placement's kCenterlineStepMetres, because these polylines
    // are a preview, not the measurement tile stations derive from.
    const float worldArcLength = WorldCenterlineLength(localArcLength, frameM);
    if (!std::isfinite(worldArcLength))
        return 0u; // a hostile transform gets empty polylines, same as an invalid spline
    // Cap the length BEFORE the cast: float→uint32 past the integer range is UB,
    // the same hazard CenterlineSampleCount guards, and scale amplifies the operand.
    const float cappedLength = std::min(
        worldArcLength, static_cast<float>(kDrapeMaxSamples) * kDrapeSampleStepMetres);
    return std::clamp<uint32_t>(
        static_cast<uint32_t>(cappedLength / kDrapeSampleStepMetres) + 1u, 2u, kDrapeMaxSamples);
}

void SplineDrapeBuild::Begin(const Spline::SplineData& data,
                             const Mathematics::WorldPosition& anchor,
                             const Mathematics::Matrix4x4& frameM,
                             bool wantEdges,
                             Components::SplineConformTarget target)
{
    m_Center.clear();
    m_Left.clear();
    m_Right.clear();
    m_Frames.clear();
    m_Anchor = anchor;
    m_Target = target;
    m_Tally = {};
    m_Order.clear();
    m_RaysCast = 0;
    const uint32_t sampleCount = SplineDrapeSampleCount(data, frameM);
    if (sampleCount == 0u)
        return;
    const float localArcLength = data.TotalArcLength;
    Spline::SampleUniform(data, sampleCount, m_Frames);
    if (m_Frames.size() < 2u)
        return;
    OrderSamples(static_cast<uint32_t>(m_Frames.size()), m_Order);

    const float axisScale = LargestAxisScale(frameM);
    const Vector3 frameOrigin = frameM.TransformPoint(Vector3(0.0f, 0.0f, 0.0f));
    const Vector3 worldUp(0.0f, 1.0f, 0.0f);

    // Polylines accumulate as CenterSamples so the shared conform-miss rule
    // can run on them in Write; the drape never reads CenterSample::Normal.
    m_Center.reserve(m_Frames.size());
    if (wantEdges)
    {
        m_Left.reserve(m_Frames.size());
        m_Right.reserve(m_Frames.size());
    }

    for (size_t frameIndex = 0; frameIndex < m_Frames.size(); ++frameIndex)
    {
        const Vector3 pos = frameM.TransformPoint(m_Frames[frameIndex].Position);
        m_Center.push_back(AuthoredSample(pos));

        if (!wantEdges)
            continue;

        // Channels are keyed by LOCAL arc distance and the frames are uniform
        // in it, so the lookup distance stays local; only the sampled width
        // converts to world metres — by the transform's largest axis, the
        // same convention WorldCenterlineLength pins (exact under uniform
        // scale).
        const float localDistance =
            localArcLength * static_cast<float>(frameIndex) / static_cast<float>(m_Frames.size() - 1u);
        const float worldHalfWidth =
            std::max(Spline::SampleChannelAtDistance(data, Spline::SplineChannels::kWidth, localDistance, 0.0f),
                     kDrapeMinHalfWidth) *
            axisScale;

        const Vector3 worldTangent = NormalizedOrFallback(
            frameM.TransformPoint(m_Frames[frameIndex].Forward) - frameOrigin, Vector3(0.0f, 0.0f, 1.0f));
        // Ground-plane travel direction; vertical tangents fall back to +Z.
        const Vector3 forward = NormalizedOrFallback(Vector3(worldTangent.x, 0.0f, worldTangent.z),
                                                     Vector3(0.0f, 0.0f, 1.0f));
        // Lateral axis: Cross(worldUp, forward) is the RIGHT of travel in this
        // LH +Y-up engine (+X when travelling +Z) — the same convention as the
        // placement controller's LateralOffset and tile Right, so ribbon and
        // tiles agree about sides by construction, not by inspection.
        const Vector3 rightAxis =
            NormalizedOrFallback(Vector3::Cross(worldUp, forward), Vector3(1.0f, 0.0f, 0.0f));

        // Each edge offsets from the AUTHORED altitude, then drapes at its own
        // XZ — never from the draped center, so a center that found ground and
        // an edge that hangs over a cliff stay independent.
        m_Right.push_back(AuthoredSample(pos + rightAxis * worldHalfWidth));
        m_Left.push_back(AuthoredSample(pos - rightAxis * worldHalfWidth));
    }
}

uint32_t SplineDrapeBuild::Cast(ECS::World& world, uint32_t maxRays)
{
    const uint32_t rays = std::min(maxRays, RaysLeft());
    const uint32_t lines = SplineDrapeLineCount(!m_Left.empty());
    for (uint32_t ray = 0; ray < rays; ++ray)
    {
        const uint32_t line = m_RaysCast % lines;
        std::vector<CenterSample>& samples = line == 0u ? m_Center : line == 1u ? m_Left : m_Right;
        CenterSample& sample = samples[m_Order[m_RaysCast / lines]];
        float hitY = 0.0f;
        sample.SurfaceValid = DrapeRayDown(world, m_Anchor, sample.Pos, hitY, &m_Tally, m_Target);
        if (sample.SurfaceValid)
            sample.Pos.y = hitY;
        ++m_RaysCast;
    }
    return rays;
}

uint32_t SplineDrapeBuild::RaysLeft() const
{
    return static_cast<uint32_t>(m_Center.size() + m_Left.size() + m_Right.size()) - m_RaysCast;
}

void SplineDrapeBuild::Write(SplineDrapedPolylines& out)
{
    const uint32_t lines = SplineDrapeLineCount(!m_Left.empty());
    const auto raysOf = [this, lines](uint32_t line) { return (m_RaysCast + lines - 1u - line) / lines; };
    WriteLine(m_Center, raysOf(0u), out.Center);
    WriteLine(m_Left, raysOf(1u), out.Left);
    WriteLine(m_Right, raysOf(2u), out.Right);
}

void SplineDrapeBuild::WriteLine(const std::vector<CenterSample>& line, uint32_t rays, std::vector<Vector3>& out)
{
    m_Line.assign(line.begin(), line.end());
    if (rays < line.size())
    {
        m_IsCast.assign(line.size(), 0u);
        for (uint32_t ray = 0; ray < rays; ++ray)
            m_IsCast[m_Order[ray]] = 1u;
        size_t from = 0;
        for (size_t to = 1; to < m_Line.size(); ++to)
        {
            if (m_IsCast[to] == 0u)
                continue;
            // Beside a ray that missed, the conform-miss rule gives the heights.
            const bool isMeasured = m_Line[from].SurfaceValid && m_Line[to].SurfaceValid;
            for (size_t between = from + 1u; isMeasured && between < to; ++between)
            {
                const float along = static_cast<float>(between - from) / static_cast<float>(to - from);
                m_Line[between].Pos.y = Math::Lerp(m_Line[from].Pos.y, m_Line[to].Pos.y, along);
                m_Line[between].SurfaceValid = true;
            }
            from = to;
        }
    }
    FinishDrapedPolyline(m_Line, out);
}

void BuildSplineDrapedKnotHeights(const Spline::SplineData& data,
                                  std::span<const Vector3> center,
                                  std::vector<float>& out)
{
    out.clear();
    const uint32_t segmentCount = data.GetSegmentCount();
    if (center.size() < 2u || segmentCount == 0u || data.TotalArcLength <= 0.0f)
        return;
    // The centerline's samples are uniform in arc length, and knot k sits at parameter k / segmentCount.
    const float lastIndex = static_cast<float>(center.size() - 1u);
    const float indexScale = lastIndex / data.TotalArcLength;
    out.reserve(data.Points.size());
    for (size_t knot = 0; knot < data.Points.size(); ++knot)
    {
        const float parameter = static_cast<float>(knot) / static_cast<float>(segmentCount);
        const float sampleIndex =
            std::clamp(Spline::ParametricToDistance(data, parameter) * indexScale, 0.0f, lastIndex);
        const size_t below = std::min(static_cast<size_t>(sampleIndex), center.size() - 2u);
        out.push_back(Math::Lerp(center[below].y, center[below + 1u].y, sampleIndex - static_cast<float>(below)));
    }
}

} // namespace GameEngine::Editor::SceneTools
