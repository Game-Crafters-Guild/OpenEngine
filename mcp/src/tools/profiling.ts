import * as fs from "fs";
import * as path from "path";
import { z } from "zod";
import { editorCall } from "../editor-call.js";
import {
  defaultOutputDir,
  ensureServiceRunning,
  kDefaultServicePort,
  newestRgpSince,
  panelCaptureArgs,
  resolveRgpClis,
  runPanelCapture,
  snapshotRgpFiles,
} from "../profiling/rgp.js";
import { defineTool, type ToolDef, ToolError } from "../registry.js";
import { entityHandle } from "../schema.js";
import { proxyTool } from "./proxy.js";

/**
 * A world point as `[x, y, z]`. A factory, not a shared const: one zod instance reused across two
 * properties emits a `$ref` for the second instead of inlining it (vec3Tuple()).
 * Unlike vec3Tuple() it also takes the JSON text the CLI passes.
 */
function worldPoint() {
  return z.preprocess(
    (val) => {
      if (typeof val === "string") {
        try { return JSON.parse(val); } catch { return val; }
      }
      return val;
    },
    z.array(z.coerce.number()).length(3),
  );
}

/** Image name the panel CLI is asked to capture. */
const kEditorProcessName = process.platform === "win32" ? "Editor.exe" : "Editor";

/** Default seconds of GPU work to record when the caller names no duration. */
const kDefaultCaptureDurationSec = 5;

/** What the vendor gate reads out of get_gpu_tooling. */
interface GpuTooling {
  vendor?: string;
  vendorId?: number;
  hardware?: string;
}

/**
 * Refuse on anything but AMD, naming the hardware actually detected.
 *
 * The gate runs before any CLI is resolved or spawned: a Radeon capture on a
 * non-Radeon GPU cannot succeed, so attempting it would only produce a slower,
 * less legible failure than saying so up front.
 */
async function requireAmdGpu(): Promise<GpuTooling> {
  const tooling = await editorCall("get_gpu_tooling") as GpuTooling;
  if (tooling?.vendor !== "AMD") {
    const hardware = tooling?.hardware ?? "unknown hardware";
    const vendor = tooling?.vendor ?? "Unknown";
    throw new ToolError(
      `rgp_capture needs an AMD Radeon GPU. This machine reports vendor ${vendor} — ` +
      `${hardware} (vendorId ${tooling?.vendorId ?? "unknown"}), so no Radeon GPU Profiler ` +
      `capture is possible here. Refusing rather than attempting it.\n` +
      `Required: an AMD Radeon GPU, the developer-mode Radeon driver, and the Radeon ` +
      `Developer Tool Suite (RadeonDeveloperServiceCLI + RadeonDeveloperPanelCLI).\n` +
      `UNVERIFIED-ON-AMD: this refusal is the only path of rgp_capture that has ever been ` +
      `executed. The AMD-side capture flow is untested.`);
  }
  return tooling;
}

