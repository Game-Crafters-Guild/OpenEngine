#include "Engine/Rendering/RTShadowMaskService.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <type_traits>

#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TerrainShadowMap.h"
#include "Logger/Logger.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

namespace GameEngine::Engine::Renderer
{

namespace
{

// Casting rows without a built mesh structure that the line on a change of their count names.
constexpr uint32_t kMaxNamedRowsWithoutMeshStructure = 4;

// TLAS instance-mask bit of the casters whose caster set owns no bit of its own (ChooseCasterSets). Every
// view traces it, so such a caster keeps its shadow in every view.
constexpr uint32_t kSharedCasterSetBit = 1u << 7;

// Mask-pass ray parameters (world units, metre-scale content). tMin plus the
// normal-offset origin bias suppress self-intersection with the receiver's own
// triangles (the receiver IS in the TLAS; positions come from depth, normals
// from depth derivatives). tMax bounds directional occluders — anything past
// 10 km is outside every authored scene here; the max-shadow-distance receiver
// gate in the shader is what actually bounds the traced pixel set.
constexpr float kMaskRayTMin            = 0.01f;
constexpr float kMaskRayTMax            = 1.0e4f;
constexpr float kMaskNormalOffsetBias   = 0.03f;

// Soft-shadow cone jitter advances through this many frames, then repeats.
// Keeping phase below 64 keeps fract((phase * float(rayCount)) * kR2) precise in float
// (phase * rays <= 252, 252 * kR2 <= 190.3); TAA's history weight (~0.95) integrates fewer frames.
constexpr uint64_t kSoftShadowJitterCycle = 64;

// Rays per pixel and Quality sigma scale (1 / sqrt(2)). Scaling spatial sigma by 1 / sqrt(2)
// halves Gaussian area so 4 rays per pixel stay sharper with lower variance than 1 ray.
constexpr uint32_t kPerformanceRaysPerPixel  = 1;
constexpr uint32_t kQualityRaysPerPixel      = 4;
constexpr float    kQualityDenoiseSigmaScale = 0.70710678f;

// Kernel radius in texels per degree, clamped to [1, kDenoiseMaxRadius] in Performance
// (0.53 deg -> 1, 3 deg -> 3, 10 deg -> 4). In Quality, radius is ceil(sigma / 0.5)
// (10 deg -> 3). Angular diameter 0 declares no denoise pass.
constexpr float kDenoiseRadiusPerDegree = 1.0f;
// Must equal kMaxRadius in rt_shadow_denoise.comp: the kernel stages a tile
// with exactly this border into shared memory.
constexpr int   kDenoiseMaxRadius       = 4;
// Plane tolerance multiplies the kernel's view-space footprint (texel size times radius).
// Spatial sigma equals radius * kDenoiseSpatialSigmaScale in Performance.
// Quality scales Performance sigma by kQualityDenoiseSigmaScale (1/sqrt(2), floor 0.5).
constexpr float kDenoisePlaneToleranceTexels = 1.0f;
constexpr float kDenoiseSpatialSigmaScale    = 0.5f;
constexpr float kDenoiseMinSpatialSigma      = 0.5f;

// Render-graph pool / pass names carry the view id; formatted into a fixed
// buffer so the per-frame declaration path allocates nothing.
constexpr size_t kViewNameCapacity = 64;
void FormatViewName(char (&out)[kViewNameCapacity], const char* prefix, uint32_t viewId,
                    const char* suffix)
{
    std::snprintf(out, kViewNameCapacity, "%s%u%s", prefix, viewId, suffix);
}

constexpr TlasInstanceUploadRing::SlotNames kRTShadowMaskTlasInstanceSlotNames = {
    "RTShadowMask.TlasInstances.0",
    "RTShadowMask.TlasInstances.1",
    "RTShadowMask.TlasInstances.2",
    "RTShadowMask.TlasInstances.3",
    "RTShadowMask.TlasInstances.4",
};
static_assert(kRTShadowMaskTlasInstanceSlotNames.size() == 5u,
              "Update kRTShadowMaskTlasInstanceSlotNames when kMaxSupportedFramesInFlight changes");

}  // namespace

RTShadowMaskService::RTShadowMaskService(SceneAccelerationStructureService* sceneAS,
                                         Rendering::GPUScene* gpuScene)
    : m_SceneAS(sceneAS),
      m_GpuScene(gpuScene),
      m_TlasInstanceRing(kRTShadowMaskTlasInstanceSlotNames)
{
    m_Backend = m_SceneAS ? m_SceneAS->GetBackend() : nullptr;
    m_Device  = m_SceneAS ? m_SceneAS->GetDevice() : nullptr;
}

RTShadowMaskService::~RTShadowMaskService()
{
    if (m_SceneAS && m_TlasSlot.IsValid())
        m_SceneAS->ReleaseTlasChannel(m_TlasSlot);
    // BLAS/TLAS objects are backend-owned; the device tears the backend down.
}

RTShadowMaskService::DenoiseKernel RTShadowMaskService::ResolveDenoiseKernel(
    float lightAngularDiameterDegrees, bool highQuality)
{
    if (!(lightAngularDiameterDegrees > 0.0f))
        return {1, kDenoiseMinSpatialSigma};

    const float maxDegrees = static_cast<float>(kDenoiseMaxRadius) / kDenoiseRadiusPerDegree;
    const float clampedDegrees = std::min(lightAngularDiameterDegrees, maxDegrees);
    const int performanceRadius = std::clamp(
        static_cast<int>(std::lround(clampedDegrees * kDenoiseRadiusPerDegree)),
        1, kDenoiseMaxRadius);
    const float performanceSigma = static_cast<float>(performanceRadius) * kDenoiseSpatialSigmaScale;
    if (!highQuality)
        return {performanceRadius, performanceSigma};

    const float qualitySigma = std::max(performanceSigma * kQualityDenoiseSigmaScale, kDenoiseMinSpatialSigma);
    const int qualityRadius = std::clamp(
        static_cast<int>(std::ceil(qualitySigma / kDenoiseSpatialSigmaScale)),
        1, kDenoiseMaxRadius);
    return {qualityRadius, qualitySigma};
}

Mathematics::Matrix4x4 RTShadowMaskService::WorldFromView(const Rendering::CameraData& camera)
{
    // The 3x3 block of the inverse reads only the view's rotation. The translation is the stored eye,
    // rounded once into the TLAS's 32-bit world frame.
    Mathematics::Matrix4x4 worldFromView = Mathematics::Inverse(camera.view);
    const Mathematics::Vector3 eye = CameraEye(camera) - Mathematics::WorldPosition{};
    worldFromView[3][0] = eye.x;
    worldFromView[3][1] = eye.y;
    worldFromView[3][2] = eye.z;
    return worldFromView;
}

uint32_t RTShadowMaskService::GetBlasCount() const
{
    return m_SceneAS ? m_SceneAS->GetBlasCount() : 0u;
}

void RTShadowMaskService::TickInactive()
{
    if (m_TlasSlot.IsValid())
        ReleaseAccelerationStructures();
}

void RTShadowMaskService::OnDeviceRebuilt()
{
    m_MaskSampler = {};
    m_TerrainSampler = {};
    m_TlasContentValid  = false;
    m_TlasScheduledFor  = {};
    m_BuiltInstanceHash = 0;
    m_PendingTlasHash   = 0;
    m_LastInstanceCount = 0;
    m_TlasBuildExecuted.reset();
    m_TlasConfirmTokenPool.Clear();
    m_PendingBlasBuildsScratch.clear();
    m_TlasInstanceRing.Reset();
    m_HaveCasterEpoch = false;
    m_LastCasterEpoch = 0;
}

void RTShadowMaskService::ReleaseAccelerationStructures()
{
    // Release this consumer's claim; its own TLAS dies with the channel. The
    // shared BLAS pool stays with the scene AS service, which keeps it for a
    // quick re-enable and for any other consumer, and purges it once no
    // consumer has claimed it for a while.
    m_SceneAS->ReleaseTlasChannel(m_TlasSlot);
    m_TlasSlot = {};

    // Every service-side reference to the released TLAS dies with it; the
    // persistent instance ring ages out with the render graph's idle pool.
    m_TlasContentValid  = false;  // closes CanDeclareMaskPass with immediate effect
    m_TlasScheduledFor  = {};
    m_BuiltInstanceHash = 0;
    m_PendingTlasHash   = 0;
    m_LastInstanceCount = 0;
    m_LastLeftOut       = {};
    m_ReportedRowsWithoutMeshStructure = 0;
    m_TlasBuildExecuted.reset();
    m_TlasConfirmTokenPool.Clear();
    m_PendingBlasBuildsScratch.clear();
    m_TlasInstanceRing.Reset();
    // Belt over the validity braces above: even if the caster epoch sum did
    // not move while inactive, the next Schedule sees epochChanged and
    // refreshes -- the rebuild never depends on external content changing.
    m_HaveCasterEpoch = false;
    m_LastCasterEpoch = 0;
    // New episode for the tripwire and the steady-state summary: the rebuild
    // re-warns and re-summarizes instead of inheriting stale counts.
    m_LoggedSummary = false;
    m_InstanceScratch.clear();
    m_InstanceScratch.shrink_to_fit();

    Logger::Log::Info("RTShadowMask: no world in RayTraced mode — TLAS channel released");
}

void RTShadowMaskService::Schedule(Rendering::RenderGraph::RGFrame& frame, uint64_t casterEpoch)
{
    m_TlasScheduledFor = {};
    if (!m_Backend || !m_SceneAS || !m_GpuScene)
        return;
    // Claim the pool while tracing; TickInactive released it. The pool sweeps for BLAS candidates only while a
    // channel is held, so on the frame of the claim no build of the casters' meshes is pending yet.
    const bool channelClaimedThisFrame = !m_TlasSlot.IsValid();
    if (channelClaimedThisFrame)
        m_TlasSlot = m_SceneAS->AcquireTlasChannel("RTShadowMask");
    if (!m_TlasSlot.IsValid())
        return;

    // TLAS exec confirmation (epoch gate): a declared TLAS build becomes the
    // trusted content only after its exec provably ran — mirroring the shared
    // service's BuildConfirmToken discipline for BLAS. An unexecuted build
    // leaves validity false so the next frame re-declares it.
    if (m_TlasBuildExecuted)
    {
        if (m_TlasBuildExecuted->load(std::memory_order_acquire))
        {
            m_TlasContentValid  = true;
            m_BuiltInstanceHash = m_PendingTlasHash;
        }
        m_TlasBuildExecuted.reset();
    }

    // 1. The frame spine already ran the shared pool's BeginFrame (confirm,
    //    reload drop, sweep). A BLAS that became Ready there forces a TLAS
    //    refresh below even without a caster-epoch bump, so a just-readied
    //    mesh's instances join the TLAS without waiting for the next raster
    //    shadow-content change.
    const bool anyBecameReady = m_SceneAS->BlasBecameReadyThisFrame();
    if (anyBecameReady)
        m_LoggedSummary = false;

    // 2. Collect every BLAS build this service can claim this frame and
    //    reserve its scratch region (shared service; see CollectPendingBuilds
    //    doc for the once-per-frame claim semantics).
    std::shared_ptr<SceneAccelerationStructureService::BuildConfirmToken> blasConfirmToken;
    m_SceneAS->CollectPendingBuilds(m_PendingBlasBuildsScratch, blasConfirmToken);
    if (!m_PendingBlasBuildsScratch.empty())
        m_LoggedSummary = false;  // re-arm: one summary per settled build burst

    // 3. Epoch gate (G1): with no caster-epoch change, no newly Ready BLAS, no change of the pool's BLAS address
    //    epoch and confirmed TLAS content, the TLAS is exact. With no pending BLAS build either, no pass is declared.
    const bool epochChanged = !m_HaveCasterEpoch || casterEpoch != m_LastCasterEpoch;
    m_HaveCasterEpoch       = true;
    m_LastCasterEpoch       = casterEpoch;
    const uint64_t blasAddressEpoch = m_SceneAS->GetBlasAddressEpoch();
    const bool blasAddressChanged   = blasAddressEpoch != m_LastBlasAddressEpoch;
    m_LastBlasAddressEpoch          = blasAddressEpoch;
    const bool needRefresh = epochChanged || anyBecameReady || blasAddressChanged || !m_TlasContentValid;
    // A row that waits for a build of this burst joins after it: the rows that stay out are named only then.
    const bool buildsSettled = m_PendingBlasBuildsScratch.empty() && !channelClaimedThisFrame;
    if (!needRefresh && m_PendingBlasBuildsScratch.empty())
    {
        if (buildsSettled)
            LogRowsWithoutMeshStructure();
        return;
    }

    // 4. Refresh frames rebuild the filtered instance records into the CPU
    //    scratch (v0 CPU-written array; the compute writer over the instance
    //    SSBO arrives with G2 mover epochs) and hash them: the epoch signal
    //    over-invalidates (any vertex-mod shadow caster bumps it every frame
    //    — wind foliage), and the hash keeps those spurious bumps off the GPU.
    //    Filter mirrors the raster shadow lane: empty rows, rows without the
    //    cast-shadows bit (frustum_culling.comp), skinned rows, and rows whose
    //    mesh has no ready BLAS drop out. The caster sets become
    //    instance-mask bits that each view's rays test (RayMaskForView).
    bool doTlasBuild     = false;
    uint32_t count       = 0;
    uint64_t refreshHash = 0;
    CasterSetChoice casterSets{};
    if (needRefresh)
    {
        const std::vector<Rendering::GPUInstance>& instances = m_GpuScene->GetInstances();
        m_InstanceScratch.clear();
        m_InstanceScratch.reserve(instances.size());
        m_InstanceCasterSetScratch.clear();
        m_InstanceCasterSetScratch.reserve(instances.size());
        LeftOutRows leftOut{};
        for (uint32_t i = 0; i < instances.size(); ++i)
        {
            const Rendering::GPUInstance& inst = instances[i];
            if (inst.meshIndex == Rendering::GPUScene::kTombstoneMeshIndex)
            {
                ++leftOut.Empty;
                continue;
            }
            if ((inst.flags & Rendering::kInstanceFlagCastsShadows) == 0u)
            {
                ++leftOut.NotCasting;
                continue;
            }
            if (inst.skinPaletteOffset != 0u)
            {
                ++leftOut.Skinned;
                continue;
            }
            // GetBlasAddress already folds the Ready check (0 = not ready);
            // one shared-service lookup instead of an IsBlasReady + address
            // pair, since we need the address itself further down anyway.
            const uint64_t blasAddress = m_SceneAS->GetBlasAddress(inst.meshIndex);
            if (blasAddress == 0)
            {
                ++leftOut.NoMeshStructure;
                continue;
            }

            // Degenerate-transform tripwire: non-finite or astronomically
            // scaled instances (sky-dome/fx quads at kMaxTracedInstanceUnits+)
            // can wedge driver-side BVH builders — skip and count, never ingest.
            Mathematics::Matrix4x4 worldMatrix;
            if (!ComposeTracedInstanceMatrix(inst, Mathematics::Vector3Int{}, worldMatrix))
            {
                ++leftOut.DegenerateTransform;
                continue;
            }
            const float* elements = worldMatrix.Data();

            Rendering::TlasInstanceData dst{};
            // Column-major mat4 -> VkTransformMatrixKHR row-major 3x4.
            for (uint32_t r = 0; r < 3; ++r)
                for (uint32_t c = 0; c < 4; ++c)
                    dst.Transform[r * 4 + c] = elements[c * 4 + r];
            dst.CustomIndexAndMask = i & 0x00FFFFFFu; // WriteCasterSetBits adds the mask bits
            // Facing cull disabled: a caster occludes regardless of winding,
            // which also makes the mirrored-winding bit (flags bit 4)
            // irrelevant here.
            dst.SbtOffsetAndFlags =
                Rendering::kTlasInstanceFlagTriangleFacingCullDisable << 24;
            dst.BlasAddress = blasAddress;
            m_InstanceScratch.push_back(dst);
            m_InstanceCasterSetScratch.push_back(CasterSetOf(inst));
        }
        CountCastersPerSet();
        casterSets = ChooseCasterSets(m_CastersPerSet);
        WriteCasterSetBits(casterSets);
        WarnOnSharedCasterSets(casterSets);
        count               = static_cast<uint32_t>(m_InstanceScratch.size());
        m_LastInstanceCount = count;
        m_LastLeftOut       = leftOut;
        if (buildsSettled)
            LogRowsWithoutMeshStructure();
        if (leftOut.DegenerateTransform > 0 && !m_WarnedDegenerate)
        {
            m_WarnedDegenerate = true;
            Logger::Log::Warning(
                "RTShadowMask: {} instance(s) with non-finite or >1e6-unit transforms "
                "skipped (BVH-builder safety tripwire; first occurrence, the steady-state "
                "line counts later skips)",
                leftOut.DegenerateTransform);
        }

        // FNV-1a over the record bytes, seeded with the count so N zeroed
        // records can never alias N-1 of them.
        refreshHash = 1469598103934665603ull ^ count;
        const auto* bytes = reinterpret_cast<const uint8_t*>(m_InstanceScratch.data());
        const size_t byteCount = count * sizeof(Rendering::TlasInstanceData);
        for (size_t b = 0; b < byteCount; ++b)
        {
            refreshHash ^= bytes[b];
            refreshHash *= 1099511628211ull;
        }
        doTlasBuild = !m_TlasContentValid || refreshHash != m_BuiltInstanceHash;
        // Byte-identical records keep each caster's bit, but a bit's caster set can change with them.
        if (!doTlasBuild)
        {
            m_CasterSets     = casterSets.Sets;
            m_CasterSetCount = casterSets.SetCount;
        }
    }

    if (!doTlasBuild && m_PendingBlasBuildsScratch.empty())
        return;  // spurious epoch bump: TLAS content byte-identical, nothing to record

    // Fault-bisection lane: GE_RT_SHADOW_MASK_BLAS_ONLY records BLAS builds
    // but skips the TLAS build entirely, splitting the two halves of the
    // pipeline for device-loss triage. (TLAS content never confirms in that
    // lane, so the mask pass gate stays closed -- by design.)
    static const bool s_BlasOnly = []
    {
        const char* v = std::getenv("GE_RT_SHADOW_MASK_BLAS_ONLY");
        return v && std::strcmp(v, "0") != 0;
    }();
    const bool recordTlas = doTlasBuild && !s_BlasOnly;

    // 5. Stage the TLAS instance rows into this frame's persistent upload slot and prepare the TLAS.
    namespace RG = Rendering::RenderGraph;
    RG::RGBuffer tlasInstRG{};
    if (doTlasBuild)
    {
        if (recordTlas)
        {
            tlasInstRG = m_TlasInstanceRing.Stage(frame, m_InstanceScratch);
            if (!tlasInstRG.IsValid())
            {
                Logger::Log::Warning("RTShadowMask: instance staging allocation failed; pass skipped");
                return;
            }
            if (!m_Backend->PrepareTlas(m_TlasSlot, count))
            {
                Logger::Log::Warning("RTShadowMask: TLAS preparation failed; pass skipped");
                return;
            }
        }
        m_PendingTlasHash   = refreshHash;
        m_CasterSets        = casterSets.Sets;
        m_CasterSetCount    = casterSets.SetCount;
        m_TlasContentValid  = false;  // until the exec below confirms
        if (recordTlas)
            m_TlasBuildExecuted = m_TlasConfirmTokenPool.Acquire();
    }

    if (!m_LoggedSummary && m_PendingBlasBuildsScratch.empty() && m_SceneAS->GetBlasCount() > 0)
    {
        m_LoggedSummary = true;
        Logger::Log::Info(
            "RTShadowMask: steady state — {} BLAS ({:.1f} MiB; compaction: {} in-flight, {} unstarted) "
            "in the shared scene AS pool, TLAS {} instance(s) of {} scene instances; left out: {} empty, "
            "{} not casting, {} skinned, {} without a built mesh structure, {} degenerate transform",
            m_SceneAS->GetBlasCount(),
            static_cast<double>(m_SceneAS->GetLiveBlasMemoryBytes()) / (1024.0 * 1024.0),
            m_SceneAS->GetInFlightCompactionCount(), m_SceneAS->GetUnstartedCompactionCount(),
            m_LastInstanceCount, m_GpuScene->GetInstances().size(), m_LastLeftOut.Empty,
            m_LastLeftOut.NotCasting, m_LastLeftOut.Skinned, m_LastLeftOut.NoMeshStructure,
            m_LastLeftOut.DegenerateTransform);
    }

    // 6. The build pass runs on the graphics queue, where AS-stage barriers order the builds. The graph tracks the
    //    TLAS and the instance buffer, so the mask pass runs after it. The CPU writes the instance rows before
    //    the submit, and host writes are visible at submission.
    Rendering::IAccelerationStructureBackend* backend = m_Backend;
    const Rendering::TlasSlotHandle tlasSlot           = m_TlasSlot;
    const uint32_t instanceCount                       = count;
    auto tlasExecuted                                  = m_TlasBuildExecuted;  // null unless recordTlas
    static_assert(std::is_trivially_copyable_v<SceneAccelerationStructureService::PendingBlasBuild>,
                  "Keep PendingBlasBuild trivially copyable for std::copy into the RGFrame arena");
    std::span<const SceneAccelerationStructureService::PendingBlasBuild> blasBuilds;
    if (!m_PendingBlasBuildsScratch.empty())
    {
        const std::span<SceneAccelerationStructureService::PendingBlasBuild> arenaBuilds =
            frame.AllocateArrayForOverwrite<SceneAccelerationStructureService::PendingBlasBuild>(
                m_PendingBlasBuildsScratch.size());
        std::copy(m_PendingBlasBuildsScratch.begin(), m_PendingBlasBuildsScratch.end(),
                  arenaBuilds.begin());
        blasBuilds = arenaBuilds;
    }

    const RG::RGAccelerationStructure tlasRG =
        recordTlas ? frame.ImportAccelerationStructure("RTShadowMask.TLAS", tlasSlot)
                   : RG::RGAccelerationStructure{};
    frame.AddPass(
        "RTShadowMask.ASBuild", Rendering::PassPhase::kEarlySetup,
        [tlasRG, tlasInstRG](RG::RGPassBuilder& p)
        {
            // The TLAS and persistent instance buffer are tracked by the graph;
            // the BLAS storage, scratch and pool VB/IB live outside it, so a
            // BLAS-only frame has no output and must not be dead-stripped.
            p.PreventCulling();
            if (tlasRG.IsValid())
                p.Write(tlasRG);
            if (tlasInstRG.IsValid())
                p.Read(tlasInstRG, RG::RGBufferRead::Storage);
        },
        [backend, blasBuilds, blasConfirmToken, tlasSlot, tlasInstRG,
         instanceCount, recordTlas, tlasExecuted](RG::RGContext& ctx)
        {
            if (!ctx.Cmd)
                return;
            // Breadcrumbs feed the device-lost marker dump -- a fault names
            // the last recorded phase instead of "<none recorded>".
            ctx.Cmd->SetMarker("RTShadowMask.PreBarrier");
            backend->RecordPreBuildBarrier(*ctx.Cmd);
            ctx.Cmd->SetMarker("RTShadowMask.BlasBatch.begin");
            for (const SceneAccelerationStructureService::PendingBlasBuild& b : blasBuilds)
                backend->RecordBlasBuild(*ctx.Cmd, b.Handle, b.Geometry);
            ctx.Cmd->SetMarker("RTShadowMask.BlasBatch.end");
            if (recordTlas && tlasInstRG.IsValid())
            {
                const Rendering::BufferHandle instBuf = ctx.GetBuffer(tlasInstRG);
                if (instBuf.IsValid())
                {
                    ctx.Cmd->SetMarker("RTShadowMask.Tlas.begin");
                    backend->RecordTlasBuild(*ctx.Cmd, tlasSlot, instBuf, 0u, instanceCount);
                    ctx.Cmd->SetMarker("RTShadowMask.Tlas.end");
                    if (tlasExecuted)
                        tlasExecuted->store(true, std::memory_order_release);
                }
            }
            if (blasConfirmToken)
                blasConfirmToken->MarkExecuted();
        });
    if (recordTlas)
    {
        m_TlasScheduledFor.Stamp(frame);
    }
}

RTShadowMaskService::CasterSetKey RTShadowMaskService::CasterSetOf(const Rendering::GPUInstance& instance)
{
    const bool eyeHidden = (instance.flags & Rendering::kInstanceFlagEditorHidden) != 0u;
    const CasterSetKey world = CasterSetKey{Rendering::UnpackWorldKey16(instance.flags)} << kCasterSetWorldShift;
    return CasterSetKey{instance.renderLayerMask} | (eyeHidden ? kCasterSetEditorHidden : 0u) | world;
}

void RTShadowMaskService::CountCastersPerSet()
{
    m_CastersPerSet.Clear();
    const std::vector<CasterSetKey>& sets = m_InstanceCasterSetScratch;
    size_t runStart = 0;
    for (size_t record = 1; record <= sets.size(); ++record)
    {
        if (record < sets.size() && sets[record] == sets[runStart])
            continue;
        m_CastersPerSet.GetOrInsert(sets[runStart]) += static_cast<uint32_t>(record - runStart);
        runStart = record;
    }
}

RTShadowMaskService::CasterSetChoice RTShadowMaskService::ChooseCasterSets(
    const FlatMap<CasterSetKey, uint32_t>& castersPerSet)
{
    CasterSetChoice choice{};
    std::array<uint32_t, kCasterSetBits> chosenCasters{};
    // The map holds the sets in ascending key order, so a set with as many casters as a chosen one ranks after it.
    for (const auto& [key, casters] : castersPerSet)
    {
        uint32_t slot = choice.SetCount;
        while (slot > 0 && casters > chosenCasters[slot - 1])
            --slot;
        if (slot == kCasterSetBits)
        {
            ++choice.SetsOnSharedBit;
            choice.CastersOnSharedBit += casters;
            continue;
        }
        if (choice.SetCount == kCasterSetBits)
        {
            ++choice.SetsOnSharedBit;
            choice.CastersOnSharedBit += chosenCasters[kCasterSetBits - 1];
        }
        else
        {
            ++choice.SetCount;
        }
        for (uint32_t move = choice.SetCount - 1; move > slot; --move)
        {
            choice.Sets[move] = choice.Sets[move - 1];
            chosenCasters[move] = chosenCasters[move - 1];
        }
        choice.Sets[slot] = key;
        chosenCasters[slot] = casters;
    }
    return choice;
}

uint32_t RTShadowMaskService::CasterSetBit(CasterSetKey key, const CasterSets& sets, uint32_t setCount)
{
    for (uint32_t set = 0; set < setCount; ++set)
    {
        if (sets[set] == key)
            return 1u << set;
    }
    return kSharedCasterSetBit;
}

void RTShadowMaskService::WriteCasterSetBits(const CasterSetChoice& choice)
{
    for (size_t record = 0; record < m_InstanceScratch.size(); ++record)
    {
        const uint32_t bit = CasterSetBit(m_InstanceCasterSetScratch[record], choice.Sets, choice.SetCount);
        m_InstanceScratch[record].CustomIndexAndMask |= bit << 24;
    }
}

void RTShadowMaskService::WarnOnSharedCasterSets(const CasterSetChoice& choice)
{
    const bool shared = choice.SetsOnSharedBit > 0;
    if (shared && !m_WarnedSharedCasterSets)
    {
        Logger::Log::Warning(
            "RTShadowMask: shadow casters form {} sets by render layers, world and Scene View eye state, but the ray "
            "mask has its own bit for only {} (the sets with the most casters). The {} caster(s) of the other {} "
            "set(s) cast a ray-traced shadow in every view, also in views that do not draw them. Use at most {} "
            "distinct render-layer sets on shadow casters.",
            choice.SetCount + choice.SetsOnSharedBit, kCasterSetBits, choice.CastersOnSharedBit,
            choice.SetsOnSharedBit, kCasterSetBits);
    }
    m_WarnedSharedCasterSets = shared;
}

uint32_t RTShadowMaskService::RayMaskForView(const Rendering::ViewDesc& view) const
{
    const uint32_t viewLayers = view.ActiveRenderLayerMask().Bits;
    const bool dropsEyeHidden = view.DropsEditorHidden();
    const uint32_t viewWorld = Rendering::ViewWorldKey16(view.worldId);
    uint32_t mask = kSharedCasterSetBit;
    for (uint32_t set = 0; set < m_CasterSetCount; ++set)
    {
        const CasterSetKey key = m_CasterSets[set];
        const bool onViewLayers = (static_cast<uint32_t>(key) & viewLayers) != 0u;
        const bool hiddenFromView = dropsEyeHidden && (key & kCasterSetEditorHidden) != 0u;
        const bool otherWorld = viewWorld != 0u && static_cast<uint32_t>(key >> kCasterSetWorldShift) != viewWorld;
        if (onViewLayers && !hiddenFromView && !otherWorld)
            mask |= 1u << set;
    }
    return mask;
}

void RTShadowMaskService::LogRowsWithoutMeshStructure()
{
    if (m_LastLeftOut.NoMeshStructure == m_ReportedRowsWithoutMeshStructure)
        return;
    m_ReportedRowsWithoutMeshStructure = m_LastLeftOut.NoMeshStructure;
    if (m_LastLeftOut.NoMeshStructure == 0)
    {
        Logger::Log::Info("RTShadowMask: every casting instance is in the TLAS again");
        return;
    }
    std::string names;
    const std::vector<Rendering::GPUInstance>& instances = m_GpuScene->GetInstances();
    uint32_t named = 0;
    for (uint32_t row = 0; row < instances.size() && named < kMaxNamedRowsWithoutMeshStructure; ++row)
    {
        const Rendering::GPUInstance& inst = instances[row];
        if (inst.meshIndex == Rendering::GPUScene::kTombstoneMeshIndex || (inst.flags & Rendering::kInstanceFlagCastsShadows) == 0u ||
            inst.skinPaletteOffset != 0u || m_SceneAS->GetBlasAddress(inst.meshIndex) != 0)
            continue;
        ++named;
        names += std::format("{}instance {} (mesh {})", names.empty() ? "" : ", ", row, inst.meshIndex);
    }
    Logger::Log::Info("RTShadowMask: the TLAS leaves out {} casting instance(s) whose mesh structure is not built "
                      "yet or failed to build, so they cast no ray-traced shadow; first: {}",
                      m_LastLeftOut.NoMeshStructure, names);
}

bool RTShadowMaskService::CanDeclareMaskPass(const Rendering::RenderGraph::RGFrame& frame) const
{
    if (!m_Backend || !m_TlasSlot.IsValid() || m_LastInstanceCount == 0)
        return false;
    const bool readyOrScheduled =
        (m_TlasContentValid && m_Backend->IsTlasBuilt(m_TlasSlot)) ||
        m_TlasScheduledFor.IsFor(frame);
    return readyOrScheduled && m_Backend->GetTlasDeviceAddress(m_TlasSlot) != 0;
}

void RTShadowMaskService::LoadMaskShader()
{
    if (m_MaskLoadAttempted || !m_Device)
        return;
    m_MaskLoadAttempted = true;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg("Shaders/rt_shadow_mask.shaderpkg", m_Device->PreferredShaderSource(), pkg, &loadErr))
    {
        Logger::Log::Warning("RTShadowMask: failed to load rt_shadow_mask.shaderpkg: {}", loadErr);
        return;
    }
    auto itCs = pkg.stageBytes.find("cs");
    if (itCs == pkg.stageBytes.end() || itCs->second.empty())
    {
        Logger::Log::Warning("RTShadowMask: rt_shadow_mask.shaderpkg missing cs stage");
        return;
    }

