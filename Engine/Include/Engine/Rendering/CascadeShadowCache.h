#pragma once

// CascadeShadowCache — per-(view, slot) skip/re-render decisions for the
// directional cascade shadow depth passes and their glass-tint twins
// (static-scene shadow caching, the directional analogue of the point-shadow
// L1a planner cache).
//
// A cascade layer's rasterized content is a pure function of a small input set:
// the texel-snapped cascade fit (LightVP / LightVPRel) and the caster footprint
// the cull tightens to, the main camera (GPU LOD selection consumes it at cull
// time), the relevant shadow-caster content version
// (RenderServices::ReadShadowCasterContentVersion — bumped on any moved / added /
// removed caster, and on a bone-palette content change so a skeletal animation
// playing in place re-renders its caster rather than retaining a layer
// rasterized at an older pose), the vertex-deformation epoch (a caster whose
// material moves its vertices, such as vegetation sway: the layer is stale by
// a bounded drift, not wrong, so the motion scheduler may defer it), the
// pooled physical texture identity (a realloc yields a fresh Undefined image
// under a matching key),
// and the config/LOD knobs. When every input is byte-identical to the last
// rendered frame, re-rendering would reproduce the retained layer exactly, so
// the pass declaration can be skipped and receivers keep sampling the pooled
// persistent layer — the same contract the point-shadow atlas ships
// (PointShadowAtlasPlanner L1a: a clean slot declares no face passes).
//
// Cull lag ("settle") rule: shadow culling for frame N runs on the fit
// computed at culling time for frame N (ShadowMapRenderFeature::
// FitViewCascades), the fit the cascades then render with, unless an input
// changed between the cull and the ShadowMap node's declaration (an authored
// setting, the camera, the project resolution). The node then refits, and that
// frame's render was culled with the OLD planes — its content can be
// edge-deficient beyond the overlap margin. A re-render heals it; a cache must
// not freeze it. A record is therefore only skippable once a render happened on
// a frame whose fit equalled the previous frame's fit (CullSettled) — one extra
// re-render per fit transition buys exact parity with the always-render
// pipeline whichever fit the cull ran on.
//
// Fit-freeze qualification: with GE_SHADOW_FIT_FREEZE on, the cull-consumed
// camera is part of the same lagged input — GPU LOD selection reads the FROZEN
// camera snapshot the culled fit carries — so a refit that steps the frozen
// camera while landing byte-identical fit bytes may have rendered against the
// PREVIOUS snapshot. The settle equality therefore includes CameraViewProj when
// the caller runs the freeze (Evaluate's includeCameraInSettle). Freeze off
// keeps the fit-only equality: the live camera changes every motion frame
// anyway, and at rest the fit and the camera are both unchanged.
//
// Pure CPU state machine: no device, no RenderServices — unit-testable. The
// caller (ShadowMapRenderFeature) owns input assembly, the enable flag
// (GE_SHADOW_STATIC_CACHE, default ON), and physical-lifetime invalidation
// (adopt-change / device rebuild), mirroring the planner's split between
// content identity and GPU-resource lifetime.

#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/FlatMap.h"

#include <array>
#include <cstdint>

