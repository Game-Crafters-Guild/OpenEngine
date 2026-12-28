#include "Engine/Rendering/GITraceSceneService.h"

#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/GITerrainBlasRings.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <type_traits>
#include <utility>

namespace GameEngine::Engine::Renderer
{

namespace
{

const char* DefaultChannelName(uint32_t viewpointIndex)
{
    return viewpointIndex == 0u ? "DDGI" : "GI.TraceScene.View1";
}

const char* DefaultPassName(uint32_t viewpointIndex)
{
    return viewpointIndex == 0u ? "DDGI.ASBuild" : "GI.TraceScene.View1.ASBuild";
}

const char* DefaultTlasDebugName(uint32_t viewpointIndex)
{
    return viewpointIndex == 0u ? "DDGI.TLAS" : "GI.TraceScene.View1.TLAS";
}

const char* DefaultStagingBufferName(uint32_t viewpointIndex)
{
    return viewpointIndex == 0u ? "DDGI.TlasInstances" : "GI.TraceScene.View1.TlasInstances";
}

uint64_t HashTlasInstanceRows(const std::vector<Rendering::TlasInstanceData>& rows,
                              const Mathematics::Vector3Int& anchorSector)
{
    const uint64_t seeded = Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, anchorSector);
    return Hashing::Fnv1a64Values(seeded, rows);
}

}  // namespace

void GITraceSceneService::SetTerrainBlasRings(const GITerrainBlasRings* terrainRings)
{
    m_TerrainBlasRings = terrainRings;
    m_TerrainBlasRingsAlive = terrainRings ? terrainRings->AliveToken() : std::weak_ptr<const std::atomic<bool>>{};
}

void GITraceSceneService::WriteTlasTransform3x4(const Mathematics::Matrix4x4& matrix,
                                                Rendering::TlasInstanceData& dst) noexcept
{
    const float* elements = matrix.Data();
    for (uint32_t r = 0u; r < 3u; ++r)
        for (uint32_t c = 0u; c < 4u; ++c)
            dst.Transform[r * 4u + c] = elements[c * 4u + r];
}

GITraceSceneService::GITraceSceneService() = default;

GITraceSceneService::~GITraceSceneService()
{
    m_Alive->store(false, std::memory_order_release);
    Shutdown();
}

bool GITraceSceneService::Initialize(Rendering::IDevice* device, SceneAccelerationStructureService* sceneAS,
                                     Rendering::GPUScene* gpuScene, MaterialSystem* materials)
{
    if (!device || !gpuScene)
        return false;
    m_Device = device;
    m_SceneAS = sceneAS;
    m_GpuScene = gpuScene;
    m_Materials = materials;
    return true;
}

void GITraceSceneService::Shutdown()
{
    for (ViewpointState& vp : m_Viewpoints)
    {
        ReleaseViewpointSlot(vp);
        DestroyViewpointBuffers(vp);
        vp.Claimed = false;
        vp.AliasesPrimary = false;
        vp.AnchorSector = Mathematics::Vector3Int{};
        vp.HasAnchorSector = false;
    }
    m_TlasConfirmTokenPool.Clear();
    m_TlasRowsScratch.clear();
    m_PendingBlasBuildsScratch.clear();
    m_StaticSet.Reset();
}

void GITraceSceneService::OnDeviceRebuilt(Rendering::IDevice* device)
{
    // Staging handles are dead while held TLAS channels stay valid and empty on the rebuilt backend.
    // Forget dead handles and reset confirmation, anchor, and alias state for a clean rebuild.
    m_Device = device;
    for (ViewpointState& vp : m_Viewpoints)
    {
        vp.RetiredInstanceBuffers.clear();
        vp.TlasInstanceStaging = {};
        vp.StagedInstanceHash = 0;
        vp.AliasesPrimary = false;
        vp.HasAnchorSector = false;
        InvalidateViewpointBuildState(vp);
    }
    m_TlasConfirmTokenPool.Clear();
    m_PendingBlasBuildsScratch.clear();
}

void GITraceSceneService::SetFinestProbeSpacingMeters(float spacingMeters)
{
    if (std::isfinite(spacingMeters) && spacingMeters > 0.0f)
        m_FinestProbeSpacingMeters = spacingMeters;
}

