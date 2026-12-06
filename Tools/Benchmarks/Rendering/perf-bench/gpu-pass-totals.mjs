// Per-pass GPU timings from get_gpu_profiler, reduced over a capture window.
//
// Under encoder-span timing (Metal) every pass recorded into one encoder
// reports that encoder's whole span (spanShared), so adding gpuSpanMs over a
// group of passes counts one measurement once per pass. The render graph's
// fold marks exactly one pass per measurement spanCounted: the same decision
// behind resolveStats.distinctSpanGpuMs and the Editor's Visual Profiler total.
// A group total therefore adds only the counted passes. A shared encoder that
// carries passes of two groups is charged to the group of its counted pass, so
// per frame the group totals never add up to more than distinctSpanGpuMs. Over
// a capture window each pass is averaged over every sample that carries a GPU
// frame, and a frame without the pass adds 0 ms, so the window's group totals
// also stay within the mean distinctSpanGpuMs. Under pipeline-point timing
// (Vulkan) every pass is counted and nothing changes.

// samples: [{ gpu: <get_gpu_profiler response> }, ...]
// Returns [{ name, gpuSpanMs, countedGpuMs }] sorted by gpuSpanMs, each the
// mean per frame over the samples that carry a GPU frame (gpu.lastFrame), the
// samples that bench.mjs averages totalGpuMs over. countedGpuMs is the part of
// the pass's span that is not already counted on another pass.
export function reducePassTimings(samples) {
    const byName = new Map();
    let frames = 0;
    for (const sample of samples) {
        if (!sample.gpu?.lastFrame)
            continue;
        frames += 1;
        for (const pass of sample.gpu.lastFrame.passes ?? []) {
            if (typeof pass.spanCounted !== 'boolean')
                throw new Error(`get_gpu_profiler pass '${pass.name}' has no spanCounted; the editor build predates it`);
            const totals = byName.get(pass.name) ?? { span: 0, counted: 0 };
            totals.span += pass.gpuSpanMs;
            if (pass.spanCounted)
                totals.counted += pass.gpuSpanMs;
            byName.set(pass.name, totals);
        }
    }
    return [...byName.entries()]
        .map(([name, totals]) => ({ name, gpuSpanMs: totals.span / frames, countedGpuMs: totals.counted / frames }))
        .sort((x, y) => y.gpuSpanMs - x.gpuSpanMs);
}

// GPU ms of the passes whose name starts with prefix, each measurement once.
export function groupGpuMs(passMeans, prefix) {
    return passMeans
        .filter(p => p.name.startsWith(prefix))
        .reduce((sum, p) => sum + p.countedGpuMs, 0);
}