namespace GameEngine
{
namespace Engine::Renderer
{

// What a depth pass reported it did not draw. EmptySlice: it cleared the slice
// on a previous frame's zero caster count. MissedDraws: it dropped draws.
enum class DepthUnderDrawKind : uint8_t
{
    None,
    EmptySlice,
    MissedDraws,
};

// Why a cascade slot re-rendered (or did not) this frame. Ordered by the
// check priority Evaluate applies; instrumentation only.
enum class CascadeCacheDirtyCause : uint8_t
{
    Cached = 0,          // clean: every input matched the last settled render — skip
    FirstRender,         // slot never rendered under this record
    ContributorPresent,  // contributor depth commands (terrain/ocean) — not epoch-tracked, never cache
    ExecUnderDraw,       // last render's exec marked an under-draw: missed draws (publish gates, missing
                         // GPU content) render until clean; an empty slice (the walk-skip) settles after
                         // kQuietFramesForEmptySlice still frames
    ContributorChanged,  // contributor presence flipped since the last render (an unloaded
                         // terrain's shadow must not be retained under a matching key)
    PhysicalChanged,     // pooled physical realloc — retained layers are gone
    CasterContentChanged,// global shadow-caster content version advanced
    CameraChanged,       // main camera viewProjRel changed (LOD selection input)
    CascadeFitChanged,   // snapped LightVP / LightVPRel / split distances stepped
    ConfigChanged,       // resolution / cascade count / LOD knobs / caster-reduction lane / keep switch
    CullNotSettled,      // last render's cull consumed a different fit (one-frame lag rule)
    CasterDeformed,      // only vertex deformation (vegetation sway) advanced: deferrable
                         // like camera motion, never older than the scheduler's maxAge
    CauseCount,
};

// Everything that determines one cascade layer's rasterized depth (or tint)
// content. Compared field-wise by Evaluate — exact equality, no epsilon:
// the fit is texel-snapped upstream, so equality is the common steady case.
struct CascadeRenderInputs
{
    // The matrices start all zero, not identity: a field the caller does not set stays zero.
    Mathematics::Matrix4x4 LightVP{glm::mat4(0.0f)};
    Mathematics::Matrix4x4 LightVPRel{glm::mat4(0.0f)};
    // The key's camera: its viewProjRel, which names the camera with RenderOriginSector. Only the key reads it.
    // Under the fit freeze it is the snapshot of the last refit; with the freeze off, the view's camera.
    Mathematics::Matrix4x4 CameraViewProj{glm::mat4(0.0f)};
    // The caster footprint the cull tightens the side planes to
    // (CascadeFrameData::CasterFootprint), all zero when the cascade keeps its
    // full planes. Frozen with the fit under the freeze.
    Mathematics::Vector4 CasterFootprint;
    // Render-origin sector the fit was rebased against (Earth-scale lane).
    // LightVPRel covers it numerically; kept explicit so a sector step can
    // never alias through a coincidental matrix match.
    Mathematics::Vector3Int RenderOriginSector;
    uint64_t WorldId = 0;
    uint64_t CasterEpoch = 0; // latest change relevant to this cascade's light-space footprint
    uint64_t DeformationEpoch = 0; // latest advance from vertex deformation alone
    // Latest change to a static caster relevant to this footprint. It keys the static
    // layer in place of CasterEpoch and DeformationEpoch (dynamic casters are redrawn).
    uint64_t StaticCasterEpoch = 0;
    uint64_t StaticLayerId = 0; // raw texture handle bits of the static layer (0 = none)
    uint64_t PhysicalId = 0; // raw pooled texture handle bits (depth array, or tint array for tint slots)
    uint32_t Resolution = 0;
    uint32_t NumCascades = 0;
    float ShadowLODBias = 0.0f;
    uint32_t LODForceLevel = 0;
    // Per-view SSE coverage scales the bucketer's shadow slices select LODs
    // with (RenderServices::ComputeViewSseScales). A budget or viewport-height
    // change moves SSE switch points, so retained cascades must invalidate —
    // same contract as ShadowLODBias.
    float SseThresholdToCoverage = 0.0f;
    float SseThresholdToCoverageTight = 0.0f;
    // The density budget's factors the cascade's slice selects with (ViewLodPolicy::ShadowSlice):
    // the camera's pixel factor and the cascade's texel factor. Same contract as the SSE scales.
    float DensityToCoverage = 0.0f;
    float DensityToRadius = 0.0f;
    // The far match preset (ViewLodPolicy::GetFarMatchPreset, as its underlying value): it sets each far form's match
    // radius, which the cascade's far decision multiplies by its texel. The texel itself is in LightVP and Resolution.
    uint32_t FarMatchPreset = 0;
    // Which mapping seeded the mesh rows' switch points
    // (MeshGPURegistry::GetLodSelectionMode, as its underlying value). Changing
    // it re-derives every row, moving switch points exactly as a budget change
    // does — same contract as SseThresholdToCoverage. Without it a live mode
    // switch would leave retained cascades on their pre-switch LOD picks while
    // the camera pass re-selected.
    uint32_t SelectionMode = 0;
    Rendering::RenderLayerMask Layers = Rendering::RenderLayerMask::All();
    bool CasterReduction = false;
    bool HasContributorDrawCommands = false;
};

// How a cascade that keeps a static layer draws this frame. The live layer ends
// with the same bits in every mode: a depth test keeps the nearest fragment in any order.
enum class StaticCasterLayerMode : uint8_t
{
    Full,    // the static layer is not valid: one pass draws every caster
    Capture, // draw the static casters, copy the live layer to the static layer, then draw the dynamic casters
    Restore, // copy the static layer into the live layer, then draw the dynamic casters
    ModeCount,
};

class CascadeShadowCache
{
  public:
    // Slot layout per view: depth cascades then their glass-tint twins. The
    // tint pass shares the depth cascade's cull slices and fit, but retains
    // content in its own pooled physical, so it keeps an independent record.
    static constexpr uint32_t kMaxCascadesPerView = 4;
    static constexpr uint32_t kDepthSlotBase = 0;
    static constexpr uint32_t kTintSlotBase = kMaxCascadesPerView;
    static constexpr uint32_t kSlotsPerView = kMaxCascadesPerView * 2;

