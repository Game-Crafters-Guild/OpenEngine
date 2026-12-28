#include "Engine/Rendering/CascadeShadowCache.h"

#include "Mathematics/Matrix4x4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/GPUScene.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <span>

namespace GameEngine
{
namespace Engine::Renderer
{

namespace
{
static_assert(sizeof(Mathematics::Matrix4x4) == 16 * sizeof(float) && sizeof(Mathematics::Vector4) == 4 * sizeof(float),
              "the cache key compares the bytes of its matrices and its footprint");
static_assert(sizeof(CascadeCasterOutline) ==
                  CascadeCasterOutline::kMaxEdges * sizeof(Mathematics::Vector3) + 2 * sizeof(uint32_t),
              "the cache key compares the bytes of the outline, which has no padding");

// The key compares bytes, not values: -0 and 0 differ, and a NaN equals the same NaN.
bool MatEqual(const Mathematics::Matrix4x4& a, const Mathematics::Matrix4x4& b)
{
    return std::memcmp(a.Data(), b.Data(), sizeof(Mathematics::Matrix4x4)) == 0;
}

bool FitEqual(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return MatEqual(a.LightVP, b.LightVP) && MatEqual(a.LightVPRel, b.LightVPRel) &&
           std::memcmp(&a.CasterFootprint, &b.CasterFootprint, sizeof(Mathematics::Vector4)) == 0 &&
           std::memcmp(&a.CasterOutline, &b.CasterOutline, sizeof(CascadeCasterOutline)) == 0 &&
           a.RenderOriginSector == b.RenderOriginSector;
}

// The settings of the draw. DensityToRadius is not one of them: it also follows the size of the fit.
bool SettingsEqual(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return a.Resolution == b.Resolution && a.NumCascades == b.NumCascades &&
           a.ShadowLODBias == b.ShadowLODBias && a.LODForceLevel == b.LODForceLevel &&
           a.SseThresholdToCoverage == b.SseThresholdToCoverage &&
           a.SseThresholdToCoverageTight == b.SseThresholdToCoverageTight &&
           a.DensityToCoverage == b.DensityToCoverage && a.FarMatchPreset == b.FarMatchPreset &&
           a.SelectionMode == b.SelectionMode && a.Layers == b.Layers && a.CasterReduction == b.CasterReduction;
}

bool ConfigEqual(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return SettingsEqual(a, b) && a.DensityToRadius == b.DensityToRadius;
}

// True when at most the fit and the camera differ: no caster moved between the static and the dynamic class.
bool SameStaticCasters(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return SettingsEqual(a, b) && a.WorldId == b.WorldId && a.StaticCasterEpoch == b.StaticCasterEpoch &&
           a.HasContributorDrawCommands == b.HasContributorDrawCommands;
}

// The static content: what a static layer's depth depends on. It reads the static
// epoch in place of the content and deformation epochs.
bool StaticContentEqual(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return FitEqual(a, b) && MatEqual(a.CameraViewProj, b.CameraViewProj) && SameStaticCasters(a, b) &&
           a.DensityToRadius == b.DensityToRadius;
}

// The static key: the static content, and the static layer's texture in place of the live array.
bool StaticKeyEqual(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return a.StaticLayerId == b.StaticLayerId && StaticContentEqual(a, b);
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

// True when the exclusion of CasterReachesCascade applies: a finite orthographic projection.
bool ExcludesByProjection(const Mathematics::Matrix4x4& lightVP)
{
    // lightVP[column][row], column-major.
    for (int32_t column = 0; column < 4; ++column)
        for (int32_t row = 0; row < 4; ++row)
            if (!std::isfinite(lightVP[column][row]))
                return false;
    return lightVP[0][3] == 0.0f && lightVP[1][3] == 0.0f && lightVP[2][3] == 0.0f && lightVP[3][3] > 0.0f;
}

// What a reach test reads of one cascade fit. A frame can test thousands of casters against a fit, so the values that
// no caster changes are computed once.
struct CascadeReachFit
{
    // One light NDC axis: its row of the light view-projection and the length of the row's xyz.
    struct Axis
    {
        double X = 0.0;
        double Y = 0.0;
        double Z = 0.0;
        double Translation = 0.0;
        double Length = 0.0;
    };

    explicit CascadeReachFit(const CascadeRenderInputs& fit)
        : Excludes(ExcludesByProjection(fit.LightVP))
        , HalfExtent(fit.LightVP[3][3])
        , Border(2.0 * fit.LightVP[3][3] / std::max(1u, fit.Resolution))
        , CullOrigin(Mathematics::WorldPosition::FromSector(fit.RenderOriginSector, Mathematics::Vector3{}))
        , CullPlanes(fit.CasterCullPlanes)
    {
        const Mathematics::Matrix4x4& lightVP = fit.LightVP;
        for (int32_t axis = 0; axis < 2; ++axis)
            Axes[axis] = {lightVP[0][axis], lightVP[1][axis], lightVP[2][axis], lightVP[3][axis],
                          std::hypot(static_cast<double>(lightVP[0][axis]), lightVP[1][axis], lightVP[2][axis])};
    }

    bool Excludes; // ExcludesByProjection; when false, each caster reaches the fit
    std::array<Axis, 2> Axes{};
    double HalfExtent; // the clip w, so the half width of the rectangle in clip space
    double Border;     // two texels
    Mathematics::WorldPosition CullOrigin; // the cull planes are relative to it
    std::span<const Mathematics::Vector4, 6> CullPlanes; // of the fit, which must outlive this
};

// The one test of a caster against a cascade fit. False only when the sphere's light XY disk misses the projection's
// rectangle plus two texels (the depth clamps, so the depth does not exclude), or when the cull drops the sphere.
// A caster that the cull drops at both of its poses draws in neither frame.
bool CasterReachesCascade(const ShadowCasterChangeSphere& sphere, const CascadeReachFit& fit)
{
    if (!fit.Excludes || !std::isfinite(sphere.Center.X) || !std::isfinite(sphere.Center.Y) ||
        !std::isfinite(sphere.Center.Z) || !std::isfinite(sphere.Radius) || sphere.Radius < 0.0f)
        return true;
    for (const CascadeReachFit::Axis& axis : fit.Axes)
    {
        if (axis.Length == 0.0)
            return true;
        const double x = axis.X * sphere.Center.X;
        const double y = axis.Y * sphere.Center.Y;
        const double z = axis.Z * sphere.Center.Z;
        const double radius = sphere.Radius * axis.Length;
        // Outward tolerance covers float matrix/position cancellation at
        // large coordinates and one raster texel at the viewport boundary.
        const double rounding = 16.0 * std::numeric_limits<float>::epsilon() *
                                (std::abs(x) + std::abs(y) + std::abs(z) + std::abs(axis.Translation) + radius + 1.0);
        if (std::abs(x + y + z + axis.Translation) > fit.HalfExtent + radius + fit.Border + rounding)
            return false;
    }
    // The sphere holds the caster's reach, which is at least its cull radius; the cull grows that radius by its
    // cascade's margin, at most kCullMarginConservative.
    return !OutsideCascadeCasterSides(sphere.Center - fit.CullOrigin,
                                      sphere.Radius * Rendering::kCullMarginConservative, fit.CullPlanes);
}

// True when a sphere of `spheres` reaches the cascade fit. Each test adds one to `tests`.
bool AnyCasterOverlapsCascade(std::span<const ShadowCasterChangeSphere> spheres, const CascadeReachFit& fit,
                              uint64_t& tests, SphereFilter filter = SphereFilter::All)
{
    if (!fit.Excludes)
        return true;
    for (const auto& sphere : spheres)
    {
        if (filter == SphereFilter::StaticOnly && sphere.Class != ShadowCasterClass::Static)
            continue;
        ++tests;
        if (CasterReachesCascade(sphere, fit))
            return true;
    }
    return false;
}

// Counts the changes that reach the requested fit or the kept one (empty when it is the same or there is none), and
// the largest known bound. Each test adds one to `tests`.
void CountReachingChanges(std::span<const ShadowCasterChangeSphere> spheres, const CascadeReachFit& requested,
                          const std::optional<CascadeReachFit>& kept, uint64_t& tests,
                          CascadeShadowCache::OutcomeCounts& counts)
{
    const auto reaches = [&tests](const ShadowCasterChangeSphere& sphere, const CascadeReachFit& fit)
    {
        ++tests;
        return CasterReachesCascade(sphere, fit);
    };
    for (const ShadowCasterChangeSphere& sphere : spheres)
    {
        if (!reaches(sphere, requested) && (!kept || !reaches(sphere, *kept)))
            continue;
        ++counts.ChangesBySource[static_cast<size_t>(sphere.Source)];
        if (sphere.DisplacementBound > counts.LargestDisplacementBound)
            counts.LargestDisplacementBound = sphere.DisplacementBound;
    }
}

// True when the fits cull and rasterize the same casters: equal fits, resolution and cull planes.
bool SameReachFit(const CascadeRenderInputs& a, const CascadeRenderInputs& b)
{
    return FitEqual(a, b) && a.Resolution == b.Resolution &&
           std::memcmp(a.CasterCullPlanes.data(), b.CasterCullPlanes.data(), sizeof(a.CasterCullPlanes)) == 0;
}

// True when a change moved a row that may deform: the row can carry a deforming caster to a new place.
bool MovesADeformingCaster(std::span<const ShadowCasterChangeSphere> spheres)
{
    return std::any_of(spheres.begin(), spheres.end(), [](const ShadowCasterChangeSphere& sphere)
                       { return sphere.MayDeform && sphere.Source == ShadowCasterChangeSource::Transform; });
}

// The sphere that a caster row can draw into (CasterReachRadius), at its world position.
ShadowCasterChangeSphere CasterRowSphere(const Rendering::GPUInstance& row, std::span<const float> margins)
{
    Mathematics::Vector3Int sector;
    Rendering::UnpackSector(row.sectorPacked[0], row.sectorPacked[1], sector.x, sector.y, sector.z);
    ShadowCasterChangeSphere sphere{};
    sphere.Center = Mathematics::WorldPosition::FromSector(sector, row.boundingCenter);
    sphere.Radius = CasterReachRadius(row, margins);
    return sphere;
}

// The static records whose draw costs as much as one copy of the layer. The copy moves every texel of the layer, so
// its cost scales with the layer's area.
double BreakEvenStaticRecords(uint32_t resolution)
{
    constexpr double kTexelsPerMegatexel = 1024.0 * 1024.0;
    const double texels = static_cast<double>(resolution) * static_cast<double>(resolution);
    return CascadeShadowCache::kBreakEvenStaticRecordsPerMegatexel * texels / kTexelsPerMegatexel;
}

// The restores that a capture is expected to serve on a draw that follows `repeats` draws of its hold: the mean of
// what remained of the past holds that lasted as long. A hold that outlived them all is expected to last half its
// length again.
double ExpectedRestores(std::span<const uint32_t> pastRepeats, uint32_t repeats)
{
    uint64_t remaining = 0;
    uint32_t holds = 0;
    for (const uint32_t past : pastRepeats)
    {
        if (past < repeats)
            continue;
        remaining += past - repeats;
        ++holds;
    }
    return holds != 0 ? static_cast<double>(remaining) / holds : 0.5 * repeats;
}

// A capture adds one copy to its draw, and each restore saves the static records less one copy. It pays when it is
// expected to serve a restore, and to save at least what it adds. A slot without a count (kUnknown) needs one restore.
bool CapturePays(std::span<const uint32_t> pastRepeats, uint32_t repeats, uint32_t staticRecords, uint32_t resolution)
{
    const double restores = ExpectedRestores(pastRepeats, repeats);
    const double copy = BreakEvenStaticRecords(resolution);
    return restores >= 1.0 && restores * (static_cast<double>(staticRecords) - copy) >= copy;
}
} // namespace

bool CascadeShadowCache::DeformingCasterReaches(SlotState& s, const CascadeRenderInputs& in,
                                                const CascadeDeformingCasters& deforming, uint64_t& tests)
{
    if (!deforming.Known)
        return true;
    if (s.Deforming != DeformingReach::Unknown && s.DeformingSetHash == deforming.SetHash &&
        s.DeformingMarginRevision == deforming.MarginRevision && SameReachFit(s.DeformingFit, in))
        return s.Deforming == DeformingReach::Holds;
    // A kept layer at another fit redraws for the fit: its answer would not last.
    if (!s.HasRendered || !SameReachFit(s.Rendered, in))
        return true;
    const CascadeReachFit fit(in);
    bool reaches = !fit.Excludes;
    for (size_t i = 0; i < deforming.Instances.size() && !reaches; ++i)
    {
        const uint32_t index = deforming.Instances[i];
        if (index >= deforming.Rows.size())
        {
            reaches = true;
            break;
        }
        ++tests;
        reaches = CasterReachesCascade(CasterRowSphere(deforming.Rows[index], deforming.DeformationMargins), fit);
    }
    s.Deforming = reaches ? DeformingReach::Holds : DeformingReach::Misses;
    s.DeformingSetHash = deforming.SetHash;
    s.DeformingMarginRevision = deforming.MarginRevision;
    s.DeformingFit = in;
    return reaches;
}

CascadeShadowCache::CasterEpochs CascadeShadowCache::TrackCasterChanges(uint32_t viewId, uint32_t slot,
                                                                        const CascadeRenderInputs& in,
                                                                        const ShadowCasterChangeSet& changes,
                                                                        const CascadeDeformingCasters& deforming)
{
    assert(slot < kSlotsPerView);
    ViewState& view = m_Views.GetOrInsert(viewId);
    SlotState& state = view.Slots[slot];
    const uint64_t worldId = in.WorldId;
    if (!state.HasObservedCasters || state.ObservedWorldId != worldId ||
        state.ObservedCasterEpoch != changes.Version)
    {
        const bool oneStep = state.HasObservedCasters && state.ObservedWorldId == worldId &&
            changes.Version > state.ObservedCasterEpoch &&
            changes.Version - state.ObservedCasterEpoch == 1u;
        const bool bounded = oneStep && !changes.Unbounded;
        uint64_t& tests = view.CascadeStats[slot % kMaxCascadesPerView].CasterChangeTests;
        const CascadeReachFit requested(in);
        // Motion scheduling can retain the OLD fit for another frame. A mover
        // touching that footprint must force an immediate refresh even when it
        // misses the newly requested fit, or deferral would serve a stale shadow.
        std::optional<CascadeReachFit> kept;
        if (bounded && state.HasRendered && !SameReachFit(state.Rendered, in))
            kept.emplace(state.Rendered);
        const bool reachesRequested = !bounded || AnyCasterOverlapsCascade(changes.Spheres, requested, tests);
        const bool reached = reachesRequested || (kept && AnyCasterOverlapsCascade(changes.Spheres, *kept, tests));
        if (reached)
            state.RelevantCasterEpoch = changes.Version;
        // A deforming caster can come from anywhere in an unbounded change, and a moved one can arrive in the fit.
        if (!bounded)
            state.Deforming = DeformingReach::Unknown;
        else if (reached && MovesADeformingCaster(changes.Spheres))
            state.Deforming = DeformingReach::Holds;
        const bool deformed =
            bounded && changes.VertexDeformation && DeformingCasterReaches(state, in, deforming, tests);
        if (deformed)
            state.DeformationEpoch = changes.Version;
        // A static layer holds only the requested fit's static casters: any
        // other fit is another key, and a key change drops the layer.
        if (!oneStep || changes.StaticUnbounded() ||
            (reachesRequested && AnyCasterOverlapsCascade(changes.Spheres, requested, tests, SphereFilter::StaticOnly)))
            state.StaticCasterEpoch = changes.Version;
        // Only the depth slot counts: its glass-tint twin sees the same changes.
        if (ViewOutcomeCounts* outcomes = slot < kTintSlotBase ? m_OutcomeCounts.Find(viewId) : nullptr)
        {
            OutcomeCounts& counts = (*outcomes)[slot - kDepthSlotBase];
            if (bounded)
                CountReachingChanges(changes.Spheres, requested, kept, tests, counts);
            else
                ++counts.UnboundedAdvances;
            counts.DeformedAdvances += deformed ? 1u : 0u;
        }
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
}

bool CascadeShadowCache::CapturePaysInHold(const SlotState& s, uint32_t staticRecords)
{
    return s.HoldDraws != 0 && CapturePays(s.PastRepeats, s.HoldDraws, staticRecords, s.PrevStaticKey.Resolution);
}

bool CascadeShadowCache::CapturePaysAtRefit(const SlotState& s, uint32_t staticRecords)
{
    return s.HoldDraws != 0 && CapturePays(PastRepeatsAfterHold(s), 0u, staticRecords, s.PrevStaticKey.Resolution);
}

std::array<uint32_t, CascadeShadowCache::kPastHolds> CascadeShadowCache::PastRepeatsAfterHold(const SlotState& s)
{
    return {s.HoldDraws - 1u, s.PastRepeats[0]};
}

void CascadeShadowCache::ApplyKeepRule(SlotState& s, const CascadeRenderInputs& in, const StaticCasterCount& count)
{
    if (s.CountWanted && count.Records != StaticCasterCount::kUnknown)
    {
        s.CountWanted = false;
        s.StaticRecords = count.Records;
        const double breakEven = BreakEvenStaticRecords(in.Resolution);
        const double records = static_cast<double>(count.Records);
        if (!s.KeepsNone && records < breakEven)
        {
            s.KeepsNone = true;
            s.StaticValid = false;
            EndStaticHold(s);
        }
        else if (s.KeepsNone && records >= kKeepOnShare * breakEven)
        {
            s.KeepsNone = false;
        }
    }
    // Each capture counts again. A slot without a layer did not capture: it keeps none, its count refused the capture,
    // or its turn did not come. A refit or a static change can bring static casters, so it asks for the next count.
    const bool oldCount = !s.StaticValid && s.StaticRecords != StaticCasterCount::kUnknown;
    const bool refitOrStaticChange = !FitEqual(in, s.PrevStaticKey) || in.WorldId != s.PrevStaticKey.WorldId ||
                                     in.StaticCasterEpoch != s.PrevStaticKey.StaticCasterEpoch;
    if (oldCount && !s.CountWanted && refitOrStaticChange)
    {
        s.CountWanted = true;
        s.CountRequestFrame = count.ScatterFrame;
    }
}

bool CascadeShadowCache::MayUseStaticLayer(uint32_t viewId, uint32_t slot) const
{
    assert(slot < kSlotsPerView);
    const ViewState* view = m_Views.Find(viewId);
    if (!view)
        return false;

    // A slot that keeps no layer splits by class only to measure an open count request. A slot that keeps one measures
    // it when a capture pays at some count (kUnknown is the largest): under a sun that turns in each frame none does.
    const SlotState& s = view->Slots[slot];
    if (s.KeepsNone)
        return s.CountWanted;
    const uint32_t records = s.CountWanted ? StaticCasterCount::kUnknown : s.StaticRecords;
    return s.StaticValid || CapturePaysInHold(s, records) || CapturePaysAtRefit(s, records);
}

bool CascadeShadowCache::KeepsStaticLayer(uint32_t viewId, uint32_t slot) const
{
    assert(slot < kSlotsPerView);
    const ViewState* view = m_Views.Find(viewId);
    return view == nullptr || !view->Slots[slot].KeepsNone;
}

std::optional<uint64_t> CascadeShadowCache::StaticCountRequest(uint32_t viewId, uint32_t slot) const
{
    assert(slot < kSlotsPerView);
    const ViewState* view = m_Views.Find(viewId);
    if (view == nullptr || !view->Slots[slot].CountWanted)
        return std::nullopt;
    return view->Slots[slot].CountRequestFrame;
}

bool CascadeShadowCache::WantsCapture(const SlotState& s, const CascadeRenderInputs& in)
{
    if (StaticContentEqual(in, s.PrevStaticKey))
        return CapturePaysInHold(s, s.StaticRecords);
    // A refit with a caster outline serves one frame: ShadowMapRenderFeature::ComputeCascades never reuses such a fit.
    return in.CasterOutline.EdgeCount == 0 && SameStaticCasters(in, s.PrevStaticKey) &&
           CapturePaysAtRefit(s, s.StaticRecords);
}

void CascadeShadowCache::CountStaticHold(SlotState& s, const CascadeRenderInputs& in)
{
    if (!StaticContentEqual(in, s.PrevStaticKey))
        EndStaticHold(s);
    ++s.HoldDraws;
    s.PrevStaticKey = in;
}

void CascadeShadowCache::EndStaticHold(SlotState& s)
{
    if (s.HoldDraws == 0)
        return;
    s.PastRepeats = PastRepeatsAfterHold(s);
    s.HoldDraws = 0;
}

void CascadeShadowCache::ReserveStaticCapture(uint32_t viewId, uint64_t frameStamp,
                                              std::span<const CascadeRenderInputs> in, uint32_t drawnMask)
{
    assert(in.size() <= kMaxCascadesPerView);
    ViewState* view = m_Views.Find(viewId);
    if (view == nullptr || view->CaptureFrameStamp == frameStamp)
        return;
    uint32_t richest = kNoSlot;
    for (uint32_t c = 0; c < in.size(); ++c)
    {
        const uint32_t slot = kDepthSlotBase + c;
        const SlotState& s = view->Slots[slot];
        // `in` has no static layer yet: the content alone says whether the kept layer restores.
        const bool restores = s.StaticValid && StaticContentEqual(in[c], s.Captured);
        if ((drawnMask >> c & 1u) == 0u || restores || !WantsCapture(s, in[c]))
            continue;
        if (richest == kNoSlot || s.StaticRecords > view->Slots[richest].StaticRecords)
            richest = slot;
    }
    if (richest == kNoSlot)
        return;
    view->CaptureFrameStamp = frameStamp;
    view->CaptureSlot = richest;
}

StaticCasterLayerMode CascadeShadowCache::EvaluateStaticLayer(uint32_t viewId, uint32_t slot,
                                                              uint64_t frameStamp,
                                                              const CascadeRenderInputs& in,
                                                              bool captureAllowed,
                                                              const StaticCasterCount& count)
{
    assert(slot < kSlotsPerView);
    ViewState& view = m_Views.GetOrInsert(viewId);
    SlotState& s = view.Slots[slot];

    ApplyKeepRule(s, in, count);
    if (s.KeepsNone)
    {
        s.PrevStaticKey = in;
        CountStaticLayerMode(view, viewId, slot, StaticCasterLayerMode::Full);
        return StaticCasterLayerMode::Full;
    }

    StaticCasterLayerMode mode = StaticCasterLayerMode::Full;
    if (s.StaticValid && StaticKeyEqual(in, s.Captured))
    {
        mode = StaticCasterLayerMode::Restore;
    }
    else
    {
        InvalidateStaticLayer(s, StaticKeyDropCause(in, s.Captured));
        const bool captureFrameFree = view.CaptureFrameStamp != frameStamp || view.CaptureSlot == slot;
        if (captureAllowed && captureFrameFree && in.StaticLayerId != 0 && WantsCapture(s, in))
        {
            view.CaptureFrameStamp = frameStamp;
            view.CaptureSlot = kNoSlot;
            mode = StaticCasterLayerMode::Capture;
            // The capture frame splits by class, so its scatter counts the static records that decide the rule.
            s.CountWanted = true;
            s.CountRequestFrame = count.ScatterFrame;
        }
    }
    CountStaticHold(s, in);
    CountStaticLayerMode(view, viewId, slot, mode);
    return mode;
}

void CascadeShadowCache::CountStaticLayerMode(ViewState& view, uint32_t viewId, uint32_t slot,
                                              StaticCasterLayerMode mode)
{
    const size_t index = static_cast<size_t>(mode);
    ++view.CascadeStats[slot % kMaxCascadesPerView].StaticModeCounts[index];
    if (ViewOutcomeCounts* outcomes = slot < kTintSlotBase ? m_OutcomeCounts.Find(viewId) : nullptr)
        ++(*outcomes)[slot - kDepthSlotBase].StaticModes[index];
}

void CascadeShadowCache::OnStaticLayerCaptured(uint32_t viewId, uint32_t slot,
                                               const CascadeRenderInputs& in)
{
    assert(slot < kSlotsPerView);
    SlotState& s = m_Views.GetOrInsert(viewId).Slots[slot];
    s.Captured = in;
    s.StaticValid = true;
}

void CascadeShadowCache::DropStaticLayer(uint32_t viewId, uint32_t slot, CascadeCacheDirtyCause cause)
{
    assert(slot < kSlotsPerView);
    ViewState* view = m_Views.Find(viewId);
    if (view == nullptr)
        return;
    InvalidateStaticLayer(view->Slots[slot], cause);
}

void CascadeShadowCache::DropStaticLayers(CascadeCacheDirtyCause cause)
{
    for (auto& entry : m_Views)
        for (SlotState& s : entry.second.Slots)
        {
            InvalidateStaticLayer(s, cause);
            EndStaticHold(s);
            s.KeepsNone = false;
            s.CountWanted = false;
            s.StaticRecords = StaticCasterCount::kUnknown;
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

    // Whether the fit equals the fit of the consecutive previous frame, for the settle rule.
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
    d.HasNeutralTint = enabled && contiguous && s.NeutralTint && !s.UnderDrew &&
                       in.PhysicalId != 0 && s.Rendered.PhysicalId == in.PhysicalId;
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

void CascadeShadowCache::OnRendered(uint32_t viewId, uint32_t slot, const CascadeRenderInputs& in,
                                     LayerUpdate update, bool cullUsedFit)
{
    assert(slot < kSlotsPerView);
    ViewState& view = m_Views.GetOrInsert(viewId);
    SlotState& s = view.Slots[slot];
    s.Rendered = in;
    s.HasRendered = true;
    s.NeutralTint = update != LayerUpdate::Draw;
    // Ordinary hits count in Evaluate. Retention is decided later, after the motion budget.
    if (update == LayerUpdate::RetainClearTint)
        ++view.CascadeStats[slot % kMaxCascadesPerView].Skipped;
    // A render whose cull ran on another fit can miss casters: it is no skippable baseline.
    s.CullSettled = cullUsedFit || s.PrevFitEqual;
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
    // The next capture waits for a draw without a mark: the hold starts over.
    InvalidateStaticLayer(s, CascadeCacheDirtyCause::ExecUnderDraw);
    EndStaticHold(s);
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
    m_OutcomeCounts.Erase(viewId);
}

void CascadeShadowCache::Reset()
{
    m_Views.Clear();
    m_OutcomeCounts.Clear();
}

void CascadeShadowCache::CountOutcome(uint32_t viewId, uint32_t cascade, CascadeFrameOutcome outcome,
                                      CascadeCacheDirtyCause cause)
{
    assert(cascade < kMaxCascadesPerView);
    OutcomeCounts& counts = m_OutcomeCounts.GetOrInsert(viewId)[cascade];
    ++counts.Frames[static_cast<size_t>(outcome)];
    if (outcome == CascadeFrameOutcome::Drawn)
        ++counts.DrawnCauses[static_cast<size_t>(cause)];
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
    add(into.CasterChangeTests, delta.CasterChangeTests);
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

const std::array<CascadeShadowCache::Stats, CascadeShadowCache::kMaxCascadesPerView>*
CascadeShadowCache::FindCascadeStats(uint32_t viewId) const
{
    const ViewState* view = m_Views.Find(viewId);
    return view != nullptr ? &view->CascadeStats : nullptr;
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
