#include "Engine/Rendering/CascadeShadowCache.h"

#include "Mathematics/Matrix4x4.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <span>

namespace GameEngine
{
namespace Engine::Renderer
{

namespace
{
static_assert(sizeof(Mathematics::Matrix4x4) == 16 * sizeof(float) && sizeof(Mathematics::Vector4) == 4 * sizeof(float),
              "the cache key compares the bytes of its matrices and its footprint");

// The key compares bytes, not values: -0 and 0 differ, and a NaN equals the same NaN.
bool MatEqual(const Mathematics::Matrix4x4& a, const Mathematics::Matrix4x4& b)
{
    return std::memcmp(a.Data(), b.Data(), sizeof(Mathematics::Matrix4x4)) == 0;
}

bool FitEqual(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return MatEqual(a.LightVP, b.LightVP) && MatEqual(a.LightVPRel, b.LightVPRel) &&
           std::memcmp(&a.CasterFootprint, &b.CasterFootprint, sizeof(Mathematics::Vector4)) == 0 &&
           a.RenderOriginSector == b.RenderOriginSector;
}

bool ConfigEqual(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return a.Resolution == b.Resolution && a.NumCascades == b.NumCascades &&
           a.ShadowLODBias == b.ShadowLODBias && a.LODForceLevel == b.LODForceLevel &&
           a.SseThresholdToCoverage == b.SseThresholdToCoverage &&
           a.SseThresholdToCoverageTight == b.SseThresholdToCoverageTight &&
           a.DensityToCoverage == b.DensityToCoverage && a.DensityToRadius == b.DensityToRadius &&
           a.FarMatchPreset == b.FarMatchPreset && a.SelectionMode == b.SelectionMode && a.Layers == b.Layers &&
           a.CasterReduction == b.CasterReduction;
}

// The static key: what a static layer's depth depends on. It reads the static
// epoch in place of the content and deformation epochs, and the static layer's
// texture in place of the live array.
bool StaticKeyEqual(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return FitEqual(a, b) && MatEqual(a.CameraViewProj, b.CameraViewProj) && ConfigEqual(a, b) &&
           a.WorldId == b.WorldId && a.StaticCasterEpoch == b.StaticCasterEpoch &&
           a.StaticLayerId == b.StaticLayerId &&
           a.HasContributorDrawCommands == b.HasContributorDrawCommands;
}

// The first part of the static key that differs, as the cause that drops a static layer.
CascadeCacheDirtyCause StaticKeyDropCause(const CascadeRenderInputs& in, const CascadeRenderInputs& captured)
{
    if (in.StaticLayerId != captured.StaticLayerId)
        return CascadeCacheDirtyCause::PhysicalChanged;
    if (in.HasContributorDrawCommands != captured.HasContributorDrawCommands)
        return CascadeCacheDirtyCause::ContributorChanged;
    if (in.WorldId != captured.WorldId || in.StaticCasterEpoch != captured.StaticCasterEpoch)
        return CascadeCacheDirtyCause::CasterContentChanged;
    if (!MatEqual(in.CameraViewProj, captured.CameraViewProj))
        return CascadeCacheDirtyCause::CameraChanged;
    if (!FitEqual(in, captured))
        return CascadeCacheDirtyCause::CascadeFitChanged;
    return CascadeCacheDirtyCause::ConfigChanged;
}

enum class SphereFilter : uint8_t
{
    All,
    StaticOnly,
};

bool AnyCasterOverlapsCascade(std::span<const ShadowCasterChangeSphere> spheres,
                              const Mathematics::Matrix4x4& lightVP, uint32_t resolution,
                              SphereFilter filter = SphereFilter::All)
{
    // lightVP[column][row], column-major.
    for (int32_t column = 0; column < 4; ++column)
        for (int32_t row = 0; row < 4; ++row)
            if (!std::isfinite(lightVP[column][row]))
                return true;
    // The exclusion below is for orthographic cascades only.
    const float w = lightVP[3][3];
    if (lightVP[0][3] != 0.0f || lightVP[1][3] != 0.0f || lightVP[2][3] != 0.0f || w <= 0.0f)
        return true;

    for (const auto& sphere : spheres)
    {
        if (filter == SphereFilter::StaticOnly && sphere.Class != ShadowCasterClass::Static)
            continue;
        if (!std::isfinite(sphere.Center.X) || !std::isfinite(sphere.Center.Y) ||
            !std::isfinite(sphere.Center.Z) || !std::isfinite(sphere.Radius) || sphere.Radius < 0.0f)
            return true;
        bool outside = false;
        for (int32_t axis = 0; axis < 2; ++axis)
        {
            const double x = static_cast<double>(lightVP[0][axis]) * sphere.Center.X;
            const double y = static_cast<double>(lightVP[1][axis]) * sphere.Center.Y;
            const double z = static_cast<double>(lightVP[2][axis]) * sphere.Center.Z;
            const double translation = lightVP[3][axis];
            const double rowLength = std::hypot(static_cast<double>(lightVP[0][axis]),
                                                lightVP[1][axis], lightVP[2][axis]);
            if (rowLength == 0.0)
                return true;
            const double radius = sphere.Radius * rowLength;
            // Outward tolerance covers float matrix/position cancellation at
            // large coordinates and one raster texel at the viewport boundary.
            const double rounding = 16.0 * std::numeric_limits<float>::epsilon() *
                (std::abs(x) + std::abs(y) + std::abs(z) + std::abs(translation) + radius + 1.0);
            const double border = 2.0 * w / std::max(1u, resolution);
            if (std::abs(x + y + z + translation) > w + radius + border + rounding)
            {
                outside = true;
                break;
            }
        }
        if (!outside)
            return true;
    }
    return false;
}
} // namespace

CascadeShadowCache::CasterEpochs CascadeShadowCache::TrackCasterChanges(
    uint32_t viewId, uint32_t slot, uint64_t worldId, const ShadowCasterChangeSet& changes,
    const Mathematics::Matrix4x4& lightVP, uint32_t resolution)
{
    assert(slot < kSlotsPerView);
    SlotState& state = m_Views.GetOrInsert(viewId).Slots[slot];
    if (!state.HasObservedCasters || state.ObservedWorldId != worldId ||
        state.ObservedCasterEpoch != changes.Version)
    {
        const bool oneStep = state.HasObservedCasters && state.ObservedWorldId == worldId &&
            changes.Version > state.ObservedCasterEpoch &&
            changes.Version - state.ObservedCasterEpoch == 1u;
        const bool bounded = oneStep && !changes.Unbounded;
        // Motion scheduling can retain the OLD fit for another frame. A mover
        // touching that footprint must force an immediate refresh even when it
        // misses the newly requested fit, or deferral would serve a stale shadow.
        if (!bounded || AnyCasterOverlapsCascade(changes.Spheres, lightVP, resolution) ||
            (state.HasRendered && AnyCasterOverlapsCascade(changes.Spheres,
                state.Rendered.LightVP, state.Rendered.Resolution)))
            state.RelevantCasterEpoch = changes.Version;
        if (bounded && changes.VertexDeformation)
            state.DeformationEpoch = changes.Version;
        // A static layer holds only the requested fit's static casters: any
        // other fit is another key, and a key change drops the layer.
        if (!oneStep || changes.StaticUnbounded() ||
            AnyCasterOverlapsCascade(changes.Spheres, lightVP, resolution, SphereFilter::StaticOnly))
            state.StaticCasterEpoch = changes.Version;
        state.ObservedWorldId = worldId;
        state.ObservedCasterEpoch = changes.Version;
        state.HasObservedCasters = true;
    }
    return {state.RelevantCasterEpoch, state.DeformationEpoch, state.StaticCasterEpoch};
}

void CascadeShadowCache::InvalidateStaticLayer(SlotState& s, CascadeCacheDirtyCause cause)
{
    if (!s.StaticValid)
        return;
    s.StaticValid = false;
    s.StaticDropCause = cause;
    s.CaptureDelay = s.RestoresSinceCapture < s.CaptureDelay
                         ? std::min(s.CaptureDelay * 2u, kMaxCaptureDelay)
                         : 1u;
    s.RestoresSinceCapture = 0;
}

StaticCasterLayerMode CascadeShadowCache::EvaluateStaticLayer(uint32_t viewId, uint32_t slot,
                                                              uint64_t frameStamp,
                                                              const CascadeRenderInputs& in,
                                                              bool captureAllowed)
{
    assert(slot < kSlotsPerView);
    ViewState& view = m_Views.GetOrInsert(viewId);
    SlotState& s = view.Slots[slot];

    // The key must hold on settled frames: a capture culled on a fit that
    // changed at declaration would freeze an edge-deficient layer. Frames on
    // which the cascade draws nothing (cached or deferred) do not break the hold.
    const bool held = s.PrevFitEqual && s.StaticKeyHeldFrames != 0 && StaticKeyEqual(in, s.PrevStaticKey);
    s.StaticKeyHeldFrames = held ? s.StaticKeyHeldFrames + 1u : (s.PrevFitEqual ? 1u : 0u);
    s.PrevStaticKey = in;

    StaticCasterLayerMode mode = StaticCasterLayerMode::Full;
    if (s.StaticValid && StaticKeyEqual(in, s.Captured))
    {
        ++s.RestoresSinceCapture;
        mode = StaticCasterLayerMode::Restore;
    }
    else
    {
        InvalidateStaticLayer(s, StaticKeyDropCause(in, s.Captured));
        // The first held frame counts as one: a delay of 1 captures on the
        // first settled frame whose key equals the previous frame's.
        const bool captureFrameFree = view.CaptureFrameStamp != frameStamp;
        if (captureAllowed && captureFrameFree && in.StaticLayerId != 0 &&
            !in.HasContributorDrawCommands && s.StaticKeyHeldFrames > s.CaptureDelay)
        {
            view.CaptureFrameStamp = frameStamp;
            mode = StaticCasterLayerMode::Capture;
        }
    }
    ++view.CascadeStats[slot % kMaxCascadesPerView].StaticModeCounts[static_cast<size_t>(mode)];
    return mode;
}

void CascadeShadowCache::OnStaticLayerCaptured(uint32_t viewId, uint32_t slot,
                                               const CascadeRenderInputs& in)
{
    assert(slot < kSlotsPerView);
    SlotState& s = m_Views.GetOrInsert(viewId).Slots[slot];
    s.Captured = in;
    s.StaticValid = true;
    s.RestoresSinceCapture = 0;
}

void CascadeShadowCache::DropStaticLayer(uint32_t viewId, uint32_t slot, CascadeCacheDirtyCause cause)
{
    assert(slot < kSlotsPerView);
    ViewState* view = m_Views.Find(viewId);
    if (view == nullptr)
        return;
    SlotState& s = view->Slots[slot];
    if (s.StaticValid)
        s.StaticDropCause = cause;
    s.StaticValid = false;
    s.RestoresSinceCapture = 0;
    s.CaptureDelay = 1;
}

void CascadeShadowCache::DropStaticLayers(CascadeCacheDirtyCause cause)
{
    for (auto& entry : m_Views)
        for (SlotState& s : entry.second.Slots)
        {
            if (s.StaticValid)
                s.StaticDropCause = cause;
            s.StaticValid = false;
            s.RestoresSinceCapture = 0;
            s.CaptureDelay = 1;
            s.StaticKeyHeldFrames = 0;
        }
}

CascadeCacheDirtyCause CascadeShadowCache::LastStaticLayerDropCause(uint32_t viewId, uint32_t slot) const
{
    assert(slot < kSlotsPerView);
    const ViewState* view = m_Views.Find(viewId);
    return view == nullptr ? CascadeCacheDirtyCause::FirstRender : view->Slots[slot].StaticDropCause;
}

CascadeShadowCache::Decision CascadeShadowCache::Evaluate(uint32_t viewId, uint32_t slot,
                                                          uint64_t frameStamp,
                                                          const CascadeRenderInputs& in,
                                                          bool enabled,
                                                          bool includeCameraInSettle)
{
    assert(slot < kSlotsPerView);
    ViewState& view = m_Views.GetOrInsert(viewId);
    SlotState& s = view.Slots[slot];

    // A slot settles when its fit equals the fit of the consecutive previous frame (the header's cull-lag rule).
    // A gap in the Evaluate frames clears the tracking. Under the fit freeze, the frozen camera is part of the
    // equality.
    const bool contiguous = s.HasPrevFrame && frameStamp == s.PrevFrameStamp + 1;
    s.PrevFitEqual = contiguous && FitEqual(in, s.PrevFrame) &&
                     (!includeCameraInSettle ||
                      MatEqual(in.CameraViewProj, s.PrevFrame.CameraViewProj));
    s.PrevFrame = in;
    s.HasPrevFrame = true;
    s.PrevFrameStamp = frameStamp;

    const CascadeCacheDirtyCause cause = ResolveCause(s, in, s.UnderDrew);
    const bool quiet = contiguous && ResolveCause(s, in, false) == CascadeCacheDirtyCause::Cached;
    s.QuietFrames = quiet ? s.QuietFrames + 1 : 0;

    Stats& st = view.CascadeStats[slot % kMaxCascadesPerView];
    ++st.Evaluated;
    ++st.CauseCounts[static_cast<size_t>(cause)];

    Decision d{};
    d.Cause = cause;
    d.Skip = enabled && cause == CascadeCacheDirtyCause::Cached;
    if (d.Skip)
        ++st.Skipped;
    return d;
}

CascadeCacheDirtyCause CascadeShadowCache::ResolveCause(const SlotState& s,
                                                        const CascadeRenderInputs& in,
                                                        bool underDrew)
{
    // Priority order — exact equality throughout.
    if (in.HasContributorDrawCommands)
        return CascadeCacheDirtyCause::ContributorPresent;
    if (!s.HasRendered)
        return CascadeCacheDirtyCause::FirstRender;
    if (underDrew)
        return CascadeCacheDirtyCause::ExecUnderDraw;
    if (in.HasContributorDrawCommands != s.Rendered.HasContributorDrawCommands)
        return CascadeCacheDirtyCause::ContributorChanged;
    if (in.PhysicalId != s.Rendered.PhysicalId)
        return CascadeCacheDirtyCause::PhysicalChanged;
    if (in.WorldId != s.Rendered.WorldId || in.CasterEpoch != s.Rendered.CasterEpoch)
        return CascadeCacheDirtyCause::CasterContentChanged;
    if (!MatEqual(in.CameraViewProj, s.Rendered.CameraViewProj))
        return CascadeCacheDirtyCause::CameraChanged;
    if (!FitEqual(in, s.Rendered))
        return CascadeCacheDirtyCause::CascadeFitChanged;
    if (!ConfigEqual(in, s.Rendered))
        return CascadeCacheDirtyCause::ConfigChanged;
    if (!s.CullSettled)
        return CascadeCacheDirtyCause::CullNotSettled;
    // Last on purpose: every cause above makes the layer wrong and must win, so
    // the deferrable class never hides a correctness one.
    if (in.DeformationEpoch != s.Rendered.DeformationEpoch)
        return CascadeCacheDirtyCause::CasterDeformed;
    return CascadeCacheDirtyCause::Cached;
}

CascadeCacheDirtyCause CascadeShadowCache::PeekCause(uint32_t viewId, uint32_t slot,
                                                     const CascadeRenderInputs& in,
                                                     DepthUnderDrawKind pendingUnderDraw) const
{
    assert(slot < kSlotsPerView);
    const ViewState* view = m_Views.Find(viewId);
    if (view == nullptr)
        return ResolveCause(SlotState{}, in, UnderDrawDirties(SlotState{}, pendingUnderDraw));
    const SlotState& s = view->Slots[slot];
    return ResolveCause(s, in, s.UnderDrew || UnderDrawDirties(s, pendingUnderDraw));
}

bool CascadeShadowCache::UnderDrawDirties(const SlotState& s, DepthUnderDrawKind underDraw)
{
    return underDraw == DepthUnderDrawKind::MissedDraws ||
           (underDraw == DepthUnderDrawKind::EmptySlice && s.QuietFrames < kQuietFramesForEmptySlice);
}

void CascadeShadowCache::OnRendered(uint32_t viewId, uint32_t slot, const CascadeRenderInputs& in)
{
    assert(slot < kSlotsPerView);
    ViewState& view = m_Views.GetOrInsert(viewId);
    SlotState& s = view.Slots[slot];
    s.Rendered = in;
    s.HasRendered = true;
    // The cull that fed this render consumed the PREVIOUS frame's fit; the
    // render is a skippable baseline only if that fit equalled this one.
    s.CullSettled = s.PrevFitEqual;
    // A fresh render attempt clears the exec feedback — if it under-draws too,
    // the recorder re-marks and the next declare re-dirties.
    s.UnderDrew = false;
}

void CascadeShadowCache::MarkUnderDrew(uint32_t viewId, uint32_t slot, DepthUnderDrawKind underDraw)
{
    assert(slot < kSlotsPerView);
    SlotState& s = m_Views.GetOrInsert(viewId).Slots[slot];
    if (!UnderDrawDirties(s, underDraw))
        return;
    s.UnderDrew = true;
    // The mark does not say which pass dropped draws: a capture can be the one.
    // The next capture waits a full delay, so the cause has time to heal.
    InvalidateStaticLayer(s, CascadeCacheDirtyCause::ExecUnderDraw);
    s.StaticKeyHeldFrames = 0;
}

void CascadeShadowCache::InvalidateView(uint32_t viewId)
{
    ViewState* view = m_Views.Find(viewId);
    if (view == nullptr)
        return;
    // Keep the stats and their window bookkeeping (instrumentation survives a
    // physical realloc); drop every slot's render record AND settle tracking —
    // a fresh physical means the next render must re-settle from scratch.
    for (SlotState& s : view->Slots)
        s = SlotState{};
}

void CascadeShadowCache::ReleaseView(uint32_t viewId)
{
    m_Views.Erase(viewId);
}

void CascadeShadowCache::Reset()
{
    m_Views.Clear();
}

namespace
{
// Adds `delta` (or subtracts it when `sign` is -1) to `into`, field by field.
void AccumulateStats(CascadeShadowCache::Stats& into, const CascadeShadowCache::Stats& delta, int64_t sign)
{
    const auto add = [sign](uint64_t& to, uint64_t value) { to += static_cast<uint64_t>(sign) * value; };
    add(into.Evaluated, delta.Evaluated);
    add(into.Skipped, delta.Skipped);
    for (size_t i = 0; i < into.CauseCounts.size(); ++i)
        add(into.CauseCounts[i], delta.CauseCounts[i]);
    for (size_t i = 0; i < into.StaticModeCounts.size(); ++i)
        add(into.StaticModeCounts[i], delta.StaticModeCounts[i]);
}
} // namespace

CascadeShadowCache::Stats CascadeShadowCache::GetStats(uint32_t viewId) const
{
    Stats total{};
    const ViewState* view = m_Views.Find(viewId);
    if (view != nullptr)
        for (const Stats& cascade : view->CascadeStats)
            AccumulateStats(total, cascade, 1);
    return total;
}

CascadeShadowCache::StatsWindow CascadeShadowCache::ConsumeStatsWindow(uint32_t viewId)
{
    StatsWindow window{};
    ViewState* view = m_Views.Find(viewId);
    if (view == nullptr)
        return window;
    for (uint32_t c = 0; c < kMaxCascadesPerView; ++c)
    {
        Stats& snapshot = view->LoggedSnapshot[c];
        window.Cascades[c] = view->CascadeStats[c];
        AccumulateStats(window.Cascades[c], snapshot, -1);
        snapshot = view->CascadeStats[c];
        AccumulateStats(window.View, window.Cascades[c], 1);
    }
    return window;
}

bool CascadeShadowCache::ExchangeStormActive(uint32_t viewId, uint32_t cascade, bool active)
{
    assert(cascade < kMaxCascadesPerView);
    bool& flag = m_Views.GetOrInsert(viewId).StormActive[cascade];
    const bool previous = flag;
    flag = active;
    return previous;
}

} // namespace Engine::Renderer
} // namespace GameEngine