void GITraceSceneService::BeginFrame(float finestProbeSpacingMeters)
{
    ++m_RetireClock;
    for (ViewpointState& vp : m_Viewpoints)
        DrainRetiredBuffers(vp);
    SyncStaticSetBaseline(finestProbeSpacingMeters);
}

void GITraceSceneService::SyncStaticSetBaseline(float finestProbeSpacingMeters)
{
    if (!m_GpuScene || !HasAnyClaimedViewpoint())
        return;
    if (std::isfinite(finestProbeSpacingMeters) && finestProbeSpacingMeters > 0.0f)
        m_FinestProbeSpacingMeters = finestProbeSpacingMeters;
    m_StaticSet.Update(m_FrameIndex++, *m_GpuScene, m_FinestProbeSpacingMeters, m_Materials);
}

void GITraceSceneService::InvalidateViewpointBuildState(ViewpointState& vp)
{
    vp.TlasContentValid = false;
    vp.HadSkinnedRows = false;
    vp.HadTerrainRows = false;
    vp.LastTerrainRowsHash = 0;
    vp.BuiltInstanceHash = 0;
    vp.PendingTlasHash = 0;
    vp.BuiltInstanceCount = 0;
    vp.TlasBuildExecuted.reset();
    vp.HaveContentEpoch = false;
    vp.LastContentEpoch = 0;
    vp.LastBlasAddressEpoch = 0;
    vp.LastMaskEpoch = 0;
    vp.LoggedInitialBuild = false;
    vp.LastLoggedInstanceCount = 0;
    vp.LastLoggedTotalInstanceCount = 0;
    vp.LastLoggedAnchorSector = Mathematics::Vector3Int{};
    vp.TraceFrame.Reset();
}

void GITraceSceneService::ReleaseViewpointSlot(ViewpointState& vp)
{
    if (m_SceneAS && vp.TlasSlot.IsValid())
        m_SceneAS->ReleaseTlasChannel(vp.TlasSlot);
    vp.TlasSlot = {};
    InvalidateViewpointBuildState(vp);
}

void GITraceSceneService::RetireViewpointStagingBuffer(ViewpointState& vp)
{
    if (vp.TlasInstanceStaging.IsValid())
    {
        vp.RetiredInstanceBuffers.push_back(RetiredBuffer{vp.TlasInstanceStaging, m_RetireClock});
        vp.TlasInstanceStaging = {};
    }
    vp.StagedInstanceHash = 0;
}

void GITraceSceneService::DrainRetiredBuffers(ViewpointState& vp)
{
    constexpr uint64_t kRetireMargin = Rendering::IDevice::kMaxSupportedFramesInFlight + 1;
    const uint64_t retireClock = m_RetireClock;
    std::erase_if(vp.RetiredInstanceBuffers,
                  [this, retireClock](const RetiredBuffer& retired)
                  {
                      if (retireClock - retired.FrameStamp <= kRetireMargin)
                          return false;
                      if (m_Device && retired.Buffer.IsValid())
                          m_Device->DestroyBuffer(retired.Buffer);
                      return true;
                  });
}

void GITraceSceneService::DestroyViewpointBuffers(ViewpointState& vp)
{
    if (m_Device)
    {
        for (const RetiredBuffer& retired : vp.RetiredInstanceBuffers)
        {
            if (retired.Buffer.IsValid())
                m_Device->DestroyBuffer(retired.Buffer);
        }
        if (vp.TlasInstanceStaging.IsValid())
            m_Device->DestroyBuffer(vp.TlasInstanceStaging);
    }
    vp.RetiredInstanceBuffers.clear();
    vp.TlasInstanceStaging = {};
    vp.StagedInstanceHash = 0;
}

bool GITraceSceneService::ClaimViewpoint(uint32_t viewpointIndex, const char* debugName)
{
    if (viewpointIndex >= kMaxViewpoints || !m_SceneAS)
        return false;
    ViewpointState& vp = m_Viewpoints[viewpointIndex];
    if (vp.Claimed && (vp.TlasSlot.IsValid() || vp.AliasesPrimary))
        return true;
    vp.AliasesPrimary = false;
    if (!vp.TlasSlot.IsValid())
    {
        vp.TlasSlot = m_SceneAS->AcquireTlasChannel(debugName ? debugName : DefaultChannelName(viewpointIndex));
        if (!vp.TlasSlot.IsValid())
            return false;
    }
    vp.Claimed = true;
    if (m_GpuScene)
        m_GpuScene->EnableChangedSlotLog();
    return true;
}

