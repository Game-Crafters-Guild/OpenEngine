/**
 * @file GPUScene.h
 * @brief GPU Scene Management System for modern GPU-driven rendering
 *
 * This system implements the GPU scene representation from the complete render engine guide,
 * supporting 1M+ objects with GPU-driven culling and rendering.
 */

#pragma once

#include "Rendering/Common/Math.h"
#include "Rendering/Core/BatchRegistry.h"
#include "Rendering/Core/CullDeformationMargins.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/DeviceFrameCounter.h"
#include "Rendering/Core/InstanceBoundsBlocks.h"
#include "Rendering/Core/LodSelectConstants.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RetiredBufferQueue.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Types/FunctionRef.h"
#include "Types/HierarchicalBitSet.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

// Forward declarations
class IDevice;
class CommandList;

// Each sector axis is a 21-bit two's-complement integer in [-2^20, 2^20 - 1], about +/-1.07e9 m.
// Three axes pack into GPUInstance::sectorPacked. GLSL mirror: Shaders/Includes/instance_sector.glsl.
inline constexpr int32_t kSectorAxisBits = 21;
inline constexpr uint32_t kSectorAxisMask = (1u << kSectorAxisBits) - 1u; // 0x1FFFFF
inline constexpr int32_t kSectorAxisMin = -(1 << (kSectorAxisBits - 1));
inline constexpr int32_t kSectorAxisMax = (1 << (kSectorAxisBits - 1)) - 1;

// An axis past the 21-bit range asserts in development and clamps in release: a wrap would move the
// instance to the far side of the world.
inline int32_t ClampSectorAxis(int32_t s)
{
    assert(s >= kSectorAxisMin && s <= kSectorAxisMax && "render-origin sector axis out of 21-bit range");
    return std::clamp(s, kSectorAxisMin, kSectorAxisMax);
}

// Pack three 21-bit sector axes into two 32-bit words.
//   p0: [0..20] X, [21..31] low 11 bits of Y
//   p1: [0..9]  high 10 bits of Y, [10..30] Z, [31] unused
inline void PackSector(int32_t sx, int32_t sy, int32_t sz, uint32_t& p0, uint32_t& p1)
{
    const uint32_t ux = static_cast<uint32_t>(ClampSectorAxis(sx)) & kSectorAxisMask;
    const uint32_t uy = static_cast<uint32_t>(ClampSectorAxis(sy)) & kSectorAxisMask;
    const uint32_t uz = static_cast<uint32_t>(ClampSectorAxis(sz)) & kSectorAxisMask;
    p0 = ux | ((uy & 0x7FFu) << 21);
    p1 = (uy >> 11) | (uz << 10);
}

// The sign-extending decode of one 21-bit axis, as ge_UnpackInstanceSector does it.
inline int32_t SignExtendSectorAxis(uint32_t v)
{
    const uint32_t low = v & kSectorAxisMask;
    const uint32_t signBit = 1u << (kSectorAxisBits - 1);
    return (low & signBit) ? static_cast<int32_t>(low | ~kSectorAxisMask) : static_cast<int32_t>(low);
}

inline void UnpackSector(uint32_t p0, uint32_t p1, int32_t& sx, int32_t& sy, int32_t& sz)
{
    const uint32_t ux = p0 & kSectorAxisMask;
    const uint32_t uy = ((p0 >> 21) & 0x7FFu) | ((p1 & 0x3FFu) << 11);
    const uint32_t uz = (p1 >> 10) & kSectorAxisMask;
    sx = SignExtendSectorAxis(ux);
    sy = SignExtendSectorAxis(uy);
    sz = SignExtendSectorAxis(uz);
}

// A point local to the sector packed in (p0, p1), moved to the frame of the origin of `originSector`.
// The integer sectors subtract first, then the point rounds to fp32 once, as ge_SectorRelativePoint
// does on the GPU. Use originSector (0,0,0) for the world-space point.
inline Vector3 SectorLocalPointRelativeTo(const Vector3& local, uint32_t p0, uint32_t p1,
                                          const Mathematics::Vector3Int& originSector)
{
    Mathematics::Vector3Int sector;
    UnpackSector(p0, p1, sector.x, sector.y, sector.z);
    const Mathematics::Vector3Int delta{sector.x - originSector.x, sector.y - originSector.y,
                                        sector.z - originSector.z};
    return Mathematics::WorldPosition::FromSector(delta, local) - Mathematics::WorldPosition{};
}

/**
 * @brief GPU-resident instance data
 *
 * Represents a single instance of geometry in the scene.
 * Stored in GPU buffers for efficient access during culling and rendering.
 *
 * The single GLSL mirror is Shaders/Includes/gpu_instance_fields.glsl —
 * change both in the same commit (the static_asserts below lock this side).
 */
struct GPUInstance
{
    Matrix4x4 transform;     // World transform matrix
    Matrix4x4 prevTransform; // Previous frame transform (for motion vectors)
    // Precomputed normal matrix = transpose(inverse(mat3(transform))), stored as
    // three 16-byte columns (xyz = column). The first column's spare word
    // carries the render-layer mask without changing the instance stride, and
    // the second's the skinned pose reach. normalMatrixCol2.w is the last spare
    // word: no reader or writer, and SameCasterRow does not compare it.
    // Computed CPU-side at
    // extraction time so the GE_INSTANCED vertex shader can dereference it
    // directly instead of paying 9 muls + 9 adds + divide per vertex.
    Vector3 normalMatrixCol0; // 12 B
    uint32_t renderLayerMask = 0xFFFFFFFFu;
    Vector4 normalMatrixCol1; // 16 B; w: the skinned pose reach in local metres (PoseReach), 0 for a rigid row
    Vector4 normalMatrixCol2; // 16 B
    uint32_t meshIndex;      // Index into mesh buffer
    uint32_t materialIndex;  // Index into MaterialSystem's per-material tables
    uint32_t flags;          // Instance flags (visible, cast shadows, etc.)
    float lodBias;           // LOD bias for this instance
    Vector3 boundingCenter;  // Bounding sphere center, local to the sector in sectorPacked. A reader
                             // composes it with SectorLocalPointRelativeTo (ge_SectorRelativePoint on the GPU).
    float boundingRadius;    // Bounding sphere radius
    uint32_t skinPaletteOffset; // Offset (in bone-slot units; 1 slot = 3 vec4 rows in the
                                // mat3x4 layout — see Includes/bone_palette.glsl) into
                                // BonePaletteAtlas SSBO. 0 = unskinned, identity slot.
    uint32_t runtimeId;         // SkeletonStore runtime id shared by the parts of a rig. Zero for unskinned entities.
    uint32_t sectorPacked[2];   // The sector of transform and boundingCenter, 21 bits per axis (PackSector).
                                // Zero is sector (0,0,0), where both are world space. Build with `GPUInstance{}`.
    Vector4 custom0 = Vector4(1.0f, 1.0f, 1.0f, 1.0f); // Per-instance shader payload.
};
static_assert(offsetof(GPUInstance, normalMatrixCol0) == 128, "GPUInstance.normalMatrixCol0 offset drift");
static_assert(offsetof(GPUInstance, renderLayerMask) == 140, "GPUInstance.renderLayerMask offset drift");
static_assert(offsetof(GPUInstance, normalMatrixCol1) == 144, "GPUInstance.normalMatrixCol1 offset drift");
static_assert(offsetof(GPUInstance, custom0) == 224,
              "GPUInstance.custom0 must match the GLSL std430 layout");
static_assert(sizeof(GPUInstance) == 240,
              "GPUInstance must be 240 bytes to match shader std430 layout");

