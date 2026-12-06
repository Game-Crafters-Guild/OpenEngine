#include "Rendering/Core/GPUDrawStreamBuilder.h"

#include "ScatterStatsReadback.h"
#include "RowPathLimits.h"

#include "Logger/Logger.h"
#include "Memory/ScratchScope.h"

#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/ScatterSliceLevel.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iterator>
#include <limits>
#include <span>
#include <string_view>
#include <unordered_map>

namespace GameEngine
{
namespace Rendering
{

GPUDrawStreamBuilder::ShaderLoaderFunc GPUDrawStreamBuilder::s_ShaderLoader = nullptr;

void GPUDrawStreamBuilder::SetShaderLoader(ShaderLoaderFunc loader)
{
    s_ShaderLoader = loader;
}

ResourceBarrier GPUDrawStreamBuilder::CreateStreamReadyBarrier()
{
    return ResourceBarrier::CreateMemoryBarrier(
        static_cast<uint64_t>(PipelineStageMask::Transfer)
            | static_cast<uint64_t>(PipelineStageMask::ComputeShader),
        static_cast<uint64_t>(PipelineStageMask::DrawIndirect)
            | static_cast<uint64_t>(PipelineStageMask::GraphicsVertex),
        static_cast<uint64_t>(ResourceAccessMask::TransferWrite)
            | static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
        static_cast<uint64_t>(ResourceAccessMask::IndirectCommandRead)
            | static_cast<uint64_t>(ResourceAccessMask::ShaderRead));
}

namespace
{

// Mirrors VkDrawIndexedIndirectCommand. 5 uint32s = 20 bytes per record.
constexpr uint32_t kDrawCommandStride = 5 * sizeof(uint32_t);

static_assert(sizeof(GPUDrawStreamBuilder::ScatterSliceStats) == 16u,
              "draw_command_scatter.comp's ScatterSliceStats without SCATTER_STATS is 16 B");
static_assert(sizeof(GPUDrawStreamBuilder::ScatterSliceLevelStats) == (1u + kMaxMeshLODs) * sizeof(uint32_t),
              "draw_command_scatter.comp's SCATTER_STATS members: sizeCulled + instancesPerLevel[kMaxMeshLODs]");
static_assert(GPUDrawStreamBuilder::kStatsLevelCount == kMaxMeshLODs);

// Floor for the per-view per-instance history buffers (the dwell band's, and
// the rendered level and phase pair), and the size of the never-read stand-in
// bound where a slice carries neither. Keeps tiny scenes off a zero-sized
// allocation.
constexpr uint32_t kPerInstanceHistoryMinBytes = 4096;

// The storage-buffer bindings of the scatter set: draw_command_scatter.comp set 0.
constexpr uint32_t kScatterBindingCount = 16;

// The binding of a slice's ScatterSliceLevel record.
constexpr uint32_t kSliceLevelBinding = 14;

// The binding of the far spheres (GPUFarSphere per instance row).
constexpr uint32_t kFarSphereBinding = 15;

// The storage-buffer bindings of the group-compact set: draw_stream_group_compact.comp set 0.
constexpr uint32_t kGroupCompactBindingCount = 5;

// The (view, cascade, phase) part of the stream keys of `slice`: MakeStreamKey with zero material and mesh.
uint64_t SliceStreamKey(const GPUDrawStreamBuilder::SliceRegistration& slice)
{
    return GPUDrawStreamBuilder::MakeStreamKey(slice.viewId, slice.cascadeIndex, 0u, 0u, slice.phase);
}

// A storage-buffer write of `bytes` from `offset`. A size of 0 binds the rest of the buffer.
DescriptorWrite StorageBufferWrite(uint32_t binding, BufferHandle buffer, size_t offset, size_t bytes)
{
    DescriptorWrite write{};
    write.Binding = binding;
    write.Type    = DescriptorType::StorageBuffer;
    write.Buffer  = buffer;
    write.Offset  = offset;
    write.Range   = bytes;
    return write;
}

// Writes the level record of each slice `stride` bytes apart. `band` is the dwell band each slice
// dispatches with: 0 where the slice binds no history at binding 10.
void WriteSliceLevelRecords(std::span<const GPUDrawStreamBuilder::SliceRegistration> slices,
                            std::span<const float> band, size_t stride, std::span<std::byte> block)
{
    for (size_t s = 0; s < slices.size(); ++s)
    {
        const GPUDrawStreamBuilder::ViewLODParams& lod = slices[s].lod;
        ScatterSliceLevel record{};
        record.projScaleY                  = lod.projection.ScaleY;
        record.clipWPerDistance            = lod.projection.ClipWPerDistance;
        record.clipWConstant               = lod.projection.ClipWConstant;
        record.lodBiasGlobal               = lod.lodBiasGlobal;
        record.forceLod                    = lod.forceLod;
        record.smallCullCoverage           = lod.smallCullCoverage;
        record.sseThresholdToCoverage      = lod.sseThresholdToCoverage;
        record.sseThresholdToCoverageTight = lod.sseThresholdToCoverageTight;
        record.lodHysteresisBand           = band[s];
        record.densityToCoverage           = lod.densityToCoverage;
        record.densityToRadius             = lod.densityToRadius;
        record.pixelsToCoverage            = lod.pixelsToCoverage;
        record.farTexelWorldSize           = lod.farTexelWorldSize;
        std::memcpy(block.data() + s * stride, &record, sizeof(record));
    }
}

// GE_LOD_HYSTERESIS: "0" forces every slice's dwell band to 0, restoring
// stateless per-frame LOD selection. Default on, meaning "honour whatever band
// the caller passed" — which is 0 unless something sets it, so this knob only
// ever takes the feature AWAY. It exists so an A/B measurement (and the
// captures whose reproducibility depends on stateless selection) can pin the
// old behaviour without rebuilding.
bool LodHysteresisEnabledFromEnv()
{
    const char* env = std::getenv("GE_LOD_HYSTERESIS");
    return env == nullptr || env[0] != '0';
}

// GE_SCATTER_COMPACT: coalesced scatter-hot fetch (lever 1). Default on; "0"
// selects the full-fat package for A/B benching. Read once — GPUScene reads the
// same var to decide whether to maintain/upload the mirror, so the two agree.
bool ScatterCompactRequestedFromEnv()
{
    const char* env = std::getenv("GE_SCATTER_COMPACT");
    return env == nullptr || env[0] != '0';
}

// GE_SCATTER_STATS: per-slice drawnTriangles subgroup reduction + atomic (the
// P0 shadow-arc instrumentation). Default OFF — the single-address atomic was
// ~68% of Scatter.World post-#447 (scatter-world-decomp2-2026-07), and it feeds
// only the bench/editor shadow-debug readout, never render correctness. Opt in
// with "1" when triangle counts are needed. Orthogonal to GE_SCATTER_COMPACT;
// the tripwire atomics (tableMisses/overflows) stay live in both variants.
bool ScatterStatsRequestedFromEnv()
{
    const char* env = std::getenv("GE_SCATTER_STATS");
    return env != nullptr && env[0] == '1';
}

// Shaderpkg path for the (fetch, instrumentation) variant. The four packages
// are {full-fat,compact} × {stats-off,on}; the base names keep the compact
// axis's meaning and a "_stats" suffix is the orthogonal instrumentation axis.
const char* ScatterPkgPath(bool compact, bool stats)
{
    if (compact)
        return stats ? "Shaders/draw_command_scatter_compact_stats.shaderpkg"
                     : "Shaders/draw_command_scatter_compact.shaderpkg";
    return stats ? "Shaders/draw_command_scatter_stats.shaderpkg"
                 : "Shaders/draw_command_scatter.shaderpkg";
}

// std430 stride of the coalesced scatter-hot mirror (GPUInstanceScatterHot).
// The scatter binds binding 1 at this stride in the compact variant.
constexpr size_t kScatterHotStride = sizeof(GPUInstanceScatterHot);

// Winding parity rides bit 24 of the BatchTableEntry meshIndex FIELD (real
// mesh indices are 24-bit — BatchRegistry::MakeKey masks them). A parity-1
// (mirrored) sibling row sorts above all parity-0 rows of the same material
// (bit 24 is high); the scatter searches (searchMat, realMesh | this bit).
// MUST match draw_command_scatter.comp's kMeshParityBit.
constexpr uint32_t kMeshParityBit = 1u << 24;

// The table builders merge per-(classKey, meshIndex-with-parity). MakeKey masks
// the mesh field to 24 bits and so cannot carry the parity bit, so the merge
// map uses this wider pack: classKey (24 bits) in the high half, the full
// meshIndex-with-parity (25 bits used) in the low half. Emission unpacks it
// back into BatchTableEntry{materialIndex=classKey, meshIndex=meshWithParity}.
constexpr uint64_t MakeParityMergeKey(uint32_t classKey, uint32_t meshWithParity)
{
    return (static_cast<uint64_t>(classKey) << 32) | static_cast<uint64_t>(meshWithParity);
}
constexpr uint32_t ParityMergeClass(uint64_t key) { return static_cast<uint32_t>(key >> 32); }
constexpr uint32_t ParityMergeMesh(uint64_t key) { return static_cast<uint32_t>(key & 0xFFFFFFFFu); }

// Pseudo group for mesh rows absent from the pool-group map (draw
// consolidation) — see the header constant's contract. Absent rows can
// survive the scatter's mesh-row checks (a live mesh row with no plan entry)
// and are scattered into the merged pseudo row; it is never drawn because
// consumers filter the sentinel before their range lookup.
constexpr uint32_t kAbsentPoolGroup = GPUDrawStreamBuilder::kAbsentPoolGroup;

// Draw-consolidation mesh axis: the pool group when the map is active, the
// meshIndex itself otherwise. The value lands in the table's 24-bit mesh field
// (parity bit 24 rides on top), so real group ids must stay below the absent
// sentinel — MeshPoolGroupPlan asserts that on assignment.
inline uint32_t TableMeshAxis(std::span<const uint32_t> meshPoolGroup, uint32_t meshIndex)
{
    if (meshPoolGroup.empty())
        return meshIndex;
    const uint32_t group =
        meshIndex < meshPoolGroup.size() ? meshPoolGroup[meshIndex] : kAbsentPoolGroup;
    assert(group <= kAbsentPoolGroup && "pool group id exceeds the 24-bit mesh field");
    return group;
}

} // namespace

GPUDrawStreamBuilder::GPUDrawStreamBuilder(IDevice* device)
    : m_Device(device), m_StatsReadback(std::make_unique<ScatterStatsReadback>(device))
{
}

GPUDrawStreamBuilder::~GPUDrawStreamBuilder()
{
    Shutdown();
}

bool GPUDrawStreamBuilder::Initialize()
{
    if (!m_Device)
        return false;

    // Color-class map upload cadence. Default: re-upload per schedule call so a
    // later call's binding-8 map matches its freshly-rebuilt table (the map is
    // NOT frame-invariant — see m_ClassMapRingOffset). "0" restores the buggy
    // once-per-frame upload to reproduce the scatter tableMiss tripwire.
    if (const char* e = std::getenv("GE_SCATTER_COLORMAP_PERCALL"))
        m_ColorMapPerCall = e[0] != '0';

    m_LodHysteresisEnabled = LodHysteresisEnabledFromEnv();

    // Allocate the shared ordering sentinel up front so consumers (e.g. the
    // world color pass setup) can import it on the first BuildFrameGraph call
    // -- before any scatter pass exists. See header comment on
    // GetSentinelBuffer for the cross-pass-sync rationale. The scatter
    // pipeline and arena buffers are created lazily on first schedule.
    BufferDesc sentinelDesc{};
    sentinelDesc.size = 16; // smallest practical Storage buffer
    sentinelDesc.usage =
        static_cast<uint32_t>(BufferUsage::Storage)
        | static_cast<uint32_t>(BufferUsage::TransferDst);
    sentinelDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    sentinelDesc.debugName   = "GPUDrawStream.Sentinel";
    try
    {
        m_SentinelBuffer = m_Device->CreateBuffer(sentinelDesc);
    }
    catch (const std::exception& e)
    {
        if (!m_SentinelFailureLogged)
        {
            Logger::Log::Error("[GPUDrawStream] failed to create sentinel buffer: {}", e.what());
            m_SentinelFailureLogged = true;
        }
        return false;
    }
    catch (...)
    {
        if (!m_SentinelFailureLogged)
        {
            Logger::Log::Error("[GPUDrawStream] failed to create sentinel buffer (unknown exception)");
            m_SentinelFailureLogged = true;
        }
        return false;
    }

    return m_SentinelBuffer.IsValid();
}

void GPUDrawStreamBuilder::Shutdown()
{
    if (m_Device)
    {
        if (m_SentinelBuffer.IsValid())
            m_Device->DestroyBuffer(m_SentinelBuffer);
        for (BufferHandle h : {m_SharedRecords, m_SharedCursors, m_SharedIndirection,
                               m_SharedStats, m_TableRing})
            if (h.IsValid())
                m_Device->DestroyBuffer(h);
        m_StatsReadback->Destroy();
        if (m_HistoryStandIn.IsValid())
            m_Device->DestroyBuffer(m_HistoryStandIn);
        for (const auto& entry : m_PrevLod)
            if (entry.second.buffer.IsValid())
                m_Device->DestroyBuffer(entry.second.buffer);
        for (const RetiredBuffer& r : m_RetiredBuffers)
            if (r.handle.IsValid())
                m_Device->DestroyBuffer(r.handle);
        for (const auto& [viewId, fade] : m_LodFade)
            if (fade.buffer.IsValid())
                m_Device->DestroyBuffer(fade.buffer);
        for (const auto& [viewId, history] : m_RenderedHistory)
            for (BufferHandle h : history.buffers)
                if (h.IsValid())
                    m_Device->DestroyBuffer(h);
    }
    ResetTrackingState();
}

void GPUDrawStreamBuilder::ResetTrackingState()
{
    m_SharedRecords            = BufferHandle{};
    m_SharedCursors            = BufferHandle{};
    m_SharedIndirection        = BufferHandle{};
    m_SharedStats              = BufferHandle{};
    m_TableRing                = BufferHandle{};
    // The readback's handles are destroyed already (Shutdown) or freed with the
    // device (rebuild).
    m_StatsReadback->Forget();
    // Dropping the history is always safe: the dwell band converges from an
    // empty buffer in one frame, so a device rebuild costs one stateless frame.
    m_PrevLod.Clear();
    m_PrevLodResetTracker = PrevVisibleResetTracker{};
    m_PrevLodResetScratch.clear();
    m_PrevLodResetRuns.clear();
    m_HistoryStandIn          = BufferHandle{};
    m_SharedIndirectionAddress = 0;
    m_RecordCapacity = m_CursorCapacity = m_TableRingBytes = 0;
    m_ArenaRecordCursor = m_ArenaCursorCursor = m_ArenaStatsCursor = m_TableRingCursor = 0;
    // The census described GPU regions that no longer exist, and the gate stats
    // its stamp indexes are about to be dropped too — invalidate rather than
    // leave a stamp that a rebuilt count could eventually match by coincidence.
    m_LiveTail = LiveTailObservation{};
    m_TripwireLatched = false;
    m_StatsSliceOverflowLogged = false;
    m_PendingRecordCapacity = m_PendingCursorCapacity = m_PendingTableRingBytes = 0;
    m_ClassMapRingOffset = m_ClassMapBytes = 0;
    m_ClassMapUploaded = false;
    m_RetiredBuffers.clear();
    // Per-view crossfade history: the handles are dead (destroyed above, or
    // freed wholesale by a device rebuild), so drop them and let the next
    // enabled frame re-create + refill with kLodNoHistory. Losing the history
    // is benign: a no-history slot adopts its next pick as its settled state,
    // so an instance that was mid-dissolve pops to its target level.
    m_LodFade.Clear();
    m_LodFadeResetTracker = PrevVisibleResetTracker{};
    m_LodFadeResetScratch.clear();
    m_LodFadeResetRuns.clear();
    // Per-view rendered level and phase pairs: the handles are dead, so drop
    // them. The next requesting frame re-creates the pair and refills both
    // halves with kLodNoHistory, which costs that view one frame with no
    // previous pair — the same price a device rebuild pays everywhere else
    // here, and the state a consumer must already handle on its first frame.
    m_RenderedHistory.Clear();
    m_RenderedHistoryViewCount.store(0u, std::memory_order_relaxed);
    m_RenderedHistoryResetTracker = PrevVisibleResetTracker{};
    m_RenderedHistoryResetScratch.clear();
    m_RenderedHistoryResetRuns.clear();
    m_FrameSlices.clear();
    m_RangeMap.Clear();
    m_PublishedSliceKeys.Clear();
    m_RangeInsertsBeforeEnd        = 0;
    m_SentinelBuffer               = BufferHandle{};
    m_ScatterPipeline              = PipelineHandle{};
    m_GroupCompactPipeline         = PipelineHandle{};
    m_GroupCompactFailureLogged    = false;
    m_ScatterPipelineFailureLogged = false;
    m_ScatterHotMissingLogged      = false;
    m_SentinelFailureLogged        = false;
    // Every retained GPU region the elision gates' records describe is gone
    // (shutdown or device rebuild) — drop the gates so each suffix restarts
    // at FirstEvaluate.
    m_ElisionGates.Clear();
}

RecomputeElisionGate::Stats GPUDrawStreamBuilder::GetElisionStats() const
{
    RecomputeElisionGate::Stats sum{};
    for (const auto& [suffix, gate] : m_ElisionGates)
    {
        const RecomputeElisionGate::Stats& s = gate.Gate.GetStats();
        sum.Evaluated += s.Evaluated;
        sum.Skipped += s.Skipped;
        for (size_t i = 0; i < sum.CauseCounts.size(); ++i)
            sum.CauseCounts[i] += s.CauseCounts[i];
    }
    return sum;
}

uint64_t GPUDrawStreamBuilder::GetScatterRecomputeCount() const
{
    // The signal is the gates' OWN recompute verdicts rather than a predicate
    // assembled one layer up: the epochs the engine pushes are a strict subset of
    // what the elision blob compares (it also carries the camera, the LOD knobs
    // and the tables), so any hand-rolled mirror silently misses the changes that
    // start most transitions.
    const RecomputeElisionGate::Stats stats = GetElisionStats();
    const auto count = [&stats](ElisionCause c)
    { return stats.CauseCounts[static_cast<size_t>(c)]; };
    return count(ElisionCause::FirstEvaluate) + count(ElisionCause::Forced)
           + count(ElisionCause::EvaluationGap) + count(ElisionCause::InputsChanged);
}

void GPUDrawStreamBuilder::ReprovisionAfterDeviceRebuild()
{
    // The device-rebuild teardown already freed every VkBuffer/VkPipeline; drop the
    // dead handles WITHOUT DestroyBuffer (that would double-free a recycled slot),
    // then recreate the up-front sentinel. The arenas, table ring, and scatter
    // pipeline rebuild lazily on the next schedule via EnsureSharedBuffers.
    ResetTrackingState();
    {
        std::lock_guard<std::mutex> lock(m_ScatterInitMutex);
        m_ScatterPipelineId = {};
        m_GroupCompactPipelineId = {};
    }
    Initialize();
    if (m_RequestsPipelinesAhead)
        RequestPipelinesAhead(m_RequestsGroupCompact);
}

void GPUDrawStreamBuilder::RequestPipelinesAhead(bool groupCompact)
{
    m_RequestsPipelinesAhead = true;
    m_RequestsGroupCompact = groupCompact;
    // A scatter package that the resolver does not find is not asked for: its first use reports it.
    if (m_Device && m_Device->BuildsPipelineRequestsOffCallingThread() &&
        ShaderPackageResolves(ScatterPkgPath(/*compact=*/false, ScatterStatsRequestedFromEnv())))
        RequestScatterPipelines(groupCompact);
}

// ---- R1.3/R1.4 scatter path ------------------------------------------------

size_t GPUDrawStreamBuilder::BatchTableCapacity(const BatchRegistry& registry)
{
    return 2u * registry.BatchCount();
}

std::span<GPUDrawStreamBuilder::BatchTableEntry>
GPUDrawStreamBuilder::BuildBatchTable(const BatchRegistry& registry,
                                      std::span<const uint32_t> meshPoolGroup,
                                      std::span<BatchTableEntry> table,
                                      std::pmr::memory_resource& scratch,
                                      uint32_t* outTotalRecords)
{
    assert(table.size() >= BatchTableCapacity(registry) && "size the table with BatchTableCapacity");
    size_t rows = 0;
    if (meshPoolGroup.empty())
    {
        for (const auto& [key, count] : registry.Counts())
        {
            const uint32_t materialIndex = BatchRegistry::MaterialIndexFromKey(key);
            const uint32_t meshIndex     = BatchRegistry::MeshIndexFromKey(key);
            assert((meshIndex & kMeshParityBit) == 0u
                   && "real meshIndex must be < 2^24 — bit 24 is the winding parity flag");
            // Color/depth-prepass split every parity (the gl_FrontFacing shading
            // nuance applies to double-sided too). Emit only the non-empty lanes so
            // a mirror-free scene produces exactly today's one-row-per-batch table.
            if (count.Even > 0u)
            {
                assert(rows < table.size() && "BatchTableCapacity undercounts the table");
                table[rows++] = {materialIndex, meshIndex, 0u, count.Even};
            }
            if (count.Odd > 0u)
            {
                assert(rows < table.size() && "BatchTableCapacity undercounts the table");
                table[rows++] = {materialIndex, meshIndex | kMeshParityBit, 0u, count.Odd};
            }
        }
    }
    else
    {
        // Draw consolidation: remap the mesh axis to pool groups and MERGE the
        // rows that collapse — one region per (materialIndex, group, parity).
        // Registry keys are unique per (mat, mesh), so merging only happens
        // across meshes of one group; Σ capacities is invariant.
        std::pmr::unordered_map<uint64_t, uint32_t> merged{&scratch};
        merged.reserve(registry.BatchCount());
        for (const auto& [key, count] : registry.Counts())
        {
            const uint32_t materialIndex = BatchRegistry::MaterialIndexFromKey(key);
            const uint32_t meshIndex     = BatchRegistry::MeshIndexFromKey(key);
            assert((meshIndex & kMeshParityBit) == 0u
                   && "real meshIndex must be < 2^24 — bit 24 is the winding parity flag");
            const uint32_t meshAxis = TableMeshAxis(meshPoolGroup, meshIndex);
            if (count.Even > 0u)
                merged[MakeParityMergeKey(materialIndex, meshAxis)] += count.Even;
            if (count.Odd > 0u)
                merged[MakeParityMergeKey(materialIndex, meshAxis | kMeshParityBit)] += count.Odd;
        }
        for (const auto& [mergedKey, count] : merged)
        {
            BatchTableEntry e{};
            e.materialIndex = ParityMergeClass(mergedKey);
            e.meshIndex     = ParityMergeMesh(mergedKey); // group | parity bit 24
            e.capacity      = count;
            assert(rows < table.size() && "BatchTableCapacity undercounts the table");
            table[rows++] = e;
        }
    }
    table = table.first(rows);
    std::sort(table.begin(), table.end(),
              [](const BatchTableEntry& a, const BatchTableEntry& b)
              {
                  if (a.materialIndex != b.materialIndex)
                      return a.materialIndex < b.materialIndex;
                  return a.meshIndex < b.meshIndex;
              });

    uint32_t running = 0u;
    for (BatchTableEntry& e : table)
    {
        e.recordOffset = running;
        running += e.capacity;
    }
    if (outTotalRecords)
        *outTotalRecords = running;
    return table;
}

std::span<GPUDrawStreamBuilder::BatchTableEntry>
GPUDrawStreamBuilder::BuildShadowBatchTable(const BatchRegistry& registry,
                                            std::span<const uint8_t> materialDepthClass,
                                            std::span<const uint32_t> meshPoolGroup,
                                            std::span<BatchTableEntry> table,
                                            std::pmr::memory_resource& scratch,
                                            uint32_t* outTotalRecords)
{
    // Map each (materialIndex, meshIndex) batch to a class key: eligible
    // materials collapse into their mesh's single/double-sided sentinel;
    // material-dependent ones keep their real materialIndex. Counts merge per
    // (classKey, meshIndex-with-parity) so a mesh's opaque casters draw once per
    // side. Parity split rule (must match draw_command_scatter.comp's shadow
    // gate): single-sided-eligible and material-dependent casters split into
    // parity-0/parity-1 sibling rows; the double-sided sentinel does NOT split
    // (its casters are cull-None — winding is irrelevant depth-only — and the
    // scatter forces their parity to 0, so a parity-1 row would be dead and a
    // mirrored DS caster searching it would have its shadow silently dropped).
    assert(table.size() >= BatchTableCapacity(registry) && "size the table with BatchTableCapacity");
    std::pmr::unordered_map<uint64_t, uint32_t> merged{&scratch};
    merged.reserve(registry.BatchCount());
    for (const auto& [key, count] : registry.Counts())
    {
        const uint32_t materialIndex = BatchRegistry::MaterialIndexFromKey(key);
        const uint32_t meshIndex     = BatchRegistry::MeshIndexFromKey(key);
        assert((meshIndex & kMeshParityBit) == 0u
               && "real meshIndex must be < 2^24 — bit 24 is the winding parity flag");
        // Draw consolidation: the mesh axis is the pool group when the map is
        // active — the parity + class rules below are axis-agnostic.
        const uint32_t meshAxis = TableMeshAxis(meshPoolGroup, meshIndex);
        const MaterialDepthClass cls =
            (materialIndex < materialDepthClass.size())
                ? static_cast<MaterialDepthClass>(materialDepthClass[materialIndex])
                : MaterialDepthClass::MaterialDependent; // unknown -> never merge
        uint32_t classKey;
        bool splitParity;
        switch (cls)
        {
        case MaterialDepthClass::EligibleSingleSided:
            classKey = kSharedDepthSingleSidedSentinel; splitParity = true; break;
        case MaterialDepthClass::EligibleDoubleSided:
            classKey = kSharedDepthDoubleSidedSentinel; splitParity = false; break;
        case MaterialDepthClass::MaterialDependent:
        default:
            classKey = materialIndex; splitParity = true; break;
        }
        if (splitParity)
        {
            if (count.Even > 0u)
                merged[MakeParityMergeKey(classKey, meshAxis)] += count.Even;
            if (count.Odd > 0u)
                merged[MakeParityMergeKey(classKey, meshAxis | kMeshParityBit)] += count.Odd;
        }
        else
        {
            // Double-sided sentinel: both parities collapse into the parity-0 row.
            merged[MakeParityMergeKey(classKey, meshAxis)] += count.Total();
        }
    }

    size_t rows = 0;
    for (const auto& [mergedKey, count] : merged)
    {
        BatchTableEntry e{};
        e.materialIndex = ParityMergeClass(mergedKey); // classKey lives in the material field
        e.meshIndex     = ParityMergeMesh(mergedKey);  // real mesh | parity bit 24
        e.capacity      = count;
        assert(rows < table.size() && "BatchTableCapacity undercounts the table");
        table[rows++] = e;
    }
    table = table.first(rows);
    std::sort(table.begin(), table.end(),
              [](const BatchTableEntry& a, const BatchTableEntry& b)
              {
                  if (a.materialIndex != b.materialIndex)
                      return a.materialIndex < b.materialIndex;
                  return a.meshIndex < b.meshIndex;
              });

    uint32_t running = 0u;
    for (BatchTableEntry& e : table)
    {
        e.recordOffset = running;
        running += e.capacity;
    }
    if (outTotalRecords)
        *outTotalRecords = running;
    return table;
}

std::span<GPUDrawStreamBuilder::BatchTableEntry>
GPUDrawStreamBuilder::BuildColorBatchTable(const BatchRegistry& registry,
                                           std::span<const uint32_t> materialColorClass,
                                           std::span<const uint32_t> meshPoolGroup,
                                           std::span<BatchTableEntry> table,
                                           std::pmr::memory_resource& scratch,
                                           uint32_t* outTotalRecords)
{
    // Remap each (materialIndex, meshIndex) batch to a color-class key through
    // the caller's domain map: opaque casters that share a PSO collapse into
    // one downward-allocated colorClassId (< kColorClassBase); blend /
    // transmissive / material-dependent rows map to themselves (identity) and
    // keep their (materialIndex, mesh) region. Counts merge per (classKey,
    // meshIndex) so a mesh's shared-PSO opaque draws issue once.
    assert(table.size() >= BatchTableCapacity(registry) && "size the table with BatchTableCapacity");
    std::pmr::unordered_map<uint64_t, uint32_t> merged{&scratch};
    merged.reserve(registry.BatchCount());
    // Track the two domains for the disjointness invariant (P2-a): a class id
    // that aliases a real materialIndex present in the same table would fold
    // two distinct domains into one row.
    uint32_t maxIdentityKey = 0u;
    bool     anyIdentity    = false;
    uint32_t minClassKey    = 0xFFFFFFFFu;
    bool     anyClass       = false;
    for (const auto& [key, count] : registry.Counts())
    {
        const uint32_t materialIndex = BatchRegistry::MaterialIndexFromKey(key);
        const uint32_t meshIndex     = BatchRegistry::MeshIndexFromKey(key);
        assert((meshIndex & kMeshParityBit) == 0u
               && "real meshIndex must be < 2^24 — bit 24 is the winding parity flag");
        const uint32_t classKey = (materialIndex < materialColorClass.size())
                                      ? materialColorClass[materialIndex]
                                      : materialIndex; // unknown -> identity (never merge)
        if (classKey == materialIndex)
        {
            anyIdentity    = true;
            maxIdentityKey = std::max(maxIdentityKey, classKey);
        }
        else
        {
            anyClass    = true;
            minClassKey = std::min(minClassKey, classKey);
        }
        // Draw consolidation: the mesh axis is the pool group when the map is
        // active (identity rows group across meshes too — the consumer binds
        // per material, and members of a group share every geometry bind).
        const uint32_t meshAxis = TableMeshAxis(meshPoolGroup, meshIndex);
        // Color pass splits every parity (shading flip applies double-sided too).
        if (count.Even > 0u)
            merged[MakeParityMergeKey(classKey, meshAxis)] += count.Even;
        if (count.Odd > 0u)
            merged[MakeParityMergeKey(classKey, meshAxis | kMeshParityBit)] += count.Odd;
    }
    assert((!anyIdentity || !anyClass || maxIdentityKey < minClassKey)
           && "color class-id domain aliases a real materialIndex in the same table "
              "(raise kColorClassBase headroom / see P2-a)");

    size_t rows = 0;
    for (const auto& [mergedKey, count] : merged)
    {
        BatchTableEntry e{};
        e.materialIndex = ParityMergeClass(mergedKey); // classKey in the material field
        e.meshIndex     = ParityMergeMesh(mergedKey);  // real mesh | parity bit 24
        e.capacity      = count;
        assert(rows < table.size() && "BatchTableCapacity undercounts the table");
        table[rows++] = e;
    }
    table = table.first(rows);
    std::sort(table.begin(), table.end(),
              [](const BatchTableEntry& a, const BatchTableEntry& b)
              {
                  if (a.materialIndex != b.materialIndex)
                      return a.materialIndex < b.materialIndex;
                  return a.meshIndex < b.meshIndex;
              });

    uint32_t running = 0u;
    for (BatchTableEntry& e : table)
    {
        e.recordOffset = running;
        running += e.capacity;
    }
    if (outTotalRecords)
        *outTotalRecords = running;
    return table;
}

void GPUDrawStreamBuilder::OnInstanceSlotsRecycled(std::vector<uint32_t> recycledSlots)
{
    if (recycledSlots.empty())
        return;
    m_LodFadeResetTracker.OnSlotsRecycled(recycledSlots);
    m_PrevLodResetTracker.OnSlotsRecycled(recycledSlots);
}

GPUDrawStreamBuilder::LodFadeBinding
GPUDrawStreamBuilder::EnsureLodFadeBuffer(uint32_t viewId, uint32_t instanceCount)
{
    LodFadeBinding out{};
    if (!m_Device)
        return out;

    LodFadeView& view = m_LodFade.GetOrInsert(viewId);
    // Sized for the global instance index the shader addresses (lodFade[i]);
    // grown like GPUCulling's per-view occlusion history, and floored so a
    // near-empty scene still binds a legal range.
    constexpr size_t kMinBytes = 4096;
    const size_t needBytes =
        std::max(kMinBytes, static_cast<size_t>(instanceCount) * kLodFadeStateBytes);
    if (!view.buffer.IsValid() || view.bytes < needBytes)
    {
        if (view.buffer.IsValid())
            RetireBuffer(view.buffer); // may be in flight; freed after kRetireFrameCount
        BufferDesc d{};
        d.size        = needBytes;
        d.usage       = static_cast<uint32_t>(BufferUsage::Storage)
                      | static_cast<uint32_t>(BufferUsage::TransferDst);
        d.memoryUsage = BufferMemoryUsage::DeviceLocal;
        d.debugName   = "GPUDrawStream.LodFade";
        view.buffer   = m_Device->CreateBuffer(d);
        view.bytes    = view.buffer.IsValid() ? needBytes : 0;
        if (!view.buffer.IsValid())
            return out;
        // The whole-buffer refill below supersedes any pending per-slot resets,
        // so register the view and drop them (this also starts tracking a
        // brand-new view, so later frames' recycled slots accumulate for it).
        out.clearAll = true;
        m_LodFadeResetTracker.OnBufferInitialized(viewId);
    }
    else
    {
        // A recycled slot must be cleared before this view reads it again, or the
        // new tenant inherits the previous tenant's transition. Taken per view so
        // a view idle for a frame still applies the resets it missed.
        m_LodFadeResetTracker.TakeViewPending(viewId, m_LodFadeResetScratch);
        if (!m_LodFadeResetScratch.empty())
        {
            PrevVisibleResetTracker::CoalesceResetRuns(m_LodFadeResetScratch, m_LodFadeResetRuns);
            out.resetRuns = m_LodFadeResetRuns;
        }
    }
    out.handle = view.buffer;
    out.bytes  = view.bytes;
    return out;
}

DescriptorSetLayoutDesc GPUDrawStreamBuilder::MakeScatterDescriptorSetLayout()
{
    // 16 SSBO bindings -- match draw_command_scatter.comp set 0:
    //   0: VisibilityBuffer   (read)        7: ScatterStatsBuffer   (read-write)
    //   1: InstanceBuffer     (read)        8: MaterialColorClass   (read, P2)
    //   2: MeshBuffer         (read)        9: MeshPoolGroup        (read, consolidation)
    //   3: BatchTableBuffer   (read)       10: PrevLodBuffer        (read-write, dwell band)
    //   4: DrawCommandsBuffer (write)      11: LodFadeBuffer        (read-write, crossfade)
    //   5: BatchCursorsBuffer (read-write) 12: PrevRenderedHistory  (read, rendered level/phase)
    //   6: IndirectionBuffer  (write)      13: CurrentRenderedHistory (write, same)
    //                                      14: ScatterSliceLevel    (read, the slice's level inputs)
    //                                      15: FarSphereBuffer      (read, the far decision's sphere)
    // The shader declares the read bindings `readonly`, so the layout marks them read-only too.
    constexpr uint32_t kReadOnlyBindings = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 8) |
                                           (1u << 9) | (1u << 12) | (1u << kSliceLevelBinding) |
                                           (1u << kFarSphereBinding);
    DescriptorSetLayoutDesc layout{};
    layout.debugName = "GPUDrawScatter_SetLayout";
    for (uint32_t i = 0; i < kScatterBindingCount; ++i)
    {
        DescriptorBinding b{};
        b.binding      = i;
        b.type         = DescriptorType::StorageBuffer;
        b.count        = 1;
        b.shaderStages = kShaderStageCompute;
        b.flags        = (kReadOnlyBindings & (1u << i)) != 0 ? kDescriptorBindingReadOnlyStorage : 0u;
        layout.bindings.push_back(b);
    }
    return layout;
}

GPUDrawStreamBuilder::PrevLodBinding
GPUDrawStreamBuilder::EnsurePrevLodBuffer(uint32_t viewId, uint32_t instanceCount)
{
    PrevLodBinding out{};
    if (!m_Device)
        return out;

    PrevLodView& view = m_PrevLod.GetOrInsert(viewId);
    const size_t needBytes = std::max(static_cast<size_t>(kPerInstanceHistoryMinBytes),
                                      static_cast<size_t>(instanceCount) * sizeof(uint32_t));
    if (!view.buffer.IsValid() || view.bytes < needBytes)
    {
        // Growing discards the old history rather than copying it: the sentinel
        // refill reads as "no history", so this view pays one frame of the
        // stateless pick and then tracks normally.
        if (view.buffer.IsValid())
            RetireBuffer(view.buffer);

        BufferDesc d{};
        d.size        = needBytes;
        d.usage       = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
        d.memoryUsage = BufferMemoryUsage::DeviceLocal;
        view.debugName = "GPUDrawScatter.PrevLod.V" + std::to_string(viewId);
        d.debugName   = view.debugName.c_str();
        view.buffer   = m_Device->CreateBuffer(d);
        view.bytes    = view.buffer.IsValid() ? needBytes : 0;
        if (!view.buffer.IsValid())
            return out;
        // The whole-buffer sentinel fill supersedes any pending per-slot
        // resets, so register the view and drop them (this also starts
        // tracking a brand-new view, so later frames' recycled slots
        // accumulate for it).
        out.clearAll = true;
        m_PrevLodResetTracker.OnBufferInitialized(viewId);
    }
    else
    {
        // A recycled slot must be refilled with the no-history sentinel before
        // this view reads it again: the dwell rule is idempotent, so a level
        // inherited from the prior tenant inside the band is a PERMANENT fixed
        // point at a still camera, not a one-frame transient. Taken per view
        // so a view idle for a frame still applies the resets it missed.
        m_PrevLodResetTracker.TakeViewPending(viewId, m_PrevLodResetScratch);
        if (!m_PrevLodResetScratch.empty())
        {
            PrevVisibleResetTracker::CoalesceResetRuns(m_PrevLodResetScratch, m_PrevLodResetRuns);
            out.resetRuns = m_PrevLodResetRuns;
        }
    }
    out.handle = view.buffer;
    out.bytes  = view.bytes;
    return out;
}

void GPUDrawStreamBuilder::OnInstanceContinuityBroken(std::vector<uint32_t> changedSlots)
{
    if (changedSlots.empty())
        return;
    m_RenderedHistoryResetTracker.OnSlotsRecycled(changedSlots);
}

GPUDrawStreamBuilder::RenderedHistoryBinding
GPUDrawStreamBuilder::EnsureRenderedHistoryBuffers(uint32_t viewId, uint32_t instanceCount)
{
    RenderedHistoryBinding out{};
    if (!m_Device)
        return out;

    RenderedHistoryView& view = m_RenderedHistory.GetOrInsert(viewId);
    const size_t needBytes = std::max(static_cast<size_t>(kPerInstanceHistoryMinBytes),
                                      static_cast<size_t>(instanceCount) * sizeof(uint32_t));
    const bool fresh = !view.buffers[0].IsValid() || !view.buffers[1].IsValid()
                       || view.bytes < needBytes;
    if (fresh)
    {
        // Growing discards both halves rather than copying them: the no-history
        // refill costs this view one frame with no previous pair, which is the
        // same price every other invalidation here pays.
        for (uint32_t i = 0; i < 2u; ++i)
        {
            if (view.buffers[i].IsValid())
                RetireBuffer(view.buffers[i]);
            BufferDesc d{};
            d.size        = needBytes;
            d.usage       = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
            d.memoryUsage = BufferMemoryUsage::DeviceLocal;
            view.debugNames[i] =
                "GPUDrawScatter.RenderedHistory.V" + std::to_string(viewId) + "." + std::to_string(i);
            d.debugName    = view.debugNames[i].c_str();
            view.buffers[i] = m_Device->CreateBuffer(d);
        }
        if (!view.buffers[0].IsValid() || !view.buffers[1].IsValid())
        {
            ReleaseRenderedHistory(viewId);
            return out;
        }
        view.bytes        = needBytes;
        view.currentIndex = 0u;
        m_RenderedHistoryViewCount.store(static_cast<uint32_t>(m_RenderedHistory.Size()),
                                         std::memory_order_relaxed);
        view.recorded    = std::make_shared<std::atomic<bool>>(false);
        // The whole-buffer refills supersede any pending per-slot resets, so
        // register the view and drop them (this also starts tracking a brand-new
        // view, so later frames' broken slots accumulate for it).
        m_RenderedHistoryResetTracker.OnBufferInitialized(viewId);
        out.clearPreviousAll = true;
        out.clearCurrent     = true;
        view.assignedStamp   = m_ArenaFrameStamp;
    }
    else if (view.assignedStamp != m_ArenaFrameStamp)
    {
        // First call of a new frame for this view. The outgoing current buffer
        // becomes the previous one ONLY if the frame that wrote it reached the
        // scatter pass's exec closure — a frame that was declared and then
        // abandoned recorded nothing, so rotating on it would hand a later
        // frame a "previous" that never reached a pixel. Not rotating leaves
        // the last recorded frame in place as previous and re-clears the
        // current buffer below, which discards the abandoned frame's writes.
        if (view.recorded->load(std::memory_order_acquire))
        {
            view.currentIndex = 1u - view.currentIndex;
            m_RenderedHistoryRotations.fetch_add(1u, std::memory_order_relaxed);
        }
        view.recorded->store(false, std::memory_order_release);
        view.assignedStamp = m_ArenaFrameStamp;
        out.clearCurrent   = true;
        // A slot whose tenant or payload changed must read as no-history before
        // this frame's dispatches compare against it. Taken per view so a view
        // idle for a frame still applies the resets it missed.
        m_RenderedHistoryResetTracker.TakeViewPending(viewId, m_RenderedHistoryResetScratch);
        if (!m_RenderedHistoryResetScratch.empty())
        {
            PrevVisibleResetTracker::CoalesceResetRuns(m_RenderedHistoryResetScratch,
                                                       m_RenderedHistoryResetRuns);
            out.previousResetRuns = m_RenderedHistoryResetRuns;
        }
    }
    // Later calls of the same frame keep the assignment and fill nothing: every
    // dispatch of one frame reads the same previous buffer and writes the same
    // current one.
    out.previous = view.buffers[1u - view.currentIndex];
    out.current  = view.buffers[view.currentIndex];
    out.bytes    = view.bytes;
    out.recorded = view.recorded;
    return out;
}

void GPUDrawStreamBuilder::ReleaseRenderedHistory(uint32_t viewId)
{
    RenderedHistoryView* view = m_RenderedHistory.Find(viewId);
    if (!view)
        return;
    for (BufferHandle& handle : view->buffers)
        if (handle.IsValid())
            RetireBuffer(handle);
    m_RenderedHistory.Erase(viewId);
    m_RenderedHistoryViewCount.store(static_cast<uint32_t>(m_RenderedHistory.Size()),
                                     std::memory_order_relaxed);
}

void GPUDrawStreamBuilder::ReleaseView(uint32_t viewId)
{
    ReleaseRenderedHistory(viewId);
    if (const PrevLodView* prevLod = m_PrevLod.Find(viewId))
    {
        RetireBuffer(prevLod->buffer);
        m_PrevLod.Erase(viewId);
    }
    if (const LodFadeView* fade = m_LodFade.Find(viewId))
    {
        RetireBuffer(fade->buffer);
        m_LodFade.Erase(viewId);
    }
}

GPUDrawStreamBuilder::ScatterIntrospection GPUDrawStreamBuilder::IntrospectScatter() const
{
    // Same lock GetOrCreateScatterPipeline writes these members under, so a
    // reader never sees a torn variant latch. Nothing here creates.
    std::lock_guard<std::mutex> lock(m_ScatterInitMutex);
    return ScatterIntrospection{m_ScatterPipeline.IsValid(), m_ScatterCompactActive,
                                m_ScatterStatsActive,
                                m_RenderedHistoryViewCount.load(std::memory_order_relaxed),
                                m_RenderedHistoryRotations.load(std::memory_order_relaxed)};
}

PipelineHandle GPUDrawStreamBuilder::GetOrCreateScatterPipeline()
{
    if (!m_Device)
        return {};

    // A2.4-P0-R: serialize the one-time lazy init. On guard-refused frames the
    // serial spine (ScheduleUnifiedScatter) never pre-warms this, so record
    // workers (diagnostics args on skip paths) can otherwise concurrently run the
    // SPIR-V load + pipeline create and tear the m_Scatter* member writes. Taking
    // the lock unconditionally keeps the valid-check race-free (m_ScatterPipeline
    // is written under this lock); the call is per-pass, not per-draw.
    std::lock_guard<std::mutex> lock(m_ScatterInitMutex);
    if (m_ScatterPipeline.IsValid())
        return m_ScatterPipeline;
    const ComputePipelineId id = InternScatterPipeline();
    if (!id.IsValid())
        return {};

    try
    {
        m_ScatterPipeline = m_Device->GetOrCreateComputePipeline(id);
    }
    catch (const std::exception& e)
    {
        if (!m_ScatterPipelineFailureLogged)
        {
            Logger::Log::Error("[GPUDrawStream] failed to create scatter pipeline: {}", e.what());
            m_ScatterPipelineFailureLogged = true;
        }
        m_ScatterPipeline = PipelineHandle{};
        return {};
    }
    if (m_ScatterPipeline.IsValid())
    {
        m_ScatterPipelineFailureLogged = false;
        Logger::Log::Info("[GPUDrawStream] scatter pipeline ready: {} fetch, stats {}",
                          m_ScatterCompactActive ? "coalesced 32B (compact)" : "full-fat 240B",
                          m_ScatterStatsActive ? "ON" : "off");
    }
    return m_ScatterPipeline;
}

void GPUDrawStreamBuilder::RequestScatterPipelines(bool groupCompact)
{
    if (!m_Device)
        return;
    std::lock_guard<std::mutex> lock(m_ScatterInitMutex);
    if (const ComputePipelineId id = InternScatterPipeline(); id.IsValid())
        m_Device->RequestComputePipeline(id);
    if (!groupCompact)
        return;
    if (const ComputePipelineId id = InternGroupCompactPipeline(); id.IsValid())
        m_Device->RequestComputePipeline(id);
}

ComputePipelineId GPUDrawStreamBuilder::InternScatterPipeline()
{
    if (m_ScatterPipelineId.IsValid())
        return m_ScatterPipelineId;

    if (!m_ScatterVariantInit)
    {
        m_ScatterCompactRequested = ScatterCompactRequestedFromEnv();
        m_ScatterStatsRequested   = ScatterStatsRequestedFromEnv();
        m_ScatterVariantInit      = true;
    }

    // Prefer the coalesced-fetch package when requested; fall back to the
    // full-fat package (same stats setting) if the compact one is unavailable
    // so the scatter path stays alive (a build/staging gap, not a normal path).
    // The fallback crosses the FETCH axis only — the stats axis is a semantic
    // choice, not a perf degradation, so a missing stats package fails loud
    // rather than silently dropping the requested instrumentation. Missing
    // bytes are NOT latched below — a loader that becomes ready later recovers.
    std::string loadErr;
    std::vector<uint8_t> shaderBytes;
    bool compactLoaded = false;
    if (m_ScatterCompactRequested)
    {
        shaderBytes = LoadComputeStageBytes(ScatterPkgPath(true, m_ScatterStatsRequested),
                                            m_Device->PreferredShaderSource(), s_ShaderLoader, &loadErr);
        compactLoaded = !shaderBytes.empty();
        if (!compactLoaded && !m_ScatterCompactFallbackLogged)
        {
            Logger::Log::Warning("[GPUDrawStream] {} unavailable ({}); using full-fat scatter fetch",
                                 ScatterPkgPath(true, m_ScatterStatsRequested), loadErr);
            m_ScatterCompactFallbackLogged = true;
        }
    }
    if (shaderBytes.empty())
        shaderBytes = LoadComputeStageBytes(ScatterPkgPath(false, m_ScatterStatsRequested),
                                            m_Device->PreferredShaderSource(), s_ShaderLoader, &loadErr);
    if (shaderBytes.empty())
    {
        if (!m_ScatterPipelineFailureLogged)
        {
            Logger::Log::Error("[GPUDrawStream] {} unavailable ({}); scatter path unavailable "
                               "until retry", ScatterPkgPath(false, m_ScatterStatsRequested),
                               loadErr);
            m_ScatterPipelineFailureLogged = true;
        }
        return {};
    }
    m_ScatterCompactActive = compactLoaded;
    m_ScatterStatsActive   = m_ScatterStatsRequested;
    m_ScatterPipelineId    = InternScatterPipelineFromBytes(std::move(shaderBytes));
    return m_ScatterPipelineId;
}

ComputePipelineId GPUDrawStreamBuilder::InternScatterPipelineFromBytes(std::vector<uint8_t> shaderBytes)
{
    ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(shaderBytes));
    cd.DescriptorSetLayouts.push_back(
        m_Device->InternDescriptorSetLayout(MakeScatterDescriptorSetLayout()));
    static_assert(sizeof(ScatterPushConstants) == 100,
                  "ScatterPushConstants must match draw_command_scatter.comp's block");
    static_assert(offsetof(ScatterPushConstants, originSectorX) == 72,
                  "ScatterPushConstants.originSectorX must match the originSectorX offset of the shader's block");
    cd.PushConstants.Size      = sizeof(ScatterPushConstants);
    cd.PushConstants.StageMask = kShaderStageCompute;
    cd.DebugName               = "GPUDrawStreamScatter";
    return m_Device->InternComputePipeline(cd);
}

