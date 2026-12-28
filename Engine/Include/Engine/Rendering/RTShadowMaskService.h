#pragma once

#include "Components/Rendering/PostProcessEffects/ShadowSettingsEffect.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include "Engine/Rendering/ConfirmTokenPool.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Engine/Rendering/TlasInstanceUploadRing.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Types/FlatMap.h"

namespace GameEngine::Rendering
{
class GPUScene;
class IDevice;
struct CameraData;
struct GPUInstance;
struct ViewDesc;
struct ShaderMeta;
namespace RenderGraph
{
class RGFrame;
}
}  // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{
struct TerrainShadowMap;
class RenderServices;

// Ray-query shadow-mask prototype (DirectionalShadowMode::RayTraced, default
// Cascades): a client of the shared SceneAccelerationStructureService,
// holding its own TlasSlotHandle (a cast-shadow-only instance set) over
// the service's shared BLAS pool. Rebuilt per frame from
// GPUScene's CPU instance mirror. While every world's mode is Cascades this
// service is never created and no pass is declared — the shipping path is
// untouched. It claims the shared pool (holds a TLAS channel) only on frames
// some world asks for RayTraced; the first frame none does, TickInactive
// releases the channel and its TLAS. The BLAS pool stays with the shared
// service, which keeps it through a quick re-enable (only the TLAS rebuilds)
// and purges it once no consumer has claimed it for a while — see
// SceneAccelerationStructureService::BeginFrame.
//
// Prototype scope (deliberate, per the shadow-future investigation):
//  - skinned meshes and instances excluded (no post-skin vertex buffer);
//    under the flag their sun shadow disappears — an enumerated A/B diff
//  - CBT terrain absent from the TLAS by construction (procedural, never in
//    GPUScene); its shadow comes from its clearance map (DeclareMaskPass)
//  - instances keep 32-bit world matrices (ComposeTracedInstanceMatrix at
//    sector (0,0,0)); one with a value that is not finite, negative radius, or
//    reaches kMaxTracedInstanceUnits in its matrix or radius is skipped as degenerate
//  - TLAS instance array is CPU-written v0; the compute writer over the
//    instance SSBO arrives with mover epochs (G2)
//  - BLAS compaction not yet implemented (tracked follow-up)
class RTShadowMaskService
{
  public:
    // `sceneAS` is owned by the caller (RenderServices) and must outlive
    // this service; it is shared with every other ray-query consumer.
    RTShadowMaskService(SceneAccelerationStructureService* sceneAS,
                        Rendering::GPUScene* gpuScene);
    ~RTShadowMaskService();
    RTShadowMaskService(const RTShadowMaskService&)            = delete;
    RTShadowMaskService& operator=(const RTShadowMaskService&) = delete;

    // Per-frame entry, once per app frame after the pool's BeginFrame. Claims pending BLAS builds and refreshes the TLAS rows
    // when `casterEpoch` (the combined caster-content version), a newly Ready BLAS or the pool's BLAS address epoch changes.
    // A refresh with byte-identical instance records declares no TLAS build; with no change and no pending build, no pass.
    void Schedule(Rendering::RenderGraph::RGFrame& frame, uint64_t casterEpoch);

    // Called once per app frame instead of Schedule while no world is in RayTraced mode. The first call releases the
    // TLAS channel and the TLAS; later calls do nothing. The next Schedule claims the channel and builds the TLAS again.
    void TickInactive();

    // After an in-place device rebuild: forgets the dead samplers without destroying them and invalidates the TLAS
    // content, so the next Schedule rebuilds the TLAS and the next mask pass creates the samplers. The channel stays claimed.
    void OnDeviceRebuilt();

    // True when the mask pass may consume the TLAS on `frame`: confirmed built
    // content exists or Schedule declared a TLAS build on `frame`. Stays false
    // during bring-up, after failed prep, and in GE_RT_SHADOW_MASK_BLAS_ONLY.
    bool CanDeclareMaskPass(const Rendering::RenderGraph::RGFrame& frame) const;