    m_MaskMeta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));

    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader =
        std::make_shared<const std::vector<uint8_t>>(std::move(itCs->second));
    cd.DebugName = "RTShadowMask.Mask";

    m_MaskSet0Layout = Rendering::DescriptorSetLayoutDesc{};
    auto patchLayout = [&](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& dsl)
    {
        if (setIndex == 0)
            m_MaskSet0Layout = dsl;
    };
    std::string err;
    Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, *m_MaskMeta, cd, Rendering::MaterialBuilder::MergeMode::Auto,
        {true, 128}, patchLayout, &err);

    m_MaskPipelineId = m_Device->InternComputePipeline(std::move(cd));
}

void RTShadowMaskService::LoadDenoiseShader()
{
    if (m_DenoiseLoadAttempted || !m_Device)
        return;
    m_DenoiseLoadAttempted = true;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg("Shaders/rt_shadow_denoise.shaderpkg", m_Device->PreferredShaderSource(), pkg,
                                  &loadErr))
    {
        Logger::Log::Warning("RTShadowMask: failed to load rt_shadow_denoise.shaderpkg: {}",
                             loadErr);
        return;
    }
    auto itCs = pkg.stageBytes.find("cs");
    if (itCs == pkg.stageBytes.end() || itCs->second.empty())
    {
        Logger::Log::Warning("RTShadowMask: rt_shadow_denoise.shaderpkg missing cs stage");
        return;
    }

    m_DenoiseMeta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));

    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader =
        std::make_shared<const std::vector<uint8_t>>(std::move(itCs->second));
    cd.DebugName = "RTShadowMask.Denoise";

    m_DenoiseSet0Layout = Rendering::DescriptorSetLayoutDesc{};
    auto patchLayout = [&](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& dsl)
    {
        if (setIndex == 0)
            m_DenoiseSet0Layout = dsl;
    };
    std::string err;
    Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, *m_DenoiseMeta, cd, Rendering::MaterialBuilder::MergeMode::Auto,
        {true, 128}, patchLayout, &err);

    m_DenoisePipelineId = m_Device->InternComputePipeline(std::move(cd));
}