DescriptorSetLayoutDesc GPUDrawStreamBuilder::MakeGroupCompactDescriptorSetLayout()
{
    // 5 SSBO bindings -- match draw_stream_group_compact.comp set 0:
    //   0: BatchTableBuffer (read)   3: DrawCommandsBuffer (read-write)
    //   1: RowRunBuffer     (read)   4: IndirectionBuffer  (read-write)
    //   2: BatchCursorsBuffer (read-write)
    DescriptorSetLayoutDesc layout{};
    layout.debugName = "GPUDrawGroupCompact_SetLayout";
    for (uint32_t i = 0; i < kGroupCompactBindingCount; ++i)
    {
        DescriptorBinding b{};
        b.binding      = i;
        b.type         = DescriptorType::StorageBuffer;
        b.count        = 1;
        b.shaderStages = kShaderStageCompute;
        layout.bindings.push_back(b);
    }
    return layout;
}

PipelineHandle GPUDrawStreamBuilder::GetOrCreateGroupCompactPipeline()
{
    if (!m_Device)
        return {};
    std::lock_guard<std::mutex> lock(m_ScatterInitMutex);
    if (m_GroupCompactPipeline.IsValid())
        return m_GroupCompactPipeline;
    const ComputePipelineId id = InternGroupCompactPipeline();
    if (!id.IsValid())
        return {};
    try
    {
        m_GroupCompactPipeline = m_Device->GetOrCreateComputePipeline(id);
    }
    catch (const std::exception& e)
    {
        if (!m_GroupCompactFailureLogged)
        {
            Logger::Log::Error("[GPUDrawStream] failed to create group-compact pipeline: {}",
                               e.what());
            m_GroupCompactFailureLogged = true;
        }
        m_GroupCompactPipeline = PipelineHandle{};
        return {};
    }
    if (m_GroupCompactPipeline.IsValid())
        m_GroupCompactFailureLogged = false;
    return m_GroupCompactPipeline;
}