export const tools: ToolDef[] = [
  proxyTool({
    name: "get_render_stats",
    category: "profiling",
    description: "Get rendering performance statistics. renderServices.clusteredLightLimit is the per-view clustered local-light cap, renderServices.droppedClusteredLights is the highest dropped clustered-light count across live views, and renderServices.views[].droppedClusteredLights reports each view's dropped count from its latest LightUploadNode upload. renderServices.skippedIndirectDraws is the running total of indirect-count draws the backend skipped in whole or in part because it could not encode them (on Metal: the memory for their indirect commands was refused); a rise means a frame lost draws. WebGPU's walk-limit drops are not counted. renderServices.ibl.bakeCount counts the image-based-lighting bakes (sky and reflection probes) since the renderer started, with framesSinceBake (absent before the first bake): a capture is settled once bakeCount stops rising. renderServices.pipelineReadiness counts the pipeline work that stopped a frame since the editor started: frameThreadCompiles (shader compiles that it ran or waited for; lastFrameThreadCompile names the last one) and frameBuilds (pipeline builds that the frame thread, or a thread that recorded a pass, ran or waited for; longestFrameBuildMs is the longest, and recentFrameBuilds lists the newest 64 with pass, pipeline, ms and waited). Take the difference of two reads around an action. variantCacheCounts holds the pipeline variant cache's sizes (colorInstanced, depthInstanced, sharedDepth), asyncVariantCompiles (a running count of variant compiles; it rises when a shader edit lands a new pipeline) and drawsOnEarlierShadingVariant: the draws of the last finished frame that still showed their view's shading from before a live switch of a shading term (a shadow mode, screen-space shadows, fog, clouds or ambient occlusion) while the variants with the new terms compile. After such a switch, a tool waits for 0 before a capture, with a time limit: a variant that does not build keeps its draws above 0, and the log names it. renderServices.ibl.source names the environment that the image-based lighting uses: \"probe\" (with probeEntity, the probe's entity id as get_scene_hierarchy reports it, and probeWorld, the id of the world that holds it), \"sky\", or \"none\" (no probe and no active sky: the image-based lighting adds no light). renderServices.ibl.skyBakeAltitude is the height that the sky's lighting cubes baked at, in world meters above the planet's sea level, and renderServices.ibl.skyBakeUp {x, y, z} is the local up of that bake's eye in world space (the cubes' +Y). renderServices.renderThreadCpu.ecsSystems[].maxMs is each ECS system's slowest update since tracking began; pass resetSystemMaxima:true to clear it after this read, so the next read reports the worst single frame in between (read, act, read). ecsSystems[].runsNow is false for a system that the frame's system pass skips now: a disabled one, or one that runs only in Play while the editor is in edit mode. Tracking starts at the first read, so that read has no rows; a system has a row only after it updated once since then. renderServices.extraction holds the extraction timings and counters of the world that the rendering loop extracts (the engine's primary world; thumbnail and preview worlds are not in it), and is null when no rendering loop runs. Its caster fields tell why every sun cascade and shadowed point light redraws: posedCasterCount (casters drawn with a skin pose; 0 when no pose changed), movedDynamicCasterCount and movedStaticCasterCount (changed shadow casters by class); casterChangeOverflowBits, the classes past the ceiling of 16384 changed casters in one frame (1 static, 2 dynamic, 4 with 2: a posed caster passed it; posed and moved casters share the dynamic ceiling, so compare their sum with it; a bit with the sum inside the ceiling comes from casters that joined after the count, one frame late); unboundedCasterCauseBits (1 a list overflow, 2 a pose change in a frame with no view, 4 more releases than the engine retains, 8 a mesh reload, 16 a material change, 32 a view change, 64 GE_SHADOW_PROXIMITY=0); and unboundedCasterFramesInWindow, the ticks with a cause among the last windowTicks. renderServices.shadowArc.slices[] holds the scatter's per-slice counts of the newest frame the GPU has completed, with that frame's number in frame; instancesPerLevel (instances drawn at each level of detail), sizeCulled (instances the small-object cull dropped), trianglesPerLevel (triangles at each level, by the level of each draw record; they add up to drawnTriangles), farQuadRows (far-form quads drawn at level 0, part of instancesPerLevel[0]; a quad that fades out as its model comes near counts at no level and not here), farQuadTriangles (the triangles of every far-form quad record, also of one that fades out; part of trianglesPerLevel[0]) and subTexelCasters (instances whose bounding sphere is narrower than one texel of the slice's directional cascade; 0 in a slice with no cascade texel: camera, spot, area and point slices, and every slice on the compatibility profile) are counted only when statsEnabled is true (GE_SCATTER_STATS=1). With the same switch, renderServices.cascadedShadows.views[].cascadeCache[] gives each cascade's frames since counting began: drawn, cached (the cache skipped it), deferred (the motion cap kept the old layer), held (the cull skipped it), and drawnCauses, the cause of each drawn frame by name (camera: the camera moved; fit: the fit moved with a still camera, as when the sun turns; deformed: a swaying caster; casters: a caster changed; cached: nothing changed but the static cache is off (GE_SHADOW_STATIC_CACHE=0); first, settle, config, phys, underdraw, contrib, contribchg: the other causes). Each cascadeCache[] entry also has changes, the caster changes that reached the cascade, by source: transform (a written row changed a caster's placement or another of its inputs), pose (a skin pose changed), presence (a caster appeared or vanished, or its mesh changed in place), deformed (frames in which a swaying caster made the cascade stale), unbounded (frames whose changes the cache could not place, which refresh every cascade), and largestBound, the largest known distance in meters that a change moved a caster (a maximum since counting began, not a total); reachTests, the tests of the cascade's caster changes and deforming casters against its fit (a steady sway adds none; counted also while the stats are off); and staticModes, the draws of a cascade that can keep a static layer, by mode (full, capture, restore); take the difference of two reads. renderServices.hlod gives the HLOD clusters of the bound world (clusters), those that draw their proxy in place of their members (proxyClusters) and the proxy entities of those clusters (residentProxies). renderServices.shadowArc.crossfadeCensus is the reading that keeps the scatter's idle elision off while a level-of-detail crossfade can be live: with a crossfade duration above 0 (set_lod crossfadeDuration), the scatter can go idle only while valid is true, tailRecords is 0 and recomputeCount equals currentRecomputeCount. renderServices.gpuCulling.occlusion.frame names the frame of the occlusion counters; it is absent until a frame completes after the first read, because the counters are copied back only once something reads them. Each of these frame numbers is its own statistic's frame counter, not the editor's frameCount. renderServices.indirectSlots is in the reply only with indirectSlots:true: {passes[{pass, viewId, cascadeIndex, phase, draws, reservedSlots}], draws, reservedSlots}, the command slots that each pass's indirect-count draws reserved in the last ended app frame (a draw reserves its maximum draw count before the GPU writes the real count), and the frame's sums. A row's viewId, cascadeIndex (255: no cascade) and phase find the slice's GPU-written count in renderServices.shadowArc.slices. The request starts the tally, so the first reply after a start has no rows: read again two or more app frames later (frameCount) for a counted frame. Each request with indirectSlots:true keeps the tally on for 7200 app frames (one minute at 120 fps; fps is in this reply); when 7200 frames end with no such request, the tally stops and its rows empty. Without indirectSlots, a read starts no tally.",
    schema: {
      resetSystemMaxima: z.coerce.boolean().optional().describe("Clear every ECS system's maxMs after this read (default false)"),
      indirectSlots: z.coerce.boolean().optional().describe("Start or keep the indirect command slot tally and return renderServices.indirectSlots (default false)"),
    },
    params: ({ resetSystemMaxima, indirectSlots }) => ({
      resetSystemMaxima: resetSystemMaxima ?? false,
      indirectSlots: indirectSlots ?? false,
    }),
  }),

  proxyTool({
    name: "get_validation_stats",
    category: "profiling",
    description: "Exact per-VUID Vulkan validation-error stats: counts, first-occurrence message/objects/labels + frame stamps, suppressed and overflow counters. Immune to log-ring eviction and log thinning. Workflow: call with reset:true, run the phase under test, call again and assert the deltas are zero.",
    schema: {
      reset: z.coerce.boolean().optional().describe("Reset counters after reading (default false)"),
    },
    params: ({ reset }) => ({ reset: reset ?? false }),
  }),

  proxyTool({
    name: "get_gpu_tooling",
    category: "profiling",
    description: "What sits between the engine and the GPU right now: vendor + raw vendorId, hardware string, whether GPU debug labels are LIVE on this device (the entry points actually resolved — not merely that the build has label calls compiled in), whether the engine enabled the validation layer on this instance (request-derived; an externally injected layer reads false here and surfaces in attachedTools instead), and which capture/profiling tools (RenderDoc, Nsight, RGP) are attached via the runtime's tooling query. toolingInfoAvailable:false means the runtime could not be asked at all, which is distinct from an empty attachedTools (asked, nothing attached). Use as a capture/profiling preflight and to prove a measurement was not taken through a capture layer.",
    schema: {},
  }),

  defineTool({
    name: "rgp_capture",
    category: "profiling",
    actsOnHost: true,
    // The one-line help catalog shows only the first sentence, so the warning
    // has to be inside it to reach the discovery surface at all.
    description:
      "Capture a Radeon GPU Profiler trace of the running editor (UNVERIFIED ON AMD HARDWARE). " +
      "Requires an AMD Radeon GPU, the developer-mode driver, and the Radeon Developer Tool Suite " +
      "(RadeonDeveloperServiceCLI + RadeonDeveloperPanelCLI). Written and refusal-path-tested on " +
      "an NVIDIA machine; the AMD-side flow has not been executed. Verify on AMD before relying " +
      "on it.",
    schema: {
      outputDir: z.string().optional().describe("Directory to write the .rgp into (default: build/rgp-captures)"),
      // Positive: a zero or negative duration reaches execFile as an invalid
      // timeout and throws ERR_OUT_OF_RANGE, which the capture's catch-all
      // would report as a panel failure — a misattributed error.
      durationSec: z.coerce.number().int().positive().optional().describe("Seconds of GPU work to record (default: 5)"),
    },
    run: async ({ outputDir, durationSec }) => {
      // Vendor gate first — it is the cheapest refusal and the only one that
      // can fire on non-Radeon hardware.
      const tooling = await requireAmdGpu();

      const clis = resolveRgpClis();
      const service = await ensureServiceRunning(clis);
      const dir = outputDir ? path.resolve(outputDir) : defaultOutputDir();
      fs.mkdirSync(dir, { recursive: true });

      const duration = durationSec ?? kDefaultCaptureDurationSec;
      // Baseline for the output scan, taken before the trigger so a stale .rgp
      // already in the directory cannot be reported as this run's capture.
      const baseline = snapshotRgpFiles(dir);
      const args = panelCaptureArgs({
        processName: kEditorProcessName,
        outputDir: dir,
        durationSec: duration,
        servicePort: kDefaultServicePort,
      });
      // Give the panel the capture window plus headroom to attach and flush.
      const panel = await runPanelCapture(clis, args, (duration + 60) * 1000);
      const capture = newestRgpSince(dir, baseline);

      const logs = { panel: panel.logFile, service: service.logFile ?? null };
      if (!capture) {
        throw new ToolError(
          `No .rgp appeared in ${dir} after the capture (panel exit ${panel.exitCode}).\n` +
          `UNVERIFIED-ON-AMD: the panel invocation and the output location are both untested — ` +
          `check the logs and the panel's own --help for the correct flags.\n` +
          `Panel log: ${logs.panel}\nService log: ${logs.service ?? "(service was already running)"}\n` +
          `Invocation: ${clis.panelCli} ${args.join(" ")}`);
      }

      return {
        data: {
          capture: capture.filePath,
          sizeBytes: capture.sizeBytes,
          outputDir: dir,
          durationSec: duration,
          gpu: { vendor: tooling.vendor, hardware: tooling.hardware },
          clis: { serviceCli: clis.serviceCli, panelCli: clis.panelCli, resolvedVia: clis.source },
          service: { alreadyRunning: service.alreadyRunning, pid: service.pid ?? null },
          panelExitCode: panel.exitCode,
          invocation: [clis.panelCli, ...args],
          logs,
          unverified:
            "UNVERIFIED-ON-AMD: this flow has never been executed on AMD hardware. Confirm the " +
            "trace opens in Radeon GPU Profiler and that engine debug-utils labels appear as user " +
            "markers before trusting it.",
        },
      };
    },
  }),

  proxyTool({
    name: "get_terrain_stats",
    category: "profiling",
    description: "Get CBT terrain tessellation-health stats (occupancy, split demand vs served, merges wished vs served, overflow) with a plain-language diagnosis of whether the triangulation is converged, saturated, or deadlocked. mergeWished counts the merge requests queued in the last update (a triangle that asks to merge queues one only when its heap id is even, so a sibling pair queues at most one; at rest mergeCandidates counts every asking triangle) and mergeServed the merge groups that merged: a group merges in the same update when all of its triangles ask, so a request that does not merge waits on a neighbor the view still needs, and at rest mergeServed is 0 while mergeWished can stay above 0 on a correct tree. overflowTotal counts since the tree was last seeded, not since the process started. planetRadius, reliefAmplitude and reliefOctaves are null on a planar terrain; poolPressure is true when the kernels run the pool-pressure controller, which they do on a planar terrain with the screen-space metric only. waterPlane is the water plane the classify read on the last frame: source is 'ocean' (the ocean's sea level), 'terrainSeaLevel' (the terrain's authored Sea Level), 'none' or 'notResolved' (no frame yet); surfaceY, marginM (the eye-depth path of water under surfaceY past which the seabed shows only faintly and refines coarser; 0 for opaque water: an authored sea level, whose seabed coarsens 2 m under it, or an ocean that gives the camera no seabed cover, whose seabed coarsens its visible depth under the sea level while the eye is over it) and submergedCoarsen (the threshold multiplier of the seabed below it) are null without a plane; applies is false without a plane and on a planet, where the kernels do not use it. Also names the kernel arm the device took: heapArm is 'wide' (64-bit heap IDs) or 'narrow' (u32 heap IDs — the arm a device without 64-bit shader integer support falls back to), and subdivCeiling is the subdivision cap that arm's representation can carry. maxDepth is derived under that ceiling, so a narrow arm is the attribution for a terrain that refines less than its size would suggest. targetPixelError is the authored target (pixels at targetReferenceHeightPx rows); splitThresholdPx is the threshold the kernels applied on the last frame at renderHeightPx rows (null before the first frame), and the diagnosis ends with the same sentence. pageStreams lists each page stream (a paged terrain's height, a planet when planet is true, or a terrain's surface maps when surface is true) with its wanted pages per level and how many of them are resident, fitPasses (the times a planet's request was made one level coarser to fit the slots), fullDetailPages (a planet surface stream: the pages its request wants before that fit), pagesProduced (the pages its loads have made since the stream started, counted when each load ends, so the difference between two calls is the pages filled between them) and pagesWalked (a planet stream: the pages its request walks have visited since its first request; it stands while the cameras, the planet and its place stand); pageVisits is the number of pages the streaming update examined last frame (0 when the camera is still and every page it needs is loaded). pagePools lists each terrain page pool (pool 'height' or 'surface') with its slots, and for the last frame (frame) and summed over the frames since the pool started (total, with frames): wanted (the pages its streams want), held (the wanted pages in its slots), releasing (the pages in its slots that are no longer wanted, in their release hold), placed, released, and wentWithout, the wanted pages with no slot by cause: overAsked (past the pool's slots: the pool degrades by level), notLoaded (not on the CPU yet: its load is in flight, waits for a retry, or its source has no page), loadBudget (not on the CPU and no load could start: the loads in flight are spent), parentNotPlaced (its parent page has no slot yet), uploadBudget (the frame's upload budget is spent) and noFreeSlot (the freed slot waits out the frames in flight). Each wanted page is held or goes without for one cause, so in every frame wanted is held plus the sum of wentWithout. arrival says how long the pool's wanted pages took to get a slot, from the first frame a stream wanted a page that had none to the frame the pool gave it one. It is recorded only after a call with recordArrivals: true (off by default, so a game pays nothing for it; recordArrivals: false stops it; true while it is on changes nothing and the counting goes on, so a fresh window takes false and then true). There is one switch per editor, shared by every client: one client's false ends another client's recording, and the true that follows empties the window for both. While off, arrival holds recording false and a note, and no numbers. While on, recordingSinceFrame is the first frame recorded (null, with a note, in the reply that switched it on: call again); each wanted page with no slot waits from that frame, also one wanted before it, so oldestWaitFrames is a lower bound until those pages arrive or drop, and the window holds the arrivals since the switch only: total (the arrivals since recording started) and, over the latest arrivals the pool keeps (pages, at most 256), the median, 95th percentile and worst in frames (medianFrames, p95Frames, worstFrames) and in milliseconds (medianMs, p95Ms, worstMs), each taken on its own; while the window holds no arrival (pages 0), those six are null, and total, waiting, the oldest wait and droppedWhileWaiting still show. A page wanted while it holds a slot adds no arrival, and a page no longer wanted stops waiting and adds none. Only the pages that got a slot are in those numbers. waiting is how many wanted pages have no slot now, oldestWaitFrames and oldestWaitMs how long the oldest of them has waited so far, and droppedWhileWaiting how many waits since recording started ended with no slot because the page stopped being wanted (the waits of a stream that is removed or restarted end with it and are not counted). A pool reset clears arrival, and each wanted page waits again from the reset. The window keeps its arrivals until newer ones replace them, also on a parked camera: a total that did not change between two calls means that nothing arrived between them. pagedTables is the last completed page table report: each call asks for the next one, so a reply holds a report taken a frame or more before the call, and the first call after a launch lists nothing; on a backend with no GPU timeline the list stays empty. Each entry is a paged terrain at render-graph frame frame, with the version and word count of its page table and pageTableHash, the hash of a whole pack of the table at that frame. pageTableRing holds the page-table ring slot that this frame bound, when it holds that terrain's table: the version and word count it holds and hash, the hash of the words the GPU reads from that slot, copied on the GPU. A slot whose version equals the table's version has hash equal to pageTableHash; a slot that differs holds stale or missing words. Both hashes are the 16 hex digits of a 64-bit integer, most significant first. heightBake lists the last height bake of each tiled terrain: path is 'gpu' or 'cpu'; firstRefusal is the reason the bake stays on the CPU, or null: a reason on the terrain itself (its height texture or base), or a reason on one modifier such as 'spline shape' with the volume entity; modifierRefusal is the first modifier the GPU bake cannot compute, reported also when the terrain itself refuses first; otherModifierRefusals counts the other effects that also keep the bake on the CPU; pageOverlayComposedSamples counts the samples the page overlay composed itself instead of reading them from the baked tiles. atlasPatch lists the newest atlas frame of each tiled terrain: coarsePacks, fullPacks and splatOnlyPacks count its slot packs by kind (a whole slot from a coarse tile's stand-in, a whole slot from a Full tile's own maps, the splat alone); coarseSplatsFromStandIn counts the packs of a coarse tile's splat that took the splat its streaming job had already brought to the tile's size, so the frame did not upsample it; uploadBuffersCreated and bytesStaged count the upload buffers the patch created (slot maps, sculpt edit regions, the edge normal strips of the Full neighbors of a Full pack, and the coarse field) and the bytes copied into them; coarseFieldRebuilds is 1 on a frame that rebuilt the out-of-window coarse field. All are 0 on a parked camera and on a terrain that does not use the atlas. normalRemakes lists the newest streaming update of each tiled terrain after a Height Scale edit: jobsStarted counts the remake jobs it started (each makes one tile's normal, a Coarse tile's stand-in, on the job pool), normalsApplied the remade normals it applied to their tiles (each marked for one whole upload), tilesWaiting the tiles whose normal waits for a remake, tilesScanned the waiting tiles that its scan for jobs to start read (the scan runs only when a waiting tile can be free to start, and in each update while the edit upload of a waiting tile is due; else it reads 0); all are 0 at rest. tilesWaiting also falls with no job started and no normal applied: a waiting tile that the modifier bake, its own load or an edit makes current leaves it, and so does a tile that is unloaded; these counts do not tell a tile made current by the bake from a tile that was dropped. flattenWalls lists for each tiled terrain the flatten volumes whose edge makes a wall steeper than slopeLimitDegrees (65): volume and volumeName, cut (true when it lowers the ground), dropMeters (how far it moves the ground inside its edge), dropMakesWall (false when the drop alone makes no wall over the ramp and the ramp meets ground that rises or falls steeply enough to make it; cut then says whether it lowers the ground at the wall), rampMeters (Falloff plus Falloff Inward), slopeDegrees (the wall across one sample spacing), groundMeters (the world height of the ground before the volume), falloffNeededMeters (a whole Falloff that the measure read with no wall; when falloffClears is false, the widest Falloff that the measure tried, which still leaves it) and text (the Inspector's warning with the fix), the wall that needs the widest Falloff first; it is measured at edit time, so it can lag an edit by a few frames. On a planar terrain under pool pressure, offFrustumKeepStep is how much off-screen detail the pool gives up (0 keeps all of it, 24 keeps none) and pressureStep is how far the pool coarsens the visible detail too (it falls to 0 at rest while the keep step is below 24).\nsettlePhase tells how far a stop has come: 'moving' (the last update moved), 'probing' (the stop tries one keep step lower, which keeps more), 'searching' (a keep step is left to try) or 'settled' (the keep step is final; the tree can still finish its merges); it is null where the keep step does not run: on a planet, or on a planar terrain with the depth-target metric or with demand tuning off.\nkeepFloor is the lowest keep step this stop can still take; it is null while moving or probing, and wherever settlePhase is null.\nmergeCandidates is how many triangles wanted to merge in the last update at rest: the count that shows, before the merges finish, that a keep step does not fit.\ncensus (only with census: true) says where the live triangles are. Each call with census: true returns the census of the newest update that counted one and asks the next update to count again, also at rest, where that update splits and merges nothing. So call twice: the second reply holds a census from after the first call. updateRecord is the updateRecordCount of the counted update (null before the first census); current is false when an update ran after it, so the tree may have changed since. inView and offView count the triangles the camera draw keeps and culls; levels lists both per subdivision level, levels with no triangle left out. offViewByClass puts each culled triangle in one class, the first that holds: mergeWanted (it asks for a merge; at rest, with mergeServed 0, its diamond neighbors refuse every one), behindEye (wholly behind the camera plane), besideFrustum (in front of the camera, outside the widened frustum the split gate tests), acrossEyePlane (its bounds cross the camera plane), inMarginFrustum (inside the widened frustum, outside the drawn view, or past a tiled terrain's edge), behindHorizon (behind a planet's horizon).",
    schema: {
      recordArrivals: z.boolean().optional().describe("Switch the recording of each page pool's arrival on (true) or off (false). Omit to leave it as it is; true while it is on also leaves it (the window keeps counting), so a fresh window takes false and then true. Off by default, so a game pays nothing for it; the numbers count from the first frame after it is switched on."),
      census: z.coerce.boolean().optional().describe("Add the census of the live triangles (default false). Each call runs one full terrain update, also at rest, and one synchronous read of the counters: ask for it on demand; a client that asks every frame keeps the terrain updating every frame."),
    },
  }),

  proxyTool({
    name: "get_ui_profile_history",
    category: "profiling",
    description: "Return the full UpdateProfileFrame ring buffer (last ~120 frames) for each UI window. Lets you pinpoint spike frames without burst-sampling — scan for max totalMs and inspect that frame's full counter set. Requires GE_UI_UPDATE_PROFILE=1 at launch.",
    schema: {
      maxFrames: z.coerce.number().int().optional().describe("Cap the number of most-recent frames returned per window (default 120)"),
    },
  }),

  proxyTool({
    name: "get_cpu_profiler",
    category: "profiling",
    description: "Read the CPU profiler's last completed frame, both views of it. 'tree' is the main-thread call tree (name/depth/totalMs/selfMs/calls/thread per row); 'flat' is the per-scope aggregate for the same frame, each row carrying thread: 'main' | 'off-main' | 'mixed'. Read BOTH: the call tree holds main-thread scopes, plus one row with thread 'worker' under ECS.Systems for each ECS system that ran on a job worker (its time summed over its runs; ECS.Systems' selfMs is its main-thread time outside the main-thread system rows: the scheduler, the deferred commands that apply after each simulation step, the step hooks and the wait for the workers; the worker rows ran beside it, so the child rows can add up to more than ECS.Systems' totalMs). Every other scope that ran on a job worker exists as an 'off-main' row in flat and nowhere else. A scope missing from both really did not run. Values are one real frame, a single sample rather than an average, so read a few times before believing a number. Arming: a call arms the profiler (default enable:true) and enable:false disarms it while still returning the frame it paid for. Disarm before collecting performance numbers, because while armed every scope exit takes the profiler's mutex, off-main ones included; timings taken while it is armed are contaminated, and the first frame after arming is empty because no frame has completed yet.",
    schema: {
      enable: z.coerce.boolean().optional().describe("Arm the profiler (default true), or pass false to disarm it. Either way the response describes the last frame recorded before the call, so a disarming read still returns data. A disarm holds only while the editor's CPU Profiler panel is CLOSED — that panel re-arms the profiler every frame it is visible, and nothing arbitrates between the two; check wasEnabledOnEntry on the next read to see whether the disarm survived."),
      maxRows: z.coerce.number().int().optional().describe("Max rows returned in each of tree/flat (default 64)"),
    },
  }),

  proxyTool({
    name: "get_job_system",
    category: "profiling",
    description: "Read the engine job system right now: computeWorkers and blockingThreads; lanes.normal, lanes.awaited and lanes.background as {queued, running} (jobs waiting in the lane, compute workers running a job of that class); channels[] as {name, queued, running, cap, jobs, queueWaitMs} for every JobChannel (jobs waiting past the cap, jobs holding a slot, cumulative jobs that took a slot, cumulative time jobs waited for one); threads[] with one row per pool thread named as the OS names it ('Job Worker #3', 'Job Blocking #0'), running = 'Normal' | 'Awaited' | 'Background' | the channel's name | null when idle, and runningForMs for Background and channel jobs only (Normal and Awaited jobs carry no start time); tasksExecuted (compute-lane dequeues plus channel jobs run) and census (the cumulative queue-topology counters). Gauges are relaxed reads of a running pool, so fields can describe slightly different moments; counters only grow, so read twice and subtract for a rate. Use it to see which thread holds a long job, whether a lane or a channel is backed up, and how many blocking threads exist.",
    schema: {},
  }),

  proxyTool({
    name: "get_spline_recipes",
    category: "profiling",
    description: "Read how many spline recipes (placements, fences, pavings, extrudes, walls) their controllers observe, counted since the editor started: observed (recipes compared with their inputs because a signal named them or because they waited), audited (recipes and ground authorities compared with no signal, at most one an update), missed (audited recipes that were out of date: an input changed and nothing said so; each is also an error in the log). auditRound is the number of updates in which the audit reaches every recipe of the scene, and settled is true when no recipe waits or builds. Read it twice: in a scene at rest observed stands still and audited rises by one an update, because no signal named the audited recipe first.",
    schema: {},
  }),

  proxyTool({
    name: "get_memory_stats",
    category: "profiling",
    description: "Read the Memory module's stats registry right now: frame (the editor's frame count), entries[] newest first as {name, kind, residency, bytes} where kind is TrackedBytes (bytes its owner reported), Arena, Scratch, FrameMemory, ObjectPool or RangeAllocator (bytes in use plus reservedBytes, highWaterBytes, blocks; an ObjectPool counts slot bytes as of its last block acquisition; a RangeAllocator counts its live ranges' bytes, reservedBytes is the end of its highest range ever handed out and blocks its outstanding ranges); a Scratch entry is one thread's ScratchScope arena and adds threadId (OS id), threadName, outOfOrder (allocations through a scope that was not the innermost, served from the heap) and shrinks (retained blocks released by the hysteresis); a FrameMemory entry is one of a thread's two FrameMemory arenas (one per frame parity) and adds threadId, threadName and shrinks, written at each rewind of that arena (every other frame the thread allocates in). scratch sums the Scratch entries {threads, bytes, reservedBytes, outOfOrder, shrinks}; a thread writes its scratch counts when it acquires a block and at every 64th outermost close, so bytes lags: compare reservedBytes and highWaterBytes across reads. processResidentBytes is the process's resident size now, where the platform reports it. rayScene reports ray-query acceleration-structure, terrain BLAS, GI scene, and L2 radiance-cache stats as {blasPoolBytes, liveBlasCount, tlasBytes, buildScratchBytes, meshGeometryTableBytes, softwareSceneBytes, terrainBlasBytes, terrainBlasCount, terrainStagingBytes, giStaticCount, giMoverCount, giChangeBoxCount, giMaterialAtlasBytes, giLightGridBytes, giRadianceCacheBytes, giRadianceCachePerWorldBytes, giWorldCacheTotalBytes, giWorldCacheBudgetBytes, giCacheEnabled, giCacheTier, giCacheCapacity, giCacheLiveCells, giCachePendingSplits, giCacheSiblingCount, giCacheLoadFactor, giCacheUpdatePeriodFrames} (giRadianceCacheBytes includes the (framesInFlight + 2) x 128 B telemetry readback ring; giCacheTier is \"T3\"/\"T2\"/\"T1\"/\"T0\"/\"Inactive\" and numeric fields read 0 when inactive).",
    schema: {},
  }),

  proxyTool({
    name: "get_ecs_wave_trace",
    category: "profiling",
    description: "Read how the ECS system waves ran, frame by frame, from a ring of the newest 256 SystemManager updates recorded while the trace is armed (pass enabled: true first; arming clears the ring, and so do a change of the execution plan, a change of the system set, and a raised step cap, so framesRecorded starts again at 0). Unlike get_job_system, which polls between frames, it sees every fork after the fact. summary: ecsMs (the ECS part of the frame), framePeriodMs, joinWaitMs (time the main thread waited in wave joins), inlineMs (bodies the main thread ran in single-system and exclusive waves), helpMs (forked bodies the main thread ran while joining, its own wave's jobs), gapsMs (ECS time outside any wave), forkedWaves, forks, joins, and publishes: waveForks (pool tasks the waves' publish loops published, at most one per fork), inSystems (jobs system bodies published on their own thread), duringUpdate (every thread's publishes during the ECS update), perFrame (every thread's publishes from one frame's start to the next) and outsideSystems (perFrame minus the two attributed counts). waves[] per plan wave: systems, forks, makespanMs, gapBeforeMs, joinWaitMs, criticalPathMs (slowest forked body), dispatchMs (fork publish to body start). systems[] per system, slowest first: ms, updates, forked, onWorker, onCaller, publishesPerUpdate; a Debug or DebugFast editor adds stampedChunks (chunk columns the system marked changed in an update, one for each chunk and component) and falseStamps (those of them whose bytes it left equal, so every Changed<T> reader works again for nothing; the editor log names a system that does so for 60 updates in a row; all C# systems report as ManagedSystemBridge), and stampAudit: partial is true when dropped waves or systems (summary.dropped) left a system without a sample, which that frame does not audit, and note says so; in such an editor a system's ms includes one hash of each chunk column it marked. ringBudget is there only when a frame since the ring was last cleared needed more than its 32 MiB budget: bytes, wavesPerFrame and systemsPerFrame (what a frame keeps) and a note; the rest counts in summary.dropped. Distributions are {median, p95, max}: times are in milliseconds, and stampedChunks and falseStamps are chunk-column counts. frames[] describes the newest N frames system by system. On macOS the same waves, joins and bodies are os_signpost intervals (subsystem com.gameengine.ecs, category SystemWaves) for an Instruments recording while armed.",
    schema: {
      enabled: z.boolean().optional().describe("Arm (true, clears the ring) or disarm (false) the trace. Omit to leave it as it is."),
      window: z.coerce.number().int().optional().describe("Summarise the newest N recorded frames (default and maximum 256)"),
      frames: z.coerce.number().int().optional().describe("Also describe the newest N frames one by one (default 0)"),
    },
  }),

  proxyTool({
    name: "get_frame_phases",
    category: "profiling",
    description: "Attribute slow frames after the fact. The editor always records one sample per main-loop frame for the newest 1024 frames: frameMs (Application's frame interval, the value get_render_stats' 250 ms window holds; when the reply's fixedFrameRate is true, Application's delta is the fixed step, so frameMs is measured from Update to Update instead) and the phase timings the frame loop already measures: poll (the gamepad read), input, appUpdate (.preUi, .debugPanels, .uiWindows, .tail), engineUpdate, render (.preloop, .beginFrame, .worldViews, .thumbnails, .uiRecord, .terminalPasses, .rgCompile, .rgExecute, .present; for the window that rendered the Scene View), sleep, unaccounted (frameMs minus the top-level phases: the OS event pump, which runs between frames outside every phase, the CPU profiler's frame close while it is armed, and the loop's bookkeeping), renderServices.sort / .bucketerSchedule / .extraction, renderGraph.compile / .schedule / .generateBarriers / .buildSubmissionPlan / .queueSubmit / .barrierEmit, gpuSync.fenceWait / .acquire / .presentTransitionSubmit / .queuePresent and gpuSync.gpuFramePeriod (GPU timeline spacing, read a frame or more late). renderServices, renderGraph and gpuSync times are measured inside engineUpdate and render, so they repeat time rather than add to it. summary: frameMs and every phase as {median, p95, p99, max} over the window, spanMs; with minFrameMs, framesAtOrAbove and spikeIntervalFrames / spikeIntervalMs (the spacing between slow frames: a steady interval means a periodic trigger). frames[]: each listed frame's frameIndex, frameMs, agoMs, sceneViewRendered, jobsPublished (by every thread during the frame), graphSubmissions, graphRenderPasses, its non-zero phases, and excess: the five phases furthest above their window median, which names where a slow frame's time went. While get_ecs_wave_trace is armed and still holds the frame (its newest 256), a listed frame also carries ecs: {ecsMs, slowestSystems[] {name, ms, onWorker}}. Times are milliseconds.",
    schema: {
      window: z.coerce.number().int().optional().describe("Summarise the newest N frames (default and maximum 1024)"),
      minFrameMs: z.coerce.number().optional().describe("List every frame in the window whose frame time is at or above this, e.g. 10"),
      frames: z.coerce.number().int().optional().describe("Also list the newest N frames whatever their time (default 0)"),
    },
  }),

  proxyTool({
    name: "get_navigation_stats",
    category: "profiling",
    description: "Read NavigationPathfindingSystem's path solve budget. In edit mode the navigation systems do not run: the counters keep the values of the last Play. Every navigation request (an agent with HasDestination and PathDirty or ReplanRequested, whatever set them: orders, the replan timer, the Failed retry, the movement system's corridor checks) joins one queue; each frame solves the oldest maxPathSolvesPerFrame and leaves the rest waiting: a PathDirty request as Pending, a replan timer refresh still walking its current path. frames: Updates run. frame (the newest Update): newRequests (requests that joined the queue), solved, backlog (requests left queued), oldestWaitFrames and oldestWaitSeconds (the oldest request still queued, 0 when none is), longestSolvedWaitFrames and longestSolvedWaitSeconds (the longest wait among the requests solved; a request solved in the frame it joined waited 0), and the newest frame's grid A* solves: gridSolves, expansions (cells the searches closed from the start and from the goal, summed), mostExpansions, slowestSolveMicroseconds and solvesByEnd (reached; refused: the start or goal is off the grid or blocked, no search; otherRegion: the goal is outside the start's region, no search; unreachable: no step joins the start to the goal; the search ran out of cells from the start or from the goal). totals: newRequests, solved, expansions and gridSolvesByEnd since the system was created; read twice and subtract for a rate. worstSolves: the grid solves that closed the most cells, most first, each kept 8 s of system time after its frame: frame, end, expansions, microseconds (the solve's wall time, path smoothing included), start and goal as [x, z] grid cells, agentCellRadius (the footprint radius the search tested, in cells; 0 tests the cell only). solverScratch (the navigation world's grid A* solvers, one per grid path solve it has run at once; 11 bytes per cell, grown to the largest grid the solver solved on and freed entirely, whenever a grid map is removed or replaced, if it holds more than the largest grid map left needs; the next solve regrows it): solvers, solversHoldingScratch, heldBytes (what they hold as of each one's last solve or release), solverHighWaterBytes (the most any one of them has held). surfaces: every NavigationSurface of the scene with entityId, bakeStatus (the line its inspector shows), version (its BakeVersion: the tiles put into its map so far) and tiles: declared (the mesh's tile count), resident (tiles in the map), dirty (waiting to rebake after a terrain edit, a carving obstacle or MarkDirty), baking (rebaking now), stale (loaded from the baked data with changed ground) and built (tiles built since the surface appeared). Refused when no ECS system manager runs or the navigation systems are not scheduled.",
    schema: {},
  }),

  proxyTool({
    name: "find_path",
    category: "scene",
    description:
      "Solve one path across a baked NavigationSurface with the surface's own agent (radius, height), on the editor's main thread between frames. Returns status (Complete: reaches `to`; Partial: ends at the reachable point nearest `to`; Failed: `from` or `to` has no surface polygon near it, or nothing connects them), surfaceEntityId, bakeStatus (the line the surface's inspector shows), pointCount, lengthMeters and the corner points as [x, y, z]. Refused with the reason when the scene has no surface, has several and entityId is missing, or the surface is not baked.",
    schema: {
      from: worldPoint().describe("Start as a world point [x, y, z]"),
      to: worldPoint().describe("End as a world point [x, y, z]"),
      entityId: entityHandle().optional().describe("The NavigationSurface entity; optional when the scene has one"),
    },
  }),

  proxyTool({
    name: "get_navigation_sources",
    category: "scene",
    description:
      "List what a bake of a NavigationSurface reads besides the terrain, gathered on the editor's main thread between frames: every collider and mesh inside the surface's bounds, one entry per entity and kind. Returns surfaceEntityId, count and sources, each with entityId, name (when the entity has one; a mesh a spline recipe makes lists under its recipe's name first, as in \"Harbor Road / Section 0\"), kind (Collider: a box, sphere, capsule or plane collider on a Static body; Mesh: a mesh renderer's model submesh, primitive, or a mesh a spline recipe makes (a road, a wall, a paved area)) and, for a mesh, policy (the NavigationSource policy that admitted it: Auto, or Include for a mesh Auto would leave out); colliders carry no policy. A mesh under NavigationSource Exclude, on itself or inherited from an ancestor, is not listed. Refused with the reason when the scene has no surface, or has several and entityId is missing.",
    schema: {
      entityId: entityHandle().optional().describe("The NavigationSurface entity; optional when the scene has one"),
    },
  }),

  proxyTool({
    name: "get_gpu_profiler",
    category: "profiling",
    description: "Read per-pass CPU/GPU timings from the render graph for the last executed frame, including query resolveStats and any warnings. The response is the last frame only — there is no rolling history here; use get_monitors with a name for a frame-time ring buffer. lastFrame.frame is the number of the frame whose timings the reply holds (the render graph's frame count when that frame was recorded, not the frame that served the request); two replies with the same frame describe one frame, so count distinct values to count frames. It is absent while lastFrame.passes is empty. It is not get_render_stats frameCount; compare frame only with other get_gpu_profiler replies. queue is the queue that ran the pass; a compute pass can run on graphics. Read timingSemantics before interpreting gpuSpanMs: 'pipeline-point' (Vulkan) means the value is the GPU wall time from the pass's first command to its last, which can hold work that another queue runs at the same time; 'encoder-span' (Metal — Apple GPUs sample counters only at command-encoder stage boundaries) means it is the summed busy span of the encoder(s) the pass created, with stage gaps and inter-encoder idle excluded, but still overlapping neighboring passes' spans because the GPU runs encoders concurrently, and still charged in full to every pass that shared an encoder (spanShared true). Under encoder-span the payload deliberately carries no frame GPU total: never sum gpuSpanMs over all passes. Each measurement is counted on exactly one pass (spanCounted true), so to total a group of passes add only those. Use resolveStats.distinctSpanGpuMs (each measurement counted once, still an upper bound) for a ceiling, and get_monitors Time/GPUFramePeriod or get_render_stats gpuSync.frameGpuPeriodMs for the frame's real GPU period. With stats true, each pass row also carries stats: the pass's pipeline-statistics counters (inputAssemblyVertices, inputAssemblyPrimitives, vertexShaderInvocations, clippingInvocations, clippingPrimitives, fragmentShaderInvocations, computeShaderInvocations), counted by the GPU over the pass's own work, to show where a slow pass's work goes (vertex work, fragment work, or primitives lost before rasterization). A row without counters while they are on has statsMissing with the reason (an async compute queue, no result yet); pipelineStatistics.supported false with a reason means the device has no such queries. Counters arrive with the timings a few frames after turning them on. With stats true, a pass row also has scopes: one row per producer that draws inside the pass, named '<pass name>.<scope name>' (for example 'RenderEntities[Scene View#2].Grass'). The scope name is the name the producer registered: Instances for the entity batches, and each feature's own name (Terrain, Grass, Particles). Each scope row has cpuMs, gpuSpanMs and stats or statsMissing. A pass whose scopes do not hold all its work has one more row, '<pass name>.Other', with the rest of the pass's counters; it is there only when the rest is not zero, so the scope rows of a pass always add up to the pass row. A scope row is part of its pass row: the pass row's counters include it and its span is inside the pass span, so never add a scope row to a total. lastFrame.skippedPasses lists the passes that a feature did not record this frame, with a state and no times: 'cached' (the target still holds the content of an earlier frame, for example a settled shadow cascade), 'deferred' (the frame's budget moved the pass to a later frame) or 'missingInput' (an input the pass needs was not there this frame, for example a shadow cascade whose depth target did not import); such a pass cost nothing this frame. A frame with stats on is not a timing frame: each pass records inline, and each pass on the graphics queue and each scope in it has a query around it, so turn stats off before reading times.",
    schema: {
      enabled: z.boolean().optional().describe("Arm or disarm per-pass profiling. Omit to leave it as it is — timings are only produced while it is armed. Disarming also turns stats off."),
      stats: z.boolean().optional().describe("Turn per-pass pipeline-statistics counters on or off. true also arms profiling. Omit to leave them as they are; off by default."),
    },
  }),

  proxyTool({
    name: "toggle_shadow_debug",
    category: "profiling",
    description: "Toggle shadow debug visualization mode: cascade colors (tint fragments by cascade), shadow factor (grayscale shadow), PCSS branch classification (which early-out a PCSS fragment took), normal/contact masks, normal/contact-only lighting, or off. Omit mode to cycle.",
    schema: {
      mode: z.coerce.number().optional().describe("0=off, 1=cascade colors (red/green/blue/yellow tint), 2=shadow factor (grayscale), 3=PCSS branch (green=early-out lit, red=early-out shadowed, blue=full penumbra path), 4=normal shadow mask, 5=contact shadow mask, 6=contact only (lit), 7=normal only (lit)"),
    },
  }),

  proxyTool({
    name: "set_parallax_steps_view",
    category: "profiling",
    description: "Show or hide the Parallax steps view in every Scene View. Each pixel of a height-mapped (parallax) material is drawn in a palette colour for the height-map samples it took, its relief march and its self-shadow together, at the brightness of its lit colour: grey none (both under a pixel on screen), blue 1-4, cyan 5-8, green 9-12, yellow 13-16, orange 17-24, red 25-53 (53 is the most a desktop pixel takes). Other materials render normally. The colours survive exposure; the sky's aerial perspective tints the far distance blue over them and tonemapping shifts them. To read bands exactly, capture the view's scene colour target with capture_resource on a scene without sky and take the palette colour nearest each pixel's r, g, b over their sum. After a toggle each parallax material compiles its view variant, and its surfaces are missing until that compile lands (a few frames).",
    schema: {
      enable: z.boolean().optional().describe("true shows the view, false hides it. Omit to toggle."),
    },
  }),

  proxyTool({
    name: "set_sky_light_variant",
    category: "profiling",
    description: "On a spherical planet, choose how every view draws the sky light: \"automatic\" (the default: a view mixes the planet light into the plain light by a share that rises from 0 at 125 m to 1 at 250 m over the ground under its camera), \"planet\" (every view takes each point's own sun angle and height) or \"plain\" (every view reads the lighting cubes as they baked over the ground under the main camera). For captures and A/B checks: it holds for the open scene, opening a scene returns to automatic, and it is not saved. Replies as get_sky_light_variants.",
    schema: {
      mode: z.enum(["automatic", "planet", "plain"]).describe("automatic, planet or plain"),
    },
  }),

  proxyTool({
    name: "get_sky_light_variants",
    category: "profiling",
    description: "The sky light of each view: mode (automatic, planet or plain, for the open scene), world (sphere, flat or none; only a sphere has the planet light), shareFromMeters and shareToMeters (the heights over the ground where the share of the planet light starts to rise and reaches 1), and views[] with viewId, viewName, variant (the one it draws: planet or plain) and share (the planet light's share of it, 0 to 1), ruleVariant and ruleShare (the height rule's choice at the last decision; the drawn share reaches it at a limited rate, from 0 to 1 in half a second, or at once after a camera cut), heightOverGroundMeters (the camera's height over the ground under it at that choice), groundAltitudeMeters (that ground's height over the planet's radius) and frame (the GPU scene frame of that choice); and cubesBakeAltitudeMeters (the height over the surface the lighting cubes baked at). The rule fields and the height are null where the view has no decision (no sphere, no ground written yet, or no decision yet), the ground where none is written, and a height that is not a number reads null.",
    schema: {},
  }),

  proxyTool({
    name: "toggle_shadow_thumbnails",
    category: "profiling",
    description: "Toggle shadow map cascade thumbnails overlay showing all 4 cascade depth maps as small tiles in the viewport corner.",
    schema: {
      enable: z.coerce.boolean().optional().describe("true to show, false to hide. Omit to toggle."),
    },
  }),
];