Rendering::MaterialKeyword RTShadowMaskService::ContributeWorldPass(
    RenderServices& services, Rendering::RenderGraph::RGFrame& frame, uint32_t viewId,
    Rendering::RenderGraph::RGTexture depth, const Rendering::CameraData* camera,
    bool canDeclare, bool transmissiveOnly, Rendering::RenderGraph::RGTexture& mask,
    Rendering::MaterialKeyword keywords)
{
    const auto* view = services.Views().FindViewDesc(viewId);
    if (!view)
        return keywords;
    // The mode is resolved per frame by extraction, so a mode change applies on the next frame
    // with no residual state: a Cascades frame declares no mask pass and never sets the keyword.
    // Fail-visible: any gate below that fails leaves the keyword unset and the cascade term in
    // place, never a dropped shadow term. Transmissive passes keep cascades: a glass fragment
    // writes no prepass depth, so a mask reconstructed from opaque depth would shadow it with
    // whatever is behind it.
    const auto& settings = services.GetWorldShadowSettings(view->worldId);
    if (settings.Mode != Components::DirectionalShadowMode::RayTraced || transmissiveOnly ||
        !Rendering::HasKeyword(keywords, Rendering::MaterialKeyword::Shadows))
        return keywords;
    if (canDeclare && !mask.IsValid() && depth.IsValid() && camera)
    {
        // The primary directional (SelectPrimaryDirectional, the light ShadowMapNode fits the
        // cascades to and WriteViewLightBuffer shades with), gated on its own caster flag: mask,
        // cascades and shading always agree on the light, and no mask is traced for a term the
        // shading never samples.
        const auto* sun = SelectPrimaryDirectional(services.GetWorldLights(view->worldId));
        if (sun && sun->castsShadows != 0)
        {
            const Mathematics::Vector3 towardLightUnnormalized =
                Mathematics::Vector3(sun->directionWS[0], sun->directionWS[1], sun->directionWS[2]) * -1.0f;
            const float length = towardLightUnnormalized.Length();
            if (length > 1e-6f)
            {
                const Mathematics::Vector3 towardLight = towardLightUnnormalized / length;
                float maxShadowDistance = CascadedShadowConfig{}.MaxShadowDistance;
                const TerrainShadowMap* terrainShadow = nullptr;
                if (auto* feature = services.GetFeature<ShadowMapRenderFeature>();
                    feature && feature->IsInitialized())
                {
                    // The view's own range, the one its GPU fade uses: the feature's config
                    // holds whichever view was fitted last (a pass key can fit each view's
                    // range to its own scene).
                    const CascadeFrameData* cascades = feature->GetCachedFrameData(viewId);
                    maxShadowDistance = cascades ? cascades->MaxShadowDistance
                                                 : feature->GetConfig().MaxShadowDistance;
                    terrainShadow = feature->FindTerrainShadowMap(viewId, frame.FrameIndex());
                }
                // Only TAA integrates enough frames to resolve a per-frame cone jitter;
                // TemporalFXAA blends two frames and every other mode none, so those views keep
                // a frame-stable jitter for the spatial denoise.
                const auto* aa = services.Views().FindViewAntiAliasing(viewId);
                const bool accumulatesHistory = aa && aa->Enabled && aa->Mode == AntiAliasingMode::TAA;
                mask = DeclareMaskPass(frame, viewId, depth, *camera, towardLight, maxShadowDistance,
                    settings.DistanceFadeFraction, sun->shadowAngularDiameter, accumulatesHistory,
                    settings.RayTracedQuality, *view, terrainShadow);
            }
        }
    }
    return mask.IsValid() ? keywords | Rendering::MaterialKeyword::RTShadowMask : keywords;
}