ComputePipelineId GPUDrawStreamBuilder::InternGroupCompactPipeline()
{
    if (m_GroupCompactPipelineId.IsValid())
        return m_GroupCompactPipelineId;
    std::string loadErr;
    std::vector<uint8_t> shaderBytes =
        LoadComputeStageBytes("Shaders/draw_stream_group_compact.shaderpkg",
                              m_Device->PreferredShaderSource(), s_ShaderLoader, &loadErr);
    if (shaderBytes.empty())
    {
        if (!m_GroupCompactFailureLogged)
        {
            Logger::Log::Error("[GPUDrawStream] draw_stream_group_compact.shaderpkg unavailable "
                               "({}); consolidated scatter dropped until retry", loadErr);
            m_GroupCompactFailureLogged = true;
        }
        return {};
    }
    ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(shaderBytes));
    cd.DescriptorSetLayouts.push_back(m_Device->InternDescriptorSetLayout(MakeGroupCompactDescriptorSetLayout()));
    static_assert(sizeof(GroupCompactPushConstants) == 28,
                  "GroupCompactPushConstants must match draw_stream_group_compact.comp");
    cd.PushConstants.Size      = sizeof(GroupCompactPushConstants);
    cd.PushConstants.StageMask = kShaderStageCompute;
    cd.DebugName               = "GPUDrawStreamGroupCompact";
    m_GroupCompactPipelineId   = m_Device->InternComputePipeline(cd);
    return m_GroupCompactPipelineId;
}

PipelineHandle GPUDrawStreamBuilder::CreateScatterPipelineForVariant(bool compact, bool stats)
{
    if (!m_Device)
        return {};
    std::string loadErr;
    std::vector<uint8_t> shaderBytes = LoadComputeStageBytes(
        ScatterPkgPath(compact, stats), m_Device->PreferredShaderSource(), s_ShaderLoader, &loadErr);
    if (shaderBytes.empty())
        return {};
    try
    {
        return m_Device->GetOrCreateComputePipeline(InternScatterPipelineFromBytes(std::move(shaderBytes)));
    }
    catch (const std::exception&)
    {
        return {};
    }
}

namespace
{
// Initial arena sizing, and only that — the arena is demand-sized at runtime.
// A call claims (slices + tail-capable slices) × blocksPerSlice × live
// instances records, so the multiplier over "slices × instances" is 2 under
// draw consolidation and up to 4 with a live crossfade; the 110k-instance ×
// 5-slice bench therefore asks for ~1.3M, not 550k. 1M records = 20 MB records
// + 4 MB indirection, which is a starting point rather than a budget: a
// schedule call that outgrows it while the frame has claimed nothing resizes in
// place and proceeds, and only a mid-frame trip defers to the next frame. Do
// not treat this constant as a scene-size limit.
constexpr uint32_t kInitialRecordCapacity = 1u << 20;
constexpr uint32_t kInitialCursorCapacity = 1u << 15;
constexpr uint32_t kTableRingBytes        = 1u << 20;
constexpr uint32_t kRetireFrameCount      = IDevice::kMaxSupportedFramesInFlight + 1u;
} // namespace

namespace
{
constexpr uint32_t kStaticCasterClass  = static_cast<uint32_t>(GPUDrawStreamBuilder::CasterClass::Static);
constexpr uint32_t kDynamicCasterClass = static_cast<uint32_t>(GPUDrawStreamBuilder::CasterClass::Dynamic);

// Where one scatter call puts the class blocks of the slices that split caster classes.
// A split slice has no tail, so its static and dynamic cursor halves follow its head half.
struct CasterClassLayout
{
    uint32_t callRecordBase   = 0;
    uint32_t blockRecords     = 0;
    uint32_t stagingBlock     = 0;
    uint32_t drawBlock        = 0;
    uint32_t cursorHalfStride = 0;

    uint32_t CursorBase(uint32_t sliceCursorBase, uint32_t casterClass) const
    {
        return sliceCursorBase + cursorHalfStride * (1u + casterClass);
    }
    uint32_t StagingRecordBase(uint32_t classIndex, uint32_t casterClass) const
    {
        return callRecordBase + (stagingBlock + 2u * classIndex + casterClass) * blockRecords;
    }
    uint32_t DrawRecordBase(uint32_t classIndex, uint32_t casterClass) const
    {
        return callRecordBase + (drawBlock + 2u * classIndex + casterClass) * blockRecords;
    }
    // The class segment of one row or run. Absent (maxDrawCount 0) for a slice with no class blocks.
    GPUDrawStreamBuilder::BatchDrawSegment Segment(uint32_t classIndex, uint32_t sliceCursorBase,
                                                   uint32_t casterClass, uint32_t recordOffset,
                                                   uint32_t countSlot, uint32_t capacity) const
    {
        GPUDrawStreamBuilder::BatchDrawSegment segment{};
        if (classIndex == GPUDrawStreamBuilder::kNoCasterClassBlock)
            return segment;
        segment.cmdByteOffset =
            static_cast<size_t>(DrawRecordBase(classIndex, casterClass) + recordOffset) * kDrawCommandStride;
        segment.countByteOffset =
            static_cast<size_t>(CursorBase(sliceCursorBase, casterClass) + countSlot) * sizeof(uint32_t);
        segment.maxDrawCount = capacity;
        return segment;
    }
};
} // namespace

namespace
{
uint32_t PoolGroupOfRow(const GPUDrawStreamBuilder::BatchTableEntry& entry, std::span<const uint32_t> orderedToGroup)
{
    const uint32_t ordered = entry.meshIndex & ~kMeshParityBit;
    return ordered < orderedToGroup.size() ? orderedToGroup[ordered] : kAbsentPoolGroup;
}
} // namespace

void GPUDrawStreamBuilder::FillTableRuns(std::span<const BatchTableEntry> table,
                                         std::span<const uint32_t> orderedToGroup, bool groupActive,
                                         TableRunLayout& out)
{
    out.runs.clear();
    out.rowRun.clear();
    if (!groupActive || table.empty())
        return;
    out.rowRun.resize(table.size());
    uint32_t runStart = 0u;
    for (uint32_t r = 0; r < static_cast<uint32_t>(table.size()); ++r)
    {
        const bool newRun =
            r == 0u
            || table[r].materialIndex != table[runStart].materialIndex
            || ((table[r].meshIndex ^ table[runStart].meshIndex) & kMeshParityBit) != 0u
            || PoolGroupOfRow(table[r], orderedToGroup) != PoolGroupOfRow(table[runStart], orderedToGroup);
        if (newRun)
        {
            runStart = r;
            out.runs.push_back({r, 0u});
        }
        out.runs.back().capacity += table[r].capacity;
        out.rowRun[r] = {runStart, static_cast<uint32_t>(out.runs.size() - 1u)};
    }
}

uint64_t ScatterArenaRecordBytes(uint32_t blocks, uint32_t recordsPerBlock)
{
    return uint64_t{blocks} * recordsPerBlock * kDrawCommandStride;
}

