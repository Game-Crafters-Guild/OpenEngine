#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/ScopedSubscription.h"
#include "Types/Types.h"
#include "AssetCore/GUID.h"
#include "SceneBvh/ThreadedBvhPool.h"
#include "Engine/Rendering/DDGISkinnedGeometry.h"
#include "Engine/Rendering/DDGITraceFrame.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Rendering/Core/Handle.h"
#include "SceneBvh/TlasPacker.h"
#include "SceneBvh/UberMaterial.h"

namespace GameEngine
{
struct Mesh;
class Asset;

namespace Rendering
{
class GPUScene;
struct GPUInstance;
class IDevice;
struct ShaderMeta;
struct TlasInstanceData;
namespace RenderGraph
{
class RGFrame;
struct RGBuffer;
}
}  // namespace Rendering
}  // namespace GameEngine

namespace GameEngine::Engine::Renderer
{
class MaterialSystem;
class DDGIMaterialMapAtlas;
class SceneAccelerationStructureService;
struct ExtractedLight;

/// Reflected compute pipeline state cached by DDGI and GI reference features.
struct DDGIComputeKernel
{
    DDGIComputeKernel();
    ~DDGIComputeKernel();
    DDGIComputeKernel(DDGIComputeKernel&&) noexcept;
    DDGIComputeKernel& operator=(DDGIComputeKernel&&) noexcept;
    DDGIComputeKernel(const DDGIComputeKernel&) = delete;
    DDGIComputeKernel& operator=(const DDGIComputeKernel&) = delete;