Rendering::RenderGraph::RGTexture RTShadowMaskService::DeclareMaskPass(
    Rendering::RenderGraph::RGFrame& frame, uint32_t viewId,
    Rendering::RenderGraph::RGTexture depth, const Rendering::CameraData& cam,
    const Mathematics::Vector3& lightDirTowardLightWS, float maxShadowDistance, float distanceFadeFraction,
    float lightAngularDiameterDegrees, bool accumulatesHistory,
    Components::RayTracedShadowQuality quality, const Rendering::ViewDesc& view,
    const TerrainShadowMap* terrainShadow)
{
    namespace RG = Rendering::RenderGraph;
    const bool highQuality = quality == Components::RayTracedShadowQuality::Quality;

    if (!CanDeclareMaskPass(frame) || !depth.IsValid())
        return {};
    // Thumbnail cameras before their first update: inverting a zero proj
    // produces NaN that propagates into every ray.
    if (cam.proj[0][0] == 0.0f && cam.proj[1][1] == 0.0f)
        return {};

    LoadMaskShader();
    if (!m_MaskPipelineId.IsValid() || !m_MaskMeta)
        return {};
    // Outside the shader's load-once latch: a device rebuild drops the samplers
    // (OnDeviceRebuilt) while the interned pipeline id survives.
    if (!m_MaskSampler.IsValid())
        m_MaskSampler = m_Device->CreateSampler(Rendering::SamplerDesc::PointClamp("RTShadowMask.Sampler"));
    if (!m_TerrainSampler.IsValid())
        m_TerrainSampler =
            m_Device->CreateSampler(Rendering::SamplerDesc::MaterialLinearClamp("RTShadowMask.TerrainSampler"));

    const auto& dd = frame.Graph().ResourceDesc(depth.Id);
    if (dd.Width == 0 || dd.Height == 0 || dd.SampleCount > 1)
        return {};

    // Persistent pool import (per view): PhysicalTexture must be resolvable at
    // declaration time for the world pass's by-name binding table — a
    // transient has no physical until compile.
    Rendering::TextureDesc md{};
    md.width       = dd.Width;
    md.height      = dd.Height;
    md.depth       = 1;
    md.mipLevels   = 1;
    md.arrayLayers = 1;
    md.sampleCount = 1;
    md.format      = static_cast<uint32_t>(Rendering::TextureFormat::R8_UNORM);
    md.usage       = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess
                                           | Rendering::TextureUsage::ShaderResource);
    char poolName[kViewNameCapacity];
    FormatViewName(poolName, "RTShadowMask.View", viewId, "");
    md.debugName             = poolName;
    const RG::RGTexture mask = frame.ImportPersistentTexture(poolName, md);
    if (!mask.IsValid())
        return {};

    // GLSL mirror: RTShadowMaskParams in rt_shadow_mask.comp (std140; mat4 and
    // vec4 members only, so the C++ mirror needs no hand padding). The TLAS is a
    // separate acceleration-structure descriptor (binding 3), not a member here.
    struct MaskParamsUBO
    {
        float InvProj[16];
        float InvView[16];
        float LightDirWS[4];  // xyz toward light, w = maxShadowDistance
        float RayParams[4];   // x = tMin, y = tMax, z = normal-offset bias,
                              // w = tan(light angular half-angle), 0 = hard
        float Temporal[4];    // x = cone-jitter phase (advances under TAA, else 0),
                              // y = rays per pixel, z = distance fade fraction,
                              // w = the view's ray mask (RayMaskForLayers, 0..255, exact in float)
        // The terrain's clearance map (TerrainShadowMap) in the full world frame, the frame the
        // mask reconstructs positions in (uInvView); ShadowDataGPU's terrainShadowGrid* layout.
        Mathematics::Vector4 TerrainGrid0;
        Mathematics::Vector4 TerrainGrid1;
        Mathematics::Vector4 TerrainGrid2;
        Mathematics::Vector4 TerrainGrid3;
        uint32_t TerrainSource[4]; // x = 1 when present; y = map side (texels); z = lit field levels (0: none)
        Mathematics::Vector4 TerrainView; // x = the terrain draw's level scale (TerrainShadowMap::DrawLevelScale)
    };
    static_assert(sizeof(MaskParamsUBO) == 272, "must match rt_shadow_mask.comp's RTShadowMaskParams");
    auto ub = frame.AllocUpload<MaskParamsUBO>();
    if (!ub.Valid())
        return {};

    GameEngine::Mathematics::Matrix4x4 projM = cam.proj;
    const GameEngine::Mathematics::Matrix4x4 invProjM = GameEngine::Mathematics::Inverse(projM);
    const GameEngine::Mathematics::Matrix4x4 invViewM = WorldFromView(cam);

    MaskParamsUBO ubo{};
    std::memcpy(ubo.InvProj, invProjM.Data(), sizeof(ubo.InvProj));
    std::memcpy(ubo.InvView, invViewM.Data(), sizeof(ubo.InvView));
    ubo.LightDirWS[0] = lightDirTowardLightWS.x;
    ubo.LightDirWS[1] = lightDirTowardLightWS.y;
    ubo.LightDirWS[2] = lightDirTowardLightWS.z;
    ubo.LightDirWS[3] = maxShadowDistance;
    ubo.RayParams[0]  = kMaskRayTMin;
    ubo.RayParams[1]  = kMaskRayTMax;
    ubo.RayParams[2]  = kMaskNormalOffsetBias;
    // The same slope the cascade PCSS path uses (penumbra = depthDelta * tan).
    const float tanHalfAngle = ResolveShadowTanHalfAngle(lightAngularDiameterDegrees);
    ubo.RayParams[3]  = tanHalfAngle;
    ubo.Temporal[0]   = accumulatesHistory
                            ? static_cast<float>(frame.FrameIndex() % kSoftShadowJitterCycle)
                            : 0.0f;
    ubo.Temporal[1]   = static_cast<float>(highQuality ? kQualityRaysPerPixel
                                                       : kPerformanceRaysPerPixel);
    ubo.Temporal[2]   = distanceFadeFraction;
    ubo.Temporal[3]   = static_cast<float>(RayMaskForView(view));
    RG::RGTexture terrainMap{};
    RG::RGTexture terrainGround{};
    RG::RGTexture terrainField{};
    if (terrainShadow && terrainShadow->Map.IsValid() && terrainShadow->Ground.IsValid() &&
        m_TerrainSampler.IsValid())
    {
        terrainMap = terrainShadow->Map;
        terrainGround = terrainShadow->Ground;
        const ShadowMapRenderFeature::TerrainShadowGrid grid =
            ShadowMapRenderFeature::TerrainShadowGridOf(*terrainShadow, Mathematics::WorldPosition{});
        ubo.TerrainGrid0 = grid.Grid0;
        ubo.TerrainGrid1 = grid.Grid1;
        ubo.TerrainGrid2 = grid.Grid2;
        ubo.TerrainGrid3 = grid.Grid3;
        ubo.TerrainSource[0] = 1u;
        ubo.TerrainSource[1] = terrainShadow->MapSide;
        if (terrainShadow->FieldLit.IsValid())
        {
            terrainField = terrainShadow->FieldLit;
            ubo.TerrainSource[2] = terrainShadow->FieldLitLevels;
            ubo.TerrainView[0] = terrainShadow->DrawLevelScale;
        }
    }
    *ub.Ptr = ubo;

    const uint32_t gx = (dd.Width + 7) / 8;
    const uint32_t gy = (dd.Height + 7) / 8;
    char passName[kViewNameCapacity];
    FormatViewName(passName, "RTShadowMask.Mask[View#", viewId, "]");

    const RG::RGAccelerationStructure tlasRG = frame.ImportAccelerationStructure("RTShadowMask.TLAS", m_TlasSlot);
    frame.AddComputePass(
        passName, Rendering::PassPhase::kDefault,
        [&](RG::RGPassBuilder& p)
        {
            p.RequestAsyncCompute();
            p.Read(depth, RG::RGTextureRead::Sampled);
            p.Read(tlasRG);
            p.Write(mask, RG::RGTextureWrite::Storage);
            if (terrainGround.IsValid())
            {
                p.Read(terrainMap, RG::RGTextureRead::Sampled);
                p.Read(terrainGround, RG::RGTextureRead::Sampled);
            }
            if (terrainField.IsValid())
                p.Read(terrainField, RG::RGTextureRead::Sampled);
        },
        [this, depth, mask, terrainMap, terrainGround, terrainField, ubBuffer = ub.Buffer, ubOffset = ub.Offset, gx, gy,
         tlasSlot = m_TlasSlot](RG::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl  = ctx.Cmd;
            if (!dev || !cl)
                return;
            const auto depthTex = ctx.GetTexture(depth);
            const auto maskTex  = ctx.GetTexture(mask);
            if (!depthTex.IsValid() || !maskTex.IsValid())
                return;

            Rendering::DescriptorSetDesc dsDesc{};
            dsDesc.layout    = m_MaskSet0Layout;
            dsDesc.transient = true;
            dsDesc.debugName = "RTShadowMask.Mask.Set0";
            auto ds = dev->CreateDescriptorSet(dsDesc);

            Rendering::NamedDescriptorWriter wd(dev, ds, *m_MaskMeta, 0);
            if (wd.Has("uDepth") && m_MaskSampler.IsValid())
                wd.AddCombinedImageSampler("uDepth", depthTex, m_MaskSampler);
            wd.AddUniformBuffer("RTShadowMaskParams", ubBuffer, ubOffset,
                                sizeof(MaskParamsUBO));
            // The terrain's clearance map, ground map and lit field; the depth stands in for each
            // that is not published (the shader reads the first two only when uTerrainSource.x is set,
            // the field only when uTerrainSource.z is).
            const bool terrain = terrainGround.IsValid();
            if (wd.Has("uTerrainClearance") && m_TerrainSampler.IsValid())
                wd.AddCombinedImageSampler("uTerrainClearance",
                                           terrain ? ctx.GetTexture(terrainMap) : depthTex, m_TerrainSampler);
            if (wd.Has("uTerrainGround") && m_TerrainSampler.IsValid())
                wd.AddCombinedImageSampler("uTerrainGround",
                                           terrain ? ctx.GetTexture(terrainGround) : depthTex, m_TerrainSampler);
            if (wd.Has("uTerrainField") && m_TerrainSampler.IsValid())
                wd.AddCombinedImageSampler("uTerrainField",
                                           terrainField.IsValid() ? ctx.GetTexture(terrainField) : depthTex,
                                           m_TerrainSampler);
            // Bound TLAS (no address cast): the one AS-access form both Vulkan
            // and Metal can translate. A reflection miss is fatal to the query,
            // not a dimmer frame, so skip the dispatch rather than trace an
            // unwritten slot.
            if (!wd.TryAddAccelerationStructure("uTlas", tlasSlot))
            {
                Logger::Log::Error(
                    "RTShadowMask: rt_shadow_mask.comp reflects no 'uTlas' "
                    "acceleration-structure binding — mask pass skipped");
                return;
            }
            wd.AddStorageImage("uMask", maskTex);
            wd.Flush();

            const Rendering::PipelineHandle pipe =
                ctx.GetOrCreatePipelineVariant(m_MaskPipelineId);
            if (!pipe.IsValid())
                return;
            cl->SetMarker("RTShadowMask.Mask");
            cl->SetPipeline(pipe);
            cl->BindDescriptorSet(0, ds, pipe);
            cl->Dispatch(gx, gy, 1);
        });

    // Soft shadows only: the mask is a per-frame binary stipple that TAA resolves
    // in a temporal view but a non-TAA view leaves frozen. A plane-aware spatial
    // blur resolves that stipple into the smooth fractional penumbra without any
    // temporal history. At angular diameter 0 the mask is already a clean hard
    // edge and a bilateral blur would only soften it — so skip the denoise
    // entirely and hand back the raw mask.
    // A/B + debugging kill switch: GE_RT_SHADOW_DENOISE=0 returns the raw
    // (grainy) mask so the denoise can be compared against it from one binary.
    static const bool s_DenoiseEnabled = []
    {
        const char* v = std::getenv("GE_RT_SHADOW_DENOISE");
        return !(v && std::strcmp(v, "0") == 0);
    }();

    if (s_DenoiseEnabled && tanHalfAngle > 0.0f)
    {
        const DenoiseKernel kernel = ResolveDenoiseKernel(lightAngularDiameterDegrees, highQuality);
        const RG::RGTexture denoised =
            DeclareDenoisePass(frame, viewId, mask, depth, cam, kernel);
        if (denoised.IsValid())
            return denoised;
        // Denoise setup failed: fall back to the raw mask (grainy but correct)
        // rather than dropping the shadow term.
    }

    return mask;
}