void GITraceSceneService::ReleaseViewpoint(uint32_t viewpointIndex)
{
    if (viewpointIndex >= kMaxViewpoints)
        return;
    ViewpointState& vp = m_Viewpoints[viewpointIndex];
    if (viewpointIndex == 0u && m_Viewpoints[1].AliasesPrimary)
        m_Viewpoints[1].AliasesPrimary = false;
    ReleaseViewpointSlot(vp);
    RetireViewpointStagingBuffer(vp);
    vp.Claimed = false;
    vp.AliasesPrimary = false;
    vp.HasAnchorSector = false;
    if (!HasAnyClaimedViewpoint())
        m_StaticSet.Reset();
}

bool GITraceSceneService::IsViewpointClaimed(uint32_t viewpointIndex) const
{
    return viewpointIndex < kMaxViewpoints && m_Viewpoints[viewpointIndex].Claimed;
}

bool GITraceSceneService::HasAnyClaimedViewpoint() const
{
    for (const ViewpointState& vp : m_Viewpoints)
    {
        if (vp.Claimed)
            return true;
    }
    return false;
}

bool GITraceSceneService::HasPendingRetiredBuffers() const
{
    for (const ViewpointState& vp : m_Viewpoints)
    {
        if (!vp.RetiredInstanceBuffers.empty())
            return true;
    }
    return false;
}

bool GITraceSceneService::IsViewpointAliasingPrimary(uint32_t viewpointIndex) const
{
    return viewpointIndex == 1u && m_Viewpoints[1].Claimed && m_Viewpoints[1].AliasesPrimary &&
           m_Viewpoints[0].Claimed;
}

Rendering::TlasSlotHandle GITraceSceneService::GetTlasSlot(uint32_t viewpointIndex) const
{
    if (viewpointIndex >= kMaxViewpoints)
        return {};
    if (IsViewpointAliasingPrimary(viewpointIndex))
        return m_Viewpoints[0].TlasSlot;
    return m_Viewpoints[viewpointIndex].TlasSlot;
}

const DDGITraceFrame& GITraceSceneService::GetTraceFrame(uint32_t viewpointIndex) const
{
    if (viewpointIndex >= kMaxViewpoints)
        return m_Viewpoints[0].TraceFrame;
    if (IsViewpointAliasingPrimary(viewpointIndex))
        return m_Viewpoints[0].TraceFrame;
    return m_Viewpoints[viewpointIndex].TraceFrame;
}

uint32_t GITraceSceneService::GetBuiltInstanceCount(uint32_t viewpointIndex) const
{
    if (viewpointIndex >= kMaxViewpoints)
        return 0u;
    if (IsViewpointAliasingPrimary(viewpointIndex))
        return m_Viewpoints[0].BuiltInstanceCount;
    return m_Viewpoints[viewpointIndex].BuiltInstanceCount;
}

bool GITraceSceneService::IsTlasReady(uint32_t viewpointIndex) const
{
    if (viewpointIndex >= kMaxViewpoints)
        return false;
    if (IsViewpointAliasingPrimary(viewpointIndex))
        return IsTlasReady(0u);
    const ViewpointState& vp = m_Viewpoints[viewpointIndex];
    return vp.Claimed && vp.TlasSlot.IsValid() && (vp.TlasContentValid || static_cast<bool>(vp.TlasBuildExecuted));
}

Mathematics::Vector3Int GITraceSceneService::GetAnchorSector(uint32_t viewpointIndex) const
{
    if (viewpointIndex >= kMaxViewpoints)
        return Mathematics::Vector3Int{};
    return m_Viewpoints[viewpointIndex].AnchorSector;
}

size_t GITraceSceneService::GetRetiredStagingBufferCount(uint32_t viewpointIndex) const
{
    if (viewpointIndex >= kMaxViewpoints)
        return 0u;
    return m_Viewpoints[viewpointIndex].RetiredInstanceBuffers.size();
}