    Rendering::ComputePipelineId PipelineId{};
    std::unique_ptr<Rendering::ShaderMeta> Meta;
    Rendering::DescriptorSetLayoutDesc Set0Layout{};
    bool LoadAttempted = false;
};

/// Loads a compute shader package once and interns its pipeline and set-0 layout on `device`.
bool LoadDDGIComputeKernel(Rendering::IDevice* device, const char* shaderPkgPath,
                           DDGIComputeKernel& out, const char* debugName);

/// Maximum analytic lights packed into a DDGI / GI reference DDGILightBuffer.
inline constexpr uint32_t kDDGIMaxPackedLights = 256u;

/// std430 packed light record matching Includes/light_packed_fields.glsl (144 bytes).
struct DDGIPackedLightGpu
{
    uint32_t Type = 0u;
    uint32_t CastsShadows = 0u;
    uint32_t AreaShape = 0u;
    uint32_t CastsLight = 1u;
    Mathematics::Vector3 PositionWS{0.0f, 0.0f, 0.0f};
    float Range = 0.0f;
    Mathematics::Vector3 DirectionWS{0.0f, 0.0f, 0.0f};
    float Intensity = 0.0f;
    Mathematics::Vector3 Color{0.0f, 0.0f, 0.0f};
    float AreaWidth = 1.0f;
    float AreaHeight = 1.0f;
    float AreaRadius = 0.5f;
    float Decay = 2.0f;
    float SpotCosInner = 1.0f;
    float SpotCosOuter = 1.0f;
    float FogContribution = 1.0f;
    float FogDensityBoost = 0.0f;
    float FogOriginFade = 0.2f;
    Mathematics::Vector3 AreaRightWS{1.0f, 0.0f, 0.0f};
    float FogAnisotropy = 0.25f;
    Mathematics::Vector3 AreaUpWS{0.0f, 1.0f, 0.0f};
    float FalloffMode = 0.0f;
    int32_t ShadowSlot = -1;
    int32_t ShadowSlotReserved[3] = {-1, -1, -1};
};
static_assert(sizeof(DDGIPackedLightGpu) == 144u,
              "DDGIPackedLightGpu must match Includes/light_packed_fields.glsl");

/// Packs one world-space extracted light into the DDGILightBuffer record layout.
DDGIPackedLightGpu PackDDGIExtractedLight(const ExtractedLight& in);

/// Packs analytic world lights (Directional, Point, Spot, Area) into DDGILightBuffer bytes,
/// excluding DDGI sphere proxies (type 3) and volume lights (type 5).
void PackDDGIAnalyticLights(std::span<const ExtractedLight> lights, std::vector<uint8_t>& outBytes,
                            uint32_t& outLightCount);

/// Builds the hardware-ray-query TLAS instance rows for all static and skinned instances
/// admitted by DDGITracesInstance whose BLAS is ready.
void BuildDDGITlasInstanceRows(std::span<const Rendering::GPUInstance> instances,
                               const SceneAccelerationStructureService& sceneAS,
                               std::span<const DDGISkinnedGeometry::SkinnedTlasRow> skinnedRows,
                               std::vector<Rendering::TlasInstanceData>& outRows);

/// Whether the DDGI lanes trace `instance`. A shadows-only instance
/// (Rendering::kInstanceFlagShadowsOnly) is a shadow proxy for geometry another
/// renderer draws, and that geometry already bounces and occludes indirect light:
/// tracing the proxy as well would count it twice.
bool DDGITracesInstance(const Rendering::GPUInstance& instance);

/// 6-bit GI TLAS visibility masks mirrored in Includes/ddgi_hit_shade.glsl (new classes take spare bit 6 or 7).
inline constexpr uint32_t kGITraceMaskStatic  = 1u << 0;  // 0x01
inline constexpr uint32_t kGITraceMaskMover   = 1u << 1;  // 0x02
inline constexpr uint32_t kGITraceMaskSkinned = 1u << 2;  // 0x04
inline constexpr uint32_t kGITraceMaskGlass   = 1u << 3;  // 0x08 (kInstanceFlagTransmissive)
inline constexpr uint32_t kGITraceMaskFoliage = 1u << 4;  // 0x10 (MaterialAlphaMode::Mask)
inline constexpr uint32_t kGITraceMaskTerrain = 1u << 5;  // 0x20 (terrain trace-scene tiles)

/// High-byte customIndex tag for terrain BLAS tiles; bits 8..15 hold ring index and bits 0..7 hold slot index.
inline constexpr uint32_t kGITerrainCustomIndexTag = 0x00FF0000u;

/// True when a TLAS hit customIndex encodes a terrain BLAS tile rather than a GPUScene instance slot.
inline constexpr bool IsGITerrainCustomIndex(uint32_t customIndex) noexcept
{
    return (customIndex & kGITerrainCustomIndexTag) == kGITerrainCustomIndexTag;
}

// Composite ray-query cull masks: emitter-proxy shadow rays read kGIRayMaskOpaqueShadow (skips glass),
// and gi_cache_shade.comp bounce rays use the gather mask (0x3F). Probe and classify rays trace 0xFFu;
// kGIRayMaskProbe currently has no production reader.
inline constexpr uint32_t kGIRayMaskProbe =
    kGITraceMaskStatic | kGITraceMaskGlass | kGITraceMaskFoliage | kGITraceMaskTerrain;  // 0x39
inline constexpr uint32_t kGIRayMaskGather = 0x3Fu;
inline constexpr uint32_t kGIRayMaskOpaqueShadow =
    kGITraceMaskStatic | kGITraceMaskMover | kGITraceMaskSkinned | kGITraceMaskFoliage | kGITraceMaskTerrain;  // 0x37

/// Classifies a traced `instance` into its 6-bit GI TLAS mask: glass > skinned > foliage > mover > static.
uint32_t ClassifyGITraceMask(const Rendering::GPUInstance& instance, bool isMover, bool isFoliage);

/// The mesh index whose plan slot an instance of `meshIndex` traces: a derived mesh row
/// (MeshGPURegistry::AcquireDerivedRow) draws its source's geometry, so it takes its source's index from
/// `sourceByDerivedIndex` (MeshGPURegistry::ForEachDerivedRowSource); every other row takes its own.
uint32_t DDGIPlanMeshIndex(const FlatMap<uint32_t, uint32_t>& sourceByDerivedIndex, uint32_t meshIndex);

// CPU-built scene geometry for the DDGI SOFTWARE trace lane
// (Shaders/ddgi_trace_sw.comp) — the portable counterpart of
// SceneAccelerationStructureService, which serves the hardware ray-query lane.
// Where that service pools per-mesh VkAccelerationStructures and hands out
// device addresses, this one pools per-mesh SceneBvh::ThreadedBvh trees into
// four flat SSBOs plus one packed material/instance/TLAS buffer, all of which
// a plain compute shader can walk with no ray-query, no buffer_reference and
// no int64 support.
//
// Both lanes trace the instances that DDGITracesInstance keeps, skinned ones included (each lane
// re-poses them every tick), with the instance's sector composed into its world matrix.
//
// PER-INSTANCE MATERIALS. One BLAS per mesh, shared by every instance of it;
// the material a hit shades with rides on the INSTANCE record (TlasPacker.h
// slot 15) rather than on the shared BLAS's triangle table, so a mesh drawn
// twice with two different materials costs one BVH build and still shades each
// instance with its own albedo and emission — the same keying the hardware lane
// gets for free from GPUInstance.materialIndex. Uber materials are deduplicated
// by content into one table, so N instances of one material cost one row.
//
// V1 SCOPE — all real simplifications, not oversights:
//   * PARTIAL material record. Of the reference record's map slots only base
//     colour and emissive are filled (DDGIMaterialMapAtlas);
//     normal/roughness/metalness/alpha stay at -1, as they feed the reference's
//     spectral path tracer, not diffuse GI.
//   * SYNCHRONOUS rebuild. The expensive part (per-mesh BVH construction) is
//     already parallel via ThreadedBvhBuilder::BuildMany; the scheduling
//     around it is not. There is no multi-frame job/completion-token state
//     machine, because unlike the hardware lane there is no GPU command whose
//     execution has to be confirmed before the data may be dereferenced.
//   * NO refit. SceneBvh::ThreadedBvhRefit stays unconsumed: the only thing
//     that would move vertices after upload is skinning, which the instance
//     filter excludes outright.
//
// THREE UPDATE PATHS. Material values patch the existing material records via
// ordered GPU copies. Moving an object is the common case and does not touch a
// single BVH: the trees are in LOCAL space and the instance record carries the
// world transform, so a transform-only change re-packs the TLAS and re-uploads
// one buffer, reusing the pooled node/triangle/vertex buffers untouched. Only a
// change to the mesh set, a mesh's content, the material-table layout or its
// map bindings costs the full rebuild. Structure, transforms and material
// values are tracked separately (see SweepScene) and gated differently.
class DDGISceneService
{
  public:
    // `mapAtlas` supplies each material's base-colour and emissive atlas layers
    // and the uv transform they share; it must outlive this service and must be
    // refreshed before Tick each frame, since its layout epoch is one of Tick's
    // change signals.
    DDGISceneService(Rendering::IDevice* device, Rendering::MeshGPURegistry* meshRegistry,
                     Rendering::GPUScene* gpuScene, MaterialSystem* materials,
                     const DDGIMaterialMapAtlas* mapAtlas);
    ~DDGISceneService();
    DDGISceneService(const DDGISceneService&)            = delete;
    DDGISceneService& operator=(const DDGISceneService&) = delete;

