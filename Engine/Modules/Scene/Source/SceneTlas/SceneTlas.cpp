#include "Scene/SceneTlas.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdlib>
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
    const auto usedNodes = [](const Internal::SectorState& sector)
    { return static_cast<uint32>(sector.Nodes.size()) - sector.DeadNodes; };
    uint32 total = usedNodes(m_Impl->PrimarySector);
    for (const auto& kv : m_Impl->Sectors)
        total += usedNodes(*kv.second);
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
    primary.DeadNodes = 0u;
    primary.PatchEditsSinceBuild = 0u;
    primary.InnerArea = 0.0;
    primary.InnerAreaAtBuild = 0.0;
    primary.DirtyLeavesScratch.clear();
    m_Impl->Sectors.clear();
    m_Impl->EntityToSectors.clear();
    m_Impl->EntityStableAabb.clear();
    m_Impl->Oversize.clear();
    m_Impl->OversizeIndex.clear();
    m_Impl->CostRebuildPending.store(false, std::memory_order_release);
    Internal::BuildTopLevel(*m_Impl);
    m_Impl->Changes.AddEverything(m_Impl->NextVersion());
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

// True when `leaf` already holds the candidate's version, its box in the leaf's sector frame, its
// render layers and its model.
bool LeafIsCurrent(const Internal::TlasLeaf& leaf, const Internal::SceneTlasImpl::RefitInput& candidate)
{
    return leaf.CachedXfVersion == candidate.Version && leaf.LayerMask == candidate.Layers &&
           leaf.Model == candidate.Model &&
           Internal::ShiftToSector(candidate.Bounds, leaf.OwningSector) == leaf.Bounds;
}

// Gives the change log's sink the box that a leaf leaves and the one that it takes, once when they are the same.
template <class PushChange>
void PushMove(const Internal::SectorBox& from, const Internal::SectorBox& to, PushChange&& pushChange)
{
    pushChange(from);
    if (!(from.Sector == to.Sector && from.Local == to.Local))
        pushChange(to);
}

// Per-leaf refit body: stores the candidate's box in the leaf's sector frame, its version and its model.
// The caller queues the leaf as dirty.
template <class PushChange>
void RefitLeaf(Internal::SectorState& sector,
               uint32 leafIndex,
               const Internal::SceneTlasImpl::RefitInput& candidate,
               PushChange&& pushChange)
{
    Internal::TlasLeaf& leaf = sector.Leaves[leafIndex];
    const Internal::SectorBox box{leaf.OwningSector, Internal::ShiftToSector(candidate.Bounds, leaf.OwningSector)};
    PushMove({leaf.OwningSector, leaf.Bounds}, box, pushChange);
    leaf.Bounds          = box.Local;
    leaf.CachedXfVersion = candidate.Version;
    leaf.Model           = candidate.Model;
}