/**
 * @brief Coalesced scatter-hot mirror of the fields draw_command_scatter.comp
 *        reads from GPUInstance.
 *
 * The scatter reads only 40 of the 240 GPUInstance bytes (meshIndex,
 * materialIndex, flags, lodBias, boundingCenter, boundingRadius, sectorPacked) but strides
 * the full 240 B struct, so consecutive threads' reads land in disjoint cache
 * lines (uncoalesced — the 48% fetch cost in the Scatter.World attribution).
 * This tightly-packed 40 B array lets consecutive threads read consecutive
 * bytes → coalesced. It is written alongside GPUInstance in the three instance
 * mutators (Add/Update/Remove) so it stays in exact lockstep with the
 * authoritative buffer; GPUInstance remains the sole source for shading.
 *
 * The single GLSL mirror is the SCATTER_COMPACT branch of
 * draw_command_scatter.comp — field order and types are ABI, change both in
 * the same commit (the static_asserts below lock this side).
 */
struct GPUInstanceScatterHot
{
    uint32_t meshIndex;     // 0  (0xFFFFFFFF = tombstone; self-rejects in scatter)
    uint32_t materialIndex; // 4
    uint32_t flags;         // 8  (bits 16..31 = 16-bit world tag; bit 4 mirrored)
    float lodBias;          // 12
    Vector3 boundingCenter; // 16 (three scalars in GLSL: the struct stays 4 B aligned)
    float boundingRadius;   // 28
    uint32_t sectorPacked[2]; // 32 (the sector boundingCenter is local to)
};
static_assert(sizeof(GPUInstanceScatterHot) == 40,
              "GPUInstanceScatterHot must be 40 bytes to match the shader's std430 layout");
static_assert(offsetof(GPUInstanceScatterHot, boundingCenter) == 16,
              "GPUInstanceScatterHot.boundingCenter offset drift");
static_assert(offsetof(GPUInstanceScatterHot, boundingRadius) == 28,
              "GPUInstanceScatterHot.boundingRadius offset drift");
static_assert(offsetof(GPUInstanceScatterHot, sectorPacked) == 32,
              "GPUInstanceScatterHot.sectorPacked offset drift");

/// Extract the scatter-hot fields from a full instance. Kept inline so the
/// three mutators write the mirror without indirection.
inline GPUInstanceScatterHot MakeScatterHot(const GPUInstance& instance)
{
    return GPUInstanceScatterHot{instance.meshIndex,
                                 instance.materialIndex,
                                 instance.flags,
                                 instance.lodBias,
                                 instance.boundingCenter,
                                 instance.boundingRadius,
                                 {instance.sectorPacked[0], instance.sectorPacked[1]}};
}

/// The far sphere and far bias of an instance row: the only inputs of the scatter's far decision for a row whose mesh
/// row carries far terms. std430, five floats, 20 B; the GLSL mirror is the scatter's GPUFarSphere.
struct GPUFarSphere
{
    Vector3 center;      // local to the sector in the instance row's sectorPacked words
    float radius = 0.0f; // meters
    float lodBias = 0.0f; // log2 coverage steps
};
static_assert(sizeof(GPUFarSphere) == 20, "GPUFarSphere must be 20 bytes to match the shader's std430 layout");
static_assert(offsetof(GPUFarSphere, radius) == 12 && offsetof(GPUFarSphere, lodBias) == 16,
              "GPUFarSphere field offset drift");

/**
 * @brief GPU-resident mesh metadata
 *
 * Contains information about mesh geometry and clusters.
 */
// Maximum LOD levels stored per mesh (LOD0 + 7 simplified), shared with the scatter
// through LodSelectConstants.h. Must match MeshLODConfig::kMaxChainLODs.
static constexpr uint32_t kMaxMeshLODs = GE_LOD_MAX_LEVELS;

// std430 layout: 192 bytes, stride matches GLSL `struct GPUMesh` in
// draw_command_scatter.comp exactly. Field order matters -- boundingCenter (vec3)
// MUST sit at a 16-byte-aligned offset (std430 vec3 alignment), so it's
// placed first. Adding fields requires keeping the trailing _pad slots so the
// struct size stays a multiple of 16.
//
// LOD: indexOffset/indexCount mirror lodIndexOffset[0]/lodIndexCount[0] (LOD0)
// so non-LOD consumers that read the legacy fields keep working unchanged.
// draw_command_scatter.comp selects a LOD per instance and emits that level's
// index range.
struct GPUMesh
{
    Vector3 boundingCenter; // 0..12  (local-space sphere center)
    float boundingRadius;   // 12..16 (local-space sphere radius)
    // Convert conservative culling-sphere coverage to the LOD0 reference metric.
    // The centers agree; instance scale cancels. Ordinary meshes use 1.
    float lodCoverageScale = 1.0f; // 16
    // The far terms of a row of a far model, packHalf2x16(farDensityTerm, farMatchRadiusPx): sqrt(triangles / pi)
    // of the whole far form and its match size as a radius in pixels (lod_select.glsl, ge_FarDecision). Every row
    // of one far model holds the same bits. 0 is a row of no far model, which selects its levels as before.
    uint32_t farTerms = 0u; // 20
    uint32_t vertexOffset;  // 24     (in vertices, NOT bytes)
    uint32_t vertexCount;   // 28     (total vertex count for this submesh)
    uint32_t indexOffset;   // 32     (LOD0 firstIndex into bound IB pool, in indices)
    uint32_t indexCount;    // 36     (LOD0 index count)
    uint32_t lodCount;      // 40     (1..kMaxMeshLODs)
    uint32_t bucketKey;     // 44     (VertexAttributeFlags as uint32; 0 = unbucketed)
    uint32_t indexType;     // 48     (0 = uint16, 1 = uint32; matches Rendering::IndexType)
    uint32_t vertexFlags;   // 52     (source mesh's VertexAttributeFlags)
    uint32_t lodIndexOffset[kMaxMeshLODs]; // 56..88   (per-LOD firstIndex; [0]==indexOffset)
    uint32_t lodIndexCount[kMaxMeshLODs];  // 88..120  (per-LOD index count; [0]==indexCount)
    float    lodThreshold[kMaxMeshLODs];   // 120..152 (descending screen-coverage switch points)
    // Per-LOD vertex offset RELATIVE to vertexOffset (in vertices; [0]==0).
    // Non-zero only for an authored LOD whose own vertices were concatenated
    // after LOD0's. The scatter emits vertexOffset + lodVertexOffset[lod].
    // Adjacent to lodIndexOffset but a DIFFERENT space: lodIndexOffset is
    // ABSOLUTE within the IB, lodVertexOffset is RELATIVE to vertexOffset.
    uint32_t lodVertexOffset[kMaxMeshLODs]; // 152..184
    // LOD selection flags (SSE-budget selection; see MeshLODThresholds.h).
    // Bits 0..7: lodThreshold[k] is SSE-normalized — the scatter multiplies it
    // by the per-view sseThresholdToCoverage to get that slot's coverage-space
    // switch point. Bit clear = already coverage space (authored / default /
    // sloppy slots, compared exactly as before). Bit 8: tight class
    // (skinned/character chain) — SSE slots take the tighter per-view factor.
    // Bit 9: the far quad row of a far form (GE_LOD_FAR_QUAD_BIT). Bits 10..12:
    // the count of the levels at the end of the chain that only their error
    // switch points reach (GE_LOD_ERROR_ONLY_SHIFT).
    // 0 for every authored row.
    uint32_t lodFlags;                      // 184..188
    // Ceiling on the per-view sseThresholdToCoverage factor for the SSE slots
    // flagged above, in that factor's units (MeshLODThresholds.h::
    // LodSseScaleCeil = kLodCoverageErrorScale * referenceMaxExtent / referenceRadius).
    // The scatter clamps the view factor to it, which pins a viewport shorter
    // than this mesh's break-even height to the coverage mapping's switch point
    // instead of coarsening past it. 0 = no ceiling; set only on rows carrying
    // at least one SSE slot, so authored / coverage-space / selection-off rows
    // keep a zero tail word.
    float lodSseScaleCeil;                  // 188..192
};
// GPUMesh.lodFlags bit assignments, shared with the scatter through LodSelectConstants.h.
inline constexpr uint32_t kGPUMeshLodSseSlotMask   = GE_LOD_SSE_SLOT_MASK;   // bits 0..7
inline constexpr uint32_t kGPUMeshLodTightClassBit = GE_LOD_TIGHT_CLASS_BIT; // bit 8
inline constexpr uint32_t kGPUMeshLodFarQuadBit    = GE_LOD_FAR_QUAD_BIT;    // bit 9
static_assert(sizeof(GPUMesh) == 192,
              "GPUMesh must be 192 bytes to match draw_command_scatter.comp std430 layout");
