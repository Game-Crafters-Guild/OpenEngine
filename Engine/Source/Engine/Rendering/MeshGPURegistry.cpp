// MeshGPURegistry implementation: upload, dedup, and lifetime management
// for GPU-resident mesh buffers keyed by (asset GUID, submesh index).

#include "Engine/Rendering/MeshGPURegistry.h"
#include "Assets/AssetDbProfiler.h"
#include "Assets/ModelAsset.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/MeshLODGenerator.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/MeshPoolGrowth.h"
#include "Engine/Rendering/ModelMaterialBridge.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/MatrixOps.h"
#include "Logger/Logger.h"
#include "Memory/ScratchScope.h"
#include "Rendering/Core/CommandList.h" // IndexType
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <span>

namespace
{

constexpr uint32_t kWideVertexBytes = 96u; // 48 MiB at the first pool's vertex count

// Per-stream alignment MUST equal that stream's stride. The draw call
// binds a single vertexOffset (resp. firstIndex) that is applied across
// every bound VB (resp. the IB). For mesh B's offset to be consistent
// across all streams -- e.g. coreOffset/32 == jointsOffset/8 ==
// firstIndex/2 -- each allocator must produce offsets that are exact
// multiples of *its* stride. Using a uniform 16-byte alignment for an
// 8-byte-stride stream injects 8-byte padding between meshes, which
// reads as a phantom vertex slot on the draw and corrupts skinning
// (and similar for IBs).

// kMaxFramesInFlight is mirrored from IDevice::kMaxSupportedFramesInFlight.
// MeshGPURegistry does not depend on the device's exact value at compile
// time; using a small constant here is safe because the value is used
// only as a lower bound on the deferred-free retire-after delta. Higher
// is always safe.
constexpr uint64_t kRetireDelay = 4ull;

// Ranges a stream pool's allocator tracks, free and live, before its first
// growth; it grows geometrically at allocation from there.
constexpr uint32_t kPoolInitialRanges = 8u;

// WebGPU Queue.WriteBuffer requires the destination offset AND the byte size to
// be multiples of 4 (Vulkan is looser). Index pools stride at 2 bytes (Uint16),
// which yields 2-aligned offsets and, for an odd index count, a 2-mod-4 size.
// 4 is a multiple of both index strides (2 and 4), so firstIndex = offset /
// indexStride stays an exact integer; the alignment only pads by <= 2 bytes.
constexpr uint32_t kIndexUploadAlignmentBytes = 4u;

constexpr std::array<GameEngine::Rendering::VertexAttributeFlags, 6> kExtraUvFlags = {
    GameEngine::Rendering::VertexAttributeFlags::HasUV2,
    GameEngine::Rendering::VertexAttributeFlags::HasUV3,
    GameEngine::Rendering::VertexAttributeFlags::HasUV4,
    GameEngine::Rendering::VertexAttributeFlags::HasUV5,
    GameEngine::Rendering::VertexAttributeFlags::HasUV6,
    GameEngine::Rendering::VertexAttributeFlags::HasUV7,
};

constexpr std::array<const char*, 6> kExtraUvDebugNames = {
    "MeshGPU.Bucket.UV2VB",
    "MeshGPU.Bucket.UV3VB",
    "MeshGPU.Bucket.UV4VB",
    "MeshGPU.Bucket.UV5VB",
    "MeshGPU.Bucket.UV6VB",
    "MeshGPU.Bucket.UV7VB",
};

// The vertex streams one upload can write: core, tangent, colour, UV1, joints,
// weights, joints1, weights1 and the extra UVs.
constexpr size_t kMaxVertexStreams = 8u + kExtraUvFlags.size();

// A run of vertices an upload writes in order, with their RGBA colours when the mesh uploads colour.
struct UploadVertexBlock
{
    std::span<const GameEngine::Vertex> Vertices;
    std::span<const float> Colours;
};

// One optional stream of a chain in upload order: LOD0's array, then the array of each own-vertex level, so that
// every stream holds one vertexOffset. LOD0 alone uploads its array as it is.
template <class T>
std::span<const T> ChainStream(const GameEngine::Vector<T>& level0,
                               std::span<const GameEngine::MeshLevelStreams* const> levels,
                               const GameEngine::Vector<T>& (*streamOf)(const GameEngine::MeshLevelStreams&, size_t),
                               size_t uvIndex, GameEngine::Memory::ScratchScope& scratch)
{
    if (levels.empty())
        return level0;
    size_t count = level0.size();
    for (const GameEngine::MeshLevelStreams* level : levels)
        count += streamOf(*level, uvIndex).size();
    const std::span<T> chain = scratch.AllocateArrayForOverwrite<T>(count);
    auto next = std::copy(level0.begin(), level0.end(), chain.begin());
    for (const GameEngine::MeshLevelStreams* level : levels)
    {
        const GameEngine::Vector<T>& stream = streamOf(*level, uvIndex);
        next = std::copy(stream.begin(), stream.end(), next);
    }
    return chain;
}

const GameEngine::Vector<GameEngine::uint16>& LevelJoints0(const GameEngine::MeshLevelStreams& level, size_t)
{
    return level.Joints0;
}

const GameEngine::Vector<float>& LevelWeights0(const GameEngine::MeshLevelStreams& level, size_t)
{
    return level.Weights0;
}

const GameEngine::Vector<GameEngine::uint16>& LevelJoints1(const GameEngine::MeshLevelStreams& level, size_t)
{
    return level.Joints1;
}

const GameEngine::Vector<float>& LevelWeights1(const GameEngine::MeshLevelStreams& level, size_t)
{
    return level.Weights1;
}

const GameEngine::Vector<float>& LevelTexCoords1(const GameEngine::MeshLevelStreams& level, size_t)
{
    return level.TexCoords1;
}

const GameEngine::Vector<float>& LevelExtraTexCoords(const GameEngine::MeshLevelStreams& level, size_t uvIndex)
{
    return level.ExtraTexCoords[uvIndex];
}

GameEngine::Rendering::PrimitiveTopology ToRenderingTopology(GameEngine::MeshPrimitiveTopology topology)
{
    using GameEngine::MeshPrimitiveTopology;
    switch (topology)
    {
    case MeshPrimitiveTopology::Points: return GameEngine::Rendering::PrimitiveTopology::PointList;
    case MeshPrimitiveTopology::Lines:  return GameEngine::Rendering::PrimitiveTopology::LineList;
    case MeshPrimitiveTopology::Triangles:
    default:                            return GameEngine::Rendering::PrimitiveTopology::TriangleList;
    }
}

uint64_t AlignUp(uint64_t value, uint64_t alignment)
{
    if (alignment <= 1)
        return value;
    return ((value + alignment - 1u) / alignment) * alignment;
}

// A range of `bytes` in `pool`, its size rounded up to the pool's alignment so
// every offset in the pool stays a multiple of it. Invalid when the pool is full
// (IsMeshPoolFull) or has no room.
GameEngine::Memory::RangeAllocator::Allocation AllocateInPool(GameEngine::Rendering::MeshGPUStreamPool& pool,
                                                              uint64_t bytes)
{
    if (GameEngine::Rendering::IsMeshPoolFull(pool.capacityBytes, pool.allocator->Used()))
        return {};
    return pool.allocator->Allocate(AlignUp(bytes, pool.alignmentBytes));
}

// The capacity of the pool that a stream adds for an upload that none of its pools has room for. sizes is in bytes.
uint64_t NextPoolCapacity(const std::vector<GameEngine::Rendering::MeshGPUStreamPool>& pools,
                          GameEngine::Rendering::MeshPoolSizes sizes,
                          uint64_t requestedBytes,
                          uint64_t alignmentBytes)
{
    const uint64_t lastCapacity = pools.empty() ? 0u : pools.back().capacityBytes;
    return GameEngine::Rendering::NextMeshPoolSize(sizes, lastCapacity, AlignUp(requestedBytes, alignmentBytes));
}

void ReclaimPools(std::vector<GameEngine::Rendering::MeshGPUStreamPool>& pools, uint64_t frameIndex)
{
    for (auto& pool : pools)
        pool.allocator->ReclaimThrough(frameIndex);
}

void DestroyPools(GameEngine::Rendering::IDevice* device,
                  std::vector<GameEngine::Rendering::MeshGPUStreamPool>& pools)
{
    if (!device)
        return;
    for (auto& pool : pools)
    {
        if (pool.buffer.IsValid())
        {
            device->DestroyBuffer(pool.buffer);
            pool.buffer = {};
        }
    }
    pools.clear();
}

GameEngine::Rendering::MeshGPUStreamPool* GetPool(
    std::vector<GameEngine::Rendering::MeshGPUStreamPool>& pools,
    uint32_t index)
{
    if (index == GameEngine::Rendering::kInvalidMeshGPUPoolIndex ||
        index >= static_cast<uint32_t>(pools.size()))
    {
        return nullptr;
    }
    return &pools[index];
}

const GameEngine::Rendering::MeshGPUStreamPool* GetPool(
    const std::vector<GameEngine::Rendering::MeshGPUStreamPool>& pools,
    uint32_t index)
{
    if (index == GameEngine::Rendering::kInvalidMeshGPUPoolIndex ||
        index >= static_cast<uint32_t>(pools.size()))
    {
        return nullptr;
    }
    return &pools[index];
}

GameEngine::Rendering::BufferHandle GetPoolBuffer(
    const std::vector<GameEngine::Rendering::MeshGPUStreamPool>& pools,
    uint32_t index)
{
    if (const auto* pool = GetPool(pools, index))
        return pool->buffer;
    return {};
}

// Sets a flag for its lifetime and gives it back its prior value on every exit path.
class ScopedFlag
{
  public:
    explicit ScopedFlag(bool& flag) : m_Flag(flag), m_Prior(flag) { m_Flag = true; }
    ~ScopedFlag() { m_Flag = m_Prior; }

    ScopedFlag(const ScopedFlag&)            = delete;
    ScopedFlag& operator=(const ScopedFlag&) = delete;

  private:
    bool& m_Flag;
    bool  m_Prior;
};

} // namespace

