#pragma once

#include <cstdint>

namespace GameEngine
{
namespace Engine
{
namespace Renderer
{

/// What the last executed scatter dispatch wrote into the crossfade tail, as
/// reduced from the host-visible cursor mirror one or more app frames later.
struct LodCrossfadeTailObservation
{
    /// False when no usable reading exists: none was reduced yet, or the last one was
    /// structurally invalid (no slice reduced, a tail-capable slice with no stats row, no readback).
    /// The rule treats false as "a fade may be live"; there is no safe default zero.
    bool     Valid = false;
    /// Sum of every scheduled slice's tail row cursors. Non-zero means the last
    /// executed dispatch emitted at least one record PAIR, i.e. a transition was
    /// mid-dissolve when it ran.
    uint32_t TailRecords = 0;
    /// Scatter recompute-cause count after the frame that this reading describes,
    /// however late the reading arrived. The reading describes every dispatch up
    /// to that count and none after it.
    uint64_t RecomputeCount = 0;
};

/// Carried across frames so repeat calls within one frame replay one verdict.
struct LodCrossfadeLivenessState
{
    uint64_t ResolvedFrame = ~0ull;
    bool     Verdict = false;
};

/// Can a crossfade tail still hold a live (mid-dissolve) record pair?
///
/// Idle elision is a fixed point for every other scatter rule, so skipping a
/// dispatch whose inputs settled reproduces the retained records exactly. A fade
/// is not: if the scatter stops running mid-transition the last frame's record
/// pair persists and the object stays permanently half-dissolved — every fading
/// instance drawn twice forever, and (while the frozen weight sits at or below
/// the Bayer dither's largest threshold, 15/16) 1 pixel in 16 of the OUTGOING
/// level stippled on screen. The caller therefore holds elision off while this
/// returns true.
///
/// The verdict is an OBSERVATION, not a prediction. Two facts make a zero tail
/// count sufficient:
///  - a transition can only START inside a dispatch, because starting one means
///    the shader picked a level that differs from the instance's history;
///  - a dispatch whose recorded inputs are byte-identical to the previous one
///    picks the same level for every instance, so it cannot start a transition.
///    (The frame clock is deliberately outside that record — it only advances
///    and completes fades already in flight, never starts one.)
/// So if the newest dispatch that ran with a recompute cause wrote no tail
/// records, and every dispatch since had identical inputs, nothing is fading and
/// the retained records are the settled single ones.
///
/// `currentRecomputeCount` makes the second clause checkable. A reading arrives one or more
/// frames after the frame it describes; a recompute after that frame may have started a fade
/// the reading cannot see, so a stamp mismatch is "unknown", not "settled".
///
/// This cannot latch itself open. A frame held awake by this very suppression
/// re-evaluates its gate with unchanged inputs, which resolves the cause
/// `Skipped` (RecomputeElision.cpp — the cause is resolved independently of
/// whether elision was allowed) and `Skipped` is not one of the recompute
/// causes. So the tag stops advancing while suppression runs, and the rule
/// releases as soon as a zero reading arrives.
///
/// Elision suppression is the ONLY consumer. Nothing in pass declaration reads
/// it: the depth prepass and the colour pass both draw the crossfade tails, so
/// no attachment's access mode depends on whether a fade is live.
///
/// `frameIndex` makes the verdict per-FRAME rather than per-call. The frame
/// spine pushes the elision context once per scatter call (owner spine, each
/// utility view, then phase B), and a mid-frame recompute by one call must not
/// flip the verdict the earlier calls already acted on.
///
/// Returns false whenever the feature is off (`durationSeconds` <= 0).
bool ResolveCrossfadeLiveness(float durationSeconds,
                              const LodCrossfadeTailObservation& observation,
                              uint64_t currentRecomputeCount, uint64_t frameIndex,
                              LodCrossfadeLivenessState& state);

} // namespace Renderer
} // namespace Engine
} // namespace GameEngine