void GITraceSceneService::BuildTlasInstances(std::span<const Rendering::GPUInstance> instances,
                                             std::span<const DDGISkinnedGeometry::SkinnedTlasRow> skinnedRows,
                                             std::span<const Rendering::TlasInstanceData> extraTerrainRows,
                                             const Mathematics::Vector3Int& anchorSector,
                                             std::vector<Rendering::TlasInstanceData>& outRows,
                                             uint32_t* outTerrainRowCount) const
{
    if (outTerrainRowCount != nullptr)
        *outTerrainRowCount = 0u;
    outRows.clear();
    if (!m_SceneAS)
        return;

    outRows.reserve(instances.size() + skinnedRows.size() + extraTerrainRows.size());
    for (uint32_t i = 0; i < static_cast<uint32_t>(instances.size()); ++i)
    {
        const Rendering::GPUInstance& inst = instances[i];
        if (inst.skinPaletteOffset != 0u)
            continue;
        if (!DDGITracesInstance(inst))
            continue;
        if (!m_SceneAS->IsBlasReady(inst.meshIndex))
            continue;

        Mathematics::Matrix4x4 relativeMatrix;
        if (!ComposeTracedInstanceMatrix(inst, anchorSector, relativeMatrix))
            continue;

        const bool isMover = m_StaticSet.IsMoverSlot(i);
        const bool isFoliage = m_StaticSet.IsFoliageMaterial(inst.materialIndex);
        const uint32_t traceMask = ClassifyGITraceMask(inst, isMover, isFoliage);

        const uint32_t customIndex = i & 0x00FFFFFFu;
        if (IsGITerrainCustomIndex(customIndex))
        {
            assert(false && "GPUScene instance index collided with kGITerrainCustomIndexTag");
            continue;
        }

        Rendering::TlasInstanceData dst{};
        WriteTlasTransform3x4(relativeMatrix, dst);
        dst.CustomIndexAndMask = customIndex | (traceMask << 24);
        dst.SbtOffsetAndFlags = Rendering::kTlasInstanceFlagTriangleFacingCullDisable << 24;
        dst.BlasAddress = m_SceneAS->GetBlasAddress(inst.meshIndex);
        outRows.push_back(dst);
    }

    for (const DDGISkinnedGeometry::SkinnedTlasRow& row : skinnedRows)
    {
        if (row.InstanceIndex >= instances.size())
            continue;
        const Rendering::GPUInstance& inst = instances[row.InstanceIndex];
        if (!DDGITracesInstance(inst))
            continue;

        Mathematics::Matrix4x4 relativeMatrix;
        if (!ComposeTracedInstanceMatrix(inst, anchorSector, relativeMatrix))
            continue;

        const bool isFoliage = m_StaticSet.IsFoliageMaterial(inst.materialIndex);
        const uint32_t traceMask = ClassifyGITraceMask(inst, /*isMover=*/true, isFoliage);

        const uint32_t customIndex = row.InstanceIndex & 0x00FFFFFFu;
        if (IsGITerrainCustomIndex(customIndex))
        {
            assert(false && "Skinned GPUScene instance index collided with kGITerrainCustomIndexTag");
            continue;
        }

        Rendering::TlasInstanceData dst{};
        WriteTlasTransform3x4(relativeMatrix, dst);
        dst.CustomIndexAndMask = customIndex | (traceMask << 24);
        dst.SbtOffsetAndFlags = Rendering::kTlasInstanceFlagTriangleFacingCullDisable << 24;
        dst.BlasAddress = row.BlasAddress;
        outRows.push_back(dst);
    }

    const size_t sceneRowCount = outRows.size();
    for (const Rendering::TlasInstanceData& terrainRow : extraTerrainRows)
    {
        if (terrainRow.BlasAddress == 0u)
            continue;
        outRows.push_back(terrainRow);
    }
    if (outTerrainRowCount != nullptr)
        *outTerrainRowCount = static_cast<uint32_t>(outRows.size() - sceneRowCount);
}