static_assert(offsetof(GPUMesh, lodCoverageScale) == 16, "GPUMesh.lodCoverageScale offset drift");
static_assert(offsetof(GPUMesh, farTerms) == 20, "GPUMesh.farTerms offset drift");
static_assert(offsetof(GPUMesh, lodIndexOffset) == 56, "GPUMesh.lodIndexOffset offset drift");
static_assert(offsetof(GPUMesh, lodThreshold) == 120, "GPUMesh.lodThreshold offset drift");
static_assert(offsetof(GPUMesh, lodVertexOffset) == 152, "GPUMesh.lodVertexOffset offset drift");
static_assert(offsetof(GPUMesh, lodFlags) == 184, "GPUMesh.lodFlags offset drift");
static_assert(offsetof(GPUMesh, lodSseScaleCeil) == 188, "GPUMesh.lodSseScaleCeil offset drift");

/**
 * @brief GPU culling data
 *
 * Data used by GPU culling shaders.
 * CRITICAL: This structure MUST match the shader layout exactly!
 *
 * `frustumPlanes` is sized for up to kMaxViewsPerCullingDispatch frusta so a
 * single dispatch can fan a candidate set out into multiple visibility slices
 * (one per shadow cascade). For single-view dispatches only slot [0] is read;
 * the rest are ignored regardless of contents.
 */
static constexpr uint32_t kMaxViewsPerCullingDispatch = 4;

/// GPUCullingData::passFlags bits, mirrored in cull_pass_membership.glsl.
/// A shadow dispatch: keep casters (instance flags bit 0) rather than drawn instances.
inline constexpr uint32_t kCullPassShadowDispatch = 1u << 0;
/// A dispatch of the editor Scene View: drop what its eye hides (kInstanceFlagEditorHidden).
inline constexpr uint32_t kCullPassDropEditorHidden = 1u << 1;

struct GPUCullingData
{
    // The view, the projection and the planes take points relative to the origin of originSector.
    // A kernel composes each instance center against originSector (ge_SectorRelativePoint).
    Matrix4x4 viewMatrix;     // View matrix
    Matrix4x4 projMatrix;     // Projection matrix
    Matrix4x4 viewProjMatrix; // Combined view-projection matrix
    // Per-view frustum planes: [view][L,R,B,T,N,F]. Matches the spec-const
    // `kViewCount` variant selected at PSO creation time on the GPU side.
    Vector4 frustumPlanes[kMaxViewsPerCullingDispatch][6];
    Mathematics::Vector3Int originSector; // The render origin sector of the view
    float nearPlane;          // Near plane distance
	    Vector3 cameraForward;    // Camera forward direction (MUST match shader!)
	    float farPlane;           // Far plane distance
	    // Candidate set encoded as [firstInstance, firstInstance + instanceCount)
	    // in the GPUScene instance buffer. This allows the culling shader to
	    // process arbitrary subranges of the global instance array.
	    uint32_t firstInstance;   // First instance index for this pass
	    uint32_t instanceCount;   // Number of candidate instances for this pass
    uint32_t frameIndex;      // Current frame index
    float deltaTime;          // Frame delta time (MUST match shader!)
    // Pass membership, kCullPass* bits (cull_pass_membership.glsl). Without
    // kCullPassShadowDispatch the dispatch is a color dispatch (main view,
    // reflection, thumbnail): it drops shadows-only instances
    // (kInstanceFlagShadowsOnly). With it, a shadow dispatch (cascade, spot,
    // point or area light) drops instances whose cast bit (flags & 1) is clear.
    // kCullPassDropEditorHidden, set by the editor Scene View's dispatches only,
    // drops instances its eye hides (kInstanceFlagEditorHidden) from both kinds.
    uint32_t passFlags;
	    // Per-frustum radius inflation applied in the sphere/frustum test.
	    // Conservative (1.5) for the main view and cascade 0 — false culls there
	    // are the most visible; tight (1.05) for distant cascades 1..3, whose
	    // 50% inflation was passing ~50% extra casters into every shadow slice
	    // (SCALE-11). std430 float arrays have stride 4, matching C++.
	    float cullMargins[kMaxViewsPerCullingDispatch];
    // Two-phase HZB fields; frustum-only dispatches ignore them.
    // hzbMode: 1 = phase A (frustum AND prevVisible), 2 = full HZB phase B.
    // hzbMipCount: available pyramid levels for clamping the mip choice.
    uint32_t hzbMode;
    uint32_t hzbMipCount;
    // Active layers of the requesting view, shared by its color/shadow slices.
    // The final std430 word: the GPU block is 656 bytes.
    uint32_t renderLayerMask = 0xFFFFFFFFu;
};
// Complete shared std430 mirror of gpu_culling_data_fields.glsl.
static_assert(sizeof(GPUCullingData) == 656,
              "GPUCullingData must match the culling shaders' std430 layout");
static_assert(offsetof(GPUCullingData, frustumPlanes) == 192, "GPUCullingData.frustumPlanes offset drift");
static_assert(offsetof(GPUCullingData, originSector) == 576, "GPUCullingData.originSector offset drift");
static_assert(offsetof(GPUCullingData, cameraForward) == 592, "GPUCullingData.cameraForward offset drift");
static_assert(offsetof(GPUCullingData, firstInstance) == 608, "GPUCullingData.firstInstance offset drift");
static_assert(offsetof(GPUCullingData, passFlags) == 624, "GPUCullingData.passFlags offset drift");
static_assert(offsetof(GPUCullingData, cullMargins) == 628, "GPUCullingData.cullMargins offset drift");
static_assert(offsetof(GPUCullingData, hzbMode) == 644, "GPUCullingData.hzbMode offset drift");
static_assert(offsetof(GPUCullingData, hzbMipCount) == 648, "GPUCullingData.hzbMipCount offset drift");
static_assert(offsetof(GPUCullingData, renderLayerMask) == 652, "GPUCullingData.renderLayerMask offset drift");

/// Sphere-radius inflation for the frustum test. Conservative absorbs
/// precision issues + skinned-bounds slack on the slices where a false cull
/// pops visibly (main view, cascade 0); tight is enough margin for the
/// distant cascades whose casters are small on screen.
inline constexpr float kCullMarginConservative = 1.5f;
inline constexpr float kCullMarginTightCascade = 1.05f;

/// How far, in local metres, a skinned row's pose can take its mesh outside its bind sphere (MeshGPUEntry::poseReach).
/// Cull and shadow-change radii add it (DeformedCullRadius); LOD and size readers do not. Zero for a rigid row.
inline float PoseReach(const GPUInstance& instance)
{
    return instance.normalMatrixCol1.w > 0.0f ? instance.normalMatrixCol1.w : 0.0f;
}

/**
 * @brief Per-frame GPUScene resources
 *
 * The buffers of one frame-in-flight slot. The CPU writes a slot only behind
 * its BeginFrame (see docs/contributing/gpu-buffers-and-frames-in-flight.mdx).
 * Each slot grows its instance-sized buffers on its own turn.
 */
struct GPUSceneFrameResources
{
    BufferHandle instanceBuffer;
    BufferHandle scatterHotBuffer; // 40 B/instance coalesced mirror (scatter fetch)
    BufferHandle farSphereBuffer;  // 20 B/instance far spheres; only once a row holds one
    BufferHandle meshBuffer;
    uint32_t instanceCapacity = 0; // rows that the instance-sized buffers hold
};

/**
 * @brief Visibility buffer entry
 *
 * Compact representation of visible primitives.
 */
struct VisibilityEntry
{
    uint32_t primitiveID : 24; // Primitive ID within cluster
    uint32_t clusterID : 8;    // Cluster ID (limited to 256 clusters per draw)
};