uint64_t GPUDrawStreamBuilder::MaxArenaRecords() const
{
    // One storage binding covers the record buffer, and a record index has 32 bits. 0 states no binding range.
    const size_t bindingBytes = m_Device ? m_Device->GetCapabilities().maxStorageBufferBindingSize : 0u;
    const uint64_t indexRecords = std::numeric_limits<uint32_t>::max();
    return bindingBytes == 0 ? indexRecords : std::min(indexRecords, uint64_t{bindingBytes} / kDrawCommandStride);
}

void GPUDrawStreamBuilder::ReportArenaPastBindingRange(uint32_t rows, uint32_t slices, uint64_t requiredBytes,
                                                       uint64_t byteLimit, const char* passNameSuffix)
{
    m_ArenaPastBindingFrame = m_ArenaFrameStamp;
    if (m_ArenaPastBindingReported)
        return;
    m_ArenaPastBindingReported = true;
    const bool indexBound = byteLimit / kDrawCommandStride == std::numeric_limits<uint32_t>::max();
    const char* bound = indexBound ? "32-bit record index" : "device storage-buffer binding range";
    Logger::Log::Error("[GPUDrawStream] the scatter arena for {} rows over {} slices needs {} B, past the {} B of the "
                       "{}. The views of the scatter call '{}' draw nothing until the arena fits again. Remove "
                       "renderers, views or shadow cascades.",
                       FormatGroupedInteger(rows), slices, FormatGroupedInteger(requiredBytes),
                       FormatGroupedInteger(byteLimit), bound, passNameSuffix ? passNameSuffix : "");
}

void GPUDrawStreamBuilder::RetireBuffer(BufferHandle handle)
{
    if (handle.IsValid())
        m_RetiredBuffers.push_back({handle, kRetireFrameCount});
}

void GPUDrawStreamBuilder::RetireOutgrownArenaBuffers()
{
    // Drop every buffer a pending capacity has outgrown; the next
    // EnsureArenaBuffers recreates it at the requested size. Retirement (not
    // destruction) is what makes this safe while last frame's consumers are
    // still in flight. Records and indirection always grow as a pair (one uint
    // per record).
    if (m_PendingRecordCapacity > m_RecordCapacity && m_SharedRecords.IsValid())
    {
        Logger::Log::Info("[GPUDrawStream] growing scatter arena: {} -> {} records",
                          m_RecordCapacity, m_PendingRecordCapacity);
        RetireBuffer(m_SharedRecords);
        RetireBuffer(m_SharedIndirection);
        m_SharedRecords            = BufferHandle{};
        m_SharedIndirection        = BufferHandle{};
        m_SharedIndirectionAddress = 0;
        m_RecordCapacity           = 0;
    }
    if (m_PendingCursorCapacity > m_CursorCapacity && m_SharedCursors.IsValid())
    {
        Logger::Log::Info("[GPUDrawStream] growing scatter cursor arena: {} -> {} cursors",
                          m_CursorCapacity, m_PendingCursorCapacity);
        RetireBuffer(m_SharedCursors);
        // The readback slots are sized off the cursor capacity, so they grow
        // with cursors (retire the outgrown ring — an in-flight copy may target it).
        m_StatsReadback->Retire(kRetireFrameCount);
        m_SharedCursors        = BufferHandle{};
        m_CursorCapacity       = 0;
    }
    // Table ring grows the same way: parity ~2x's a mirror-heavy scene's table
    // bytes. Retire the outgrown ring (an in-flight dispatch may still read it).
    // The monotonic cursor resets in EnsureArenaBuffers (fresh ring).
    if (m_PendingTableRingBytes > m_TableRingBytes && m_TableRing.IsValid())
    {
        Logger::Log::Info("[GPUDrawStream] growing scatter table ring: {} -> {} B",
                          m_TableRingBytes, m_PendingTableRingBytes);
        RetireBuffer(m_TableRing);
        m_TableRing      = BufferHandle{};
        m_TableRingBytes = 0;
    }
}

bool GPUDrawStreamBuilder::EnsureArenaBuffers()
{
    // Each buffer is created only when its handle is invalid, so a growth
    // recreate of records/indirection (or cursors) never clobbers — or leaks —
    // the other still-live handles.
    if (m_SharedRecords.IsValid() && m_SharedCursors.IsValid() && m_SharedIndirection.IsValid()
        && m_SharedStats.IsValid() && m_TableRing.IsValid() && m_StatsReadback->IsReady()
        && m_HistoryStandIn.IsValid())
        return true;
    if (!m_Device)
        return false;

    const uint32_t recordCapacity = std::max(m_PendingRecordCapacity, kInitialRecordCapacity);
    const uint32_t cursorCapacity = std::max(m_PendingCursorCapacity, kInitialCursorCapacity);

    try
    {
        if (!m_SharedRecords.IsValid())
        {
            BufferDesc records{};
            records.size = static_cast<size_t>(recordCapacity) * kDrawCommandStride;
            records.usage = static_cast<uint32_t>(BufferUsage::Storage)
                          | static_cast<uint32_t>(BufferUsage::Indirect)
                          | static_cast<uint32_t>(BufferUsage::TransferDst);
            records.memoryUsage = BufferMemoryUsage::DeviceLocal;
            records.debugName   = "GPUDrawStream.SharedRecords";
            m_SharedRecords     = m_Device->CreateBuffer(records);
            m_RecordCapacity    = recordCapacity;
        }

        // Indirection is sized in lockstep with records (one uint per record);
        // the grow path always retires the pair together.
        if (!m_SharedIndirection.IsValid())
        {
            BufferDesc indirection{};
            indirection.size = static_cast<size_t>(m_RecordCapacity) * sizeof(uint32_t);
            indirection.usage = static_cast<uint32_t>(BufferUsage::Storage);
            // BDA is requested only when the device has it; consumers of the
            // cached address already bail on 0 and take the SSBO path.
            if (m_Device->GetCapabilities().supportsBufferDeviceAddress)
                indirection.usage |= static_cast<uint32_t>(BufferUsage::ShaderDeviceAddress);
            indirection.memoryUsage = BufferMemoryUsage::DeviceLocal;
            indirection.debugName   = "GPUDrawStream.SharedIndirection";
            m_SharedIndirection     = m_Device->CreateBuffer(indirection);
            m_SharedIndirectionAddress = m_Device->GetCapabilities().supportsBufferDeviceAddress
                ? m_Device->GetBufferDeviceAddress(m_SharedIndirection)
                : 0;
        }

        if (!m_SharedCursors.IsValid())
        {
            BufferDesc cursors{};
            cursors.size = static_cast<size_t>(cursorCapacity) * sizeof(uint32_t);
            // TransferSrc lets the end-of-scatter copy mirror the written cursor
            // range into the frame's readback slot for CPU passed-caster reduction.
            cursors.usage = static_cast<uint32_t>(BufferUsage::Storage)
                          | static_cast<uint32_t>(BufferUsage::Indirect)
                          | static_cast<uint32_t>(BufferUsage::TransferSrc)
                          | static_cast<uint32_t>(BufferUsage::TransferDst);
            cursors.memoryUsage = BufferMemoryUsage::DeviceLocal;
            cursors.debugName   = "GPUDrawStream.SharedCursors";
            m_SharedCursors     = m_Device->CreateBuffer(cursors);
            m_CursorCapacity    = cursorCapacity;
        }

        if (!m_SharedStats.IsValid())
        {
            BufferDesc stats{};
            stats.size  = StatsRegionBytes();
            // TransferSrc: the per-slice rows are copied into the host-cached
            // frame's readback slot at the end of the pass (a direct CPU read of
            // this Upload buffer does not reflect the shader's atomic writes).
            stats.usage = static_cast<uint32_t>(BufferUsage::Storage)
                        | static_cast<uint32_t>(BufferUsage::TransferSrc)
                        | static_cast<uint32_t>(BufferUsage::TransferDst);
            stats.memoryUsage = BufferMemoryUsage::Upload; // device atomic target
            stats.debugName   = "GPUDrawStream.ScatterStats";
            m_SharedStats     = m_Device->CreateBuffer(stats);
        }

        if (!m_TableRing.IsValid())
        {
            const uint32_t tableRingBytes = std::max(m_PendingTableRingBytes, kTableRingBytes);
            BufferDesc table{};
            table.size        = tableRingBytes;
            table.usage       = static_cast<uint32_t>(BufferUsage::Storage);
            table.memoryUsage = BufferMemoryUsage::Upload; // CPU-written ring, GPU-read
            table.debugName   = "GPUDrawStream.BatchTableRing";
            m_TableRing       = m_Device->CreateBuffer(table);
            m_TableRingBytes  = tableRingBytes;
            m_TableRingCursor = 0u; // fresh ring — restart the monotonic cursor
        }

        // Never-read stand-in for bindings 10, 12 and 13, so a slice with no
        // dwell band and no rendered history still presents valid descriptors.
        // Created here rather than lazily so it joins the validity gate below —
        // a slice must never bind an invalid handle just because an allocation
        // failed.
        if (!m_HistoryStandIn.IsValid())
        {
            BufferDesc standIn{};
            standIn.size        = kPerInstanceHistoryMinBytes;
            standIn.usage       = static_cast<uint32_t>(BufferUsage::Storage)
                                | static_cast<uint32_t>(BufferUsage::TransferDst);
            standIn.memoryUsage = BufferMemoryUsage::DeviceLocal;
            standIn.debugName   = "GPUDrawStream.HistoryStandIn";
            m_HistoryStandIn    = m_Device->CreateBuffer(standIn);
        }

        // Readback slots sized in lockstep with the cursor arena. Recreated by
        // the cursor-growth path (RetireOutgrownArenaBuffers) whenever cursors grow.
        m_StatsReadback->Ensure(StatsRowBytes(), m_CursorCapacity);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("[GPUDrawStream] arena buffer creation failed: {}", e.what());
        return false;
    }

    if (!m_SharedRecords.IsValid() || !m_SharedCursors.IsValid()
        || !m_SharedIndirection.IsValid() || !m_SharedStats.IsValid() || !m_TableRing.IsValid()
        || !m_StatsReadback->IsReady() || !m_HistoryStandIn.IsValid())
        return false;

    m_PendingRecordCapacity = 0;
    m_PendingCursorCapacity = 0;
    m_PendingTableRingBytes = 0;
    return true;
}

void GPUDrawStreamBuilder::BeginArenaFrame()
{
    // The arena-past-binding episode ends after a frame in which no call passed the binding range.
    if (m_ArenaPastBindingFrame != m_ArenaFrameStamp)
        m_ArenaPastBindingReported = false;
    ++m_ArenaFrameStamp;

    for (auto it = m_RetiredBuffers.begin(); it != m_RetiredBuffers.end();)
    {
        if (--it->framesLeft == 0u)
        {
            if (m_Device && it->handle.IsValid())
                m_Device->DestroyBuffer(it->handle);
            it = m_RetiredBuffers.erase(it);
        }
        else
        {
            ++it;
        }
    }

    m_StatsReadback->TickRetired();

    // Close the previous frame's stats record with the recompute count after it (no gate of this frame has run
    // yet), then reduce the newest completed frame into the reading and return its tripwire counters. Runs before
    // RetireOutgrownArenaBuffers, which can retire the ring that holds the previous frame's slot.
    //
    // Tripwire: a later flush in the frame (phase-B recovery, a view's own scatter call) can change a row of a
    // world that a recorded slice reads after that slice took its table; the slice then drops the draw for one frame
    // (tableMisses, or overflows past a batch's capacity). Warn on the rising edge; GE_STRICT_SCATTER_TRIPWIRE asserts.
    m_StatsReadback->CloseFrame(m_ArenaFrameStamp - 1u, GetScatterRecomputeCount());
    const ScatterStats stats = ReduceShadowArcStats();
    if (stats.tableMisses != 0u || stats.overflows != 0u)
    {
        if (!m_TripwireLatched)
        {
            std::string slices;
            for (const ScatterStatsReadback::TripwireSliceHit& h : m_StatsReadback->ReadingTripwireSlices())
            {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "%s{view=%u cascade=%u phase=%u miss=%u ovf=%u}",
                              slices.empty() ? "" : " ", h.viewId,
                              static_cast<uint32_t>(h.cascadeIndex),
                              static_cast<uint32_t>(h.phase), h.tableMisses, h.overflows);
                slices += buf;
            }
            Logger::Log::Warning(
                "[GPUDrawStream] scatter snapshot seam: tableMisses={} overflows={} — a draw was "
                "dropped for one frame (a mid-frame flush mutated a row after this frame's "
                "snapshot; self-healing, design §3.2). Expected while a scene streams in; "
                "investigate only if it persists at steady state. Offending slices: {}",
                stats.tableMisses, stats.overflows,
                slices.empty() ? "(no per-slice attribution)" : slices.c_str());
            m_TripwireLatched = true;
        }
        static const bool kStrictTripwire =
            std::getenv("GE_STRICT_SCATTER_TRIPWIRE") != nullptr;
        if (kStrictTripwire)
            assert(false && "GPUDrawStream scatter tripwire fired");
    }
    else
    {
        m_TripwireLatched = false; // re-arm once the counters clear
    }

    RetireOutgrownArenaBuffers();

    m_ArenaRecordCursor    = 0;
    m_ArenaCursorCursor    = 0;
    m_ArenaStatsCursor     = 0;
    m_ArenaSkipLogged      = false;
    m_TableRingFrameBytes  = 0;
    m_ClassMapUploaded     = false;
    m_ClassMapRingOffset   = 0;
    m_ClassMapBytes        = 0;
    m_FrameSlices.clear();
    m_ScatterCallListsTaken = 0;
    m_RangeMap.Clear();
    m_PublishedSliceKeys.Clear();
    m_RangeInsertsBeforeEnd = 0;
}

void GPUDrawStreamBuilder::OnFrameSubmitted(const RenderGraph::RGFrame& frame,
                                            const IDevice::GpuSyncToken& token)
{
    m_StatsReadback->OnFrameSubmitted(frame, token);
}

void GPUDrawStreamBuilder::RegisterSlice(const SliceRegistration& slice)
{
    m_FrameSlices.push_back(slice);
}

GPUDrawStreamBuilder::BatchDrawRange
GPUDrawStreamBuilder::FindBatchDrawRange(uint32_t viewId, uint8_t cascadeIndex,
                                         uint32_t materialIndex, uint32_t meshIndex,
                                         SlicePhase phase) const
{
    const uint64_t key = MakeStreamKey(viewId, cascadeIndex, materialIndex, meshIndex, phase);
    const BatchDrawRange* range = m_RangeMap.Find(key);
    return range ? *range : BatchDrawRange{};
}

GPUDrawStreamBuilder::BatchDrawRange& GPUDrawStreamBuilder::GetOrInsertRange(uint64_t key)
{
    if (!m_RangeMap.Empty() && key < std::prev(m_RangeMap.end())->first && !m_RangeMap.Contains(key))
        ++m_RangeInsertsBeforeEnd;
    return m_RangeMap.GetOrInsert(key);
}

GPUDrawStreamBuilder::RenderedHistoryRead
GPUDrawStreamBuilder::GetRenderedHistoryForRead(uint32_t viewId) const
{
    const RenderedHistoryView* view = m_RenderedHistory.Find(viewId);
    if (!view)
        return {};
    return {view->buffers[view->currentIndex], view->bytes};
}

bool GPUDrawStreamBuilder::HasPublishedRangesForPhase(uint32_t viewId, uint8_t cascadeIndex,
                                                      SlicePhase phase) const
{
    return m_PublishedSliceKeys.Contains(MakeStreamKey(viewId, cascadeIndex, 0u, 0u, phase));
}

GPUDrawStreamBuilder::ScatterStats GPUDrawStreamBuilder::ReadScatterStats() const
{
    // The reading's tripwire, summed over its real slices. No per-call remap;
    // get_render_stats and the BeginArenaFrame tripwire log share this one value.
    return m_StatsReadback->ReadingTripwire();
}

const std::vector<GPUDrawStreamBuilder::ShadowArcSliceStat>& GPUDrawStreamBuilder::GetShadowArcStats() const
{
    return m_StatsReadback->Reading();
}

uint32_t GPUDrawStreamBuilder::StatsRowBytes() const
{
    return static_cast<uint32_t>(sizeof(ScatterSliceStats))
           + (m_ScatterStatsActive ? static_cast<uint32_t>(sizeof(ScatterSliceLevelStats)) : 0u);
}

size_t GPUDrawStreamBuilder::StatsRegionBytes() const
{
    return static_cast<size_t>(kStatsSliceCapacity) * StatsRowBytes();
}

GPUDrawStreamBuilder::ScatterStats GPUDrawStreamBuilder::ReduceShadowArcStats()
{
    ++m_ShadowArcReduceAttempts;
    if (!m_Device)
    {
        m_LiveTail = LiveTailObservation{};
        return {};
    }

    const bool reduced = m_StatsReadback->ReduceCompleted();
    if (!reduced || m_StatsReadback->ReadingFrame() + 1u != m_ArenaFrameStamp)
        ++m_ShadowArcStaleRejects;
    if (!reduced)
    {
        // A frame with no newer completed frame keeps the reading, its tripwire
        // and the census, so the latch does not re-arm on a gap in completion.
        return m_StatsReadback->ReadingTripwire();
    }

    // Every newer reading refreshes the census, however late it arrives, stamped with the recompute count after
    // the reading's own frame (LodCrossfadeLiveness.h says why the stamp decides). A reading with no rows or with
    // unobservable tails invalidates the census.
    const std::vector<ShadowArcSliceStat>& reading = m_StatsReadback->Reading();
    uint32_t frameTailRecords = 0;
    for (const ShadowArcSliceStat& s : reading)
        frameTailRecords += s.tailRecords;
    if (!reading.empty() && m_StatsReadback->ReadingUnobservableTailSlices() == 0u)
    {
        m_LiveTail.valid          = true;
        m_LiveTail.tailRecords    = frameTailRecords;
        m_LiveTail.recomputeCount = m_StatsReadback->ReadingRecomputeCount();
    }
    else
    {
        m_LiveTail = LiveTailObservation{};
    }
    return m_StatsReadback->ReadingTripwire();
}

uint32_t GPUDrawStreamBuilder::LookupShadowSurvivors(const std::vector<ShadowArcSliceStat>& stats,
                                                     uint32_t viewId, uint8_t cascadeIndex,
                                                     SlicePhase phase)
{
    // Linear scan of the reduced per-slice stats (a handful of slices per view —
    // main + up to 4 cascades + area/spot + point faces). A slice absent here
    // (not scheduled last frame, or a stats-row overflow) yields the unknown
    // sentinel so the caller records rather than risk a wrong skip.
    const uint8_t phaseByte = (phase == SlicePhase::B) ? 1u : 0u;
    for (const ShadowArcSliceStat& s : stats)
    {
        if (s.viewId == viewId && s.cascadeIndex == cascadeIndex && s.phase == phaseByte)
            return s.passedCasters;
    }
    return kShadowSurvivorsUnknown;
}

uint32_t GPUDrawStreamBuilder::PreviousFrameShadowSurvivors(uint32_t viewId, uint8_t cascadeIndex,
                                                            SlicePhase phase) const
{
    // Only a reading of the previous app frame describes the slices being drawn;
    // an older one may hold another layout, so it reads as unknown.
    if (!m_StatsReadback->HasReading() || m_StatsReadback->ReadingFrame() + 1u != m_ArenaFrameStamp)
        return kShadowSurvivorsUnknown;
    return LookupShadowSurvivors(m_StatsReadback->Reading(), viewId, cascadeIndex, phase);
}

bool GPUDrawStreamBuilder::ArenaExhausted(uint32_t neededRecords, uint32_t neededCursors,
                                          size_t tableBytes) const
{
    return m_ArenaRecordCursor + neededRecords > m_RecordCapacity
           || m_ArenaCursorCursor + neededCursors > m_CursorCapacity || tableBytes > m_TableRingBytes;
}