namespace GameEngine
{
namespace Rendering
{

#if GE_DEBUG_INSTRUMENTATION
thread_local uint32_t MeshGPURegistry::s_LocalScopeDepth = 0;
#endif

MeshGPURegistry::TableScope::TableScope(const MeshGPURegistry& registry)
    : m_Registry(registry)
{
    m_Registry.m_TableMutex.lock();
#if GE_DEBUG_INSTRUMENTATION
    m_Registry.m_ScopesHeld.fetch_add(1u, std::memory_order_release);
    ++s_LocalScopeDepth;
#endif
}

MeshGPURegistry::TableScope::~TableScope()
{
#if GE_DEBUG_INSTRUMENTATION
    --s_LocalScopeDepth;
    m_Registry.m_ScopesHeld.fetch_sub(1u, std::memory_order_release);
#endif
    m_Registry.m_TableMutex.unlock();
}

#if GE_DEBUG_INSTRUMENTATION
void MeshGPURegistry::AssertNotRacingMutation() const
{
    assert((s_LocalScopeDepth > 0 || m_ScopesHeld.load(std::memory_order_acquire) == 0u) &&
           "MeshGPURegistry: lock-free lookup ran while another thread held the tables. "
           "A caller that reads the registry from inside an ECS wave must hold a "
           "MeshGPURegistry::TableScope across the lookup AND the use of what it returns.");
}
#endif

void MeshGPURegistry::Initialize(IDevice* device)
{
    assert(device && "MeshGPURegistry requires a valid IDevice");
    TableScope scope(*this);
    assert(m_Entries.Size() == 0 &&
           "MeshGPURegistry::Initialize(device) cannot upgrade a registry already populated in CPU-only mode");
    m_Device = device;
}

void MeshGPURegistry::Shutdown()
{
    TableScope scope(*this);

    // All entry-level GPU storage lives in the bucket pools (destroyed
    // below). Entries themselves carry only suballocation offsets +
    // metadata, no GPU handles of their own.
    m_KeyToHandle.clear();
    m_DerivedRows.clear();
    m_ModelHandles.clear();
    m_ModelMaterials.Clear();
    m_Entries.Clear();
    MarkRowsChanged();

    // Destroy all bucket pool VkBuffers.
    if (m_Device)
    {
        for (auto& [bkey, bucket] : m_Buckets)
        {
            DestroyPools(m_Device, bucket.corePools);
            DestroyPools(m_Device, bucket.tangentPools);
            DestroyPools(m_Device, bucket.colorPools);
            DestroyPools(m_Device, bucket.uv1Pools);
            DestroyPools(m_Device, bucket.jointsPools);
            DestroyPools(m_Device, bucket.weightsPools);
            DestroyPools(m_Device, bucket.joints1Pools);
            DestroyPools(m_Device, bucket.weights1Pools);
            for (auto& pools : bucket.extraUvPools)
                DestroyPools(m_Device, pools);
            DestroyPools(m_Device, bucket.ib16Pools);
            DestroyPools(m_Device, bucket.ib32Pools);
        }
    }
    m_Buckets.clear();
    m_SharedIndexRanges.Clear();

    m_CurrentFrameIndex = 0;
    m_Device   = nullptr;
    m_GPUScene = nullptr;
}

void MeshGPURegistry::BeginFrame(uint64_t frameIndex)
{
    TableScope scope(*this);

    // Monotonic guard: tolerate same-frame repeated calls but flag a
    // regression if a caller tries to rewind.
    assert(frameIndex >= m_CurrentFrameIndex && "MeshGPURegistry::BeginFrame went backwards");
    m_CurrentFrameIndex = frameIndex;

    // Owner of the per-frame residency counters' reset. The process totals and
    // the window-exhaustion count are deliberately not cleared — they are what
    // a single poll can be read against.
    m_RouteBRefusedNonResident.store(0u, std::memory_order_relaxed);
    m_RouteBRefusedBucketMissing.store(0u, std::memory_order_relaxed);

    for (auto& [bkey, bucket] : m_Buckets)
    {
        ReclaimPools(bucket.corePools, frameIndex);
        ReclaimPools(bucket.tangentPools, frameIndex);
        ReclaimPools(bucket.colorPools, frameIndex);
        ReclaimPools(bucket.uv1Pools, frameIndex);
        ReclaimPools(bucket.jointsPools, frameIndex);
        ReclaimPools(bucket.weightsPools, frameIndex);
        ReclaimPools(bucket.joints1Pools, frameIndex);
        ReclaimPools(bucket.weights1Pools, frameIndex);
        for (auto& pools : bucket.extraUvPools)
            ReclaimPools(pools, frameIndex);
        ReclaimPools(bucket.ib16Pools, frameIndex);
        ReclaimPools(bucket.ib32Pools, frameIndex);
    }
}

namespace
{
// The reach holds this many figure radii about the figure's bind centre. The view margin 1.5 of the camera's, the first
// cascade's, the light views' and the CPU stream's culls takes it to 1.35; the far cascades' 1.05 to about 0.95. The
// worst measured pose (a sword in one attack) is 1.33 radii out; every other part stays within 0.95.
constexpr float kPoseReachFigureRadii = 0.9f;

// The bind box of what can carry a skinned part: the bounds of every skinned mesh of the file (the data of each part's
// sphere) and the bind position of every joint.
// The joints give a part from its own file (a hair bound to a body's skeleton) the body's extent.
bool SkinnedFigureBox(const ModelAsset& asset, Mathematics::AABB& figure)
{
    figure = Mathematics::AABB::Empty();
    bool skinned = false;
    for (uint32_t i = 0; i < asset.GetMeshCount(); ++i)
    {
        const Mesh& mesh = asset.GetMesh(i);
        if (!mesh.IsSkinned())
            continue;
        skinned = true;
        figure.Expand(Mathematics::Vector3(mesh.MinBounds[0], mesh.MinBounds[1], mesh.MinBounds[2]));
        figure.Expand(Mathematics::Vector3(mesh.MaxBounds[0], mesh.MaxBounds[1], mesh.MaxBounds[2]));
    }
    const auto* skeleton = Engine::Renderer::SkeletonStore::Instance().Get(asset.GetSkeletonId());
    if (!skinned || !skeleton)
        return skinned;
    for (size_t bone = 0; bone < skeleton->BoneCount && (bone + 1) * 16 <= skeleton->InverseBind.size(); ++bone)
    {
        const Mathematics::Matrix4x4 bind =
            Mathematics::Inverse(Mathematics::Matrix4x4::FromColumnMajor(skeleton->InverseBind.data() + bone * 16));
        figure.Expand(bind.TransformPoint(Mathematics::Vector3(0.0f, 0.0f, 0.0f)));
    }
    return true;
}
} // namespace

std::vector<MeshGPUHandle> MeshGPURegistry::WritePoseReaches(const ModelAsset& asset,
                                                             std::span<const MeshGPUHandle> handles)
{
    Mathematics::BoundingBox figure;
    if (Mathematics::AABB box; SkinnedFigureBox(asset, box))
        figure = Mathematics::BoundingBox::FromMinMax(box.min, box.max);
    const uint32_t count = std::min<uint32_t>(asset.GetMeshCount(), static_cast<uint32_t>(handles.size()));
    std::vector<MeshGPUHandle> changed;
    for (uint32_t i = 0; i < count; ++i)
    {
        MeshGPUEntry* entry = m_Entries.Get(Handle(static_cast<Detail::HandleType>(handles[i])));
        if (!entry)
            continue;
        // A rigid part has no reach, also when a reload of its file took its weights away.
        float reach = 0.0f;
        if (asset.GetMesh(i).IsSkinned())
        {
            // The sphere about the part's bind centre that holds the figure's sphere, grown to the measured pose reach.
            const float offset = (figure.center - entry->bounds.center).Length();
            reach = std::max(0.0f, offset + kPoseReachFigureRadii * figure.Radius() - entry->bounds.Radius());
        }
        if (reach != entry->poseReach)
            changed.push_back(handles[i]);
        entry->poseReach = reach;
        entry->PoseReachWritten = true;
    }
    return changed;
}

std::vector<MeshGPUHandle> MeshGPURegistry::RegisterModelMeshes(
    const GUID& assetGuid,
    const ModelAsset& asset)
{
    TableScope scope(*this);

    using Clock = std::chrono::high_resolution_clock;
    const auto tStart = Clock::now();

    const uint32_t meshCount = asset.GetMeshCount();
    std::vector<MeshGPUHandle> handles;
    handles.reserve(meshCount);
    // The submeshes that this call uploads: no part can have drawn them.
    std::vector<MeshGPUHandle> uploaded;
    // True when a submesh registered before this call has no pose reach yet, such as one the blend shape pass
    // registered alone. False on a repeat call.
    bool reachOwed = false;
    for (uint32_t i = 0; i < meshCount; ++i)
    {
        // A submesh registered already, also one the blend shape pass registered alone, is left as it is: new content
        // reaches it through ReloadModelMeshes.
        const MeshGPUKey key{assetGuid, i};
        if (const auto registered = m_KeyToHandle.find(key); registered != m_KeyToHandle.end())
        {
            handles.push_back(registered->second);
            const MeshGPUEntry* entry = m_Entries.Get(Handle(static_cast<Detail::HandleType>(registered->second)));
            reachOwed |= entry && !entry->PoseReachWritten;
            continue;
        }
        handles.push_back(RegisterModelSubmesh(key, asset));
        uploaded.push_back(handles.back());
    }

    bool rowsOweReach = false;
    // The figure walks every bone, so a call that finds every reach written writes none.
    if (!uploaded.empty() || reachOwed)
    {
        // The row of a part that drew a submesh before this call holds the old reach: the change log names the mesh,
        // and the extraction writes the row again.
        for (const MeshGPUHandle mesh : WritePoseReaches(asset, handles))
        {
            if (std::find(uploaded.begin(), uploaded.end(), mesh) != uploaded.end())
                continue;
            NoteFollowChange(assetGuid, mesh);
            rowsOweReach = true;
        }
    }

    // RegisterModelSubmesh appends each new handle to the model's list, and the list is never reassigned here: a
    // handle listed for a submesh past the asset's count stays listed, so UnregisterModel frees it.
    m_ModelHandles.try_emplace(assetGuid);

    if (!uploaded.empty())
    {
        const double totalMs = std::chrono::duration<double, std::milli>(Clock::now() - tStart).count();
        uint32_t totalVerts = 0;
        for (uint32_t i = 0; i < meshCount; ++i)
            totalVerts += static_cast<uint32_t>(asset.GetMesh(i).Vertices.size());
        Logger::Log::Trace(
            "[ModelLoad]   MeshUpload: {} submeshes, {} verts: {:.1f}ms",
            meshCount, totalVerts, totalMs);
    }

    // Announced last, with no registry state touched afterward.
    if (rowsOweReach)
        NotifyUnregister(assetGuid);
    return handles;
}

std::shared_ptr<const ModelMaterialState> MeshGPURegistry::FindModelMaterials(const GUID& assetGuid) const
{
    TableScope scope(*this);
    const auto* state = m_ModelMaterials.Find(assetGuid);
    return state ? *state : nullptr;
}

void MeshGPURegistry::KeepModelMaterials(const GUID& assetGuid, std::shared_ptr<const ModelMaterialState> state)
{
    TableScope scope(*this);
    // A model unregistered since its registration keeps nothing: its next registration builds the state again.
    if (!state || !m_ModelHandles.contains(assetGuid))
        return;

    // The first write onto an entry is not a change: no part has drawn that entry's follow material yet. It moves the
    // content revision, so that a part which waits for a material is tried again.
    bool followChanged = false;
    for (uint32_t submesh = 0; submesh < state->FollowMaterials.size(); ++submesh)
    {
        const auto found = m_KeyToHandle.find(MeshGPUKey{assetGuid, submesh});
        if (found == m_KeyToHandle.end())
            continue;
        MeshGPUEntry* entry = m_Entries.Get(Handle(static_cast<Detail::HandleType>(found->second)));
        if (!entry)
            continue;
        const GUID& follow = state->FollowMaterials[submesh];
        if (entry->FollowMaterialKept && entry->FollowMaterial == follow)
            continue;
        if (entry->FollowMaterialKept)
        {
            followChanged = true;
            NoteFollowChange(assetGuid, found->second);
        }
        entry->FollowMaterial = follow;
        entry->FollowMaterialKept = true;
        ++m_ContentRevision;
    }
    m_ModelMaterials.InsertOrAssign(assetGuid, std::move(state));

    // Announced last, with no registry state touched afterward: a re-entrant subscriber may mutate the containers.
    if (followChanged)
        NotifyUnregister(assetGuid);
}

// Build the std430 GPUMesh SSBO row from an uploaded entry. lodIndexOffset[0]/
// lodIndexCount[0] mirror the legacy indexOffset/indexCount so non-LOD consumers
// keep working; draw_command_scatter.comp selects a LOD and emits that range.
// A derived row (`derived` set) carries its own sphere, far terms and far quad bit; the rest is its source's.
static GPUMesh BuildGpuMeshRow(const MeshGPUEntry& entry, LodSelectionMode lodMode,
                               const MeshGPURowOverride* derived = nullptr)
{
    static_assert(MeshGPUEntry::kMaxEntryLODs == kMaxMeshLODs,
                  "MeshGPUEntry LOD capacity must match GPUMesh LOD capacity");
    GPUMesh row{};
    row.vertexOffset   = entry.vertexOffset;
    // vertexCount isn't tracked on the entry today; consumers infer via indices.
    row.vertexCount    = 0;
    row.indexOffset    = entry.firstIndex;
    row.indexCount     = entry.indexCount;
    row.boundingCenter = Vector3(entry.bounds.center.x,
                                 entry.bounds.center.y,
                                 entry.bounds.center.z);
    row.boundingRadius = entry.bounds.Radius();
    row.lodCoverageScale = row.boundingRadius > 0.0f
        ? entry.lodReferenceRadius / row.boundingRadius : 1.0f;
    row.bucketKey      = static_cast<uint32_t>(entry.bucketKey);
    row.indexType      = entry.indexType;
    row.vertexFlags    = static_cast<uint32_t>(entry.vertexFlags);
    row.lodCount       = entry.lodCount;
    static_assert(sizeof(MeshGPURegistry::kDefaultLODThresholds) / sizeof(float) == MeshGPUEntry::kMaxEntryLODs,
                  "LOD threshold table must cover every GPUMesh LOD slot");
    for (uint32_t k = 0; k < MeshGPUEntry::kMaxEntryLODs; ++k)
    {
        const bool present = k < entry.lodCount;
        row.lodIndexOffset[k]  = present ? entry.lodFirstIndex[k]   : 0u;
        row.lodIndexCount[k]   = present ? entry.lodIndexCount[k]   : 0u;
        // Zero for every index-only chain (entry.lodVertexOffset stays 0), so
        // those rows are byte-identical to pre-C1 in the reserved-tail bytes
        // 152..184 (the zero-diff guarantee / ElvenRealm oracle). Non-zero for
        // own-vertex levels — authored or generated attribute-honest shells.
        row.lodVertexOffset[k] = present ? entry.lodVertexOffset[k] : 0u;
    }
    // Off outranks every mapping, artist-authored coverages included: selection
    // is off for the whole scene or it is not off at all. Otherwise authored
    // chains carry no meshopt error, so an artist-supplied coverage seeds the
    // switch points directly (Phase C2 direct-coverage path) and a no-coverage
    // authored chain reproduces the default table (explicit lodAuthored
    // provenance); every other mesh derives its switch points from the achieved
    // simplify errors under `lodMode` (MeshLODThresholds.h), falling back to the
    // global defaults for no-data / sloppy / coarsest / absent slots. Authored
    // rows keep lodFlags == 0 in every mode — byte-identical selection to the
    // pre-SSE path.
    uint32_t errorOnlyCount = entry.lodErrorOnlyCount;
    if (lodMode == LodSelectionMode::Off)
    {
        DeriveLODThresholdsOff(MeshGPUEntry::kMaxEntryLODs, row.lodThreshold);
    }
    else if (entry.lodCoverageCount > 0)
    {
        ApplyAuthoredLODCoverage(entry.lodCoverage, entry.lodCoverageCount,
                                 entry.lodCount, MeshGPUEntry::kMaxEntryLODs,
                                 row.lodThreshold);
    }
    else if (lodMode == LodSelectionMode::Coverage)
    {
        // Reference arm: the pre-SSE mapping, every slot in coverage space, so
        // lodFlags stays 0 and the scatter's convert-and-clamp step is inert.
        DeriveLODThresholdsCoverage(
            entry.lodError, entry.lodSloppy, entry.lodCount, entry.lodAuthored,
            MeshGPURegistry::kDefaultLODThresholds, MeshGPUEntry::kMaxEntryLODs,
            row.lodThreshold);
    }
    else
    {
        // Meshopt errors are normalized to the max AABB axis; the SSE mapping
        // uses the original reference metric, independently of culling growth.
        const float maxExtent = entry.lodReferenceMaxExtent;
        const bool skinned =
            (entry.vertexFlags & (VertexAttributeFlags::HasJoints |
                                  VertexAttributeFlags::HasWeights)) !=
            VertexAttributeFlags::None;
        row.lodFlags = DeriveLODThresholds(
            entry.lodError, entry.lodSloppy, entry.lodCount, entry.lodAuthored,
            entry.lodReferenceRadius, maxExtent, MeshGPURegistry::kDefaultLODThresholds,
            MeshGPUEntry::kMaxEntryLODs, row.lodThreshold,
            skinned ? kPosedLodErrorFloor : kLodErrorFloor);
        // Only a row carrying an SSE slot has anything for the ceiling to
        // clamp; leaving it 0 elsewhere keeps the tail word zero for authored
        // and coverage-space rows.
        if (row.lodFlags != 0u)
            row.lodSseScaleCeil = LodSseScaleCeil(entry.lodReferenceRadius, maxExtent);
        // Skinned/character chains take the tighter per-view budget — their
        // erosion is salient well below the prop budget (the per-class ask).
        if (row.lodFlags != 0u && skinned)
        {
            row.lodFlags |= kGPUMeshLodTightClassBit;
            if (entry.lodCount > kPosedFirstErrorOnlyLevel)
                errorOnlyCount = std::max(errorOnlyCount, entry.lodCount - kPosedFirstErrorOnlyLevel);
        }
    }
    // The density need does not reach these levels (lod_select.glsl, ge_ScanLOD).
    row.lodFlags |= (errorOnlyCount & GE_LOD_ERROR_ONLY_MASK)
                    << GE_LOD_ERROR_ONLY_SHIFT;
    if (derived)
    {
        // A derived row with no sphere of its own keeps its source's sphere and level scale.
        if (derived->BoundingRadius > 0.0f)
        {
            row.boundingCenter = derived->BoundingCenter;
            row.boundingRadius = derived->BoundingRadius;
            row.lodCoverageScale = entry.lodReferenceRadius / derived->BoundingRadius;
        }
        row.farTerms = derived->FarTerms;
        if (derived->FarQuad)
            row.lodFlags |= kGPUMeshLodFarQuadBit;
    }
    return row;
}

// The content hash to store for an entry UploadMesh just produced.
//
// An upload that did not complete (pool allocation failed, or the residency
// window was exhausted) leaves an entry that can never draw. Storing the real
// hash on it would make the next byte-identical RegisterSubmesh hit the dedup
// fast path and return that entry unchanged — a permanently invisible mesh, the
// same trap the device-rebuild tombstone defends against. 0 is this registry's
// existing "no content hash" sentinel, shared with that tombstone path: it
// forces the content-changed re-upload path, so the next registration heals the
// key. The price of overloading 0: a real mesh whose FNV-1a hash IS 0 matches
// the sentinel, so its registration dedups into the entry that can never draw
// and the healing does not fire for that one mesh — the trap this sentinel
// exists to close, at 2^-64. An explicit "upload completed" bit would remove
// even that; it costs a byte on every entry for a case no engine will meet.
static uint64_t ContentHashForUploadedEntry(const MeshGPUEntry& entry, uint64_t contentHash,
                                            bool hasDevice, bool cpuGeometryValid)
{
    if (!hasDevice)
        return cpuGeometryValid ? contentHash : 0u;
    const bool uploadCompleted =
        entry.uploadSeq != 0u && entry.bucketKey != VertexAttributeFlags::None;
    return uploadCompleted ? contentHash : 0u;
}

MeshGPUHandle MeshGPURegistry::RegisterSubmesh(const MeshGPUKey& key,
                                                const Mesh& mesh,
                                                bool retainCpuMesh)
{
    TableScope scope(*this);
    ++m_ComputedContentHashCount;
    return RegisterHashedSubmesh(key, mesh, ComputeMeshContentHash(mesh), retainCpuMesh, AnnouncedReplaces::Each);
}

MeshGPUHandle MeshGPURegistry::RegisterMorphedSubmesh(const MeshGPUKey& key,
                                                       const Mesh& mesh,
                                                       MeshGPUHandle source,
                                                       uint64_t sourceContentHash)
{
    TableScope scope(*this);
    if (std::find(m_MorphedCopies.begin(), m_MorphedCopies.end(), key) == m_MorphedCopies.end())
        m_MorphedCopies.push_back(key);
    // The source's hash covers every stream that the copy did not change.
    uint64_t contentHash = Hashing::Fnv1a64Values(sourceContentHash, mesh.Vertices);
    contentHash = Hashing::Fnv1a64Value(contentHash, mesh.MinBounds);
    contentHash = Hashing::Fnv1a64Value(contentHash, mesh.MaxBounds);

    const MeshGPUEntry* sourceEntry = Find(source);
    const bool sameIndices = sourceEntry && sourceEntry->contentHash == sourceContentHash;
    const MeshGPUHandle copy = RegisterHashedSubmesh(key, mesh, contentHash, /*retainCpuMesh=*/false,
                                                     AnnouncedReplaces::LostRow, sameIndices ? source : MeshGPUHandle{});
    if (MeshGPUEntry* entry = m_Entries.Get(Handle(static_cast<Detail::HandleType>(copy))))
    {
        // A new entry can move the table.
        sourceEntry = Find(source);
        entry->MorphSource = source;
        entry->MorphSourceHash = sourceEntry ? sourceEntry->contentHash : 0u;
    }
    return copy;
}

MeshGPUHandle MeshGPURegistry::RegisterModelSubmesh(const MeshGPUKey& key, const ModelAsset& asset)
{
    const Mesh& mesh = asset.GetMesh(key.submeshIndex);
    const std::span<const uint64> contentHashes = asset.GetMeshContentHashes();
    if (contentHashes.size() != asset.GetMeshCount())
        return RegisterSubmesh(key, mesh);
    return RegisterHashedSubmesh(key, mesh, contentHashes[key.submeshIndex], /*retainCpuMesh=*/false,
                                 AnnouncedReplaces::Each);
}

MeshGPUHandle MeshGPURegistry::RegisterHashedSubmesh(const MeshGPUKey& key,
                                                      const Mesh& mesh,
                                                      uint64_t contentHash,
                                                      bool retainCpuMesh,
                                                      AnnouncedReplaces announced,
                                                      MeshGPUHandle indexSource)
{
    TableScope scope(*this);

    // Dedup: already registered?
    if (const auto registered = m_KeyToHandle.find(key); registered != m_KeyToHandle.end())
    {
        const MeshGPUHandle registeredHandle = registered->second;
        Handle raw(static_cast<Detail::HandleType>(registeredHandle));
        MeshGPUEntry* existing = m_Entries.Get(raw);
        const bool existingValidForMode =
            m_Device ? (existing && existing->uploadSeq != 0u &&
                        existing->bucketKey != VertexAttributeFlags::None)
                     : (existing && existing->contentHash != 0u);
        if (existing && existing->contentHash == contentHash && existingValidForMode)
        {
            // Unchanged content: reuse the cached upload / CPU-only entry.
            if (retainCpuMesh && !existing->cpuMesh)
            {
                existing->cpuMesh = std::make_shared<Mesh>(mesh);
                ++m_ContentRevision;
            }
            return registeredHandle;
        }
        if (existing)
        {
            // Content changed in place (e.g. LOD generation). Re-upload into the
            // SAME handle slot and update the GPUScene row at its existing index
            // so entity references (handle + GPUInstance.meshIndex) stay valid.
            ReleaseEntryToBucket(*existing);
            const uint32_t oldGpuMeshIndex = existing->gpuMeshIndex;
            // An empty entry (the sentinel of a mesh that streams in) gave no reader any content to derive from.
            const bool replacedContent = existing->indexCount > 0;

            bool cpuGeometryValid = false;
            MeshGPUEntry updated = UploadMesh(mesh, &cpuGeometryValid, Find(indexSource));
            updated.contentHash =
                ContentHashForUploadedEntry(updated, contentHash, m_Device != nullptr, cpuGeometryValid);
            updated.cpuMesh = retainCpuMesh ? std::make_shared<Mesh>(mesh)
                                                      : existing->cpuMesh;
            updated.FollowMaterial = existing->FollowMaterial;
            updated.FollowMaterialKept = existing->FollowMaterialKept;
            updated.poseReach = existing->poseReach;
            updated.PoseReachWritten = existing->PoseReachWritten;

            const bool needRow = m_GPUScene && updated.indexCount > 0;
            if (needRow && oldGpuMeshIndex != ~0u)
            {
                m_GPUScene->UpdateMesh(oldGpuMeshIndex, BuildGpuMeshRow(updated, m_LodSelectionMode));
                updated.gpuMeshIndex = oldGpuMeshIndex;
            }
            else if (needRow)
            {
                updated.gpuMeshIndex = m_GPUScene->AddMesh(BuildGpuMeshRow(updated, m_LodSelectionMode));
            }
            else if (oldGpuMeshIndex != ~0u)
            {
                m_GPUScene->RemoveMesh(oldGpuMeshIndex);
                updated.gpuMeshIndex = ~0u;
            }

            const bool rowHolds =
                replacedContent && updated.indexCount > 0 && updated.gpuMeshIndex == oldGpuMeshIndex;
            *existing = std::move(updated);
            if (rowHolds)
                ++m_ContentRevision;
            else
                MarkRowsChanged();
            const MeshGPUHandle handle = registeredHandle;
            RefreshDerivedRows(handle);

            // The old content is gone: readers that keep data derived from it (shadow layers, light maps, cached
            // submissions) must derive it again, and a freed row can go to another mesh. Notified after the entry
            // update, from the handle copied out of the map: a re-entrant subscriber can change m_KeyToHandle.
            if (replacedContent && (announced == AnnouncedReplaces::Each || !rowHolds))
            {
                NoteChange(key.assetGuid, handle);
                NotifyUnregister(key.assetGuid);
            }
            return handle;
        }
    }

    // Upload to GPU (or populate CPU-only metadata when no device is attached).
    bool cpuGeometryValid = false;
    MeshGPUEntry entry = UploadMesh(mesh, &cpuGeometryValid, Find(indexSource));
    entry.contentHash =
        ContentHashForUploadedEntry(entry, contentHash, m_Device != nullptr, cpuGeometryValid);
    if (retainCpuMesh)
        entry.cpuMesh = std::make_shared<Mesh>(mesh);

    // Write a GPUMesh SSBO row if a GPUScene is wired. The bucketer +
    // draw_command_scatter.comp read this table via GPUInstance.meshIndex.
    if (m_GPUScene && entry.indexCount > 0)
        entry.gpuMeshIndex = m_GPUScene->AddMesh(BuildGpuMeshRow(entry, m_LodSelectionMode));

    // Store in generational vector.
    Handle raw = m_Entries.Create(std::move(entry));
    MeshGPUHandle handle(static_cast<Detail::HandleType>(raw));

    m_KeyToHandle.insert_or_assign(key, handle);
    ++m_ContentRevision;
    m_ModelHandles[key.assetGuid].push_back(handle);
    return handle;
}

bool MeshGPURegistry::UnregisterSubmesh(const MeshGPUKey& key)
{
    TableScope scope(*this);

    const auto registered = m_KeyToHandle.find(key);
    if (registered == m_KeyToHandle.end())
        return false;

    const MeshGPUHandle handle = registered->second;
    Handle raw(static_cast<Detail::HandleType>(handle));
    bool freedGpuRow = false;
    DropDerivedRows(std::span<const MeshGPUHandle>(&handle, 1u));
    if (MeshGPUEntry* entry = m_Entries.Get(raw))
    {
        if (m_GPUScene && entry->gpuMeshIndex != ~0u)
        {
            m_GPUScene->RemoveMesh(entry->gpuMeshIndex);
            entry->gpuMeshIndex = ~0u;
            freedGpuRow = true;
        }
        ReleaseEntryToBucket(*entry);
        m_Entries.Destroy(raw);
    }

    m_KeyToHandle.erase(key);
    MarkRowsChanged();

    if (const auto model = m_ModelHandles.find(key.assetGuid); model != m_ModelHandles.end())
    {
        std::vector<MeshGPUHandle>& handles = model->second;
        handles.erase(std::remove(handles.begin(), handles.end(), handle), handles.end());
        if (handles.empty())
        {
            m_ModelMaterials.Erase(key.assetGuid);
            m_ModelHandles.erase(model);
        }
    }

    // Consumers caching GPU row indices (GPUInstance.meshIndex, extraction's
    // cached submissions, the TLAS) only hear about freed rows through the
    // unregister notification, and a later AddMesh may hand the freed row to
    // a different mesh — every row-freeing path must announce it. Emitted
    // last, with no registry state touched afterward: a re-entrant
    // subscriber may mutate the containers.
    if (freedGpuRow)
    {
        NoteFollowChange(key.assetGuid, handle);
        NotifyUnregister(key.assetGuid);
    }

    return true;
}

GPUMesh MeshGPURegistry::BuildRow(const MeshGPUEntry& entry, LodSelectionMode mode, const MeshGPURowOverride& derived)
{
    return BuildGpuMeshRow(entry, mode, &derived);
}

// The entry fields that BuildGpuMeshRow derives the level selection from: level and index counts, achieved errors,
// provenance, authored coverages, the culling bounds and LOD0's metric.
static void WriteLevelSelection(MeshGPUEntry& entry, const Mesh& mesh, const MeshLODGeometry& geometry)
{
    const uint32_t lodCount = geometry.LevelCount;
    const bool authoredChain = mesh.HasAuthoredLODs();
    entry.indexCount = static_cast<uint32_t>(mesh.Indices.size());
    entry.lodCount = lodCount;
    // Threshold provenance is the EXPLICIT authored flag, never the presence of
    // vertex blocks: generated attribute-honest shells own vertices too but must
    // take the sloppy-capped derived table, not the authored default table.
    entry.lodAuthored = authoredChain && lodCount > 1;
    // The error-only levels end the mesh's chain, so a chain the upload cut short keeps only those in its prefix.
    const uint32_t firstErrorOnly = mesh.LODCount() - std::min<uint32_t>(mesh.ErrorOnlyLODCount, mesh.LODCount() - 1u);
    entry.lodErrorOnlyCount = static_cast<uint8_t>(lodCount > firstErrorOnly ? lodCount - firstErrorOnly : 0u);
    // The achieved errors are absolute-LOD indexed; the ExtraLOD arrays are parallel to ExtraLODs (LOD1..N), so
    // LOD k>=1 reads slot k-1.
    for (uint32_t k = 0; k < lodCount; ++k)
    {
        entry.lodIndexCount[k] = static_cast<uint32_t>(mesh.LODIndices(k).size());
        if (k >= 1u && (k - 1u) < mesh.ExtraLODErrors.size())
        {
            entry.lodError[k]  = mesh.ExtraLODErrors[k - 1u];
            entry.lodSloppy[k] = (k - 1u) < mesh.ExtraLODSloppy.size()
                                     ? mesh.ExtraLODSloppy[k - 1u] : 0u;
        }
    }

    // Authored switch coverages give the switch points directly. A chain that the upload cut to LOD0 copies none, so
    // no switch point names a level that the GPU does not hold. Entry k is the coverage at which LOD k ends; the
    // coarsest level has none.
    if (authoredChain && lodCount > 1 && !mesh.ExtraLODCoverage.empty())
    {
        const uint32_t covCount = std::min<uint32_t>(
            {static_cast<uint32_t>(mesh.ExtraLODCoverage.size()),
             lodCount > 0u ? lodCount - 1u : 0u, MeshGPUEntry::kMaxEntryLODs});
        for (uint32_t k = 0; k < covCount; ++k)
            entry.lodCoverage[k] = mesh.ExtraLODCoverage[k];
        entry.lodCoverageCount = covCount;
    }

    entry.bounds = geometry.Bounds;
    entry.lodReferenceRadius = geometry.ReferenceBounds.Radius();
    const auto& referenceExtent = geometry.ReferenceBounds.halfExtents;
    entry.lodReferenceMaxExtent = 2.0f * std::max({referenceExtent.x, referenceExtent.y, referenceExtent.z});
}

GPUMesh MeshGPURegistry::BuildSelectionRow(const Mesh& mesh, LodSelectionMode mode)
{
    const MeshLODGeometry geometry = ResolveMeshLODGeometry(mesh);
    MeshGPUEntry entry{};
    entry.vertexFlags = MeshVertexFlags(mesh, geometry);
    WriteLevelSelection(entry, mesh, geometry);
    return BuildGpuMeshRow(entry, mode);
}

MeshGPUHandle MeshGPURegistry::AcquireDerivedRow(MeshGPUHandle source, const MeshGPURowOverride& row)
{
    TableScope scope(*this);

    for (DerivedRow& derived : m_DerivedRows)
        if (derived.Source == source && derived.Row == row)
        {
            ++derived.Holders;
            return derived.Handle;
        }
    const MeshGPUEntry* sourceEntry = Find(source);
    if (!m_GPUScene || !sourceEntry || sourceEntry->gpuMeshIndex == ~0u || FindDerivedOverride(source))
        return {};
    const auto keyed = std::find_if(m_KeyToHandle.begin(), m_KeyToHandle.end(),
                                    [source](const auto& entry) { return entry.second == source; });
    if (keyed == m_KeyToHandle.end())
        return {};

    MeshGPUEntry copy = *sourceEntry;
    copy.gpuMeshIndex = m_GPUScene->AddMesh(BuildGpuMeshRow(copy, m_LodSelectionMode, &row));
    const Handle raw = m_Entries.Create(std::move(copy));
    const MeshGPUHandle handle(static_cast<Detail::HandleType>(raw));
    m_DerivedRows.push_back({source, row, handle, 1u, keyed->first});
    ++m_ContentRevision;
    return handle;
}

void MeshGPURegistry::ReleaseDerivedRow(MeshGPUHandle derived)
{
    TableScope scope(*this);

    const auto it = std::find_if(m_DerivedRows.begin(), m_DerivedRows.end(),
                                 [derived](const DerivedRow& row) { return row.Handle == derived; });
    if (it == m_DerivedRows.end() || --it->Holders > 0u)
        return;
    FreeDerivedRowEntry(derived);
    m_DerivedRows.erase(it);
}

void MeshGPURegistry::FreeDerivedRowEntry(MeshGPUHandle derived)
{
    const Handle raw(static_cast<Detail::HandleType>(derived));
    if (const MeshGPUEntry* entry = m_Entries.Get(raw); entry && m_GPUScene && entry->gpuMeshIndex != ~0u)
        m_GPUScene->RemoveMesh(entry->gpuMeshIndex);
    m_Entries.Destroy(raw);
    MarkRowsChanged();
}

bool MeshGPURegistry::CarriesFarTerms(MeshGPUHandle handle) const
{
    TableScope scope(*this);
    const MeshGPURowOverride* row = FindDerivedOverride(handle);
    return row != nullptr && row->FarTerms != 0u;
}

const MeshGPURowOverride* MeshGPURegistry::FindDerivedOverride(MeshGPUHandle handle) const
{
    for (const DerivedRow& derived : m_DerivedRows)
        if (derived.Handle == handle)
            return &derived.Row;
    return nullptr;
}

void MeshGPURegistry::RefreshDerivedRows(MeshGPUHandle source)
{
    const MeshGPUEntry* sourceEntry = Find(source);
    if (!sourceEntry)
        return;
    for (const DerivedRow& derived : m_DerivedRows)
    {
        MeshGPUEntry* entry = derived.Source == source
                                  ? m_Entries.Get(Handle(static_cast<Detail::HandleType>(derived.Handle)))
                                  : nullptr;
        if (!entry)
            continue;
        const uint32_t gpuMeshIndex = entry->gpuMeshIndex;
        *entry = *sourceEntry;
        entry->gpuMeshIndex = gpuMeshIndex;
        if (m_GPUScene && gpuMeshIndex != ~0u)
            m_GPUScene->UpdateMesh(gpuMeshIndex, entry->indexCount > 0u
                                                     ? BuildGpuMeshRow(*entry, m_LodSelectionMode, &derived.Row)
                                                     : GPUMesh{});
    }
}

void MeshGPURegistry::DropDerivedRows(std::span<const MeshGPUHandle> sources)
{
    for (auto it = m_DerivedRows.begin(); it != m_DerivedRows.end();)
    {
        if (std::find(sources.begin(), sources.end(), it->Source) == sources.end())
        {
            ++it;
            continue;
        }
        FreeDerivedRowEntry(it->Handle);
        it = m_DerivedRows.erase(it);
    }
}

const MeshGPUEntry* MeshGPURegistry::Find(MeshGPUHandle handle) const
{
#if GE_DEBUG_INSTRUMENTATION
    AssertNotRacingMutation();
#endif
    Handle raw(static_cast<Detail::HandleType>(handle));
    return m_Entries.Get(raw);
}

const MeshGPUEntry* MeshGPURegistry::FindByKey(const MeshGPUKey& key) const
{
    TableScope scope(*this);

    const auto registered = m_KeyToHandle.find(key);
    return registered != m_KeyToHandle.end() ? Find(registered->second) : nullptr;
}

MeshGPUHandle MeshGPURegistry::FindHandle(const MeshGPUKey& key) const
{
    TableScope scope(*this);

    const auto registered = m_KeyToHandle.find(key);
    return registered != m_KeyToHandle.end() ? registered->second : MeshGPUHandle{};
}

size_t MeshGPURegistry::SetLodSelectionMode(LodSelectionMode mode)
{
    TableScope scope(*this);

    if (mode == m_LodSelectionMode)
        return 0;
    m_LodSelectionMode = mode;
    if (!m_GPUScene)
        return 0;

    // Rewrite every row through the new mapping. Only lodThreshold/lodFlags can
    // differ, and the row is rebuilt from the entry rather than patched, so the
    // rest is reproduced identically and the mesh table keeps its indices.
    size_t rewritten = 0;
    m_Entries.ForEach([&](auto handle, const MeshGPUEntry& entry) {
        if (entry.gpuMeshIndex == ~0u)
            return;
        const MeshGPUHandle meshHandle(static_cast<Detail::HandleType>(handle));
        m_GPUScene->UpdateMesh(entry.gpuMeshIndex, BuildGpuMeshRow(entry, mode, FindDerivedOverride(meshHandle)));
        ++rewritten;
    });
    return rewritten;
}

const MeshGPUBucket* MeshGPURegistry::GetBucket(MeshGPUBucketKey key) const
{
#if GE_DEBUG_INSTRUMENTATION
    AssertNotRacingMutation();
#endif
    auto it = m_Buckets.find(static_cast<uint32_t>(key));
    return (it == m_Buckets.end()) ? nullptr : &it->second;
}

uint32_t MeshGPURegistry::GetEntryCoreStrideBytes(const MeshGPUEntry& entry) const
{
    const MeshGPUBucket* bucket = GetBucket(entry.bucketKey);
    return bucket ? bucket->coreStrideBytes : 0u;
}

size_t MeshGPURegistry::GetBucketIndexPoolCount(MeshGPUBucketKey key, uint32_t indexType) const
{
    TableScope scope(*this);

    const MeshGPUBucket* bucket = GetBucket(key);
    if (!bucket)
        return 0u;
    const bool use16 = (indexType == static_cast<uint32_t>(IndexType::Uint16));
    return use16 ? bucket->ib16Pools.size() : bucket->ib32Pools.size();
}

bool MeshGPURegistry::IsFlushResident(const MeshGPUEntry& entry) const
{
    return m_Residency.IsResident(entry.uploadSeq);
}

MeshGPUResidencyStats MeshGPURegistry::GetResidencyStats() const
{
    MeshGPUResidencyStats stats{};
    stats.RouteBRefusedNonResident   = m_RouteBRefusedNonResident.load(std::memory_order_relaxed);
    stats.RouteBRefusedBucketMissing = m_RouteBRefusedBucketMissing.load(std::memory_order_relaxed);
    stats.RouteBRefusedNonResidentTotal =
        m_RouteBRefusedNonResidentTotal.load(std::memory_order_relaxed);
    stats.RouteBRefusedBucketMissingTotal =
        m_RouteBRefusedBucketMissingTotal.load(std::memory_order_relaxed);
    stats.WindowExhausted = m_Residency.WindowExhaustedCount();
    return stats;
}

// Extra UV sets share one pool-stream shape, so PoolIndex alone would not
// distinguish set 0's pool 0 from set 1's pool 0. The set index is carried in
// the stream name instead.
static constexpr const char* kExtraUvStreamNames[] = {"UV2", "UV3", "UV4", "UV5", "UV6", "UV7"};
static_assert(std::size(kExtraUvStreamNames) ==
                  std::tuple_size_v<decltype(MeshGPUBucket::extraUvPools)>,
              "extra UV stream names must cover every extra UV pool slot");

std::vector<MeshGPUPoolStats> MeshGPURegistry::GetPoolStats() const
{
    TableScope scope(*this);

    std::vector<MeshGPUPoolStats> stats;
    for (const auto& bucketEntry : m_Buckets)
    {
        const MeshGPUBucket& bucket = bucketEntry.second;

        auto appendStream = [&stats, &bucket](const char* stream,
                                              const std::vector<MeshGPUStreamPool>& pools)
        {
            for (size_t i = 0; i < pools.size(); ++i)
            {
                MeshGPUPoolStats entry{};
                entry.BucketKey = bucket.key;
                entry.Stream    = stream;
                entry.PoolIndex = static_cast<uint32_t>(i);
                entry.Allocator = pools[i].allocator->GetStats();
                stats.push_back(entry);
            }
        };

        appendStream("Core", bucket.corePools);
        appendStream("Tangent", bucket.tangentPools);
        appendStream("Color", bucket.colorPools);
        appendStream("UV1", bucket.uv1Pools);
        appendStream("Joints", bucket.jointsPools);
        appendStream("Weights", bucket.weightsPools);
        appendStream("Joints1", bucket.joints1Pools);
        appendStream("Weights1", bucket.weights1Pools);
        for (size_t set = 0; set < bucket.extraUvPools.size(); ++set)
            appendStream(kExtraUvStreamNames[set], bucket.extraUvPools[set]);
        appendStream("IB16", bucket.ib16Pools);
        appendStream("IB32", bucket.ib32Pools);
    }
    return stats;
}

MeshGPURegistry::Drawability MeshGPURegistry::ClassifyDrawability(const MeshGPUEntry& entry,
                                                                  MeshGPUEntryBindings& out) const
{
    // Postcondition on refusal: `out` is value-initialised and no pool handle
    // is written to it. Cleared FIRST so every refusal path below shares it —
    // the bytes escape through this parameter, and [[nodiscard]] does not
    // cover them.
    out = MeshGPUEntryBindings{};

    // Bucket-missing is tested BEFORE residency, and the order is a
    // classification rule, not a safety one — both arms refuse, and both leave
    // `out` value-initialised. An entry with no bucket owns no storage at all,
    // so its refusal is a designed answer (tombstone, failed allocation, a mesh
    // whose geometry has not been built) that steady-state operation reaches on
    // purpose. Counting those as non-resident would put routine states into the
    // one counter that must read zero, and the gate would then report a defect
    // every time it behaved correctly.
    if (entry.bucketKey == VertexAttributeFlags::None)
        return Drawability::BucketMissing;
    const MeshGPUBucket* bucket = GetBucket(entry.bucketKey);
    if (!bucket)
        return Drawability::BucketMissing;
    // An entry that HAS storage but whose bytes are not readable yet is the
    // gate proper: nothing in steady state should reach this.
    if (!m_Residency.IsResident(entry.uploadSeq))
        return Drawability::NonResident;

    out.coreVB = GetPoolBuffer(bucket->corePools, entry.corePoolIndex);
    // Optional streams: only return a handle if the entry's vertexFlags
    // owns the stream. The bucket may have OTHER meshes that own a
    // stream this mesh doesn't -- exposing those would tempt callers to
    // bind streams the pipeline didn't declare.
    if (HasFlag(entry.vertexFlags, VertexAttributeFlags::HasTangent))
        out.tangentVB = GetPoolBuffer(bucket->tangentPools, entry.tangentPoolIndex);
    if (HasFlag(entry.vertexFlags, VertexAttributeFlags::HasColor))
        out.colorVB = GetPoolBuffer(bucket->colorPools, entry.colorPoolIndex);
    if (HasFlag(entry.vertexFlags, VertexAttributeFlags::HasUV1))
        out.uv1VB = GetPoolBuffer(bucket->uv1Pools, entry.uv1PoolIndex);
    if (HasFlag(entry.vertexFlags, VertexAttributeFlags::HasJoints))
        out.jointsVB = GetPoolBuffer(bucket->jointsPools, entry.jointsPoolIndex);
    if (HasFlag(entry.vertexFlags, VertexAttributeFlags::HasWeights))
        out.weightsVB = GetPoolBuffer(bucket->weightsPools, entry.weightsPoolIndex);
    if (HasFlag(entry.vertexFlags, VertexAttributeFlags::HasJoints1))
        out.joints1VB = GetPoolBuffer(bucket->joints1Pools, entry.joints1PoolIndex);
    if (HasFlag(entry.vertexFlags, VertexAttributeFlags::HasWeights1))
        out.weights1VB = GetPoolBuffer(bucket->weights1Pools, entry.weights1PoolIndex);
    for (size_t i = 0; i < kExtraUvFlags.size(); ++i)
    {
        if (HasFlag(entry.vertexFlags, kExtraUvFlags[i]))
            out.extraUvVB[i] = GetPoolBuffer(bucket->extraUvPools[i], entry.extraUvPoolIndex[i]);
    }

    const bool use16 = (entry.indexType == static_cast<uint32_t>(IndexType::Uint16));
    out.indexBuffer = use16
        ? GetPoolBuffer(bucket->ib16Pools, entry.indexPoolIndex)
        : GetPoolBuffer(bucket->ib32Pools, entry.indexPoolIndex);
    out.indexType   = entry.indexType;

    // A bucket that exists but does not own the entry's pool indices resolves
    // to invalid handles. Refuse rather than hand those back: the promise is
    // that a true return means every handle in `out` is bindable.
    if (!out.coreVB.IsValid() || !out.indexBuffer.IsValid())
    {
        out = MeshGPUEntryBindings{};
        return Drawability::BucketMissing;
    }
    return Drawability::Drawable;
}

bool MeshGPURegistry::TryGetDrawableBindings(const MeshGPUEntry& entry,
                                             MeshGPUEntryBindings& out) const
{
    switch (ClassifyDrawability(entry, out))
    {
    case Drawability::Drawable:
        return true;
    case Drawability::NonResident:
        CountRefusedNonResident();
        return false;
    case Drawability::BucketMissing:
        CountRefusedBucketMissing();
        return false;
    }
    return false;
}

bool MeshGPURegistry::IsEntryDrawable(const MeshGPUEntry& entry) const
{
    MeshGPUEntryBindings unused{};
    return ClassifyDrawability(entry, unused) == Drawability::Drawable;
}

std::vector<MeshGPUHandle> MeshGPURegistry::GetModelHandles(const GUID& assetGuid) const
{
    TableScope scope(*this);

    const auto handles = m_ModelHandles.find(assetGuid);
    return handles != m_ModelHandles.end() ? handles->second : std::vector<MeshGPUHandle>{};
}

void MeshGPURegistry::UnregisterModel(const GUID& assetGuid)
{
    TableScope scope(*this);

    // The model map is not changed until the erase below, so this reference stays valid through the loop.
    const auto model = m_ModelHandles.find(assetGuid);
    if (model == m_ModelHandles.end())
        return;
    const std::vector<MeshGPUHandle>* modelHandles = &model->second;

    DropDerivedRows(*modelHandles);
    for (MeshGPUHandle handle : *modelHandles)
    {
        NoteFollowChange(assetGuid, handle);
        Handle raw(static_cast<Detail::HandleType>(handle));
        if (MeshGPUEntry* entry = m_Entries.Get(raw))
        {
            // Clear the GPUMesh row (if one was written) before bucket
            // suballocations are deferred-freed -- prevents the SSBO from
            // pointing at a soon-to-be-reused range.
            if (m_GPUScene && entry->gpuMeshIndex != ~0u)
            {
                m_GPUScene->RemoveMesh(entry->gpuMeshIndex);
                entry->gpuMeshIndex = ~0u;
            }
            ReleaseEntryToBucket(*entry);
            m_Entries.Destroy(raw);
        }

        // Remove from dedup map (find the key that maps to this handle).
        for (auto it = m_KeyToHandle.begin(); it != m_KeyToHandle.end();)
        {
            if (it->second == handle)
                it = m_KeyToHandle.erase(it);
            else
                ++it;
        }
    }

    m_ModelMaterials.Erase(assetGuid);
    m_ModelHandles.erase(assetGuid);

    MarkRowsChanged();

    // Notify subscribers AFTER the buffers are gone, with no registry state
    // touched afterward: a re-entrant subscriber may mutate the containers.
    NotifyUnregister(assetGuid);
}

MeshGPUReloadReport MeshGPURegistry::ReloadModelMeshes(const GUID& assetGuid, const ModelAsset& asset)
{
    TableScope scope(*this);

    MeshGPUReloadReport report{};

    if (!m_ModelHandles.contains(assetGuid))
        return report; // never registered: nothing resident to refresh

    // The reloaded model can carry other materials: its next spawn converts and
    // registers them again.
    m_ModelMaterials.Erase(assetGuid);

    const uint32_t newCount = asset.GetMeshCount();
    report.SubmeshesTotal = newCount;
    bool reachChanged = false;

    {
        // The replaces and removals below send no event of their own: subscribers hear of the reload once, below.
        const ScopedFlag deferEvents(m_DeferChangeEvents);

        std::vector<MeshGPUHandle> handles;
        handles.reserve(newCount);
        for (uint32_t i = 0; i < newCount; ++i)
        {
            const MeshGPUKey key{assetGuid, i};

            // Snapshot the resident content hash first: RegisterSubmesh re-uploads
            // in place when the geometry differs and takes the dedup fast path when
            // it does not, and the hash is the only way to tell those apart after
            // the fact.
            //
            // A prior hash of 0 is excluded because 0 is not a hash: it is the
            // sentinel an INCOMPLETE upload stores (see ContentHashForUploadedEntry),
            // and it is the one value RegisterSubmesh's dedup can never match, so it
            // always re-uploads. Without the exclusion a submesh that failed to
            // upload twice compares 0 == 0 and would be reported as an upload this
            // pass skipped — the opposite of what it did.
            const MeshGPUEntry* before = FindByKey(key);
            const uint64_t priorHash = before ? before->contentHash : 0;

            const MeshGPUHandle handle = RegisterModelSubmesh(key, asset);
            handles.push_back(handle);
            // The registration names a replaced mesh itself. A new or filled one changes the model too.
            if (priorHash == 0)
                NoteChange(assetGuid, handle);

            const MeshGPUEntry* after = Find(handle);
            if (priorHash != 0 && after && after->contentHash == priorHash)
                ++report.SubmeshesUnchanged;
            else
                ++report.SubmeshesReuploaded;
        }

        // A re-import that dropped submeshes leaves the stale keys resident and
        // still drawing pre-reload geometry. The stale set is derived from the
        // resident KEYS, never from the handle list's length: RegisterSubmesh
        // accepts any submesh index, so a model's indices need not be dense, and
        // the list is append-ordered rather than index-addressed. A key past a gap
        // would otherwise survive here AND be dropped from the list below, leaving
        // it uploaded and drawing where UnregisterModel — which walks that same
        // list — can never reach it again. Collected before unregistering, since
        // UnregisterSubmesh mutates m_KeyToHandle; sorted so GPU rows are freed in
        // submesh order rather than hash order.
        std::vector<MeshGPUKey> stale;
        for (const auto& [key, handle] : m_KeyToHandle)
        {
            if (key.assetGuid == assetGuid && key.submeshIndex >= newCount)
                stale.push_back(key);
        }
        std::sort(stale.begin(), stale.end(),
                  [](const MeshGPUKey& a, const MeshGPUKey& b) { return a.submeshIndex < b.submeshIndex; });
        for (const MeshGPUKey& key : stale)
        {
            if (UnregisterSubmesh(key))
                ++report.SubmeshesRemoved;
        }

        // Re-key the model's handle list from the reloaded submesh order. Both loops
        // above already maintain it incrementally; assigning makes the post-state
        // independent of which mix of paths ran.
        if (handles.empty())
            m_ModelHandles.erase(assetGuid);
        else
        {
            // The row of a part holds the reach, and the event below names no mesh.
            for (const MeshGPUHandle mesh : WritePoseReaches(asset, handles))
            {
                NoteFollowChange(assetGuid, mesh);
                reachChanged = true;
            }
            m_ModelHandles.insert_or_assign(assetGuid, std::move(handles));
        }
    }

    // Announced last, with no registry state touched afterward. A model whose meshes and pose reaches are the same
    // owes no event; every other reload sends exactly this one. A skeleton-only reload changes only the reaches.
    if (report.ChangedAnything() || reachChanged)
        NotifyUnregister(assetGuid);

    return report;
}

MeshGPUReprovisionReport MeshGPURegistry::ReprovisionAfterDeviceRebuild(
    const std::function<MeshGPUCpuSource(const MeshGPUKey&)>& sourceLookup)
{
    TableScope scope(*this);

    MeshGPUReprovisionReport report{};
    if (!m_Device)
        return report;

    // The rebuild teardown already freed every bucket-pool VkBuffer. Drop the dead
    // pool tracking (the VkBuffers are gone, so DestroyBuffer here would just be a
    // wasted generational no-op) — but the real reason to forget them is that the
    // pools are persistently MAPPED: keeping them would leave UploadMesh writing
    // through dangling mapped pointers into freed VMA memory. The RangeAllocator
    // bookkeeping (offsets) goes with it: every entry is re-uploaded below into a
    // fresh allocation, so no recorded offset is trusted across the rebuild.
    m_Buckets.clear();
    m_SharedIndexRanges.Clear();

    // Immediately after the pools are gone and BEFORE anything is re-uploaded.
    // Every outstanding stamp targeted storage that no longer exists, so the
    // table is discarded wholesale rather than drained — and the stamps the
    // entries still carry are cleared in the same step, because a stamp left
    // below the new base would read RESIDENT against freed memory. The
    // re-upload loop then mints fresh stamps that mean what they say.
    m_Residency.ResetAfterDeviceRebuild();
    MarkRowsChanged();
    m_Entries.ForEach([](auto /*handle*/, MeshGPUEntry& entry) { entry.uploadSeq = 0u; });

    // The residency log latches on the first pool and then stays quiet while
    // later pools match it. Every pool that set the latch has just been freed,
    // so keeping it would suppress the one line proving where the REBUILT
    // device's pools landed — exactly the claim the log exists to support, on
    // exactly the path least likely to be checked by hand.
    m_FirstPoolMemoryResidency.reset();

    // Neutralize an entry that cannot be restored in place: zero the draw-relevant
    // fields so TryGetDrawableBindings refuses, and empty its GPUScene row so
    // the scatter emits no draw. The generational handle stays live (so a stale
    // component reference resolves to a valid-but-empty entry) until the owning
    // system re-registers or unregisters it.
    auto tombstone = [&](MeshGPUEntry& entry)
    {
        if (m_GPUScene && entry.gpuMeshIndex != ~0u)
            m_GPUScene->UpdateMesh(entry.gpuMeshIndex, GPUMesh{});
        // Reset the content hash to the never-a-real-mesh sentinel 0 (FNV-1a of any
        // non-empty mesh is never 0). Otherwise a later byte-identical RegisterSubmesh
        // would hit the dedup fast-path (contentHash match) and return THIS empty
        // tombstone without re-uploading — a permanently invisible mesh. With the
        // sentinel, re-registration takes the content-changed re-upload path and heals.
        entry.contentHash     = 0;
        entry.uploadSeq       = 0;
        entry.bucketKey       = VertexAttributeFlags::None;
        entry.indexCount      = 0;
        entry.corePoolIndex   = kInvalidMeshGPUPoolIndex;
        entry.indexPoolIndex  = kInvalidMeshGPUPoolIndex;
        entry.tangentPoolIndex = kInvalidMeshGPUPoolIndex;
        entry.colorPoolIndex  = kInvalidMeshGPUPoolIndex;
        entry.uv1PoolIndex    = kInvalidMeshGPUPoolIndex;
        entry.jointsPoolIndex = kInvalidMeshGPUPoolIndex;
        entry.weightsPoolIndex = kInvalidMeshGPUPoolIndex;
        entry.joints1PoolIndex = kInvalidMeshGPUPoolIndex;
        entry.weights1PoolIndex = kInvalidMeshGPUPoolIndex;
        entry.extraUvPoolIndex.fill(kInvalidMeshGPUPoolIndex);
        // The stamp is cleared already, so no residency change marks this entry change.
        MarkRowsChanged();
        ++report.Tombstoned;
    };

    // Iterate the dedup map: it holds every registered (key -> handle), and the key
    // carries the (assetGuid, submeshIndex) an asset re-upload needs. UploadMesh
    // touches only m_Buckets + m_Device, so mutating entries in place here is safe.
    for (const auto& [key, handle] : m_KeyToHandle)
    {
        Handle raw(static_cast<Detail::HandleType>(handle));
        MeshGPUEntry* entry = m_Entries.Get(raw);
        if (!entry)
            continue;
        ++report.EntriesTotal;

        // Resolve the CPU source. The caller's lookup is authoritative (asset-backed
        // geometry per M1, or an identity-regenerated built-in); a retained picking
        // mirror (procedural-with-picking) is the fallback.
        const MeshGPUCpuSource looked = sourceLookup ? sourceLookup(key) : MeshGPUCpuSource{};
        const Mesh* source = looked.Geometry;
        const MeshGPUSourceOrigin origin = source ? looked.Origin : MeshGPUSourceOrigin::None;
        // Tracked separately from `origin`: the mirror fallback is the registry's own
        // decision, not something the lookup reported. Inferring it from Origin::None
        // would let a lookup that returned geometry without setting Origin be counted
        // as a mirror restore it never was.
        bool fromCpuMirror = false;
        if (!source && entry->cpuMesh)
        {
            source = entry->cpuMesh.get();
            fromCpuMirror = true;
        }

        if (!source)
        {
            tombstone(*entry);
            continue;
        }

        // Preserve the surviving entry's identity across the re-upload: the
        // GPUScene mesh-row index (F9) and the picking mirror. Keep a strong ref to
        // the mirror so it outlives the UploadMesh read when it IS the source.
        //
        // The content hash may only be carried over when the source IS the original
        // geometry. A regenerated source is the identity's DEFAULT geometry, which is
        // not necessarily what was registered — `RegisterSubmesh` supports re-uploading
        // different content under an existing key. Carrying the old hash onto default
        // geometry would make the entry unhealable: a later re-registration of the real
        // geometry hashes to the retained value and takes the dedup fast path, so it
        // never re-uploads. Hash what was actually uploaded instead.
        const uint32_t oldGpuMeshIndex = entry->gpuMeshIndex;
        std::shared_ptr<const Mesh> keepCpuMesh = entry->cpuMesh;
        const bool sourceIsOriginal = (origin != MeshGPUSourceOrigin::Generated);
        const uint64_t keepContentHash =
            sourceIsOriginal ? entry->contentHash : ComputeMeshContentHash(*source);

        MeshGPUEntry fresh = UploadMesh(*source);
        if (fresh.bucketKey == VertexAttributeFlags::None || fresh.indexCount == 0)
        {
            // Upload failed (pool creation OOM) — degrade to a tombstone rather than
            // commit a half-built entry that would draw a garbage range.
            tombstone(*entry);
            continue;
        }
        fresh.cpuMesh     = std::move(keepCpuMesh);
        fresh.contentHash = keepContentHash;
        fresh.FollowMaterial = entry->FollowMaterial;
        fresh.FollowMaterialKept = entry->FollowMaterialKept;
        fresh.poseReach = entry->poseReach;
        fresh.PoseReachWritten = entry->PoseReachWritten;

        // Restore the GPUScene row IN PLACE at its original index so GPUInstance
        // .meshIndex references stay valid (F9). AddMesh only when the entry had no
        // row before (indexCount was 0 at first upload but is non-zero now).
        if (m_GPUScene && oldGpuMeshIndex != ~0u)
        {
            m_GPUScene->UpdateMesh(oldGpuMeshIndex, BuildGpuMeshRow(fresh, m_LodSelectionMode));
            fresh.gpuMeshIndex = oldGpuMeshIndex;
            ++report.GpuRowsPreserved;
        }
        else if (m_GPUScene)
        {
            fresh.gpuMeshIndex = m_GPUScene->AddMesh(BuildGpuMeshRow(fresh, m_LodSelectionMode));
        }
        else
        {
            fresh.gpuMeshIndex = oldGpuMeshIndex; // no GPUScene wired (~0u)
        }

        assert((oldGpuMeshIndex == ~0u || fresh.gpuMeshIndex == oldGpuMeshIndex) &&
               "MeshGPURegistry re-provision must preserve the GPUScene mesh-row index (F9)");

        *entry = std::move(fresh);
        if (fromCpuMirror)
        {
            ++report.RestoredFromCpuMesh;
        }
        else
        {
            switch (origin)
            {
            case MeshGPUSourceOrigin::Asset:     ++report.RestoredFromAsset; break;
            case MeshGPUSourceOrigin::Generated: ++report.RestoredFromGenerated; break;
            case MeshGPUSourceOrigin::None:
                assert(false && "a restored entry must report where its geometry came from");
                break;
            }
        }
    }

    // A derived row shares its source's buffers: it takes the source's new or tombstoned geometry.
    std::vector<MeshGPUHandle> sources;
    for (const DerivedRow& derived : m_DerivedRows)
        if (std::find(sources.begin(), sources.end(), derived.Source) == sources.end())
            sources.push_back(derived.Source);
    for (const MeshGPUHandle source : sources)
        RefreshDerivedRows(source);

    // The loop re-uploaded or tombstoned entries after the revision moved above, so a reader that cached
    // during the loop (in a source lookup) must see a new revision now.
    MarkRowsChanged();
    return report;
}

ScopedSubscription MeshGPURegistry::SubscribeReload(ReloadCallback callback)
{
    if (!callback)
        return {};
    auto subscriber = std::make_shared<ReloadSubscriber>();
    subscriber->Callback = std::make_shared<ReloadCallback>(std::move(callback));
    ReloadSubscriberBlock* block = m_ReloadSubscribers.get();
    // Construct the (potentially allocating) subscription before publishing.
    ScopedSubscription subscription(m_ReloadSubscribers,
                                    [block, weak = std::weak_ptr<ReloadSubscriber>(subscriber)]
                                    {
                                        std::shared_ptr<ReloadCallback> retired;
                                        if (auto entry = weak.lock())
                                        {
                                            std::lock_guard<std::mutex> lock(block->Mutex);
                                            retired = std::move(entry->Callback);
                                        }
                                        // Destroy user captures outside the block mutex, including Reset
                                        // of another subscription. An executing call owns a separate ref.
                                    });
    {
        std::lock_guard<std::mutex> lock(block->Mutex);
        auto next = std::make_shared<ReloadSubscriberBlock::Snapshot>();
        if (block->Subscribers)
        {
            next->reserve(block->Subscribers->size() + 1);
            for (const auto& entry : *block->Subscribers)
                if (entry->Callback)
                    next->push_back(entry);
        }
        next->push_back(std::move(subscriber));
        block->Subscribers = std::move(next);
    }
    return subscription;
}

void MeshGPURegistry::NoteChange(const GUID& assetGuid, MeshGPUHandle mesh)
{
    const uint64_t change = m_ChangeCount.load(std::memory_order_relaxed);
    m_Changes[change % kRetainedChanges] = {assetGuid, mesh};
    m_ChangeCount.store(change + 1u, std::memory_order_release);
}

void MeshGPURegistry::NoteFollowChange(const GUID& assetGuid, MeshGPUHandle mesh)
{
    NoteChange(assetGuid, mesh);
    for (auto key = m_MorphedCopies.begin(); key != m_MorphedCopies.end();)
    {
        const auto found = m_KeyToHandle.find(*key);
        if (found == m_KeyToHandle.end())
        {
            key = m_MorphedCopies.erase(key);
            continue;
        }
        const MeshGPUEntry* copy = m_Entries.Get(Handle(static_cast<Detail::HandleType>(found->second)));
        if (copy && copy->MorphSource == mesh)
            NoteChange(key->assetGuid, found->second);
        ++key;
    }
}

bool MeshGPURegistry::ReadChangesSince(uint64_t& cursor, std::vector<MeshGPUChange>& out) const
{
    TableScope scope(*this);
    out.clear();
    const uint64_t end = m_ChangeCount.load(std::memory_order_relaxed);
    const uint64_t first = std::exchange(cursor, end);
    if (first > end || end - first > kRetainedChanges)
        return false;
    for (uint64_t change = first; change < end; ++change)
        out.push_back(m_Changes[change % kRetainedChanges]);
    return true;
}

void MeshGPURegistry::NotifyUnregister(const GUID& assetGuid)
{
    if (m_DeferChangeEvents)
        return;
    const auto block = m_ReloadSubscribers;
    std::shared_ptr<const ReloadSubscriberBlock::Snapshot> snapshot;
    {
        std::lock_guard<std::mutex> lock(block->Mutex);
        snapshot = block->Subscribers;
    }
    if (!snapshot)
        return;
    for (const auto& entry : *snapshot)
    {
        std::shared_ptr<ReloadCallback> callback;
        {
            std::lock_guard<std::mutex> lock(block->Mutex);
            callback = entry->Callback;
        }
        if (!callback)
            continue;
        try
        {
            (*callback)(assetGuid);
        }
        catch (...)
        {
            // This is post-commit invalidation, not a veto. Even diagnostics
            // must not prevent the remaining cache owners from observing it.
            try
            {
                Logger::Log::Error("MeshGPURegistry: mesh-change subscriber threw");
            }
            catch (...)
            {
            }
        }
    }
}

// ---- Private helpers ----

MeshGPUEntry MeshGPURegistry::UploadMesh(const Mesh& mesh, bool* outCpuGeometryValid,
                                         const MeshGPUEntry* indexSource)
{
    if (outCpuGeometryValid)
        *outCpuGeometryValid = false;

    AssetDbProfiler::StageScope profileScope(AssetDbProfiler::IsOnMainThread()
        ? AssetDbProfiler::Bucket::UploadMeshMain
        : AssetDbProfiler::Bucket::UploadMeshWorker);

    MeshGPUEntry entry{};

    if (mesh.Vertices.empty())
        return entry;

    static_assert(MeshGPUEntry::kMaxEntryLODs == MeshLODConfig::kMaxChainLODs);
    const MeshLODGeometry geometry = ResolveMeshLODGeometry(mesh);
    if (geometry.Issue != MeshLODGeometryIssue::None) {
        const char* reason = "";
        switch (geometry.Issue) {
        case MeshLODGeometryIssue::InvalidBaseBounds: reason = "invalid LOD0 bounds"; break;
        case MeshLODGeometryIssue::UnsupportedStreams: reason = "unsupported per-LOD attribute streams"; break;
        case MeshLODGeometryIssue::InvalidLowerGeometry: reason = "invalid lower-level positions or indices"; break;
        case MeshLODGeometryIssue::EmptyLevel: reason = "empty level terminates the LOD chain"; break;
        case MeshLODGeometryIssue::None: break;
        }
        Logger::Log::Warning("MeshGPURegistry: mesh '{}': {}; admitted {} levels.",
            mesh.Name, reason, geometry.LevelCount);
    }
    const VertexAttributeFlags flags = MeshVertexFlags(mesh, geometry);
    if (flags == VertexAttributeFlags::None)
        return entry;
    if (outCpuGeometryValid)
        *outCpuGeometryValid = true;

    entry.vertexFlags = flags;
    entry.topology = ToRenderingTopology(mesh.PrimitiveTopology);

    if (!m_Device)
    {
        entry.bounds = geometry.Bounds;
        entry.lodReferenceRadius = geometry.ReferenceBounds.Radius();
        const auto& referenceExtent = geometry.ReferenceBounds.halfExtents;
        entry.lodReferenceMaxExtent =
            2.0f * std::max({referenceExtent.x, referenceExtent.y, referenceExtent.z});
        return entry;
    }

    if (mesh.HasColor0() && !HasFlag(flags, VertexAttributeFlags::HasColor))
    {
        Logger::Log::Warning(
            "MeshGPURegistry: mesh '{}' has a non-finite vertex color stream; uploading it "
            "without vertex colors, so shading reads the default white.", mesh.Name);
    }

    const uint32_t baseVertCount = static_cast<uint32_t>(mesh.Vertices.size());
    const uint32_t coreStride    = CoreVertexStride(flags);

    // --- Per-LOD own-vertex plan (Phase C1; generated shells ride it too) ---
    // A non-empty ExtraLODVertices[k-1] marks LOD k as own-vertex: it carries
    // its OWN vertices and ExtraLODs[k-1] indexes them LOD-locally. Own blocks
    // are concatenated after LOD0's block in the core VB and each records a
    // RELATIVE vertex offset; index-only levels leave the offset 0 and share
    // LOD0's block, exactly as before. Producers: artist-authored chains
    // (AuthoredLodImport) and generated attribute-honest sloppy shells — the
    // upload mechanics are identical; only threshold PROVENANCE differs
    // (mesh.HasAuthoredLODs(), the explicit flag).
    const uint32_t lodCount = geometry.LevelCount;
    const bool hasColour = HasFlag(flags, VertexAttributeFlags::HasColor);
    const bool hasTangent = HasFlag(flags, VertexAttributeFlags::HasTangent);

    // The vertex blocks in upload order: LOD0's block, then the block of each own-vertex level.
    std::array<UploadVertexBlock, MeshGPUEntry::kMaxEntryLODs> vertexBlocks{};
    uint32_t vertexBlockCount = 0;
    vertexBlocks[vertexBlockCount++] = {mesh.Vertices,
                                        hasColour ? std::span<const float>(mesh.Color0) : std::span<const float>()};

    uint32_t lodVertexOffset[MeshGPUEntry::kMaxEntryLODs] = {}; // relative, in vertices
    uint32_t maxLevelVertCount = baseVertCount; // for the per-LOD u16/u32 decision
    uint32_t vertCount = baseVertCount;
    // The joints, weights and UV1..UV7 of each own-vertex level, in upload order.
    std::array<const MeshLevelStreams*, MeshGPUEntry::kMaxEntryLODs> levelStreams{};
    uint32_t levelStreamCount = 0;
    for (uint32_t k = 1; k < lodCount && k <= mesh.ExtraLODVertices.size(); ++k)
    {
        const auto& block = mesh.ExtraLODVertices[k - 1u];
        if (block.empty())
            continue; // index-only level: lodVertexOffset[k] stays 0 (shares LOD0).
        lodVertexOffset[k] = vertCount;
        maxLevelVertCount = std::max(maxLevelVertCount, static_cast<uint32_t>(block.size()));
        vertCount += static_cast<uint32_t>(block.size());
        const std::span<const float> blockColours =
            hasColour ? std::span<const float>(mesh.ExtraLODColor0[k - 1u]) : std::span<const float>();
        assert(vertexBlockCount < vertexBlocks.size() && "an upload has at most one vertex block per LOD level");
        vertexBlocks[vertexBlockCount++] = {block, blockColours};
        if (mesh.CarriesLevelStreams())
            levelStreams[levelStreamCount++] = &mesh.ExtraLODStreams[k - 1u];
    }

    const size_t coreBytes = static_cast<size_t>(vertCount) * coreStride;
    // Index width keys on the MAX PER-LEVEL vertex count, not the concatenated
    // total: own-vertex indices are LOD-local (bounded by their own block) and
    // index-only levels address LOD0's block, so no index value can exceed the
    // largest single level. Without own blocks this reduces to
    // (baseVertCount <= 65535), byte-identical to before. The base vertexOffset
    // is a separate int32 in the draw command and never narrows with the index
    // width.
    const bool     use16Indices = (maxLevelVertCount <= 65535u);
    const uint32_t indexStride  = use16Indices ? 2u : 4u;
    const uint32_t indexType =
        static_cast<uint32_t>(use16Indices ? IndexType::Uint16 : IndexType::Uint32);
    // The range is bound with the entry's bucket, so the source must be in the bucket that this mesh gets.
    const bool sharesIndices = indexSource && indexSource->bucketKey == flags &&
                               indexSource->indexType == indexType && indexSource->lodCount == lodCount &&
                               IsFlushResident(*indexSource);

    // Staging for the streams built below. UpdateBuffer copies each one before it returns.
    Memory::ScratchScope scratch;

    // --- Build core interleaved data (pos + normal + uv0), tangents and chain colours in one pass ---
    // Only a chain with own-vertex blocks stages its colours; LOD0 alone uploads mesh.Color0 as it is.
    // The core stream is raw memory: the loop writes every byte of it.
    std::byte* const coreData = static_cast<std::byte*>(scratch.Allocate(coreBytes, alignof(float)));
    const std::span<float> tangents =
        hasTangent ? scratch.AllocateArrayForOverwrite<float>(static_cast<size_t>(vertCount) * 4u) : std::span<float>();
    const std::span<float> chainColours = hasColour && vertexBlockCount > 1u
        ? scratch.AllocateArrayForOverwrite<float>(static_cast<size_t>(vertCount) * 4u)
        : std::span<float>();
    std::byte* coreDst = coreData;
    size_t vertexIndex = 0;
    for (const UploadVertexBlock& block : std::span(vertexBlocks.data(), vertexBlockCount))
    {
        if (!chainColours.empty())
            std::copy(block.Colours.begin(), block.Colours.end(), chainColours.data() + vertexIndex * 4u);
        for (const Vertex& vertex : block.Vertices)
        {
            std::memcpy(coreDst, vertex.Position, sizeof(vertex.Position));
            coreDst += sizeof(vertex.Position);
            std::memcpy(coreDst, vertex.Normal, sizeof(vertex.Normal));
            coreDst += sizeof(vertex.Normal);
            std::memcpy(coreDst, vertex.TexCoords, sizeof(vertex.TexCoords));
            coreDst += sizeof(vertex.TexCoords);
            if (hasTangent)
                std::memcpy(&tangents[vertexIndex * 4u], vertex.Tangent, sizeof(vertex.Tangent));
            ++vertexIndex;
        }
    }
    const float* colours = chainColours.empty() ? mesh.Color0.data() : chainColours.data();
    const size_t tBytes = tangents.size_bytes();

    // --- Build index data: all LODs concatenated into one allocation ---
    // Generated LODs share the vertex buffer (meshopt reuses indices); authored
    // LODs index their own concatenated block via lodVertexOffset above. Either
    // way we pack LOD0..N contiguously and record each level's local offset/count.
    uint32_t lodLocalOffset[MeshGPUEntry::kMaxEntryLODs] = {}; // in indices
    uint32_t lodCounts[MeshGPUEntry::kMaxEntryLODs]      = {};
    size_t   totalIndices = 0;
    for (uint32_t k = 0; k < lodCount; ++k)
    {
        lodLocalOffset[k] = static_cast<uint32_t>(totalIndices);
        lodCounts[k]      = static_cast<uint32_t>(mesh.LODIndices(k).size());
        totalIndices += lodCounts[k];
    }

    const void* ibSrc;
    size_t      ibBytes;
    if (sharesIndices)
    {
        ibSrc   = nullptr; // the indices are on the GPU already
        ibBytes = 0;
    }
    else if (use16Indices)
    {
        // Pad to an even index count so the upload size is a multiple of 4 (see
        // kIndexUploadAlignmentBytes). The pad index is outside every LOD's count
        // and is never drawn.
        const std::span<uint16_t> indices16 =
            scratch.AllocateArrayForOverwrite<uint16_t>(totalIndices + totalIndices % 2u);
        size_t w = 0;
        for (uint32_t k = 0; k < lodCount; ++k)
            for (uint32 idx : mesh.LODIndices(k))
                indices16[w++] = static_cast<uint16_t>(idx);
        if (w < indices16.size())
            indices16[w] = 0u;
        ibSrc   = indices16.data();
        ibBytes = indices16.size_bytes();
    }
    else
    {
        const std::span<uint32_t> indices32 = scratch.AllocateArrayForOverwrite<uint32_t>(totalIndices);
        size_t w = 0;
        for (uint32_t k = 0; k < lodCount; ++k)
        {
            const auto& src = mesh.LODIndices(k);
            std::memcpy(indices32.data() + w, src.data(), src.size() * sizeof(uint32_t));
            w += src.size();
        }
        ibSrc   = indices32.data();
        ibBytes = indices32.size_bytes();
    }

    // --- Optional streams the upload copies from the mesh as they are ---
    const size_t cBytes = HasFlag(flags, VertexAttributeFlags::HasColor)
                              ? static_cast<size_t>(vertCount) * 4u * sizeof(float) : 0;
    // Each stream holds LOD0's values, then each own-vertex level's, as the core stream does.
    const std::span<const MeshLevelStreams* const> ownLevels(levelStreams.data(), levelStreamCount);
    const std::span<const float> uv1 = HasFlag(flags, VertexAttributeFlags::HasUV1)
        ? ChainStream(mesh.TexCoords1, ownLevels, LevelTexCoords1, 0u, scratch) : std::span<const float>();
    const std::span<const uint16> joints0 = HasFlag(flags, VertexAttributeFlags::HasJoints)
        ? ChainStream(mesh.Joints0, ownLevels, LevelJoints0, 0u, scratch) : std::span<const uint16>();
    const std::span<const float> weights0 = HasFlag(flags, VertexAttributeFlags::HasWeights)
        ? ChainStream(mesh.Weights0, ownLevels, LevelWeights0, 0u, scratch) : std::span<const float>();
    const std::span<const uint16> joints1 = HasFlag(flags, VertexAttributeFlags::HasJoints1)
        ? ChainStream(mesh.Joints1, ownLevels, LevelJoints1, 0u, scratch) : std::span<const uint16>();
    const std::span<const float> weights1 = HasFlag(flags, VertexAttributeFlags::HasWeights1)
        ? ChainStream(mesh.Weights1, ownLevels, LevelWeights1, 0u, scratch) : std::span<const float>();
    std::array<std::span<const float>, 6> extraUv{};
    for (size_t i = 0; i < extraUv.size(); ++i)
    {
        if (HasFlag(flags, kExtraUvFlags[i]) && i < mesh.ExtraTexCoords.size())
            extraUv[i] = ChainStream(mesh.ExtraTexCoords[i], ownLevels, LevelExtraTexCoords, i, scratch);
    }
    const size_t uv1Bytes = uv1.size_bytes();
    const size_t jBytes = joints0.size_bytes();
    const size_t wBytes = weights0.size_bytes();
    const size_t j1Bytes = joints1.size_bytes();
    const size_t w1Bytes = weights1.size_bytes();
    std::array<size_t, 6> extraUvBytes{};
    for (size_t i = 0; i < extraUvBytes.size(); ++i)
        extraUvBytes[i] = extraUv[i].size_bytes();

    // --- Allocate bucket ranges (append sibling pools on overflow) ---
    MeshGPUBucket& bucket = GetOrCreateBucket(flags);

    auto allocateStream = [&](std::vector<MeshGPUStreamPool>& pools,
                              MeshPoolSizes sizes,
                              uint32_t stride,
                              size_t srcBytes,
                              const char* debugName,
                              Memory::RangeAllocator::Allocation& outAlloc,
                              uint32_t& outPoolIndex) -> bool
    {
        outAlloc = {};
        outPoolIndex = kInvalidMeshGPUPoolIndex;
        if (srcBytes == 0)
            return true;

        for (uint32_t i = 0; i < static_cast<uint32_t>(pools.size()); ++i)
        {
            Memory::RangeAllocator::Allocation alloc = AllocateInPool(pools[i], srcBytes);
            if (alloc.IsValid())
            {
                outAlloc = alloc;
                outPoolIndex = i;
                return true;
            }
        }

        const uint64_t capacity = NextPoolCapacity(pools, sizes, srcBytes, stride);
        if (!CreateBucketStreamPool(pools, capacity, stride, debugName, /*storageReadable=*/false))
        {
            Logger::Log::Warning(
                "MeshGPURegistry: failed to create sibling pool '{}' (capacity={} bytes) for mesh flags={:x}.",
                debugName ? debugName : "<unnamed>",
                static_cast<unsigned long long>(capacity),
                static_cast<uint32_t>(flags));
            return false;
        }

        MeshGPUStreamPool& pool = pools.back();
        Memory::RangeAllocator::Allocation alloc = AllocateInPool(pool, srcBytes);
        if (!alloc.IsValid())
        {
            Logger::Log::Warning(
                "MeshGPURegistry: newly-created sibling pool '{}' could not satisfy {} bytes (capacity={} bytes).",
                debugName ? debugName : "<unnamed>",
                static_cast<unsigned long long>(srcBytes),
                static_cast<unsigned long long>(pool.capacityBytes));
            return false;
        }

        outAlloc = alloc;
        outPoolIndex = static_cast<uint32_t>(pools.size() - 1u);
        return true;
    };

    auto freeStream = [](std::vector<MeshGPUStreamPool>& pools,
                         uint32_t poolIndex,
                         Memory::RangeAllocator::Allocation alloc)
    {
        if (!alloc.IsValid())
            return;
        if (MeshGPUStreamPool* pool = GetPool(pools, poolIndex))
            pool->allocator->Free(alloc);
    };

    Memory::RangeAllocator::Allocation coreSub{}, indexSub{}, tangentSub{}, colorSub{}, uv1Sub{}, jointsSub{}, weightsSub{}, joints1Sub{}, weights1Sub{};
    std::array<Memory::RangeAllocator::Allocation, 6> extraUvSub{};
    uint32_t corePoolIndex = kInvalidMeshGPUPoolIndex;
    uint32_t indexPoolIndex = kInvalidMeshGPUPoolIndex;
    uint32_t tangentPoolIndex = kInvalidMeshGPUPoolIndex;
    uint32_t colorPoolIndex = kInvalidMeshGPUPoolIndex;
    uint32_t uv1PoolIndex = kInvalidMeshGPUPoolIndex;
    uint32_t jointsPoolIndex = kInvalidMeshGPUPoolIndex;
    uint32_t weightsPoolIndex = kInvalidMeshGPUPoolIndex;
    uint32_t joints1PoolIndex = kInvalidMeshGPUPoolIndex;
    uint32_t weights1PoolIndex = kInvalidMeshGPUPoolIndex;
    std::array<uint32_t, 6> extraUvPoolIndex{
        kInvalidMeshGPUPoolIndex,
        kInvalidMeshGPUPoolIndex,
        kInvalidMeshGPUPoolIndex,
        kInvalidMeshGPUPoolIndex,
        kInvalidMeshGPUPoolIndex,
        kInvalidMeshGPUPoolIndex};

    struct VertexStreamRequest
    {
        std::vector<MeshGPUStreamPool>* pools = nullptr;
        uint32_t stride = 1;
        size_t bytes = 0;
        const char* debugName = nullptr;
        bool storageReadable = false;
        Memory::RangeAllocator::Allocation* alloc = nullptr;
        uint32_t* poolIndex = nullptr;
    };

    std::array<VertexStreamRequest, kMaxVertexStreams> vertexStreamSlots{};
    size_t vertexStreamCount = 0;
    auto addVertexStream = [&](std::vector<MeshGPUStreamPool>& pools,
                               uint32_t stride,
                               size_t bytes,
                               const char* debugName,
                               bool storageReadable,
                               Memory::RangeAllocator::Allocation& alloc,
                               uint32_t& poolIndex)
    {
        if (bytes == 0)
            return;
        assert(vertexStreamCount < kMaxVertexStreams && "kMaxVertexStreams must count every vertex stream an upload can write");
        vertexStreamSlots[vertexStreamCount++] = VertexStreamRequest{
            &pools, stride, bytes, debugName, storageReadable, &alloc, &poolIndex};
    };

    addVertexStream(bucket.corePools, coreStride,
                    coreBytes, "MeshGPU.Bucket.CoreVB", /*storageReadable=*/true,
                    coreSub, corePoolIndex);
    addVertexStream(bucket.tangentPools, 16u,
                    tBytes, "MeshGPU.Bucket.TangentVB", /*storageReadable=*/false,
                    tangentSub, tangentPoolIndex);
    addVertexStream(bucket.colorPools, 16u,
                    cBytes, "MeshGPU.Bucket.ColorVB", /*storageReadable=*/false,
                    colorSub, colorPoolIndex);
    addVertexStream(bucket.uv1Pools, 8u,
                    uv1Bytes, "MeshGPU.Bucket.UV1VB", /*storageReadable=*/false,
                    uv1Sub, uv1PoolIndex);
    addVertexStream(bucket.jointsPools, 8u,
                    jBytes, "MeshGPU.Bucket.JointsVB", /*storageReadable=*/true,
                    jointsSub, jointsPoolIndex);
    addVertexStream(bucket.weightsPools, 16u,
                    wBytes, "MeshGPU.Bucket.WeightsVB", /*storageReadable=*/true,
                    weightsSub, weightsPoolIndex);
    addVertexStream(bucket.joints1Pools, 8u,
                    j1Bytes, "MeshGPU.Bucket.Joints1VB", /*storageReadable=*/true,
                    joints1Sub, joints1PoolIndex);
    addVertexStream(bucket.weights1Pools, 16u,
                    w1Bytes, "MeshGPU.Bucket.Weights1VB", /*storageReadable=*/true,
                    weights1Sub, weights1PoolIndex);
    for (size_t i = 0; i < extraUvBytes.size(); ++i)
        addVertexStream(bucket.extraUvPools[i], 8u,
                        extraUvBytes[i], kExtraUvDebugNames[i], /*storageReadable=*/false,
                        extraUvSub[i], extraUvPoolIndex[i]);
    const std::span<VertexStreamRequest> vertexStreams(vertexStreamSlots.data(), vertexStreamCount);

    auto clearVertexAllocations = [&]()
    {
        for (auto& stream : vertexStreams)
        {
            freeStream(*stream.pools, *stream.poolIndex, *stream.alloc);
            *stream.alloc = {};
            *stream.poolIndex = kInvalidMeshGPUPoolIndex;
        }
    };

    auto tryAllocateVertexGroup = [&](uint32_t groupIndex) -> bool
    {
        uint64_t vertexOffset = std::numeric_limits<uint64_t>::max();
        for (auto& stream : vertexStreams)
        {
            if (!stream.pools || groupIndex >= static_cast<uint32_t>(stream.pools->size()))
            {
                clearVertexAllocations();
                return false;
            }

            MeshGPUStreamPool& pool = (*stream.pools)[groupIndex];
            Memory::RangeAllocator::Allocation alloc = AllocateInPool(pool, stream.bytes);
            if (!alloc.IsValid())
            {
                clearVertexAllocations();
                return false;
            }

            *stream.alloc = alloc;
            *stream.poolIndex = groupIndex;

            const uint64_t streamVertexOffset = alloc.Offset / stream.stride;
            if (vertexOffset == std::numeric_limits<uint64_t>::max())
                vertexOffset = streamVertexOffset;
            else if (vertexOffset != streamVertexOffset)
            {
                clearVertexAllocations();
                return false;
            }
        }
        return true;
    };

    bool vertexAllocated = false;
    const uint32_t existingVertexGroupCount = static_cast<uint32_t>(bucket.corePools.size());
    for (uint32_t groupIndex = 0; groupIndex < existingVertexGroupCount; ++groupIndex)
    {
        if (tryAllocateVertexGroup(groupIndex))
        {
            vertexAllocated = true;
            break;
        }
    }

    if (!vertexAllocated)
    {
        const uint32_t newGroupIndex = static_cast<uint32_t>(bucket.corePools.size());
        // Halve the first group for wide layouts only if two meshes the size of this upload still fit.
        uint64_t firstVertices = kVertexPoolSizes.First;
        if (newGroupIndex == 0 && vertCount <= kVertexPoolSizes.First / 4u)
        {
            uint32_t bytesPerVertex = 0;
            for (const auto& stream : vertexStreams)
                bytesPerVertex += stream.stride;
            if (bytesPerVertex >= kWideVertexBytes)
                firstVertices /= 2u;
        }

        bool createdGroup = true;
        // The streams whose pool this group created: the first createdStreamCount of vertexStreams.
        size_t createdStreamCount = 0;
        for (auto& stream : vertexStreams)
        {
            if (!stream.pools || stream.pools->size() != newGroupIndex)
            {
                Logger::Log::Warning(
                    "MeshGPURegistry: vertex stream pool group mismatch for '{}' (expected group {}).",
                    stream.debugName ? stream.debugName : "<unnamed>",
                    newGroupIndex);
                createdGroup = false;
                break;
            }

            const MeshPoolSizes sizes{firstVertices * stream.stride, kVertexPoolSizes.Largest * stream.stride};
            const uint64_t capacity = NextPoolCapacity(*stream.pools, sizes, stream.bytes, stream.stride);
            if (!CreateBucketStreamPool(*stream.pools, capacity, stream.stride, stream.debugName,
                                        stream.storageReadable))
            {
                Logger::Log::Warning(
                    "MeshGPURegistry: failed to create vertex sibling pool '{}' (capacity={} bytes) for mesh flags={:x}.",
                    stream.debugName ? stream.debugName : "<unnamed>",
                    static_cast<unsigned long long>(capacity),
                    static_cast<uint32_t>(flags));
                createdGroup = false;
                break;
            }
            ++createdStreamCount;
        }

        if (!createdGroup)
        {
            for (VertexStreamRequest& stream : vertexStreams.first(createdStreamCount))
            {
                if (!stream.pools || stream.pools->size() <= newGroupIndex)
                    continue;
                MeshGPUStreamPool& pool = (*stream.pools)[newGroupIndex];
                if (pool.buffer.IsValid())
                    m_Device->DestroyBuffer(pool.buffer);
                stream.pools->pop_back();
            }
        }

        vertexAllocated = createdGroup && tryAllocateVertexGroup(newGroupIndex);
    }

    auto& indexPools = use16Indices ? bucket.ib16Pools : bucket.ib32Pools;
    bool allocated = vertexAllocated;
    // The index pool aligns to the WebGPU upload alignment, not the raw index
    // stride: firstIndex still divides by indexStride below, and 4 is a multiple
    // of both stride widths, so the derived firstIndex is unchanged in value.
    const uint32_t indexPoolAlignment = std::max(indexStride, kIndexUploadAlignmentBytes);
    allocated = allocated && allocateStream(indexPools, kIndexPoolSizes, indexPoolAlignment,
                                            ibBytes, use16Indices ? "MeshGPU.Bucket.IB16" : "MeshGPU.Bucket.IB32",
                                            indexSub, indexPoolIndex);

    // Give back every range allocated before the upload was abandoned. These
    // ranges were never written to GPU, so immediate Free is safe.
    auto releaseAllocations = [&]
    {
        freeStream(bucket.corePools, corePoolIndex, coreSub);
        freeStream(indexPools, indexPoolIndex, indexSub);
        freeStream(bucket.tangentPools, tangentPoolIndex, tangentSub);
        freeStream(bucket.colorPools, colorPoolIndex, colorSub);
        freeStream(bucket.uv1Pools, uv1PoolIndex, uv1Sub);
        freeStream(bucket.jointsPools, jointsPoolIndex, jointsSub);
        freeStream(bucket.weightsPools, weightsPoolIndex, weightsSub);
        freeStream(bucket.joints1Pools, joints1PoolIndex, joints1Sub);
        freeStream(bucket.weights1Pools, weights1PoolIndex, weights1Sub);
        for (size_t i = 0; i < extraUvSub.size(); ++i)
            freeStream(bucket.extraUvPools[i], extraUvPoolIndex[i], extraUvSub[i]);
    };

    if (!allocated)
    {
        releaseAllocations();
        Logger::Log::Warning(
            "MeshGPURegistry: failed to allocate bucket storage for mesh flags={:x}; mesh will not draw.",
            static_cast<uint32_t>(flags));
        return entry;
    }

    // Open the upload AFTER the allocations are secured and BEFORE the first
    // byte is written, so neither early return above can leave a slot open and
    // every stream write below is covered by a stamp that exists. A refused
    // mint degrades to exactly the failed-allocation state: no bytes written,
    // no bucket, uploadSeq 0, entry not drawable.
    const uint64_t uploadSeq = m_Residency.BeginUpload();
    if (uploadSeq == 0u)
    {
        releaseAllocations();
        Logger::Log::Warning(
            "MeshGPURegistry: upload window exhausted for mesh flags={:x}; mesh will not draw.",
            static_cast<uint32_t>(flags));
        return entry;
    }
    entry.uploadSeq = uploadSeq;

    // --- Commit ---
    if (sharesIndices)
    {
        indexSub = indexSource->indexSubAlloc;
        indexPoolIndex = indexSource->indexPoolIndex;
        ShareIndexRange(*indexSource);
    }
    entry.bucketKey = flags;
    entry.corePoolIndex = corePoolIndex;
    entry.indexPoolIndex = indexPoolIndex;
    entry.tangentPoolIndex = tangentPoolIndex;
    entry.colorPoolIndex = colorPoolIndex;
    entry.uv1PoolIndex = uv1PoolIndex;
    entry.jointsPoolIndex = jointsPoolIndex;
    entry.weightsPoolIndex = weightsPoolIndex;
    entry.joints1PoolIndex = joints1PoolIndex;
    entry.weights1PoolIndex = weights1PoolIndex;
    entry.extraUvPoolIndex = extraUvPoolIndex;

    auto updateStream = [&](std::vector<MeshGPUStreamPool>& pools,
                            uint32_t poolIndex,
                            Memory::RangeAllocator::Allocation alloc,
                            size_t size,
                            const void* data)
    {
        if (size == 0)
            return;
        MeshGPUStreamPool* pool = GetPool(pools, poolIndex);
        if (!pool || !pool->buffer.IsValid())
            return;
        m_Device->UpdateBuffer(pool->buffer, alloc.Offset, size, data);
    };

    updateStream(bucket.corePools, corePoolIndex, coreSub, coreBytes, coreData);
    updateStream(indexPools, indexPoolIndex, indexSub, ibBytes, ibSrc);
    updateStream(bucket.tangentPools, tangentPoolIndex, tangentSub, tBytes, tangents.data());
    updateStream(bucket.colorPools, colorPoolIndex, colorSub, cBytes, colours);
    updateStream(bucket.uv1Pools, uv1PoolIndex, uv1Sub, uv1Bytes, uv1.data());
    updateStream(bucket.jointsPools, jointsPoolIndex, jointsSub, jBytes, joints0.data());
    updateStream(bucket.weightsPools, weightsPoolIndex, weightsSub, wBytes, weights0.data());
    updateStream(bucket.joints1Pools, joints1PoolIndex, joints1Sub, j1Bytes, joints1.data());
    updateStream(bucket.weights1Pools, weights1PoolIndex, weights1Sub, w1Bytes, weights1.data());
    for (size_t i = 0; i < extraUvBytes.size(); ++i)
        updateStream(bucket.extraUvPools[i], extraUvPoolIndex[i], extraUvSub[i], extraUvBytes[i], extraUv[i].data());

    entry.coreSubAlloc    = coreSub;
    entry.indexSubAlloc   = indexSub;
    entry.tangentSubAlloc = tangentSub;
    entry.colorSubAlloc   = colorSub;
    entry.uv1SubAlloc     = uv1Sub;
    entry.jointsSubAlloc  = jointsSub;
    entry.weightsSubAlloc = weightsSub;
    entry.joints1SubAlloc  = joints1Sub;
    entry.weights1SubAlloc = weights1Sub;
    entry.extraUvSubAlloc  = extraUvSub;

    entry.vertexOffset = static_cast<uint32_t>(coreSub.Offset / coreStride);
    entry.firstIndex   = static_cast<uint32_t>(indexSub.Offset / indexStride);

    entry.indexType  = indexType;
    entry.indexCount = lodCounts[0];

    // Record per-LOD ranges relative to the index allocation base.
    for (uint32_t k = 0; k < lodCount; ++k)
    {
        entry.lodFirstIndex[k] = entry.firstIndex + lodLocalOffset[k];
        // Invariant (amendment #4): a level with no indices has no vertex block,
        // so its relative vertex offset must be 0 — the scatter's lodIndexCount==0
        // fallback then composes a correct LOD0 vertexOffset. Enforced here rather
        // than only asserted so it holds in every build config.
        entry.lodVertexOffset[k] = (lodCounts[k] != 0u) ? lodVertexOffset[k] : 0u;
    }
    WriteLevelSelection(entry, mesh, geometry);

    // Every write this upload owns has been ISSUED — which is residency for
    // host-visible pools, where the stream write IS the copy. Closing the
    // bracket is what makes the stamp read resident, and it is the last
    // statement on the only path that reaches here from the mint above.
    //
    // What the bracket does not promise: a stream whose pool is missing or
    // whose buffer is invalid is skipped by the writer above rather than
    // written, and the bracket still closes. For the core and index streams
    // that is caught downstream — the same missing pool makes their handles
    // unresolvable and the chokepoint refuses. An optional stream in that state
    // is a pre-existing pool bug this gate does not claim to cover.
    //
    // Deliberately an explicit call and NOT a scope guard: a guard would close
    // the stamp on an exit path that had written only some of the streams, and
    // a stamp that reads resident over partly-written storage is the exact
    // failure this gate exists to prevent. An abandoned path that leaks an open
    // slot instead keeps the entry undrawable — worse for the ring (a leaked
    // slot pins the base) but never wrong at the chokepoint.
    m_Residency.EndUpload(uploadSeq);
    return entry;
}

MeshGPUBucket& MeshGPURegistry::GetOrCreateBucket(MeshGPUBucketKey key)
{
    const uint32_t kkey = static_cast<uint32_t>(key);
    auto [it, inserted] = m_Buckets.try_emplace(kkey);
    if (inserted)
    {
        it->second.key             = key;
        it->second.coreStrideBytes = CoreVertexStride(key);
    }
    return it->second;
}

bool MeshGPURegistry::CreateBucketStreamPool(std::vector<MeshGPUStreamPool>& pools,
                                             uint64_t capacityBytes,
                                             uint64_t alignmentBytes,
                                             const char* debugName,
                                             bool storageReadable) const
{
    if (!m_Device || capacityBytes == 0)
        return false;

    BufferDesc desc{};
    desc.size        = capacityBytes;
    // Index pools carry "IB" in their debug name; every other pool is a vertex pool.
    const bool isIndex = (debugName && std::strstr(debugName, "IB") != nullptr);
    desc.usage       = static_cast<uint32_t>(isIndex ? BufferUsage::Index
                                                     : BufferUsage::Vertex);
    // Compute skinning (DDGI.SkinPositions) binds CoreVB and the joint/weight
    // pools as storage buffers on both the hardware and software lanes.
    if (storageReadable)
        desc.usage |= static_cast<uint32_t>(BufferUsage::Storage);
    // When ray query is available, pool VB/IB double as BLAS geometry input,
    // read in place via device address (position leads the binding-0
    // interleaved stream, so triangles read at suballocation offset + full
    // stride — no copies). Gated: the AS usage bit is invalid on devices
    // without VK_KHR_acceleration_structure enabled.
    if (m_Device->GetCapabilities().supportsRayQuery)
    {
        desc.usage |= static_cast<uint32_t>(BufferUsage::ShaderDeviceAddress
                                            | BufferUsage::AccelerationStructureBuildInput);
    }
    // Pool bytes are written once by the CPU and then re-read by the GPU for
    // every frame the mesh is visible — depth prepass, four shadow cascades and
    // the forward pass all re-fetch them — so the re-read bandwidth dominates
    // the write by orders of magnitude. That is the shape
    // UploadDeviceLocalPreferred names. The device decides whether it can honour
    // it (VulkanBufferResidency.h, DeviceLocalMemoryIsFullyHostWritable); where
    // it cannot, this resolves exactly as Upload did and the pool stays mapped
    // either way, so PersistentlyMapped below means the same thing in both arms.
    desc.memoryUsage = BufferMemoryUsage::UploadDeviceLocalPreferred;
    desc.flags       = BufferCreateFlags::PersistentlyMapped;
    desc.debugName   = debugName;

    BufferHandle h = m_Device->CreateBuffer(desc);
    if (!h.IsValid())
        return false;

    LogPoolMemoryResidency(h, debugName);

    MeshGPUStreamPool pool{};
    pool.buffer = h;
    pool.capacityBytes = capacityBytes;
    pool.alignmentBytes = alignmentBytes;
    pool.allocator = std::make_unique<Memory::RangeAllocator>(debugName ? debugName : "MeshGPU.Bucket",
                                                              Memory::Residency::Gpu, 1, capacityBytes,
                                                              kPoolInitialRanges);
    pools.push_back(std::move(pool));
    return true;
}

void MeshGPURegistry::LogPoolMemoryResidency(BufferHandle buffer, const char* debugName) const
{
    const IDevice::BufferMemoryResidency residency = m_Device->GetBufferMemoryResidency(buffer);
    if (!residency.reported)
        return;

    const bool isFirst = !m_FirstPoolMemoryResidency.has_value();
    if (!isFirst)
    {
        const IDevice::BufferMemoryResidency& first = *m_FirstPoolMemoryResidency;
        const bool matchesFirst = residency.deviceLocal == first.deviceLocal &&
                                  residency.hostVisible == first.hostVisible &&
                                  residency.hostCoherent == first.hostCoherent &&
                                  residency.heapIndex == first.heapIndex;
        if (matchesFirst)
            return;
    }

    constexpr double kBytesPerMiB = 1024.0 * 1024.0;
    Logger::Log::Info(
        "MeshGPURegistry pool '{}' memory: deviceLocal={} hostVisible={} hostCoherent={} "
        "heapIndex={} heapSize={:.0f} MiB{}",
        debugName ? debugName : "<unnamed>",
        residency.deviceLocal,
        residency.hostVisible,
        residency.hostCoherent,
        residency.heapIndex,
        static_cast<double>(residency.heapSizeBytes) / kBytesPerMiB,
        isFirst ? "" : " (differs from first pool)");

    if (isFirst)
        m_FirstPoolMemoryResidency = residency;
}

MeshGPURegistry::IndexRangeKey MeshGPURegistry::IndexRangeOf(const MeshGPUEntry& entry)
{
    return {entry.bucketKey, entry.indexType, entry.indexPoolIndex, entry.indexSubAlloc.Offset};
}

void MeshGPURegistry::ShareIndexRange(const MeshGPUEntry& source)
{
    uint32_t& entryCount = m_SharedIndexRanges.GetOrInsert(IndexRangeOf(source));
    entryCount = std::max(entryCount, 1u) + 1u; // the first share also counts the source
}

bool MeshGPURegistry::LeaveSharedIndexRange(const MeshGPUEntry& entry)
{
    const IndexRangeKey range = IndexRangeOf(entry);
    uint32_t* entryCount = m_SharedIndexRanges.Find(range);
    if (!entryCount)
        return false;
    if (--*entryCount == 1u)
        m_SharedIndexRanges.Erase(range);
    return true;
}

void MeshGPURegistry::ReleaseEntryToBucket(MeshGPUEntry& entry)
{
    // FIRST statement, above the bucket lookup, because that lookup returns
    // early for every bucketKey == None entry and for anything called after
    // m_Buckets.clear() — a cancel placed with the frees would silently skip
    // exactly the entries whose bytes are least trustworthy.
    //
    // Both halves are needed. CancelRecordsFor lets the ring base move past the
    // stamp; clearing the field is what stops the entry reading resident, since
    // a retired stamp has no outstanding obligation and so reads resident by
    // design. Between here and the next successful upload the entry is
    // findable, and it must not draw.
    m_Residency.CancelRecordsFor(entry.uploadSeq);
    entry.uploadSeq = 0u;

    auto it = m_Buckets.find(static_cast<uint32_t>(entry.bucketKey));
    if (it == m_Buckets.end())
        return;
    MeshGPUBucket& bucket = it->second;

    const uint64_t retire = m_CurrentFrameIndex + kRetireDelay;
    auto freeDeferred = [retire](std::vector<MeshGPUStreamPool>& pools,
                                 uint32_t poolIndex,
                                 Memory::RangeAllocator::Allocation& alloc)
    {
        if (!alloc.IsValid())
            return;
        if (MeshGPUStreamPool* pool = GetPool(pools, poolIndex))
        {
            pool->allocator->FreeAfter(alloc, retire);
            alloc = {};
        }
    };

    freeDeferred(bucket.corePools, entry.corePoolIndex, entry.coreSubAlloc);
    freeDeferred(bucket.tangentPools, entry.tangentPoolIndex, entry.tangentSubAlloc);
    freeDeferred(bucket.colorPools, entry.colorPoolIndex, entry.colorSubAlloc);
    freeDeferred(bucket.uv1Pools, entry.uv1PoolIndex, entry.uv1SubAlloc);
    freeDeferred(bucket.jointsPools, entry.jointsPoolIndex, entry.jointsSubAlloc);
    freeDeferred(bucket.weightsPools, entry.weightsPoolIndex, entry.weightsSubAlloc);
    freeDeferred(bucket.joints1Pools, entry.joints1PoolIndex, entry.joints1SubAlloc);
    freeDeferred(bucket.weights1Pools, entry.weights1PoolIndex, entry.weights1SubAlloc);
    for (size_t i = 0; i < entry.extraUvSubAlloc.size(); ++i)
        freeDeferred(bucket.extraUvPools[i], entry.extraUvPoolIndex[i], entry.extraUvSubAlloc[i]);
    if (entry.indexSubAlloc.IsValid() && LeaveSharedIndexRange(entry))
    {
        entry.indexSubAlloc = {};
    }
    else if (entry.indexSubAlloc.IsValid())
    {
        const bool use16 = (entry.indexType == static_cast<uint32_t>(IndexType::Uint16));
        freeDeferred(use16 ? bucket.ib16Pools : bucket.ib32Pools,
                     entry.indexPoolIndex,
                     entry.indexSubAlloc);
    }
}

OptionalStreamBinds CollectOptionalStreamBinds(VertexAttributeFlags drawVertexFlags,
                                               const MeshGPUEntryBindings& bindings)
{
    OptionalStreamBinds binds;
    if (HasFlag(drawVertexFlags, VertexAttributeFlags::HasTangent))
        binds.Items[binds.Count++] = {bindings.tangentVB, 1u};
    if (HasFlag(drawVertexFlags, VertexAttributeFlags::HasColor))
        binds.Items[binds.Count++] = {bindings.colorVB, 2u};
    if (HasFlag(drawVertexFlags, VertexAttributeFlags::HasUV1))
        binds.Items[binds.Count++] = {bindings.uv1VB, 3u};
    for (uint32_t i = 0; i < bindings.extraUvVB.size(); ++i)
    {
        const auto uvFlag = static_cast<VertexAttributeFlags>(static_cast<uint32_t>(VertexAttributeFlags::HasUV2) << i);
        if (HasFlag(drawVertexFlags, uvFlag))
            binds.Items[binds.Count++] = {bindings.extraUvVB[i], 8u + i};
    }
    return binds;
}

VertexAttributeFlags BoundStreamVertexFlags(const MeshGPUEntry& entry, const MeshGPUEntryBindings& bindings,
                                            bool ignoreVertexColor)
{
    VertexAttributeFlags flags = MaterialVertexFlags(entry.vertexFlags, ignoreVertexColor);
    if (!bindings.tangentVB.IsValid())
        flags &= ~VertexAttributeFlags::HasTangent;
    if (!bindings.colorVB.IsValid())
        flags &= ~VertexAttributeFlags::HasColor;
    if (!bindings.uv1VB.IsValid())
        flags &= ~VertexAttributeFlags::HasUV1;
    for (size_t i = 0; i < kExtraUvFlags.size(); ++i)
    {
        if (!bindings.extraUvVB[i].IsValid())
            flags &= ~kExtraUvFlags[i];
    }
    if (!bindings.jointsVB.IsValid())
        flags &= ~VertexAttributeFlags::HasJoints;
    if (!bindings.weightsVB.IsValid())
        flags &= ~VertexAttributeFlags::HasWeights;
    if (!bindings.joints1VB.IsValid())
        flags &= ~VertexAttributeFlags::HasJoints1;
    if (!bindings.weights1VB.IsValid())
        flags &= ~VertexAttributeFlags::HasWeights1;
    return flags;
}

VertexAttributeFlags MaterialVertexFlags(VertexAttributeFlags flags, bool ignoreVertexColor)
{
    return ignoreVertexColor ? flags & ~VertexAttributeFlags::HasColor : flags;
}

VertexAttributeFlags MeshVertexFlags(const Mesh& mesh, const MeshLODGeometry& geometry)
{
    if (geometry.LevelCount == 0)
        return VertexAttributeFlags::None;
    VertexAttributeFlags flags = VertexAttributeFlags::HasPosition;

    bool hasTangent = false;
    for (const Vertex& vertex : mesh.Vertices)
    {
        if (vertex.Tangent[0] != 0.0f || vertex.Tangent[1] != 0.0f || vertex.Tangent[2] != 0.0f)
        {
            hasTangent = true;
            break;
        }
    }
    if (hasTangent)
        flags |= VertexAttributeFlags::HasTangent;
    // A refused own-vertex chain still draws LOD0. Do not publish a non-finite
    // base stream into that fallback's colour/alpha calculation; HasColor0()
    // already rejects a stream whose length does not match the vertex count.
    if (mesh.HasColor0()
        && std::all_of(mesh.Color0.begin(), mesh.Color0.end(),
                       [](float value) { return std::isfinite(value); }))
    {
        flags |= VertexAttributeFlags::HasColor;
    }
    if (mesh.HasTexCoords1())
        flags |= VertexAttributeFlags::HasUV1;
    for (size_t uvIndex = 0; uvIndex < kExtraUvFlags.size(); ++uvIndex)
    {
        if (uvIndex < mesh.ExtraTexCoords.size()
            && mesh.ExtraTexCoords[uvIndex].size() == mesh.Vertices.size() * 2)
        {
            flags |= kExtraUvFlags[uvIndex];
        }
    }

    if (mesh.IsSkinned())
        flags |= VertexAttributeFlags::Skinned;
    if (mesh.HasSkinning1())
        flags |= VertexAttributeFlags::HasJoints1 | VertexAttributeFlags::HasWeights1;

    // Normal and UV0 are always in the core vertex buffer, so its stride matches the StandardMesh variant that every
    // composed shader compiles with. A mesh without normals or UVs gets zeros there: flat shading, no UVs.
    flags |= VertexAttributeFlags::HasNormal;
    flags |= VertexAttributeFlags::HasUV0;
    return flags;
}

} // namespace Rendering
} // namespace GameEngine