/**
 * @brief GPU Scene Management System
 *
 * Manages all GPU-resident scene data for modern GPU-driven rendering.
 * Supports large-scale scenes with 1M+ objects and GPU-driven culling.
 *
 * Frames in flight: each device frame slot has its own instance and mesh
 * buffers (m_Frames). BeginFrame selects the slot of the device frame and
 * UpdateGPUBuffers writes only that slot.
 */
class GPUScene
{
  public:
    static constexpr uint32_t kMaxFramesInFlight = IDevice::kMaxSupportedFramesInFlight;

    // Type of a host-provided shader loader used to obtain compute shader
    // bytes for GPU culling. This indirection keeps renderer-core free of
    // file I/O and asset system dependencies.
    using CullingShaderLoaderFunc = std::vector<uint8_t> (*)(const char* name);

    // Configure the global shader loader used by GPUScene's
    // CreateCullingPipeline(). Engine/runtime code should provide an
    // implementation that pulls SPIR-V from the AssetManager. Samples and
    // tests may install a loader that reads from disk or uses hard-coded
    // byte arrays. If no loader is installed, GPUScene falls back to the
    // module-local Utils::LoadShaderFile path (the loader hook is a
    // file-static that exists once per module copy — see LoadComputeStageBytes).
    static void SetCullingShaderLoader(CullingShaderLoaderFunc loader);

    /// The rows of the mesh table that RenderServices declares.
    static constexpr uint32_t kMaxMeshRows = 100000u;
    /// The most instance rows a GPU scene holds on any device: 2^24, the instance index range of
    /// the scatter's packed crossfade records. Initialize lowers it to the device limits of the
    /// row path.
    static constexpr uint32_t kMaxInstanceRows = 1u << 24;
    /// The index AddInstance returns for a row it refuses.
    static constexpr uint32_t kInvalidInstanceIndex = 0xFFFFFFFFu;
    /// GPUInstance::meshIndex value written into tombstoned (removed) instance rows.
    static constexpr uint32_t kTombstoneMeshIndex = 0xFFFFFFFFu;

    GPUScene(IDevice* device);
    ~GPUScene();

    /**
     * @brief Creates the GPU buffers.
     * @param instanceRowLimit The most instance rows the scene holds, at most kMaxInstanceRows.
     *        Initialize lowers it to the device limits of the row path (the storage-buffer binding
     *        range, the compute dispatch width, the indirect draw count); GetInstanceRowLimit
     *        reports the result. The instance buffers
     *        start at 16,384 rows (or the limit when smaller) and grow by powers of two as the
     *        scene grows. AddInstance refuses a row past the limit.
     * @param maxMeshes The rows of the mesh table, allocated at once.
     * @param cullsOnGpu True when the scene's views cull on the GPU. Then Initialize and
     *        ReprovisionAfterDeviceRebuild request the single-view culling pipeline, the four-view
     *        one of the engine's default sun and each one RequestCascadeCullingPipeline names, so that
     *        the first culled frame does not wait on their builds.
     */
    bool Initialize(uint32_t instanceRowLimit, uint32_t maxMeshes, bool cullsOnGpu = false);
    void Shutdown();

    /// The most instance rows this scene holds on its device (see Initialize).
    uint32_t GetInstanceRowLimit() const { return m_MaxInstances; }

    // Instance management.
    /// Adds a row and returns its slot. Returns kInvalidInstanceIndex, and adds nothing, when every
    /// slot under GetInstanceRowLimit is in use: the caller does not draw the row. The first refused
    /// row logs one error; the next error comes only after a buffer update (FlushGPUBuffers) finds room
    /// in a frame that refused no row.
    uint32_t AddInstance(const GPUInstance& instance);
    void UpdateInstance(uint32_t instanceIndex, const GPUInstance& instance);
    void RemoveInstance(uint32_t instanceIndex);

    // One row write of UpdateInstances.
    struct InstanceWrite
    {
        uint32_t InstanceIndex = 0;
        GPUInstance Instance{};
    };
    // Runs body(begin, end) over [0, count), possibly concurrently on disjoint
    // ranges, and returns once every range has run. The caller owns the threads:
    // this module has no job system.
    using RangeRunner = FunctionRef<void(size_t count, FunctionRef<void(size_t begin, size_t end)> body)>;
    // Batched UpdateInstance for bulk motion. The scene afterwards equals calling
    // UpdateInstance for each write in span order: the same rows, scatter-hot
    // mirror rows, batch-registry membership, and the same set of dirty words
    // (their list order differs; the flush sorts it). Rows are compared and
    // copied, and their dirty bits set, through `runRanges`, concurrently, so
    // every InstanceIndex must be unique within the span; an index past the
    // scene is reported and skipped. Only the writes that changed a batch key
    // then update the registry, on the calling thread, in span order. No other
    // GPUScene mutator may run until it returns: debug builds assert that.
    void UpdateInstances(std::span<const InstanceWrite> writes, RangeRunner runRanges);

    // Tombstones and frees a whole span in one pass; the trailing trim runs once at the end.
    // Out-of-range and already-free indices are skipped; a slot twice in the span is removed once.
    // RemoveInstance delegates here with a span of one.
    void RemoveInstances(std::span<const uint32_t> instanceIndices);

    /// Sets the far sphere of a live row. The writer of a row whose mesh row carries far terms sets it before the
    /// next flush; no other row's far sphere is read. The first call creates the far sphere array and its buffers, so
    /// a scene that draws no far form holds neither. Uploads with the row.
    void SetInstanceFarSphere(uint32_t instanceIndex, const GPUFarSphere& sphere);

    // Release log: every slot RemoveInstances freed, in order, numbered from 0
    // over the scene's life. A consumer that keys state by slot (a world's
    // retained submissions) keeps the count it has read and reads what was
    // freed since, whichever world freed it. The log keeps the most recent
    // kReleaseLogRetention entries; a consumer whose cursor is older reads
    // false and must rebuild what it keyed by slot. AddInstance reserves an
    // entry for every live row, so removal never allocates.
    static constexpr uint64_t kReleaseLogRetention = 1u << 18;
    uint64_t GetReleasedSlotCount() const { return m_ReleaseLogStart + m_ReleaseLog.size(); }
    bool ReadReleasedSlotsSince(uint64_t cursor, std::vector<uint32_t>& out) const;

    /// Calls `visit` with every row released since `cursor`, oldest first, as RemoveInstances read it
    /// before the tombstone, so a consumer can say where and what a released instance was. Returns
    /// false and visits none when a release since `cursor` is past the retention.
    bool ForEachReleasedInstanceSince(uint64_t cursor, FunctionRef<void(const GPUInstance&)> visit) const;

    // Monotonic log of CPU-side instance slot mutations (Add/Update/Remove/Continuity) for
    // O(changed) incremental consumers. Allocated lazily on EnableChangedSlotLog() (zero storage
    // and no writes until enabled); a cursor older than kChangedSlotLogRetention reads false.
    static constexpr uint64_t kChangedSlotLogRetention = 1u << 14;
    static_assert((kChangedSlotLogRetention & (kChangedSlotLogRetention - 1u)) == 0u);
    void EnableChangedSlotLog();
    bool IsChangedSlotLogEnabled() const { return m_ChangedSlotLogEnabled; }
    uint64_t GetChangedInstanceSlotCount() const { return m_ChangedSlotLogCount; }
    bool ReadChangedInstanceSlotsSince(uint64_t cursor, std::vector<uint32_t>& outSlots) const;

    // Per-slot continuity stamp: a per-frame consumer that carries state
    // derived from an instance across frames (a previous-frame endpoint) may
    // trust that state only while the stamp is unchanged. AddInstance moves it
    // for the slot's new tenant — a fresh slot and a recycled one alike, so a
    // recycled slot never inherits the prior tenant's stamp — and extraction
    // moves it when an instance's payload changes for any reason other than
    // its transform (the transform's history is prevTransform's job). The
    // value is per slot, monotonic, never reset while the scene lives.
    void BumpInstanceContinuityStamp(uint32_t instanceIndex);
    uint32_t GetInstanceContinuityStamp(uint32_t instanceIndex) const
    {
        return instanceIndex < m_InstanceContinuityStamps.size()
                   ? m_InstanceContinuityStamps[instanceIndex]
                   : 0u;
    }

