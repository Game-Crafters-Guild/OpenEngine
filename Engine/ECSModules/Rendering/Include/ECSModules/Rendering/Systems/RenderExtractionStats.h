#pragma once

#include <cstdint>

namespace GameEngine::Engine::Renderer
{
/// One RenderExtractionSystem's sub-phase wall-clock timing and counters, written at the end of each of
/// its ticks. They describe the world that system extracts, never another world on the same render
/// services. Last-tick values plus a short windowed mean and max, so one poll is stable at a low frame rate.
struct RenderExtractionStats
{
    // Wall-clock milliseconds for the last extraction tick.
    double TotalMs = 0.0;
    double ChangeProbesMs = 0.0; // the tests that choose the tick's lane, column change probes included
    double LightsMs = 0.0;       // light-extraction query
    double VolumesMs = 0.0;      // post-process volume query and each view's blend
    double ParticlesMs = 0.0;    // end of the simulation, draw build and upload, on this system's thread
    double LightSortMs = 0.0;    // order of the world's lights, the particle lights included
    double GatherMs = 0.0;  // world-mesh renderable records-gather query
    double ProcessMs = 0.0; // per-record rebuild + GPUScene update + submission build
    // ProcessMs is the sum of a parallel prepare (per-record compute) and a serial apply
    // (GPUScene writes and the submission merge). Both read 0 on fast frames.
    double PrepareMs = 0.0;
    double ApplyMs = 0.0;
    double SubmitMs = 0.0;  // SubmitWorldSubmissions batch

    // Windowed aggregates over the ticks in the system's stats window.
    double TotalMsMean = 0.0;
    double GatherMsMean = 0.0;
    double ProcessMsMean = 0.0;
    double PrepareMsMean = 0.0; // parallel prepare (0 on fast frames)
    double ApplyMsMean = 0.0;   // serial apply (0 on fast frames)
    double TotalMsMax = 0.0;

    // Last-tick counters. On a fast tick RecordCount, RebuildCount and SkippedCount describe the
    // last full pass; FastFrame and FeedPatchedCount describe the tick. On a delta tick RecordCount
    // describes the last full pass; RebuildCount, SkippedCount and DeltaPreparedCount the delta pass.
    uint32_t RecordCount = 0;     // renderable records gathered
    uint32_t SubmissionCount = 0; // per-view submissions produced
    uint32_t RebuildCount = 0;    // records that MISSED the dirty-skip (rebuilt + uploaded)
    uint32_t SkippedCount = 0;    // records that HIT the dirty-skip

    // Which lane each tick took. RenderExtractionSystem::EscalationReason holds the reason bits;
    // a change of the view set has a bit of its own.
    uint32_t FastFrame = 0;            // 1 = this tick took the dirty-feed fast path
    uint32_t FastFramesInWindow = 0;   // fast ticks within the stats window
    uint32_t WindowTicks = 0;          // ticks currently in the stats window
    uint32_t EscalationReasonBits = 0; // why the full or the delta lane ran (0 on fast ticks)
    uint32_t FeedPatchedCount = 0;     // dirty entities patched this fast tick
    uint32_t DeltaFrame = 0;           // 1 = a structural change took the delta lane
    uint32_t DeltaPreparedCount = 0;   // renderables the delta lane re-prepared
    // Membership digest terms hashed this tick: the records prepared by a full or structural delta pass,
    // 0 on a fast frame. More means a term was hashed twice.
    uint32_t DigestTermsHashed = 0;
    uint32_t SubsetRefreshedCount = 0; // always-refresh rows re-prepared or tombstoned this fast tick
    uint32_t SubsetReadCount = 0;      // always-refresh members whose components this fast tick read again
    uint32_t SubsetMotionCount = 0;    // of those, the members read only for motion, with mesh and material kept
    uint32_t SubsetMemberCount = 0;    // renderers in the always-refresh subset
    // Renderers that the last full or delta pass could not draw yet, by cause. A material GUID that never
    // resolves stays in PendingMaterialLoad.
    uint32_t PendingMeshEntry = 0;     // the mesh handle names no registered mesh
    uint32_t PendingMaterialLoad = 0;  // material GUID set but not registered yet
    uint32_t PendingPipeline = 0;      // material pipeline still compiling
    uint32_t PendingSentinelIndex = 0; // mesh/material GPU index still the ~0u sentinel
    uint32_t PendingPose = 0;          // WorldTransform not resolved yet, or no skin palette published in the frame
    // Renderers with no mesh handle, or with no material of their own or of their mesh. Not part of the pending count.
    uint32_t WaitingCount = 0;
    // Renderers that got no GPU scene row at the last full or delta pass, because the GPU
    // scene holds its row limit. They are not drawn. Not part of the pending count.
    uint32_t RefusedRowCount = 0;
    // The shadow caster changes of this tick, counted also past the ceiling of the change store
    // (kMaxCasterChangesPerClass). Past it a class names no caster, and every cascade and shadowed point light redraws.
    uint32_t PosedCasterCount = 0;         // casters drawn with a skin palette in a tick with a pose change (else 0)
    uint32_t MovedDynamicCasterCount = 0;  // changed rows of the dynamic class
    uint32_t MovedStaticCasterCount = 0;   // changed rows of the static class
    // What passed the ceiling (CasterChangeOverflow). The posed and the moved dynamic casters share one ceiling. The
    // package producers join the store after the tick, so an overflow at their join shows one tick late.
    uint32_t CasterChangeOverflowBits = 0;
    uint32_t UnboundedCasterCauseBits = 0; // why no sphere bounds the change (RenderExtractionSystem::UnboundedCasterCause)
    uint32_t UnboundedCasterFramesInWindow = 0; // ticks with a cause bit within the stats window
    // Scene-composition counts. The untimed rest of a tick is the wind sample, the ocean count and the shadow caster
    // report; on a structural delta tick also its gather and slot bookkeeping; on a full tick also the cleanup and
    // the rebuild of the retained state.
    uint32_t ParticleEmitterCount = 0;
    // Particles alive after the frame's simulation tick, and the time that the tick took on the thread of the ECS
    // update in milliseconds: its start and its end, without the work of the job workers.
    uint32_t LiveParticles = 0;
    float ParticleSimulationMs = 0.0f;
    uint32_t VolumeCount = 0;
    uint32_t OceanCount = 0;
};
} // namespace GameEngine::Engine::Renderer