    // One call per app frame. Cheap on a quiet frame: an epoch compare against
    // GPUScene's content epoch, the material content epoch and the mesh
    // registry's reload signal short-circuits everything else, exactly like
    // DDGIProbeFeature's own TLAS gate.
    //
    // When something did move, the sweep re-derives the participating set and
    // hashes it, structure and transforms separately.
    //
    // A STRUCTURAL change (mesh set, mesh content, material-table layout, or which of
    // those an instance references) restarts an idle timer and rebuilds only
    // once the observation has held still for kStructuralIdleGateMs — so
    // dragging a new object into the scene costs one BVH build when the drag
    // stops, not one per frame. Mirrors DDGIProbeFeature::kStructuralIdleGateMs,
    // same value for the same reason.
    //
    // A TRANSFORM-ONLY change is NOT idle-gated: it costs a TLAS re-pack and
    // one buffer upload, and gating it would mean a moving occluder's GI shadow
    // stays behind the occluder for as long as it keeps moving — the very case
    // the cheap path exists to serve.
    //
    /// Advances the software trace scene for `frameSector`; returns true when buffers or material patches updated.
    bool Tick(float deltaTimeSeconds, const Mathematics::Vector3Int& frameSector = {});

    // Submit material-value patches through the frame's upload ring and an
    // ordered GPU copy, never by overwriting an in-flight buffer on the CPU.
    // The software classify/trace passes must read the same imported buffer.
    // False means upload allocation failed; keep the pending values and retry.
    bool DeclareMaterialUploads(Rendering::RenderGraph::RGFrame& frame,
                                Rendering::RenderGraph::RGBuffer packedScene);