    // Move out the slots whose continuity stamp moved since the last drain. This
    // is how a device-side consumer of the stamp learns about it: the stamp is
    // processor state, GPUInstance is full at 240 B, and the scatter's compact
    // mirror carries no spare word — so the transport is an explicit reset list
    // rather than a row field. Every stamp move is queued, so the set covers new
    // tenants (a fresh slot and a recycled one) and payload changes alike, and it
    // is a superset of DrainPrevVisibleResetSlots' recycled set. Consumers refill
    // those slots' previous-frame entry with their own no-history value before
    // the frame reads it. Empty in steady state.
    std::vector<uint32_t> DrainContinuityResetSlots();

    // Move out the instance slots that were RECYCLED (reused from the free set,
    // or re-appended into a previously-trimmed index) since the last drain, then
    // clear the internal queue. GPUCullingPipeline drains this once per frame to
    // reset the two-phase HZB prevVisible[slot] history to 0xFFFFFFFF ("unknown =
    // visible") so a recycled slot never inherits the prior tenant's occlusion
    // state — the 1-frame pop-in the design flags as C1. Reset-on-REUSE, not
    // reset-on-free: a freed-but-not-trimmed tombstone slot stays in the cull
    // candidate range, so phase B keeps rewriting its prevVisible every frame
    // until the slot is actually reused, which would clobber a reset-on-free.
    // Empty in steady state (no removes → no recycled adds), so a churn-free
    // frame schedules no reset work.
    void DrainPrevVisibleResetSlots(std::vector<uint32_t>& outSlots);

    // Mesh management
    uint32_t AddMesh(const GPUMesh& mesh);
    void UpdateMesh(uint32_t meshIndex, const GPUMesh& mesh);

    /**
     * Free a previously-allocated mesh slot. The row is zero-filled so any
     * stale GPU read of the slot before reuse sees a well-defined empty
     * record (indexCount=0, vertexCount=0). The slot is then returned to
     * the free-list and reused by the next AddMesh call.
     */
    void RemoveMesh(uint32_t meshIndex);

    // Debug / test accessor.
    const std::vector<GPUMesh>& GetMeshes() const { return m_Meshes; }


    // Frame management
    /**
     * Begin a new logical GPUScene frame.
     *
     * Call once per render frame after the device has begun its frame
     * (e.g., IDevice::BeginFrame) and before issuing GPUScene-dependent
     * culling or rendering work. Convenience for AdvanceFrameSlot() +
     * FlushGPUBuffers(); preferred for tests and any caller that owns
     * the full per-frame lifecycle. Production rendering paths drive
     * the two pieces separately via RenderGraph::BeginFrame so multi-
     * RG flows (editor windows, thumbnail RGs sharing buffers) hit
     * each step exactly once per RG per frame.
     */
    void BeginFrame();

    /**
     * Rotate to the next frame-in-flight slot. Every accessor
     * (GetInstanceBuffer / GetMeshBuffer / etc.)
     * reads m_FrameSlot, so this is what makes subsequent reads see
     * the new frame's physical buffer. Idempotent within a single
     * device frame.
     */
    void AdvanceFrameSlot();

    /**
     * End the current logical GPUScene frame.
     *
     * Resets internal dirty flags after GPU work for this frame has
     * been scheduled. Does not perform synchronization; callers are
     * responsible for respecting the device's per-frame fences.
     */
    void EndFrame();

    /**
     * True if any of m_Instances / m_Meshes has pending
     * CPU-side mutations that haven't been flushed to the current
     * frame's GPU buffer. Cheap branch + bool read; safe to call every
     * frame as a fast-skip guard before FlushGPUBuffers().
     */
    bool IsDirty() const
    {
        return m_InstancesDirtySlots[m_FrameSlot]
            || m_MeshesDirtySlots[m_FrameSlot];
    }

    /**
     * Monotonic GPU-content generation: advances whenever UpdateGPUBuffers
     * uploads to the current frame slot and whenever the GPU buffers are
     * (re)created. Dirty bits are per-slot, so one CPU mutation advances the
     * epoch on EVERY slot's next flush — the epoch goes quiet only once the
     * whole frames-in-flight ring has converged to identical content. That is
     * the property the idle-recompute elision gates key on: an epoch stable
     * across settleFrames consecutive frames proves the slot ring is
     * content-uniform, so retained scatter records indexing it stay exact
     * regardless of which slot a frame binds (per-slot HANDLES cycle every
     * frame and must never enter an elision blob directly).
     */
    uint64_t GetContentEpoch() const { return m_ContentEpoch; }

    // Validity mask over the lazily-created culling PSOs (bit 0 = the
    // single-view frustum pipeline, bit N = the N-view cascade variant).
    // ScheduleCullingPassForRange / ...ForCascadeGroup silently declare
    // NOTHING while their PSO is unavailable (async shader load, hot-reload
    // recompile), and the elision gate still counts such frames as executed —
    // so an invalid→valid flip must be an input change in the culling blob,
    // or the gate can settle over no-op frames and keep skipping after the
    // PSO arrives (RecomputeElision.h: anything that could change the GPU
    // result must be IN the blob).
    uint32_t CullingPipelineValidityMask() const
    {
        uint32_t mask = m_CullingPipeline.IsValid() ? 1u : 0u;
        for (uint32_t i = 1; i <= kMaxViewsPerCullingDispatch; ++i)
        {
            if (m_CascadeCullingPipelines[i].IsValid())
                mask |= 1u << i;
        }
        return mask;
    }

	    	    // Culling and rendering
	    	    /**
	    	     * Schedule the GPU culling compute pass to write into a subrange of the
	    	     * given visibility buffer using the provided culling parameters.
	    	     *
	    	     * visibilityOffsetElements and visibilityElementCount are expressed in
	    	     * uint32_t elements, not bytes. This is primarily intended for
	    	     * multi-view orchestration via GPUCullingPipeline, where a single large
	    	     * visibility buffer is partitioned into per-view slices and each slice
	    	     * may be driven by its own GPUCullingData.
	    	     */
	    	    // sliceStableKey is the (viewId, cascadeIndex)-derived identifier the
	    	    // scheduler uses to look up persistent per-slice state. Pass a stable
	    	    // key (e.g. `(uint64_t(viewId) << 16) | cascadeIndex`); keying on the
	    	    // *visibility offset* breaks the moment scene instance count changes
	    	    // because all cascade offsets shift, orphaning the old state and
	    	    // burning a fresh slot inside the shared culling-data buffer.
    // ── Immediate-mode culling: passes declare fresh each frame — no
    // per-slice persistent state, no culling-data slot grid (params via the
    // frame's upload ring, written at declaration), no rebind dances, no
    // tags. Ordering is the real RAW edge on the threaded visibility
    // RGBuffer value. Cascade groups fan ONE dispatch into viewCount
    // contiguous output slices via the kViewCount PSO variant;
    // sliceStableKey/groupStableKey name the dispatch for diagnostics. ──
    struct GPUSceneFrameRG
    {
        RenderGraph::RGBuffer Instances{};
        // Coalesced 40 B/instance scatter-hot mirror. Invalid when the compact
        // scatter fetch is disabled (GE_SCATTER_COMPACT=0) — the scatter then
        // binds Instances directly, exactly as before.
        RenderGraph::RGBuffer ScatterHot{};
        // The far spheres (GPUFarSphere per row). Invalid until a row holds one.
        RenderGraph::RGBuffer FarSpheres{};
        RenderGraph::RGBuffer Meshes{};
    };
    // One call per RGFrame per frame (dedup-by-physical makes repeats harmless).
    GPUSceneFrameRG ImportFrameResources(RenderGraph::RGFrame& frame) const;