uint32_t GPUDrawStreamBuilder::UploadToTableRing(void* mapped, size_t align, const void* src, size_t bytes)
{
    if (!mapped)
        return 0u; // elided call: the ring content is an input to skipped dispatches only
    uint32_t offset = static_cast<uint32_t>((m_TableRingCursor + align - 1u) / align * align);
    if (offset + bytes > m_TableRingBytes)
        offset = 0u; // wrap
    m_TableRingCursor = offset + static_cast<uint32_t>(bytes);
    if (bytes > 0u)
        std::memcpy(static_cast<uint8_t*>(mapped) + offset, src, bytes);
    // The cursor never laps an in-flight region only while one frame's ring bytes times
    // kRetireFrameCount fit the ring. When they do not, this frame's write stands and the ring
    // grows at the next BeginArenaFrame, so an in-flight table can be stale for one frame.
    m_TableRingFrameBytes += static_cast<uint32_t>(bytes) + static_cast<uint32_t>(align);
    if (m_TableRingFrameBytes * kRetireFrameCount > m_TableRingBytes)
    {
        const uint64_t need = static_cast<uint64_t>(m_TableRingFrameBytes) * kRetireFrameCount;
        m_PendingTableRingBytes = static_cast<uint32_t>(
            std::min<uint64_t>(std::max<uint64_t>(m_PendingTableRingBytes, need + need / 2u), 0xFFFFFFFFull));
        if (!m_ArenaSkipLogged)
        {
            Logger::Log::Error("[GPUDrawStream] table ring headroom exceeded ({} B/frame x {} "
                               "frames > {} B ring) — growing to {} B next frame",
                               m_TableRingFrameBytes, kRetireFrameCount, m_TableRingBytes,
                               m_PendingTableRingBytes);
            m_ArenaSkipLogged = true;
        }
    }
    return offset;
}

