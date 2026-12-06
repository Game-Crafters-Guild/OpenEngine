#include "Scene/SceneTlas.h"

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Mathematics/WorldRay.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include "TlasInternal.h"

namespace GameEngine::Scene
{

using Internal::SceneTlasImpl;
using Internal::TlasLeaf;
using Internal::TlasNode;

namespace
{

// The one box derivation of the refit and ReconcileFromRecords, so their bitwise compares agree. It
// uses the GPU instance's matrix (SectorLocalMatrix): a leaf and its instance share their sector and
// translation bits, and the box is in that sector's frame.
inline Internal::SectorBox DeriveSectorBox(
    const Components::WorldTransform& wt,
    const Components::LocalBounds& localBounds)
{
    // BoundingBox stores center + halfExtents; convert to min/max corners.
    const auto& box = localBounds.Box;
    const Mathematics::Vector3 minP{
        box.center.x - box.halfExtents.x,
        box.center.y - box.halfExtents.y,
        box.center.z - box.halfExtents.z};
    const Mathematics::Vector3 maxP{
        box.center.x + box.halfExtents.x,
        box.center.y + box.halfExtents.y,
        box.center.z + box.halfExtents.z};
    Internal::SectorBox out;
    const Mathematics::Matrix4x4 matrix = Engine::Renderer::SectorLocalMatrix(wt, out.Sector);

    const Mathematics::Vector3 corners[8] = {
        {minP.x, minP.y, minP.z}, {maxP.x, minP.y, minP.z},
        {minP.x, maxP.y, minP.z}, {maxP.x, maxP.y, minP.z},
        {minP.x, minP.y, maxP.z}, {maxP.x, minP.y, maxP.z},
        {minP.x, maxP.y, maxP.z}, {maxP.x, maxP.y, maxP.z},
    };
    out.Local = Mathematics::AABB::Empty();
    for (const Mathematics::Vector3& corner : corners)
    {
        out.Local.Expand(Mathematics::Vector3(
            matrix[0][0] * corner.x + matrix[1][0] * corner.y + matrix[2][0] * corner.z + matrix[3][0],
            matrix[0][1] * corner.x + matrix[1][1] * corner.y + matrix[2][1] * corner.z + matrix[3][1],
            matrix[0][2] * corner.x + matrix[1][2] * corner.y + matrix[2][2] * corner.z + matrix[3][2]));
    }
    return out;
}

// ---- S2 parallel leaf phase tuning --------------------------------------

// Auto-serial threshold (review A2): below this many deduped candidates
// SyncEntities never forks. Fork overhead is ~50-100 us (chunk submission,
// worker wake, join); the post-S1b serial body costs
// ~0.5-0.7 us/candidate, so the paper break-even is ~200 candidates — the
// clamp sits an order higher, where the serial cost first exceeds ~1 ms:
// below that, forking buys under a millisecond per frame and wakes the
// pool during small/idle editor scenes for nothing.
constexpr std::size_t kParallelRefitMinCandidates = 2048;

// Fork shape (extraction A2.1 precedent, RenderExtractionSystem.cpp):
// ~4 chunks per worker so idle workers can steal unevenly-priced chunks,
// floored so small candidate counts don't over-split.
constexpr std::size_t kParallelRefitChunksPerWorker = 4;
constexpr std::size_t kParallelRefitMinChunkSize    = 1000;

// GE_TLAS_PARALLEL_CHUNKS: bench-lane chunk-count override (review A2's
// worker-scaling proxy — no worker-count env knob exists on the pool).
// Latched once; 0/unset = auto shape. Does not bypass the threshold (the
// scaling lanes run well above it); the per-instance test seam does.
uint32 ParallelChunkOverrideFromEnv()
{
    static const uint32 s_Chunks = []
    {
        if (const char* v = std::getenv("GE_TLAS_PARALLEL_CHUNKS"))
            return static_cast<uint32>(std::strtoul(v, nullptr, 10));
        return 0u;
    }();
    return s_Chunks;
}

}  // anon namespace

RefitExecution SceneTlas::DefaultRefitExecution()
{
    // ON unless "0" (house idiom, mirrors GE_TLAS_DIRTY_GATE); latched once
    // per process so a mid-run env change cannot split behavior. The
    // update system reads the same variable at its construction and passes
    // its policy explicitly — this default serves direct-API callers.
    static const RefitExecution s_Default = []
    {
        if (const char* v = std::getenv("GE_TLAS_PARALLEL_REFIT");
            v && std::strcmp(v, "0") == 0)
            return RefitExecution::Serial;
        return RefitExecution::Parallel;
    }();
    return s_Default;
}

SceneTlas::SceneTlas() : m_Impl(std::make_unique<Internal::SceneTlasImpl>()) {}
SceneTlas::~SceneTlas()
{
    // Work still in flight reads and writes this TLAS. Work no worker has
    // started is cancelled, since it would only update a tree that is going
    // away; work that is running is waited for.
    JobSystem::TaskHandle& work = m_Impl->InFlight;
    if (m_Impl->IsWorkInFlight() && !work.Cancel())
        work.Wait();
}

uint32 SceneTlas::TraverseRay(const Mathematics::WorldRay& ray,
                              const TraverseRayOptions& options,
                              FunctionRef<bool(const TlasInstance&,
                                               float32 tEnter,
                                               float32 tExit)> visit) const
{
    GE_CPU_PROFILE_SCOPE("SceneTlas.TraverseRay");
    assert(!m_Impl->IsWorkInFlight() &&
           "SceneTlas traversed while work is in flight: wait for RequestCurrent to report Ready "
           "(or call WaitCurrent) first");
    std::shared_lock lock(m_Impl->Mutex);
    return Internal::TraverseRayAcrossSectors(*m_Impl, ray, options, visit);
}

uint32 SceneTlas::TraverseFrustum(const Mathematics::WorldPosition& planeOrigin,
                                  std::span<const Mathematics::Plane> planes,
                                  const TraverseFrustumOptions& options,
                                  FunctionRef<void(const TlasInstance&)> visit) const
{
    GE_CPU_PROFILE_SCOPE("SceneTlas.TraverseFrustum");
    assert(!m_Impl->IsWorkInFlight() &&
           "SceneTlas traversed while work is in flight: wait for RequestCurrent to report Ready "
           "(or call WaitCurrent) first");
    std::shared_lock lock(m_Impl->Mutex);
    return Internal::TraverseFrustumAcrossSectors(*m_Impl, planeOrigin, planes, options, visit);
}

bool SceneTlas::Contains(GameEngine::ECS::EntityHandle entity) const
{
    std::shared_lock lock(m_Impl->Mutex);
    return m_Impl->EntityToSectors.find(entity) != m_Impl->EntityToSectors.end();
}

uint32 SceneTlas::InstanceCount() const
{
    std::shared_lock lock(m_Impl->Mutex);
    // Counts unique entities, not replicated leaves. A boundary-spanning
    // entity is one entity even though it has multiple TlasLeaf instances.
    return static_cast<uint32>(m_Impl->EntityToSectors.size());
}

uint32 SceneTlas::NodeCount() const
{
    std::shared_lock lock(m_Impl->Mutex);
    uint32 total = static_cast<uint32>(m_Impl->PrimarySector.Nodes.size());
    for (const auto& kv : m_Impl->Sectors)
        total += static_cast<uint32>(kv.second->Nodes.size());
    return total;
}

bool SceneTlas::IsEmpty() const
{
    std::shared_lock lock(m_Impl->Mutex);
    return m_Impl->EntityToSectors.empty();
}

void SceneTlas::Clear()
{
    std::unique_lock lock(m_Impl->Mutex);
    auto& primary = m_Impl->PrimarySector;
    primary.Nodes.clear();
    primary.Leaves.clear();
    primary.EntityToLeaf.clear();
    primary.DirtyLeavesScratch.clear();
    m_Impl->Sectors.clear();
    m_Impl->EntityToSectors.clear();
    m_Impl->EntityStableAabb.clear();
    m_Impl->Oversize.clear();
    m_Impl->OversizeIndex.clear();
    Internal::BuildTopLevel(*m_Impl);
    m_Impl->Version.fetch_add(1u, std::memory_order_release);
}

void SceneTlas::SyncFromRecords(
    std::span<const Engine::Renderer::RenderExtractionSystem::WorldRenderableRecord> records)
{
    GE_CPU_PROFILE_SCOPE("SceneTlas.SyncFromRecords");
    std::unique_lock lock(m_Impl->Mutex);
    Internal::ReconcileFromRecords(*m_Impl, records);
    ++m_Impl->ReconcileCount;
    m_Impl->Version.fetch_add(1u, std::memory_order_release);
}

namespace
{

// Per-leaf refit body, after the caller's Version gate: stores the candidate's box in the leaf's
// sector frame and raises the sector-crossing reconcile flag. The caller queues the leaf as dirty.
void RefitLeaf(Internal::SceneTlasImpl& impl,
               Internal::SectorState& sector,
               uint32 leafIndex,
               const Internal::SceneTlasImpl::RefitInput& candidate,
               std::span<const Internal::Vector3Int> replicas,
               bool& needsReconcile)
{
    Internal::TlasLeaf& leaf = sector.Leaves[leafIndex];

    leaf.Bounds          = Internal::ShiftToSector(candidate.Bounds, leaf.OwningSector);
    leaf.CachedXfVersion = candidate.Version;

    // Sector-crossing feedback: the refit updated bounds in-place but
    // cannot migrate replicas. If the new bounds now reach a sector
    // the entity has no replica in, flag a reconcile for next tick.
    // `replicas` is the caller-held EntityToSectors entry (S1.b — no
    // re-find); an entity without an entry is never refit (Sync never
    // inserts), so the caller skips it before calling here.
    if (!needsReconcile
        && Internal::ReplicaSetWouldChange(
               impl, replicas, leaf.Entity, candidate.Bounds))
    {
        needsReconcile = true;
    }
}

// Refit body of an entity in the oversize list, after the caller found its empty replica set: stores
// the candidate's box when its version changed, and raises the reconcile flag when the box fits the
// replica cap again. Returns true when it stored the box.
bool RefitOversizeEntry(Internal::SceneTlasImpl& impl,
                        const Internal::SceneTlasImpl::RefitInput& candidate,
                        bool& needsReconcile)
{
    const auto indexIt = impl.OversizeIndex.find(candidate.Entity);
    if (indexIt == impl.OversizeIndex.end())
        return false;
    Internal::TlasLeaf& entry = impl.Oversize[indexIt->second];
    if (entry.CachedXfVersion == candidate.Version)
        return false;
    entry.Bounds          = candidate.Bounds.Local;
    entry.OwningSector    = candidate.Bounds.Sector;
    entry.CachedXfVersion = candidate.Version;
    if (Internal::SectorRangeForBox(candidate.Bounds).Count() <= Internal::kMaxReplicaSectors)
        needsReconcile = true;
    return true;
}

// Entries of the oversize list whose live WorldTransform.Version differs from CachedXfVersion.
uint32 CountStaleOversizeEntries(const Internal::SceneTlasImpl& impl, GameEngine::ECS::World& world)
{
    uint32 stale = 0u;
    for (const Internal::TlasLeaf& entry : impl.Oversize)
    {
        if (!world.IsValid(entry.Entity))
            continue;
        const auto* wt = world.GetComponent<Components::WorldTransform>(entry.Entity);
        if (wt && wt->Version != entry.CachedXfVersion)
            ++stale;
    }
    return stale;
}

// Per-candidate refit body of the serial loop and the parallel chunks; only the dirty sink and the
// flags differ. A worker reads the candidates and the maps (a reconcile, the only structural writer,
// takes the same unique lock) and writes only its own entities' leaves and the caller's sink and flags.
template <class PushDirty>
void RefitCandidate(Internal::SceneTlasImpl& impl,
                    const Internal::SceneTlasImpl::RefitInput& candidate,
                    PushDirty&& pushDirty,
                    bool& reconcileFlag,
                    uint64& oversizeRefits)
{
    const GameEngine::ECS::EntityHandle entity = candidate.Entity;
    // Non-TLAS entities miss the replica find: legal candidates, a cheap skip.
    auto replicaIt = impl.EntityToSectors.find(entity);
    if (replicaIt == impl.EntityToSectors.end())
        return;
    if (replicaIt->second.Empty())
    {
        if (RefitOversizeEntry(impl, candidate, reconcileFlag))
            ++oversizeRefits;
        return;
    }

    for (const Internal::Vector3Int& key : replicaIt->second)
    {
        Internal::SectorState* sector = Internal::TryGetSector(impl, key);
        if (!sector)
            continue;
        auto leafIt = sector->EntityToLeaf.find(entity);
        if (leafIt == sector->EntityToLeaf.end())
            continue;
        if (candidate.Version == sector->Leaves[leafIt->second].CachedXfVersion)
            continue;

        RefitLeaf(impl, *sector, leafIt->second, candidate, replicaIt->second, reconcileFlag);
        pushDirty(sector, leafIt->second);
    }
}

}  // anon namespace

SceneTlas::SyncResult SceneTlas::SyncEntities(
    GameEngine::ECS::World& world,
    std::span<const GameEngine::ECS::EntityHandle> entities,
    RefitExecution execution,
    JobSystem::WorkStealingThreadPool* fallbackPool)
{
    GE_CPU_PROFILE_SCOPE("SceneTlas.SyncEntities");
    // Refit of the given candidates, resolved from the world now. The
    // per-leaf body is RequestCurrent's (RefitResolvedCandidates); the
    // CachedXfVersion gate remains the correctness authority, which also
    // makes duplicate candidates no-ops.

    std::unique_lock lock(m_Impl->Mutex);

    // Empty TLAS: nothing can refit, so skip dedup + batch resolve entirely
    // (impl review F7 — a candidate list full of non-renderable movers would
    // otherwise pay the full 3-type resolve for zero refits).
    if (m_Impl->EntityToSectors.empty())
        return SyncResult{};

    // S1.a: dedup the snapshot. The feed's double-buffered window
    // re-delivers ~N duplicate entries under continuous motion, and each
    // dup previously paid the full hash-find + IsValid + GetComponent
    // sequence before the Version gate skipped it. A generation-stamped
    // array keyed on entity INDEX — matching on the FULL 32-bit id so a
    // recycled index with a new version is processed, not skipped (I7) —
    // drops dups in O(1) with first-occurrence order preserved. The
    // surviving visit sequence is the serial sequence minus Version-gated
    // no-ops, so leaf state and DirtyLeavesScratch content/order stay
    // bit-identical to the pre-dedup loop under the single-writer-wave
    // assumption (I9: no WorldTransform writer runs concurrently with this
    // refit wave — the same assumption the un-deduped loop already
    // required; a mid-wave writer could otherwise turn a dup into a second
    // refit that dedup would elide).
    auto& dedup = m_Impl->DedupScratch;
    dedup.clear();
    {
        auto& stamps = m_Impl->DedupStamps;
        if (++m_Impl->DedupGeneration == 0u)
        {
            // uint32 wrap (once per ~4.3e9 waves): stale stamps could alias
            // a reused generation; reset and continue from 1.
            std::fill(stamps.begin(), stamps.end(), Internal::DedupStamp{});
            m_Impl->DedupGeneration = 1u;
        }
        const uint32 generation = m_Impl->DedupGeneration;

        // Size to the world's live entity-index bound, grown on demand —
        // never eagerly to the 2^20 handle-space bound (8 MB resident for a
        // 110k world; review A6). Out-of-bound indexes (hand-built handles
        // in tests; dead by construction) bypass dedup and fall through to
        // the loop's existing dead-handle skips.
        const std::size_t indexBound = world.GetEntityIndexBound();
        if (stamps.size() < indexBound)
            stamps.resize(indexBound);

        dedup.reserve(entities.size());
        for (const GameEngine::ECS::EntityHandle entity : entities)
        {
            if (entity.Index < stamps.size())
            {
                Internal::DedupStamp& stamp = stamps[entity.Index];
                if (stamp.Generation == generation && stamp.Entity == entity)
                    continue;
                stamp.Generation = generation;
                stamp.Entity     = entity;
            }
            dedup.push_back(entity);
        }
    }

    // S1b (review A1): batched component resolve — ONE worldMutex
    // shared-lock hold resolves {WorldTransform, LocalBounds} for every
    // deduped candidate (embedded IsValid; dead/absent resolve to nullptr),
    // replacing up to two GetComponent
    // calls at two lock cycles each per unique mover. Candidates are
    // resolved and visited in dedup order — no chunk sorting — so the
    // visit sequence, and with it DirtyLeavesScratch content and order,
    // is unchanged. Dereferencing resolved pointers after the world lock
    // is released is the same exposure the per-call code had (it also
    // used each pointer after GetComponentLookup dropped its lock); the
    // single-writer-wave assumption (I9) covers both shapes.
    auto& resolved = m_Impl->ResolvedScratch;
    resolved.resize(dedup.size());
    world.GetComponentsBatch<Components::WorldTransform, Components::LocalBounds>(dedup, std::span{resolved});

    // Dead handles and movers without a WorldTransform resolved to null and
    // are not candidates.
    auto& candidates = m_Impl->RefitCandidates;
    candidates.clear();
    for (std::size_t i = 0; i < dedup.size(); ++i)
    {
        const auto& [wt, lb] = resolved[i];
        if (wt)
            candidates.push_back({dedup[i], wt->Version, Internal::DeriveCandidateBounds(*wt, lb)});
    }

    // The world's own pool is authoritative; the fallback is the
    // direct-API/bench seam for an unwired world.
    JobSystem::WorkStealingThreadPool* pool = nullptr;
    if (execution == RefitExecution::Parallel)
        pool = world.GetJobSystem() ? world.GetJobSystem() : fallbackPool;
    return RefitResolvedCandidates(pool);
}

SceneTlas::SyncResult SceneTlas::RefitResolvedCandidates(JobSystem::WorkStealingThreadPool* pool)
{
    // Caller holds the unique lock and has filled RefitCandidates (unique
    // live entities, each with its version and box).
    bool needsReconcile = false;
    const auto& dedup = m_Impl->RefitCandidates;

    m_Impl->PrimarySector.DirtyLeavesScratch.clear();
    for (auto& kv : m_Impl->Sectors)
        kv.second->DirtyLeavesScratch.clear();

    // S2 execution decision: a pool means Parallel was asked and one is
    // reachable. The per-instance test seam overrides the shape AND bypasses
    // the auto-serial threshold; the GE_TLAS_PARALLEL_CHUNKS bench knob only
    // overrides the shape above it.
    uint64 oversizeRefits = 0u;
    std::size_t numChunks = 1;
    if (pool && !dedup.empty())
    {
        {
            if (m_Impl->ForcedParallelChunks > 0u)
            {
                numChunks = std::min<std::size_t>(m_Impl->ForcedParallelChunks,
                                                  dedup.size());
            }
            else if (dedup.size() >= kParallelRefitMinCandidates)
            {
                if (const uint32 envChunks = ParallelChunkOverrideFromEnv();
                    envChunks > 0u)
                {
                    numChunks = std::min<std::size_t>(envChunks, dedup.size());
                }
                else
                {
                    const std::size_t workers =
                        std::max<std::size_t>(std::size_t{1}, pool->GetWorkerCount());
                    const std::size_t targetChunks =
                        workers * kParallelRefitChunksPerWorker;
                    const std::size_t chunkSize = std::max(
                        kParallelRefitMinChunkSize,
                        (dedup.size() + targetChunks - 1) / targetChunks);
                    numChunks = (dedup.size() + chunkSize - 1) / chunkSize;
                }
            }
        }
    }

    if (numChunks > 1)
    {
        // Fork-join strictly inside the TLAS unique_lock (I6), one unit per
        // chunk; ParallelFor is legal on a worker and on the main thread alike.
        // Chunks are contiguous ranges of the deduped array.
        ++m_Impl->ParallelForkCount;
        auto& chunks = m_Impl->ChunkScratch;
        if (chunks.size() < numChunks)
            chunks.resize(numChunks);
        const std::size_t chunkSize = (dedup.size() + numChunks - 1) / numChunks;

        auto runChunk = [&](std::size_t c)
        {
            Internal::SceneTlasImpl::RefitChunkScratch& scratch = chunks[c];
            scratch.Dirty.clear();  // retains capacity across frames
            scratch.OversizeRefits = 0u;
            scratch.NeedsReconcile = false;
            const std::size_t begin = c * chunkSize;
            const std::size_t end   = std::min(begin + chunkSize, dedup.size());
            for (std::size_t i = begin; i < end; ++i)
            {
                RefitCandidate(
                    *m_Impl, dedup[i],
                    [&scratch](Internal::SectorState* sector, uint32 leafIndex)
                    { scratch.Dirty.emplace_back(sector, leafIndex); },
                    scratch.NeedsReconcile, scratch.OversizeRefits);
            }
        };

        try
        {
            JobSystem::ParallelFor(pool, numChunks, runChunk);
        }
        catch (...)
        {
            // A failed chunk means a partial leaf pass where the serial loop
            // would have propagated: force the reconcile path, whose full
            // gather supersedes everything (impl review F8). Chunks that never
            // started still hold an earlier frame's scratch, so none is merged.
            Logger::Log::Error("SceneTlas: a parallel refit chunk threw; reconciling");
            needsReconcile = true;
            for (std::size_t c = 0; c < numChunks; ++c)
            {
                chunks[c].Dirty.clear();
                chunks[c].OversizeRefits = 0u;
            }
        }

        // Merge in chunk-index order: the concatenation of contiguous
        // ranges reproduces the serial visit order exactly, so per-sector
        // DirtyLeavesScratch content AND order are bytewise identical to
        // the serial loop for any chunk count (I2) — and RefitDirty's
        // fixpoint is order-independent besides (review F7). The reconcile
        // flag is an OR-reduce; per-chunk short-circuiting means
        // ReplicaSetWouldChange call COUNTS can differ from serial, but
        // RSWC is pure (F6), so no state diverges and the OR is identical.
        for (std::size_t c = 0; c < numChunks; ++c)
        {
            for (const auto& [sector, leafIndex] : chunks[c].Dirty)
                sector->DirtyLeavesScratch.push_back(leafIndex);
            oversizeRefits += chunks[c].OversizeRefits;
            needsReconcile = needsReconcile || chunks[c].NeedsReconcile;
        }
    }
    else
    {
        for (std::size_t i = 0; i < dedup.size(); ++i)
        {
            RefitCandidate(
                *m_Impl, dedup[i],
                [](Internal::SectorState* sector, uint32 leafIndex)
                { sector->DirtyLeavesScratch.push_back(leafIndex); },
                needsReconcile, oversizeRefits);
        }
    }

    const uint64 refitLeavesBefore = m_Impl->RefitLeafCount;
    m_Impl->RefitLeafCount += oversizeRefits;
    m_Impl->RefitLeafCount += m_Impl->PrimarySector.DirtyLeavesScratch.size();
    for (auto& kv : m_Impl->Sectors)
        m_Impl->RefitLeafCount += kv.second->DirtyLeavesScratch.size();
    if (m_Impl->RefitLeafCount != refitLeavesBefore)
        m_Impl->Version.fetch_add(1u, std::memory_order_release);

    if (!m_Impl->PrimarySector.DirtyLeavesScratch.empty())
        Internal::RefitDirty(m_Impl->PrimarySector);
    for (auto& kv : m_Impl->Sectors)
    {
        if (!kv.second->DirtyLeavesScratch.empty())
            Internal::RefitDirty(*kv.second);
    }

    return SyncResult{needsReconcile};
}

uint32 SceneTlas::CountStaleLeavesForValidation(GameEngine::ECS::World& world) const
{
    std::shared_lock lock(m_Impl->Mutex);

    uint32 stale = 0;
    auto scanSector = [&](const Internal::SectorState& sector)
    {
        for (const Internal::TlasLeaf& leaf : sector.Leaves)
        {
            if (!world.IsValid(leaf.Entity))
                continue;
            const auto* wt = world.GetComponent<Components::WorldTransform>(leaf.Entity);
            if (wt && wt->Version != leaf.CachedXfVersion)
                ++stale;
        }
    };
    scanSector(m_Impl->PrimarySector);
    for (const auto& kv : m_Impl->Sectors)
        scanSector(*kv.second);
    return stale + CountStaleOversizeEntries(*m_Impl, world);
}

uint32 SceneTlas::CountStaleLeavesForValidationWindow(GameEngine::ECS::World& world,
                                                      uint64& cursor,
                                                      uint32 budget) const
{
    std::shared_lock lock(m_Impl->Mutex);

    // Flatten the leaf index space [PrimarySector, then map sectors] for
    // this scan. Sector-map order can shift across reconciles; the cursor
    // walks the flat space modulo its total size, so a reshuffle only
    // changes which window a leaf lands in, not its eventual coverage.
    std::vector<const Internal::SectorState*> sectors;
    sectors.reserve(1 + m_Impl->Sectors.size());
    sectors.push_back(&m_Impl->PrimarySector);
    for (const auto& kv : m_Impl->Sectors)
        sectors.push_back(kv.second.get());

    // The oversize list is short, so every window scans it whole.
    const uint32 staleOversize = CountStaleOversizeEntries(*m_Impl, world);
    std::size_t total = 0;
    for (const auto* s : sectors)
        total += s->Leaves.size();
    if (total == 0)
        return staleOversize;

    const std::size_t count = std::min<std::size_t>(budget, total);
    std::size_t flat = static_cast<std::size_t>(cursor % total);
    cursor += count;

    // Locate the sector containing the flat start index (skips empties;
    // total > 0 guarantees termination).
    std::size_t sectorIdx = 0;
    while (flat >= sectors[sectorIdx]->Leaves.size())
    {
        flat -= sectors[sectorIdx]->Leaves.size();
        ++sectorIdx;
    }

    uint32 stale = 0;
    for (std::size_t visited = 0; visited < count; ++visited)
    {
        const Internal::TlasLeaf& leaf = sectors[sectorIdx]->Leaves[flat];
        if (world.IsValid(leaf.Entity))
        {
            const auto* wt = world.GetComponent<Components::WorldTransform>(leaf.Entity);
            if (wt && wt->Version != leaf.CachedXfVersion)
                ++stale;
        }
        if (++flat >= sectors[sectorIdx]->Leaves.size())
        {
            flat = 0;
            do
            {
                sectorIdx = (sectorIdx + 1) % sectors.size();
            } while (sectors[sectorIdx]->Leaves.empty());
        }
    }
    return stale + staleOversize;
}

void SceneTlas::SetParallelRefitChunkCountForTesting(uint32 chunks)
{
    std::unique_lock lock(m_Impl->Mutex);
    m_Impl->ForcedParallelChunks = chunks;
}

uint64 SceneTlas::Version() const
{
    return m_Impl->Version.load(std::memory_order_acquire);
}

uint64 SceneTlas::GetRefitLeafCountForTesting() const
{
    std::shared_lock lock(m_Impl->Mutex);
    return m_Impl->RefitLeafCount;
}

uint64 SceneTlas::GetLeafCountForTesting() const
{
    std::shared_lock lock(m_Impl->Mutex);
    uint64 leaves = m_Impl->PrimarySector.Leaves.size();
    for (const auto& kv : m_Impl->Sectors)
        leaves += kv.second->Leaves.size();
    return leaves;
}

bool SceneTlas::IsWorkInFlightForTesting() const
{
    return m_Impl->IsWorkInFlight();
}

uint64 SceneTlas::GetRequestCountForTesting() const
{
    return m_Impl->RequestCount;
}

uint32 SceneTlas::GetSectorsVisitedByLastRayForTesting() const
{
    return Internal::SectorsVisitedByLastRayOnThisThread();
}

uint64 SceneTlas::GetReconcileCountForTesting() const
{
    std::shared_lock lock(m_Impl->Mutex);
    return m_Impl->ReconcileCount;
}

uint64 SceneTlas::GetParallelRefitForkCountForTesting() const
{
    std::shared_lock lock(m_Impl->Mutex);
    return m_Impl->ParallelForkCount;
}

void SceneTlas::SnapshotTreeForTesting(std::vector<uint8>& out) const
{
    std::shared_lock lock(m_Impl->Mutex);
    out.clear();

    // Field-by-field serialization (never whole-struct memcpy): TlasLeaf
    // carries compiler-inserted padding whose bytes are not guaranteed
    // preserved across copies, and a padding mismatch would fail the
    // parity memcmp spuriously.
    auto append = [&out](const auto& value)
    {
        const auto* bytes = reinterpret_cast<const uint8*>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(value));
    };
    auto appendAabb = [&](const Mathematics::AABB& box)
    {
        append(box.min.x); append(box.min.y); append(box.min.z);
        append(box.max.x); append(box.max.y); append(box.max.z);
    };
    auto appendSector = [&](const Internal::Vector3Int& key,
                            const Internal::SectorState& sector)
    {
        append(key.x); append(key.y); append(key.z);
        append(static_cast<uint32>(sector.Nodes.size()));
        for (const Internal::TlasNode& node : sector.Nodes)
        {
            appendAabb(node.Bounds);
            append(node.Left);
            append(node.Right);
            append(node.Parent);
            append(node.FirstLeaf);
            append(node.LeafCount);
            append(node.SplitAxis);
        }
        append(static_cast<uint32>(sector.Leaves.size()));
        for (const Internal::TlasLeaf& leaf : sector.Leaves)
        {
            append(leaf.Entity);
            appendAabb(leaf.Bounds);
            append(leaf.LayerMask.Bits);
            append(leaf.InstanceMask);
            append(leaf.CachedXfVersion);
            append(leaf.ParentNode);
            append(leaf.OwningSector.x);
            append(leaf.OwningSector.y);
            append(leaf.OwningSector.z);
        }
    };