    void ScheduleCullingPassForRange(RenderGraph::RGFrame& frame, const GPUSceneFrameRG& sceneRG,
                                     RenderGraph::RGBuffer visibility, uint32_t visibilityTotalBytes,
                                     uint32_t visibilityOffsetElements,
                                     uint32_t firstInstance, uint32_t instanceCount,
                                     const GPUCullingData& cullingData,
                                     const CullDeformationMargins& margins, uint64_t sliceStableKey);
    void ScheduleCullingPassForCascadeGroup(RenderGraph::RGFrame& frame, const GPUSceneFrameRG& sceneRG,
                                            RenderGraph::RGBuffer visibility, uint32_t visibilityTotalBytes,
                                            const uint32_t* sliceOffsetsElements, uint32_t viewCount,
                                            uint32_t firstInstance, uint32_t instanceCount,
                                            const GPUCullingData& cullingData,
                                            const CullDeformationMargins& margins, uint64_t groupStableKey);
    /**
     * @brief Asks for the culling pipeline of `viewCount` views (2 to kMaxViewsPerCullingDispatch)
     *        now and after each device rebuild, so that the first group of that many views waits on
     *        no build. An owner calls it when it knows the group size before its first use.
     *        Other counts (0, 1 and counts over the limit) ask for nothing and log nothing: the one-view
     *        cull is always asked, and an owner may pass a remainder of 0 when its last group is full.
     */
    void RequestCascadeCullingPipeline(uint32_t viewCount);

    // Resource access (current-frame views)
    BufferHandle GetInstanceBuffer() const { return m_Frames[m_FrameSlot].instanceBuffer; }
    // Coalesced scatter-hot mirror for the current frame slot. Invalid when the
    // compact scatter fetch is disabled — callers fall back to the full
    // instance buffer (GetInstanceBuffer) for the scatter's binding 1.
    BufferHandle GetScatterHotBuffer() const { return m_Frames[m_FrameSlot].scatterHotBuffer; }
    // The far spheres of the current frame slot; invalid until a row holds one (SetInstanceFarSphere).
    BufferHandle GetFarSphereBuffer() const { return m_Frames[m_FrameSlot].farSphereBuffer; }
    /// Rows that the current slot's instance and scatter-hot buffers hold. A binding range over
    /// GetInstanceBuffer() reads this in the same frame, because a slot's buffers grow with the scene.
    uint32_t GetInstanceCapacity() const { return m_Frames[m_FrameSlot].instanceCapacity; }
    // True when the compact scatter-hot mirror is maintained + uploaded this
    // session (GE_SCATTER_COMPACT != 0, the default). Fixed for the process.
    bool IsScatterHotEnabled() const { return m_ScatterHotEnabled; }
    BufferHandle GetMeshBuffer() const { return m_Frames[m_FrameSlot].meshBuffer; }

    // Optional explicit per-frame queries (primarily for tests /
    // advanced callers). frameIndex is interpreted as a logical frame
    // index; it is modulo-reduced into the internal frame slot.
    BufferHandle GetInstanceBufferForFrame(uint32_t frameIndex) const
    {
        return m_Frames[frameIndex % m_FramesInFlight].instanceBuffer;
    }
    BufferHandle GetScatterHotBufferForFrame(uint32_t frameIndex) const
    {
        return m_Frames[frameIndex % m_FramesInFlight].scatterHotBuffer;
    }
    BufferHandle GetFarSphereBufferForFrame(uint32_t frameIndex) const
    {
        return m_Frames[frameIndex % m_FramesInFlight].farSphereBuffer;
    }

    /// Number of instance slots that GPU passes scan: one past the highest live row. A freed slot
    /// under it holds a tombstone, so the index of every live row stays valid. AddInstance takes
    /// the lowest free slot, and RemoveInstances drops the free slots at the end.
    uint32_t GetInstanceCount() const { return static_cast<uint32_t>(m_Instances.size()); }
    uint32_t GetLiveInstanceCount() const { return m_InstanceCount; }
    uint32_t GetMeshCount() const { return m_MeshCount; }
    uint32_t GetFrameIndex() const { return m_FrameIndex; }

    // Cumulative bytes uploaded to the instance buffers since creation: the 240 B rows, the 40 B scatter-hot rows when
    // the compact fetch is on, and the 20 B far spheres once a row holds one, on the same dirty runs. Monotonic.
    uint64_t GetInstanceUploadBytesTotal() const
    {
        return m_InstanceUploadBytesTotal.load(std::memory_order_relaxed);
    }

    // The work that keeping the world box took since creation: block rebuilds, rows read and
    // rebuilds of the union. Monotonic; the debug server reports it beside the upload bytes.
    InstanceBoundsBlocks::Work GetInstanceBoundsWork() const { return m_WorldBounds.GetWork(); }

    // Live-instance count per (materialIndex, meshIndex) batch, maintained by
    // the three instance mutators. Snapshot at schedule time only — mutators
    // run on the extraction path, so mid-frame reads from elsewhere race.
    const BatchRegistry& GetBatchRegistry() const { return m_BatchRegistry; }

    // Debug and profiling
    void SetDebugName(const char* name) { m_DebugName = name ? name : "GPUScene"; }
    const char* GetDebugName() const { return m_DebugName.c_str(); }

    // Debug access to instance data
    const std::vector<GPUInstance>& GetInstances() const { return m_Instances; }

    // Debug / test accessor: the coalesced scatter-hot mirror. The batched-removal
    // tests assert that it stays in lockstep with the single-index path.
    const std::vector<GPUInstanceScatterHot>& GetScatterHot() const { return m_ScatterHot; }

    // Debug / test accessor: the far spheres by row; empty while no row holds one.
    const std::vector<GPUFarSphere>& GetFarSpheres() const { return m_FarSpheres; }

    /// The rows that read a range of the skin palette atlas (a skinPaletteOffset above the identity block 0), in no
    /// order. The instance mutators keep the list, so read it between them. A warm scene keeps it with no memory
    /// request: it grows only with the row capacity.
    std::span<const uint32_t> GetSkinnedRows() const { return m_SkinnedRows; }

    // Exact world-space AABB of all live instances; false when no live instance has bounds.
    // A read refits the box when a row left one of its faces since the last read (see
    // InstanceBoundsBlocks). The shadow cascades fit to it.
    bool GetInstancesWorldBounds(Vector3& outMin, Vector3& outMax) const;

    // Re-upload any pending CPU-side instance / mesh additions to
    // the current frame's GPU buffers. BeginFrame() already calls this once at
    // the start of each frame; callers that mutate scene state AFTER the main
    // upload (e.g. editor thumbnail world extracts mid-frame) must call this
    // again before any compute / draw consumer reads the GPU buffers, or the
    // consumer will see stale data and silently produce zero output.
    void FlushGPUBuffers() { UpdateGPUBuffers(); }

    // Q6 device-lost re-provision (design §8). The in-place device rebuild freed
    // every GPU buffer this scene owned; the handle members are now dead. Recreate
    // fresh GPU buffers (the CPU mirror — m_Instances / m_Meshes — is
    // retained), mark all frame slots fully dirty, and re-upload. Does NOT destroy
    // the old handles (the rebuild teardown already freed the GPU buffers, so a
    // DestroyBuffer here would double-free a dead slot). meshIndex in the mirror
    // still references the mesh table whose GPU buffer slice 4 re-uploads — those
    // indices are NOT fixed up here (design F9 is slice 4).
    void ReprovisionAfterDeviceRebuild();

  private:
    // Device and resources
    IDevice* m_Device;
    std::string m_DebugName;

    // Rows of each slot's instance buffers before the scene grows them.
    static constexpr uint32_t kInitialInstanceCapacity = 16384u;

