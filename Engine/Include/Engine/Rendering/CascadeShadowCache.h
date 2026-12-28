#pragma once

// CascadeShadowCache — per-(view, slot) skip/re-render decisions for the
// directional cascade shadow depth passes and their glass-tint twins
// (static-scene shadow caching, the directional analogue of the point-shadow
// L1a planner cache).
//
// A cascade layer's rasterized content is a pure function of a small input set:
// the texel-snapped cascade fit (LightVP / LightVPRel), the caster footprint
// and the reader outline the cull tightens to, the main camera (GPU LOD
// selection consumes it at cull time), the relevant shadow-caster content version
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
// not freeze it. A record is therefore only skippable (CullSettled) when its
// render's cull used the render's own fit (OnRendered's cullUsedFit), or when
// its fit equalled the previous frame's fit. Only a refit between the cull and
// the declaration costs one extra re-render.
//
// Fit-freeze qualification: with GE_SHADOW_FIT_FREEZE on, GPU LOD selection
// reads the FROZEN camera snapshot the fit carries. A refit can step that
// camera while landing byte-identical fit bytes, so equal fit bytes alone do
// not name one snapshot. The settle equality therefore includes CameraViewProj when
// the caller runs the freeze (Evaluate's includeCameraInSettle). Freeze off
// keeps the fit-only equality: the live camera changes every motion frame
// anyway, and at rest the fit and the camera are both unchanged.
//
// Pure CPU state machine: no device, no RenderServices — unit-testable. The
// caller (ShadowMapRenderFeature) owns input assembly, the enable flag
// (GE_SHADOW_STATIC_CACHE, default ON), and physical-lifetime invalidation
// (adopt-change / device rebuild), mirroring the planner's split between
// content identity and GPU-resource lifetime.

#include "Engine/Rendering/CascadeCasterOutline.h"
#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/FlatMap.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>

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
    CullNotSettled,      // last render refit after its cull, so the cull consumed a different fit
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
    // The outline of the cascade's readers (CascadeFrameData::CasterOutline). Frozen with the fit under the freeze.
    CascadeCasterOutline CasterOutline;
    // The caster cull planes of the fit (ShadowMapRenderFeature::ComposeScheduledCasterCullPlanes), on LightVPRel.
    // All zero excludes no caster. Evaluate does not compare them: they follow from the compared fit and cull switches.
    std::array<Mathematics::Vector4, 6> CasterCullPlanes{};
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

// The deforming casters of a view (WorldDrawBuilder::GetDeformingCasterInstances) as indices into the GPU scene
// `Rows`, with the margins that widen their bounds. SetHash and MarginRevision change when the set or a margin
// changes. Known false: each cascade takes every sway. The spans are borrowed for one call.
struct CascadeDeformingCasters
{
    bool Known = false;
    std::span<const uint32_t> Instances;
    std::span<const Rendering::GPUInstance> Rows;
    std::span<const float> DeformationMargins;
    uint64_t SetHash = 0;
    uint64_t MarginRevision = 0;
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

// A kept cascade's post-cull static caster records from the scatter readback, measured at or after the slot's count
// request (Records kUnknown: none), and the scatter frame of this declaration.
struct StaticCasterCount
{
    static constexpr uint32_t kUnknown = 0xFFFFFFFFu;
    uint32_t Records = kUnknown;
    uint64_t ScatterFrame = 0;
};

// What one cascade did in a frame after its cache check.
enum class CascadeFrameOutcome : uint8_t
{
    Drawn,    // the pass was declared
    Cached,   // the cache skipped the pass: the kept layer is exact
    Deferred, // the motion cap kept the layer one more frame
    Held,     // the cull skipped the cascade this frame: the kept layer stays until the next full cull
    OutcomeCount,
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

    // Folds attributed caster changes into the slot's epochs. A change reaches the requested fit `in` or the kept one
    // unless its light XY disk misses the rectangle (the depth clamps) or the CasterCullPlanes drop it. A sway moves
    // the deformation epoch only when a caster of `deforming` reaches the fit (DeformingCasterReaches).
    CasterEpochs TrackCasterChanges(uint32_t viewId, uint32_t slot, const CascadeRenderInputs& in,
                                    const ShadowCasterChangeSet& changes, const CascadeDeformingCasters& deforming);

