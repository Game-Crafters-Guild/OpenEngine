// SceneTlas::RequestCurrent and WaitCurrent. The main thread copies what changed into a snapshot.
// One Submit task, which later requests poll, refits or reconciles from that snapshot or runs one
// cost rebuild. It reads only the snapshot and the tree, so it never races the ECS.

#include "Scene/SceneTlas.h"

#include <algorithm>
#include <cassert>
#include <span>
#include <vector>

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/CpuProfiler.h"
#include "ECS/ChangeFilter.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "TlasInternal.h"

namespace GameEngine::Scene
{

namespace
{

using Engine::Renderer::RenderExtractionSystem;

// The renderables: the same set extraction publishes to the GPU scene.
auto QueryRenderables(ECS::World& world)
{
    return world.Query<ECS::Read<Components::WorldTransform>, ECS::Read<Components::MeshRenderer>,
                       ECS::Optional<Components::LocalBounds>>();
}

// Every renderable, as the reconcile consumes it.
void GatherRecords(ECS::World& world, Internal::SceneTlasImpl& impl)
{
    std::vector<RenderExtractionSystem::WorldRenderableRecord>& records = impl.RecordSnapshot;
    records.clear();
    // An entity that left the world, draws no mesh or has its LocalBounds needs no recorded box.
    std::erase_if(impl.RecordedBounds, [&world](const auto& recorded) {
        const ECS::EntityHandle entity = recorded.first;
        return !world.IsValid(entity) || !world.HasComponent<Components::MeshRenderer>(entity) ||
               world.HasComponent<Components::LocalBounds>(entity);
    });
    impl.RecordedBoundsChanges.clear();
    QueryRenderables(world)
        .Each([&records, &impl](ECS::EntityHandle entity, const Components::WorldTransform& transform,
                         const Components::MeshRenderer& mesh, const Components::LocalBounds* bounds)
        {
            RenderExtractionSystem::WorldRenderableRecord record{};
            record.entity         = entity;
            record.worldTransform = transform;
            record.meshRenderer   = mesh;
            const Components::LocalBounds* rayBounds = impl.BoundsOrRecorded(entity, bounds);
            record.hasBounds      = rayBounds != nullptr;
            if (rayBounds)
                record.bounds = *rayBounds;
            records.push_back(record);
        });
}

using MovedChunk = Internal::SceneTlasImpl::MovedChunk;

void SnapshotMovedChunks(const Internal::SceneTlasImpl& impl, std::span<const MovedChunk> chunks,
                         std::vector<Internal::SceneTlasImpl::RefitInput>& snapshot)
{
    for (const MovedChunk& chunk : chunks)
    {
        for (std::size_t row = 0; row < chunk.Count; ++row)
        {
            Internal::SceneTlasImpl::RefitInput& input = snapshot[chunk.Offset + row];
            input.Entity      = chunk.Entities[row];
            input.Version     = chunk.Transforms[row].Version;
            input.Bounds      = Internal::DeriveCandidateBounds(
                chunk.Transforms[row],
                impl.BoundsOrRecorded(chunk.Entities[row], chunk.Bounds ? &chunk.Bounds[row] : nullptr));
            input.Layers      = chunk.Renderers[row].RenderLayers;
            input.Model       = Internal::ModelKeyOf(chunk.Renderers[row]);
        }
    }
}

// The renderables whose WorldTransform, LocalBounds or MeshRenderer was written since `gate`, as the
// refit reads them (52 bytes each). A fork-join over the changed chunks on `pool` derives the boxes; it
// runs between frames, so the chunks do not move.
void SnapshotMovedRenderables(ECS::World& world, Internal::SceneTlasImpl& impl, JobSystem::WorkStealingThreadPool* pool)
{
    const ECS::ChangeGate& gate = impl.TransformGate;
    std::vector<MovedChunk>& chunks = impl.MovedChunks;
    std::vector<Internal::SceneTlasImpl::RefitInput>& snapshot = impl.RefitSnapshot;
    chunks.clear();
    std::size_t total = 0;
    auto query = QueryRenderables(world);
    query.Changed<Components::WorldTransform, Components::LocalBounds, Components::MeshRenderer>(gate);
    query.BatchEach([&chunks, &total](const ECS::EntityHandle* entities, const Components::WorldTransform* transforms,
                                      const Components::MeshRenderer* renderers,
                                      const Components::LocalBounds* bounds, std::size_t count)
    {
        chunks.push_back({entities, transforms, bounds, renderers, count, total});
        total += count;
    });
    snapshot.resize(total);
    constexpr std::size_t kMinChunksPerTask = 4;
    if (!pool || chunks.size() < 2 * kMinChunksPerTask)
    {
        SnapshotMovedChunks(impl, chunks, snapshot);
        return;
    }
    const std::size_t tasks =
        std::min((chunks.size() + kMinChunksPerTask - 1) / kMinChunksPerTask,
                 std::max<std::size_t>(1, pool->GetWorkerCount()) * 4u);
    const std::size_t perTask = (chunks.size() + tasks - 1) / tasks;
    const std::size_t taskCount = (chunks.size() + perTask - 1) / perTask;
    const auto snapshotTask = [&impl, &chunks, perTask, &snapshot](std::size_t task)
    {
        const std::size_t begin = task * perTask;
        const std::span<const MovedChunk> part(chunks.data() + begin, std::min(perTask, chunks.size() - begin));
        SnapshotMovedChunks(impl, part, snapshot);
    };
    JobSystem::ParallelFor(pool, taskCount, snapshotTask);
}

// Adds each renderable in the tree whose recorded box was set or dropped since the last request to the refit's
// snapshot, which holds each entity once: two tasks of the refit must not write one leaf.
void SnapshotRecordedBoundsChanges(ECS::World& world, Internal::SceneTlasImpl& impl)
{
    if (impl.RecordedBoundsChanges.empty())
        return;
    impl.BeginDedup(world.GetEntityIndexBound());
    for (const Internal::SceneTlasImpl::RefitInput& moved : impl.RefitSnapshot)
        (void)impl.IsFirstInDedup(moved.Entity);
    for (const ECS::EntityHandle entity : impl.RecordedBoundsChanges)
    {
        if (!world.IsValid(entity) || !impl.EntityToSectors.contains(entity) || !impl.IsFirstInDedup(entity))
            continue;
        const auto* transform = world.GetComponent<Components::WorldTransform>(entity);
        const auto* renderer = world.GetComponent<Components::MeshRenderer>(entity);
        if (!transform || !renderer)
            continue;
        const auto* bounds = impl.BoundsOrRecorded(entity, world.GetComponent<Components::LocalBounds>(entity));
        impl.RefitSnapshot.push_back({entity, transform->Version, Internal::DeriveCandidateBounds(*transform, bounds),
                                      renderer->RenderLayers, Internal::ModelKeyOf(*renderer)});
    }
    impl.RecordedBoundsChanges.clear();
}

} // namespace

using RequestedWork = Internal::SceneTlasImpl::RequestedWork;

SceneTlas::Readiness SceneTlas::RequestCurrent(GameEngine::ECS::World& world)
{
    return Request(world, true);
}

SceneTlas::Readiness SceneTlas::Request(GameEngine::ECS::World& world, bool initialRequest)
{
    GE_CPU_PROFILE_SCOPE("SceneTlas.RequestCurrent");
    Internal::SceneTlasImpl& impl = *m_Impl;
    ++impl.RequestCount;
    if (impl.IsWorkInFlight())
        return Readiness::Updating;

    // The work that just finished may have failed, or a refit chunk of it, or
    // the refit met a renderable that is not in the tree: only a reconcile
    // restores coverage, so the tree is not ready until one has run.
    bool reconcile = impl.InFlightNeedsReconcile.exchange(false, std::memory_order_acq_rel);
    if (impl.InFlightFailedOrCancelled())
    {
        // The reconcile finds the leaves that the failed work already moved as they are.
        std::unique_lock lock(impl.Mutex);
        impl.Changes.AddEverything(impl.NextVersion());
        reconcile = true;
    }
    impl.InFlight = {};
    impl.DropRecordedBoundsOfAResetWorld(world);

    // Entry-sampled, as ECS/ChangeFilter.h requires: a write after this
    // sample is seen by the next request.
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    impl.SnapshotVersion = entryVersion;
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();
    reconcile = reconcile || !impl.Reconciled;
    if (structuralVersion != impl.StructuralVersion)
    {
        // A row that enters a chunk stamps it, so the refit below reads each new renderable and reports one that is
        // not in the tree. With no report, an equal count proves that none left the world. The count reads no row.
        reconcile = reconcile || QueryRenderables(world).Count() != impl.EntityToSectors.size();
        impl.StructuralVersion = structuralVersion;
    }

    JobSystem::WorkStealingThreadPool* pool = world.GetJobSystem();
    impl.InFlightPool = pool; // null: the work runs inline below
    if (reconcile)
    {
        GatherRecords(world, impl);
        impl.GatheredRecordCount += impl.RecordSnapshot.size();
        impl.TransformGate.LastRunVersion = entryVersion; // the records carry every transform and box
        impl.Reconciled = true;
        impl.InFlightWork = RequestedWork::Reconcile;
        if (PublishRequestedWork(pool))
            return Readiness::Updating;
        SyncFromRecords(impl.RecordSnapshot);
        return Readiness::Ready;
    }

    // A ray often follows another without any write grant. No column can be newer
    // than the world stamp, so the changed-chunk query would find nothing.
    if (impl.TransformGate.LastRunVersion == entryVersion)
    {
        impl.RefitSnapshot.clear();
    }
    else
    {
        ++impl.RefitScanCount;
        SnapshotMovedRenderables(world, impl, pool);
        impl.TransformGate.LastRunVersion = entryVersion;
    }
    SnapshotRecordedBoundsChanges(world, impl);
    if (impl.RefitSnapshot.empty())
    {
#ifndef NDEBUG
        // Nothing was written since the last request, so every leaf must be
        // current: a stale one means a WorldTransform writer bumped Version
        // without a write grant (the change filter never saw it). Sampled:
        // a bounded window on every 64th such request.
        constexpr uint32 kValidatorLeafBudget = 4096u;
        if ((++impl.ValidateCounter & 63u) == 0u)
        {
            const uint32 stale =
                CountStaleLeavesForValidationWindow(world, impl.ValidateCursor, kValidatorLeafBudget);
            if (stale != 0u)
            {
                Logger::Log::Error("[SceneTlas] {} leaf(s) stale with no WorldTransform write recorded "
                                   "since the last request: a writer changed a WorldTransform without a "
                                   "write grant (GetComponentForWrite, a Write<> query or "
                                   "StampComponentWriteBatch). Reconciling.",
                                   stale);
                impl.Reconciled = false;
                return Request(world, initialRequest);
            }
        }
#endif
        if (!initialRequest || !impl.CostRebuildPending.load(std::memory_order_acquire))
            return Readiness::Ready;
        // A sector stayed over the cost bound: this request rebuilds one. The answers of every query
        // stay the same, so Version holds.
        impl.InFlightWork = RequestedWork::CostRebuild;
        if (PublishRequestedWork(pool))
            return Readiness::Updating;
        RunRequestedWork();
        return Readiness::Ready;
    }

    impl.InFlightWork = RequestedWork::Refit;
    if (PublishRequestedWork(pool))
        return Readiness::Updating;
    RefitFromSnapshot();
    // A refit that needs a reconcile gets it now. The refit ran its own cost rebuild.
    return Request(world, false);
}

SceneTlas::Readiness SceneTlas::CheckRequest(GameEngine::ECS::World& world)
{
    Internal::SceneTlasImpl& impl = *m_Impl;
    if (impl.IsWorkInFlight())
        return Readiness::Updating;
    // A tree that nobody requested holds nothing, which is no answer for the world.
    const bool followUp = !impl.Reconciled || impl.InFlightNeedsReconcile.load(std::memory_order_acquire) ||
                          impl.InFlightFailedOrCancelled();
    return followUp ? RequestCurrent(world) : Readiness::Ready;
}

uint64 SceneTlas::SnapshotVersion() const
{
    return m_Impl->SnapshotVersion;
}

void SceneTlas::WaitCurrent(GameEngine::ECS::World& world)
{
    GE_CPU_PROFILE_SCOPE("SceneTlas.WaitCurrent");
    // After the first joined work, the requests of this call run no cost rebuild for a request with no
    // change, so one call waits for at most one such rebuild.
    bool initialRequest = true;
    while (Request(world, initialRequest) == Readiness::Updating)
    {
        JoinRequestedWork();
        initialRequest = false;
    }
}

void SceneTlas::RunRequestedWork()
{
    Internal::SceneTlasImpl& impl = *m_Impl;
    switch (impl.InFlightWork)
    {
    case RequestedWork::Reconcile:
        SyncFromRecords(impl.RecordSnapshot);
        return;
    case RequestedWork::Refit:
        RefitFromSnapshot();
        return;
    case RequestedWork::CostRebuild:
    {
        GE_CPU_PROFILE_SCOPE("SceneTlas.RebuildCostliestSector");
        std::unique_lock lock(impl.Mutex);
        Internal::RebuildCostliestSector(impl);
        return;
    }
    }
}

bool SceneTlas::PublishRequestedWork(JobSystem::WorkStealingThreadPool* pool)
{
    if (!pool)
        return false;
    m_Impl->InFlight = pool->Submit([this] { RunRequestedWork(); });
    return m_Impl->InFlight.IsValid();
}

void SceneTlas::JoinRequestedWork()
{
    JobSystem::TaskHandle& work = m_Impl->InFlight;
    if (!work.Cancel())
    {
        work.Wait();
        return;
    }
    // No worker had started it: it runs here. The canceled handle would make
    // the next request reconcile, so it is dropped.
    RunRequestedWork();
    work = {};
}

void SceneTlas::RefitFromSnapshot()
{
    GE_CPU_PROFILE_SCOPE("SceneTlas.RefitFromSnapshot");
    Internal::SceneTlasImpl& impl = *m_Impl;
    std::unique_lock lock(impl.Mutex);
    impl.RefitCandidates.swap(impl.RefitSnapshot);
    const SyncResult result = RefitResolvedCandidates(impl.InFlightPool);
    impl.RefitCandidates.swap(impl.RefitSnapshot);
    impl.InFlightNeedsReconcile.store(result.NeedsReconcile, std::memory_order_release);
}

} // namespace GameEngine::Scene