    // Canonical sector order: primary first, then map sectors sorted by
    // key — two instances built from the same data can differ in map
    // iteration order.
    appendSector(Internal::Vector3Int{}, m_Impl->PrimarySector);
    std::vector<std::pair<Internal::Vector3Int, const Internal::SectorState*>> sorted;
    sorted.reserve(m_Impl->Sectors.size());
    for (const auto& kv : m_Impl->Sectors)
        sorted.emplace_back(kv.first, kv.second.get());
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& a, const auto& b)
              {
                  return std::tie(a.first.x, a.first.y, a.first.z)
                       < std::tie(b.first.x, b.first.y, b.first.z);
              });
    for (const auto& [key, sector] : sorted)
        appendSector(key, *sector);

    append(static_cast<uint32>(m_Impl->Oversize.size()));
    for (const Internal::TlasLeaf& entry : m_Impl->Oversize)
    {
        append(entry.Entity);
        appendAabb(entry.Bounds);
        append(entry.CachedXfVersion);
        append(entry.OwningSector.x);
        append(entry.OwningSector.y);
        append(entry.OwningSector.z);
    }
}

namespace
{

// Per-World registry of TLAS instances, owned by the Scene module. Keyed by
// World::GetWorldId(), which is never reused, so a World constructed at a
// destroyed World's address never inherits its TLAS.
struct TlasRegistry
{
    std::mutex                                         Mutex;
    FlatMap<uint64, std::unique_ptr<SceneTlas>> Map;
};

TlasRegistry& Registry()
{
    static TlasRegistry g_Registry;
    return g_Registry;
}

}  // anon namespace

