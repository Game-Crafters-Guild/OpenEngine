#pragma once

#include <cstdint>

namespace Rendering { class IDevice; namespace RenderGraph { class RGFrame; } }

namespace GameEngine
{

// The draws skipped since the last sample: `total` less `lastSampleTotal`, which then becomes
// `total`. A total below the last sample (a rebuilt device starts again at 0) is the count itself.
inline uint64_t TakeSkippedIndirectDrawsSinceLastSample(uint64_t total, uint64_t& lastSampleTotal)
{
    const uint64_t frameCount = total >= lastSampleTotal ? total - lastSampleTotal : total;
    lastSampleTotal = total;
    return frameCount;
}

// Collects per-frame engine stats (VRAM, draw calls, render-graph counts,
// physics, audio, etc.) and pushes them into DebugMetrics. `frame` is the main
// window's live render graph (may be null) — source for the Render/* counters.
// Called from EditorApplication::Update. No-op when GE_ENABLE_METRICS is unset.
void CollectEditorDebugMetrics(Rendering::IDevice* device,
                               Rendering::RenderGraph::RGFrame* frame);

} // namespace GameEngine
