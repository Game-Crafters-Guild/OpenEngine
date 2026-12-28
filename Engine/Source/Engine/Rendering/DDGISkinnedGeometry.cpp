#include "Engine/Rendering/DDGISkinnedGeometry.h"

#include "DDGISkinnedGeometryDetail.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Logger/Logger.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <span>
#include <type_traits>

namespace GameEngine::Engine::Renderer
{
namespace
{
namespace RG = Rendering::RenderGraph;

// Mirrors ddgi_skin_positions.comp's DDGISkinParams (std140, two uvec4s).
struct SkinParamsUBO
{
    uint32_t VertexCount = 0;
    uint32_t CoreStrideFloats = 0;
    uint32_t PaletteOffset = 0;
    uint32_t HasSecondInfluence = 0;
    uint32_t Uv0OffsetFloats = 0xFFFFFFFFu;
    uint32_t VertexOffset = 0;
    uint32_t NormalOffsetFloats = 0xFFFFFFFFu;
    uint32_t Pad0 = 0;
};

// [pos.xyz | normal.xyz | uv.xy] — ddgi_skin_positions.comp's output record,
// byte-identical to SceneBvh::ThreadedBvh::VertexData so the software lane
// refits BVH ranges by verbatim copy. One posed buffer serves the BLAS build,
// the hardware hit-shade geometry row (UV0 at byte 24) and the software
// lane's posed vertex records.
constexpr uint32_t kSkinnedVertexStrideBytes = 32;
constexpr uint32_t kSkinnedUv0OffsetBytes = 24;

constexpr uint32_t kMaxSkinnedEntries = 1024;     // fail-visible ceiling, far above real content
constexpr uint32_t kMaxSkinnedVertices = 1u << 20;
constexpr uint64_t kRetireAfterTicks = 600;       // ~10 s of absence at 60 Hz
constexpr uint64_t kBufferRetireMargin = Rendering::IDevice::kMaxSupportedFramesInFlight + 1;
constexpr uint32_t kSkinGroupSize = 64;           // ddgi_skin_positions.comp local_size_x

// Core interleaved vertex: position (vec3), then normal (vec3) when present,
// then UV0 — the same layout law SceneAS's CoreVertexUV0Offset encodes.
uint32_t CoreVertexUv0OffsetFloats(Rendering::VertexAttributeFlags flags)
{
    using Rendering::VertexAttributeFlags;
    if ((flags & VertexAttributeFlags::HasUV0) == VertexAttributeFlags::None)
        return 0xFFFFFFFFu;
    uint32_t offsetFloats = 3u;
    if ((flags & VertexAttributeFlags::HasNormal) != VertexAttributeFlags::None)
        offsetFloats += 3u;
    return offsetFloats;
}

uint32_t CoreVertexNormalOffsetFloats(Rendering::VertexAttributeFlags flags)
{
    using Rendering::VertexAttributeFlags;
    if ((flags & VertexAttributeFlags::HasNormal) == VertexAttributeFlags::None)
        return 0xFFFFFFFFu;
    return 3u;  // right after position
}

uint64_t EntryKey(uint32_t runtimeId, uint32_t meshIndex)
{
    return (static_cast<uint64_t>(runtimeId) << 32) | meshIndex;
}

}  // namespace

DDGISkinnedGeometry::DDGISkinnedGeometry(Rendering::IDevice* device,
                                         Rendering::MeshGPURegistry* meshRegistry,
                                         SceneAccelerationStructureService* sceneAS)
    : m_Device(device), m_MeshRegistry(meshRegistry), m_SceneAS(sceneAS)
{
}

DDGISkinnedGeometry::~DDGISkinnedGeometry()
{
    Rendering::IAccelerationStructureBackend* backend = m_SceneAS ? m_SceneAS->GetBackend() : nullptr;
    for (auto& [key, entry] : m_Entries)
    {
        if (backend && entry.Blas.IsValid())
            backend->DestroyBlas(entry.Blas);
        if (m_Device && entry.SkinnedPositions.IsValid())
            m_Device->DestroyBuffer(entry.SkinnedPositions);
    }
    for (const RetiredBuffer& r : m_RetiredBuffers)
        if (m_Device && r.Buffer.IsValid())
            m_Device->DestroyBuffer(r.Buffer);
}

void DDGISkinnedGeometry::AbandonDeviceObjects(Rendering::IDevice* device)
{
    m_Device = device;
    m_Entries.clear();
    m_RetiredBuffers.clear();
    m_TickMeshInfo.clear();
    m_TickTouchedKeys.clear();
    m_TickTouched.clear();
    m_TickUnreadyCandidates.clear();
    m_TickReadyCandidates.clear();
    m_TickTlasRows.clear();
    m_TickOutHandles.clear();
    m_ConfirmTokenPool.Clear();
    m_SkinPipeline = {};
    m_SkinSet0Layout = {};
    m_SkinMeta.reset();
    m_SkinLoadAttempted = false;
}

void DDGISkinnedGeometry::RetireAll()
{
    for (auto& [key, entry] : m_Entries)
        RetireEntry(entry);
    m_Entries.clear();
}

bool DDGISkinnedGeometry::LoadKernelIfNeeded()
{
    if (m_SkinLoadAttempted)
        return m_SkinPipeline.IsValid();
    m_SkinLoadAttempted = true;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg("Shaders/ddgi_skin_positions.shaderpkg",
                                 m_Device->PreferredShaderSource(), pkg, &loadErr))
    {
        Logger::Log::Warning("DDGISkinnedGeometry: failed to load skin kernel: {}", loadErr);
        return false;
    }
    auto itCs = pkg.stageBytes.find("cs");
    if (itCs == pkg.stageBytes.end() || itCs->second.empty())
    {
        Logger::Log::Warning("DDGISkinnedGeometry: skin kernel missing cs stage");
        return false;
    }