    // Declare the per-view ray-query mask pass (G1): full-res R8 (1 = lit),
    // traced from the single-sample `depth` toward `lightDirTowardLightWS`
    // (normalized, surface->light). Returns the mask texture (persistent pool
    // import keyed on viewId) or invalid when the pass cannot run — callers
    // must then keep the cascade path (fail-visible fallback, never a dropped
    // shadow term). `cam` supplies proj/view for the reverse-Z LH
    // reconstruction; `maxShadowDistance` mirrors the cascade early-out.
    //
    // `lightAngularDiameterDegrees` is the authored Light::ShadowAngularDiameter
    // (full disc, degrees): the ray is cone-jittered inside its half-angle for
    // soft shadows, 0 = hard. `accumulatesHistory` is true only for a view whose
    // AA resolve integrates many frames (TAA); the per-frame cone jitter then
    // advances so TAA resolves it. Any other view keeps a frame-stable dither
    // that the spatial denoise resolves, so it never shimmers. `quality` picks
    // the ray budget: Performance = 1 ray + the full denoise footprint, Quality =
    // 4 rays on a per-pixel R2 sequence + a tightened denoise footprint.
    //
    // `view` is the view's description: the rays hit only the casters that its cascade slices
    // draw (its world, its active render layers, and what the Scene View eye hides in the Scene View).
    //
    // `terrainShadow` (nullable) is the terrain's clearance map published for this view this
    // frame: the terrain is not in the TLAS, so each pixel also reads the map, and is lit only
    // where both see the sun. The map holds the sun's central direction, so the terrain's edge is
    // hard in this mode.
    Rendering::RenderGraph::RGTexture DeclareMaskPass(
        Rendering::RenderGraph::RGFrame& frame, uint32_t viewId,
        Rendering::RenderGraph::RGTexture depth, const Rendering::CameraData& cam,
        const Mathematics::Vector3& lightDirTowardLightWS, float maxShadowDistance, float distanceFadeFraction,
        float lightAngularDiameterDegrees, bool accumulatesHistory,
        Components::RayTracedShadowQuality quality, const Rendering::ViewDesc& view,
        const TerrainShadowMap* terrainShadow);

    // Resolve this view's authored settings and contribute the ray-traced term to its world pass.
    Rendering::MaterialKeyword ContributeWorldPass(
        RenderServices& services, Rendering::RenderGraph::RGFrame& frame, uint32_t viewId,
        Rendering::RenderGraph::RGTexture depth, const Rendering::CameraData* camera,
        bool canDeclare, bool transmissiveOnly, Rendering::RenderGraph::RGTexture& mask,
        Rendering::MaterialKeyword keywords);

    // Diagnostics for tests / status queries.
    uint32_t GetBlasCount() const;
    uint32_t GetLastTlasInstanceCount() const { return m_LastInstanceCount; }

  private:
    friend struct RTShadowMaskServiceTestAccess;

    struct DenoiseKernel
    {
        int Radius;
        float SpatialSigma;
    };

    // Resolves the spatial denoise radius and Gaussian sigma in texels for the sun disc.
    static DenoiseKernel ResolveDenoiseKernel(float lightAngularDiameterDegrees, bool highQuality);

    // The matrix the mask pass rebuilds a pixel's world position and ray origin with: the rotation of the
    // inverse view and the camera's stored eye rounded once to fp32, the 32-bit world frame of the TLAS instances
    // (ComposeTracedInstanceMatrix at sector (0,0,0)).
    static Mathematics::Matrix4x4 WorldFromView(const Rendering::CameraData& camera);