SceneTlas& GetSceneTlas(GameEngine::ECS::World& world)
{
    auto& reg = Registry();
    std::lock_guard guard(reg.Mutex);
    auto& slot = reg.Map.GetOrInsert(world.GetWorldId());
    if (!slot)
        slot = std::make_unique<SceneTlas>();
    return *slot;
}

const SceneTlas& GetSceneTlas(const GameEngine::ECS::World& world)
{
    return GetSceneTlas(const_cast<GameEngine::ECS::World&>(world));
}

void ReleaseSceneTlas(GameEngine::ECS::World& world)
{
    auto& reg = Registry();
    std::lock_guard guard(reg.Mutex);
    reg.Map.Erase(world.GetWorldId());
}

void ClearAllSceneTlasForTesting()
{
    auto& reg = Registry();
    std::lock_guard guard(reg.Mutex);
    reg.Map.Clear();
}

// ---- Full reconciliation (SyncFromRecords and RequestCurrent's job) ----

namespace Internal
{

SectorBox DeriveCandidateBounds(const Components::WorldTransform& transform,
                                const Components::LocalBounds* bounds)
{
    static const Components::LocalBounds kDefaultLocalBounds{};
    return DeriveSectorBox(transform, bounds ? *bounds : kDefaultLocalBounds);
}

SectorState& GetOrCreateSector(SceneTlasImpl& impl, const Vector3Int& key, bool& created)
{
    created = false;
    if (key == Vector3Int{})
        return impl.PrimarySector;
    std::unique_ptr<SectorState>& slot = impl.Sectors[key];
    if (!slot)
    {
        slot = std::make_unique<SectorState>();
        created = true;
    }
    return *slot;
}

namespace
{

using WorldRenderableRecord = Engine::Renderer::RenderExtractionSystem::WorldRenderableRecord;

// Build a TlasLeaf from a record + pre-computed box, stored in the frame of
// `owningSector`. The leaf is initially un-parented (ParentNode left at 0,
// which BuildFromLeaves will overwrite during the next rebuild).
TlasLeaf MakeLeafFromRecord(
    const WorldRenderableRecord& rec,
    const SectorBox& bounds,
    const Vector3Int& owningSector)
{
    TlasLeaf leaf{};
    leaf.Entity          = rec.entity;
    leaf.Bounds          = ShiftToSector(bounds, owningSector);
    leaf.LayerMask       = rec.meshRenderer.RenderLayers;
    leaf.InstanceMask    = static_cast<uint8>(rec.meshRenderer.RenderLayers.Bits & 0xFFu);
    leaf.CachedXfVersion = rec.worldTransform.Version;
    leaf.OwningSector    = owningSector;
    return leaf;
}

// Compact a sector's Leaves vector and EntityToLeaf map after structural
// changes (inserts/removes/migrations). After compaction, EntityToLeaf
// maps to fresh contiguous indices and BuildFromLeaves can be called.
void CompactAndRebuildSector(SectorState& sector)
{
    if (sector.EntityToLeaf.empty())
    {
        sector.Leaves.clear();
        sector.Nodes.clear();
        return;
    }

    // Compact Leaves in place: keep each leaf whose entity is still in EntityToLeaf.
    // Then rebuild EntityToLeaf from the compacted layout.
    std::erase_if(sector.Leaves, [&sector](const TlasLeaf& leaf) {
        return sector.EntityToLeaf.find(leaf.Entity) == sector.EntityToLeaf.end();
    });
    sector.EntityToLeaf.clear();
    for (uint32 i = 0; i < sector.Leaves.size(); ++i)
        sector.EntityToLeaf[sector.Leaves[i].Entity] = i;
    Internal::BuildFromLeaves(sector);
}

bool ReplicaSetContains(std::span<const Vector3Int> set, const Vector3Int& key)
{
    for (const auto& k : set) if (k == key) return true;
    return false;
}

// True when every sector of `subset` is in `set`. A replica set holds no sector twice.
bool ReplicaSetHolds(std::span<const Vector3Int> set, std::span<const Vector3Int> subset)
{
    for (const Vector3Int& key : subset)
        if (!ReplicaSetContains(set, key)) return false;
    return true;
}

// The drift of one corner on one axis between two boxes in sector frames, in
// meters: the sector difference times the sector size plus the local
// difference, in double.
double CornerDrift(float32 newLocal, int32 newSector, float32 stableLocal, int32 stableSector)
{
    return (static_cast<double>(newSector) - static_cast<double>(stableSector)) * Mathematics::kWorldSectorSize
         + (static_cast<double>(newLocal) - static_cast<double>(stableLocal));
}

// True when no corner of the new box moved more than kReplicaHysteresisFraction of a sector on any
// axis since the snapshot: the caller then keeps the sectors of the current replica set.
bool WithinHysteresis(const SectorBox& newBox, const SectorBox& stableBox)
{
    constexpr double threshold = static_cast<double>(kReplicaHysteresisFraction * kSectorMeters);
    const Vector3Int& newSector = newBox.Sector;
    const Vector3Int& oldSector = stableBox.Sector;
    const AABB& newLocal = newBox.Local;
    const AABB& oldLocal = stableBox.Local;
    return std::abs(CornerDrift(newLocal.min.x, newSector.x, oldLocal.min.x, oldSector.x)) <= threshold
        && std::abs(CornerDrift(newLocal.min.y, newSector.y, oldLocal.min.y, oldSector.y)) <= threshold
        && std::abs(CornerDrift(newLocal.min.z, newSector.z, oldLocal.min.z, oldSector.z)) <= threshold
        && std::abs(CornerDrift(newLocal.max.x, newSector.x, oldLocal.max.x, oldSector.x)) <= threshold
        && std::abs(CornerDrift(newLocal.max.y, newSector.y, oldLocal.max.y, oldSector.y)) <= threshold
        && std::abs(CornerDrift(newLocal.max.z, newSector.z, oldLocal.max.z, oldSector.z)) <= threshold;
}

// Build a replica set: all sectors whose 3D extent overlaps the box, in row-major order (Z outermost).
// Returns true, with an empty set, when the box overlaps more than kMaxReplicaSectors: it then goes
// into the oversize list.
bool BuildReplicaSet(const SectorBox& box,
                     SceneTlasImpl::ReplicaSet& out)
{
    out.Clear();
    const SectorRange range = SectorRangeForBox(box);
    const uint32 count = range.Count();
    if (count == 0u)
    {
        // Degenerate box (shouldn't happen with finite inputs): the entity
        // goes to its home sector so it still appears somewhere.
        out.PushBack(box.Sector);
        return false;
    }
    if (count > kMaxReplicaSectors)
        return true;
    out.Reserve(count);
    for (int32 z = range.Min.z; z <= range.Max.z; ++z)
    for (int32 y = range.Min.y; y <= range.Max.y; ++y)
    for (int32 x = range.Min.x; x <= range.Max.x; ++x)
        out.PushBack(Vector3Int{x, y, z});
    return false;
}

// What one reconcile changes, beyond the leaves: the sectors to rebuild or refit, and whether the set
// of occupied sectors may have changed, so that the tree over them is rebuilt.
struct ReconcileChanges
{
    FastHashSet<Vector3Int, SectorKeyHash>& Rebuild;
    FastHashSet<Vector3Int, SectorKeyHash>& Refit;
    bool                                    SectorCreated = false;
};

// Inserts a leaf of `rec` into each sector of `replicas`.
void InsertReplicas(SceneTlasImpl& impl, const WorldRenderableRecord& rec, const SectorBox& bounds,
                    std::span<const Vector3Int> replicas, ReconcileChanges& changes)
{
    for (const Vector3Int& key : replicas)
    {
        bool created = false;
        SectorState& sector = GetOrCreateSector(impl, key, created);
        changes.SectorCreated = changes.SectorCreated || created;
        sector.EntityToLeaf[rec.entity] = static_cast<uint32>(sector.Leaves.size());
        sector.Leaves.push_back(MakeLeafFromRecord(rec, bounds, key));
        changes.Rebuild.insert(key);
    }
}

// Drops `eid`'s leaf from each sector of `replicas`.
void RemoveReplicas(SceneTlasImpl& impl, GameEngine::ECS::EntityHandle eid, std::span<const Vector3Int> replicas,
                    ReconcileChanges& changes)
{
    for (const Vector3Int& key : replicas)
    {
        SectorState* sector = TryGetSector(impl, key);
        if (!sector) continue;
        // The compaction at the end of the reconcile reads the map; the leaf goes then.
        sector->EntityToLeaf.erase(eid);
        changes.Rebuild.insert(key);
    }
}

// Stores `rec`'s box, version and masks in its leaf of each sector of `replicas` whose box or version
// changed. DeriveSectorBox and the shift are deterministic, so a bitwise difference means a move.
void RefitReplicas(SceneTlasImpl& impl, const WorldRenderableRecord& rec, const SectorBox& bounds,
                   std::span<const Vector3Int> replicas, ReconcileChanges& changes)
{
    for (const Vector3Int& key : replicas)
    {
        SectorState* sector = TryGetSector(impl, key);
        if (!sector) continue;
        auto leafIt = sector->EntityToLeaf.find(rec.entity);
        if (leafIt == sector->EntityToLeaf.end()) continue;
        const uint32 leafIndex = leafIt->second;
        TlasLeaf& leaf = sector->Leaves[leafIndex];
        leaf.LayerMask    = rec.meshRenderer.RenderLayers;
        leaf.InstanceMask = static_cast<uint8>(rec.meshRenderer.RenderLayers.Bits & 0xFFu);
        const AABB local = ShiftToSector(bounds, key);
        if (rec.worldTransform.Version != leaf.CachedXfVersion || !(local == leaf.Bounds))
        {
            leaf.Bounds          = local;
            leaf.CachedXfVersion = rec.worldTransform.Version;
            sector->DirtyLeavesScratch.push_back(leafIndex);
            changes.Refit.insert(key);
        }
    }
}

// Moves `eid`'s leaves from `current` to `target`: drops the sectors only in `current`, refits the
// shared ones and inserts the new ones. The caller then stores `target` as the replica set.
void MigrateReplicas(SceneTlasImpl& impl, const WorldRenderableRecord& rec, const SectorBox& bounds,
                     std::span<const Vector3Int> current, std::span<const Vector3Int> target,
                     ReconcileChanges& changes)
{
    SceneTlasImpl::ReplicaSet dropped;
    SceneTlasImpl::ReplicaSet shared;
    SceneTlasImpl::ReplicaSet added;
    for (const Vector3Int& key : current)
        (ReplicaSetContains(target, key) ? shared : dropped).PushBack(key);
    for (const Vector3Int& key : target)
        if (!ReplicaSetContains(current, key)) added.PushBack(key);
    RemoveReplicas(impl, rec.entity, dropped, changes);
    RefitReplicas(impl, rec, bounds, shared, changes);
    InsertReplicas(impl, rec, bounds, added, changes);
}

// Writes `rec`'s entry in the oversize list, adding it when the entity has none.
void StoreOversizeEntry(SceneTlasImpl& impl, const WorldRenderableRecord& rec, const SectorBox& bounds)
{
    TlasLeaf entry = MakeLeafFromRecord(rec, bounds, bounds.Sector);
    const auto [indexIt, inserted] = impl.OversizeIndex.try_emplace(rec.entity, static_cast<uint32>(impl.Oversize.size()));
    if (inserted)
        impl.Oversize.push_back(entry);
    else
        impl.Oversize[indexIt->second] = entry;
}

// Removes `eid`'s entry from the oversize list, if it has one: the last entry takes its place.
void EraseOversizeEntry(SceneTlasImpl& impl, GameEngine::ECS::EntityHandle eid)
{
    const auto indexIt = impl.OversizeIndex.find(eid);
    if (indexIt == impl.OversizeIndex.end())
        return;
    const uint32 index = indexIt->second;
    impl.OversizeIndex.erase(indexIt);
    if (index + 1u != impl.Oversize.size())
    {
        impl.Oversize[index] = impl.Oversize.back();
        impl.OversizeIndex[impl.Oversize[index].Entity] = index;
    }
    impl.Oversize.pop_back();
}

// Routes one record: the oversize list for a box over kMaxReplicaSectors, else a leaf in every sector
// that the box overlaps. Under the hysteresis the set keeps its sectors and gains new ones; past it, or
// when that union passes kMaxReplicaSectors, the set is the split's set and the snapshot is taken again.
void ReconcileRecord(SceneTlasImpl& impl, const WorldRenderableRecord& rec, const SectorBox& bounds,
                     SceneTlasImpl::ReplicaSet& newReplicas, ReconcileChanges& changes)
{
    const GameEngine::ECS::EntityHandle eid = rec.entity;
    const bool oversize = BuildReplicaSet(bounds, newReplicas);
    SceneTlasImpl::ReplicaSet& currentReplicas = impl.EntityToSectors[eid];

    if (oversize)
    {
        RemoveReplicas(impl, eid, currentReplicas, changes);
        currentReplicas.Clear();
        impl.EntityStableAabb.erase(eid);
        StoreOversizeEntry(impl, rec, bounds);
        return;
    }

    if (currentReplicas.Empty())
    {
        // A new entity, or one that leaves the oversize list.
        EraseOversizeEntry(impl, eid);
        InsertReplicas(impl, rec, bounds, newReplicas, changes);
        currentReplicas = newReplicas;
        impl.EntityStableAabb[eid] = bounds;
        return;
    }

    if (currentReplicas.Size() == newReplicas.Size() && ReplicaSetHolds(currentReplicas, newReplicas))
    {
        RefitReplicas(impl, rec, bounds, currentReplicas, changes);
        return;
    }

    const auto stableIt = impl.EntityStableAabb.find(eid);
    if (stableIt != impl.EntityStableAabb.end() && WithinHysteresis(bounds, stableIt->second))
    {
        if (ReplicaSetHolds(currentReplicas, newReplicas))
        {
            RefitReplicas(impl, rec, bounds, currentReplicas, changes);
            return;
        }
        SceneTlasImpl::ReplicaSet held = currentReplicas;
        for (const Vector3Int& key : newReplicas)
            if (!ReplicaSetContains(held, key)) held.PushBack(key);
        if (held.Size() <= kMaxReplicaSectors)
        {
            MigrateReplicas(impl, rec, bounds, currentReplicas, held, changes);
            currentReplicas = held;
            return;
        }
    }

    MigrateReplicas(impl, rec, bounds, currentReplicas, newReplicas, changes);
    currentReplicas = newReplicas;
    impl.EntityStableAabb[eid] = bounds;
}

}  // anon namespace

bool ReplicaSetWouldChange(
    SceneTlasImpl& impl,
    std::span<const Vector3Int> currentReplicas,
    GameEngine::ECS::EntityHandle eid,
    const SectorBox& newBounds)
{
    // The caller passes the EntityToSectors entry it already holds (S1.b);
    // the no-current-replicas early-out lives at the call sites.
    SceneTlasImpl::ReplicaSet desired;
    if (BuildReplicaSet(newBounds, desired))
        return true;  // the box goes into the oversize list
    if (!ReplicaSetHolds(currentReplicas, desired))
        return true;  // a sector that the box newly overlaps gets its leaf at once
    if (desired.Size() == currentReplicas.size())
        return false;

    // Only removals: under the hysteresis the reconcile keeps the current set.
    auto stableIt = impl.EntityStableAabb.find(eid);
    return stableIt == impl.EntityStableAabb.end() || !WithinHysteresis(newBounds, stableIt->second);
}

void ReconcileFromRecords(
    SceneTlasImpl& impl,
    std::span<const WorldRenderableRecord> records)
{
    // Boundsless entities (no LocalBounds component) get a default unit-
    // cube bound at the entity's local origin — matches the legacy
    // RaycastScene fallback for primitives like Sphere/Plane that
    // PrimitiveGenerator doesn't populate LocalBounds on. Without this,
    // primitives become invisible to broad-phase picking.
    static const Components::LocalBounds kDefaultLocalBounds{};

    // Per-thread scratch sets that keep their capacity across calls. A call runs under the TLAS's
    // unique lock and does not nest, so the TLAS instances of one thread take them in turn.
    thread_local FastHashSet<Vector3Int, SectorKeyHash> tl_SectorsRebuild;
    thread_local FastHashSet<Vector3Int, SectorKeyHash> tl_SectorsRefit;
    thread_local FastHashSet<GameEngine::ECS::EntityHandle, GameEngine::ECS::EntityHandleHash> tl_SeenEntities;
    auto& seenEntities = tl_SeenEntities;
    tl_SectorsRebuild.clear();
    tl_SectorsRefit.clear();
    seenEntities.clear();
    seenEntities.reserve(records.size());
    ReconcileChanges changes{tl_SectorsRebuild, tl_SectorsRefit};
    const bool primaryWasOccupied = !impl.PrimarySector.Leaves.empty();

    // Reusable scratch for per-record replica computation.
    SceneTlasImpl::ReplicaSet newReplicas;

    // 1. Route each record into its replica sectors or the oversize list.
    for (const auto& rec : records)
    {
        seenEntities.insert(rec.entity);
        const Components::LocalBounds& effectiveBounds = rec.hasBounds ? rec.bounds : kDefaultLocalBounds;
        ReconcileRecord(impl, rec, DeriveSectorBox(rec.worldTransform, effectiveBounds), newReplicas, changes);
    }

    // 2. Despawn pass: entities in EntityToSectors but not in `seenEntities`
    //    were removed from the renderable set this frame. Drop their leaves
    //    from every replica sector or their oversize entry, and erase the entry.
    std::vector<GameEngine::ECS::EntityHandle> despawnIds;
    for (const auto& kv : impl.EntityToSectors)
    {
        if (seenEntities.find(kv.first) == seenEntities.end())
            despawnIds.push_back(kv.first);
    }
    for (auto eid : despawnIds)
    {
        RemoveReplicas(impl, eid, impl.EntityToSectors[eid], changes);
        EraseOversizeEntry(impl, eid);
        impl.EntityToSectors.erase(eid);
        impl.EntityStableAabb.erase(eid);
    }

    // 3. Per-sector finalization. Rebuild dominates: a sector that had
    //    both a structural change and a refit only needs the rebuild.
    for (const auto& key : changes.Rebuild)
    {
        SectorState* sec = TryGetSector(impl, key);
        if (!sec) continue;
        sec->DirtyLeavesScratch.clear();  // discard refit work, rebuild covers it
        CompactAndRebuildSector(*sec);
        changes.Refit.erase(key);
    }
    for (const auto& key : changes.Refit)
    {
        SectorState* sec = TryGetSector(impl, key);
        if (!sec) continue;
        if (!sec->DirtyLeavesScratch.empty())
            Internal::RefitDirty(*sec);
    }

    // 4. Empty-sector GC: remove non-primary sectors that lost their last
    //    entity. PrimarySector stays even when empty (cheap scaffolding,
    //    matches the E.5.0 single-sector behavior).
    bool sectorErased = false;
    for (auto it = impl.Sectors.begin(); it != impl.Sectors.end(); )
    {
        if (it->second->Leaves.empty() && it->second->EntityToLeaf.empty())
        {
            it = impl.Sectors.erase(it);
            sectorErased = true;
        }
        else
            ++it;
    }

    // 5. The tree over the occupied sectors follows the set of occupied sectors.
    if (changes.SectorCreated || sectorErased || primaryWasOccupied != !impl.PrimarySector.Leaves.empty())
        BuildTopLevel(impl);
}

}  // namespace Internal

}  // namespace GameEngine::Scene