// Refit body of an entity in the oversize list, after the caller found its empty replica set: stores
// the candidate's box, layers and model when they changed, or routes the candidate when its box fits the
// replica cap again. Returns true when it stored them.
template <class PushRoute, class PushChange>
bool RefitOversizeEntry(Internal::SceneTlasImpl& impl,
                        const Internal::SceneTlasImpl::RefitInput& candidate,
                        PushRoute&& pushRoute,
                        PushChange&& pushChange)
{
    const auto indexIt = impl.OversizeIndex.find(candidate.Entity);
    if (indexIt == impl.OversizeIndex.end())
        return false;
    Internal::TlasLeaf& entry = impl.Oversize[indexIt->second];
    if (entry.CachedXfVersion == candidate.Version && entry.LayerMask == candidate.Layers &&
        entry.Model == candidate.Model && entry.OwningSector == candidate.Bounds.Sector &&
        entry.Bounds == candidate.Bounds.Local)
        return false;
    if (Internal::SectorRangeForBox(candidate.Bounds).Count() <= Internal::kMaxReplicaSectors)
    {
        pushRoute(candidate);
        return false;
    }
    PushMove({entry.OwningSector, entry.Bounds}, candidate.Bounds, pushChange);
    entry.Bounds          = candidate.Bounds.Local;
    entry.OwningSector    = candidate.Bounds.Sector;
    entry.CachedXfVersion = candidate.Version;
    entry.Model           = candidate.Model;
    entry.LayerMask       = candidate.Layers;
    entry.InstanceMask    = Internal::InstanceMaskOf(candidate.Layers);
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

// Per-candidate refit body of the serial loop and the parallel chunks. A candidate whose sector set or
// layers change goes to the route sink with its leaves untouched. A worker reads the maps (only the
// routing after the join changes them) and writes only its own entities' leaves and its sinks.
// Returns false for an entity that is not in the tree: the caller asks for a reconcile, which adds it.
template <class PushDirty, class PushRoute, class PushChange>
bool RefitCandidate(Internal::SceneTlasImpl& impl,
                    const Internal::SceneTlasImpl::RefitInput& candidate,
                    PushDirty&& pushDirty,
                    PushRoute&& pushRoute,
                    PushChange&& pushChange,
                    uint64& oversizeRefits)
{
    const GameEngine::ECS::EntityHandle entity = candidate.Entity;
    auto replicaIt = impl.EntityToSectors.find(entity);
    if (replicaIt == impl.EntityToSectors.end())
        return false;
    const SceneTlasImpl::ReplicaSet& replicas = replicaIt->second;
    if (replicas.Empty())
    {
        if (RefitOversizeEntry(impl, candidate, pushRoute, pushChange))
            ++oversizeRefits;
        return true;
    }

    // Every path writes all replicas of an entity together, so the first one tells whether the
    // candidate changed.
    const Internal::SectorState* firstSector = Internal::TryGetSector(impl, replicas[0]);
    if (firstSector)
    {
        const auto firstIt = firstSector->EntityToLeaf.find(entity);
        if (firstIt != firstSector->EntityToLeaf.end())
        {
            const Internal::TlasLeaf& first = firstSector->Leaves[firstIt->second];
            if (LeafIsCurrent(first, candidate))
                return true;
            if (first.LayerMask != candidate.Layers ||
                Internal::ReplicaSetWouldChange(impl, replicas, entity, candidate.Bounds))
            {
                pushRoute(candidate);
                return true;
            }
        }
    }

    for (const Internal::Vector3Int& key : replicas)
    {
        Internal::SectorState* sector = Internal::TryGetSector(impl, key);
        if (!sector)
            continue;
        auto leafIt = sector->EntityToLeaf.find(entity);
        if (leafIt == sector->EntityToLeaf.end())
            continue;
        if (LeafIsCurrent(sector->Leaves[leafIt->second], candidate))
            continue;

        RefitLeaf(*sector, leafIt->second, candidate, pushChange);
        pushDirty(sector, leafIt->second);
    }
    return true;
}

}  // anon namespace

SceneTlas::SyncResult SceneTlas::SyncEntities(
    GameEngine::ECS::World& world,
    std::span<const GameEngine::ECS::EntityHandle> entities,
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
    dedup.reserve(entities.size());
    m_Impl->BeginDedup(world.GetEntityIndexBound());
    for (const GameEngine::ECS::EntityHandle entity : entities)
        if (m_Impl->IsFirstInDedup(entity))
            dedup.push_back(entity);

    // One shared-lock hold of the world resolves WorldTransform, LocalBounds and MeshRenderer for each
    // deduped candidate, in dedup order (null when dead or absent). The pointers are read after the lock
    // is released; the single-writer wave (I9) keeps them valid.
    auto& resolved = m_Impl->ResolvedScratch;
    resolved.resize(dedup.size());
    world.GetComponentsBatch<Components::WorldTransform, Components::LocalBounds, Components::MeshRenderer>(
        dedup, std::span{resolved});

    // Dead handles and movers without a WorldTransform or a MeshRenderer
    // resolved to null and are not candidates.
    auto& candidates = m_Impl->RefitCandidates;
    candidates.clear();
    for (std::size_t i = 0; i < dedup.size(); ++i)
    {
        const auto& [wt, lb, mr] = resolved[i];
        if (wt && mr)
            candidates.push_back({dedup[i], wt->Version,
                                  Internal::DeriveCandidateBounds(*wt, m_Impl->BoundsOrRecorded(dedup[i], lb)),
                                  mr->RenderLayers, Internal::ModelKeyOf(*mr)});
    }

    // The world's own pool is authoritative; the fallback is the
    // direct-API/bench seam for an unwired world.
    return RefitResolvedCandidates(world.GetJobSystem() ? world.GetJobSystem() : fallbackPool);
}

namespace
{

// Gives the change log the boxes of every chunk of a refit.
void MergeChanges(SceneTlasImpl& impl, std::span<const SceneTlasImpl::RefitChunkScratch> chunks)
{
    for (const SceneTlasImpl::RefitChunkScratch& chunk : chunks)
        for (const Internal::SectorBox& box : chunk.Changed)
            Internal::LogChange(impl, box);
}

} // namespace