    struct CasterEpochs
    {
        uint64_t Content = 0;     // CascadeRenderInputs::CasterEpoch
        uint64_t Deformation = 0; // CascadeRenderInputs::DeformationEpoch
        uint64_t Static = 0;      // CascadeRenderInputs::StaticCasterEpoch
    };

    // Folds attributed caster changes into the slot's epochs. Only XY separation from both light-space footprints
    // excludes a caster (depth clamps); a one-step deformation moves the deformation epoch, a static sphere over the
    // requested footprint the static epoch. Idempotent per epoch; unbounded changes, gaps and world switches refresh.
    CasterEpochs TrackCasterChanges(uint32_t viewId, uint32_t slot, uint64_t worldId,
                                    const ShadowCasterChangeSet& changes, const Mathematics::Matrix4x4& lightVP,
                                    uint32_t resolution);

    struct Decision
    {
        bool Skip = false; // true => do not declare the pass; retained layer is exact
        CascadeCacheDirtyCause Cause = CascadeCacheDirtyCause::FirstRender;
    };

    // Evaluate one slot against its last-rendered record. `frameStamp` is the
    // declaring frame's monotonic index: previous-frame fit tracking is only
    // trusted when the last Evaluate happened exactly one stamp ago — an
    // Evaluate gap (cascade-count shrink, hidden view) invalidates it, so a
    // render culled against a stale-or-absent slice can never commit settled.
    // `includeCameraInSettle` (wire from the fit-freeze flag) adds
    // CameraViewProj to the settle equality — see the frozen-camera
    // qualification in the header prose; false preserves the fit-only settle
    // byte-exactly. Always updates the tracking and the stats histogram —
    // with `enabled` false the decision is never Skip but the would-be cause
    // is still counted, so a disabled run measures the achievable hit rate.
    // Never mutates the rendered record: the caller commits via OnRendered
    // AFTER it actually declares the pass.
    Decision Evaluate(uint32_t viewId, uint32_t slot, uint64_t frameStamp,
                      const CascadeRenderInputs& in, bool enabled,
                      bool includeCameraInSettle);

    // Read-only preview of the cause Evaluate resolves for `in`: no tracking update, no stats. The motion
    // plan needs it before the declare sites run Evaluate. `pendingUnderDraw` is the tracker mark that the
    // declare site consumes later; the preview and Evaluate share ResolveCause.
    CascadeCacheDirtyCause PeekCause(uint32_t viewId, uint32_t slot,
                                     const CascadeRenderInputs& in,
                                     DepthUnderDrawKind pendingUnderDraw) const;

    // Commit: the pass for (viewId, slot) recorded this frame with `in`. Call from pass exec, not declare: a
    // declared pass that the graph culls must not settle on an unwritten layer. Call after this frame's
    // Evaluate, which computes the fit equality that the settle reads.
    void OnRendered(uint32_t viewId, uint32_t slot, const CascadeRenderInputs& in);

    // The declare site gives the mark it consumed for the last render, before this frame's Evaluate.
    // A mark dirties the slot until the next OnRendered. The cache ignores an EmptySlice mark
    // after kQuietFramesForEmptySlice still frames: then the slice is empty.
    void MarkUnderDrew(uint32_t viewId, uint32_t slot, DepthUnderDrawKind underDraw);

    // Mode of a keeping slot for a render Evaluate did not skip (call after it). Restore: a captured layer whose
    // static key (`in` without CasterEpoch, DeformationEpoch, PhysicalId) matches; other keys drop it. Capture: the
    // key held for the capture delay on settled frames, one per view per frame. `captureAllowed` false keeps Full.
    StaticCasterLayerMode EvaluateStaticLayer(uint32_t viewId, uint32_t slot, uint64_t frameStamp,
                                              const CascadeRenderInputs& in, bool captureAllowed);

    // Commit: the capture for (viewId, slot) recorded with `in`. Call from pass exec.
    void OnStaticLayerCaptured(uint32_t viewId, uint32_t slot, const CascadeRenderInputs& in);

    // Drops the slot's static layer (the view's static layers are a fresh physical).
    void DropStaticLayer(uint32_t viewId, uint32_t slot, CascadeCacheDirtyCause cause);
    // Drops every slot's static layer and its key hold: the next capture waits until the key holds again.
    void DropStaticLayers(CascadeCacheDirtyCause cause);

    // Why the slot's last valid static layer was dropped (FirstRender when none was dropped).
    CascadeCacheDirtyCause LastStaticLayerDropCause(uint32_t viewId, uint32_t slot) const;

    // The longest capture delay, in drawn settled frames.
    static constexpr uint32_t kMaxCaptureDelay = 64;

    // Physical-lifetime guards (content identity does not track GPU lifetime):
    // the caller invalidates on pooled-physical adopt-change and device rebuild.
    void InvalidateView(uint32_t viewId);
    /// Erases a released view's slots and stats.
    void ReleaseView(uint32_t viewId);
    void Reset();