    m_SkinMeta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));
    if (const auto missing = FindMissingSkinBinding(*m_SkinMeta))
    {
        Logger::Log::Error(
            "DDGISkinnedGeometry: Shaders/ddgi_skin_positions.shaderpkg has no set-0 binding '{}' "
            "of the type this pass writes; skinned meshes stay out of GI",
            *missing);
        m_SkinMeta.reset();
        return false;
    }

    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(itCs->second));
    cd.DebugName = "DDGI.SkinPositions";

    m_SkinSet0Layout = Rendering::DescriptorSetLayoutDesc{};
    auto patchLayout = [this](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& dsl)
    {
        if (setIndex == 0)
            m_SkinSet0Layout = dsl;
    };
    std::string err;
    Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, *m_SkinMeta, cd, Rendering::MaterialBuilder::MergeMode::Auto, {true, 128},
        patchLayout, &err);

    m_SkinPipeline = m_Device->InternComputePipeline(std::move(cd));
    return m_SkinPipeline.IsValid();
}

void DDGISkinnedGeometry::RetireEntry(Entry& entry)
{
    if (Rendering::IAccelerationStructureBackend* backend =
            m_SceneAS ? m_SceneAS->GetBackend() : nullptr;
        backend && entry.Blas.IsValid())
        backend->DestroyBlas(entry.Blas);  // backend defers past frames in flight
    if (entry.SkinnedPositions.IsValid())
        m_RetiredBuffers.push_back(RetiredBuffer{entry.SkinnedPositions, m_TickClock});
    entry.Blas = {};
    entry.SkinnedPositions = {};
    entry.PendingConfirm.reset();
}