    // CPU-side data (for updates)
    std::vector<GPUInstance> m_Instances;
    // Coalesced scatter-hot mirror, maintained in exact lockstep with
    // m_Instances by the three instance mutators (index i mirrors instance i).
    // Only populated + uploaded when m_ScatterHotEnabled.
    std::vector<GPUInstanceScatterHot> m_ScatterHot;
    // The far spheres, index i for instance row i. Empty until the first SetInstanceFarSphere; from then on the
    // flush keeps it at least as long as m_Instances and uploads it on the instance runs.
    std::vector<GPUFarSphere> m_FarSpheres;
    // The rows that read the skin palette, and the place of row i in that list (kNotSkinnedRow when it reads none).
    // Both hold the row capacity, so a new row needs no memory request.
    static constexpr uint32_t kNotSkinnedRow = 0xFFFFFFFFu;
    // True when the row reads a range of the skin palette atlas: a skinPaletteOffset above the identity block 0.
    static constexpr bool ReadsSkinPalette(const GPUInstance& row) { return row.skinPaletteOffset != 0u; }
    std::vector<uint32_t> m_SkinnedRows;
    std::vector<uint32_t> m_SkinnedRowPlaces;
    // Adds or removes `row` in m_SkinnedRows when its skin palette reading changes.
    void NoteSkinnedRow(uint32_t row, bool wasSkinned, bool isSkinned);
    std::vector<GPUMesh> m_Meshes;
    BatchRegistry m_BatchRegistry;
    // Bit i is set while instance slot i is free. Size-locked to m_Instances (a push on an append, the
    // trailing trim on a remove). It is the double-remove guard, the trim and the lowest free slot.
    HierarchicalBitSet m_FreeInstanceSlots;
    // Per-slot continuity stamp (see BumpInstanceContinuityStamp). Sized to
    // the instance high-water mark and never trimmed, so a reused slot and a
    // re-appended trimmed index both keep counting from the prior tenant's
    // value and two tenants of one slot can never share a stamp.
    std::vector<uint32_t> m_InstanceContinuityStamps;
    // Slots whose continuity stamp moved since the last DrainContinuityResetSlots
    // call. Written at the one place the stamp advances, so the queue and the
    // stamps can never disagree about which slots changed.
    std::vector<uint32_t> m_ContinuityResetSlots;
    // Advance one slot's continuity stamp and queue it for the drain above.
    void AdvanceContinuityStamp(uint32_t instanceIndex);
    std::vector<uint32_t> m_FreeMeshSlots;

    // Slots recycled since the last DrainPrevVisibleResetSlots() call (see that
    // method). Populated in AddInstance when it hands a new tenant an index the
    // scene has used before; drained + cleared once per frame by the culling
    // pipeline. m_InstanceSlotHighWater is the max instance-array size ever
    // reached: index < high-water ⇔ the slot was live at some point (so its
    // prevVisible may be dirty and needs reset on reuse); index == high-water is
    // a genuinely fresh slot still holding the buffer's 0xFFFFFFFF first-touch.
    std::vector<uint32_t> m_PrevVisibleResetSlots;
    std::vector<uint32_t> m_ReleaseLog;   // freed slots, oldest first
    uint64_t m_ReleaseLogStart = 0;       // log number of m_ReleaseLog[0]
    /// The most recent releases keep their rows: a consumer whose cursor is older reads false.
    static constexpr uint64_t kReleasedInstanceRetention = 1024u;
    // The row of release n is at n % kReleasedInstanceRetention. Sized once, at construction.
    std::vector<GPUInstance> m_ReleasedInstances = std::vector<GPUInstance>(kReleasedInstanceRetention);
    friend struct GPUSceneTestAccess;
    bool m_ChangedSlotLogEnabled = false;
    std::vector<uint32_t> m_ChangedSlotLog;  // fixed-size ring allocated lazily on EnableChangedSlotLog()
    uint64_t m_ChangedSlotLogStart = 0;      // oldest retained entry index
    uint64_t m_ChangedSlotLogCount = 0;      // monotonic count of recorded slot mutations
    void RecordChangedInstanceSlot(uint32_t instanceIndex);
    void AppendRowBatchChangedSlots(const uint32_t* slots, uint32_t count);
    uint32_t m_InstanceSlotHighWater = 0;

    // The world box by blocks of rows; each mutator notes and applies its rows. The frame-graph build reads it on
    // its thread after the mutators return, and the const getter refits it. m_RowBatchMutex guards the noted
    // faces while the ranges of UpdateInstances run; other mutators note them on the caller's thread.
    mutable InstanceBoundsBlocks m_WorldBounds;
    // The change of a row's box to its block; false for a free slot or an unchanged sphere. Reads only
    // the boxes that Apply and the getter write, so the row phase's ranges call it concurrently.
    bool ClassifyRowBounds(uint32_t instanceIndex, const GPUInstance& oldRow, const GPUInstance& newRow,
                           InstanceBoundsBlocks::BlockChange& change) const;
    void NoteRowBounds(uint32_t instanceIndex, const GPUInstance& oldRow, const GPUInstance& newRow);
    void ApplyWorldBounds();

	    	    // Scene state
	    	    uint32_t m_MaxInstances;
	    	    uint32_t m_MaxMeshes;
	    	    uint32_t m_InstanceCount;
	    	    uint32_t m_MeshCount;

    // Written on the render thread; atomic only so the debug server can read
    // it race-free from its own thread.
    std::atomic<uint64_t> m_InstanceUploadBytesTotal{0};

    // Frame state -- per-slot dirty flags so each frame-in-flight slot gets its own upload
    bool m_InstancesDirtySlots[kMaxFramesInFlight]{};
    bool m_MeshesDirtySlots[kMaxFramesInFlight]{};

    // Latched mesh-table diagnostic: set on the first flush that finds more CPU
    // mesh rows than the declared capacity, so the clamped upload is reported once.
    bool m_MeshCapacityErrorLogged = false;
    // Set by the first row AddInstance refuses. UpdateGPUBuffers clears it when it finds room in a frame that
    // refused no row, so each episode logs once whatever the order of a frame's frees and adds.
    bool m_InstanceRowLimitReported = false;
    // The m_FrameIndex of the last refused row; empty until a row is refused.
    std::optional<uint32_t> m_InstanceRowRefusedFrame;