void SceneTlas::SetRecordedBounds(const GameEngine::ECS::World& world, GameEngine::ECS::EntityHandle entity,
                                  const Mathematics::BoundingBox& box)
{
    m_Impl->DropRecordedBoundsOfAResetWorld(world);
    Components::LocalBounds recorded{};
    recorded.Box = box;
    m_Impl->RecordedBounds.insert_or_assign(entity, recorded);
    m_Impl->NoteRecordedBoundsChange(entity);
}

void SceneTlas::DropRecordedBounds(GameEngine::ECS::EntityHandle entity)
{
    if (m_Impl->RecordedBounds.erase(entity) != 0u)
        m_Impl->NoteRecordedBoundsChange(entity);
}

SceneTlas::RecordedBoundsForTesting SceneTlas::GetRecordedBoundsForTesting() const
{
    return {m_Impl->RecordedBounds.size(), m_Impl->RecordedBoundsChanges.size()};
}

void Internal::SceneTlasImpl::DropRecordedBoundsOfAResetWorld(const GameEngine::ECS::World& world)
{
    const uint64 generation = world.GetLifecycleResetGeneration();
    if (generation == RecordedWorldGeneration)
        return;
    RecordedWorldGeneration = generation;
    RecordedBounds.clear();
    RecordedBoundsChanges.clear();
}

void Internal::SceneTlasImpl::NoteRecordedBoundsChange(GameEngine::ECS::EntityHandle entity)
{
    // The reconcile reads every box, so nothing is noted while one is due. It is due once a frame changes this many,
    // which also bounds the list in a scene where nobody asks the tree.
    constexpr std::size_t kMaxChangesOfARefit = 4096;
    if (!Reconciled)
        return;
    if (RecordedBoundsChanges.size() == kMaxChangesOfARefit)
    {
        Reconciled = false;
        RecordedBoundsChanges.clear();
        return;
    }
    RecordedBoundsChanges.push_back(entity);
}

const Components::LocalBounds* SceneTlas::RayBounds(const GameEngine::ECS::World& world,
                                                    GameEngine::ECS::EntityHandle entity) const
{
    return m_Impl->BoundsOrRecorded(entity, world.GetComponent<Components::LocalBounds>(entity));
}

