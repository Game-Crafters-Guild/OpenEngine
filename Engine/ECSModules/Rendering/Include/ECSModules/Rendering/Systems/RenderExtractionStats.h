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
    double LightsMs = 0.0;  // light-extraction query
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
    uint32_t EscalationReasonBits = 0; // why the full lane ran (0 on fast ticks)
    uint32_t FeedPatchedCount = 0;     // dirty entities patched this fast tick
    uint32_t DeltaFrame = 0;           // 1 = a structural change took the delta lane
    uint32_t DeltaPreparedCount = 0;   // renderables the delta lane re-prepared
    // Membership digest terms hashed this tick: the records prepared by a full or structural delta pass,
    // 0 on a fast frame. More means a term was hashed twice.
    uint32_t DigestTermsHashed = 0;
    uint32_t SubsetRefreshedCount = 0; // always-refresh rows re-prepared or tombstoned this fast tick
    // Renderers that the last full pass could not draw yet, by cause. A material GUID that never
    // resolves stays in PendingMaterialLoad.
    uint32_t PendingMeshEntry = 0;     // mesh registry entry absent (streaming)
    uint32_t PendingMaterialLoad = 0;  // material GUID set but not registered yet
    uint32_t PendingPipeline = 0;      // material pipeline still compiling
    uint32_t PendingSentinelIndex = 0; // mesh/material GPU index still the ~0u sentinel
    uint32_t PendingUnresolvedTransform = 0; // WorldTransform not resolved yet (Version 0)
    // Renderers that got no GPU scene row at the last full or delta pass, because the GPU
    // scene holds its row limit. They are not drawn. Not part of the pending count.
    uint32_t RefusedRowCount = 0;
    // Scene-composition counts. The untimed rest of a tick is cleanup only when the particle,
    // volume and ocean counts are 0.
    uint32_t ParticleEmitterCount = 0;
    // Particles alive after the frame's simulation tick, and that tick's
    // wall time in milliseconds.
    uint32_t LiveParticles = 0;
    float ParticleSimulationMs = 0.0f;
    uint32_t VolumeCount = 0;
    uint32_t OceanCount = 0;
};
} // namespace GameEngine::Engine::Renderer