    // Everything ddgi_trace_sw.comp needs to bind and address the scene.
    // Invalid until the first successful rebuild, and again after a rebuild
    // that found no participating geometry.
    // One skinned instance's pooled BVH range for the per-tick GPU refit —
    // matched by (SkinnedRuntimeId, GpuMeshIndex) against DDGISkinnedGeometry's
    // posed buffers. Vertex fields are pool-space record indices.
    struct SkinnedRefitRange
    {
        uint32_t SkinnedRuntimeId = 0;
        uint32_t GpuMeshIndex = 0;
        uint32_t NodeBegin = 0;
        uint32_t NodeCount = 0;
        uint32_t VertexBegin = 0;
        uint32_t VertexCount = 0;
    };
    const std::vector<SkinnedRefitRange>& GetSkinnedRefitRanges() const
    {
        return m_SkinnedRefitRanges;
    }

    struct SceneBuffers
    {
        Rendering::BufferHandle PackedScene{};  // uber materials | instances | TLAS (float)
        Rendering::BufferHandle Nodes{};
        Rendering::BufferHandle TriangleIndices{};
        Rendering::BufferHandle TriangleMaterials{};
        Rendering::BufferHandle VertexData{};

        uint64_t PackedSceneBytes      = 0;
        uint64_t NodesBytes            = 0;
        uint64_t TriangleIndicesBytes  = 0;
        uint64_t TriangleMaterialsBytes = 0;
        uint64_t VertexDataBytes       = 0;

        // Shader uSwScene lanes: TLAS node count, and the float-element
        // offsets of the instance and TLAS tables inside PackedScene.
        uint32_t TlasNodeCount = 0;
        uint32_t InstanceBase  = 0;
        uint32_t TlasBase      = 0;

        bool IsValid() const
        {
            return PackedScene.IsValid() && Nodes.IsValid() && TriangleIndices.IsValid() &&
                   TriangleMaterials.IsValid() && VertexData.IsValid() && TlasNodeCount > 0;
        }
    };
    const SceneBuffers& GetSceneBuffers() const { return m_Buffers; }

    /// Total live device bytes owned by the software BVH/TLAS buffers (0 when empty or released).
    uint64_t GetSoftwareSceneMemoryBytes() const
    {
        return m_Buffers.PackedSceneBytes + m_Buffers.NodesBytes + m_Buffers.TriangleIndicesBytes +
               m_Buffers.TriangleMaterialsBytes + m_Buffers.VertexDataBytes;
    }

    // Instances that survived the filter AND resolved to real geometry in the
    // most recent rebuild. Zero with valid-looking buffers means every
    // candidate mesh was still streaming in.
    uint32_t GetParticipatingInstanceCount() const { return m_ParticipatingInstanceCount; }