bool GITraceSceneService::TickViewpoint(Rendering::RenderGraph::RGFrame& frame, ViewpointTickDesc& desc)
{
    namespace RG = Rendering::RenderGraph;
    if (desc.ViewpointIndex >= kMaxViewpoints || !m_Device || !m_GpuScene || !m_SceneAS)
        return false;
    Rendering::IAccelerationStructureBackend* backend = m_SceneAS->GetBackend();
    if (!backend)
        return false;

    ViewpointState& vp = m_Viewpoints[desc.ViewpointIndex];

    // Viewpoint 1 aliases Viewpoint 0 when both share an anchor sector. Keep Viewpoint 1's
    // TLAS slot allocated while claimed so sector-edge crossings never burn new slot indices;
    // invalidate its build state and retire its staging buffer through the frame-margin ring.
    if (desc.ViewpointIndex == 1u && m_Viewpoints[0].Claimed && m_Viewpoints[0].HasAnchorSector &&
        m_Viewpoints[0].TlasSlot.IsValid() && m_Viewpoints[0].AnchorSector == desc.AnchorSector)
    {
        if (vp.TlasSlot.IsValid() && !vp.AliasesPrimary)
        {
            InvalidateViewpointBuildState(vp);
            RetireViewpointStagingBuffer(vp);
        }
        vp.Claimed = true;
        vp.AliasesPrimary = true;
        vp.AnchorSector = desc.AnchorSector;
        vp.HasAnchorSector = true;
        return IsTlasReady(0u);
    }

    // Detach Viewpoint 1 alias when Viewpoint 0 moves to a different sector.
    if (desc.ViewpointIndex == 0u && m_Viewpoints[1].AliasesPrimary && m_Viewpoints[1].AnchorSector != desc.AnchorSector)
        m_Viewpoints[1].AliasesPrimary = false;

    vp.AliasesPrimary = false;
    if (!vp.TlasSlot.IsValid())
    {
        if (!ClaimViewpoint(desc.ViewpointIndex, DefaultChannelName(desc.ViewpointIndex)))
            return false;
    }
    vp.Claimed = true;
    vp.AnchorSector = desc.AnchorSector;
    vp.HasAnchorSector = true;

    // Confirm execution of any prior TLAS build before evaluating the epoch/hash gate.
    if (vp.TlasBuildExecuted)
    {
        if (vp.TlasBuildExecuted->load(std::memory_order_acquire))
        {
            vp.TlasContentValid = true;
            vp.BuiltInstanceHash = vp.PendingTlasHash;
            vp.TraceFrame.Confirm();
        }
        vp.TlasBuildExecuted.reset();
    }

    // Collect pending static BLAS builds before the epoch gate so new meshes build on quiet frames.
    std::shared_ptr<SceneAccelerationStructureService::BuildConfirmToken> blasConfirmToken;
    m_SceneAS->CollectPendingBuilds(m_PendingBlasBuildsScratch, blasConfirmToken);

    const uint64_t contentEpoch = m_GpuScene->GetContentEpoch();
    const bool epochChanged = !vp.HaveContentEpoch || contentEpoch != vp.LastContentEpoch;
    vp.HaveContentEpoch = true;
    vp.LastContentEpoch = contentEpoch;

    const uint64_t blasAddressEpoch = m_SceneAS->GetBlasAddressEpoch();
    const bool blasAddressChanged = blasAddressEpoch != vp.LastBlasAddressEpoch;
    vp.LastBlasAddressEpoch = blasAddressEpoch;

    const uint64_t maskEpoch = m_StaticSet.GetMaskEpoch();
    const bool maskChanged = maskEpoch != vp.LastMaskEpoch;
    vp.LastMaskEpoch = maskEpoch;

    std::span<const Rendering::TlasInstanceData> effectiveTerrainRows{};
    if (desc.ViewpointIndex == 0u && m_TerrainBlasRings != nullptr)
    {
        const auto ringsAlive = m_TerrainBlasRingsAlive.lock();
        if (!ringsAlive || !ringsAlive->load(std::memory_order_acquire))
        {
            m_TerrainBlasRings = nullptr;
            m_TerrainBlasRingsAlive.reset();
        }
        else if (m_TerrainBlasRings->HasLastAnchorSector())
        {
            const Mathematics::Vector3Int terrainSector = m_TerrainBlasRings->GetLastAnchorSector();
            if (terrainSector == desc.AnchorSector)
            {
                effectiveTerrainRows = m_TerrainBlasRings->GetTlasRows();
            }
            else if (!m_TerrainBlasRings->GetTlasRows().empty())
            {
                Logger::Log::Warning(
                    "GITraceScene[vp=0]: skipped terrain TLAS rows built for sector ({}, {}, {}) != anchor ({}, {}, {})",
                    terrainSector.x, terrainSector.y, terrainSector.z, desc.AnchorSector.x, desc.AnchorSector.y,
                    desc.AnchorSector.z);
            }
        }
    }

    const uint64_t terrainRowsHash =
        effectiveTerrainRows.empty()
            ? 0u
            : Hashing::Fnv1a64Values(Hashing::kFnv1a64OffsetBasis, effectiveTerrainRows);
    const bool terrainChanged =
        (terrainRowsHash != vp.LastTerrainRowsHash) || (effectiveTerrainRows.empty() == vp.HadTerrainRows);

    const bool anyBlasReady = desc.AnyBlasBecameReady || m_SceneAS->BlasBecameReadyThisFrame();
    const bool sectorStale = vp.TraceFrame.IsStale(desc.AnchorSector);
    const bool skinnedActive = !desc.PendingSkinnedBuilds.empty() || !desc.SkinnedRows.empty();
    const bool needRefresh = epochChanged || anyBlasReady || blasAddressChanged || maskChanged || terrainChanged ||
                             sectorStale || !vp.TlasContentValid || skinnedActive || vp.HadSkinnedRows;

    bool doTlasBuild = false;
    bool tlasSetupFailed = false;
    Rendering::BufferHandle instanceBuffer{};
    uint32_t instanceCount = 0;
    uint32_t terrainTileCount = 0;
    if (needRefresh)
    {
        BuildTlasInstances(desc.Instances, desc.SkinnedRows, effectiveTerrainRows, desc.AnchorSector,
                           m_TlasRowsScratch, &terrainTileCount);
        instanceCount = static_cast<uint32_t>(m_TlasRowsScratch.size());
        const uint32_t sceneInstanceCount = instanceCount - terrainTileCount;
        vp.HadSkinnedRows = !desc.SkinnedRows.empty();
        vp.HadTerrainRows = !effectiveTerrainRows.empty();
        vp.LastTerrainRowsHash = terrainRowsHash;

        const uint64_t refreshHash = HashTlasInstanceRows(m_TlasRowsScratch, desc.AnchorSector);
        doTlasBuild = !vp.TlasContentValid || sectorStale || refreshHash != vp.BuiltInstanceHash ||
                      !desc.PendingSkinnedBuilds.empty();

        if (doTlasBuild)
        {
            if (vp.TlasInstanceStaging.IsValid() && refreshHash == vp.StagedInstanceHash)
            {
                instanceBuffer = vp.TlasInstanceStaging;
            }
            else
            {
                Rendering::BufferDesc instDesc{};
                instDesc.size = std::max<uint64_t>(instanceCount, 1u) * sizeof(Rendering::TlasInstanceData);
                instDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::AccelerationStructureBuildInput |
                                                       Rendering::BufferUsage::ShaderDeviceAddress);
                instDesc.memoryUsage = Rendering::BufferMemoryUsage::Upload;
                instDesc.flags = Rendering::BufferCreateFlags::PersistentlyMapped;
                instDesc.debugName = DefaultStagingBufferName(desc.ViewpointIndex);
                instanceBuffer = m_Device->CreateBuffer(instDesc);
                void* instanceMapped = instanceBuffer.IsValid() ? m_Device->MapBuffer(instanceBuffer) : nullptr;
                if (!instanceMapped)
                {
                    if (instanceBuffer.IsValid())
                        m_Device->DestroyBuffer(instanceBuffer);
                    tlasSetupFailed = true;
                }
                else
                {
                    if (instanceCount > 0u)
                    {
                        std::memcpy(instanceMapped, m_TlasRowsScratch.data(),
                                    static_cast<size_t>(instanceCount) * sizeof(Rendering::TlasInstanceData));
                    }
                    RetireViewpointStagingBuffer(vp);
                    vp.TlasInstanceStaging = instanceBuffer;
                    vp.StagedInstanceHash = refreshHash;
                }
            }

            if (!tlasSetupFailed && !backend->PrepareTlas(vp.TlasSlot, instanceCount))
                tlasSetupFailed = true;

            if (tlasSetupFailed)
            {
                // Invalidate TLAS confirmation without dropping pending BLAS builds below.
                InvalidateViewpointBuildState(vp);
                doTlasBuild = false;
            }
            else
            {
                const bool shouldLogRebuild =
                    !vp.LoggedInitialBuild || sceneInstanceCount != vp.LastLoggedInstanceCount ||
                    desc.Instances.size() != vp.LastLoggedTotalInstanceCount ||
                    desc.AnchorSector != vp.LastLoggedAnchorSector;
                if (shouldLogRebuild)
                {
                    Logger::Log::Info(
                        "GITraceScene[vp={}]: trace scene rebuilt with {} of {} instances and {} terrain tiles at sector ({}, {}, {})",
                        desc.ViewpointIndex, sceneInstanceCount, desc.Instances.size(), terrainTileCount,
                        desc.AnchorSector.x, desc.AnchorSector.y, desc.AnchorSector.z);
                    vp.LoggedInitialBuild = true;
                    vp.LastLoggedInstanceCount = sceneInstanceCount;
                    vp.LastLoggedTotalInstanceCount = desc.Instances.size();
                    vp.LastLoggedAnchorSector = desc.AnchorSector;
                }
                vp.PendingTlasHash = refreshHash;
                vp.BuiltInstanceCount = instanceCount;
                vp.TlasContentValid = false;
                vp.TraceFrame.Stage(desc.AnchorSector);
                vp.TlasBuildExecuted = m_TlasConfirmTokenPool.Acquire();
            }
        }
    }

    if (doTlasBuild || !m_PendingBlasBuildsScratch.empty() || !desc.PendingSkinnedBuilds.empty())
    {
        const bool recordTlas = doTlasBuild;
        auto tlasExecuted = vp.TlasBuildExecuted;
        static_assert(std::is_trivially_copyable_v<SceneAccelerationStructureService::PendingBlasBuild>,
                      "Keep PendingBlasBuild trivially copyable for std::copy into the RGFrame arena");
        std::span<const SceneAccelerationStructureService::PendingBlasBuild> blasBuilds;
        if (!m_PendingBlasBuildsScratch.empty())
        {
            const std::span<SceneAccelerationStructureService::PendingBlasBuild> arenaBuilds =
                frame.AllocateArrayForOverwrite<SceneAccelerationStructureService::PendingBlasBuild>(
                    m_PendingBlasBuildsScratch.size());
            std::copy(m_PendingBlasBuildsScratch.begin(), m_PendingBlasBuildsScratch.end(), arenaBuilds.begin());
            blasBuilds = arenaBuilds;
        }
        const std::span<const DDGISkinnedGeometry::PendingSkinnedBuild> skinnedBuilds = desc.PendingSkinnedBuilds;
        auto skinnedConfirm = std::move(desc.SkinnedConfirmToken);
        const Rendering::TlasSlotHandle tlasSlot = vp.TlasSlot;
        const char* passName = desc.PassName ? desc.PassName : DefaultPassName(desc.ViewpointIndex);
        const char* tlasName = desc.TlasDebugName ? desc.TlasDebugName : DefaultTlasDebugName(desc.ViewpointIndex);
        const RG::RGAccelerationStructure tlasRG =
            recordTlas ? frame.ImportAccelerationStructure(tlasName, tlasSlot) : RG::RGAccelerationStructure{};

        frame.AddPass(
            passName, Rendering::PassPhase::kEarlySetup,
            [skinnedBuilds, tlasRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                if (tlasRG.IsValid())
                    p.Write(tlasRG);
                for (const auto& b : skinnedBuilds)
                {
                    if (b.SkinnedRG.IsValid())
                        p.Read(b.SkinnedRG, RG::RGBufferRead::Storage);
                }
            },
            [backend, blasBuilds, skinnedBuilds, skinnedConfirm, blasConfirmToken, tlasSlot, instanceBuffer,
             instanceCount, recordTlas, tlasExecuted](RG::RGContext& ctx)
            {
                if (!ctx.Cmd)
                    return;
                backend->RecordPreBuildBarrier(*ctx.Cmd);
                for (const auto& b : blasBuilds)
                    backend->RecordBlasBuild(*ctx.Cmd, b.Handle, b.Geometry);
                for (const auto& b : skinnedBuilds)
                    backend->RecordBlasBuild(*ctx.Cmd, b.Handle, b.Geometry);
                if (recordTlas)
                    backend->RecordTlasBuild(*ctx.Cmd, tlasSlot, instanceBuffer, 0, instanceCount);
                if (blasConfirmToken)
                    blasConfirmToken->MarkExecuted();
                if (skinnedConfirm)
                    skinnedConfirm->store(true, std::memory_order_release);
                if (tlasExecuted)
                    tlasExecuted->store(true, std::memory_order_release);
            });
    }

    if (tlasSetupFailed)
        return false;
    return vp.TlasContentValid || static_cast<bool>(vp.TlasBuildExecuted);
}

}  // namespace GameEngine::Engine::Renderer