    struct Decision
    {
        bool Skip = false; // true => do not declare the pass; retained layer is exact
        bool HasNeutralTint = false; // the same physical layer still holds white RGB and zero alpha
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
    // Does not change the committed record. OnRendered commits it.
    Decision Evaluate(uint32_t viewId, uint32_t slot, uint64_t frameStamp,
                      const CascadeRenderInputs& in, bool enabled,
                      bool includeCameraInSettle);

    // Read-only preview of the cause Evaluate resolves for `in`: no tracking update, no stats. The motion
    // plan needs it before the declare sites run Evaluate. `pendingUnderDraw` is the tracker mark that the
    // declare site consumes later; the preview and Evaluate share ResolveCause.
    CascadeCacheDirtyCause PeekCause(uint32_t viewId, uint32_t slot,
                                     const CascadeRenderInputs& in,
                                     DepthUnderDrawKind pendingUnderDraw) const;

    enum class LayerUpdate : uint8_t
    {
        Draw,           ///< The pass drew casters.
        ClearTint,      ///< The pass cleared the tint layer without drawing casters.
        RetainClearTint ///< The layer kept its clear value without a pass.
    };

    /// Commit after Evaluate, from pass execution. A culled pass cannot settle an unwritten layer.
    /// RetainClearTint commits during declaration only when both the old and new tint are neutral.
    /// `cullUsedFit` states that this render's cull ran on the fit of `in`: the next frame can then skip. False when
    /// the caller does not know: the render settles only when its fit equals the previous frame's.
    void OnRendered(uint32_t viewId, uint32_t slot, const CascadeRenderInputs& in,
                    LayerUpdate update = LayerUpdate::Draw, bool cullUsedFit = false);

    // The declare site gives the mark it consumed for the last render, before this frame's Evaluate.
    // A mark dirties the slot until the next OnRendered. The cache ignores an EmptySlice mark
    // after kQuietFramesForEmptySlice still frames: then the slice is empty.
    void MarkUnderDrew(uint32_t viewId, uint32_t slot, DepthUnderDrawKind underDraw);

    // Whether the next depth render might capture or restore a static layer, or must count its static casters for
    // the keep rule. Else a full render only reads the ordinary draw range, so the scatter need not also write the
    // two caster classes.
    bool MayUseStaticLayer(uint32_t viewId, uint32_t slot) const;

    // Reserves the view's one static capture of the frame for the cascade of `drawnMask` that saves most: the one with
    // the most static records, or one without a count. `in` holds each cascade's depth inputs. Call before the frame's
    // EvaluateStaticLayer; without a reservation the first slot that captures takes the frame.
    void ReserveStaticCapture(uint32_t viewId, uint64_t frameStamp, std::span<const CascadeRenderInputs> in,
                              uint32_t drawnMask);

    // Mode of a keeping slot that Evaluate did not skip (call after it). Restore: the static key (`in` without CasterEpoch,
    // DeformationEpoch, PhysicalId) matches the captured layer. Capture: the slot's holds promise restores that pay for the
    // copy; one per view per frame, to spread the copies. `captureAllowed` false keeps Full: the cull ran on another fit.
    StaticCasterLayerMode EvaluateStaticLayer(uint32_t viewId, uint32_t slot, uint64_t frameStamp,
                                              const CascadeRenderInputs& in, bool captureAllowed,
                                              const StaticCasterCount& count);

    // The keep rule. A slot keeps a layer unless its static records cannot pay for the copy of a restore: on at first,
    // off below the break-even count, on again at kKeepOnShare of it or more. A count decides only when the slot asked
    // for one: at a capture, and at a refit or a static change that finds a counted slot without a layer.
    bool KeepsStaticLayer(uint32_t viewId, uint32_t slot) const;
    // The scatter frame of the slot's open count request; nullopt when it asks for none.
    std::optional<uint64_t> StaticCountRequest(uint32_t viewId, uint32_t slot) const;
    // Unit: static records per megatexel of the layer. The break-even of a restore copy against a full draw, from the
    // most favorable measured pair (4096² D32: a 0.057 ms copy against a 0.142 ms full static pass of 17 records).
    static constexpr double kBreakEvenStaticRecordsPerMegatexel = 0.4;
    // A slot that keeps no layer turns it on again only at this multiple of the break-even, so a count at the
    // break-even does not switch the layer off and on in turn.
    static constexpr double kKeepOnShare = 2.0;