    void LoadMaskShader();
    void LoadDenoiseShader();
    // Declares the plane-aware spatial denoise pass over rawMask using the same single-sample depth.
    // Returns invalid on setup failure so the caller retains rawMask.
    Rendering::RenderGraph::RGTexture DeclareDenoisePass(
        Rendering::RenderGraph::RGFrame& frame, uint32_t viewId,
        Rendering::RenderGraph::RGTexture rawMask, Rendering::RenderGraph::RGTexture depth,
        const Rendering::CameraData& cam, DenoiseKernel kernel);
    void ReleaseAccelerationStructures();
    // On a change of the count of casting rows whose mesh has no built structure, logs the count and the first ones.
    // Schedule calls it on each frame with no pending build; an unchanged count returns at once.
    void LogRowsWithoutMeshStructure();

    // A caster set groups the casters that the same views see: its key holds the render layers in bits 0..31, the
    // Scene View eye state in bit 32 (kCasterSetEditorHidden) and the world tag in bits 33..48. TLAS instance-mask
    // bits 0..6 each hold the casters of one set; bit 7 holds the casters of every other set, and every view
    // traces it.
    using CasterSetKey = uint64_t;
    static constexpr CasterSetKey kCasterSetEditorHidden = 1ull << 32;
    static constexpr uint32_t kCasterSetWorldShift = 33;
    static constexpr uint32_t kCasterSetBits = 7;
    using CasterSets = std::array<CasterSetKey, kCasterSetBits>;
    // The caster sets that own bits 0..6, and the sets and casters that the shared bit 7 holds.
    struct CasterSetChoice
    {
        CasterSets Sets{};
        uint32_t SetCount           = 0;
        uint32_t SetsOnSharedBit    = 0;
        uint32_t CastersOnSharedBit = 0;
    };
    // The caster-set key of a GPUScene row.
    static CasterSetKey CasterSetOf(const Rendering::GPUInstance& instance);
    // Counts the casters of each caster set in m_InstanceCasterSetScratch into m_CastersPerSet.
    void CountCastersPerSet();
    // The sets with the most casters own bits 0..6; on equal counts the lower set key wins. The choice does
    // not depend on GPUScene row order.
    static CasterSetChoice ChooseCasterSets(const FlatMap<CasterSetKey, uint32_t>& castersPerSet);
    // The instance-mask bit of a caster in set `key`: the bit of its set, or the shared bit 7.
    static uint32_t CasterSetBit(CasterSetKey key, const CasterSets& sets, uint32_t setCount);
    // Writes the instance-mask bit of each record in m_InstanceScratch from its caster set.
    void WriteCasterSetBits(const CasterSetChoice& choice);
    // Warns once each time the casters start to form more caster sets than the mask has bits for.
    void WarnOnSharedCasterSets(const CasterSetChoice& choice);
    // The ray mask of `view` over the built TLAS: bit 7 and the bits of the sets that the view's cascade slices
    // keep: a set of the view's world (draw_command_scatter.comp) on one of its active layers
    // (frustum_culling.comp), except an eye-hidden set in a view that drops those (cull_pass_membership.glsl).
    uint32_t RayMaskForView(const Rendering::ViewDesc& view) const;

    SceneAccelerationStructureService* m_SceneAS = nullptr;
    Rendering::GPUScene* m_GpuScene              = nullptr;
    Rendering::IAccelerationStructureBackend* m_Backend = nullptr;
    Rendering::IDevice* m_Device                 = nullptr;  // this consumer's OWN
                                                              // buffers/shaders/pipelines;
                                                              // see SceneAS::GetDevice
    Rendering::TlasSlotHandle m_TlasSlot;  // this consumer's cast-shadow-only TLAS
    TlasInstanceUploadRing m_TlasInstanceRing;