    struct Stats
    {
        uint64_t Evaluated = 0;
        uint64_t Skipped = 0;
        std::array<uint64_t, static_cast<size_t>(CascadeCacheDirtyCause::CauseCount)> CauseCounts{};
        // Renders of slots that keep a static layer, by mode.
        std::array<uint64_t, static_cast<size_t>(StaticCasterLayerMode::ModeCount)> StaticModeCounts{};
    };
    // Per-view aggregate across all slots. Returns a zero Stats for an
    // unknown view.
    Stats GetStats(uint32_t viewId) const;

    // One window of a view: each cascade's stats (its depth slot and its glass-tint twin), and their sum.
    struct StatsWindow
    {
        std::array<Stats, kMaxCascadesPerView> Cascades{};
        Stats View{};
    };
    // Per-view delta since the previous call, advancing the snapshot it
    // differences against. The snapshot lives WITH the running totals
    // (ViewState) precisely so a stats clear can never leave it behind:
    // differencing a cleared total against a surviving snapshot underflows
    // every field, and no equality guard catches that because a large
    // snapshot never equals a small total. Unknown view => zeros, no insert.
    StatsWindow ConsumeStatsWindow(uint32_t viewId);

    // Edge state for the caller's zero-hit storm tripwire of one cascade: stores `active`, returns what it replaced.
    // Parked with the stats, so a Reset starts a new episode and the first storm window after it warns again.
    bool ExchangeStormActive(uint32_t viewId, uint32_t cascade, bool active);

  private:
    struct SlotState
    {
        uint64_t ObservedWorldId = 0;
        uint64_t ObservedCasterEpoch = 0;
        uint64_t RelevantCasterEpoch = 0;
        uint64_t DeformationEpoch = 0;
        bool HasObservedCasters = false;
        CascadeRenderInputs Rendered{}; // inputs at last committed render
        bool HasRendered = false;
        bool CullSettled = false; // last render's fit equalled the CONSECUTIVE previous frame's fit
        bool UnderDrew = false;   // exec feedback: last render silently dropped draws
        CascadeRenderInputs PrevFrame{}; // last Evaluate's inputs (settle tracking)
        bool HasPrevFrame = false;
        uint64_t PrevFrameStamp = 0; // frame stamp of the last Evaluate (gap detection)
        bool PrevFitEqual = false; // this frame's fit == the consecutive previous frame's fit
        uint32_t QuietFrames = 0;  // consecutive Evaluates whose inputs equal the rendered record
        uint64_t StaticCasterEpoch = 0;
        // The static layer: valid from a committed capture until its key changes.
        CascadeRenderInputs Captured{};
        bool StaticValid = false;
        uint32_t RestoresSinceCapture = 0;
        uint32_t CaptureDelay = 1; // drawn settled frames the static key must hold before a capture
        CascadeRenderInputs PrevStaticKey{};
        uint32_t StaticKeyHeldFrames = 0;
        CascadeCacheDirtyCause StaticDropCause = CascadeCacheDirtyCause::FirstRender;
    };
    struct ViewState
    {
        std::array<SlotState, kSlotsPerView> Slots{};
        // Running totals per cascade: slot s counts in cascade s % kMaxCascadesPerView.
        std::array<Stats, kMaxCascadesPerView> CascadeStats{};
        // Window-log bookkeeping, held here rather than by the caller so it
        // shares the totals' lifetime exactly (see ConsumeStatsWindow).
        std::array<Stats, kMaxCascadesPerView> LoggedSnapshot{};
        std::array<bool, kMaxCascadesPerView> StormActive{};
        uint64_t CaptureFrameStamp = 0; // the frame of the view's last capture (0 = none)
    };

    // Drops a valid static layer and adapts the capture delay: a layer used
    // fewer times than the delay doubles it, a layer that lasted resets it.
    static void InvalidateStaticLayer(SlotState& s, CascadeCacheDirtyCause cause);

    // Cause resolution in priority order — the single implementation behind
    // Evaluate and PeekCause. Pure over (record, inputs, pending under-draw).
    static CascadeCacheDirtyCause ResolveCause(const SlotState& s, const CascadeRenderInputs& in,
                                               bool underDrew);
    // The zero count an empty slice is cleared on is the previous frame's. One
    // still frame makes it describe this frame; one more covers a late row upload.
    static constexpr uint32_t kQuietFramesForEmptySlice = 2;
    // True when an under-draw report must re-render the slot (MarkUnderDrew).
    static bool UnderDrawDirties(const SlotState& s, DepthUnderDrawKind underDraw);

    FlatMap<uint32_t, ViewState> m_Views;
};

} // namespace Engine::Renderer
} // namespace GameEngine