    // Commit: the capture for (viewId, slot) recorded with `in`. Call from pass exec.
    void OnStaticLayerCaptured(uint32_t viewId, uint32_t slot, const CascadeRenderInputs& in);

    // Drops the slot's static layer (the view's static layers are a fresh physical).
    void DropStaticLayer(uint32_t viewId, uint32_t slot, CascadeCacheDirtyCause cause);
    // Drops every slot's static layer, its keep decision and its count, and ends its hold: the next capture waits until
    // the static content holds again.
    void DropStaticLayers(CascadeCacheDirtyCause cause);

    // Why the slot's last valid static layer was dropped (FirstRender when none was dropped).
    CascadeCacheDirtyCause LastStaticLayerDropCause(uint32_t viewId, uint32_t slot) const;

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
        // The renders of a slot that can keep a static layer, by mode.
        std::array<uint64_t, static_cast<size_t>(StaticCasterLayerMode::ModeCount)> StaticModeCounts{};
        // The reach tests of TrackCasterChanges: caster changes and deforming rows against one cascade fit.
        uint64_t CasterChangeTests = 0;
    };
    // Per-view aggregate across all slots. Returns a zero Stats for an
    // unknown view.
    Stats GetStats(uint32_t viewId) const;
    // Each cascade's running stats (its depth slot and its glass-tint twin), or null for an unknown view.
    const std::array<Stats, kMaxCascadesPerView>* FindCascadeStats(uint32_t viewId) const;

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

    // Frames of one cascade by outcome, the cause of each Drawn frame, and what changed its casters. Totals since the
    // view's first count, except LargestDisplacementBound.
    struct OutcomeCounts
    {
        std::array<uint64_t, static_cast<size_t>(CascadeFrameOutcome::OutcomeCount)> Frames{};
        std::array<uint64_t, static_cast<size_t>(CascadeCacheDirtyCause::CauseCount)> DrawnCauses{};
        // The changes of each bounded advance that reach the cascade's requested or kept layer, by source.
        std::array<uint64_t, static_cast<size_t>(ShadowCasterChangeSource::Count)> ChangesBySource{};
        // Advances that the cache cannot bound: an unbounded change, a missed advance or another world.
        uint64_t UnboundedAdvances = 0;
        // Advances that moved the cascade's deformation epoch.
        uint64_t DeformedAdvances = 0;
        // The largest known displacement bound of a change that reached the cascade, in meters. A maximum, not a total.
        float LargestDisplacementBound = 0.0f;
        // The draws of a cascade that can keep a static layer, by mode.
        std::array<uint64_t, static_cast<size_t>(StaticCasterLayerMode::ModeCount)> StaticModes{};
    };
    using ViewOutcomeCounts = std::array<OutcomeCounts, kMaxCascadesPerView>;
    // Counts one frame of `cascade`. `cause` is the cause Evaluate returned this frame. The first count of a view
    // allocates its counts; the counts of a view that is never counted take no memory.
    void CountOutcome(uint32_t viewId, uint32_t cascade, CascadeFrameOutcome outcome, CascadeCacheDirtyCause cause);
    // The counts of a view, or null when CountOutcome never counted the view.
    const ViewOutcomeCounts* FindOutcomeCounts(uint32_t viewId) const { return m_OutcomeCounts.Find(viewId); }

    // Edge state for the caller's zero-hit storm tripwire of one cascade: stores `active`, returns what it replaced.
    // Parked with the stats, so a Reset starts a new episode and the first storm window after it warns again.
    bool ExchangeStormActive(uint32_t viewId, uint32_t cascade, bool active);

