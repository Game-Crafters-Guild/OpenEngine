#pragma once

// CBTLayout.h — authoritative CPU-side memory contract for the concurrent
// binary tree (CBT/LEB) terrain renderer. Every constant, struct size and
// offset declared here is mirrored bit-for-bit in Shaders/cbt_layout.glsl; the
// two files must be edited in lockstep. The static_asserts at the bottom fail
// the build if a struct drifts from its std430 GPU counterpart.
//
// Reference implementation this layout is ported from:
//   github.com/AnisB/large_cbt (Benyoub & Dupuy 2024)

#include "CBTTerrain/HeightChangeCells.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace GameEngine::CBTTerrain
{

// ---------------------------------------------------------------------------
// Pool sizing
// ---------------------------------------------------------------------------
// 128k bisectors == 2^17 physical slots. The pool is indexed by SLOT (physical
// storage index 0..P-1), which is distinct from a bisector's HeapID (its LEB
// subdivision-matrix index). The occupancy bitfield tracks which of the P slots
// are live. P MUST be a power of two and a multiple of 32 (u32 bitfield word).
inline constexpr uint32_t kDefaultBisectorPoolSize = 1024u * 1024u; // 2^20 = 1048576 (1M pool bump)

// Mirror of CBT_POOL_SIZE in cbt_layout.glsl, which hardcodes its own literal. The
// GLSL draw-arg clamp bounds the indirect indexCount at 3*CBT_POOL_SIZE
// (cbt_kernels.comp, kMaxIndexCount) while the identity index buffer is sized
// 3*poolSize on the C++ side (CBTResources rejects any non-default poolSize, so at
// runtime poolSize == kDefaultBisectorPoolSize). If these two pool constants ever
// diverge, the clamp would permit an index fetch past the end of the identity
// buffer -> OOB read. This static_assert keeps the C++ side locked; the GLSL side
// must be kept in sync by hand (there is no compile-time channel from GLSL to C++).
inline constexpr uint32_t kGlslCbtPoolSize = 1048576u;
static_assert(kGlslCbtPoolSize == kDefaultBisectorPoolSize,
              "kDefaultBisectorPoolSize must equal CBT_POOL_SIZE in cbt_layout.glsl — the identity "
              "index buffer (3*poolSize) must cover the shader draw clamp (3*CBT_POOL_SIZE)");

// Unit-square base mesh: two triangles (lower-left + upper-right) that tile the
// [0,1]^2 quad and are twins across their shared hypotenuse (the diagonal from
// (1,0) to (0,1) — each triangle's LONGEST edge, which is the LEB bisection
// edge). The two legs of each triangle are domain boundaries (no neighbor).
// This is the canonical conforming LEB base; C1's 4-slot placeholder ring was
// not a valid conforming triangulation, so the full neighbor fan-out could not
// keep link reciprocity (Validate) green under refinement. baseDepth = log2(2).
inline constexpr uint32_t kRootHalfedgeCount = 2u;
inline constexpr uint32_t kDefaultBaseDepth = 1u; // log2(kRootHalfedgeCount)

// Maximum subdivision the LEB decode is allowed to reach (numSubdiv = depth -
// baseDepth). Kernel_VertexEval walks the HeapID path bits into an integer barycentric
// triple and forms the cube/UV numerator N = bary·rootCorners as an EXACT int64 before a
// single float cast (decode-precision slice 1). Because N is a bit-identical integer from
// both sides of a shared edge, the projection is crack-free by construction to numSubdiv
// ~52 (scale = 2^numSubdiv < 2^63, the int64 walk never overflows). The USEFUL ceiling is
// the fp32 world-corner storage ULP (√3·R·2⁻²³ → degeneracy at ~42, radius-independent);
// 40 leaves ~2× anti-degeneracy margin and lifts the min planet facet edge from ~7 m to
// ~9 mm at R=20 km. The prior cap was 23 — the point below which every bary < 2^24 keeps
// the float sum exact WITHOUT int64; int64 both raises that ceiling and clears the int32
// walk-overflow wall at numSubdiv 31 (the shipped `int scale = 1<<numSubdiv` wrapped).
// Requires shaderInt64, already mandatory for the u64 HeapID: a device without it disables
// CBT terrain wholesale (CBTRenderFeature), so there is no reduced-precision planet path to
// fall back to. Mirrored in cbt_layout.glsl as CBT_MAX_NUM_SUBDIV and locked to it by the
// CBTLayout.GlslMaxDecodeSubdivMatchesCpp test (no compile-time channel from GLSL to C++).
// This is the fp32 WORLD-store cap. The sphere's (sector, local) store on the wide arm has its
// own cap, DeepDecode::kDeepDecodeSubdiv (50). Do not lift THIS constant without a store that
// carries the depth (the store error is ~0.25 m at Earth and crosses 25% of the facet at ~46).
inline constexpr uint32_t kMaxDecodeSubdiv = 40u;

// The cap on the NARROW-HEAP arm (GE_CBT_HEAP32 — targets with no 64-bit integers at all;
// WGSL/WebGPU is the one that forced it). There the heap ID is a u32, so the absolute
// ceiling is depth = baseDepth + numSubdiv <= 31, and the deepest base mesh is the
// cube-sphere's kSphereBaseDepth (5); the barycentric walk's scale = 1 << numSubdiv must
// also stay inside a signed 32-bit integer. 25 clears both with margin. Mirrored in
// cbt_layout.glsl as CBT_MAX_NUM_SUBDIV_EFFECTIVE and locked by the same
// CBTLayout.GlslMaxDecodeSubdivMatchesCpp test as the wide cap. Costs planet detail, not
// planar detail: a planar terrain refines to its heightfield sample spacing, which lands
// well under this, while an Earth-scale sphere's facet floor rises from ~0.25 m to metres.
inline constexpr uint32_t kHeap32DecodeSubdiv = 25u;

// One workgroup width for every per-bisector kernel. Singleton kernels (Reset,
// PrepareIndirect, ReduceSecondPass) dispatch (1,1,1) and guard on the global
// invocation id so only the threads with work execute.
inline constexpr uint32_t kComputeWorkgroupSize = 64u;

// ---------------------------------------------------------------------------
// Sentinels / enums (from reference bisector.hlsl)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kInvalidPointer = 0xFFFFFFFFu;
inline constexpr uint64_t kFreeSlotHeapID = 0u; // HeapID 0 == free slot (port-notes §10 Q6)

// Classify focus sentinel: FocusRoot == kFocusRootAll drives a uniform target
// depth over the whole tree (see CBTPushConstants::FocusRoot).
inline constexpr uint32_t kFocusRootAll = 0xFFFFFFFFu;

// Subdivision-pattern bitmask (BisectorData.SubdivisionPattern). 3 refinement
// bits: CENTER(0x1) | RIGHT(0x2) | LEFT(0x4). Compositions are DOUBLE/TRIPLE.
inline constexpr uint32_t kNoSplit = 0x0u;
inline constexpr uint32_t kCenterSplit = 0x1u;
inline constexpr uint32_t kRightSplit = 0x2u;
inline constexpr uint32_t kRightDoubleSplit = 0x3u; // CENTER | RIGHT
inline constexpr uint32_t kLeftSplit = 0x4u;
inline constexpr uint32_t kLeftDoubleSplit = 0x5u; // CENTER | LEFT
inline constexpr uint32_t kTripleSplit = 0x7u;      // CENTER | RIGHT | LEFT

// Bisector classification state (BisectorData.BisectorState). These are ENUM
// values, NOT bitfield positions — never OR them together (port-notes §5).
inline constexpr uint32_t kStateUnchanged = 0u;
inline constexpr uint32_t kStateBisect = 1u;
inline constexpr uint32_t kStateSimplify = 2u;
inline constexpr uint32_t kStateMerged = 3u;

// Draw-stream binning flags (BisectorData.Flags). kFlagVisible is cull view 0, the view that claims the
// update; cull view k > 0 has bit kFlagCullView1 << (k - 1). Mirrors CBT_FLAG_* in cbt_layout.glsl.
inline constexpr uint32_t kFlagVisible = 0x1u;
inline constexpr uint32_t kFlagModified = 0x2u;
inline constexpr uint32_t kFlagCullView1 = 0x4u;

// The views one Classify culls the tree for: the claiming view and up to three more (a planar mirror, a
// second pipeline view). Each view draws its own stream. A drawing view not in the table draws the ALL stream.
// kCBTMaxExtraCullViews mirrors CBT_MAX_EXTRA_CULL_VIEWS in cbt_layout.glsl.
inline constexpr uint32_t kCBTMaxCullViews = 4u;
inline constexpr uint32_t kCBTMaxExtraCullViews = kCBTMaxCullViews - 1u;

// Classify metric selector (CBTPushConstants::ClassifyMode). DepthTarget is the
// deterministic C2/C3 depth-band metric (no camera) kept for the unit tests and
// bring-up; ScreenSpace is the C4 production metric (projected edge length vs a
// target pixel error). Mirrors CBT_CLASSIFY_* in cbt_layout.glsl. Plan §8 C4.
inline constexpr uint32_t kClassifyDepthTarget = 0u;
inline constexpr uint32_t kClassifyScreenSpace = 1u;

// Domain selector (CBTPushConstants::DomainMode). Planar is the pre-C7 unit-square +
// heightmap terrain; Spherical is the C7 cube-sphere (6 faces x 4 pie-slice roots).
// Mirrors CBT_DOMAIN_* in cbt_domain.glsl. Plan §8 C7.
inline constexpr uint32_t kDomainPlanar = 0u;
inline constexpr uint32_t kDomainSpherical = 1u;

// Per-frame params UBO ring depth. Sized to Rendering::IDevice::kMaxSupportedFramesInFlight,
// the backend-independent upper bound on frames in flight, so the ring is valid for the
// deepest-pacing backend. On a backend that paces fewer frames than that (Vulkan: 3) the
// surplus element is the write-after-fence margin stated at CBTFrameRingSlot. Mirrors
// CBT_FRAME_RING in cbt_layout.glsl.
inline constexpr uint32_t kCBTFrameParamsRing = 4u;

// The ring depth of the three heightmap TEXTURE bindings (15/18/19), which is not always
// the params ring depth. A descriptor array needs a backend that has them: WebGPU exposes
// no binding arrays, so there the bindings are single and the CPU rewrites element 0 every
// frame. That is safe precisely where the array is impossible — a bind group is rebuilt
// on every descriptor write, so no in-flight frame is left reading the element being
// rewritten, which is the whole reason the ring exists elsewhere. Mirrors
// CBT_TEX_RING_DECL / CBT_RING in cbt_layout.glsl.
inline constexpr uint32_t kCBTTextureRingMax = kCBTFrameParamsRing;
// The narrow-heap arm (CBT_DECODE_INT32 in cbt_layout.glsl) declares each texture as
// one element; the wide arm declares the ring. CBTResources sizes its bound-texture
// bookkeeping to the maximum and walks only the elements the loaded kernels declare.
constexpr uint32_t CBTTextureRingFor(bool narrowHeap)
{
    return narrowHeap ? 1u : kCBTFrameParamsRing;
}

// The device runs the narrow-heap arm when it compiles WGSL (per-kernel programs) or has no
// 64-bit shader integers. CBTKernelSet::Initialize loads that arm; the height pages read it to
// stream nothing on an arm that binds no page table.
constexpr bool CBTDeviceRunsNarrowArm(bool wgslSource, bool supportsShaderInt64)
{
    return wgslSource || !supportsShaderInt64;
}

// The ring element frame `frameCounter` reads and writes — the single CPU-side reduction;
// the GPU mirrors it as `pc.frameIndex % CBT_FRAME_RING` on the value CBTInstance pushes
// (locked by CBTLayout.GlslFrameRingMirrorsCpp), so both sides land on the same element.
//
// `frameCounter` is an UNWRAPPED, monotonically increasing frame number — see
// CBTResources::AdvanceFrameCounter, which derives it from Rendering::DeviceFrameCounter.
// It is NEVER IDevice::GetFrameIndex(): that reports a slot in [0, framesInFlight), a
// domain too narrow to address this ring's last element, which would collapse the
// effective rotation onto the device's pacing and spend the margin below.
//
// ORDERING. The CPU write to an element happens during graph record, after the device's
// BeginFrame has waited the fence for frame F-framesInFlight. Rotating one element per
// frame over R elements, the write at frame F is the next touch of an element last used at
// F-R, so the margin over the fenced frame is R - framesInFlight:
//   R == framesInFlight (what reducing the device's wrapped index gives): margin ZERO. The
//     write lands on the element the JUST-retired frame used. Correct only while the
//     fence-before-write ordering is exact and no consumer reads an earlier frame's element
//     — CBT's kernels read only pc.frameIndex's own element today, so this held, which is
//     why restoring the rotation is hardening and not a bug fix.
//   R == framesInFlight + 1 (this ring on Vulkan): the element's last reader retired a full
//     frame before the write, so a consumer that reads the previous frame's element, or a
//     write that escapes the fence, still has a frame of headroom.
inline constexpr uint32_t CBTFrameRingSlot(uint32_t frameCounter)
{
    return frameCounter % kCBTFrameParamsRing;
}

// A power-of-two ring divides 2^32 evenly, so the counter's own wrap keeps the rotation
// seamless rather than replaying an element early.
static_assert((kCBTFrameParamsRing & (kCBTFrameParamsRing - 1u)) == 0u,
              "kCBTFrameParamsRing must be a power of two for CBTFrameRingSlot to survive "
              "the frame counter's 2^32 wrap");

// ---------------------------------------------------------------------------
// SoA GPU structs (std430)
// ---------------------------------------------------------------------------
// Neighbors are stored as uvec4 rather than uvec3 because std430 pads a uvec3
// to 16 bytes anyway — declaring the padding explicitly keeps host/GPU stride
// in agreement (port-notes §9). Order is (neighbor0, neighbor1, twin, unused)
// with twin == .z, matching the reference exactly (port-notes §10 Q2).
struct CBTNeighbors
{
    uint32_t Neighbor0 = kInvalidPointer;
    uint32_t Neighbor1 = kInvalidPointer;
    uint32_t Twin = kInvalidPointer;
    uint32_t Unused = 0u;
};

// Per-bisector scalar payload. Field order is hot-fields-front (pattern/state/
// flags grouped) rather than the reference's (pattern, indices[3], ...) so
// Classify touches one cache line; functionally equivalent because the SSBO is
// RW-shared across all kernels (port-notes §10 Q12). 8 x u32 = 32 bytes.
struct CBTBisectorData
{
    uint32_t SubdivisionPattern = kNoSplit;
    uint32_t BisectorState = kStateUnchanged;
    uint32_t Flags = 0u;
    uint32_t ProblematicNeighbor = kInvalidPointer;
    uint32_t PropagationID = kInvalidPointer;
    uint32_t Indices[3] = {kInvalidPointer, kInvalidPointer, kInvalidPointer};
};

// Per-bisector triangle corners, written by the vertex-eval kernel and read by
// Classify (screen-space metric) and the graphics vertex modifier. C4: each corner
// carries the evaluated position (xyz, height sampled from the terrain heightmap
// baked into y) + uv.x in .w; Meta holds the three uv.y + the terrain normalmap
// bindless index (the graphics surface samples that normalmap per-pixel for a
// smooth normal, matching CDLOD).
//
// Earth-scale (sector, local) storage (decode-precision arc S2a): fp32
// WORLD corners quantize on a ~0.5 m grid at Earth magnitude AT STORE TIME, before
// any camera-relative consumption can help — the measured wall the S1 probes
// pinned. The cure appends a per-corner integer SECTOR anchor on the engine's
// 1024 m world-sector grid (the same representation instanced meshes use —
// camera_relative.glsl GE_ClipFromSectorLocal):
//   DeepTag[0] == 0 (a planar slot whose corners keep the world store, every slot on the narrow arm):
//     Corner*.xyz is the fp32 WORLD position; the sector tail is written zero and never read.
//   DeepTag[0] == 1 (the sphere on the wide arm, and a planar slot on the wide arm with a corner
//     that does not keep the world store, its height in sector 0): Corner*.xyz is the fp32
//     SECTOR-LOCAL offset (|component| <= 512 + relief spill, ULP ~6e-5 m at any
//     radius) and Sector<k> packs corner k's ivec3 sector as 3 x 16-bit
//     two's-complement lanes (range +/-32767 sectors ~ +/-3.36e7 m — 5x Earth
//     radius; locked by CBTLayoutTests.DeepSectorPackingContract). Readers
//     reconstruct rel = float(sector - originSector) * 1024 + local (exact
//     integer delta — the GE_ClipFromSectorLocal math verbatim).
// Corner*.w / Meta keep their meaning in BOTH modes (uv + normalmap index), so
// every UV consumer is mode-blind. 4 x vec4 + 4 x uvec2 = 96 bytes std430 in both
// modes: every kernel compiles the struct, so one stride serves every domain and arm.
struct CBTVertexData
{
    float Corner0[4] = {0.0f, 0.0f, 0.0f, 0.0f}; // xyz = world position (m) or sector-local offset (DeepTag), w = uv.x
    float Corner1[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float Corner2[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float Meta[4] = {0.0f, 0.0f, 0.0f, 0.0f};    // (uv0.y, uv1.y, uv2.y, normalmapBindlessIndex)
    uint32_t Sector0[2] = {0u, 0u}; // corner 0 sector: x = (sx & 0xFFFF) | (sy << 16), y = (sz & 0xFFFF)
    uint32_t Sector1[2] = {0u, 0u};
    uint32_t Sector2[2] = {0u, 0u};
    uint32_t DeepTag[2] = {0u, 0u}; // x: 0 = world corners, 1 = (sector, local); y reserved 0
};

// Pack one signed sector component into a 16-bit two's-complement lane / recover it.
// CPU twin of CBT_PackCornerSector / CBT_UnpackCornerSector in cbt_layout.glsl (the
// GPU packers are the authority; these exist for the readback tests + physics mirror).
inline uint32_t PackSectorPair(int32_t lo, int32_t hi)
{
    return (static_cast<uint32_t>(lo) & 0xFFFFu) | (static_cast<uint32_t>(hi) << 16);
}
inline int32_t UnpackSectorLo(uint32_t v) { return static_cast<int32_t>(v << 16) >> 16; }
inline int32_t UnpackSectorHi(uint32_t v) { return static_cast<int32_t>(v) >> 16; }

inline constexpr uint32_t kCubeFaceCount6 = 6u; // 6 cube faces (matches CBTSphereRoots kCubeFaceCount)

// A surface extent past every terrain uv (planar and face-local uv lie in [0, 1]): nothing is clipped.
inline constexpr float kCBTSurfaceUnclipped = 2.0f;

// Per-frame camera and terrain params of Classify and VertexEval, the std140 mirror of CBTFrameParams in
// cbt_layout.glsl: the 304 B frame, then the CBTFrameSlot siblings (face dirty rects, surface extent, cull views,
// planet center). Ring-buffered on the GPU; all floats, column-major matrix.
struct CBTFrameParams
{
    // Rebased (render-origin-relative) world -> clip (reverse-Z LH). Classify's frustum
    // + screen-space metric subtract RenderOriginSector from each world corner and project
    // the small camera-relative result through this, so the big·big cancellation that
    // swims a planetary surface never happens (Earth-scale slice 1b). Equals the full-world
    // viewProj when the render origin is inactive (sector 0) — the dark-ship path. Filled
    // from CameraData::viewProjRel, the SAME source the CameraUBO draw path reads, so
    // terrain and meshes agree on where the camera is (cross-pass agreement).
    float ViewProjRel[16] = {};
    float CameraPos[4] = {}; // xyz = camera world position, fp32, not rebased: the horizon cull subtracts PlanetCenter
    float Screen[4] = {};    // x=width px, y=height px, z=split threshold px, w=merge threshold px
    float TerrainSize[4] = {}; // x=sizeX, y=sizeZ, z=heightScale, w=originY
    float TerrainOrigin[4] = {}; // x=originX, y=originZ, z=maxDepth (float), w=normalmap bindless index
    float PlanetParams[4] = {};  // C7 spherical: x=radius, y=reliefAmplitude, z=reliefFrequency, w=unused
    // Phase E resident-window atlas geometry (design §3). AtlasParams1.z picks the planar
    // height source CBT_SampleHeight reads: 0 the single unified height texture (binding 15);
    // 1 the atlas, terrain UV -> tile -> slot through the indirection SSBO (binding 17) +
    // atlas height texture (binding 18) via cbt_atlas.glsl; 2 the paged resolve, the page
    // table (binding 22) + page cache (binding 23) via cbt_page.glsl. Integer geometry rides
    // as float (all < 2^23 -> exact).
    float AtlasParams0[4] = {}; // x=AtlasDim, y=SlotStride, z=SlotsPerRow, w=TileRes
    float AtlasParams1[4] = {}; // x=TilesPerAxisX, y=TilesPerAxisZ, z=height source (0 unified, 1 atlas, 2 paged), w=coarseDim (coarse field texels/axis)
    // Earth-scale render origin (slice 1b). xyz = the render origin sector (as float; the
    // camera's nearest kWorldSectorSize cell, exact integer < 2^23), w = sector size (m,
    // informational — the shader uses the fixed CBT_SECTOR_SIZE constant, never .w, so a
    // pass that leaves this zero collapses cleanly to the world path). Classify reconstructs
    // originWorld = xyz * CBT_SECTOR_SIZE (== camera_relative.glsl GE_RenderOriginWorld) and
    // subtracts it from each world corner before the rebased projection. Zero => inactive =>
    // the subtraction is an IEEE-exact no-op and every metric is byte-identical to today.
    float RenderOriginSector[4] = {};
    // View-prioritised split metric. Redistributes the fixed bisector
    // pool toward the camera when the pool is contended: near-camera bisectors keep the base
    // pixel-error threshold (fine) while the far field's threshold is scaled up (coarse), so a
    // saturated frame spends its budget where the camera is looking instead of uniformly across
    // the visible hemisphere. Classify shapes only the split/merge DEMAND (the Split kernel's
    // conformity propagation is untouched — forced splits still happen), so the CBT stays a
    // conforming triangulation. x = enabled (0/1; only tests ask for 0, which leaves
    // the thresholds unscaled); y = near radius (m, full detail inside); z = far radius
    // (m, max coarsening reached by here); w = max coarsen factor (the far-field threshold
    // multiplier, <= 1 => no coarsening). Gated in-shader by pool occupancy so an UNSATURATED
    // frame classifies as if x were 0 (the neutrality oracle).
    float NearBias[4] = {};
    // Walking-headroom demand shaping (walking-headroom slice — mirror cbt_layout.glsl demandTuning).
    // Consumed by Kernel_Classify only; every field 0 => byte-identical to the pre-slice metric.
    // x = near-field world facet target (m): the finest split edge of a facet at or behind the eye plane;
    //     such a facet also stops at the density the screen would give it in front, so only the facets
    //     near the eye reach it. 0 = off (force-split to the decode cap).
    // y = off-frustum keep-depth occupancy ceiling [0,1]: an off-frustum bisector keeps its depth while
    //     occupancy is below this (no yaw re-refine churn) and coarsens to base only under pool pressure.
    //     0 = off (always coarsen-to-base, the pre-slice frustum gate).
    // z = flat-disc edge-rescue projected-edge threshold (px): a near facet the AREA metric under-refines
    //     (grazing/flattened, projected area collapsed) still splits while its projected LEB edge exceeds
    //     this, and a rescued parent's children hold their merge while the parent's projected split edge
    //     still exceeds it (the rescue's merge counterpart: a diamond never both re-rescues and merges).
    //     Self-limiting. 0 = off.
    // w = edge-rescue occupancy ceiling [0,1]: the rescue and its merge hold fire only while occupancy is
    //     below this. 0 = off.
    float DemandTuning[4] = {};
    // Screen-area priority ordering (round-8c look-back — mirror cbt_layout.glsl priorityParams).
    // Orders the fixed pool's split budget by ON-SCREEN facet area under saturation so the largest
    // (most jarring) facets refine FIRST — the fix for "look away, look back, the plateau rebuilds
    // slowly with artifacts" (tiny far facets were winning slots as often as the huge near blob).
    // Kernel_Classify raises a projected-area floor on split demand as live occupancy climbs a wide
    // contention ramp (the same low-gain, no-oscillation shaping the near-bias uses), so an
    // unsaturated pool imposes no floor. Spherical-domain only. x=0 => byte-identical to the metric.
    //   x = enabled (0/1; only tests ask for 0).
    //   y = contention ramp start occupancy [0,1] (below it the floor is 0 — neutrality).
    //   z = max area floor (px^2) reached at full saturation (bounds how aggressively small facets are
    //       shed; the ramp scales the floor from 0 to this over [y, ~1.0]).
    //   w = keep-large off-frustum band (NDC): a large just-off-frustum facet (recently in view — the
    //       plateau you glanced away from) retains its depth even under saturation while it sits within
    //       this NDC annulus of the frustum edge, so a quick glance away does not demote it. Bounded by
    //       the annulus width AND the rising area floor (deep-off-frustum / small facets still coarsen).
    //       0 = off (the pre-slice frustum gate, coarsen-under-pressure).
    float PriorityParams[4] = {};
    // Water plane (mirror cbt_layout.glsl waterPlane), planar: x = the water's lowest surface (world Y); y = the faint
    // eye-depth path (m) under x, 0 for opaque water; z > 1 = the coarsen factor of seabed past it (CBT_WaterCoarsensBox);
    // w = the content-aware split threshold (px), 0 = off. Every field 0 => byte-identical to the metric.
    float WaterPlane[4] = {};
    // The paged height resolve (mirror cbt_layout.glsl pageParams): x = the first word of this
    // frame's page-table ring slot (kCBTPageRingBaseLane, wide arm; written by
    // CBTResources::UploadFrameParams, not by the caller); yzw = 0.
    uint32_t PageParams[4] = {};
    // The draw's prefiltered height chain, as Classify's frustum cull needs it (planar, wide arm).
    // x = the level scale t / (f x s0) of the draw's level rule lambda = log2(distance x scale)
    // (TerrainECS PageLevelRule: t the split threshold px, f the focal length px, s0 the level-0
    // texel m); 0 = the draw keeps the cached corners and the cull tests them alone. y = the chain's
    // top level (an integer as float). zw = 0.
    Mathematics::Vector4 HeightChain;
    // The exact planar terrain corner (mirror cbt_layout.glsl terrainCornerResidual): x, y = the exact corner less
    // TerrainOrigin x, y (m), rounded once; zw = 0. Zero when the 32-bit corner is the exact corner.
    Mathematics::Vector4 TerrainCornerResidual;
    // The sphere's dirty rect of each cube face in face-local UV: (minU, minV, maxU, maxV), empty
    // when maxU <= minU. Classify reclassifies the bisectors of every face with a rect. A sibling of
    // the frame struct on the GLSL side (CBTFrameSlot): CBT_Frame() copies the params by value per
    // thread, so the rects stay out of that copy. Written by RecordUpdate.
    Mathematics::Vector4 SphereDirty[kCubeFaceCount6];
    // xy = the terrain's authored size in terrain uv; zw = 0. Planar Classify drops a triangle wholly
    // past it from the VISIBLE stream. kCBTSurfaceUnclipped keeps every triangle. A CBTFrameSlot sibling.
    Mathematics::Vector4 SurfaceExtent{kCBTSurfaceUnclipped, kCBTSurfaceUnclipped, 0.0f, 0.0f};
    // Cull views 1 to CullViewInfo[0] (CBTFrameSlot siblings). Each matrix takes a point relative to this
    // frame's render origin (RenderOriginSector), as ViewProjRel does. Each eye is the view's world eye, fp32,
    // for that view's horizon cull, which subtracts PlanetCenter. The kernels read no entry past CullViewInfo[0].
    Mathematics::Matrix4x4 CullViewProjRel[kCBTMaxExtraCullViews]; // no {}: GCC 16 crashes on CBTFrameParams{}
    Mathematics::Vector4 CullViewEye[kCBTMaxExtraCullViews];         // no {}: GCC 16 crashes on CBTFrameParams{}
    uint32_t CullViewInfo[4] = {}; // x = extra cull views (0 to kCBTMaxExtraCullViews); yzw = 0
    // The planet's center in world meters (CBTFrameSlot siblings, set by SetPlanetCenter): PlanetCenter.xyz is the
    // center rounded to fp32, PlanetCenterResidual.xyz the rest, w = 0. The wide arm adds both in df64; the narrow
    // arm and the horizon cull read PlanetCenter.
    Mathematics::Vector4 PlanetCenter;
    Mathematics::Vector4 PlanetCenterResidual;
    // The ocean's seabed cover of cull view 0 and views 1 to 3 (Ocean::OceanSeabedCover): xyz = the view's unit axis,
    // w = the hidden eye-depth path (m) under WaterPlane x, 0 hides nothing; and each view's refraction reach. Classify
    // drops a planar leaf from a view's stream by OceanSeabedCoverHidesBox; the faint coarsen takes view 0's axis.
    Mathematics::Vector4 SeabedCover[kCBTMaxCullViews]; // no {}: GCC 16 crashes on CBTFrameParams{}
    Mathematics::Vector4 SeabedRefractionReach;
    // The water plane's shore, planar Classify only (mirror cbt_layout.glsl waterShore): x = the full-detail depth (m)
    // under WaterPlane x, y = view 0's refraction reach, z = view 0's steepest ray drop (both m a meter of eye depth),
    // w = the depth (m) under WaterPlane x past which every ray shows the seabed coarse.
    Mathematics::Vector4 WaterShore;
    // The steepest ray drop of each cull view's seabed cover (Ocean::OceanSeabedCover SteepestRayDrop): the most that
    // a ray of the view drops (m) a meter of eye depth, 0 = no bound (mirror cbt_layout.glsl seabedRayDrop).
    Mathematics::Vector4 SeabedRayDrop;
};
static_assert(kCBTMaxCullViews == 4u, "SeabedRefractionReach holds one reach a cull view in a vec4");

// The near band (mirror CBT_PLANAR_NEAR_BAND): a planar corner inside it keeps the 32-bit world store, within 0.5 mm
// of the 32-bit corner plus its offset, when its terrain lies inside the band or has a corner residual of zero.
inline constexpr float kCBTPlanarNearBandMeters = static_cast<float>(Mathematics::kNearOriginFrameMeters);

// The shore depth (WaterShore x) under a seabed cover's floor or an authored sea level: a rise that breaks the surface
// inside one coarse facet stays sampled. A coarse facet of about 7 m (8 x TPE 8 at 100 m, 1080p) on a seabed that
// slopes 15 degrees or less varies about 1.9 m.
inline constexpr float kCBTWaterShoreSlackM = 2.0f;

/// Sets the corner of a planar terrain (lattice sample (0, 0)) in `params`: TerrainOrigin x, y to the 32-bit corner
/// (cornerX, cornerZ), and TerrainCornerResidual x, y to the exact corner (exactX, exactZ) less it, rounded once.
/// All values in world meters.
inline void SetPlanarTerrainCorner(CBTFrameParams& params, double exactX, double exactZ, float cornerX, float cornerZ)
{
    params.TerrainOrigin[0] = cornerX;
    params.TerrainOrigin[1] = cornerZ;
    params.TerrainCornerResidual = Mathematics::Vector4(static_cast<float>(exactX - static_cast<double>(cornerX)),
                                                        static_cast<float>(exactZ - static_cast<double>(cornerZ)), 0.0f,
                                                        0.0f);
}

/// The largest residual (m) that TerrainECS::TerrainCorner leaves on an axis of 32-bit corner `corner` and lattice
/// size `size`: one 32-bit step at the larger of |corner| and |corner + size|. The 32-bit corner rounds the center,
/// which lies between the two, then the subtraction: half a step each.
inline float PlanarCornerResidualBound(float corner, float size)
{
    const float reach = std::max(std::abs(corner), std::abs(corner + size));
    return std::nextafter(reach, std::numeric_limits<float>::infinity()) - reach;
}

/// The world position of the corner of a planar terrain (lattice sample (0, 0)) at its base height: the corner of the
/// classify box (cbt_kernels.comp CBT_PlanarTerrainCornerRel). A terrain whose lattice lies inside the near band
/// keeps its 32-bit corner TerrainOrigin; another takes TerrainOrigin plus TerrainCornerResidual.
inline Mathematics::WorldPosition PlanarTerrainCorner(const CBTFrameParams& params)
{
    bool nearBand = true;
    for (uint32_t axis = 0; axis < 2u; ++axis)
    {
        const float farEdge = params.TerrainOrigin[axis] + params.TerrainSize[axis];
        nearBand = nearBand && std::abs(params.TerrainOrigin[axis]) < kCBTPlanarNearBandMeters &&
                   std::abs(farEdge) < kCBTPlanarNearBandMeters;
    }
    const double residualX = nearBand ? 0.0 : static_cast<double>(params.TerrainCornerResidual.x);
    const double residualZ = nearBand ? 0.0 : static_cast<double>(params.TerrainCornerResidual.y);
    return Mathematics::WorldPosition{static_cast<double>(params.TerrainOrigin[0]) + residualX,
                                      static_cast<double>(params.TerrainSize[3]),
                                      static_cast<double>(params.TerrainOrigin[1]) + residualZ};
}

/// Sets the center of a planet in `params`: PlanetCenter xyz to `center` rounded to fp32, and PlanetCenterResidual
/// xyz to `center` less it, rounded once. World meters. A center of 0 writes two zero vectors.
inline void SetPlanetCenter(CBTFrameParams& params, const Mathematics::WorldPosition& center)
{
    const Mathematics::Vector3 high = center - Mathematics::WorldPosition{};
    const Mathematics::Vector3 low = center - Mathematics::WorldPosition::FromVector3(high);
    params.PlanetCenter = Mathematics::Vector4(high.x, high.y, high.z, 0.0f);
    params.PlanetCenterResidual = Mathematics::Vector4(low.x, low.y, low.z, 0.0f);
}

// ---------------------------------------------------------------------------
// Work-queue SSBO (single buffer, positional offset constants)
// ---------------------------------------------------------------------------
// Collapses the reference's _MemoryBuffer / _ClassificationBuffer /
// _AllocateBuffer / _PropagateBuffer / _SimplificationBuffer into one SSBO of
// signed int (port-notes §9: overflow of the memory budget is detected via a
// `< 0` test, so the element type is signed). Counters live in the first
// kWQCounterSlots elements; each work queue that follows holds up to P entries.
inline constexpr uint32_t kWQAllocCursor = 0u;              // MemoryBuffer[0]: bump alloc cursor
inline constexpr uint32_t kWQFreeCount = 1u;                // MemoryBuffer[1]: free-slot budget (signed)
inline constexpr uint32_t kWQSplitCounter = 2u;            // split candidates enqueued by Classify
inline constexpr uint32_t kWQSimplifyClassCounter = 3u;    // simplify candidates enqueued by Classify
inline constexpr uint32_t kWQAllocateCounter = 4u;         // allocations enqueued by Split
inline constexpr uint32_t kWQPropagateBisectCounter = 5u;  // bisect-propagate work enqueued by Bisect
inline constexpr uint32_t kWQPropagateSimplifyCounter = 6u; // simplify-propagate work enqueued by Simplify
inline constexpr uint32_t kWQSimplifyCounter = 7u;         // dense simplify queue built by PrepareSimplify
// Telemetry: the splits that took more slots than the free count held. Split admission keeps it at 0.
inline constexpr uint32_t kWQOverflowCounter = 8u;
// Per-pattern fan-out telemetry (which double/triple variants the frame exercised).
inline constexpr uint32_t kWQRightDoubleCounter = 9u;      // RIGHT_DOUBLE allocations
inline constexpr uint32_t kWQLeftDoubleCounter = 10u;      // LEFT_DOUBLE allocations
inline constexpr uint32_t kWQTripleCounter = 11u;          // TRIPLE allocations
// Incremental vertices VertexEval evaluated this frame (only when GateVertexEval is on) —
// the perf oracle asserts a quiescent frame evaluates ~0, not the whole live pool (plan §planet-shading).
inline constexpr uint32_t kWQVertexEvalCounter = 12u;
// Since-init telemetry (Reset does NOT clear it, same as the overflow/fan-out slots): the
// GPU-side dispatch-arg writers (Kernel_Reset, Kernel_PrepareIndirect) count here when a
// GPU-written element count exceeded the pool size and the dispatch width was clamped to
// ceil(pool / kComputeWorkgroupSize). No healthy frame can exceed that bound (every work
// queue holds at most pool entries and the sum-tree root is at most pool), so a non-zero
// value means a corrupted count was caught before it became an unbounded indirect dispatch
// (a multi-second GPU packet — the TDR / device-loss class). Read via ReadWorkQueueCounter.
inline constexpr uint32_t kWQDispatchClampCounter = 13u;
// Planar pool-pressure scale: current threshold-scale step (cbt_layout.glsl CBT_WQ_PRESSURE_STEP);
// scale = 2^(step / kPressureStepsPerOctave).
inline constexpr uint32_t kWQPressureStep = 14u;
inline constexpr uint32_t kPressureStepsPerOctave = 16u;
// Planar off-frustum keep step (cbt_layout.glsl CBT_WQ_OFF_FRUSTUM_KEEP_STEP): how far Kernel_Reset
// has collapsed the off-frustum keep band, 0 to kOffFrustumKeepSteps (CBTDemandTuning.h).
inline constexpr uint32_t kWQOffFrustumKeepStep = 15u;
// The live count the planar classify reads its occupancy from at rest (cbt_layout.glsl CBT_WQ_REST_LIVE_COUNT):
// Kernel_Reset latches it on each update with moving inputs; at rest it follows a move past poolSize /
// kRestLatchDeadbandDivisor, and after a turn it bisects its bracket (kWQRestBracketLow, kWQRestBracketHigh).
inline constexpr uint32_t kWQRestLiveCount = 16u;
inline constexpr uint32_t kRestLatchDeadbandDivisor = 1024u;
// The page samples of this update whose walk to the top level found no resident page (cbt_layout.glsl
// CBT_WQ_UNRESOLVED_PAGE_SAMPLES). A drawn planet's pinned levels are resident, so a count above 0 is a
// pinning defect. Kernel_Reset clears it.
inline constexpr uint32_t kWQUnresolvedPageSamples = 17u;
// The rest's keep floor (cbt_layout.glsl CBT_WQ_OFF_FRUSTUM_KEEP_FLOOR): one past the highest keep step proven not
// to fit under the keep ceiling, or a phase below 0: kKeepFloorArriving after an update that moved,
// kKeepFloorProbing while the first step down has no measured tree.
inline constexpr uint32_t kWQOffFrustumKeepFloor = 18u;
inline constexpr int32_t kKeepFloorArriving = -1;
inline constexpr int32_t kKeepFloorProbing = -2;
// CBTClassifyDesc::Settle (cbt_layout.glsl CBT_SETTLE_LASTED): an input changed at this update, every input matches
// the previous update's, or they have matched for CBTUpdateRestGate::kKeepProbeSettle.
inline constexpr uint32_t kSettleMoved = 0u;
inline constexpr uint32_t kSettleHeld = 1u;
inline constexpr uint32_t kSettleLasted = 2u;
// The leaves the planar criterion wants to merge, counted only at rest (cbt_layout.glsl
// CBT_WQ_MERGE_CANDIDATE_COUNTER): live minus this count is Kernel_Reset's early proof that a keep step does not fit.
inline constexpr uint32_t kWQMergeCandidateCounter = 19u;
// The rest search's memory of a failed probe (cbt_layout.glsl CBT_WQ_KEEP_PROBE_BASE and the two after it).
// Kernel_Reset holds a rest above the failed step while the headroom is under the leaves its probe added plus
// poolSize / kKeepRetryMarginDivisor.
inline constexpr uint32_t kWQKeepProbeBase = 20u;
inline constexpr uint32_t kWQKeepFailedStep = 21u;
inline constexpr uint32_t kWQKeepFailedAdded = 22u;
inline constexpr uint32_t kKeepRetryMarginDivisor = 64u;
// The split admission bins admitted for this update (cbt_layout.glsl CBT_WQ_SPLIT_ADMIT_BINS).
inline constexpr uint32_t kWQSplitAdmitBins = 23u;
// The slots the refused split bins needed in the last update (cbt_layout.glsl CBT_WQ_SPLIT_REFUSED_NEED). Above 0 in
// an update that served no split, the pool cannot hold what the view asks for.
inline constexpr uint32_t kWQSplitRefusedNeed = 24u;
// The rest latch's search (cbt_layout.glsl CBT_WQ_REST_LATCH_PREVIOUS and the three after it): the latch before its last
// move, the bracket where the tree's live count crosses the latch (both 0 for none), and the quiet live count at the
// current latch (0 for none).
inline constexpr uint32_t kWQRestLatchPrevious = 25u;
inline constexpr uint32_t kWQRestBracketLow = 26u;
inline constexpr uint32_t kWQRestBracketHigh = 27u;
inline constexpr uint32_t kWQRestLatchTree = 28u;
inline constexpr uint32_t kWQCounterSlots = 29u;

// Payload lanes — 3 ALIASED physical lanes over the 6 logical queues (slot-diet r2).
// The six work queues never all hold live data at once: each is written by one kernel
// and drained by the next, with a full WorkQueue UAV barrier between EVERY dispatch
// (CBTInstance::RecordDataBarrier). Their live intervals over the fixed per-frame kernel
// sequence (CBTInstance::RecordUpdate; stage = ordinal of the payload-touching dispatch,
// a barrier between each) are:
//
//   logical queue        written by (stage)     drained by (stage)      live span
//   Split                Classify   (1)          Split           (2)     [1,2]
//   SimplifyClass        Classify   (1)          PrepareSimplify (6)     [1,6]
//   Allocate             Split      (2)          Allocate/Bisect (3,4)   [2,4]
//   PropagateBisect      Bisect     (4)          PropagateBisect (5)     [4,5]
//   Simplify             PrepareSimplify (6)      Simplify        (7)     [6,7]
//   PropagateSimplify    Simplify   (7)          PropagateSimplify (8)   [7,8]
//
// Two queues may share one physical P-slot lane IFF their live spans are DISJOINT: the
// earlier queue's last read is strictly before the later queue's first write, so the
// barrier between them orders every read of the old occupant ahead of the first write of
// the new one (no RAW/WAR hazard). This is an interval-graph colouring; its max clique is
// 3 — at stage 2 {Split draining, Allocate filling, SimplifyClass held} and stage 4
// {Allocate draining, PropagateBisect filling, SimplifyClass held} — so 3 lanes is the
// PROVABLE minimum (fewer would force two overlapping spans onto one lane). The colouring:
//
//   LANE 0 : Split [1,2]  ->  PropagateBisect [4,5]  ->  Simplify [6,7]   (chain, pairwise disjoint)
//   LANE 1 : SimplifyClass [1,6]  ->  PropagateSimplify [7,8]             (disjoint: 6 < 7)
//   LANE 2 : Allocate [2,4]                                               (spans the bisect fill alone)
//
// Every queue keeps its OWN counter slot (kWQ*Counter above; Reset zeroes all counters each
// frame), so a lane's next occupant always fills from index 0 over the drained-and-barriered
// old payload — the aliasing lives purely at the payload offset. Each kernel that reads queue
// X and writes queue Y in the same dispatch is on DIFFERENT lanes here (verified above), so it
// never clobbers its own input. A mis-colouring that overlaps two live spans on one lane
// corrupts the split or merge payload and mis-drives Bisect/Simplify into wrong-slot topology
// edits — caught by the Validate link-reciprocity / zombie / budget oracle
// (CBTInstanceTest.WorkQueueLaneAliasingChurnStaysValid). Was 6 contiguous lanes (24 B/slot);
// 3 lanes is 12 B/slot — halves the work-queue footprint (−12 MiB at the 1M pool).
//
// Offsets are parameterised on the pool size P so a future variant pool can reuse them.
inline constexpr uint32_t kWQLaneCount = 3u;
constexpr uint32_t WQSplitQueueOffset(uint32_t p) { return kWQCounterSlots + 0u * p; }             // lane 0
constexpr uint32_t WQPropagateBisectQueueOffset(uint32_t p) { return kWQCounterSlots + 0u * p; }   // lane 0
constexpr uint32_t WQSimplifyQueueOffset(uint32_t p) { return kWQCounterSlots + 0u * p; }          // lane 0
constexpr uint32_t WQSimplifyClassQueueOffset(uint32_t p) { return kWQCounterSlots + 1u * p; }     // lane 1
constexpr uint32_t WQPropagateSimplifyQueueOffset(uint32_t p) { return kWQCounterSlots + 1u * p; } // lane 1
constexpr uint32_t WQAllocateQueueOffset(uint32_t p) { return kWQCounterSlots + 2u * p; }          // lane 2
// The pool census (cbt_layout.glsl CBT_WQ_CENSUS_*): after the lanes, per level the live leaves in view and off
// view, then the off-view leaves by class (CBTCensusClass). Kernel_Reset clears it and Kernel_Classify fills it
// only on an update recorded with CBTClassifyDesc::Census; every other update leaves it as it is.
inline constexpr uint32_t kCensusLevels = 64u;
inline constexpr uint32_t kCensusClassCount = 6u;
inline constexpr uint32_t kCensusWords = 2u * kCensusLevels + kCensusClassCount;
constexpr uint32_t WQCensusOffset(uint32_t p) { return kWQCounterSlots + kWQLaneCount * p; }
// The split admission bins after the census (cbt_layout.glsl CBT_WQ_SPLIT_NEED_BASE): per depth level, then per low
// heap-id bits, the slots the split candidates need. Kernel_PrepareIndirect clears them after each read.
inline constexpr uint32_t kSplitAdmitLevels = 64u;
inline constexpr uint32_t kSplitAdmitBuckets = 16u;
inline constexpr uint32_t kSplitAdmitBinCount = kSplitAdmitLevels * kSplitAdmitBuckets;
constexpr uint32_t WQSplitNeedOffset(uint32_t p) { return WQCensusOffset(p) + kCensusWords; }
constexpr uint32_t WQElementCount(uint32_t p) { return WQSplitNeedOffset(p) + kSplitAdmitBinCount; }

// ---------------------------------------------------------------------------
// OCBT bitfield + sum tree — u32 leaf-word re-derivation (plan §6)
// ---------------------------------------------------------------------------
// The reference stores the occupancy bitfield as uint64_t[] and bakes the
// ocbt_128k level-offset constants for 64-bit leaf words. We store it as u32[]
// so every atomic is a core-GLSL u32 op (Metal/MoltenVK has no buffer int64
// atomics). That forces re-derivation of the sum-tree geometry for 32-bit leaf
// words. Derivation, for pool P (power of two, multiple of 32):
//
//   bitfield words        W  = P / 32                (reference used P / 64)
//   leaf sum nodes        L  = W = P / 32            (one popcount per 32-bit word)
//   sum-tree node count   N  = 2*L - 1               (full binary heap over L leaves)
//   leaf level offset     LO = L - 1                 (binary heap: level d at 2^d - 1)
//   sum-tree depth        D  = log2(L)
//
// Each ReduceFirstPass workgroup counts the occupied bits in its block of
// words and builds the lower levels of the heap. One ReduceSecondPass
// workgroup finishes the upper levels. The root holds the live count.
constexpr uint32_t CBTBitfieldWords(uint32_t p) { return p / 32u; }
constexpr uint32_t CBTLeafNodeCount(uint32_t p) { return p / 32u; }
constexpr uint32_t CBTSumTreeNodeCount(uint32_t p) { return 2u * (p / 32u) - 1u; }
constexpr uint32_t CBTLeafLevelOffset(uint32_t p) { return (p / 32u) - 1u; }

// log2 for compile-time depth constants (p is a power of two).
constexpr uint32_t CBTLog2(uint32_t v)
{
    uint32_t r = 0u;
    while ((v >>= 1u) != 0u)
        ++r;
    return r;
}
constexpr uint32_t CBTSumTreeDepth(uint32_t p) { return CBTLog2(CBTLeafNodeCount(p)); }

// One word per node, starting with the root at word zero.
constexpr uint32_t CBTSumTreeWords(uint32_t p) { return CBTSumTreeNodeCount(p); }

// ---------------------------------------------------------------------------
// Indirect args / draw streams
// ---------------------------------------------------------------------------
// Indirect-dispatch args: 3 uvec3 slots reused across the frame (port-notes §7).
inline constexpr uint32_t kIndirectDispatchSlotCount = 3u;
// Slot 0 — the CURRENT stage's element width. Rewritten several times per frame: by Reset for
// Classify, then by each PrepareIndirect immediately before the stage that consumes it.
inline constexpr uint32_t kDispatchSlotStage = 0u;
// Slot 1 — the frame's LIVE-set width, seeded once by Reset from the sum-tree root and left
// alone for the rest of the frame. The neighbor carry-over dispatches from it because it runs
// after the split path has already rewritten slot 0 with the split/allocate widths.
inline constexpr uint32_t kDispatchSlotLive = 1u;
// Slot 2 — modified-vertex regeneration width, written by PrepareBisectorIndirect and consumed by
// gated VertexEval. A quiescent tree has zero workgroups here.
inline constexpr uint32_t kDispatchSlotModified = 2u;
inline constexpr uint32_t kIndirectDispatchWords = kIndirectDispatchSlotCount * 3u; // 9 u32
constexpr uint32_t IndirectDispatchSlotByteOffset(uint32_t slot) { return slot * 3u * 4u; }

// Indirect-draw: six 5-word VkDrawIndexedIndirectCommand records (all / visible / modified, then cull
// views 1 to 3). Layout per record: {indexCount, instanceCount,
// firstIndex, vertexOffset, firstInstance}. BisectorIndexation atomicAdds 3 to
// indexCount per live bisector (3 indices/triangle); Reset seeds instanceCount=1.
inline constexpr uint32_t kDrawStreamStride = 5u; // u32 per VkDrawIndexedIndirectCommand
inline constexpr uint32_t kDrawStreamAll = 0u;
inline constexpr uint32_t kDrawStreamVisible = 1u;
inline constexpr uint32_t kDrawStreamModified = 2u;
inline constexpr uint32_t kDrawStreamCullView1 = 3u; // cull view k > 0 draws record kDrawStreamCullView1 + k - 1
inline constexpr uint32_t kDrawStreamCount = kDrawStreamCullView1 + kCBTMaxExtraCullViews;
inline constexpr uint32_t kIndirectDrawWords = kDrawStreamCount * kDrawStreamStride; // 30 u32
// The record cull view `view` draws (0 = the claiming view, which draws VISIBLE).
constexpr uint32_t CBTCullViewDrawStream(uint32_t view)
{
    return view == 0u ? kDrawStreamVisible : kDrawStreamCullView1 + view - 1u;
}
inline constexpr uint32_t kDrawIndexCountField = 0u;   // offset within a record
inline constexpr uint32_t kDrawInstanceCountField = 1u;
constexpr uint32_t DrawStreamWordOffset(uint32_t stream) { return stream * kDrawStreamStride; }

// C3 indexed-indirect draw contract. The world/forward pass consumption sites
// only record DrawIndexedIndirectCount (indexed draws), so the CBT draw rides
// that path with (1) the ALL-stream record at byte offset 0 as the indirect
// command source, (2) a one-element count buffer holding 1 (draw exactly the
// ALL record), and (3) an identity index buffer (index[i] = i) so gl_VertexIndex
// walks 0..indexCount-1 — the vertex modifier maps vertexID -> (triangle, corner)
// -> bisector slot via IndicesAll. Plan §8 C3, open-question #2.
inline constexpr uint32_t kIndirectDrawStrideBytes = kDrawStreamStride * 4u; // 20 = sizeof(VkDrawIndexedIndirectCommand)
inline constexpr uint32_t kDrawStreamAllByteOffset = kDrawStreamAll * kIndirectDrawStrideBytes; // 0
inline constexpr uint32_t kDrawCountValue = 1u;        // one indirect draw command
constexpr uint32_t IdentityIndexCount(uint32_t p) { return 3u * p; } // 3 indices per bisector triangle

// Validation SSBO: the debug validation kernels write independent error counters
// so a failing test can tell WHICH invariant broke. Mirror of the CBT_VALIDATION_*
// slots in cbt_layout.glsl (locked by CBTLayoutTests.GlslValidationCountersMatchCpp).
inline constexpr uint32_t kValidationErrorCounter = 0u;  // neighbor link non-reciprocity
inline constexpr uint32_t kValidationBudgetCounter = 1u; // FreeCount went negative
inline constexpr uint32_t kValidationZombieCounter = 2u; // bitfield bit set XOR HeapID != 0
inline constexpr uint32_t kValidationCompactCounter = 3u; // IndicesAll[0..liveCount) != the live set
// Six work-queue counters at the update tail: split, alloc, propBisect, propSimplify, simplify, simplifyClass.
inline constexpr uint32_t kValidationWorkWordsBegin = 4u;
// Validate's stamps, written on both heap arms. Kernel_Reset clears them and writes the reset parity.
inline constexpr uint32_t kValidationLiveDenominator = 10u;   // live count at the update tail, per link error
inline constexpr uint32_t kValidationCurrentLinkErrors = 11u; // the link test against CURRENT (instrument self-check)
inline constexpr uint32_t kValidationResetParity = 12u;       // 1 + neighbor read parity at Kernel_Reset
inline constexpr uint32_t kValidationTailParity = 13u;        // 1 + neighbor read parity at Kernel_Validate
inline constexpr uint32_t kValidationFirstFailureDepths = 14u; // first link failure: (own depth << 16) | neighbor depth
inline constexpr uint32_t kValidationFailureSamples = 15u;    // link failures counted for the sample
inline constexpr uint32_t kValidationWords = 16u; // Kernel_Reset clears [kValidationWorkWordsBegin, kValidationWords)

// ---------------------------------------------------------------------------
// Descriptor bindings (compute set 0)
// ---------------------------------------------------------------------------
enum class CBTBinding : uint32_t
{
    HeapID = 0,          // uint64_t[P]
    NeighborsA = 1,      // uvec4[P] (ping-pong pair with NeighborsB)
    NeighborsB = 2,      // uvec4[P]
    BisectorData = 3,    // CBTBisectorData[P]
    Bitfield = 4,        // uint[P/32] occupancy bits
    SumTree = 5,         // uint[CBTSumTreeWords(P)] occupancy heap
    WorkQueue = 6,       // int[WQElementCount(P)] counters + queues
    IndirectDispatch = 7, // uint[9] uvec3 x3 dispatch args
    IndirectDraw = 8,    // uint[15] VkDrawIndexedIndirectCommand x3
    IndicesAll = 9,      // uint[P] all-bisector index stream
    IndicesVisible = 10, // uint[P] per cull view, view k at word k * P (CBTResources::ProvisionCullViewStreams)
    IndicesModified = 11, // uint[P] modified-only index stream
    CurrentVertex = 12,  // CBTVertexData[P]
    Validation = 13,     // uint[16]
    Count = 14
};
// The 14 CBTBinding entries are the SoA storage buffers (per-frame UAV-barriered as
// a block, GPU-zero-filled at init). kCBTBindingCount bounds those loops.
inline constexpr uint32_t kCBTBindingCount = static_cast<uint32_t>(CBTBinding::Count);

// C4 adds two non-storage-buffer bindings after the 14 SoA buffers: a per-frame
// params UBO and the terrain height texture (combined image sampler). They are
// kept OUT of the CBTBinding enum so the storage-buffer loops (zero-fill, UAV
// barriers) never touch them; the descriptor-set layout appends them explicitly.
inline constexpr uint32_t kCBTFrameParamsBinding = 14;    // UniformBuffer: CBTFrameParams[ring]
inline constexpr uint32_t kCBTHeightTextureBinding = 15;  // CombinedImageSampler: terrain heightmap

// ---------------------------------------------------------------------------
// Phase E resident-window atlas bindings. Kept OUT of CBTBinding for the
// same reason as 14/15 (no zero-fill / UAV barrier). Both are dark-shipped: a
// planar terrain with atlas disabled (AtlasParams1.z == 0) never touches them, and
// the driver DCEs the resolve out of every kernel but VertexEval.
//
// Binding 17: the per-tile indirection table (TileAtlasSlot, 16 B std430 — mirror
// TerrainECS::TileAtlasSlot / cbt_atlas.glsl CBTTileAtlasSlot). Host-visible ring:
// the CPU writes ring slot (frameIndex % ring) each frame from the residency
// controller's table, so the slot the shader reads this frame was written before
// this frame's GPU work — the SAME write-once-per-frame / ring discipline as the
// FrameParams UBO, and the reason the shader-side generation check is redundant
// (each frame reads its own ring slot; an evicted texture slot is quarantined for
// >= framesInFlight frames — see AtlasSlotPool). The rows are a window of at most
// kAtlasWindowTilesPerAxis tiles a side that wraps over the terrain's tile grid; a row holds the
// key of the tile that owns it, so the table size does not depend on the terrain size.
inline constexpr uint32_t kAtlasWindowTilesPerAxis = 128u;
inline constexpr uint32_t kAtlasWindowRows = kAtlasWindowTilesPerAxis * kAtlasWindowTilesPerAxis; // 256 KiB/slot
inline constexpr uint32_t kAtlasRowBytes = 16u;    // sizeof(TileAtlasSlot) — asserted at the writer
inline constexpr uint32_t kCBTAtlasRowsBinding = 17;    // StorageBuffer: TileAtlasSlot[ring * kAtlasWindowRows]
// Binding 18: the atlas height texture ring (R32_FLOAT, AtlasDim^2). Rebound per
// frame slot exactly like binding 15, so a mid-session atlas resize / rebind never
// touches an in-flight ring element. VertexEval samples it with a linear-clamp
// sampler; the 1-texel apron absorbs the bilinear straddle at a slot's edge.
inline constexpr uint32_t kCBTAtlasHeightBinding = 18;  // CombinedImageSampler ring: atlas height texture
// Binding 19: the per-terrain coarse height field (R32_FLOAT, coarseDim^2) an out-of-window
// tile resolves to — height-continuous with the resident relief at the window edge (Risk 3).
// Always resident, a few KiB; rebound per frame slot like binding 18.
inline constexpr uint32_t kCBTAtlasCoarseBinding = 19; // CombinedImageSampler ring: coarse height field
// Binding 21: the height-range pyramid the content-aware split reads (wide arm only; the
// narrow-heap kernels do not declare it). Device-local; Kernel_HeightRangeBuild writes it from
// the bound height texture whenever the heights may have changed, Classify reads it.
inline constexpr uint32_t kCBTHeightRangeBinding = 21; // StorageBuffer: uint[kCBTHeightRangeEntries]
// Binding 22: the paged height resolve's page table (cbt_page.glsl): TerrainPageFeature's page-table
// ring, one slot per frame in flight, shared with the grass placement. Words, mirror cbt_layout.glsl
// CBT_PAGE_*:
//   [0, 4)   CBTPageField (level-0 samples X, Z, level count, cache slots per row)
//   [4]      the cache's slot count
//   [5, 8)   the floor level, the tier count, the floor directory's offset (0, 0, 0: a dense table)
//   [8, 8 + 4 * kCBTPageMaxLevels) CBTPageLevel per level (first word, pages X, Z, 0)
//   then one arrival fade per cache slot (float bits), then the table's words (TerrainECS PageTable:
//   the entries level-major and row-major for a dense table; the tiers, the dense levels, the floor
//   directory and the block pools for a tiered one).
// The slot's first word rides the frame's own params (CBTFrameParams::PageParams[kCBTPageRingBaseLane],
// written by UploadFrameParams), so a frame finds its slot without reading another frame's.
// Binding 23: the page cache texture ring (R32_FLOAT, one per field shared by every terrain),
// rebound per frame slot like binding 18. Both are wide-arm only: the narrow arm keeps the
// unified and atlas heights (the narrow-heap kernels do not declare them).
inline constexpr uint32_t kCBTPageTableBinding = 22; // StorageBuffer: uint[ring * slot words]
inline constexpr uint32_t kCBTPageCacheBinding = 23; // CombinedImageSampler ring: the height page cache
inline constexpr uint32_t kCBTPageMaxLevels = 32u;   // mirror PageStreaming::kPageStoreMaxLevels
inline constexpr uint32_t kCBTPageHeaderWords = 8u;
inline constexpr uint32_t kCBTPageFadeOffsetWords = kCBTPageHeaderWords + 4u * kCBTPageMaxLevels;
inline constexpr uint32_t kCBTPageRingBaseLane = 0u; // PageParams lane carrying the slot's first word
// The surface planes a paged planar terrain has (CBTSurfaceParams::SurfacePagedPlanes, mirror cbt_surface.glsl
// CBT_SURF_PLANE_*). The fragment reads the pages only when both splat and normal are there.
inline constexpr uint32_t kCBTSurfacePlaneSplat = 1u;
inline constexpr uint32_t kCBTSurfacePlaneNormal = 2u;
inline constexpr uint32_t kCBTSurfacePlaneGrass = 4u;
inline constexpr uint32_t kCBTSurfacePlaneColor = 8u;
// Binding 24: the prefiltered height chain the terrain draw reads (wide arm only; the narrow-heap
// kernels do not declare it). Device-local; Kernel_HeightChainBuild writes it beside the height-range
// pyramid, and the vertex modifier reads it on the graphics set 2 (gCbtChain).
inline constexpr uint32_t kCBTHeightChainBinding = 24; // StorageBuffer: uint[CBTHeightChainWords]
// Binding 25: the mips of the far-field normal chain, one storage view per mip (wide arm only).
// Kernel_NormalChainBuild writes mip m with the normal of chain level m + 1; the terrain surface samples
// the texture (cbt_NormalChain on the graphics set 2) at the level of the fragment's distance.
inline constexpr uint32_t kCBTNormalChainBinding = 25; // StorageImage[kCBTNormalChainMaxMips], rg16f
inline constexpr uint32_t kCBTDescriptorBindingCount = 26;

// The height-range pyramid (content-aware split). One entry per square block of height-lattice
// cells at each stored level: the lowest and highest normalized height over the block, as two raw
// floats (the heights a terrain holds are not bounded to [0, 1], so nothing is quantized or
// clamped). Level k blocks are 2^k cells wide; the first stored level is the finest of 1..4 whose
// levels up to 1 x 1 fit kCBTHeightRangeEntries (finer queries read the height texture directly).
// 2^20 entries (8 MiB) store from level 1 up to a 1024 x 1024-cell lattice, from level 2 at 2048
// and from level 3 at 4096.
inline constexpr uint32_t kCBTHeightRangeEntries = 1u << 20;
inline constexpr uint32_t kCBTHeightRangeMaxFirstLevel = 4u;
// The ranges of the draw's prefiltered height chain (below), after the level-0 entries: one pyramid
// per chain level j, over the same blocks as the level-0 pyramid's levels from CBTHeightChainRangeBase
// up (a block holds the level-j samples whose lattice positions it covers, its boundary included). The
// planar split reads them for the range of the surface the draw shows (cbt_planar_demand.glsl). Level
// j holds a quarter of the samples of level j - 1, so the chain ranges of a lattice whose level-0
// pyramid fills kCBTHeightRangeEntries take about a third of that.
inline constexpr uint32_t kCBTHeightChainRangeEntries = 1u << 19;
// Words ahead of the entries: [0] the lattice cells (x | y << 16) the pyramid was built from, [1] the
// first and top stored levels (first | top << 8), [2 + k] the first entry of level k, [18] the
// level-0 samples (x | z << 16) the chain ranges were built from (0: none), [19] the chain levels
// with a range, [20 + j] the first entry of chain level j's base level. Classify reads the level
// tables here instead of recomputing them for every facet. Entry e sits at words
// kCBTHeightRangeHeaderWords + 2e (low) and + 2e + 1 (high).
inline constexpr uint32_t kCBTHeightRangeHeaderWords = 64u;
// The first and second differences of each block of the first stored level, after the chain ranges:
// four words per block (row-major, as that level's ranges), normalized, as raw floats. [0] the steepest
// step between two neighboring lattice samples along X or Z among the samples the block covers; [1] the
// largest |h(i - 1, j) - 2 h(i, j) + h(i + 1, j)| over the block's samples (i, j) with a neighbor on
// both sides along X, the samples one past the block read as neighbors; [2] the same along Z; [3] the
// largest |h(i + 1, j + 1) - h(i + 1, j) - h(i, j + 1) + h(i, j)| over the block's cells. The first
// stored level never holds more blocks than kCBTHeightRangeEntries. The planar split bounds the surface
// over a box smaller than its blocks by the step times the box's extent (cbt_planar_demand.glsl
// CBT_PlanarStepBoundRange) and by the second differences times its extent squared
// (CBT_PlanarCurvatureBound), so r keeps shrinking with the box below the block size. 16 MiB.
inline constexpr uint32_t kCBTHeightDifferencesEntries = kCBTHeightRangeEntries;
inline constexpr uint32_t kCBTHeightDifferencesWordsPerEntry = 4u;
inline constexpr uint32_t kCBTHeightDifferencesFirstWord =
    kCBTHeightRangeHeaderWords + 2u * (kCBTHeightRangeEntries + kCBTHeightChainRangeEntries);
// The plane of each block of the level-0 pyramid, after the differences: four words per entry, indexed as the
// level-0 entries, as raw floats in normalized height: the plane's slopes along X and Z per lattice cell
// about the block's center, then the low end and the width of the surface's height minus that plane
// over the block. The first stored level fits the plane to the block's samples by least squares; a
// coarser block takes the mean of its children's slopes and bounds its interval from theirs, and its
// width is never below a child's. The planar split reads the width of the smallest block that holds a
// node's box as the surface's distance from a plane there (cbt_planar_demand.glsl). 16 MiB at 2^20
// entries; a 4097^2 lattice fills 349,525 of them.
inline constexpr uint32_t kCBTHeightPlaneEntries = kCBTHeightRangeEntries;
inline constexpr uint32_t kCBTHeightPlaneWordsPerEntry = 4u;
inline constexpr uint32_t kCBTHeightPlaneFirstWord =
    kCBTHeightDifferencesFirstWord + kCBTHeightDifferencesWordsPerEntry * kCBTHeightDifferencesEntries;
inline constexpr uint32_t kCBTHeightRangeBufferWords =
    kCBTHeightPlaneFirstWord + kCBTHeightPlaneWordsPerEntry * kCBTHeightPlaneEntries;

// Blocks per axis at pyramid level `level` over an axis of `cells` lattice cells. Mirror
// cbt_kernels.comp CBT_HeightRangeDim (and the three below): the CPU sizes the build dispatches
// with this arithmetic, the kernels address the buffer with theirs.
constexpr uint32_t CBTHeightRangeDim(uint32_t cells, uint32_t level)
{
    return (cells + (1u << level) - 1u) >> level;
}

// The level at which both axes are one block.
constexpr uint32_t CBTHeightRangeTopLevel(uint32_t cellsX, uint32_t cellsY)
{
    uint32_t level = 0;
    while (CBTHeightRangeDim(cellsX, level) > 1u || CBTHeightRangeDim(cellsY, level) > 1u)
        ++level;
    return level;
}

// The first entry of level `level` when the stored levels begin at `first`.
constexpr uint32_t CBTHeightRangeOffset(uint32_t cellsX, uint32_t cellsY, uint32_t first,
                                        uint32_t level)
{
    uint32_t offset = 0;
    for (uint32_t k = first; k < level; ++k)
        offset += CBTHeightRangeDim(cellsX, k) * CBTHeightRangeDim(cellsY, k);
    return offset;
}

// The first stored level: the finest of 1..kCBTHeightRangeMaxFirstLevel whose levels up to the
// top fit the buffer; 0 when none does (the content-aware split is off for that lattice).
constexpr uint32_t CBTHeightRangeFirstLevel(uint32_t cellsX, uint32_t cellsY)
{
    const uint32_t top = CBTHeightRangeTopLevel(cellsX, cellsY);
    for (uint32_t first = 1; first <= kCBTHeightRangeMaxFirstLevel; ++first)
    {
        const uint32_t last = (top > first ? top : first) + 1u;
        if (CBTHeightRangeOffset(cellsX, cellsY, first, last) <= kCBTHeightRangeEntries)
            return first;
    }
    return 0;
}
static_assert(CBTHeightRangeFirstLevel(1024, 1024) == 1, "a 1025^2 heightfield stores from level 1");
static_assert(CBTHeightRangeFirstLevel(2048, 2048) == 2, "a 2049^2 unified set stores from level 2");
static_assert(CBTHeightRangeFirstLevel(4096, 4096) == 3, "a 4097^2 unified set stores from level 3");

// The prefiltered height chain: the unified height texture's surface at the detail of each distance,
// for the terrain draw (cbt_height_chain.glsl). Level 0 is the height texture itself; level L + 1 has
// S / 2 + 1 samples along an axis where level L has S (PageStreaming::BuildPageStoreLevels' shapes),
// and its sample j is the [1 2 1] / 4 tent of level L around sample 2j, both axes, edges clamped
// (PagePyramidBuilder's height tent). So a unified terrain draws the surface a paged store holds.
// Words: [0] the level-0 samples the chain was built from (x | z << 16), [1] the top level, [2, 4)
// zero; then levels 1..top, row-major, each sample a normalized height as float bits. Mirror
// cbt_height_chain.glsl CBT_CHAIN_* and CBT_Chain*.
inline constexpr uint32_t kCBTHeightChainHeaderWords = 4u;
inline constexpr uint32_t kCBTHeightChainMaxLevel = 15u;

// Samples along an axis of `level0Samples` at chain level `level`.
constexpr uint32_t CBTHeightChainSamples(uint32_t level0Samples, uint32_t level)
{
    uint32_t samples = level0Samples;
    for (uint32_t l = 0; l < level; ++l)
        samples = samples / 2u + 1u;
    return samples;
}

// The coarsest level the chain stores: the first whose two axes are at most 2 samples (capped at
// kCBTHeightChainMaxLevel). 0 for a lattice with nothing coarser to store.
constexpr uint32_t CBTHeightChainTopLevel(uint32_t samplesX, uint32_t samplesZ)
{
    uint32_t level = 0;
    while (level < kCBTHeightChainMaxLevel &&
           (CBTHeightChainSamples(samplesX, level) > 2u || CBTHeightChainSamples(samplesZ, level) > 2u))
        ++level;
    return level;
}

// The word of level `level`'s first sample (level >= 1).
constexpr uint32_t CBTHeightChainLevelWord(uint32_t samplesX, uint32_t samplesZ, uint32_t level)
{
    uint32_t word = kCBTHeightChainHeaderWords;
    for (uint32_t l = 1; l < level; ++l)
        word += CBTHeightChainSamples(samplesX, l) * CBTHeightChainSamples(samplesZ, l);
    return word;
}

// The words a lattice's chain fills: the header and levels 1..top.
constexpr uint32_t CBTHeightChainWords(uint32_t samplesX, uint32_t samplesZ)
{
    return CBTHeightChainLevelWord(samplesX, samplesZ, CBTHeightChainTopLevel(samplesX, samplesZ) + 1u);
}
static_assert(CBTHeightChainTopLevel(1025, 1025) == 10, "1025 -> 513 ... 3 -> 2: ten stored levels");

// The level-0 pyramid level chain level `chainLevel`'s range pyramid starts at, for a pyramid that
// stores levels first..top: the blocks of 2^first chain-level cells, or the top level when that is
// coarser. Mirror cbt_kernels.comp CBT_ChainRangeBase.
constexpr uint32_t CBTHeightChainRangeBase(uint32_t first, uint32_t top, uint32_t chainLevel)
{
    return first + chainLevel < top ? first + chainLevel : top;
}

// The chain levels that get a range: the chain's levels up to the pyramid's top (a coarser chain level
// has no block level of its own), or 0 when their pyramids do not fit kCBTHeightChainRangeEntries.
constexpr uint32_t CBTHeightChainRangeLevels(uint32_t samplesX, uint32_t samplesZ)
{
    if (samplesX < 2u || samplesZ < 2u)
        return 0u;
    const uint32_t cellsX = samplesX - 1u;
    const uint32_t cellsY = samplesZ - 1u;
    const uint32_t first = CBTHeightRangeFirstLevel(cellsX, cellsY);
    if (first == 0u)
        return 0u;
    const uint32_t top = CBTHeightRangeTopLevel(cellsX, cellsY) > first ? CBTHeightRangeTopLevel(cellsX, cellsY) : first;
    const uint32_t chainTop = CBTHeightChainTopLevel(samplesX, samplesZ);
    const uint32_t levels = chainTop < top ? chainTop : top;
    uint32_t entries = 0u;
    for (uint32_t j = 1u; j <= levels; ++j)
        entries += CBTHeightRangeOffset(cellsX, cellsY, first, top + 1u) -
                   CBTHeightRangeOffset(cellsX, cellsY, first, CBTHeightChainRangeBase(first, top, j));
    return entries <= kCBTHeightChainRangeEntries ? levels : 0u;
}

// The far-field normal chain: an R16G16_FLOAT texture (world normal x, z; y rebuilt on read; the level-0
// maps store the slope instead, CBT_DecodeTerrainNormal) whose mip m holds the normal of chain level m + 1,
// the drawn surface at that level. Mip 0 has (samples - 1) / 2 texels along an axis (level 1's cells), each mip half the last, and
// the chain stops at the top level, the last mip with a texel, or kCBTNormalChainMaxMips. A texel's
// normal is taken at the texel's own center, so a hardware sample at any coordinate reads the surface
// there. The surface samples it with an explicit level, one fetch beyond the first level's ring.
inline constexpr uint32_t kCBTNormalChainMaxMips = 14u;

// Texels along an axis of `level0Samples` at normal-chain mip `mip`.
constexpr uint32_t CBTNormalChainTexels(uint32_t level0Samples, uint32_t mip)
{
    const uint32_t base = level0Samples > 2u ? (level0Samples - 1u) / 2u : 1u;
    const uint32_t texels = base >> mip;
    return texels > 0u ? texels : 1u;
}

// The mips of a lattice's normal chain: one per stored chain level, while both axes still have a texel
// to halve. 0 when the chain stores nothing.
constexpr uint32_t CBTNormalChainMips(uint32_t samplesX, uint32_t samplesZ)
{
    const uint32_t top = CBTHeightChainTopLevel(samplesX, samplesZ);
    uint32_t mips = 0;
    while (mips < top && mips < kCBTNormalChainMaxMips &&
           ((CBTNormalChainTexels(samplesX, 0u) >> mips) > 0u || (CBTNormalChainTexels(samplesZ, 0u) >> mips) > 0u))
        ++mips;
    return mips;
}
static_assert(CBTNormalChainTexels(1025, 0) == 512 && CBTNormalChainMips(1025, 1025) == 10,
              "a 1025^2 lattice draws normal mips 0 (level 1, 512^2) to 9 (level 10, 1^2)");
static_assert(CBTHeightChainWords(8193, 8193) * 4ull < (128ull << 20),
              "the largest unified lattice's chain fits a 128 MiB storage range");

// Inclusive bounds at one level of a height build: samples at a chain level, texels at a normal-chain
// mip, blocks at a height-range pyramid level.
struct CBTHeightBuildRegion
{
    uint32_t MinX = 0;
    uint32_t MinZ = 0;
    uint32_t MaxX = 0;
    uint32_t MaxZ = 0;
};

// The samples of level `level` whose tents read any sample of `finer`, a region of level `level - 1`
// whose axes have `finerX` and `finerZ` samples: coarse j reads finer 2j - 1 .. 2j + 1.
constexpr CBTHeightBuildRegion CBTHeightChainCoarserRegion(const CBTHeightBuildRegion& finer, uint32_t finerX,
                                                           uint32_t finerZ)
{
    const uint32_t lastX = finerX / 2u;
    const uint32_t lastZ = finerZ / 2u;
    CBTHeightBuildRegion coarse;
    coarse.MinX = finer.MinX / 2u;
    coarse.MinZ = finer.MinZ / 2u;
    coarse.MaxX = (finer.MaxX + 1u) / 2u < lastX ? (finer.MaxX + 1u) / 2u : lastX;
    coarse.MaxZ = (finer.MaxZ + 1u) / 2u < lastZ ? (finer.MaxZ + 1u) / 2u : lastZ;
    return coarse;
}

// The blocks of a height-range pyramid level, `blocksX` x `blocksZ` of them, whose build reads any of the
// `samples`, where a block spans 2^`shift` samples along each axis: block b reads samples b << shift to
// (b + 1) << shift, and the last block also the samples past its end. Mirror cbt_kernels.comp
// Kernel_HeightRangeBuild.
constexpr CBTHeightBuildRegion CBTHeightRangeBlocksReading(const CBTHeightBuildRegion& samples, uint32_t shift,
                                                           uint32_t blocksX, uint32_t blocksZ)
{
    CBTHeightBuildRegion blocks;
    blocks.MinX = samples.MinX > 0u ? (samples.MinX - 1u) >> shift : 0u;
    blocks.MinZ = samples.MinZ > 0u ? (samples.MinZ - 1u) >> shift : 0u;
    blocks.MaxX = (samples.MaxX >> shift) < blocksX - 1u ? samples.MaxX >> shift : blocksX - 1u;
    blocks.MaxZ = (samples.MaxZ >> shift) < blocksZ - 1u ? samples.MaxZ >> shift : blocksZ - 1u;
    blocks.MinX = blocks.MinX < blocks.MaxX ? blocks.MinX : blocks.MaxX;
    blocks.MinZ = blocks.MinZ < blocks.MaxZ ? blocks.MinZ : blocks.MaxZ;
    return blocks;
}

// The blocks of the next coarser pyramid level whose 2 x 2 fold reads any block of `finer`.
constexpr CBTHeightBuildRegion CBTHeightRangeCoarserRegion(const CBTHeightBuildRegion& finer)
{
    return {finer.MinX >> 1u, finer.MinZ >> 1u, finer.MaxX >> 1u, finer.MaxZ >> 1u};
}

// The smallest region that holds both `a` and `b`.
constexpr CBTHeightBuildRegion CBTHeightBuildRegionUnion(const CBTHeightBuildRegion& a, const CBTHeightBuildRegion& b)
{
    return {a.MinX < b.MinX ? a.MinX : b.MinX, a.MinZ < b.MinZ ? a.MinZ : b.MinZ, a.MaxX > b.MaxX ? a.MaxX : b.MaxX,
            a.MaxZ > b.MaxZ ? a.MaxZ : b.MaxZ};
}

// ---------------------------------------------------------------------------
// Planet-shading surface params (plan §planet-shading)
// ---------------------------------------------------------------------------
// A small GRAPHICS-only buffer the fragment reads to shade the sphere with per-pixel
// ANALYTIC normals (the multi-octave relief gradient, or the height pages' gradient) and a radial slope+altitude material blend. It rides set 2 via DrawBindings (resolved by
// the reflected instance name gCbtSurf), NOT the compute descriptor set, so the kernel
// layout is untouched. Host-visible ring: the render feature writes slot (frameIndex % ring)
// each frame, and the fragment offset-binds that one slot (kCBTSurfaceParamsSlotStride) so it
// always reads element [0]. Mirror of CBTSurfaceParamsData in cbt_surface.glsl.
// The anchor of one cube face for the planet fragment's page point (cbt_planet_page.glsl, planets 3.7): the
// level-0 lattice point of the eye's projection on the face, as texels and the fractions past them. The
// texels may lie outside the face. TexelX kCBTPlanetPageNoAnchor: the face has no anchor.
struct CBTPlanetPageAnchor
{
    int32_t TexelX = 0;
    int32_t TexelZ = 0;
    float FractionX = 0.0f;
    float FractionZ = 0.0f;
};
static_assert(sizeof(CBTPlanetPageAnchor) == 16, "CBTPlanetPageAnchor mirrors one GLSL ivec4");
inline constexpr int32_t kCBTPlanetPageNoAnchor = 0x7FFFFFFF;

struct CBTSurfaceParams
{
    float Radius = 0.0f;
    float ReliefAmplitude = 0.0f;
    float ReliefFrequency = 0.0f;
    uint32_t ReliefOctaves = 0u;
    uint32_t DebugMode = 0u; // TerrainDebugView: 0 = off (normal shading), 1 = facet tint (CBT triangulation)
    // Phase E: 1 when the planar terrain is resident-window-atlas-backed. Such a terrain has no
    // unified normalmap; the surface resolves splat + normal per-pixel through the atlas below.
    uint32_t AtlasBacked = 0u;
    // Quality-sweep slice 1: the atlas geometry (mirror AtlasGeometry) + the four bindless texture
    // indices the surface taps. The fragment resolves terrain UV -> tile -> slot UV via cbt_atlas.glsl
    // (the SAME resolve VertexEval runs for height) using the per-tile indirection rows bound on set 2
    // (gAtlasRows), then samples AtlasSplat/AtlasNormal at that slot UV for a resident tile, or
    // AtlasSplatCoarse/AtlasNormalCoarse at terrain UV out of the resident window. All integer geometry
    // rides as u32 (< 2^23 -> exact). Zero-defaulted so a non-atlas terrain leaves the path untouched.
    uint32_t AtlasDim = 0u;
    uint32_t AtlasSlotStride = 0u;
    uint32_t AtlasSlotsPerRow = 0u;
    uint32_t AtlasTileRes = 0u;
    uint32_t AtlasTilesPerAxisX = 0u;
    uint32_t AtlasTilesPerAxisZ = 0u;
    uint32_t AtlasCoarseDim = 0u;
    uint32_t AtlasSplatBindless = 0u;
    uint32_t AtlasNormalBindless = 0u;
    uint32_t AtlasSplatCoarseBindless = 0u;
    uint32_t AtlasNormalCoarseBindless = 0u;
    // The atlas-resident grass control field (RG8: height, density) and its coarse field, for the
    // canopy occlusion the ground takes where grass stands (terrain_grass_canopy.glsl). 0 when the
    // terrain authors no grass region; the ground then reads the field as (1, 1), as placement does.
    uint32_t AtlasGrassBindless = 0u;
    uint32_t AtlasGrassCoarseBindless = 0u;
    // The atlas-resident colour map and its coarse map (TerrainColorMap.h). 0 when the terrain has
    // none; the ground then reads identity.
    uint32_t AtlasColorBindless = 0u;
    uint32_t AtlasColorCoarseBindless = 0u;
    // The planet's height pages in the fragment (cbt_planet_page.glsl): PlanetPaged 1 when the fragment
    // shades from the pages (gPageTable, gPageCache), one anchor per cube face, the eye planet-local and
    // relative to the render origin. A planar terrain whose surface is paged: the first word of its
    // surface table in the page-table slot, and its kCBTSurfacePlane* bits (0: the surface textures).
    uint32_t PlanetPaged = 0u;
    uint32_t SurfacePageBase = 0u; // scalars, not an array: a std140 array strides 16 B a scalar
    uint32_t SurfacePagedPlanes = 0u;
    CBTPlanetPageAnchor PageAnchors[kCubeFaceCount6] = {};
    Mathematics::Vector4 PageEye;
    Mathematics::Vector4 PageEyeRelative;
    // xyz = the planet's center in world meters, rounded to fp32: the frame of the fragment's world position. The
    // fragment subtracts it to get a planet-local point. w = 0. Zero on a planar terrain.
    Mathematics::Vector4 PlanetCenter;
};
static_assert(sizeof(CBTSurfaceParams) == 240,
              "CBTSurfaceParams must be 240B (24 scalars + the planet page tail + the center, std140 mirror)");
static_assert(offsetof(CBTSurfaceParams, PageAnchors) == 96 && offsetof(CBTSurfaceParams, PageEye) == 192 &&
                  offsetof(CBTSurfaceParams, PageEyeRelative) == 208 && offsetof(CBTSurfaceParams, PlanetCenter) == 224,
              "the planet page tail follows the 96B scalar block (vec4-aligned, std140)");

// Per-slot stride, padded well past sizeof so slot * stride satisfies every device's
// minStorageBufferOffsetAlignment when the fragment offset-binds a single ring slot.
inline constexpr uint32_t kCBTSurfaceParamsSlotStride = 1280u;
static_assert(kCBTSurfaceParamsSlotStride % 256u == 0u && kCBTSurfaceParamsSlotStride >=
                  sizeof(CBTSurfaceParams),
              "surface-params slot stride must be 256-aligned and hold one struct");

// The terrain draw's level rule: the level of a far vertex (cbt_vertex_modifier.glsl) and of a far fragment's
// shadow receiver (cbt_surface.glsl CBT_ShadowReceiver) from its distance. A GRAPHICS-only uniform ring, bound
// per frame slot as gCbtDrawLevel on set 2. Mirror CBTDrawLevelParamsData in cbt_draw_level.glsl.
struct CBTDrawLevelParams
{
    // xyz = the CBT camera (world, the one Classify culls with, so every view of the tree draws one
    // surface), w = the level scale t / (f x s0) of the drawn lattice (the height texture's, or the height
    // pages' when paged), on a paged or chained planar draw; 0 = no level rule (every other draw).
    Mathematics::Vector4 Eye;
    Mathematics::Vector4 Height; // x = height scale, y = origin Y (world = normalized x scale + origin), zw = 0
    // x = the chain's level-0 samples (x | z << 16), read only when the chain's header names the same lattice;
    // 0 = no chain, and the draw keeps the cached corners. y = the normal chain's mips (CBTNormalChainMips);
    // 0 = the surface shades from the level-0 normal map everywhere. zw = 0.
    uint32_t Lattice[4] = {};
    // xy = CBTFrameParams::SurfaceExtent.xy: the vertex modifier clips the draw there (GE_CLIP_DISTANCE).
    Mathematics::Vector4 SurfaceExtent{kCBTSurfaceUnclipped, kCBTSurfaceUnclipped, 0.0f, 0.0f};
    // A reflection probe face's far terrain draw (0 for every other draw): x = the clip-space z it writes
    // (vertex_output.glsl clipDepth), so it has no far plane; y = 1 when it clips the ground under the water's
    // surface at world Y z (a clip distance), else 0. w = 0.
    Mathematics::Vector4 FarDraw{0.0f, 0.0f, 0.0f, 0.0f};
};
static_assert(sizeof(CBTDrawLevelParams) == 80, "CBTDrawLevelParams is five vec4 (std140)");
inline constexpr uint32_t kCBTDrawLevelParamsSlotStride = 256u;
static_assert(kCBTDrawLevelParamsSlotStride % 256u == 0u && kCBTDrawLevelParamsSlotStride >= sizeof(CBTDrawLevelParams),
              "draw-level slot stride must be 256-aligned and hold one struct");

// ---------------------------------------------------------------------------
// Push constants (<= 128 bytes, single shared block across all kernels)
// ---------------------------------------------------------------------------
// Per-dispatch selectors shared by every kernel, 92 B of the 128-byte budget; the camera and the terrain
// parameters live in CBTFrameParams. ClassifyMode picks the metric, and under kClassifyScreenSpace
// TargetDepth is the subdivision cap. The GLSL block `pc` in cbt_layout.glsl mirrors this struct.
struct CBTPushConstants
{
    uint32_t PassIndex = 0u;         // selects which counter PrepareIndirect promotes
    uint32_t BaseDepth = kDefaultBaseDepth;
    uint32_t PoolSize = kDefaultBisectorPoolSize;
    uint32_t TotalElements = 0u;     // whole-pool bound for the per-slot kernels
    uint32_t NeighborsReadIsA = 1u;  // ping-pong parity: 1 = current is A/next is B, 0 = swapped
    uint32_t FocusRoot = kFocusRootAll; // Classify: which root subtree to drive to TargetDepth
    uint32_t TargetDepth = kDefaultBaseDepth; // Classify: desired depth inside the focus subtree
    uint32_t FrameIndex = 0u;
    uint32_t ClassifyMode = kClassifyDepthTarget; // kClassify* — depth-target (tests) or screen-space (C4)
    uint32_t DomainMode = kDomainPlanar; // kDomain* — planar (default) or spherical cube-sphere (C7)
    // The bounds of this frame's height changes in terrain UV (CBTClassifyDesc::TexelCells united with PageCells);
    // the cells are CBTFrameSlot.heightCells. Classify flags MODIFIED a planar bisector whose UV box meets both.
    // Bounds without area skip the branch. Only Classify reads these; the other kernels share the push-constant block.
    float DirtyMinU = 0.0f;
    float DirtyMinV = 0.0f;
    float DirtyMaxU = 0.0f;
    float DirtyMaxV = 0.0f;
    // The planar dirty rect above; the sphere's face rects ride CBTFrameParams::SphereDirty.
    // Quiescence gate for VertexEval (plan §planet-shading perf). 0 = evaluate the whole live
    // pool (pre-slice behavior; the force pass after init / a param change). 1 = evaluate only
    // bisectors flagged CBT_FLAG_MODIFIED this frame, so a quiescent frame re-evaluates ~0.
    uint32_t GateVertexEval = 0u;
    // Near-field force-split occupancy gate. 1 = under pool pressure, stop force-splitting invisible
    // near-plane/behind-eye grazing geometry (the treadmill that pins the pool at 100% and freezes the
    // topology, so a static-camera edit / TargetPixelError change can never re-tessellate); 0 = split it
    // always. Mirrors CBTClassifyDesc::NearFieldGate. Only Classify reads it, only on the sphere with the
    // screen-space metric.
    uint32_t NearFieldGate = 1u;
    // Far-field region reseed mask (round-9 far-field-drain). A bitmask of ROOT indices; bit r set =
    // free root r's subtree back to base this dispatch. Read ONLY by the K_RegionFree* kernels (which
    // never run in the per-frame update sequence), so every other kernel ignores it. Chosen CPU-side
    // as the interior of a wholly-horizon-invisible root region (CBTInstance::RegionFreeToBase /
    // FarFieldReseedDetector). 0 in the normal update.
    uint32_t RegionFreeMask = 0u;
    // Planar pool-pressure scale (Kernel_Reset / Kernel_Classify). 1 = on; 0 holds the scale at 1x —
    // only the pinned-regime tests ask for it. Mirrors CBTClassifyDesc::PoolPressure.
    uint32_t PoolPressure = 1u;
    // The region the height build kernels write at the level PassIndex names: the first element
    // (x | z << 16) and the extent (width | height << 16), in samples for Kernel_HeightChainBuild, in
    // texels for Kernel_NormalChainBuild and in blocks for Kernel_HeightRangeBuild. Only they read it.
    uint32_t BuildRegionMin = 0u;
    uint32_t BuildRegionExtent = 0u;
    // The rest rule (Kernel_Classify). Above 0 = every input matches the previous update's, so the planar
    // split and merge use one threshold; 0 = the camera or another input moved, and they keep the
    // hysteresis band. kSettleLasted lets the keep step's rest search step down. Mirrors CBTClassifyDesc::Settle.
    uint32_t Settle = 0u;
    // 1 = this update counts the pool census (mirrors CBTClassifyDesc::Census).
    uint32_t Census = 0u;
    // What the planar area metric keeps of a facet wholly behind the eye (mirrors CBTClassifyDesc::BehindEye).
    uint32_t BehindEye = 0u;
};

// ---------------------------------------------------------------------------
// Per-slice pool geometry, resolved once for the compile-time default pool.
// ---------------------------------------------------------------------------
inline constexpr uint32_t kDefaultBitfieldWords = CBTBitfieldWords(kDefaultBisectorPoolSize);
inline constexpr uint32_t kDefaultLeafNodeCount = CBTLeafNodeCount(kDefaultBisectorPoolSize);
inline constexpr uint32_t kDefaultSumTreeNodeCount = CBTSumTreeNodeCount(kDefaultBisectorPoolSize);
inline constexpr uint32_t kDefaultSumTreeDepth = CBTSumTreeDepth(kDefaultBisectorPoolSize);
inline constexpr uint32_t kDefaultSumTreeWords = CBTSumTreeWords(kDefaultBisectorPoolSize);
inline constexpr uint32_t kDefaultWorkQueueWords = WQElementCount(kDefaultBisectorPoolSize);

// ---------------------------------------------------------------------------
// static_asserts — the C++/GLSL/std430 contract
// ---------------------------------------------------------------------------
static_assert(sizeof(CBTNeighbors) == 16, "CBTNeighbors must be uvec4 (16B std430)");
static_assert(sizeof(CBTBisectorData) == 32, "CBTBisectorData must be 8 x u32 (32B std430)");
static_assert(offsetof(CBTBisectorData, SubdivisionPattern) == 0, "hot-field-front layout");
static_assert(offsetof(CBTBisectorData, BisectorState) == 4, "hot-field-front layout");
static_assert(offsetof(CBTBisectorData, Flags) == 8, "hot-field-front layout");
static_assert(offsetof(CBTBisectorData, ProblematicNeighbor) == 12, "hot-field-front layout");
static_assert(offsetof(CBTBisectorData, PropagationID) == 16, "hot-field-front layout");
static_assert(offsetof(CBTBisectorData, Indices) == 20, "indices[3] tail");
static_assert(sizeof(CBTVertexData) == 96,
              "CBTVertexData must be 4 x vec4 + 4 x uvec2 (96B std430 — S2a (sector, local) tail)");
static_assert(offsetof(CBTVertexData, Meta) == 48, "corner/meta offsets must not move");
static_assert(offsetof(CBTVertexData, Sector0) == 64 && offsetof(CBTVertexData, DeepTag) == 88,
              "sector tail is appended after the legacy 64B block (uvec2-aligned)");
static_assert(sizeof(CBTFrameParams) == 816,
              "CBTFrameParams must be mat4 + 12 vec4 + the page uvec4, the height-chain and corner-residual vec4 + "
              "6 face dirty rects + the surface extent + the cull-view table + the planet center pair + the seabed "
              "covers and reaches + the water shore + the ray drops (816B std140, one CBTFrameSlot)");
static_assert(offsetof(CBTFrameParams, CullViewProjRel) == 416 && offsetof(CBTFrameParams, CullViewInfo) == 656,
              "the cull-view table follows the surface extent (mat4 array stride 64, std140)");
static_assert(offsetof(CBTFrameParams, PlanetCenter) == 672 && offsetof(CBTFrameParams, PlanetCenterResidual) == 688,
              "the planet center pair follows the cull-view table (vec4-aligned, std140)");
static_assert(offsetof(CBTFrameParams, SeabedCover) == 704 && offsetof(CBTFrameParams, SeabedRefractionReach) == 768,
              "the seabed covers and reaches follow the planet center pair (vec4-aligned, std140)");
static_assert(offsetof(CBTFrameParams, WaterShore) == 784 && offsetof(CBTFrameParams, SeabedRayDrop) == 800,
              "the water shore and the ray drops follow the seabed reaches");
static_assert(offsetof(CBTFrameParams, WaterPlane) == 240 && offsetof(CBTFrameParams, PageParams) == 256,
              "the page uvec4 follows the 256B scalar block (vec4-aligned, std140)");
static_assert(offsetof(CBTFrameParams, HeightChain) == 272,
              "the height-chain vec4 follows the page uvec4 (vec4-aligned, std140)");
static_assert(offsetof(CBTFrameParams, TerrainCornerResidual) == 288,
              "the corner-residual vec4 follows the height-chain vec4 (vec4-aligned, std140)");
static_assert(offsetof(CBTFrameParams, SphereDirty) == 304,
              "the face dirty rects follow the 304B frame block (vec4-aligned, std140)");
static_assert(offsetof(CBTFrameParams, SurfaceExtent) == 400, "the surface extent follows the face dirty rects");

// One CBTFrameSlot: the frame params, then the height-change cells (CBTFrameSlot.heightCells, std140 uvec4s).
inline constexpr size_t kCBTFrameSlotBytes = sizeof(CBTFrameParams) + kHeightChangeWords * sizeof(uint32_t);
static_assert(kCBTFrameSlotBytes == 11744u && kCBTFrameSlotBytes % 16u == 0u,
              "816B params + 683 uvec4 of cells (CBT_HEIGHT_CELL_VEC4S) = the std140 slot stride");
static_assert(kCBTFrameParamsRing * kCBTFrameSlotBytes <= 65536u, "the ring fits WebGPU's 64 KiB uniform binding");

static_assert((kDefaultBisectorPoolSize & (kDefaultBisectorPoolSize - 1u)) == 0u,
              "pool size must be a power of two");
static_assert(kDefaultBisectorPoolSize % 32u == 0u, "pool size must be a multiple of 32 (u32 bitfield word)");
static_assert(kDefaultBaseDepth == CBTLog2(kRootHalfedgeCount), "baseDepth = log2(halfedges)");
static_assert(kRootHalfedgeCount == 2u, "C2 conforming base = 2 twin triangles");
static_assert(kDefaultBaseDepth == 1u, "log2(2) = 1");
static_assert(sizeof(CBTPushConstants) == 92,
              "push constants must stay 92B (10 u32 + 4 f32 dirty-rect + 1 u32 vertex-eval gate + "
              "1 u32 near-field gate + 1 u32 region-free mask + 1 u32 pool-pressure + "
              "2 u32 height-chain region + 1 u32 settle + 1 u32 census + 1 u32 behind-eye release; "
              "GLSL mirror; <= 128B policy)");

// u32 sum-tree derivation sanity for the default 2^20 pool (1M pool bump).
static_assert(kDefaultBitfieldWords == 32768u, "1M / 32 = 32768 u32 bitfield words");
static_assert(kDefaultLeafNodeCount == 32768u, "one popcount leaf per 32-bit word");
static_assert(kDefaultSumTreeNodeCount == 65535u, "2 * 32768 - 1 full binary heap");
static_assert(CBTLeafLevelOffset(kDefaultBisectorPoolSize) == 32767u, "leaf level offset = L - 1");
static_assert(kDefaultSumTreeDepth == 15u, "sum-tree depth = log2(L)");

// The reduce's split level (CBT_SUMTREE_SHARED_DEPTH in cbt_kernels.comp): ReduceSecondPass
// reduces levels 0..kSumTreeSharedDepth in one workgroup's memory, and each ReduceFirstPass
// workgroup sums its kComputeWorkgroupSize leaves up to level kSumTreeSharedDepth + 1. That
// block holds whole subtrees of those levels only while the levels below the split fit in it.
inline constexpr uint32_t kSumTreeSharedDepth = 10u;
static_assert(kDefaultSumTreeDepth - kSumTreeSharedDepth - 1u <= CBTLog2(kComputeWorkgroupSize),
              "a ReduceFirstPass workgroup no longer covers a whole subtree below the split: raise kSumTreeSharedDepth "
              "and CBT_SUMTREE_SHARED_DEPTH together (the shared array grows with it)");

} // namespace GameEngine::CBTTerrain