RenderGraph::RGBuffer GPUDrawStreamBuilder::ScheduleUnifiedScatter(
    RenderGraph::RGFrame& frame, const char* passNameSuffix, int32_t rgPassPhase,
    RenderGraph::RGBuffer visibility, RenderGraph::RGBuffer instances,
    RenderGraph::RGBuffer scatterHot, RenderGraph::RGBuffer farSpheres, RenderGraph::RGBuffer meshes,
    const BatchRegistry& registry,
    std::span<const uint8_t> materialDepthClass, std::span<const uint32_t> materialColorClass,
    std::span<const uint32_t> meshPoolOrdered, std::span<const uint32_t> orderedToGroup,
    uint32_t instanceCount, uint32_t meshTableCount)
{
    // This call's lists live in a kept slot: its pass reads them, and the slot is given again only after the
    // next BeginArenaFrame. The slices are copied, so m_FrameSlices keeps its storage too.
    if (m_ScatterCallListsTaken == m_ScatterCallLists.size())
        m_ScatterCallLists.push_back(std::make_unique<ScatterCallLists>());
    ScatterCallLists& lists = *m_ScatterCallLists[m_ScatterCallListsTaken++];
    const uint64_t listsStamp = m_ArenaFrameStamp;
    lists.slices.assign(m_FrameSlices.begin(), m_FrameSlices.end());
    m_FrameSlices.clear();
    const std::vector<SliceRegistration>& slices = lists.slices;

    if (slices.empty() || instanceCount == 0u)
        return {};
    if (!GetOrCreateScatterPipeline().IsValid() || !EnsureArenaBuffers())
        return {};
    // Draw consolidation is a paired signal: the per-mesh ordered axis and its
    // rank->group inverse come from ONE MeshPoolGroupPlan refresh.
    assert(meshPoolOrdered.empty() == orderedToGroup.empty()
           && "pass both consolidation spans or neither");
    const bool groupActive = !meshPoolOrdered.empty() && !orderedToGroup.empty();
    // The mesh-major compaction pass is load-bearing under consolidation (the
    // published draw block is ITS output); a missing package drops the call
    // loudly rather than publishing ranges over never-written records.
    if (groupActive && !GetOrCreateGroupCompactPipeline().IsValid())
        return {};
    if (!m_SentinelBuffer.IsValid())
    {
        Logger::Log::Error("[GPUDrawStream] ScheduleUnifiedScatter: ordering sentinel invalid — "
                           "scatter dropped for this frame");
        return {};
    }
    if (!visibility.IsValid() || !instances.IsValid() || !meshes.IsValid())
        return {};

    // Lever 1: bind GPUScene's 40 B coalesced mirror at binding 1 when the
    // compact pipeline variant is active. If it is active but the caller passed
    // no mirror, the env-flag/wiring disagreed — binding the 240 B instance
    // buffer to the compact-struct shader would read garbage, so drop the
    // scatter instead of corrupting every draw (cannot happen with correct
    // wiring: GPUScene reads the same GE_SCATTER_COMPACT and creates the buffer).
    const bool useCompact = m_ScatterCompactActive;
    if (useCompact && !scatterHot.IsValid())
    {
        if (!m_ScatterHotMissingLogged)
        {
            Logger::Log::Error("[GPUDrawStream] compact scatter active but scatter-hot buffer "
                               "invalid — scatter dropped this frame (GE_SCATTER_COMPACT wiring)");
            m_ScatterHotMissingLogged = true;
        }
        return {};
    }
    const RenderGraph::RGBuffer instanceReadRG = useCompact ? scatterHot : instances;

    const bool anyShadowSlice =
        std::any_of(slices.begin(), slices.end(),
                    [](const SliceRegistration& s)
                    { return s.table == SliceTable::Shadow; });

    // Captured snapshot: the caller flushed GPUScene immediately before this
    // call, so the tables match the buffer content this call's dispatches read
    // (design §3.2). Later calls re-snapshot after THEIR flush.
    //
    // Two groupings of ONE registry snapshot: the color table (main-view +
    // depth prepass, keyed (material, mesh)) and — only when a shadow slice is
    // present — the shadow table (keyed (depth-class, mesh)). Each slice binds
    // whichever its table field names. Both total the same record count
    // (Σ capacities == live instances), so a slice consumes snapshotRecords
    // records regardless of which table it uses.
    // Color-class merge (P2) is active when the caller hands a non-empty map;
    // the cascade=None color/depth-prepass table then groups same-PSO opaque
    // casters into their colorClassId. Empty span = merge OFF = today's
    // (material, mesh) table, bit-for-bit.
    // Draw consolidation: a non-empty ORDERED map remaps BOTH tables' mesh
    // axis to per-mesh ranks sorted group-major — rows stay per-mesh (the
    // ranks are unique per live mesh, so the builders' merge maps never
    // collapse them) but a pool group's member rows become CONTIGUOUS, which
    // is what lets the compact pass pack each group region mesh-major and the
    // publisher span member rows with one range. The map itself is uploaded
    // per call below (binding 9) so the GPU search and this table build read
    // one snapshot.
    const bool colorMergeActive = !materialColorClass.empty();
    // The crossfade TAIL is a CALL-level property: it adds a whole record block
    // per slice, so the arena claim and the per-slice block strides must agree
    // across the call. A slice that does not crossfade leaves its tail block
    // unused; the shader's per-slice crossfadeTailActive is what decides whether
    // an instance may claim a tail pair. The tables themselves are UNCHANGED —
    // the tail reuses their per-row offsets against a different block base, so
    // no table byte moves when the feature engages.
    // Only a camera slice (Color table at cascade None) crossfades; a color
    // fan-out slice (probe face) registers with crossfadeDuration 0 anyway.
    const auto sliceCrossfades = [](const SliceRegistration& sl)
    {
        return sl.table == SliceTable::Color && sl.cascadeIndex == kCascadeIndexNone
               && sl.lod.crossfadeDuration > 0.0f && sl.lod.projection.ScaleY > 0.0f
               && sl.lod.forceLod == GE_LOD_AUTO_SELECT;
    };
    const bool callCrossfadeActive =
        std::any_of(slices.begin(), slices.end(), sliceCrossfades);

    // Both tables live in this scope: they are read only while this call
    // declares its passes (the ring upload and the elision digest copy them).
    Memory::ScratchScope scratch;
    const size_t tableCapacity = BatchTableCapacity(registry);
    uint32_t colorRecords = 0u;
    const std::span<BatchTableEntry> colorRows =
        scratch.AllocateArrayForOverwrite<BatchTableEntry>(tableCapacity);
    const std::span<const BatchTableEntry> colorTable =
        colorMergeActive ? BuildColorBatchTable(registry, materialColorClass, meshPoolOrdered,
                                                colorRows, scratch.Resource(), &colorRecords)
                         : BuildBatchTable(registry, meshPoolOrdered, colorRows, scratch.Resource(),
                                           &colorRecords);
    if (colorTable.empty() || colorRecords == 0u)
        return {};

    uint32_t shadowRecords = 0u;
    std::span<const BatchTableEntry> shadowTable;
    if (anyShadowSlice)
    {
        shadowTable = BuildShadowBatchTable(
            registry, materialDepthClass, meshPoolOrdered,
            scratch.AllocateArrayForOverwrite<BatchTableEntry>(tableCapacity), scratch.Resource(),
            &shadowRecords);
        assert(shadowRecords == colorRecords
               && "shadow table Σ capacities must equal color table's (merging only reduces rows)");
    }

    // The run layouts live in the call's slot, so a warm frame reuses their storage.
    FillTableRuns(colorTable, orderedToGroup, groupActive, lists.colorRuns);
    FillTableRuns(shadowTable, orderedToGroup, groupActive, lists.shadowRuns);
    const TableRunLayout& colorRuns  = lists.colorRuns;
    const TableRunLayout& shadowRuns = lists.shadowRuns;

    const uint32_t snapshotRecords  = colorRecords;
    const uint32_t colorBatchCount  = static_cast<uint32_t>(colorTable.size());
    const uint32_t shadowBatchCount = static_cast<uint32_t>(shadowTable.size());
    // One slice's cursor half-block. Shadow B <= color B by construction
    // (merging only reduces rows), so this is colorBatchCount; std::max keeps it
    // robust regardless. Under consolidation each half appends its table's
    // per-RUN count slots after the row cursors — the DrawIndexedIndirectCount
    // counts the compact pass writes (rows keep their scatter cursors for
    // capacity bounds, passed-caster stats, and the compact pass's live sums).
    const uint32_t cursorHalfStride = std::max(
        colorBatchCount + static_cast<uint32_t>(colorRuns.runs.size()),
        shadowBatchCount + static_cast<uint32_t>(shadowRuns.runs.size()));

    const uint32_t sliceCount    = static_cast<uint32_t>(slices.size());
    // Tail blocks belong to the TAIL-CAPABLE slices, not to every slice. Only a
    // camera slice can write a tail record (sliceCrossfades), so a crossfading
    // call's shadow buckets would otherwise each reserve a whole dead tail block
    // — on a 4-cascade scene that is the difference between doubling the claim
    // and raising it by a seventh. The dense index is what the tail record base
    // expressions address, so reservation and addressing cannot drift.
    std::vector<uint32_t>& sliceTailIndex = lists.tailIndex;
    sliceTailIndex.assign(sliceCount, kNoTailBlock);
    uint32_t tailSliceCount = 0u;
    for (uint32_t s = 0; s < sliceCount; ++s)
        if (sliceCrossfades(slices[s]))
            sliceTailIndex[s] = tailSliceCount++;
    assert((tailSliceCount > 0u) == callCrossfadeActive
           && "tail block count and the call-level crossfade flag must agree");

    // Class blocks belong only to the slices that split caster classes (a kept cascade).
    std::vector<uint32_t>& sliceClassIndex = lists.classIndex;
    sliceClassIndex.assign(sliceCount, kNoCasterClassBlock);
    uint32_t classSliceCount = 0u;
    for (uint32_t s = 0; s < sliceCount; ++s)
    {
        if (!slices[s].splitsCasterClasses)
            continue;
        assert(slices[s].table == SliceTable::Shadow && sliceTailIndex[s] == kNoTailBlock &&
               "only a shadow slice splits caster classes");
        sliceClassIndex[s] = classSliceCount++;
    }

    // Per-slice cursor blocks (see FillSliceCursorOffsets): every cursor base in
    // this call comes from here; `s * stride` is not an address.
    const uint32_t cursorOffsetEnd = FillSliceCursorOffsets(sliceTailIndex, sliceClassIndex,
                                                            cursorHalfStride, lists.cursorOffset);
    const std::vector<uint32_t>& sliceCursorOffset = lists.cursorOffset;

    // Record blocks, in arena order, in BLOCK units of snapshotRecords:
    //   [s]                                    head staging (the scatter's output)
    //   [sliceCount + s]                       head draw    (consolidation only)
    //   [blocksPerSlice*sliceCount + t]        tail staging (crossfade only)
    //   [blocksPerSlice*sliceCount + tailSliceCount + t]
    //                                          tail draw    (crossfade AND consolidation)
    //   [classStaging + 2k], [+ 2k + 1]        static, dynamic class staging (split slices only)
    //   [classDraw + 2k], [+ 2k + 1]           static, dynamic class draw (split AND consolidation)
    // with t = sliceTailIndex[s] and k = sliceClassIndex[s]. Head blocks come first and keep today's base
    // expressions, so the OFF path claims the same arena bytes at the same
    // offsets as before the tail existed.
    const uint32_t blocksPerSlice = groupActive ? 2u : 1u;
    const uint32_t neededBlocks = (sliceCount + tailSliceCount + 2u * classSliceCount) * blocksPerSlice;
    const uint64_t neededRecordBytes = ScatterArenaRecordBytes(neededBlocks, snapshotRecords);
    const uint64_t maxArenaRecords = MaxArenaRecords();
    const uint64_t arenaRecords = uint64_t{m_ArenaRecordCursor} + neededRecordBytes / kDrawCommandStride;
    if (arenaRecords > maxArenaRecords)
    {
        ReportArenaPastBindingRange(snapshotRecords, sliceCount, arenaRecords * kDrawCommandStride,
                                    maxArenaRecords * kDrawCommandStride, passNameSuffix);
        return {};
    }
    const uint32_t neededRecords = static_cast<uint32_t>(neededRecordBytes / kDrawCommandStride);
    const uint32_t neededCursors = cursorOffsetEnd;

    size_t align = m_Device->GetCapabilities().minStorageBufferOffsetAlignment;
    if (align < sizeof(BatchTableEntry))
        align = sizeof(BatchTableEntry);
    const size_t colorTableBytes  = static_cast<size_t>(colorBatchCount) * sizeof(BatchTableEntry);
    const size_t shadowTableBytes = static_cast<size_t>(shadowBatchCount) * sizeof(BatchTableEntry);
    // Everything this call writes into the ring needs its own aligned slot:
    // both tables, plus (under consolidation) the ordered mesh-axis map and
    // the per-row run maps the compact pass reads. Sizing them here keeps the
    // grow-or-skip guard ahead of the ring-wrap headroom fallback.
    const size_t groupRingBytes =
        !groupActive ? 0u
                     : meshPoolOrdered.size() * sizeof(uint32_t)
                           + (colorRuns.rowRun.size() + shadowRuns.rowRun.size()) * 2u
                                 * sizeof(uint32_t)
                           + 3u * align;
    // One level record per slice, each at an aligned offset, so each slice binds its own.
    const size_t sliceLevelStride = (sizeof(ScatterSliceLevel) + align - 1u) / align * align;
    const size_t sliceLevelBytes  = static_cast<size_t>(sliceCount) * sliceLevelStride;
    const size_t combinedTableBytes =
        colorTableBytes + shadowTableBytes + groupRingBytes + sliceLevelBytes + 3u * align;

    // Schedule-time arena guard (design §8-A2/M2): resize BEFORE any recording —
    // the GPU tripwire cannot prevent an out-of-bounds write. Each exhausted
    // dimension requests its own growth.
    if (ArenaExhausted(neededRecords, neededCursors, combinedTableBytes))
    {
        if (m_ArenaRecordCursor + neededRecords > m_RecordCapacity)
        {
            // The growth slack stops at what one binding covers.
            const uint64_t need = arenaRecords;
            m_PendingRecordCapacity = std::max(
                m_PendingRecordCapacity, static_cast<uint32_t>(std::min(need + need / 2u, maxArenaRecords)));
        }
        if (m_ArenaCursorCursor + neededCursors > m_CursorCapacity)
        {
            const uint32_t need = m_ArenaCursorCursor + neededCursors;
            m_PendingCursorCapacity = std::max(m_PendingCursorCapacity, need + need / 2u);
        }
        if (combinedTableBytes > m_TableRingBytes)
        {
            // Size for kRetireFrameCount frames of this call's tables so an
            // in-flight dispatch is never lapped, +50% slack. Upload memory, cheap.
            const uint64_t need = static_cast<uint64_t>(combinedTableBytes) * kRetireFrameCount;
            m_PendingTableRingBytes = static_cast<uint32_t>(
                std::min<uint64_t>(std::max<uint64_t>(m_PendingTableRingBytes, need + need / 2u),
                                   0xFFFFFFFFull));
        }
        // Grow NOW when this is the frame's first claim. At a zero arena cursor
        // no call this frame has claimed a range, so no pass of this frame has
        // been recorded against these buffers and no consumer range references
        // them — retiring and recreating here is the same operation
        // BeginArenaFrame performs, one call later. Deferring instead costs the
        // frame a whole pass: an undersized initial arena would present a frame
        // with no world geometry, which no growth policy makes acceptable.
        const bool arenaUntouchedThisFrame =
            m_ArenaRecordCursor == 0u && m_ArenaCursorCursor == 0u && m_TableRingFrameBytes == 0u;
        if (arenaUntouchedThisFrame)
        {
            RetireOutgrownArenaBuffers();
            EnsureArenaBuffers();
        }
        // A mid-frame trip cannot resize (earlier calls this frame hold the
        // current buffers in already-recorded passes), and an allocation failure
        // cannot either: both still skip, loudly, and self-heal next frame.
        if (ArenaExhausted(neededRecords, neededCursors, combinedTableBytes))
        {
            if (!m_ArenaSkipLogged)
            {
                Logger::Log::Error("[GPUDrawStream] scatter arena exhausted ({}+{} records of {}, "
                                   "{}+{} cursors of {}, tables {} of {} B); "
                                   "skipping '{}' this frame, growing next frame",
                                   m_ArenaRecordCursor, neededRecords, m_RecordCapacity,
                                   m_ArenaCursorCursor, neededCursors, m_CursorCapacity,
                                   combinedTableBytes, m_TableRingBytes,
                                   passNameSuffix ? passNameSuffix : "");
                m_ArenaSkipLogged = true;
            }
            return {};
        }
    }

    // Claim this call's arena ranges.
    const uint32_t callRecordBase = m_ArenaRecordCursor;
    const uint32_t callCursorBase = m_ArenaCursorCursor;
    m_ArenaRecordCursor += neededRecords;
    m_ArenaCursorCursor += neededCursors;

    // Block-index offsets for the four record blocks (see the layout above).
    // Head blocks index by slice, tail blocks by sliceTailIndex[s]. Without
    // consolidation the compact pass never runs, so staging IS the draw block
    // and the two offsets coincide.
    const uint32_t headDrawBlockOffset    = groupActive ? sliceCount : 0u;
    const uint32_t tailStagingBlockOffset = blocksPerSlice * sliceCount;
    const uint32_t tailDrawBlockOffset =
        groupActive ? tailStagingBlockOffset + tailSliceCount : tailStagingBlockOffset;
    const uint32_t classStagingBlockOffset = blocksPerSlice * (sliceCount + tailSliceCount);
    const uint32_t classDrawBlockOffset =
        groupActive ? classStagingBlockOffset + 2u * classSliceCount : classStagingBlockOffset;
    const CasterClassLayout classLayout{callRecordBase, snapshotRecords, classStagingBlockOffset,
                                        classDrawBlockOffset, cursorHalfStride};


    // ── Idle recompute elision (lever #2): byte-record this call's complete
    // dispatch input set; identical for kElisionSettleFrames consecutive
    // frames ⇒ the shared records/cursors already hold exactly what this
    // call's dispatches would write at these same arena offsets — skip the
    // ring uploads and the RG pass, keep the claims + range publication + the
    // stats bindings (the readback mirror still holds the last executed
    // frame's copy under this identical layout, so the reduce stays valid).
    // Deliberate exclusions from the record: per-slot GPUScene buffer handles
    // (they cycle every frame; content identity = ctx.GpuSceneEpoch) and the
    // upload-ring table OFFSETS (inputs to skipped uploads only).
    // The only lookup of this call; the pass does not capture the gate.
    SuffixElisionGate& elisionGate =
        m_ElisionGates.GetOrInsert(Hashing::Fnv1a64(std::string_view(passNameSuffix ? passNameSuffix : "")));
    if (m_PendingRecordCapacity > m_RecordCapacity || m_PendingCursorCapacity > m_CursorCapacity ||
        m_PendingTableRingBytes > m_TableRingBytes)
        elisionGate.Gate.ForceRecompute(); // growth applies next BeginArenaFrame — never skip into it
    ElisionInputBlob& elisionInputs = elisionGate.Inputs;
    elisionInputs.Clear();
    {
        ElisionInputBlob& b = elisionInputs;
        b.Append(m_ElisionCtx.ContentEpoch);
        b.Append(m_ElisionCtx.GpuSceneEpoch);
        b.Append(m_ElisionCtx.VisibilityWriteEpoch);
        b.Append(rgPassPhase);
        b.Append(instanceCount);
        b.Append(meshTableCount);
        b.Append(colorMergeActive);
        b.Append(groupActive);
        // Sizes the arena claim, the cursor stride and the published tail
        // segments. Derivable from the per-slice durations below, but recorded
        // in its own right so the layout decision can never drift from the gate.
        b.Append(callCrossfadeActive);
        // How many slices own a tail block, which is what places every tail
        // base — a slice set that changes only in WHICH slices crossfade moves
        // the tail blocks without changing any other recorded input.
        b.Append(tailSliceCount);
        // How many slices own class blocks, which places every class base.
        b.Append(classSliceCount);
        b.Append(useCompact);
        b.Append(m_ScatterStatsActive);
        // Arena identity + this call's claimed bases: identical bases are what
        // make the retained record/cursor regions line up with the published
        // ranges below.
        b.Append(m_SharedRecords.id);
        b.Append(m_SharedCursors.id);
        b.Append(m_SharedIndirection.id);
        b.Append(m_SharedStats.id);
        b.Append(m_TableRing.id);
        b.Append(m_SentinelBuffer.id);
        b.Append(m_RecordCapacity);
        b.Append(m_CursorCapacity);
        b.Append(callRecordBase);
        b.Append(callCursorBase);
        b.Append(m_ArenaStatsCursor); // == callStatsBase (claimed just below)
        // Cursor layout: the half-block size plus every slice's own base. The
        // bases are no longer derivable from a single stride, and they are what
        // the retained cursor regions line up against.
        b.Append(cursorHalfStride);
        b.AppendBytes(sliceCursorOffset.data(), sliceCursorOffset.size() * sizeof(uint32_t));
        b.Append(snapshotRecords);
        // Full slice set, field by field (padding never enters the blob).
        b.Append(static_cast<uint32_t>(slices.size()));
        for (const SliceRegistration& s : slices)
        {
            b.Append(s.viewId);
            b.Append(s.cascadeIndex);
            b.Append(static_cast<uint8_t>(s.phase));
            b.Append(static_cast<uint8_t>(s.table));
            b.Append(s.visibilityOffsetBytes);
            b.Append(s.disableVisibilityCheck);
            b.Append(s.viewWorldKey);
            b.Append(s.lod.cameraPos.x);
            b.Append(s.lod.cameraPos.y);
            b.Append(s.lod.cameraPos.z);
            b.Append(s.lod.originSector.x);
            b.Append(s.lod.originSector.y);
            b.Append(s.lod.originSector.z);
            b.Append(s.lod.projection.ScaleY);
            b.Append(s.lod.projection.ClipWPerDistance);
            b.Append(s.lod.projection.ClipWConstant);
            b.Append(s.lod.lodBiasGlobal);
            b.Append(s.lod.forceLod);
            b.Append(s.lod.smallCullCoverage);
            b.Append(s.lod.sseThresholdToCoverage);
            b.Append(s.lod.sseThresholdToCoverageTight);
            b.Append(s.lod.densityToCoverage);
            b.Append(s.lod.densityToRadius);
            b.Append(s.lod.pixelsToCoverage);
            b.Append(s.lod.farTexelWorldSize);
            // The crossfade DURATION is a dispatch input (it sizes the tables and
            // gates the shader); the frame CLOCK deliberately is not — see
            // SetFrameTimeSeconds.
            b.Append(s.lod.crossfadeDuration);
            b.Append(s.lod.lodHysteresisBand);
            b.Append(s.splitsCasterClasses);
        }
        // Both batch tables + the run maps + the routing maps — the exact
        // bytes the dispatches would consume (BatchTableEntry is 4×uint32,
        // padding-free by construction).
        b.Append(static_cast<uint32_t>(colorTable.size()));
        b.AppendBytes(colorTable.data(), colorTable.size() * sizeof(BatchTableEntry));
        b.Append(static_cast<uint32_t>(shadowTable.size()));
        b.AppendBytes(shadowTable.data(), shadowTable.size() * sizeof(BatchTableEntry));
        b.Append(static_cast<uint32_t>(colorRuns.rowRun.size()));
        b.AppendBytes(colorRuns.rowRun.data(),
                      colorRuns.rowRun.size() * sizeof(uint32_t) * 2u);
        b.Append(static_cast<uint32_t>(shadowRuns.rowRun.size()));
        b.AppendBytes(shadowRuns.rowRun.data(),
                      shadowRuns.rowRun.size() * sizeof(uint32_t) * 2u);
        b.Append(static_cast<uint32_t>(materialColorClass.size()));
        b.AppendBytes(materialColorClass.data(), materialColorClass.size() * sizeof(uint32_t));
        b.Append(static_cast<uint32_t>(meshPoolOrdered.size()));
        b.AppendBytes(meshPoolOrdered.data(), meshPoolOrdered.size() * sizeof(uint32_t));
        b.Append(static_cast<uint32_t>(orderedToGroup.size()));
        b.AppendBytes(orderedToGroup.data(), orderedToGroup.size() * sizeof(uint32_t));
    }
    const RecomputeElisionGate::Decision elide =
        elisionGate.Gate.Evaluate(m_ArenaFrameStamp, elisionInputs,
                                  m_ElisionCtx.AllowElision, kElisionSettleFrames);
    // Settle/unsettle edges are the same opt-in instrument as the window below.
    if (IdleElisionLoggingEnabled() && elide.Skip != elisionGate.LogState)
    {
        if (elide.Skip)
            Logger::Log::Info("[IdleElision] Scatter '{}' engaged: {} slice dispatch(es) elided",
                              passNameSuffix ? passNameSuffix : "", slices.size());
        else
            Logger::Log::Info("[IdleElision] Scatter '{}' disengaged: {}",
                              passNameSuffix ? passNameSuffix : "",
                              ElisionDisengageReason(elide.Cause, elide.Skip));
        elisionGate.LogState = elide.Skip;
    }
    // Periodic cause window per suffix, for windows that lost elision — a run
    // that never engages names its blocker; a settled one stays quiet.
    if (elisionGate.Gate.ShouldReportWindow(600) && IdleElisionLoggingEnabled())
    {
        const RecomputeElisionGate::Stats& st = elisionGate.Gate.GetStats();
        Logger::Log::Info("[IdleElision] Scatter '{}' window: eval {} skip {} | first {} forced {} "
                          "gap {} changed {} unsettled {} | epochs: content {} scene {} viswrite {}",
                          passNameSuffix ? passNameSuffix : "", st.Evaluated, st.Skipped,
                          st.CauseCounts[static_cast<size_t>(ElisionCause::FirstEvaluate)],
                          st.CauseCounts[static_cast<size_t>(ElisionCause::Forced)],
                          st.CauseCounts[static_cast<size_t>(ElisionCause::EvaluationGap)],
                          st.CauseCounts[static_cast<size_t>(ElisionCause::InputsChanged)],
                          st.CauseCounts[static_cast<size_t>(ElisionCause::NotSettled)],
                          m_ElisionCtx.ContentEpoch, m_ElisionCtx.GpuSceneEpoch,
                          m_ElisionCtx.VisibilityWriteEpoch);
    }

    // Per-slice stats rows (P0 shadow-arc instrumentation). Slices past the
    // fixed array capacity share the last scratch row and lose attribution. The
    // draw path is unaffected, but a TAIL-CAPABLE slice losing attribution also
    // loses its crossfade tail from the census, which IS draw-affecting — the
    // range-publish loop below counts those for the readback (AddUnobservableTailSlice) and the
    // reduce then reports the whole reading unknown rather than a silent zero.
    const uint32_t callStatsBase = m_ArenaStatsCursor;
    m_ArenaStatsCursor += sliceCount;
    if (m_ArenaStatsCursor > kStatsSliceCapacity && !m_StatsSliceOverflowLogged)
    {
        Logger::Log::Warning("[GPUDrawStream] scatter slice stats capacity ({}) exceeded ({} slices); "
                             "per-slice shadow-arc attribution clamped for the overflow",
                             kStatsSliceCapacity, m_ArenaStatsCursor);
        m_StatsSliceOverflowLogged = true;
    }

    // Write both tables into the host-visible ring at aligned offsets. The ring
    // is sized for (frames-in-flight + 1) frames of tables, so the monotonic
    // cursor never laps an in-flight region. On an elided call the uploads are
    // skipped wholesale — the tables are inputs to the skipped dispatches only
    // (range publication below reads the CPU-side vectors, not the ring).
    void* mapped = elide.Skip ? nullptr : m_Device->MapBuffer(m_TableRing);
    if (!mapped && !elide.Skip)
    {
        Logger::Log::Error("[GPUDrawStream] scatter table ring map failed; pass dropped");
        return {};
    }
    // Upload this call's materialColorClass map just ahead of its tables. The map changes when a
    // material registers mid-frame, so binding 8 and the table a slice binds come from one snapshot only
    // when each call uploads its own map. GE_SCATTER_COLORMAP_PERCALL=0 uploads it once per frame.
    if (!elide.Skip && colorMergeActive && (m_ColorMapPerCall || !m_ClassMapUploaded))
    {
        m_ClassMapBytes      = static_cast<uint32_t>(materialColorClass.size() * sizeof(uint32_t));
        m_ClassMapRingOffset = UploadToTableRing(mapped, align, materialColorClass.data(), m_ClassMapBytes);
        m_ClassMapUploaded   = true;
    }
    // Ordered mesh-axis map (binding 9): uploaded per call for the same reason
    // as the color-class map — the tables above were built through THIS span,
    // so the map a dispatch binds must be the same snapshot (a mid-frame mesh
    // registration leaves new meshes absent; a stale map would route them to
    // the absent pseudo row → tableMiss instead of a wrong region). The
    // ordered ranks are additionally per-Refresh data with NO cross-frame
    // stability — per-call upload is what makes that safe.
    uint32_t groupMapRingOffset = 0u;
    uint32_t groupMapBytes      = 0u;
    if (groupActive)
    {
        groupMapBytes      = static_cast<uint32_t>(meshPoolOrdered.size() * sizeof(uint32_t));
        groupMapRingOffset = UploadToTableRing(mapped, align, meshPoolOrdered.data(), groupMapBytes);
    }
    // Per-row {runStart, runIndex} maps for the compact pass — one snapshot
    // with the tables they describe.
    uint32_t colorRowRunOffset  = 0u;
    uint32_t shadowRowRunOffset = 0u;
    if (groupActive)
    {
        colorRowRunOffset = UploadToTableRing(mapped, align, colorRuns.rowRun.data(),
                                              colorRuns.rowRun.size() * sizeof(uint32_t) * 2u);
        if (anyShadowSlice && !shadowRuns.rowRun.empty())
            shadowRowRunOffset = UploadToTableRing(mapped, align, shadowRuns.rowRun.data(),
                                                   shadowRuns.rowRun.size() * sizeof(uint32_t) * 2u);
    }
    const uint32_t colorTableOffset = UploadToTableRing(mapped, align, colorTable.data(), colorTable.size_bytes());
    const uint32_t shadowTableOffset =
        anyShadowSlice ? UploadToTableRing(mapped, align, shadowTable.data(), shadowTable.size_bytes()) : 0u;
    // The ring stays mapped until the slices' level records join it below, after their bands resolve.

    // Binding-8 (materialColorClass) source for every dispatch this call. When
    // merging is active every slice binds the uploaded map (color slices read
    // it; shadow/off slices leave it unread but the binding must be valid).
    // Otherwise bind the color table region — a valid, never-read stand-in that
    // avoids any extra upload on the OFF path.
    const uint32_t classBindOffset = colorMergeActive ? m_ClassMapRingOffset : colorTableOffset;
    const uint32_t classBindBytes  =
        colorMergeActive ? m_ClassMapBytes : static_cast<uint32_t>(colorTableBytes);
    // Binding-9 (meshPoolGroup) source: the per-call map when consolidation is
    // active, else the color table region as a valid never-read stand-in (the
    // same pattern binding 8 uses on the merge-OFF path).
    const uint32_t groupBindOffset = groupActive ? groupMapRingOffset : colorTableOffset;
    const uint32_t groupBindBytes =
        groupActive ? groupMapBytes : static_cast<uint32_t>(colorTableBytes);

    // The frame's first publishing call opens its stats slot, elided or not: the
    // frame's bindings below are reduced once that slot completes.
    const BufferHandle statsSlot = m_StatsReadback->OpenFrame(frame, m_ArenaFrameStamp);

    // Publish consumer ranges for every slice × batch. A shadow slice
    // (SliceTable::Shadow) publishes from the shadow table — class-0 groups
    // land under MakeStreamKey(view, cascade, sentinel, mesh), material-
    // dependent groups under the real (material, mesh) — everything else uses
    // the color table's (material, mesh) keys. Under consolidation ranges are
    // published per RUN (class × pool group × parity) over the slice's DRAW
    // block: the compact pass packs each run densely from its first row's
    // capacity prefix and writes its live total into the run's count slot.

    // Slices publish in stream-key order, so the ranges of a slice go after those of the slices before it.
    // The GPU blocks of the slices keep the order s.
    m_SlicePublishOrder.resize(sliceCount);
    for (uint32_t s = 0; s < sliceCount; ++s)
        m_SlicePublishOrder[s] = s;
    std::sort(m_SlicePublishOrder.begin(), m_SlicePublishOrder.end(), [&slices](uint32_t a, uint32_t b)
              { return std::pair(SliceStreamKey(slices[a]), a) < std::pair(SliceStreamKey(slices[b]), b); });
    for (const uint32_t s : m_SlicePublishOrder)
    {
        const SliceRegistration& slice = slices[s];
        const bool sliceIsShadow = slice.table == SliceTable::Shadow;
        const std::span<const BatchTableEntry> sliceTable = sliceIsShadow ? shadowTable : colorTable;
        const TableRunLayout& sliceRuns = sliceIsShadow ? shadowRuns : colorRuns;
        const uint32_t sliceRecordBase =
            callRecordBase + (headDrawBlockOffset + s) * snapshotRecords;
        const uint32_t sliceCursorBase = callCursorBase + sliceCursorOffset[s];
        // Tail publication runs only where the slice actually has a tail: a
        // shadow bucket in a crossfading call reserves no tail block and never
        // writes a tail record, so publishing one would issue an indirect draw
        // against a permanently zero count slot.
        const bool sliceHasTail = sliceTailIndex[s] != kNoTailBlock;
        const uint32_t tailRecordBase =
            sliceHasTail
                ? callRecordBase + (tailDrawBlockOffset + sliceTailIndex[s]) * snapshotRecords
                : 0u;
        // Only a tail-capable slice reserved the second half; for any other slice
        // base + half is the NEXT slice's block, so it must never be formed.
        const uint32_t tailCursorBase = sliceHasTail ? sliceCursorBase + cursorHalfStride : 0u;
        const uint32_t classIndex = sliceClassIndex[s];

        // Record the per-slice binding so the next BeginArenaFrame can sum this
        // slice's passed-casters (its cursor entries) and read its triangle row.
        // Overflow slices (past the stats array) get no binding — no attribution.
        if (const uint32_t sliceStatsIndex = callStatsBase + s;
            sliceStatsIndex < kStatsSliceCapacity)
        {
            ScatterStatsReadback::SliceBinding sb{};
            sb.viewId       = slice.viewId;
            sb.cascadeIndex = slice.cascadeIndex;
            sb.phase        = static_cast<uint8_t>(slice.phase);
            sb.statsIndex   = sliceStatsIndex;
            sb.cursorBase   = sliceCursorBase;
            sb.batchCount   = static_cast<uint32_t>(sliceTable.size());
            // Fading instances write their pair to the tail, so the head cursors
            // alone would under-report this slice's records mid-transition. Sum
            // both halves: passed-casters stays "records this slice emitted",
            // which is the quantity the measurement harnesses read.
            sb.tailCursorBase = tailCursorBase;
            m_StatsReadback->AddBinding(sb);
        }
        else if (sliceHasTail)
        {
            // A tail-capable slice with no binding is a hole in the crossfade
            // census, not just missing attribution: its tail cursors are never
            // summed, so a live fade in this slice would read as a settled zero
            // and elision would freeze its record pair. Make the whole reading
            // honest-unknown instead (ScatterStatsReadback::AddUnobservableTailSlice).
            m_StatsReadback->AddUnobservableTailSlice();
        }

        const uint64_t sliceKey = SliceStreamKey(slice);
        bool slicePublished = false;
        if (groupActive)
        {
            // One range per run, keyed by POOL GROUP (the consumers' axis).
            // MakeStreamKey masks the mesh field to 24 bits, so a group's
            // parity-0 run and its parity-1 sibling run collapse to the SAME
            // key — fill the matching segment (runs arrive in table sort
            // order: parity-0 runs of a class precede its parity-1 runs).
            const uint32_t rowCount = static_cast<uint32_t>(sliceTable.size());
            for (uint32_t g = 0; g < static_cast<uint32_t>(sliceRuns.runs.size()); ++g)
            {
                const TableRun&        run   = sliceRuns.runs[g];
                const BatchTableEntry& first = sliceTable[run.startRow];
                const bool     mirroredRun = (first.meshIndex & kMeshParityBit) != 0u;
                const uint32_t ordered     = first.meshIndex & ~kMeshParityBit;
                const uint32_t groupKey    = ordered < orderedToGroup.size()
                                                 ? orderedToGroup[ordered]
                                                 : kAbsentPoolGroup;
                BatchDrawRange& range = GetOrInsertRange(MakeStreamKey(
                    slice.viewId, slice.cascadeIndex, first.materialIndex, groupKey,
                    slice.phase));
                range.recordBuffer = m_SharedRecords;
                range.countBuffer  = m_SharedCursors;
                BatchDrawSegment head{};
                head.cmdByteOffset = static_cast<size_t>(sliceRecordBase + first.recordOffset)
                                     * kDrawCommandStride;
                head.countByteOffset =
                    static_cast<size_t>(sliceCursorBase + rowCount + g) * sizeof(uint32_t);
                head.maxDrawCount = run.capacity;
                // The tail block is compacted by a second dispatch of the same
                // pass, so its run layout — bases, run count slots, dense
                // packing — mirrors the head's exactly. run.capacity is a safe
                // bound here (not the paired bound the unconsolidated path
                // needs): the compact pass writes the count slot itself and
                // rounds each row's live tail down to an even count.
                BatchDrawSegment tail{};
                if (sliceHasTail)
                {
                    tail.cmdByteOffset = static_cast<size_t>(tailRecordBase + first.recordOffset)
                                         * kDrawCommandStride;
                    tail.countByteOffset =
                        static_cast<size_t>(tailCursorBase + rowCount + g) * sizeof(uint32_t);
                    tail.maxDrawCount = run.capacity;
                }
                // The compact pass packs each class block into its own runs and count slots.
                const uint32_t countSlot = rowCount + g;
                const BatchDrawSegment staticSegment = classLayout.Segment(
                    classIndex, sliceCursorBase, kStaticCasterClass, first.recordOffset, countSlot, run.capacity);
                const BatchDrawSegment dynamicSegment = classLayout.Segment(
                    classIndex, sliceCursorBase, kDynamicCasterClass, first.recordOffset, countSlot, run.capacity);
                if (mirroredRun)
                {
                    range.mirrored        = head;
                    range.mirroredTail    = tail;
                    range.mirroredStatic  = staticSegment;
                    range.mirroredDynamic = dynamicSegment;
                }
                else
                {
                    range.even        = head;
                    range.evenTail    = tail;
                    range.evenStatic  = staticSegment;
                    range.evenDynamic = dynamicSegment;
                }
                slicePublished |= range.IsValid();
            }
        }
        else
        {
            for (uint32_t b = 0; b < static_cast<uint32_t>(sliceTable.size()); ++b)
            {
                const BatchTableEntry& e = sliceTable[b];
                // MakeStreamKey masks the mesh field to 24 bits, so a parity-0 row
                // and its parity-1 sibling collapse to the SAME range-map key — they
                // MUST merge into one BatchDrawRange (two segments), not overwrite
                // each other. Detect parity from bit 24 and fill the matching
                // segment, preserving the other (rows arrive in sort order, so the
                // parity-0 block precedes the parity-1 block for a material).
                const bool     mirroredRow = (e.meshIndex & kMeshParityBit) != 0u;
                const uint32_t realMesh    = e.meshIndex & ~kMeshParityBit;
                BatchDrawRange& range = GetOrInsertRange(MakeStreamKey(
                    slice.viewId, slice.cascadeIndex, e.materialIndex, realMesh, slice.phase));
                range.recordBuffer = m_SharedRecords;
                range.countBuffer  = m_SharedCursors;
                BatchDrawSegment head{};
                head.cmdByteOffset = static_cast<size_t>(sliceRecordBase + e.recordOffset)
                                     * kDrawCommandStride;
                head.countByteOffset = static_cast<size_t>(sliceCursorBase + b) * sizeof(uint32_t);
                head.maxDrawCount    = e.capacity;
                // The tail reuses the row's own recordOffset against the tail block
                // base. There is no compact pass here, so the count slot IS the raw
                // cursor and maxDrawCount is the only clamp — it must be the PAIRED
                // bound, or an odd-capacity row whose tail filled would draw one
                // slot the scatter refused to write.
                BatchDrawSegment tail{};
                if (sliceHasTail)
                {
                    tail.cmdByteOffset = static_cast<size_t>(tailRecordBase + e.recordOffset)
                                         * kDrawCommandStride;
                    tail.countByteOffset =
                        static_cast<size_t>(tailCursorBase + b) * sizeof(uint32_t);
                    tail.maxDrawCount = TailDrawBound(e.capacity);
                }
                // The raw class cursor is the count, as for the head.
                const BatchDrawSegment staticSegment = classLayout.Segment(
                    classIndex, sliceCursorBase, kStaticCasterClass, e.recordOffset, b, e.capacity);
                const BatchDrawSegment dynamicSegment = classLayout.Segment(
                    classIndex, sliceCursorBase, kDynamicCasterClass, e.recordOffset, b, e.capacity);
                if (mirroredRow)
                {
                    range.mirrored        = head;
                    range.mirroredTail    = tail;
                    range.mirroredStatic  = staticSegment;
                    range.mirroredDynamic = dynamicSegment;
                }
                else
                {
                    range.even        = head;
                    range.evenTail    = tail;
                    range.evenStatic  = staticSegment;
                    range.evenDynamic = dynamicSegment;
                }
                slicePublished |= range.IsValid();
            }
        }
        // The pool-group runs and the per-batch rows publish the slice here.
        if (slicePublished)
            m_PublishedSliceKeys.Insert(sliceKey);
    }

    const RenderGraph::RGBuffer ordering =
        frame.ImportExternalBuffer("DrawStream.Ordering", m_SentinelBuffer);

    // Elided call: the published ranges above point into the retained
    // record/cursor regions the last executed identical call wrote (same
    // bases by construction — the bases are part of the gate's record).
    // Consumers' Read on the ordering sentinel is a plain first-touch import
    // this frame (no writer): cross-frame memory visibility rides the last
    // executed scatter's global stream-ready barrier + the frame fence.
    if (elide.Skip)
        return ordering;

    // The ranges this call's pass copies into the frame's stats slot.
    const uint32_t callStatsRows =
        callStatsBase < kStatsSliceCapacity
            ? std::min(static_cast<uint32_t>(slices.size()), kStatsSliceCapacity - callStatsBase)
            : 0u;
    if (statsSlot.IsValid())
        m_StatsReadback->AddCopy(frame, {callStatsBase, callStatsRows, callCursorBase, neededCursors});

    // Per-camera-view crossfade state, resolved AFTER the elision early-out: an
    // elided call runs no dispatch, so taking a view's pending resets here would
    // drop them. One entry per slice, index-aligned with `slices`; a slice that
    // does not crossfade leaves it empty and binds the stand-in below.
    std::vector<LodFadeBinding>& sliceFade = lists.fade;
    sliceFade.clear();
    sliceFade.resize(slices.size());
    if (callCrossfadeActive)
    {
        for (size_t i = 0; i < slices.size(); ++i)
            if (sliceCrossfades(slices[i]))
                sliceFade[i] = EnsureLodFadeBuffer(slices[i].viewId, instanceCount);
    }
    const float frameTimeSeconds = m_FrameTimeSeconds;

    char passName[96];
    std::snprintf(passName, sizeof(passName), "GPUDrawStream.Scatter.%s",
                  passNameSuffix ? passNameSuffix : "");

    // Resolve each slice's dwell-band history buffer BEFORE the pass closure, so
    // the lazy create/grow and the pending-reset take stay on the CPU timeline
    // (the exec closure only fills and binds; an elided call never takes, so
    // its views' pending resets survive to the next dispatching call). A slice
    // gets real history only when it asked for a band, the env kill-switch is
    // off, and it is a CAMERA slice that actually auto-selects; everything else
    // binds the never-read stand-in so binding 10 is always valid. Bands are
    // zeroed in lockstep with the binding choice, so the shader can never read
    // the stand-in as if it were history.
    std::vector<PrevLodBinding>& slicePrevLod = lists.prevLod;
    slicePrevLod.clear();
    slicePrevLod.resize(slices.size());
    std::vector<float>& sliceBand = lists.band;
    sliceBand.assign(slices.size(), 0.0f);
    for (size_t s = 0; s < slices.size(); ++s)
    {
        const SliceRegistration& slice = slices[s];
        const bool wantsBand = m_LodHysteresisEnabled && slice.lod.lodHysteresisBand > 0.0f
                              && slice.table == SliceTable::Color
                              && slice.cascadeIndex == kCascadeIndexNone
                              && slice.lod.projection.ScaleY > 0.0f
                              && slice.lod.forceLod == GE_LOD_AUTO_SELECT;
        if (wantsBand)
        {
            PrevLodBinding binding = EnsurePrevLodBuffer(slice.viewId, instanceCount);
            if (binding.handle.IsValid())
            {
                slicePrevLod[s] = std::move(binding);
                sliceBand[s]    = slice.lod.lodHysteresisBand;
            }
        }
    }

    // Resolve each slice's rendered level and phase pair, on the same CPU
    // timeline and under the same camera-slice test as the dwell band — a
    // shadow bucket has no motion consumer and a slice that forces a level
    // selects nothing to record. The pair is INDEPENDENT of the band: it is
    // requested per view by a consumer that needs the previous rendered frame,
    // whether or not the project enabled hysteresis, and it leaves binding 10
    // untouched so a band-carrying view behaves exactly as it does today.
    // Views that stop asking release their pair here rather than holding it for
    // the process lifetime. Slices that get no pair bind the stand-in at both
    // 12 and 13 with the push-constant gate at 0, so the shader reads neither.
    const auto isCameraSlice = [](const SliceRegistration& slice)
    {
        return slice.table == SliceTable::Color && slice.cascadeIndex == kCascadeIndexNone
               && slice.lod.projection.ScaleY > 0.0f && slice.lod.forceLod == GE_LOD_AUTO_SELECT;
    };
    std::vector<RenderedHistoryBinding>& sliceRenderedHistory = lists.renderedHistory;
    sliceRenderedHistory.clear();
    sliceRenderedHistory.resize(slices.size());
    for (size_t s = 0; s < slices.size(); ++s)
    {
        const SliceRegistration& slice = slices[s];
        if (!isCameraSlice(slice) || !slice.lod.renderedLevelHistoryRequested)
            continue;
        RenderedHistoryBinding binding =
            EnsureRenderedHistoryBuffers(slice.viewId, instanceCount);
        if (binding.previous.IsValid() && binding.current.IsValid())
            sliceRenderedHistory[s] = std::move(binding);
    }
    // The request travels per slice and a view's culling phases register
    // several, so a view keeps its pair while any camera slice of this frame
    // asks for it: a pair assigned this frame — by this call or an earlier one —
    // is in use, and only a pair no slice of the frame has claimed is retired.
    // Releasing on the first non-asking slice would retire a pair a sibling
    // slice had just bound, or recreate it every frame.
    for (const SliceRegistration& slice : slices)
    {
        if (!isCameraSlice(slice) || slice.lod.renderedLevelHistoryRequested)
            continue;
        const RenderedHistoryView* history = m_RenderedHistory.Find(slice.viewId);
        if (history && history->assignedStamp != m_ArenaFrameStamp)
            ReleaseRenderedHistory(slice.viewId);
    }

    // The level records go to the ring after the bands resolve: a slice that binds the binding-10
    // stand-in must read a band of 0.
    const std::span<std::byte> sliceLevelBlock = scratch.AllocateArray<std::byte>(sliceLevelBytes);
    WriteSliceLevelRecords(slices, sliceBand, sliceLevelStride, sliceLevelBlock);
    const uint32_t sliceLevelOffset =
        UploadToTableRing(mapped, align, sliceLevelBlock.data(), sliceLevelBlock.size());
    m_Device->UnmapBuffer(m_TableRing);

    frame.AddPass(
        passName, rgPassPhase,
        [&](RenderGraph::RGPassBuilder& p)
        {
            // Same two-mechanism contract as the per-bucket pass: RAW edges
            // via visibility + the ordering sentinel; memory visibility for
            // the graph-undeclared shared buffers via the end-of-exec
            // stream-ready barrier. The CopyDst write covers the fills.
            p.Read(visibility);
            p.Read(instanceReadRG);
            if (farSpheres.IsValid())
                p.Read(farSpheres);
            p.Read(meshes);
            p.Write(ordering);
            p.Write(ordering, RenderGraph::RGBufferWrite::CopyDst);
        },
        [&slices = lists.slices, listsStamp, arenaStamp = &m_ArenaFrameStamp, lateLatch = &m_LateScatterLatched, pipeline = m_ScatterPipeline, records = m_SharedRecords,
         cursors = m_SharedCursors, indirection = m_SharedIndirection, statsBuf = m_SharedStats,
         statsSlot, statsRowBytes = StatsRowBytes(), statsRegionBytes = StatsRegionBytes(),
         callStatsRows, tableRing = m_TableRing, colorTableOffset,
         colorTableBytes, colorBatchCount,
         shadowTableOffset, shadowTableBytes, shadowBatchCount, callRecordBase, callCursorBase,
         callStatsBase, snapshotRecords, cursorHalfStride, headDrawBlockOffset,
         tailStagingBlockOffset, tailDrawBlockOffset, &sliceTailIndex = lists.tailIndex,
         &sliceClassIndex = lists.classIndex, classLayout, &sliceCursorOffset = lists.cursorOffset,
         instanceCount, meshTableCount, neededRecords,
         neededCursors, classBindOffset, classBindBytes, colorMergeActive,
         groupBindOffset, groupBindBytes, groupActive,
         compactPipeline = m_GroupCompactPipeline, colorRowRunOffset, shadowRowRunOffset,
         scatterSetDesc = &m_ScatterSetDesc, compactSetDesc = &m_GroupCompactSetDesc,
         &sliceFade = lists.fade, frameTimeSeconds,
         visibility, instanceReadRG, farSpheres, instanceStride = (useCompact ? kScatterHotStride : sizeof(GPUInstance)),
         &slicePrevLod = lists.prevLod, sliceLevelOffset, sliceLevelStride,
         &sliceRenderedHistory = lists.renderedHistory,
         historyStandIn = m_HistoryStandIn,
         meshes](RenderGraph::RGContext& ctx)
        {
            // The next BeginArenaFrame gives the captured lists to other calls, so a later pass refuses to dispatch.
            if (*arenaStamp != listsStamp)
            {
                if (!lateLatch->exchange(true, std::memory_order_relaxed))
                {
                    Logger::Log::Error("[GPUDrawStream] scatter pass ran after the next BeginArenaFrame; it runs no dispatch "
                                       "(execute each frame's graph before the next BeginArenaFrame)");
                }
                // This call's draws and stats reading still read its ranges: zero them, so the call draws nothing.
                // The pass's one stream-ready barrier, after the dispatch path, covers these fills.
                ctx.Cmd->FillBuffer(cursors, static_cast<size_t>(callCursorBase) * sizeof(uint32_t),
                                    static_cast<size_t>(neededCursors) * sizeof(uint32_t), 0u);
                if (!ctx.GetDevice()->GetCapabilities().supportsDrawIndirectCountNative)
                {
                    ctx.Cmd->FillBuffer(records, static_cast<size_t>(callRecordBase) * kDrawCommandStride,
                                        static_cast<size_t>(neededRecords) * kDrawCommandStride, 0u);
                }
                if (statsSlot.IsValid())
                {
                    ctx.Cmd->FillBuffer(statsSlot,
                                        statsRegionBytes + static_cast<size_t>(callCursorBase) * sizeof(uint32_t),
                                        static_cast<size_t>(neededCursors) * sizeof(uint32_t), 0u);
                    if (callStatsRows != 0u)
                    {
                        ctx.Cmd->FillBuffer(statsSlot, static_cast<size_t>(callStatsBase) * statsRowBytes,
                                            static_cast<size_t>(callStatsRows) * statsRowBytes, 0u);
                    }
                }
            }
            else
            {
                lateLatch->store(false, std::memory_order_relaxed);
                IDevice* device = ctx.GetDevice();
                BufferHandle visBuf  = ctx.GetBuffer(visibility);
                BufferHandle instBuf = ctx.GetBuffer(instanceReadRG);
                // No far sphere buffer: no row carries far terms, so binding 15 takes binding 1's buffer unread.
                BufferHandle farSphereBuf = farSpheres.IsValid() ? ctx.GetBuffer(farSpheres) : instBuf;
                BufferHandle meshBuf = ctx.GetBuffer(meshes);

                // Zero this call's cursor range; on count-emulating backends also
                // zero this call's record range (stale records replay as ghost
                // draws there — design §3.4). Stats rows are zeroed PER CALL over
                // this call's own row range (not once per app frame by the first
                // call): under idle elision the frame's first call may skip its
                // pass entirely, and a later dispatching call must not accumulate
                // onto rows a zero-fill never touched. Rows outside any call's
                // range go unread (the reduce walks this frame's bindings only).
                ctx.Cmd->FillBuffer(cursors,
                                    static_cast<size_t>(callCursorBase) * sizeof(uint32_t),
                                    static_cast<size_t>(neededCursors) * sizeof(uint32_t), 0u);
                if (callStatsRows != 0u)
                {
                    ctx.Cmd->FillBuffer(statsBuf, static_cast<size_t>(callStatsBase) * statsRowBytes,
                                        static_cast<size_t>(callStatsRows) * statsRowBytes, 0u);
                }
                if (!device->GetCapabilities().supportsDrawIndirectCountNative)
                {
                    ctx.Cmd->FillBuffer(records,
                                        static_cast<size_t>(callRecordBase) * kDrawCommandStride,
                                        static_cast<size_t>(neededRecords) * kDrawCommandStride, 0u);
                }
                // Crossfade state invalidation, inside the same transfer block the
                // barrier below covers: a fresh or grown per-view buffer fills
                // whole, an established one fills only the slots GPUScene recycled
                // since this view last ran. Both are empty in the steady state.
                //
                // Filled with the no-history sentinel, not zero. Zero is a REAL
                // state (settled, displaying LOD0), so a slot zeroed here whose
                // first pick was any other level read as a transition out of LOD0
                // and dissolved in from geometry it had never displayed — on its
                // first dispatch, as a tail pair with no head record. The sentinel
                // makes the first pick the settled state instead.
                for (const LodFadeBinding& fade : sliceFade)
                {
                    if (!fade.handle.IsValid())
                        continue;
                    if (fade.clearAll)
                    {
                        ctx.Cmd->FillBuffer(fade.handle, 0, fade.bytes, kLodNoHistory);
                        continue;
                    }
                    for (const auto& [startElement, countElements] : fade.resetRuns)
                    {
                        const size_t offset =
                            static_cast<size_t>(startElement) * kLodFadeStateBytes;
                        if (offset >= fade.bytes)
                            continue; // trimmed past the buffer; the next grow re-zeroes it
                        const size_t bytes =
                            std::min(static_cast<size_t>(countElements) * kLodFadeStateBytes,
                                     fade.bytes - offset);
                        ctx.Cmd->FillBuffer(fade.handle, offset, bytes, kLodNoHistory);
                    }
                }
                // Dwell-band history invalidation, same contract as the crossfade
                // loop above but refilled with the no-history sentinel: a fresh or
                // grown per-view buffer fills whole (every slot takes the stateless
                // pick for one frame), an established one refills only the slots
                // GPUScene recycled since this view last ran. The dwell rule is
                // idempotent, so without the refill a recycled slot's new tenant
                // holds the prior tenant's level for as long as the camera is
                // still. Declared here so the Transfer->Compute barrier below
                // covers it.
                for (const PrevLodBinding& prev : slicePrevLod)
                {
                    if (!prev.handle.IsValid())
                        continue;
                    if (prev.clearAll)
                    {
                        ctx.Cmd->FillBuffer(prev.handle, 0, prev.bytes, kLodNoHistory);
                        continue;
                    }
                    for (const auto& [startElement, countElements] : prev.resetRuns)
                    {
                        const size_t offset = static_cast<size_t>(startElement) * sizeof(uint32_t);
                        if (offset >= prev.bytes)
                            continue; // trimmed past the buffer; the next grow refills it
                        const size_t bytes =
                            std::min(static_cast<size_t>(countElements) * sizeof(uint32_t),
                                     prev.bytes - offset);
                        ctx.Cmd->FillBuffer(prev.handle, offset, bytes, kLodNoHistory);
                    }
                }
                // Rendered level and phase history. The CURRENT buffer is cleared
                // whole once per frame, so an instance that claims no record this
                // frame (culled, table-missed, or in a view that did not dispatch)
                // leaves the no-history value and reads as discontinuous when it
                // reappears — frame eligibility, decided by absence rather than by
                // a second signal. The PREVIOUS buffer is refilled where a slot's
                // tenant or payload changed since this view last ran, which is how
                // the processor-side continuity stamp reaches the device. Both are
                // declared here so the Transfer->Compute barrier below covers them,
                // and the flags are false on every call after the frame's first.
                for (const RenderedHistoryBinding& history : sliceRenderedHistory)
                {
                    if (!history.current.IsValid())
                        continue;
                    if (history.clearCurrent)
                        ctx.Cmd->FillBuffer(history.current, 0, history.bytes, kLodNoHistory);
                    if (history.clearPreviousAll)
                    {
                        ctx.Cmd->FillBuffer(history.previous, 0, history.bytes, kLodNoHistory);
                        continue;
                    }
                    for (const auto& [startElement, countElements] : history.previousResetRuns)
                    {
                        const size_t offset = static_cast<size_t>(startElement) * sizeof(uint32_t);
                        if (offset >= history.bytes)
                            continue; // trimmed past the buffer; the next grow refills it
                        const size_t bytes =
                            std::min(static_cast<size_t>(countElements) * sizeof(uint32_t),
                                     history.bytes - offset);
                        ctx.Cmd->FillBuffer(history.previous, offset, bytes, kLodNoHistory);
                    }
                }
                ctx.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(
                    static_cast<uint64_t>(PipelineStageMask::Transfer),
                    static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                    static_cast<uint64_t>(ResourceAccessMask::TransferWrite),
                    static_cast<uint64_t>(ResourceAccessMask::ShaderRead)
                        | static_cast<uint64_t>(ResourceAccessMask::ShaderWrite)));

                ctx.Cmd->SetPipeline(pipeline);

                const size_t visibilityReadBytes =
                    static_cast<size_t>(instanceCount) * sizeof(uint32_t);
                // 240 B full-fat GPUInstance, or the 40 B coalesced mirror (lever 1).
                const size_t instanceReadBytes =
                    static_cast<size_t>(instanceCount) * instanceStride;
                // A 20 B far sphere per row, or the stand-in at binding 1's range (at least as many bytes).
                const size_t farSphereReadBytes = farSpheres.IsValid()
                                                      ? static_cast<size_t>(instanceCount) * sizeof(GPUFarSphere)
                                                      : instanceReadBytes;
                const size_t meshReadBytes =
                    static_cast<size_t>(std::max(meshTableCount, 1u)) * sizeof(GPUMesh);

                const uint32_t groupCount = (instanceCount + 63u) / 64u;
                for (uint32_t s = 0; s < static_cast<uint32_t>(slices.size()); ++s)
                {
                    const SliceRegistration& slice = slices[s];
                    const bool sliceIsShadow = slice.table == SliceTable::Shadow;
                    // Shadow slices bind the shadow table + route on the depth
                    // class (classMode == Shadow); color/main-view + depth prepass
                    // bind the color table + route by materialIndex/colorClassId.
                    const uint32_t sliceTableOffset = sliceIsShadow ? shadowTableOffset : colorTableOffset;
                    const size_t   sliceTableBytes  = sliceIsShadow ? shadowTableBytes : colorTableBytes;
                    const uint32_t sliceBatchCount  = sliceIsShadow ? shadowBatchCount : colorBatchCount;
                    if (sliceBatchCount == 0u || sliceTableBytes == 0u)
                        continue; // shadow table absent (no eligible/dependent rows) — nothing to route

                    DescriptorSetHandle setHandle = device->CreateDescriptorSet(*scatterSetDesc);
                    if (!setHandle.IsValid())
                        continue;

                    // One write per layout binding, sent to the device as one batch.
                    std::array<DescriptorWrite, kScatterBindingCount> writes{};
                    writes[0] = StorageBufferWrite(0, visBuf, slice.visibilityOffsetBytes, visibilityReadBytes);
                    writes[1] = StorageBufferWrite(1, instBuf, 0, instanceReadBytes);
                    writes[2] = StorageBufferWrite(2, meshBuf, 0, meshReadBytes);
                    writes[3] = StorageBufferWrite(3, tableRing, sliceTableOffset, sliceTableBytes);
                    writes[4] = StorageBufferWrite(4, records, 0,
                                                   static_cast<size_t>(callRecordBase + neededRecords)
                                                       * kDrawCommandStride);
                    writes[5] = StorageBufferWrite(5, cursors, 0,
                                                   static_cast<size_t>(callCursorBase + neededCursors)
                                                       * sizeof(uint32_t));
                    writes[6] = StorageBufferWrite(6, indirection, 0,
                                                   static_cast<size_t>(callRecordBase + neededRecords)
                                                       * sizeof(uint32_t));
                    writes[7] = StorageBufferWrite(
                        7, statsBuf, 0, statsRegionBytes);
                    // materialColorClass (P2). Bound on every dispatch so the 9th
                    // layout binding is always valid; only color slices with merge
                    // active actually read it (classMode == Color).
                    writes[8] = StorageBufferWrite(8, tableRing, classBindOffset, classBindBytes);
                    // meshPoolGroup (draw consolidation). Bound on every dispatch so
                    // the 10th layout binding is always valid; read only when
                    // meshGroupMode != 0.
                    writes[9] = StorageBufferWrite(9, tableRing, groupBindOffset, groupBindBytes);
                    // prevLod (dwell band). Either this view's persistent history or
                    // the never-read stand-in; the slice's level record carries band 0
                    // in the latter case, which is what stops the shader touching it.
                    const PrevLodBinding& prevBind = slicePrevLod[s];
                    if (prevBind.handle.IsValid())
                        writes[10] = StorageBufferWrite(10, prevBind.handle, 0,
                                                        static_cast<size_t>(instanceCount) * sizeof(uint32_t));
                    else
                        writes[10] = StorageBufferWrite(10, historyStandIn, 0,
                                                        static_cast<size_t>(kPerInstanceHistoryMinBytes));
                    // lodFade (crossfade state). A crossfading slice binds its view's
                    // persistent buffer; every other slice binds the stand-in, which
                    // is legal precisely because ge_UpdateLodFade returns before its
                    // first read when crossfadeTailActive is 0.
                    const LodFadeBinding& fade = sliceFade[s];
                    if (fade.handle.IsValid())
                        writes[11] = StorageBufferWrite(11, fade.handle, 0, fade.bytes);
                    else
                        writes[11] = StorageBufferWrite(11, tableRing, colorTableOffset, colorTableBytes);
                    // prevRendered / currentRendered. Either this view's rotated
                    // pair or the never-read stand-in at both; renderedHistoryEnabled
                    // below moves in lockstep with the choice, so the shader can
                    // never read or write the stand-in.
                    const RenderedHistoryBinding& history = sliceRenderedHistory[s];
                    const bool historyBound =
                        history.previous.IsValid() && history.current.IsValid();
                    if (historyBound)
                    {
                        writes[12] = StorageBufferWrite(12, history.previous, 0, history.bytes);
                        writes[13] = StorageBufferWrite(13, history.current, 0, history.bytes);
                    }
                    else
                    {
                        writes[12] = StorageBufferWrite(12, historyStandIn, 0,
                                                        static_cast<size_t>(kPerInstanceHistoryMinBytes));
                        writes[13] = StorageBufferWrite(13, historyStandIn, 0,
                                                        static_cast<size_t>(kPerInstanceHistoryMinBytes));
                    }
                    writes[kSliceLevelBinding] =
                        StorageBufferWrite(kSliceLevelBinding, tableRing, sliceLevelOffset + s * sliceLevelStride,
                                           sizeof(ScatterSliceLevel));
                    writes[kFarSphereBinding] =
                        StorageBufferWrite(kFarSphereBinding, farSphereBuf, 0, farSphereReadBytes);
                    device->WriteDescriptorSet(setHandle, writes);

                    ScatterPushConstants pc{};
                    pc.instanceCount   = instanceCount; // call-captured
                    pc.batchCount      = sliceBatchCount;                 // this slice's table row count
                    pc.cursorBase      = callCursorBase + sliceCursorOffset[s];
                    pc.recordBase      = callRecordBase + s * snapshotRecords;
                    pc.disableVisCheck = slice.disableVisibilityCheck ? 1u : 0u;
                    pc.viewWorldKey    = slice.viewWorldKey;
                    pc.cameraPosX      = slice.lod.cameraPos.x;
                    pc.cameraPosY      = slice.lod.cameraPos.y;
                    pc.cameraPosZ      = slice.lod.cameraPos.z;
                    // Shadow slices always route on the R1.5 depth class; color /
                    // depth-prepass slices route on the color class only when the
                    // merge is active (otherwise raw materialIndex, today's path).
                    pc.classMode = sliceIsShadow ? kClassModeShadow
                                                 : (colorMergeActive ? kClassModeColor : kClassModeOff);
                    // Per-slice stats row (clamped to the scratch row on overflow —
                    // matches the no-binding path in the range-publish loop above).
                    pc.statsBase = std::min(callStatsBase + s, kStatsSliceCapacity - 1u);
                    // Draw consolidation: every slice of a call routes its mesh axis
                    // the same way its tables were built — grouped or per-mesh.
                    pc.meshGroupMode = groupActive ? 1u : 0u;
                    // Crossfade: the tail is armed ONLY where a real per-view state
                    // buffer is bound, so the shader can never read the stand-in at
                    // binding 11 nor claim a tail slot the arena did not reserve.
                    pc.nowSeconds = frameTimeSeconds;
                    if (fade.handle.IsValid() && sliceTailIndex[s] != kNoTailBlock)
                    {
                        pc.invFadeDuration      = 1.0f / slice.lod.crossfadeDuration;
                        pc.crossfadeTailActive  = 1u;
                        pc.tailCursorBase       = pc.cursorBase + cursorHalfStride;
                        pc.tailRecordBase =
                            callRecordBase
                            + (tailStagingBlockOffset + sliceTailIndex[s]) * snapshotRecords;
                    }
                    pc.renderedHistoryEnabled = historyBound ? 1u : 0u;
                    pc.originSectorX = slice.lod.originSector.x;
                    pc.originSectorY = slice.lod.originSector.y;
                    pc.originSectorZ = slice.lod.originSector.z;
                    if (const uint32_t classIndex = sliceClassIndex[s]; classIndex != kNoCasterClassBlock)
                    {
                        pc.staticCursorBase  = classLayout.CursorBase(pc.cursorBase, kStaticCasterClass);
                        pc.staticRecordBase  = classLayout.StagingRecordBase(classIndex, kStaticCasterClass);
                        pc.dynamicCursorBase = classLayout.CursorBase(pc.cursorBase, kDynamicCasterClass);
                        pc.dynamicRecordBase = classLayout.StagingRecordBase(classIndex, kDynamicCasterClass);
                    }
                    ctx.Cmd->SetPushConstants(pc);

                    ctx.Cmd->BindDescriptorSet(0, setHandle, pipeline);
                    ctx.Cmd->Dispatch(groupCount, 1, 1);
                }

                // This frame's current rendered-history buffer is now a faithful
                // record of what this view rendered: the fill above cleared it and
                // the dispatches above wrote the instances that claimed a record —
                // none, if this call routed no slice, which is itself the truth that
                // nothing rendered. It may therefore become the next frame's
                // previous. The flag is set HERE and nowhere else because this
                // closure runs only from RGFrame::Execute: a frame that was declared
                // and then abandoned, or whose pass the graph culled, never reaches
                // it, and the next frame re-clears the same buffer and keeps the
                // last recorded frame as previous.
                for (const RenderedHistoryBinding& history : sliceRenderedHistory)
                    if (history.recorded)
                        history.recorded->store(true, std::memory_order_release);

                // Mesh-coherent group compaction (draw consolidation): pack each
                // slice's live records from its staging block into its draw block,
                // mesh-major per (class, group, parity) run, and write per-run
                // counts. One barrier makes every slice's scatter output (records,
                // cursors) visible; the stream-ready barrier at the end covers the
                // compact writes for the indirect/vertex consumers.
                if (groupActive && compactPipeline.IsValid())
                {
                    ctx.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(
                        static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                        static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                        static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                        static_cast<uint64_t>(ResourceAccessMask::ShaderRead)
                            | static_cast<uint64_t>(ResourceAccessMask::ShaderWrite)));

                    ctx.Cmd->SetPipeline(compactPipeline);
                    const uint32_t compactGroups = (snapshotRecords + 63u) / 64u;
                    const uint32_t sliceCount    = static_cast<uint32_t>(slices.size());
                    for (uint32_t s = 0; s < sliceCount; ++s)
                    {
                        const bool sliceIsShadow =
                            slices[s].table == SliceTable::Shadow;
                        const uint32_t sliceTableOffset =
                            sliceIsShadow ? shadowTableOffset : colorTableOffset;
                        const size_t   sliceTableBytes =
                            sliceIsShadow ? shadowTableBytes : colorTableBytes;
                        const uint32_t sliceRowCount =
                            sliceIsShadow ? shadowBatchCount : colorBatchCount;
                        const uint32_t sliceRowRunOffset =
                            sliceIsShadow ? shadowRowRunOffset : colorRowRunOffset;
                        if (sliceRowCount == 0u || sliceTableBytes == 0u)
                            continue; // matches the skipped scatter dispatch above

                        // ONE descriptor set per slice: every binding below is
                        // region-invariant (head and tail differ only in push
                        // constants), and a set-creation failure must skip the
                        // WHOLE slice — compacting the tail without the head would
                        // draw only the fading pairs of an otherwise-empty slice.
                        DescriptorSetHandle setHandle = device->CreateDescriptorSet(*compactSetDesc);
                        if (!setHandle.IsValid())
                            continue;

                        const std::array<DescriptorWrite, kGroupCompactBindingCount> writes{
                            StorageBufferWrite(0, tableRing, sliceTableOffset, sliceTableBytes),
                            StorageBufferWrite(1, tableRing, sliceRowRunOffset,
                                               static_cast<size_t>(sliceRowCount) * 2u * sizeof(uint32_t)),
                            StorageBufferWrite(2, cursors, 0,
                                               static_cast<size_t>(callCursorBase + neededCursors) * sizeof(uint32_t)),
                            StorageBufferWrite(3, records, 0,
                                               static_cast<size_t>(callRecordBase + neededRecords) * kDrawCommandStride),
                            StorageBufferWrite(4, indirection, 0,
                                               static_cast<size_t>(callRecordBase + neededRecords) * sizeof(uint32_t)),
                        };
                        device->WriteDescriptorSet(setHandle, writes);

                        // The crossfade tail block has the same row layout as the
                        // head (same table, same recordOffsets, same runs), so it
                        // compacts with the SAME shader — one more dispatch aimed at
                        // the tail cursors, tail staging and tail draw block. Its
                        // records are claimed in pairs, which is the one thing the
                        // shader has to be told (pairedRecords).
                        const bool sliceHasTail = sliceTailIndex[s] != kNoTailBlock;
                        const uint32_t regionCount = sliceHasTail ? 2u : 1u;
                        for (uint32_t region = 0; region < regionCount; ++region)
                        {
                            const bool isTail = region != 0u;
                            // Head blocks index by slice, tail blocks by the dense
                            // tail index — the same addressing the claim reserved.
                            const uint32_t blockIndex = isTail ? sliceTailIndex[s] : s;

                            const uint32_t sliceCursorBase = callCursorBase + sliceCursorOffset[s];
                            GroupCompactPushConstants cpc{};
                            cpc.recordCount = snapshotRecords;
                            cpc.rowCount    = sliceRowCount;
                            cpc.cursorBase  = isTail ? sliceCursorBase + cursorHalfStride
                                                     : sliceCursorBase;
                            cpc.countBase   = cpc.cursorBase + sliceRowCount;
                            cpc.srcRecordBase =
                                callRecordBase
                                + ((isTail ? tailStagingBlockOffset : 0u) + blockIndex)
                                      * snapshotRecords;
                            cpc.dstRecordBase =
                                callRecordBase
                                + ((isTail ? tailDrawBlockOffset : headDrawBlockOffset) + blockIndex)
                                      * snapshotRecords;
                            cpc.pairedRecords = isTail ? 1u : 0u;
                            ctx.Cmd->SetPushConstants(cpc);

                            ctx.Cmd->BindDescriptorSet(0, setHandle, compactPipeline);
                            ctx.Cmd->Dispatch(compactGroups, 1, 1);
                        }
                        // The class blocks have the head's row layout too: one dispatch per class block.
                        if (const uint32_t classIndex = sliceClassIndex[s]; classIndex != kNoCasterClassBlock)
                        {
                            const uint32_t sliceCursorBase = callCursorBase + sliceCursorOffset[s];
                            for (const uint32_t casterClass : {kStaticCasterClass, kDynamicCasterClass})
                            {
                                GroupCompactPushConstants cpc{};
                                cpc.recordCount   = snapshotRecords;
                                cpc.rowCount      = sliceRowCount;
                                cpc.cursorBase    = classLayout.CursorBase(sliceCursorBase, casterClass);
                                cpc.countBase     = cpc.cursorBase + sliceRowCount;
                                cpc.srcRecordBase = classLayout.StagingRecordBase(classIndex, casterClass);
                                cpc.dstRecordBase = classLayout.DrawRecordBase(classIndex, casterClass);
                                cpc.pairedRecords = 0u;
                                ctx.Cmd->SetPushConstants(cpc);
                                ctx.Cmd->BindDescriptorSet(0, setHandle, compactPipeline);
                                ctx.Cmd->Dispatch(compactGroups, 1, 1);
                            }
                        }
                    }
                }

                // Copy this call's written cursor range and stats rows into the
                // frame's readback slot, at their arena offsets, so a later
                // BeginArenaFrame sums per-slice passed-casters WITHOUT a GPU atomic
                // (the cursors ARE the DrawIndexedIndirectCount counts — methodology
                // F1). The cursor writes are compute; make them visible to the
                // transfer copy. Scatter-pass timing is excluded from every arc
                // gate, so this extra barrier + copy never perturbs a gated number;
                // the copy only reads cursors, so consumers' indirect reads are
                // unaffected.
                if (statsSlot.IsValid())
                {
                    ctx.Cmd->Barrier(ResourceBarrier::CreateMemoryBarrier(
                        static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                        static_cast<uint64_t>(PipelineStageMask::Transfer),
                        static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                        static_cast<uint64_t>(ResourceAccessMask::TransferRead)));
                    ctx.Cmd->CopyBuffer(cursors, statsSlot,
                                        static_cast<size_t>(neededCursors) * sizeof(uint32_t),
                                        static_cast<size_t>(callCursorBase) * sizeof(uint32_t),
                                        statsRegionBytes + static_cast<size_t>(callCursorBase) * sizeof(uint32_t));
                    if (callStatsRows != 0u)
                    {
                        ctx.Cmd->CopyBuffer(statsBuf, statsSlot,
                                            static_cast<size_t>(callStatsRows) * statsRowBytes,
                                            static_cast<size_t>(callStatsBase) * statsRowBytes,
                                            static_cast<size_t>(callStatsBase) * statsRowBytes);
                    }
                }
            }

            ctx.Cmd->Barrier(CreateStreamReadyBarrier());
        });

    return ordering;
}

} // namespace Rendering
} // namespace GameEngine