  private:
    friend struct DDGISceneServiceTestAccess;
    // One mesh the participating instances reference, resolved down to its CPU
    // geometry. Weak: the plan must not keep a model in memory, and the service
    // is not ticked while no volume is enabled. A rebuild locks it.
    struct ResolvedMesh
    {
        uint32_t GpuMeshIndex = 0;
        std::weak_ptr<const GameEngine::Mesh> Geometry;
        // Material slot this mesh's pooled BLAS stamps onto its triangles: the
        // first participant's. Only reached by an instance that declares no
        // material of its own, which this service never emits — it is the
        // shared BLAS's honest default, not a fallback path.
        uint32_t DefaultMaterialSlot = 0;
        uint64_t ContentHash = 0;
        // Non-zero marks a per-INSTANCE slot for a skinned instance (skeleton
        // runtimeId): its pooled BVH range is refitted to the live pose each
        // solve tick (ddgi_bvh_refit.comp) instead of shared across instances.
        uint32_t SkinnedRuntimeId = 0;
    };

    struct Participant
    {
        Mathematics::Matrix4x4 WorldFromLocal{};
        uint32_t GpuMeshIndex = 0;
        uint32_t PlanMeshSlot = 0;  // index into m_PlanMeshes
        uint32_t MaterialSlot = 0;  // index into m_PlanMaterials
        // Mirrors GPUInstance flag bit 6: this instance's emissive is published
        // as a DDGI sphere-proxy light, so the software lane must exclude it
        // from per-hit emissive exactly as the hardware lane does.
        bool GIEmitter = false;
        // Mirrors GPUInstance flag bit 12: the material draws both faces, so the
        // software classify reads its back faces as the hardware lane does.
        bool DoubleSided = false;
    };

    // Structure covers geometry, table layout, bindings and slot assignments.
    // Transforms tracks instance matrices; Full also includes material values.
    // Equal structure and transforms permit a material-only patch.
    struct PlanHashes
    {
        uint64_t Structure = 0;
        uint64_t Transforms = 0;
        uint64_t Full      = 0;
    };

    // Rebuilds m_PlanMeshes/m_PlanParticipants relative to `frameSector` and returns its hashes.
    PlanHashes SweepScene(const Mathematics::Vector3Int& frameSector);

    // Logs a Warning the first time `gpuMeshIndex` fails to resolve to traceable geometry, with its registry key
    // and `failure`; later failures of the same row stay silent for the life of the service.
    void WarnUntracedRowOnce(uint32_t gpuMeshIndex, const GUID& keyGuid, uint32_t keySubmesh,
                             std::string_view failure);

    // Builds every plan mesh's BVH, pools them, packs the TLAS and uploads
    // everything. Returns false, and changes nothing, when a mesh of the plan
    // has left memory since the sweep.
    bool RebuildFromPlan();

    // The transform-only path: re-packs the TLAS and instance records against
    // the BLAS pool the last full rebuild produced and re-uploads only the
    // packed-scene buffer. Returns false when the cached pool cannot serve the
    // current plan, in which case the caller must fall back to a full rebuild.
    bool RepackInstancesFromPlan();
    bool QueueMaterialUpdatesFromPlan();

    // One TlasInstance per participant that resolved to a non-empty BLAS,
    // reading its range and local bounds out of the parallel per-plan-mesh
    // arrays a build (or the cache) supplies.
    std::vector<SceneBvh::TlasInstance> BuildTlasInstances(
        const std::vector<SceneBvh::PooledBvhRange>& ranges,
        const std::vector<Mathematics::AABB>& localBounds) const;

    // Retires every live buffer (deferred destroy) and clears m_Buffers.
    void ReleaseBuffers();
    // Retires whatever `buffer` held, then creates a fresh device-local buffer
    // of `bytes` and uploads `data` into it. Returns false (leaving the handle
    // invalid) on any failure.
    bool UploadBuffer(Rendering::BufferHandle& buffer, const void* data, uint64_t bytes,
                      const char* debugName);

    Rendering::IDevice* m_Device               = nullptr;
    Rendering::MeshGPURegistry* m_MeshRegistry = nullptr;
    Rendering::GPUScene* m_GpuScene            = nullptr;
    MaterialSystem* m_Materials                = nullptr;
    const DDGIMaterialMapAtlas* m_MapAtlas = nullptr;