    uint32_t m_LastInstanceCount = 0;
    // The GPUScene rows that the last TLAS refresh left out, by reason. The steady-state line reports each count, so
    // "N of M instances" names where every missing row went.
    struct LeftOutRows
    {
        uint32_t Empty               = 0; // a tombstoned row: it holds no mesh
        uint32_t NotCasting          = 0; // the cast-shadows bit is clear
        uint32_t Skinned             = 0; // a skinned row: the TLAS holds no posed geometry
        uint32_t NoMeshStructure     = 0; // the row's mesh has no built BLAS
        uint32_t DegenerateTransform = 0; // a matrix or radius rejected by ComposeTracedInstanceMatrix (kMaxTracedInstanceUnits)
    };
    LeftOutRows m_LastLeftOut{};
    // The count of rows without a built mesh structure that the last line reported.
    uint32_t m_ReportedRowsWithoutMeshStructure = 0;
    // The caster set of each instance-mask bit of the TLAS last prepared for a build.
    CasterSets m_CasterSets{};
    uint32_t m_CasterSetCount = 0;
    // The caster set of each record in m_InstanceScratch, and the caster count of each set, of one refresh.
    std::vector<CasterSetKey> m_InstanceCasterSetScratch;
    FlatMap<CasterSetKey, uint32_t> m_CastersPerSet;
    bool m_WarnedSharedCasterSets = false;
    bool m_WarnedDegenerate      = false;
    bool m_LoggedSummary         = false;

    // ── Epoch gating (G1) ──
    // CPU-side instance records staged here every refresh frame; hashed so a
    // spurious epoch bump (vertex-mod caster wind) skips the GPU build when
    // nothing TLAS-relevant actually changed.
    std::vector<Rendering::TlasInstanceData> m_InstanceScratch;
    uint64_t m_LastCasterEpoch = 0;
    bool m_HaveCasterEpoch     = false;
    // The pool's BLAS address epoch at the last Schedule; a change means that
    // a BLAS the TLAS names moved or was destroyed.
    uint64_t m_LastBlasAddressEpoch = 0;
    // Hash of the instance records the CURRENT TLAS was built from; valid only
    // while m_TlasContentValid (exec-confirmed — a declared build whose exec
    // never ran must rebuild, mirroring SceneAccelerationStructureService's
    // BuildConfirmToken discipline for BLAS).
    uint64_t m_BuiltInstanceHash = 0;
    bool m_TlasContentValid = false;
    Rendering::RenderGraph::RGFrameStamp m_TlasScheduledFor;
    std::shared_ptr<std::atomic<bool>> m_TlasBuildExecuted;
    ConfirmTokenPool m_TlasConfirmTokenPool;
    // Reused each tick; grows only when the pending BLAS count rises (scene growth, not steady state).
    std::vector<SceneAccelerationStructureService::PendingBlasBuild> m_PendingBlasBuildsScratch;
    uint64_t m_PendingTlasHash = 0;

    // ── Mask pass (G1) ──
    bool m_MaskLoadAttempted = false;
    Rendering::ComputePipelineId m_MaskPipelineId{};
    std::unique_ptr<Rendering::ShaderMeta> m_MaskMeta;
    Rendering::DescriptorSetLayoutDesc m_MaskSet0Layout{};
    Rendering::SamplerHandle m_MaskSampler{};
    // Bilinear reads of the terrain's clearance map, ground map and lit field.
    Rendering::SamplerHandle m_TerrainSampler{};

    // ── Denoise pass (soft-shadow completion) ──
    // Plane-aware spatial blur that resolves the mask's per-frame stipple into a
    // smooth penumbra WITHOUT temporal accumulation (the Scene View has no TAA).
    // Reuses m_MaskSampler (point-clamp: the bilateral weights the taps itself).
    bool m_DenoiseLoadAttempted = false;
    Rendering::ComputePipelineId m_DenoisePipelineId{};
    std::unique_ptr<Rendering::ShaderMeta> m_DenoiseMeta;
    Rendering::DescriptorSetLayoutDesc m_DenoiseSet0Layout{};
};

}  // namespace GameEngine::Engine::Renderer