bool DDGISkinnedGeometry::TryGetPosedBuffer(uint32_t runtimeId, uint32_t meshIndex,
                                            uint32_t expectedVertexCount, PosedBuffer& out) const
{
    const auto it = m_Entries.find(EntryKey(runtimeId, meshIndex));
    if (it == m_Entries.end() || !it->second.SkinnedPositions.IsValid() ||
        it->second.VertexCount != expectedVertexCount || !it->second.PosedRG.IsValid())
        return false;
    out.Buffer = it->second.SkinnedPositions;
    out.RG = it->second.PosedRG;
    out.Bytes = static_cast<uint64_t>(it->second.VertexCount) * kSkinnedVertexStrideBytes;
    return true;
}

DDGISkinnedGeometry::TickResult DDGISkinnedGeometry::Tick(
    RG::RGFrame& frame, const std::vector<Rendering::GPUInstance>& instances,
    Rendering::BufferHandle paletteBuffer, uint64_t paletteBytes, bool hardwareLane)
{
    TickResult result;
    ++m_TickClock;

    m_TickMeshInfo.clear();
    m_TickTouchedKeys.clear();
    m_TickTouched.clear();
    m_TickUnreadyCandidates.clear();
    m_TickReadyCandidates.clear();
    m_TickTlasRows.clear();
    m_TickOutHandles.clear();

    // RG resource ids are per-frame: last frame's imported posed handles must
    // die before ANY exit from this function, or an early-out tick (palette
    // not yet valid, kernel missing) leaves stale ids that TryGetPosedBuffer
    // would serve into this frame's pass declarations.
    for (auto& [key, entry] : m_Entries)
        entry.PosedRG = {};

    // Drain retired buffers past the in-flight margin.
    std::erase_if(m_RetiredBuffers,
                  [this](const RetiredBuffer& r)
                  {
                      if (m_TickClock - r.TickStamp <= kBufferRetireMargin)
                          return false;
                      m_Device->DestroyBuffer(r.Buffer);
                      return true;
                  });

    Rendering::IAccelerationStructureBackend* backend =
        m_SceneAS ? m_SceneAS->GetBackend() : nullptr;
    if ((hardwareLane && !backend) || !paletteBuffer.IsValid() || paletteBytes == 0)
        return result;
    if (!LoadKernelIfNeeded())
        return result;

    // Latch last tick's exec confirmations: a confirmed build makes the
    // entry's BLAS content trustworthy for TLAS inclusion.
    for (auto& [key, entry] : m_Entries)
    {
        if (entry.PendingConfirm && entry.PendingConfirm->load(std::memory_order_acquire))
        {
            entry.Ready = true;
            entry.PendingConfirm.reset();
        }
    }

    // Skinned mesh info, resolved fresh each tick (streams can repool on
    // reload; the registry sweep is a flat walk and skinned entries are few).
    m_MeshRegistry->ForEachEntry(
        [this](const Rendering::MeshGPUEntry& entry)
        {
            using Rendering::VertexAttributeFlags;
            if ((entry.vertexFlags & VertexAttributeFlags::HasJoints) == VertexAttributeFlags::None ||
                (entry.vertexFlags & VertexAttributeFlags::HasWeights) == VertexAttributeFlags::None)
                return;
            if (entry.indexCount < 3u || entry.topology != Rendering::PrimitiveTopology::TriangleList)
                return;
            const uint32_t coreStride = m_MeshRegistry->GetEntryCoreStrideBytes(entry);
            if (coreStride < 12u || (coreStride % 4u) != 0u)
                return;
            Rendering::MeshGPUEntryBindings bindings{};
            if (!m_MeshRegistry->TryGetDrawableBindings(entry, bindings))
                return;
            if (!bindings.jointsVB.IsValid() || !bindings.weightsVB.IsValid())
                return;
            SkinnedMeshInfo info;
            info.CoreVB = bindings.coreVB;
            info.JointsVB = bindings.jointsVB;
            info.WeightsVB = bindings.weightsVB;
            info.Joints1VB = bindings.joints1VB;
            info.Weights1VB = bindings.weights1VB;
            info.IndexBuffer = bindings.indexBuffer;
            info.CoreStrideBytes = coreStride;
            info.VertexOffset = entry.vertexOffset;
            // The ray-tracing pose skins LOD0's block and draws LOD0's indices.
            info.VertexCount = entry.LevelZeroVertexCount(coreStride);
            info.FirstIndex = entry.firstIndex;
            info.IndexCount = entry.indexCount;
            info.IndexType = entry.indexType;
            info.Uv0OffsetFloats = CoreVertexUv0OffsetFloats(entry.vertexFlags);
            info.NormalOffsetFloats = CoreVertexNormalOffsetFloats(entry.vertexFlags);
            info.HasSecondInfluence =
                (entry.vertexFlags & VertexAttributeFlags::HasJoints1) != VertexAttributeFlags::None &&
                (entry.vertexFlags & VertexAttributeFlags::HasWeights1) != VertexAttributeFlags::None &&
                bindings.joints1VB.IsValid() && bindings.weights1VB.IsValid();
            if (info.VertexCount == 0 || info.VertexCount > kMaxSkinnedVertices)
                return;
            m_TickMeshInfo.emplace(entry.gpuMeshIndex, info);
        });

    // Hardware lane: unready entries get initial Build immediately; ready entries
    // fair-rotate through Refit under kMaxHardwareRefitsPerTick, skipping both
    // skinning and refit when deferred so SkinnedPositions and Blas stay paired.
    // Eligibility is the MESH carrying joints, not the palette being live: an
    // instance drawn at bind pose (skinPaletteOffset 0 — no active animation)
    // still renders, so it must still occlude and bounce. Palette offset 0 is
    // the atlas's identity block, so the skin dispatch produces exactly the
    // bind pose; such instances share one entry per mesh (runtimeId 0 key),
    // deduped below, since their pose is identical by construction.
    for (uint32_t i = 0; i < instances.size(); ++i)
    {
        const Rendering::GPUInstance& inst = instances[i];
        auto itInfo = m_TickMeshInfo.find(inst.meshIndex);
        if (itInfo == m_TickMeshInfo.end())
            continue;
        const SkinnedMeshInfo& info = itInfo->second;

        const float* m = inst.transform.Data();
        bool sane = std::isfinite(inst.boundingRadius);
        for (int f = 0; f < 16 && sane; ++f)
            sane = std::isfinite(m[f]);
        if (!sane)
            continue;

        const uint64_t key =
            EntryKey(inst.skinPaletteOffset != 0u ? inst.runtimeId : 0u, inst.meshIndex);
        const bool firstTouch = m_TickTouchedKeys.insert(key).second;
        auto itEntry = m_Entries.find(key);
        if (itEntry != m_Entries.end())
        {
            Entry& existing = itEntry->second;
            if (existing.VertexCount != info.VertexCount)
            {
                // Repooled or reimported mesh under the same key: retire the stale
                // BLAS storage and recreate on the next tick.
                RetireEntry(existing);
                m_Entries.erase(itEntry);
                continue;
            }
            assert(existing.Blas.IsValid() == hardwareLane &&
                   "DDGISkinnedGeometry: caller must call RetireAll() before switching between "
                   "software and hardware lanes");
        }
        if (itEntry == m_Entries.end())
        {
            if (m_Entries.size() >= kMaxSkinnedEntries)
            {
                if (!m_WarnedOverCap)
                {
                    m_WarnedOverCap = true;
                    Logger::Log::Warning(
                        "DDGISkinnedGeometry: over {} skinned instances — further ones are "
                        "absent from GI until entries retire (first occurrence, then silent)",
                        kMaxSkinnedEntries);
                }
                continue;
            }
            Entry fresh;
            fresh.VertexCount = info.VertexCount;
            fresh.HasUv0 = info.Uv0OffsetFloats != 0xFFFFFFFFu;

            Rendering::BufferDesc bd{};
            bd.size = static_cast<uint64_t>(info.VertexCount) * kSkinnedVertexStrideBytes;
            bd.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage);
            if (hardwareLane)
            {
                bd.usage |= static_cast<uint32_t>(Rendering::BufferUsage::AccelerationStructureBuildInput |
                                                  Rendering::BufferUsage::ShaderDeviceAddress);
            }
            bd.debugName = "DDGI.SkinnedPositions";
            fresh.SkinnedPositions = m_Device->CreateBuffer(bd);
            if (!fresh.SkinnedPositions.IsValid())
                continue;

            if (hardwareLane)
            {
                fresh.SkinnedPositionsAddress = m_Device->GetBufferDeviceAddress(fresh.SkinnedPositions);

                fresh.Geometry.VertexAddress = fresh.SkinnedPositionsAddress;
                fresh.Geometry.VertexStrideBytes = kSkinnedVertexStrideBytes;
                fresh.Geometry.FirstVertex = 0;  // dense output; index values stay mesh-local
                fresh.Geometry.MaxVertex = info.VertexCount - 1u;
                fresh.Geometry.IndexAddress = m_Device->GetBufferDeviceAddress(info.IndexBuffer);
                fresh.Geometry.FirstIndex = info.FirstIndex;
                fresh.Geometry.IndexCount = info.IndexCount;
                fresh.Geometry.IndexKind = static_cast<Rendering::IndexType>(info.IndexType);
                if (fresh.Geometry.VertexAddress == 0 || fresh.Geometry.IndexAddress == 0)
                {
                    m_RetiredBuffers.push_back(RetiredBuffer{fresh.SkinnedPositions, m_TickClock});
                    continue;
                }
                fresh.Blas = backend->CreateBlas(Rendering::BlasDesc{
                    fresh.Geometry, Rendering::BlasBuildFlags::AllowUpdate, "DDGI.SkinnedBlas"});
                if (!fresh.Blas.IsValid())
                {
                    m_RetiredBuffers.push_back(RetiredBuffer{fresh.SkinnedPositions, m_TickClock});
                    continue;
                }
                fresh.BlasAddress = backend->GetBlasDeviceAddress(fresh.Blas);
            }
            itEntry = m_Entries.emplace(key, std::move(fresh)).first;
        }
        Entry& entry = itEntry->second;
        entry.LastSeenTick = m_TickClock;

        if (hardwareLane && entry.Ready)
            m_TickTlasRows.push_back(SkinnedTlasRow{i, entry.BlasAddress});
        if (!firstTouch)
            continue;  // shared bind-pose entry: one skin + one build serves every instance
        if (hardwareLane)
        {
            const HardwareCandidate candidate{key, entry.LastRefitTick, &info, inst.skinPaletteOffset};
            if (!entry.Ready)
                m_TickUnreadyCandidates.push_back(candidate);
            else
                m_TickReadyCandidates.push_back(candidate);
        }
        else
        {
            m_TickTouched.push_back(TouchedEntry{key, &info, inst.skinPaletteOffset, {}});
        }
    }

    if (hardwareLane)
    {
        for (const HardwareCandidate& candidate : m_TickUnreadyCandidates)
        {
            Entry& entry = m_Entries.at(candidate.EntryKey);
            if (!backend->ReserveBlasScratch(entry.Blas, Rendering::BlasBuildMode::Build))
                continue;
            entry.LastRefitTick = m_TickClock;
            m_TickTouched.push_back(TouchedEntry{candidate.EntryKey, candidate.Info, candidate.PaletteOffset, {}});
        }

        std::sort(m_TickReadyCandidates.begin(), m_TickReadyCandidates.end(),
                  [](const HardwareCandidate& left, const HardwareCandidate& right)
                  {
                      if (left.LastRefitTick != right.LastRefitTick)
                          return left.LastRefitTick < right.LastRefitTick;
                      return left.EntryKey < right.EntryKey;
                  });
        uint32_t refitsScheduled = 0u;
        for (const HardwareCandidate& candidate : m_TickReadyCandidates)
        {
            if (refitsScheduled >= kMaxHardwareRefitsPerTick)
                break;
            Entry& entry = m_Entries.at(candidate.EntryKey);
            if (!backend->ReserveBlasScratch(entry.Blas, Rendering::BlasBuildMode::Refit))
                continue;
            entry.LastRefitTick = m_TickClock;
            ++refitsScheduled;
            m_TickTouched.push_back(TouchedEntry{candidate.EntryKey, candidate.Info, candidate.PaletteOffset, {}});
        }
    }

    // Retire entries that vanished (despawn, mesh reload, LOD-out).
    for (auto it = m_Entries.begin(); it != m_Entries.end();)
    {
        Entry& entry = it->second;
        if ((m_TickClock - entry.LastSeenTick) > kRetireAfterTicks)
        {
            RetireEntry(entry);
            it = m_Entries.erase(it);
        }
        else
            ++it;
    }

    // Per-instance geometry-row override for the trace kernel: every TLAS row
    // points at its entry's POSED buffer, so a hit's face normal and UVs are
    // the posed surface's (bind-pose attribute rows in the shared table stay
    // as the fallback for anything without an override).
    if (!m_TickTlasRows.empty())
    {
        const uint64_t mapBytes = static_cast<uint64_t>(instances.size()) * sizeof(uint32_t);
        const uint64_t rowsBytes = m_TickTlasRows.size() * sizeof(SkinnedGeomRowGPU);
        auto mapAlloc = frame.AllocUpload(mapBytes);
        auto rowsAlloc = frame.AllocUpload(rowsBytes);
        if (mapAlloc.Valid() && rowsAlloc.Valid())
        {
            auto* map = static_cast<uint32_t*>(mapAlloc.Ptr);
            std::fill(map, map + instances.size(), 0xFFFFFFFFu);
            auto* rows = static_cast<SkinnedGeomRowGPU*>(rowsAlloc.Ptr);
            for (size_t r = 0; r < m_TickTlasRows.size(); ++r)
            {
                const SkinnedTlasRow& tlasRow = m_TickTlasRows[r];
                const Rendering::GPUInstance& rowInst = instances[tlasRow.InstanceIndex];
                const uint64_t key = EntryKey(
                    rowInst.skinPaletteOffset != 0u ? rowInst.runtimeId : 0u, rowInst.meshIndex);
                const Entry& entry = m_Entries.at(key);
                SkinnedGeomRowGPU row;
                row.VertexAddress = entry.SkinnedPositionsAddress;
                row.IndexAddress = entry.Geometry.IndexAddress;
                row.VertexStrideBytes = entry.Geometry.VertexStrideBytes;
                row.FirstVertex = 0;
                row.FirstIndex = entry.Geometry.FirstIndex;
                row.IndexKind = static_cast<uint32_t>(entry.Geometry.IndexKind);
                row.UV0OffsetBytes = entry.HasUv0 ? kSkinnedUv0OffsetBytes : 0xFFFFFFFFu;
                rows[r] = row;
                map[tlasRow.InstanceIndex] = static_cast<uint32_t>(r);
            }
            // Publish rows only when both upload allocations succeed; otherwise leave
            // result.TlasRows empty so posed BLASes never pair with bind-pose rows.
            result.TlasRows = m_TickTlasRows;
            result.RowMapBuffer = mapAlloc.Buffer;
            result.RowMapOffset = mapAlloc.Offset;
            result.RowMapBytes = mapBytes;
            result.GeomRowsBuffer = rowsAlloc.Buffer;
            result.GeomRowsOffset = rowsAlloc.Offset;
            result.GeomRowsBytes = rowsBytes;
        }
    }

    if (m_TickTouched.empty())
        return result;

    if (hardwareLane)
    {
        result.ConfirmToken = m_ConfirmTokenPool.Acquire();
        for (const TouchedEntry& touchedEntry : m_TickTouched)
        {
            Entry& entry = m_Entries.at(touchedEntry.EntryKey);
            if (!entry.Ready)
                entry.PendingConfirm = result.ConfirmToken;
        }
    }

    // Declare the skin pass. Each touched output buffer is imported so the
    // caller's AS pass can declare Reads against the same handles and the
    // graph orders skin-writes before BLAS builds.
    struct SkinDispatch
    {
        RG::RGFrame::TypedUpload<SkinParamsUBO> Ub;
        Rendering::BufferHandle CoreVB, JointsVB, WeightsVB, Joints1VB, Weights1VB, Out, Palette;
        uint64_t CoreBytes = 0, JointsBytes = 0, WeightsBytes = 0, Joints1Bytes = 0,
                 Weights1Bytes = 0, OutBytes = 0, PaletteBytes = 0;
        uint32_t Groups = 0;
    };
    static_assert(std::is_trivially_destructible_v<SkinDispatch>,
                  "SkinDispatch lives in the RGFrame arena");
    const std::span<SkinDispatch> dispatches =
        frame.AllocateArrayForOverwrite<SkinDispatch>(m_TickTouched.size());
    std::span<PendingSkinnedBuild> builds;
    if (hardwareLane)
        builds = frame.AllocateArrayForOverwrite<PendingSkinnedBuild>(m_TickTouched.size());

    m_TickOutHandles.reserve(m_TickTouched.size());
    for (size_t idx = 0; idx < m_TickTouched.size(); ++idx)
    {
        TouchedEntry& touchedEntry = m_TickTouched[idx];
        Entry& entry = m_Entries.at(touchedEntry.EntryKey);
        const SkinnedMeshInfo& info = *touchedEntry.Info;
        SkinDispatch d{};
        d.Ub = frame.AllocUpload<SkinParamsUBO>();
        SkinParamsUBO ub;
        ub.VertexCount = info.VertexCount;
        ub.CoreStrideFloats = info.CoreStrideBytes / 4u;
        ub.PaletteOffset = touchedEntry.PaletteOffset;
        ub.HasSecondInfluence = info.HasSecondInfluence ? 1u : 0u;
        ub.Uv0OffsetFloats = info.Uv0OffsetFloats;
        ub.VertexOffset = info.VertexOffset;
        ub.NormalOffsetFloats = info.NormalOffsetFloats;
        *d.Ub.Ptr = ub;

        // The kernel indexes streams from vertex 0 of the POOL, so sizes span
        // through this mesh's range (offset + count). Absent second-influence
        // streams alias the primary ones; the flag keeps them unread.
        const uint64_t vertEnd = static_cast<uint64_t>(info.VertexOffset) + info.VertexCount;
        d.CoreVB = info.CoreVB;
        d.CoreBytes = vertEnd * info.CoreStrideBytes;
        d.JointsVB = info.JointsVB;
        d.JointsBytes = vertEnd * 8u;
        d.WeightsVB = info.WeightsVB;
        d.WeightsBytes = vertEnd * 16u;
        d.Joints1VB = info.HasSecondInfluence ? info.Joints1VB : info.JointsVB;
        d.Joints1Bytes = info.HasSecondInfluence ? vertEnd * 8u : d.JointsBytes;
        d.Weights1VB = info.HasSecondInfluence ? info.Weights1VB : info.WeightsVB;
        d.Weights1Bytes = info.HasSecondInfluence ? vertEnd * 16u : d.WeightsBytes;
        d.Out = entry.SkinnedPositions;
        d.OutBytes = static_cast<uint64_t>(entry.VertexCount) * kSkinnedVertexStrideBytes;
        d.Palette = paletteBuffer;
        d.PaletteBytes = paletteBytes;
        d.Groups = (info.VertexCount + kSkinGroupSize - 1u) / kSkinGroupSize;
        dispatches[idx] = d;

        touchedEntry.OutRG = frame.ImportExternalBuffer("DDGI.SkinnedPositions", entry.SkinnedPositions,
                                                        d.OutBytes);
        entry.PosedRG = touchedEntry.OutRG;
        m_TickOutHandles.push_back(touchedEntry.OutRG);
        if (hardwareLane)
            builds[idx] = PendingSkinnedBuild{entry.Blas, entry.Geometry, touchedEntry.OutRG};
    }
    result.Builds = builds;

    // Import the bone-palette atlas by handle so DDGI.SkinPositions shares
    // the frame's SkinPaletteAtlas resource and orders after its producers.
    const RG::RGBuffer skinPaletteRG =
        frame.ImportExternalBuffer("SkinPaletteAtlas", paletteBuffer, paletteBytes);

    const Rendering::ComputePipelineId skinPipe = m_SkinPipeline;
    const Rendering::DescriptorSetLayoutDesc* skinLayout = &m_SkinSet0Layout;
    const Rendering::ShaderMeta* skinMeta = m_SkinMeta.get();
    auto execSkin = [dispatches, skinPipe, skinLayout, skinMeta](RG::RGContext& ctx)
    {
        auto* dev = ctx.GetDevice();
        auto* cl = ctx.Cmd;
        if (!dev || !cl || !skinMeta)
            return;
        Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(skinPipe);
        if (!pipe.IsValid())
            return;
        cl->SetPipeline(pipe);
        for (const SkinDispatch& d : dispatches)
        {
            Rendering::DescriptorSetDesc dsDesc{};
            dsDesc.layout = *skinLayout;
            dsDesc.transient = true;
            dsDesc.debugName = "DDGI.SkinPositions.Set0";
            auto ds = dev->CreateDescriptorSet(dsDesc);
            Rendering::NamedDescriptorWriter wd(dev, ds, *skinMeta, 0);
            wd.AddUniformBuffer("SkinParams", d.Ub.Buffer, d.Ub.Offset, sizeof(SkinParamsUBO));
            wd.AddStorageBuffer("CoreVertices", d.CoreVB, 0, d.CoreBytes);
            wd.AddStorageBuffer("JointsStream", d.JointsVB, 0, d.JointsBytes);
            wd.AddStorageBuffer("WeightsStream", d.WeightsVB, 0, d.WeightsBytes);
            wd.AddStorageBuffer("Joints1Stream", d.Joints1VB, 0, d.Joints1Bytes);
            wd.AddStorageBuffer("Weights1Stream", d.Weights1VB, 0, d.Weights1Bytes);
            wd.AddStorageBuffer("BonePaletteAtlas", d.Palette, 0, d.PaletteBytes);
            wd.AddStorageBuffer("SkinnedPositions", d.Out, 0, d.OutBytes);
            wd.Flush();
            cl->BindDescriptorSet(0, ds, pipe);
            cl->Dispatch(d.Groups, 1, 1);
        }
    };
    static_assert(std::is_trivially_destructible_v<decltype(execSkin)>,
                  "DDGI.SkinPositions exec closure must stay trivially destructible in RGFrame arena");
    frame.AddComputePass(
        "DDGI.SkinPositions", Rendering::PassPhase::kEarlySetup,
        [this, skinPaletteRG](RG::RGPassBuilder& p)
        {
            p.RequestAsyncCompute();
            p.PreventCulling();
            p.Read(skinPaletteRG, RG::RGBufferRead::Storage);
            for (RG::RGBuffer b : m_TickOutHandles)
                p.Write(b, RG::RGBufferWrite::Storage);
        },
        std::move(execSkin));

    return result;
}

}  // namespace GameEngine::Engine::Renderer