Rendering::RenderGraph::RGTexture RTShadowMaskService::DeclareDenoisePass(
    Rendering::RenderGraph::RGFrame& frame, uint32_t viewId,
    Rendering::RenderGraph::RGTexture rawMask, Rendering::RenderGraph::RGTexture depth,
    const Rendering::CameraData& cam, DenoiseKernel kernel)
{
    namespace RG = Rendering::RenderGraph;

    if (!rawMask.IsValid() || !depth.IsValid())
        return {};

    LoadDenoiseShader();
    if (!m_DenoisePipelineId.IsValid() || !m_DenoiseMeta)
        return {};

    // The mask is full-res R8 built from this depth, so the depth desc gives the
    // denoise dimensions (a proven-queryable tracked resource).
    const auto& md = frame.Graph().ResourceDesc(depth.Id);
    if (md.Width == 0 || md.Height == 0 || md.SampleCount > 1)
        return {};

    // Per-view persistent import, matched to the raw mask (R8, full-res). Distinct
    // pool name so it aliases neither the raw mask nor another view's buffer.
    Rendering::TextureDesc td{};
    td.width       = md.Width;
    td.height      = md.Height;
    td.depth       = 1;
    td.mipLevels   = 1;
    td.arrayLayers = 1;
    td.sampleCount = 1;
    td.format      = static_cast<uint32_t>(Rendering::TextureFormat::R8_UNORM);
    td.usage       = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess
                                           | Rendering::TextureUsage::ShaderResource);
    char poolName[kViewNameCapacity];
    FormatViewName(poolName, "RTShadowMask.Denoise.View", viewId, "");
    td.debugName                 = poolName;
    const RG::RGTexture denoised = frame.ImportPersistentTexture(poolName, td);
    if (!denoised.IsValid())
        return {};

    // GLSL mirror: RTShadowDenoiseParams in rt_shadow_denoise.comp (std140).
    struct DenoiseParamsUBO
    {
        float InvProj[16];
        float Params[4];  // x = kernel radius, y = plane tolerance (kernel
                          // footprints), z = spatial sigma (texels), w reserved
    };
    auto ub = frame.AllocUpload<DenoiseParamsUBO>();
    if (!ub.Valid())
        return {};

    GameEngine::Mathematics::Matrix4x4 projM = cam.proj;
    const GameEngine::Mathematics::Matrix4x4 invProjM = GameEngine::Mathematics::Inverse(projM);

    DenoiseParamsUBO ubo{};
    std::memcpy(ubo.InvProj, invProjM.Data(), sizeof(ubo.InvProj));
    ubo.Params[0] = static_cast<float>(kernel.Radius);
    ubo.Params[1] = kDenoisePlaneToleranceTexels;
    ubo.Params[2] = kernel.SpatialSigma;
    ubo.Params[3] = 0.0f;
    *ub.Ptr = ubo;

    const uint32_t gx = (md.Width + 7) / 8;
    const uint32_t gy = (md.Height + 7) / 8;
    char passName[kViewNameCapacity];
    FormatViewName(passName, "RTShadowMask.Denoise[View#", viewId, "]");

    frame.AddComputePass(
        passName, Rendering::PassPhase::kDefault,
        [&](RG::RGPassBuilder& p)
        {
            p.RequestAsyncCompute();
            p.Read(rawMask, RG::RGTextureRead::Sampled);
            p.Read(depth, RG::RGTextureRead::Sampled);
            p.Write(denoised, RG::RGTextureWrite::Storage);
        },
        [this, rawMask, depth, denoised, ubBuffer = ub.Buffer, ubOffset = ub.Offset, gx,
         gy](RG::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl  = ctx.Cmd;
            if (!dev || !cl)
                return;
            const auto maskInTex  = ctx.GetTexture(rawMask);
            const auto depthTex   = ctx.GetTexture(depth);
            const auto maskOutTex = ctx.GetTexture(denoised);
            if (!maskInTex.IsValid() || !depthTex.IsValid() || !maskOutTex.IsValid())
                return;

            Rendering::DescriptorSetDesc dsDesc{};
            dsDesc.layout    = m_DenoiseSet0Layout;
            dsDesc.transient = true;
            dsDesc.debugName = "RTShadowMask.Denoise.Set0";
            auto ds = dev->CreateDescriptorSet(dsDesc);

            Rendering::NamedDescriptorWriter wd(dev, ds, *m_DenoiseMeta, 0);
            if (wd.Has("uMaskIn") && m_MaskSampler.IsValid())
                wd.AddCombinedImageSampler("uMaskIn", maskInTex, m_MaskSampler);
            if (wd.Has("uDepth") && m_MaskSampler.IsValid())
                wd.AddCombinedImageSampler("uDepth", depthTex, m_MaskSampler);
            wd.AddUniformBuffer("RTShadowDenoiseParams", ubBuffer, ubOffset,
                                sizeof(DenoiseParamsUBO));
            wd.AddStorageImage("uMaskOut", maskOutTex);
            wd.Flush();

            const Rendering::PipelineHandle pipe =
                ctx.GetOrCreatePipelineVariant(m_DenoisePipelineId);
            if (!pipe.IsValid())
                return;
            cl->SetMarker("RTShadowMask.Denoise");
            cl->SetPipeline(pipe);
            cl->BindDescriptorSet(0, ds, pipe);
            cl->Dispatch(gx, gy, 1);
        });

    return denoised;
}

}  // namespace GameEngine::Engine::Renderer