SceneTlas::SyncResult SceneTlas::RefitResolvedCandidates(JobSystem::WorkStealingThreadPool* pool)
{
    // Caller holds the unique lock and has filled RefitCandidates (unique
    // live entities, each with its version and box).
    bool needsReconcile = false;
    const auto& dedup = m_Impl->RefitCandidates;
    auto& routed = m_Impl->RouteScratch;
    routed.clear();

    m_Impl->PrimarySector.DirtyLeavesScratch.clear();
    for (auto& kv : m_Impl->Sectors)
        kv.second->DirtyLeavesScratch.clear();

    // S2 fork decision: with no pool the loop is serial. The per-instance
    // test seam overrides the shape AND bypasses the auto-serial threshold;
    // the GE_TLAS_PARALLEL_CHUNKS bench knob only overrides the shape above it.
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
            scratch.Routed.clear();
            scratch.Changed.clear();
            scratch.OversizeRefits = 0u;
            scratch.MissesEntity = false;
            const std::size_t begin = c * chunkSize;
            const std::size_t end   = std::min(begin + chunkSize, dedup.size());
            for (std::size_t i = begin; i < end; ++i)
            {
                const bool inTree = RefitCandidate(
                    *m_Impl, dedup[i],
                    [&scratch](Internal::SectorState* sector, uint32 leafIndex)
                    { scratch.Dirty.emplace_back(sector, leafIndex); },
                    [&scratch](const SceneTlasImpl::RefitInput& record) { scratch.Routed.push_back(record); },
                    [&scratch](const Internal::SectorBox& box)
                    {
                        if (scratch.Changed.size() <= Internal::TlasChangeLog::kMaxBoxes)
                            scratch.Changed.push_back(box);
                    },
                    scratch.OversizeRefits);
                scratch.MissesEntity = scratch.MissesEntity || !inTree;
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
            // The reconcile finds the leaves that some chunks already moved as they are.
            needsReconcile = true;
            m_Impl->Changes.AddEverything(m_Impl->NextVersion());
            for (std::size_t c = 0; c < numChunks; ++c)
            {
                chunks[c].Dirty.clear();
                chunks[c].Routed.clear();
                chunks[c].Changed.clear();
                chunks[c].OversizeRefits = 0u;
            }
        }

        // Merge in chunk order: the contiguous ranges give the serial visit order, so each sector's
        // DirtyLeavesScratch and the routed records are the serial loop's for any chunk count (I2).
        for (std::size_t c = 0; c < numChunks; ++c)
        {
            for (const auto& [sector, leafIndex] : chunks[c].Dirty)
                sector->DirtyLeavesScratch.push_back(leafIndex);
            routed.insert(routed.end(), chunks[c].Routed.begin(), chunks[c].Routed.end());
            oversizeRefits += chunks[c].OversizeRefits;
            needsReconcile = needsReconcile || chunks[c].MissesEntity;
        }
        MergeChanges(*m_Impl, std::span(chunks.data(), numChunks));
    }
    else
    {
        for (std::size_t i = 0; i < dedup.size(); ++i)
        {
            const bool inTree = RefitCandidate(
                *m_Impl, dedup[i],
                [](Internal::SectorState* sector, uint32 leafIndex)
                { sector->DirtyLeavesScratch.push_back(leafIndex); },
                [&routed](const SceneTlasImpl::RefitInput& record) { routed.push_back(record); },
                [this](const Internal::SectorBox& box) { Internal::LogChange(*m_Impl, box); },
                oversizeRefits);
            needsReconcile = needsReconcile || !inTree;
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

    // The trees are current for every refit leaf, so the routing edits them in place.
    if (!needsReconcile && !routed.empty())
    {
        Internal::RouteMovedRecords(*m_Impl, routed);
        m_Impl->Version.fetch_add(1u, std::memory_order_release);
    }
    if (!needsReconcile)
        Internal::RebuildCostliestSector(*m_Impl);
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

namespace
{
// The sector at a flat index of the validator: 0 is the primary sector, then the map's sectors in map order.
const Internal::SectorState& ValidationSectorAt(const Internal::SceneTlasImpl& impl, std::size_t index)
{
    return index == 0u ? impl.PrimarySector : *impl.Sectors.values()[index - 1u].second;
}
} // namespace

uint32 SceneTlas::CountStaleLeavesForValidationWindow(GameEngine::ECS::World& world,
                                                      uint64& cursor,
                                                      uint32 budget) const
{
    std::shared_lock lock(m_Impl->Mutex);

    // The flat leaf index space is [PrimarySector, then map sectors]. Sector-map order can shift
    // across reconciles; the cursor walks the flat space modulo its total size, so a reshuffle only
    // changes which window a leaf lands in, not its eventual coverage.
    const std::size_t sectorCount = 1u + m_Impl->Sectors.size();

    // The oversize list is short, so every window scans it whole.
    const uint32 staleOversize = CountStaleOversizeEntries(*m_Impl, world);
    std::size_t total = 0;
    for (std::size_t i = 0; i < sectorCount; ++i)
        total += ValidationSectorAt(*m_Impl, i).Leaves.size();
    if (total == 0)
        return staleOversize;

    const std::size_t count = std::min<std::size_t>(budget, total);
    std::size_t flat = static_cast<std::size_t>(cursor % total);
    cursor += count;

    // Locate the sector containing the flat start index (skips empties;
    // total > 0 guarantees termination).
    std::size_t sectorIdx = 0;
    while (flat >= ValidationSectorAt(*m_Impl, sectorIdx).Leaves.size())
    {
        flat -= ValidationSectorAt(*m_Impl, sectorIdx).Leaves.size();
        ++sectorIdx;
    }

    uint32 stale = 0;
    for (std::size_t visited = 0; visited < count; ++visited)
    {
        const Internal::TlasLeaf& leaf = ValidationSectorAt(*m_Impl, sectorIdx).Leaves[flat];
        if (world.IsValid(leaf.Entity))
        {
            const auto* wt = world.GetComponent<Components::WorldTransform>(leaf.Entity);
            if (wt && wt->Version != leaf.CachedXfVersion)
                ++stale;
        }
        if (++flat >= ValidationSectorAt(*m_Impl, sectorIdx).Leaves.size())
        {
            flat = 0;
            do
            {
                sectorIdx = (sectorIdx + 1) % sectorCount;
            } while (ValidationSectorAt(*m_Impl, sectorIdx).Leaves.empty());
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

bool SceneTlas::HasChangedIn(const Mathematics::WorldPosition& anchor, const Mathematics::AABB& box,
                             uint64 version) const
{
    // The leaf boxes and `box` are 32-bit values in frames of their own, so a box that only just misses counts too.
    constexpr float32 kRoundingMeters = 0.1f;
    const Mathematics::Vector3 slack(kRoundingMeters, kRoundingMeters, kRoundingMeters);
    std::shared_lock lock(m_Impl->Mutex);
    return version > Version() ||
           m_Impl->Changes.MeetsSince(version, {anchor + (box.min - slack), anchor + (box.max + slack)});
}

uint64 SceneTlas::GetRefitLeafCountForTesting() const
{
    std::shared_lock lock(m_Impl->Mutex);
    return m_Impl->RefitLeafCount;
}

uint64 SceneTlas::GetLeafCountForTesting() const
{
    std::shared_lock lock(m_Impl->Mutex);
    uint64 leaves = m_Impl->PrimarySector.EntityToLeaf.size();
    for (const auto& kv : m_Impl->Sectors)
        leaves += kv.second->EntityToLeaf.size();
    return leaves;
}

uint64 SceneTlas::GetRoutedRecordCountForTesting() const
{
    std::shared_lock lock(m_Impl->Mutex);
    return m_Impl->RoutedRecordCount;
}

uint64 SceneTlas::GetGatheredRecordCountForTesting() const
{
    return m_Impl->GatheredRecordCount;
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

uint32 SceneTlas::GetNodesVisitedByLastRayForTesting() const
{
    return Internal::NodesVisitedByLastRayOnThisThread();
}

uint64 SceneTlas::GetReconcileCountForTesting() const
{
    std::shared_lock lock(m_Impl->Mutex);
    return m_Impl->ReconcileCount;
}

uint64 SceneTlas::GetCostRebuildCountForTesting() const
{
    std::shared_lock lock(m_Impl->Mutex);
    return m_Impl->CostRebuildCount;
}

namespace
{
// The sum of the surface areas of the inner nodes that the root of `sector` reaches; dead slots are not reached.
float64 WalkedInnerArea(const Internal::SectorState& sector)
{
    float64 sum = 0.0;
    if (sector.Nodes.empty())
        return sum;
    std::vector<uint32> pending{0u};
    while (!pending.empty())
    {
        const Internal::TlasNode& node = sector.Nodes[pending.back()];
        pending.pop_back();
        if (node.LeafCount > 0u)
            continue;
        sum += node.Bounds.SurfaceArea();
        pending.push_back(node.Left);
        pending.push_back(node.Right);
    }
    return sum;
}
} // namespace

SceneTlas::SectorForTesting SceneTlas::GetSectorForTesting(const Mathematics::Vector3Int& sector) const
{
    std::shared_lock lock(m_Impl->Mutex);
    const Internal::SectorState* state = Internal::TryGetSector(*m_Impl, sector);
    if (!state)
        return {};
    return {true, state->EntityToLeaf.size(), state->Leaves.capacity(), state->InnerArea, WalkedInnerArea(*state)};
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

uint64 FirstVersionOfATree()
{
    constexpr uint32 kVersionBits = 40u; // a million versions a second for twelve days
    static std::atomic<uint64> s_Trees{0u};
    return (s_Trees.fetch_add(1u, std::memory_order_relaxed) + 1u) << kVersionBits;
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
using RefitInput = SceneTlasImpl::RefitInput;

// Build a TlasLeaf from a routed record, its box in the frame of `owningSector`. The leaf is
// initially un-parented (ParentNode left at 0, which a rebuild or PatchInsertLeaf overwrites).
TlasLeaf MakeLeaf(const RefitInput& record, const Vector3Int& owningSector)
{
    TlasLeaf leaf{};
    leaf.Entity          = record.Entity;
    leaf.Bounds          = ShiftToSector(record.Bounds, owningSector);
    leaf.LayerMask       = record.Layers;
    leaf.InstanceMask    = InstanceMaskOf(record.Layers);
    leaf.CachedXfVersion = record.Version;
    leaf.Model           = record.Model;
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
        sector.DeadNodes = 0u;
        sector.PatchEditsSinceBuild = 0u;
        sector.InnerArea = 0.0;
        sector.InnerAreaAtBuild = 0.0;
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

// What one routing pass changes, beyond the leaves: the sectors to rebuild or refit at its end, and
// whether the set of occupied sectors may have changed, so that the tree over them is rebuilt. With
// PatchTrees, an edit changes the tree of its sector at once, unless that sector is to be rebuilt.
struct ReconcileChanges
{
    FastHashSet<Vector3Int, SectorKeyHash>& Rebuild;
    FastHashSet<Vector3Int, SectorKeyHash>& Refit;
    bool                                    PatchTrees = false;
    bool                                    OccupancyChanged = false;

    bool PatchesSector(const Vector3Int& key) const { return PatchTrees && !Rebuild.contains(key); }
};

// The sets of one routing pass, emptied. A pass runs under the TLAS's unique lock and does not nest,
// so the TLAS instances of one thread take these per-thread sets in turn and keep their capacity.
ReconcileChanges BeginChanges(bool patchTrees)
{
    thread_local FastHashSet<Vector3Int, SectorKeyHash> tl_SectorsRebuild;
    thread_local FastHashSet<Vector3Int, SectorKeyHash> tl_SectorsRefit;
    tl_SectorsRebuild.clear();
    tl_SectorsRefit.clear();
    return ReconcileChanges{tl_SectorsRebuild, tl_SectorsRefit, patchTrees};
}

// Inserts a leaf of `record` into each sector of `replicas`.
void InsertReplicas(SceneTlasImpl& impl, const RefitInput& record, std::span<const Vector3Int> replicas,
                    ReconcileChanges& changes)
{
    for (const Vector3Int& key : replicas)
    {
        bool created = false;
        SectorState& sector = GetOrCreateSector(impl, key, created);
        changes.OccupancyChanged = changes.OccupancyChanged || created || sector.Leaves.empty();
        const TlasLeaf leaf = MakeLeaf(record, key);
        LogChange(impl, {key, leaf.Bounds});
        if (changes.PatchesSector(key))
        {
            if (PatchInsertLeaf(sector, leaf))
                changes.Rebuild.insert(key);
            continue;
        }
        sector.EntityToLeaf[record.Entity] = static_cast<uint32>(sector.Leaves.size());
        sector.Leaves.push_back(leaf);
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
        if (const auto leafIt = sector->EntityToLeaf.find(eid); leafIt != sector->EntityToLeaf.end())
            LogChange(impl, {key, sector->Leaves[leafIt->second].Bounds});
        if (changes.PatchesSector(key))
        {
            if (PatchRemoveLeaf(*sector, eid))
                changes.Rebuild.insert(key);
        }
        else
        {
            // The compaction at the end of the pass reads the map; the leaf goes then.
            sector->EntityToLeaf.erase(eid);
            changes.Rebuild.insert(key);
        }
        if (sector->EntityToLeaf.empty())
        {
            sector->EmptiedStamp = ++impl.EmptiedSectorStamp;
            changes.OccupancyChanged = true;
        }
    }
}

// Stores `record`'s masks and model in its leaf of each sector of `replicas`, and its box and version when they
// changed. DeriveSectorBox and the shift are deterministic, so a bitwise difference means a move.
void RefitReplicas(SceneTlasImpl& impl, const RefitInput& record, std::span<const Vector3Int> replicas,
                   ReconcileChanges& changes)
{
    for (const Vector3Int& key : replicas)
    {
        SectorState* sector = TryGetSector(impl, key);
        if (!sector) continue;
        auto leafIt = sector->EntityToLeaf.find(record.Entity);
        if (leafIt == sector->EntityToLeaf.end()) continue;
        const uint32 leafIndex = leafIt->second;
        TlasLeaf& leaf = sector->Leaves[leafIndex];
        const AABB local = ShiftToSector(record.Bounds, key);
        const bool moved = record.Version != leaf.CachedXfVersion || !(local == leaf.Bounds);
        if (moved || leaf.LayerMask != record.Layers || leaf.Model != record.Model)
            PushMove({key, leaf.Bounds}, {key, local}, [&impl](const SectorBox& box) { LogChange(impl, box); });
        leaf.LayerMask    = record.Layers;
        leaf.InstanceMask = InstanceMaskOf(record.Layers);
        leaf.Model        = record.Model;
        if (moved)
        {
            leaf.Bounds          = local;
            leaf.CachedXfVersion = record.Version;
            if (changes.PatchesSector(key))
            {
                PatchRefitLeaf(*sector, leafIndex);
                continue;
            }
            sector->DirtyLeavesScratch.push_back(leafIndex);
            changes.Refit.insert(key);
        }
    }
}

// Moves `record`'s leaves from `current` to `target`: drops the sectors only in `current`, refits the
// shared ones and inserts the new ones. The caller then stores `target` as the replica set.
void MigrateReplicas(SceneTlasImpl& impl, const RefitInput& record,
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
    RemoveReplicas(impl, record.Entity, dropped, changes);
    RefitReplicas(impl, record, shared, changes);
    InsertReplicas(impl, record, added, changes);
}

// Writes `record`'s entry in the oversize list, adding it when the entity has none.
void StoreOversizeEntry(SceneTlasImpl& impl, const RefitInput& record)
{
    TlasLeaf entry = MakeLeaf(record, record.Bounds.Sector);
    const auto [indexIt, inserted] =
        impl.OversizeIndex.try_emplace(record.Entity, static_cast<uint32>(impl.Oversize.size()));
    if (inserted)
    {
        LogChange(impl, record.Bounds);
        impl.Oversize.push_back(entry);
        return;
    }
    TlasLeaf& stored = impl.Oversize[indexIt->second];
    const SectorBox before{stored.OwningSector, stored.Bounds};
    if (stored.CachedXfVersion != entry.CachedXfVersion || stored.LayerMask != entry.LayerMask ||
        stored.Model != entry.Model || before.Sector != record.Bounds.Sector || !(before.Local == record.Bounds.Local))
        PushMove(before, record.Bounds, [&impl](const SectorBox& box) { LogChange(impl, box); });
    stored = entry;
}

// Removes `eid`'s entry from the oversize list, if it has one: the last entry takes its place.
void EraseOversizeEntry(SceneTlasImpl& impl, GameEngine::ECS::EntityHandle eid)
{
    const auto indexIt = impl.OversizeIndex.find(eid);
    if (indexIt == impl.OversizeIndex.end())
        return;
    const uint32 index = indexIt->second;
    LogChange(impl, {impl.Oversize[index].OwningSector, impl.Oversize[index].Bounds});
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
void ReconcileRecord(SceneTlasImpl& impl, const RefitInput& record, SceneTlasImpl::ReplicaSet& newReplicas,
                     ReconcileChanges& changes)
{
    ++impl.RoutedRecordCount;
    const GameEngine::ECS::EntityHandle eid = record.Entity;
    const SectorBox& bounds = record.Bounds;
    const bool oversize = BuildReplicaSet(bounds, newReplicas);
    SceneTlasImpl::ReplicaSet& currentReplicas = impl.EntityToSectors[eid];

    if (oversize)
    {
        RemoveReplicas(impl, eid, currentReplicas, changes);
        currentReplicas.Clear();
        impl.EntityStableAabb.erase(eid);
        StoreOversizeEntry(impl, record);
        return;
    }

    if (currentReplicas.Empty())
    {
        // A new entity, or one that leaves the oversize list.
        EraseOversizeEntry(impl, eid);
        InsertReplicas(impl, record, newReplicas, changes);
        currentReplicas = newReplicas;
        impl.EntityStableAabb[eid] = bounds;
        return;
    }

    if (currentReplicas.Size() == newReplicas.Size() && ReplicaSetHolds(currentReplicas, newReplicas))
    {
        RefitReplicas(impl, record, currentReplicas, changes);
        return;
    }

    const auto stableIt = impl.EntityStableAabb.find(eid);
    if (stableIt != impl.EntityStableAabb.end() && WithinHysteresis(bounds, stableIt->second))
    {
        if (ReplicaSetHolds(currentReplicas, newReplicas))
        {
            RefitReplicas(impl, record, currentReplicas, changes);
            return;
        }
        SceneTlasImpl::ReplicaSet held = currentReplicas;
        for (const Vector3Int& key : newReplicas)
            if (!ReplicaSetContains(held, key)) held.PushBack(key);
        if (held.Size() <= kMaxReplicaSectors)
        {
            MigrateReplicas(impl, record, currentReplicas, held, changes);
            currentReplicas = held;
            return;
        }
    }

    MigrateReplicas(impl, record, currentReplicas, newReplicas, changes);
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

namespace
{

// The empty sectors that a pass with PatchTrees keeps in the map with their storage: the ones emptied
// last, so that a row that comes back or enters another kept sector requests no memory. A whole
// reconcile drops them all.
constexpr uint32 kMaxKeptEmptySectors = 4u;

bool IsEmptySector(const SectorState& sector)
{
    return sector.Leaves.empty() && sector.EntityToLeaf.empty();
}

// The EmptiedStamp of the kMaxKeptEmptySectors-th most recently emptied sector of the map; 0 when
// fewer sectors are empty.
uint64 OldestKeptEmptiedStamp(const SceneTlasImpl& impl)
{
    std::array<uint64, kMaxKeptEmptySectors> newest{};  // in descending order
    for (const auto& [key, state] : impl.Sectors)
    {
        if (!IsEmptySector(*state))
            continue;
        uint64 stamp = state->EmptiedStamp;
        for (uint64& slot : newest)
        {
            if (stamp > slot)
                std::swap(stamp, slot);
        }
    }
    return newest.back();
}

// The end of a routing pass: rebuilds or refits the sectors that the pass deferred, drops the sectors
// that lost their last entity beyond the kept ones, and rebuilds the tree over the occupied sectors
// when that set changed.
void FinishChanges(SceneTlasImpl& impl, ReconcileChanges& changes, bool primaryWasOccupied)
{
    // Rebuild dominates: a sector that had both a structural change and a refit only needs the rebuild.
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

    // Empty sectors past the kept ones go. The primary sector stays even when empty.
    const uint32 keptEmptyLimit = changes.PatchTrees ? kMaxKeptEmptySectors : 0u;
    const uint64 oldestKept = keptEmptyLimit > 0u ? OldestKeptEmptiedStamp(impl) : 0u;
    uint32 keptEmpty = 0u;
    bool sectorErased = false;
    for (auto it = impl.Sectors.begin(); it != impl.Sectors.end(); )
    {
        const bool empty = IsEmptySector(*it->second);
        if (empty && keptEmpty < keptEmptyLimit && it->second->EmptiedStamp >= oldestKept)
            ++keptEmpty;
        else if (empty)
        {
            it = impl.Sectors.erase(it);
            sectorErased = true;
            continue;
        }
        ++it;
    }

    // The tree over the occupied sectors follows the set of occupied sectors.
    if (changes.OccupancyChanged || sectorErased || primaryWasOccupied != !impl.PrimarySector.Leaves.empty())
        BuildTopLevel(impl);
}

// A sector is rebuilt when the surface area of its inner nodes passes this factor of the area at its
// last build: refits and in-place inserts grow the boxes, and a ray tests the nodes whose box it enters.
constexpr float64 kCostRebuildFactor = 1.5;

// The inner area of `sector` over its area at its last build; 0 when the build made no inner node.
float64 CostRatio(const SectorState& sector)
{
    return sector.InnerAreaAtBuild > 0.0 ? sector.InnerArea / sector.InnerAreaAtBuild : 0.0;
}

// The search of RebuildCostliestSector: the sector over the cost bound with the largest ratio, and how
// many sectors are over the bound.
struct CostliestSector
{
    SectorState* Sector = nullptr;
    float64      Ratio = kCostRebuildFactor;
    uint32       SectorsOverBound = 0u;

    void Consider(SectorState& sector)
    {
        const float64 ratio = CostRatio(sector);
        if (ratio <= kCostRebuildFactor)
            return;
        ++SectorsOverBound;
        if (ratio > Ratio)
        {
            Sector = &sector;
            Ratio = ratio;
        }
    }
};

}  // anon namespace

void RebuildCostliestSector(SceneTlasImpl& impl)
{
    CostliestSector costliest;
    costliest.Consider(impl.PrimarySector);
    for (auto& kv : impl.Sectors)
        costliest.Consider(*kv.second);
    impl.CostRebuildPending.store(costliest.SectorsOverBound > 1u, std::memory_order_release);
    if (!costliest.Sector)
        return;
    CompactAndRebuildSector(*costliest.Sector);
    ++impl.CostRebuildCount;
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

    // A per-thread scratch set that keeps its capacity across calls, as BeginChanges' sets do.
    thread_local FastHashSet<GameEngine::ECS::EntityHandle, GameEngine::ECS::EntityHandleHash> tl_SeenEntities;
    auto& seenEntities = tl_SeenEntities;
    seenEntities.clear();
    seenEntities.reserve(records.size());
    ReconcileChanges changes = BeginChanges(false);
    const bool primaryWasOccupied = !impl.PrimarySector.Leaves.empty();

    // Reusable scratch for per-record replica computation.
    SceneTlasImpl::ReplicaSet newReplicas;

    // 1. Route each record into its replica sectors or the oversize list.
    for (const auto& rec : records)
    {
        seenEntities.insert(rec.entity);
        const Components::LocalBounds& effectiveBounds = rec.hasBounds ? rec.bounds : kDefaultLocalBounds;
        const RefitInput record{rec.entity, rec.worldTransform.Version,
                                DeriveSectorBox(rec.worldTransform, effectiveBounds), rec.meshRenderer.RenderLayers,
                                ModelKeyOf(rec.meshRenderer)};
        ReconcileRecord(impl, record, newReplicas, changes);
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

    FinishChanges(impl, changes, primaryWasOccupied);
}

void RouteMovedRecords(SceneTlasImpl& impl, std::span<const SceneTlasImpl::RefitInput> records)
{
    ReconcileChanges changes = BeginChanges(true);
    const bool primaryWasOccupied = !impl.PrimarySector.Leaves.empty();
    SceneTlasImpl::ReplicaSet newReplicas;
    for (const RefitInput& record : records)
        ReconcileRecord(impl, record, newReplicas, changes);
    FinishChanges(impl, changes, primaryWasOccupied);
}

}  // namespace Internal

}  // namespace GameEngine::Scene