    // One bit per instance, plus a deduplicated list of nonzero words. Only
    // changed words are visited/cleared; sparse updates neither scan the scene
    // nor copy unchanged neighbours. Each in-flight slot converges separately.
    std::vector<uint64_t> m_InstanceDirtyBits[kMaxFramesInFlight];
    std::vector<uint32_t> m_InstanceDirtyWords[kMaxFramesInFlight];
    std::vector<BufferUpdateRange> m_InstanceUploadRanges;
    std::vector<BufferUpdateRange> m_ScatterHotUploadRanges;
    std::vector<BufferUpdateRange> m_FarSphereUploadRanges;
    // Per slot: the last try to create the far sphere buffer failed and was logged. A success clears it.
    bool m_FarSphereBufferFailureReported[kMaxFramesInFlight]{};
    // A growth of the instance buffers failed and was logged. The next successful growth clears it.
    bool m_InstanceGrowthFailureReported = false;
    // Full-upload override per slot (set for all slots in Initialize so the
    // first upload of each slot is a full one, and by anything that
    // invalidates the whole array wholesale).
    bool m_InstanceDirtyAllSlots[kMaxFramesInFlight]{};
    void MarkInstanceDirtyAllSlots(uint32_t instanceIndex);
    // UpdateInstances' outcome per write from its concurrent row phase: the
    // row's batch key before and after the copy. The serial pass reads it only
    // for the writes the row phase listed as exceptions.
    struct RowWriteOutcome
    {
        uint32_t InstanceIndex = 0;
        uint32_t OldMaterialIndex = 0;
        uint32_t OldMeshIndex = 0;
        uint32_t NewMaterialIndex = 0;
        uint32_t NewMeshIndex = 0;
        bool OldMirrored = false;
        bool NewMirrored = false;
        bool OldSkinned = false;
        bool NewSkinned = false;
    };
    std::vector<RowWriteOutcome> m_RowWriteOutcomes;
    void CopyInstanceRows(std::span<const InstanceWrite> writes, size_t begin, size_t end);
    // Debug builds: asserts no instance index appears twice in one batch.
    void AssertEachRowWrittenOnce(std::span<const InstanceWrite> writes);
    // Set while UpdateInstances copies rows on other threads; every other row
    // mutator asserts it is clear, because a concurrent writer would race the copy.
    std::atomic<bool> m_RowBatchInFlight{false};
    // UpdateInstances' merge point for its concurrent ranges: each range
    // appends the dirty words it listed (staged kRowBatchWordStage at a time),
    // the writes it could not finish (an index past the scene, or a changed batch key or
    // skin palette reading), whether any row changed, and its change of the world box.
    static constexpr uint32_t kRowBatchWordStage = 256u;
    void AppendRowBatchWords(uint32_t slot, const uint32_t* words, uint32_t count);
    // A range stages up to this many block changes of the world box, one per run of rows in a block.
    static constexpr uint32_t kRowBatchBoundsStage = 64u;
    void StageRowBatchBounds(InstanceBoundsBlocks::BlockChange* stage, uint32_t& count,
                             const InstanceBoundsBlocks::BlockChange& change);
    std::mutex m_RowBatchMutex;
    std::vector<size_t> m_RowBatchExceptions;
    bool m_RowBatchAnyChanged = false;
    // Debug builds' once-per-row check in UpdateInstances: the batch number
    // that last wrote each instance row (O(writes), no allocation once grown).
    // Present in every configuration so the class layout never depends on NDEBUG.
    std::vector<uint32_t> m_RowBatchStamp;
    uint32_t m_RowBatchNumber = 0;
    bool m_InstancesDirty;
    bool m_MeshesDirty;
    uint32_t m_FrameIndex;
    uint32_t m_FrameSlot;
    uint32_t m_FramesInFlight;
    // GPU-content generation (see GetContentEpoch): bumped per slot flush and
    // per buffer (re)creation, never reset.
    uint64_t m_ContentEpoch = 0;
    // Read once from GE_SCATTER_COMPACT (default on). Gates the whole scatter-
    // hot mirror machinery (m_ScatterHot, the per-frame buffers, its upload,
    // and its RG import) so GE_SCATTER_COMPACT=0 reproduces the pre-lever
    // behaviour byte-for-byte for A/B benching.
    //
    // Request vs active: this flag is GPUScene's INDEPENDENT read of the env
    // var. GPUDrawStreamBuilder reads the same var separately to pick the
    // scatter pipeline variant. Under a stable environment the two agree. They
    // diverge only on a compact-shaderpkg staging gap: the builder falls back to
    // the full-fat pipeline (binds the 240 B instance buffer) while this flag
    // stays true, so the mirror is maintained + uploaded but unused. That is
    // intentional — GetInstanceUploadBytesTotal counts the mirror's bytes
    // regardless of which pipeline consumes it; the fetch is simply not
    // coalesced that session (correct, just not the fast path).
    bool m_ScatterHotEnabled;
    GPUSceneFrameResources m_Frames[kMaxFramesInFlight];
    // Slot buffers that a growth replaced. The passes that the frame declared before the growth and the frames in
    // flight still read them. The queue ticks at most once per device frame, when the device frame slot changes.
    RetiredBufferQueue m_RetiredSlotBuffers;
    DeviceFrameCounter m_DeviceFrames;
    uint64_t m_RetiredSlotBuffersFrame = 0;

    // Pipeline handles
    PipelineHandle m_CullingPipeline;
    ComputePipelineId m_CullingPipelineId{};
    bool m_CullingPipelineCreationAttempted = false;
    bool m_CullsOnGpu = false;
    // Per-N cascade culling PSO variants (indices 2..kMaxViewsPerCullingDispatch).
    // Index 1 mirrors `m_CullingPipeline` for symmetry but stays
    // INVALID_PIPELINE_HANDLE so single-view callers continue using the
    // existing N=1 PSO without lazy-compiling a second copy.
    PipelineHandle m_CascadeCullingPipelines[kMaxViewsPerCullingDispatch + 1] = {};
    bool m_CascadeCullingPipelineAttempted[kMaxViewsPerCullingDispatch + 1] = {};
    // Bit N set: the N-view variant is asked for at creation and after a device rebuild. The engine's
    // default sun casts four cascades (the light's and the shadow node's defaults).
    uint32_t m_CascadeViewCountsAskedFor = 1u << kMaxViewsPerCullingDispatch;
    // Shared SPIR-V bytes for frustum_culling.comp. Loaded once on first
    // PSO compile; reused by all per-N variants (the bytes are identical;
    // only the spec-const value differs).
    std::shared_ptr<const std::vector<uint8_t>> m_CullingShaderBytes;
    bool m_CullingShaderLoadFailureLogged = false;
    // The transient set description of each culling dispatch, made once. Every per-N variant uses its layout.
    const DescriptorSetDesc m_CullingSetDesc;

    // Helper methods
    void CreateBuffers();
    // Creates the slot's instance and scatter-hot buffers at the slot's instanceCapacity, and its far sphere buffer
    // once a row holds a far sphere.
    void CreateInstanceBuffers(uint32_t slot);
    // Creates the slot's far sphere buffer at the slot's instanceCapacity.
    void CreateFarSphereBuffer(uint32_t slot);
    // Replaces the current slot's instance buffers with ones that hold rowCount rows
    // (the next power of two, at most m_MaxInstances) and marks the slot for a full upload.
    // The old buffers go to m_RetiredSlotBuffers. False when the device cannot allocate the new
    // buffers: the slot then has no buffers and keeps its old capacity, and the next upload tries again.
    bool GrowInstanceBuffers(uint32_t rowCount);
    void UpdateGPUBuffers();
    bool EnsureCullingShaderBytes();
    // Invalid until the shader bytes load.
    ComputePipelineId InternCullingPipeline();
    // The culling pipeline that culls `viewCount` views in one dispatch. Invalid until the shader bytes load.
    ComputePipelineId InternCullingPipelineOfViewCount(uint32_t viewCount);
    void CreateCullingPipeline();
    // True when the views cull on the GPU, the device builds a request off this thread and the culling
    // package resolves.
    bool AsksForCullingPipelinesAhead();
    // Asks the device for the single-view culling pipeline and for each view-count variant in
    // m_CascadeViewCountsAskedFor.
    void RequestCullingPipeline();
    void AskForCascadeCullingPipeline(uint32_t viewCount);
    PipelineHandle GetOrCreateCascadeCullingPipeline(uint32_t viewCount);
    // Shared implementation for ScheduleCullingPassForRange (viewCount=1) and
    // ScheduleCullingPassForCascadeGroup (viewCount=N). `sliceOffsetsElements`
    // must point to at least `viewCount` entries; the rest are zeroed.
    void ScheduleCullingPassImpl(RenderGraph::RGFrame& frame, const GPUSceneFrameRG& sceneRG,
                                 RenderGraph::RGBuffer visibility, uint32_t visibilityTotalBytes,
                                 PipelineHandle pipeline,
                                 const uint32_t* sliceOffsetsElements, uint32_t viewCount,
                                 uint32_t firstInstance, uint32_t instanceCount,
                                 const GPUCullingData& cullingData, const CullDeformationMargins& margins,
                                 uint64_t sliceStableKey);
    // The lowest free slot, or m_Instances.size() when no slot is free.
    uint32_t AllocateInstanceSlot();
    uint32_t AllocateMeshSlot();
    // Logs the first row AddInstance refuses in an episode (see m_InstanceRowLimitReported).
    void ReportInstanceRowLimit();
    void FreeMeshSlot(uint32_t slot);
};

/**
 * @brief GPU Scene Factory
 *
 * Factory for creating GPU scene instances with different configurations.
 */
class GPUSceneFactory
{
  public:
    // Create scene for different use cases
    static std::unique_ptr<GPUScene> CreateLargeScene(IDevice* device);  // 1M+ instances
    static std::unique_ptr<GPUScene> CreateMediumScene(IDevice* device); // 100K instances
    static std::unique_ptr<GPUScene> CreateSmallScene(IDevice* device);  // 10K instances

    // Create scene with custom parameters
    static std::unique_ptr<GPUScene> CreateCustomScene(IDevice* device,
                                                       uint32_t maxInstances,
                                                       uint32_t maxMeshes);
};

} // namespace Rendering
} // namespace GameEngine