    // Unsubscribes on destruction; safe even if the registry died first.
    ScopedSubscription m_ReloadSubscription;
    // Bumped by the registry's reload notification, which is required to be
    // wait-free — so the callback does nothing but this store, and the sweep
    // folds the counter into its hash.
    std::atomic<uint64_t> m_ReloadCounter{0};

    // Cheap change signals, compared before any sweep work happens.
    uint64_t m_LastSceneEpoch    = 0;
    uint64_t m_LastMaterialEpoch = 0;
    uint64_t m_LastReloadCounter = 0;
    uint64_t m_LastAtlasLayoutEpoch = 0;
    bool m_HaveEpochs            = false;

    PlanHashes m_Observed{};      // hashes of the most recent sweep
    uint64_t m_BuiltHash      = 0;  // full hash the current buffers were built from
    uint64_t m_BuiltStructure = 0;  // structure hash the cached BLAS pool was built from
    uint64_t m_BuiltTransforms = 0;
    float m_IdleTimerMs       = 0.0f;

    // Sweep output, retained between the observation and the gate firing. Its
    // meshes are weak, so a mesh can leave memory before the gate fires.
    std::vector<ResolvedMesh> m_PlanMeshes;
    std::vector<SkinnedRefitRange> m_SkinnedRefitRanges;  // rebuilt with the plan
    std::vector<Participant> m_PlanParticipants;
    // Uber materials the participants shade with, deduplicated by content so a
    // scene of one material and a thousand instances packs one row.
    std::vector<SceneBvh::UberMaterial> m_PlanMaterials;
    std::vector<SceneBvh::UberMaterial> m_BuiltMaterials;
    std::vector<SceneBvh::UberMaterial> m_PendingMaterials;
    // Rebuilt every sweep: gpuMeshIndex -> index into m_PlanMeshes, or a
    // not-resolvable marker so the second instance of a mesh that is still
    // streaming in does not repeat the asset lookup.
    FastHashMap<uint32_t, uint32_t> m_PlanMeshSlotByGpuIndex;
    // Content hash of a baked uber material -> its slot in m_PlanMaterials.
    // Multi-mapped: a bucket is scanned with an exact byte compare, so a hash
    // collision costs a comparison rather than two materials merging.
    std::unordered_multimap<uint64_t, uint32_t> m_PlanMaterialSlotByHash;
    // Mesh rows whose resolve failure WarnUntracedRowOnce has reported.
    FlatSet<uint32_t> m_WarnedUntracedRows;

    // What the last full rebuild left behind for the transform-only path to
    // re-pack against: where each plan mesh's BLAS sits in the (unchanged)
    // node buffer, and its local-space bounds. Both are properties of the
    // TREES, which live in local space — which is exactly why moving an
    // instance cannot invalidate either. Indexed by plan mesh slot, and only
    // trustworthy while m_BuiltStructure matches the current sweep.
    std::vector<SceneBvh::PooledBvhRange> m_BuiltBlasRanges;
    std::vector<Mathematics::AABB> m_BuiltLocalBounds;

    SceneBuffers m_Buffers{};
    DDGITraceFrame m_TraceFrame{};
    uint32_t m_ParticipatingInstanceCount = 0;

    // A rebuild replaces every buffer while a previously submitted trace
    // dispatch may still hold descriptors pointing at the old ones, so the
    // superseded handles are retired against a tick clock rather than
    // destroyed on the spot — same hazard and same fix as
    // DDGIProbeFeature::m_RetiredInstanceBuffers.
    struct RetiredBuffer
    {
        Rendering::BufferHandle Buffer{};
        uint64_t FrameStamp = 0;
    };
    std::vector<RetiredBuffer> m_RetiredBuffers;
    uint64_t m_FrameClock = 0;
};

}  // namespace GameEngine::Engine::Renderer