  private:
    // Whether a deforming caster reaches a slot's fit.
    enum class DeformingReach : uint8_t
    {
        Unknown,
        Holds,
        Misses,
    };
    // The holds that a slot remembers. Two hold a rhythm that alternates two lengths, and two holds of a new rhythm
    // replace the old one.
    static constexpr size_t kPastHolds = 2;
    static constexpr uint32_t kNoSlot = kSlotsPerView;
    struct SlotState
    {
        uint64_t ObservedWorldId = 0;
        uint64_t ObservedCasterEpoch = 0;
        uint64_t RelevantCasterEpoch = 0;
        uint64_t DeformationEpoch = 0;
        bool HasObservedCasters = false;
        // The last answer of DeformingCasterReaches, and the set, margins and fit that it holds for.
        DeformingReach Deforming = DeformingReach::Unknown;
        uint64_t DeformingSetHash = 0;
        uint64_t DeformingMarginRevision = 0;
        CascadeRenderInputs DeformingFit{};
        CascadeRenderInputs Rendered{}; // inputs at last committed render
        bool HasRendered = false;
        bool NeutralTint = false;
        bool CullSettled = false; // last render's cull used its fit, or its fit equalled the CONSECUTIVE previous frame's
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
        // The hold: the draws since the static content last changed (0 = none), and the inputs of the newest one.
        CascadeRenderInputs PrevStaticKey{};
        uint32_t HoldDraws = 0;
        // The last holds, newest first, each as its draws after the first: the restores that a capture on its first
        // draw serves.
        std::array<uint32_t, kPastHolds> PastRepeats{};
        // The static records of the slot's newest count.
        uint32_t StaticRecords = StaticCasterCount::kUnknown;
        // The keep rule: the slot keeps no layer, and its open count request (the scatter frame it waits from).
        bool KeepsNone = false;
        bool CountWanted = false;
        uint64_t CountRequestFrame = 0;
        CascadeCacheDirtyCause StaticDropCause = CascadeCacheDirtyCause::FirstRender;
    };
    struct ViewState
    {
        std::array<SlotState, kSlotsPerView> Slots{};
        // Running totals per cascade: slot s counts in cascade s % kMaxCascadesPerView.
        std::array<Stats, kMaxCascadesPerView> CascadeStats{};
        // The slot that the capture of frame CaptureFrameStamp is reserved for; kNoSlot once a slot took it.
        uint32_t CaptureSlot = kNoSlot;
        // Window-log bookkeeping, held here rather than by the caller so it
        // shares the totals' lifetime exactly (see ConsumeStatsWindow).
        std::array<Stats, kMaxCascadesPerView> LoggedSnapshot{};
        std::array<bool, kMaxCascadesPerView> StormActive{};
        uint64_t CaptureFrameStamp = 0; // the frame of the view's last capture (0 = none)
    };

    // Drops a valid static layer.
    static void InvalidateStaticLayer(SlotState& s, CascadeCacheDirtyCause cause);
    // Decides an open count request with `count`, and opens one at a refit or a static change of a counted slot
    // without a layer. A switch off drops the layer; each switch starts the hold over.
    static void ApplyKeepRule(SlotState& s, const CascadeRenderInputs& in, const StaticCasterCount& count);
    // Whether a capture of `staticRecords` pays on the slot's next draw: when the static content holds until then, and
    // when only the fit or the camera changes. MayUseStaticLayer reads both at the cull, so the scatter of each capture
    // splits by class.
    static bool CapturePaysInHold(const SlotState& s, uint32_t staticRecords);
    static bool CapturePaysAtRefit(const SlotState& s, uint32_t staticRecords);
    // Whether the draw of `in` captures when the view's capture of the frame is free. Call before CountStaticHold.
    static bool WantsCapture(const SlotState& s, const CascadeRenderInputs& in);
    // Counts the draw of `in` in the slot's hold. A change of the static content ends the hold and starts one.
    static void CountStaticHold(SlotState& s, const CascadeRenderInputs& in);
    static void EndStaticHold(SlotState& s);
    // The past holds once the slot's present hold, which has a draw, ends.
    static std::array<uint32_t, kPastHolds> PastRepeatsAfterHold(const SlotState& s);
    // Counts a draw of the slot in `mode`, in the stats and in the view's outcome counts when it has them.
    void CountStaticLayerMode(ViewState& view, uint32_t viewId, uint32_t slot, StaticCasterLayerMode mode);
    // True unless no caster of `deforming` reaches the requested fit `in`, with the kept layer at that fit. It tests
    // the casters again only when the set, the margins or the fit differ from the last answer's. Each test adds one to
    // `tests`.
    static bool DeformingCasterReaches(SlotState& s, const CascadeRenderInputs& in,
                                       const CascadeDeformingCasters& deforming, uint64_t& tests);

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
    FlatMap<uint32_t, ViewOutcomeCounts> m_OutcomeCounts;
};

} // namespace Engine::Renderer
} // namespace GameEngine
