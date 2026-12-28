#include "ECS/World.h"
#include "ECS/Archetype/ArchetypeMatchCache.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/ComponentMigration.h"
#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/Components.h"
#include "ECS/Entity.h"
#include "ECS/StructuralChangeRefusal.h"
#include "ECS/ClonePlan.h"
#include "CloneCopies.h"
#include "KeptSceneDataSnapshot.h"
#include "KnownParents.h"
#include "WorldSnapshotEnvelope.h"
#include "Component/ComponentLayoutHistory.h"
#include "ECS/EntityRemap.h"
#include "ECS/Query.h"
#include "ECS/StampAudit.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/SystemWaveTrace.h"
#include "ECS/UnresolvedComponentStore.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"
#include "Types/GeometricReserve.h"
#include "Types/StringUtils.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstring>
#include <mutex>
#include <new>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <typeindex>

namespace GameEngine
{
namespace ECS
{

namespace
{
std::atomic<uint64> g_nextWorldId{1u};

// The cause and the fix of a create that memory refused: the log line and DescribeCreateRefusal state it.
constexpr std::string_view kOutOfMemorySentence =
    "the process has no memory for more entities. Remove objects, or build each repeated object from fewer "
    "entities.";

void ReportRemovalFailure(EntityHandle entity, ComponentTypeId typeId, const char* reason) noexcept
{
    // Diagnostics must not become a second teardown failure (including OOM).
    try
    {
        Logger::Log::Error("[ECS] OnRemove notification threw for entity {}, component {}: {}. "
                           "The entity is still destroyed; cleanup owned by the callback may be "
                           "incomplete, so it must release or transfer its resources without throwing",
                           entity.ToString(), typeId, reason);
    }
    catch (...)
    {
    }
}

// ProcessCommands reads this many buffer pointers under one shared lock, into a stack array.
constexpr size_t kBuffersPerRead = 32;
using CommandBufferBatch = std::array<CommandBuffer*, kBuffersPerRead>;

// Copies the pointers of buffers [first, min(first + kBuffersPerRead, end)) to the batch, from
// slot 0. The caller holds the world's lock.
void ReadCommandBufferBatch(const std::vector<std::unique_ptr<CommandBuffer>>& buffers, size_t first, size_t end,
                            CommandBufferBatch& batch)
{
    const size_t batchEnd = std::min(first + kBuffersPerRead, end);
    for (size_t bufferIndex = first; bufferIndex < batchEnd; ++bufferIndex)
        batch[bufferIndex - first] = buffers[bufferIndex].get();
}

constexpr const char* kHookReason =
    "An OnAdd, OnSet or OnRemove hook cannot change its own world at once: the world is locked while the hook runs. "
    "Queue the change with World::AddComponent, World::RemoveComponent or World::DestroyEntity.";
constexpr const char* kDestroyedEntityReason =
    "An OnRemove hook cannot add a component to its entity or set one while the entity is destroyed: the entity is "
    "gone after the hook. Put the component on another entity.";
constexpr const char* kWorldEndsReason =
    "An OnRemove hook cannot change its own world while the world is cleared or destroyed: each of its entities goes. "
    "Make the change after it.";
constexpr const char* kUndoableDestroyReason =
    "An OnRemove hook asked for a change of its own world while its entity was deleted in the editor. The change is "
    "not made, because an undo brings back only the deleted entity. If the other entity must go or change too, do it "
    "in the editor as well.";
constexpr const char* kCaptureHookReason =
    "An OnCapture hook cannot change its own world: the world is locked while the hook runs. Change only the copy that "
    "the hook gets.";

// The newest refusal of this thread, or null. Trivially destructible, so ~World may read it during process shutdown.
thread_local const Detail::RefusalRecord* t_Refusal = nullptr;

// The newest refusal of this thread for `world`, or null. A hook of another World can run inside the hook of `world`.
const Detail::RefusalRecord* FindRefusal(const World* world)
{
    const Detail::RefusalRecord* record = t_Refusal;
    while (record && record->Owner != world)
        record = record->Outer;
    return record;
}

// The refusal of a hook whose deferred requests are queued.
Detail::RefusalRecord HookRecord(const World& world, ComponentTypeId typeId)
{
    return {.Owner = &world,
            .Reason = kHookReason,
            .Kind = Detail::RefusalKind::ImmediateRequests,
            .HookedComponent = typeId};
}

// `reason` with the component of the hook that `record` is for.
std::string DescribeRefusal(const Detail::RefusalRecord& record, const char* reason)
{
    std::string text = reason;
    if (const IComponentHandler* handler = ComponentRegistry::GetHandler(record.HookedComponent))
        text += std::string(" The hook belongs to the component ") + handler->GetTypeName() + ".";
    return text;
}

// While it lives, a hook of `record.Owner` runs on this thread.
struct HookScope
{
    Detail::RefusalRecord Record;
    explicit HookScope(const Detail::RefusalRecord& record) : Record(record)
    {
        Record.Outer = t_Refusal;
        t_Refusal = &Record;
    }
    ~HookScope() { t_Refusal = Record.Outer; }
    HookScope(const HookScope&) = delete;
    HookScope& operator=(const HookScope&) = delete;
};
} // namespace

// ComponentTypeId is a consteval FNV-1a hash of the normalized type name (ECS/Component/ComponentTypeName.h).
// A runtime-keyed blob component gets its ID from Hashing::Fnv1a64(name) in ComponentRegistry.

thread_local World::ThreadLocalBuffers World::tlBuffers;

// ============================================================================
// Archetype implementation — colocated ArchetypeTable as sole storage
// ============================================================================

Archetype::Archetype(const ComponentSignature& sig, World* w)
    : signature(sig), world(w)
{
    // Check whether any registered OnRemove hooks overlap with this archetype's components.
    if (world)
    {
        m_HasRemoveHooks = signature.Intersects(world->GetRemoveHookSignature());
    }
}

void Archetype::RefreshRemoveHooks()
{
    if (world)
    {
        m_HasRemoveHooks = signature.Intersects(world->GetRemoveHookSignature());
    }
}

void Archetype::Reserve(size_t count)
{
    std::unique_lock lock(mutex);
    if (m_Table)
    {
        m_Table->Reserve(static_cast<uint32_t>(count));
    }
}

EntityLocation Archetype::AddEntityUnsafe(EntityHandle entity)
{
    // No lock — caller must hold worldMutex.
    if (!m_Table) [[unlikely]]
    {
        // An entity without components has no row. A component of an unknown size has no column, so its value would be lost.
        if (!signature.GetComponents().empty())
            Logger::Log::Error("[ECS] Archetype::AddEntityUnsafe called without table");
        return {};
    }
    EntityLocation loc = m_Table->AddEntity(entity);
    // Every row enters a chunk through this Append or the run in AddEntitiesUnsafe.
    // This stamp makes new and moved rows visible to gated consumers. Stamps start
    // at zero ("never changed"), so correctness depends on this stamp, not on zero-init.
    if (world)
        m_Table->StampAllColumnVersions(loc.ChunkIndex, world->NextRowVersion());
    return loc;
}

RowRun Archetype::AddEntitiesUnsafe(std::span<const EntityHandle> entities)
{
    // No lock — caller must hold worldMutex.
    if (!m_Table) [[unlikely]]
    {
        Logger::Log::Error("[ECS] Archetype::AddEntitiesUnsafe called without table");
        return {};
    }
    const RowRun run = m_Table->AddEntities(entities);
    // One stamp for the run: its rows are one structural write (see AddEntityUnsafe).
    if (world)
        m_Table->StampAllColumnVersions(run.ChunkIndex, world->NextRowVersion());
    return run;
}

EntityHandle Archetype::RemoveEntityUnsafe(EntityLocation loc)
{
    // No lock — caller must hold worldMutex.
    if (!m_Table) [[unlikely]]
        return EntityHandle{};

    EntityHandle moved = m_Table->RemoveEntity(loc);
    // Change signaling: the removal wrote the table's last row into the vacated
    // slot, so every column of loc's chunk changed for gated consumers (all
    // destroy paths, remove-component moves, the MoveEntity source side).
    // A chunk that the removal emptied has left the table and gets no stamp.
    if (world && loc.ChunkIndex < m_Table->GetChunkCount())
        m_Table->StampAllColumnVersions(loc.ChunkIndex, world->NextRowVersion());

    // The table's last row now sits at loc.
    if (moved.IsValid() && world)
    {
        world->UpdateEntityLocationUnsafe(moved, this, loc);
    }

    return moved;
}

void Archetype::InitializeTable()
{
    // Build the colocated ArchetypeTable from the registered component sizes. Uses the shared
    // BuildSortedComponentMetas so the column sizing/alignment rule has a single definition (the
    // hot-reload migration path uses the same helper — they must never disagree on stride).
    if (!world)
        return;
    const std::vector<ComponentMeta> metas =
        BuildSortedComponentMetas(signature.GetComponents(), world->GetComponentSizes());
    if (!metas.empty())
        m_Table.emplace(std::span<const ComponentMeta>(metas));
}

// ============================================================================
// World implementation
// ============================================================================

namespace
{
// Live-world registry (C12 reload migration): every constructed World joins so
// MigrateComponentLayoutAcrossWorlds can reach ALL worlds holding a migrating
// component, not only the caller's. Function-local statics — worlds can be
// constructed before main in tests. Lock order: this mutex is taken BEFORE any
// worldMutex (both the sweep and ~World follow it).
//
// Each linked copy of the ECS code owns its own registry. Every product binary
// (Editor, Player, GameEngine.Native, native user modules) links the Engine
// import library and reaches the one copy inside Engine.dll; only test
// executables that link the ECS object library directly own a registry of
// their own. The sweep therefore always migrates the explicitly-passed target
// and the registry only ADDS coverage.
std::mutex& LiveWorldsMutex()
{
    static std::mutex m;
    return m;
}

std::vector<World*>& LiveWorlds()
{
    static std::vector<World*> worlds;
    return worlds;
}
} // namespace

// Weak lifetime marker for external subscriptions. Keeping this marker alive
// does not keep the World alive; UnregisterLiveComponentHook uses the registry
// lifetime lock before touching a World. Constructed/deleted in this ECS image.
struct ComponentHookSubscriptionState {};

World::World(JobSystem::WorkStealingThreadPool* js)
    : World(WorldConfig{}, js)
{
}

World::World(const WorldConfig& cfg, JobSystem::WorkStealingThreadPool* js)
    : m_WorldId(g_nextWorldId.fetch_add(1u, std::memory_order_relaxed))
    , m_ArchetypeMatches(std::make_unique<ArchetypeMatchCache>())
    , jobSystem(js)
    , config(cfg)
{
    entityMetadata.Reserve(config.ExpectedEntityCount);

    // Command buffers are created lazily by GetCommandBuffer() on each
    // thread's first deferred op. Eagerly allocating one per worker thread
    // cost hardware_concurrency x ~3MB (96MB/World on a 32-thread machine)
    // for buffers most threads never touched.

    if (config.EnableDebugLogging)
    {
        Logger::Log::Info("[ECS] World initialized with config - entities: {}, command buffer size: {} (lazy per-thread)",
                          config.ExpectedEntityCount, config.CommandBufferSize);
    }
    // Publish only a fully constructed World. Allocation/logging failure before
    // this point must not leave a dangling entry for subscriptions or migration.
    std::lock_guard<std::mutex> lock(LiveWorldsMutex());
    LiveWorlds().push_back(this);
}

World::~World()
{
    {
        std::lock_guard<std::mutex> lock(LiveWorldsMutex());
        auto& worlds = LiveWorlds();
        worlds.erase(std::remove(worlds.begin(), worlds.end(), this), worlds.end());
    }
    // The weak subscription marker may remain lockable during member teardown.
    // Unsubscribe must resolve the World through the registry, where it is gone.
    // Do not touch the thread_local `tlBuffers` map here: at process exit it can be destroyed first.
    // The entries of other threads for this World stay; their key, the WorldId, is never reused.
    //
    // We still want to fire OnRemove hooks so user code can release external
    // resources (asset refs, GPU handles) deterministically. InvokeAllRemoveHooks
    // only reads archetype storage; it does not touch any TLS.
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    InvokeAllRemoveHooks();
    archetypes.clear();
    entityMetadata.Clear();
    freeIndices.clear();
    componentSizes.clear();
    commandBuffers.clear();
    entityCount.store(0, std::memory_order_relaxed);
    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    ++m_WorldGeneration;
    bulkOperationMode = false;
}

bool World::SetStepHooks(StepHooks hooks)
{
    const auto nameOf = [](const char* owner) { return owner ? owner : "an unnamed owner"; };
    if (!hooks.IsEmpty() && !hooks.Context)
    {
        Logger::Log::Error("[ECS] World::SetStepHooks: '{}' gives no Context, and the Context is the owner's token. "
                           "Set StepHooks::Context to an object that the owner keeps.",
                           nameOf(hooks.Owner));
        return false;
    }
    if (!hooks.IsEmpty() && !m_StepHooks.IsEmpty() && hooks.Context != m_StepHooks.Context)
    {
        Logger::Log::Error("[ECS] World::SetStepHooks: the step hooks of this world belong to '{}', so '{}' cannot "
                           "install its own. One owner holds a world's step hooks: clear them first with "
                           "SetStepHooks({{}}) where '{}' installed them.",
                           nameOf(m_StepHooks.Owner), nameOf(hooks.Owner), nameOf(m_StepHooks.Owner));
        return false;
    }
    m_StepHooks = std::move(hooks);
    return true;
}

std::optional<uint64> World::FindLiveEntityHandleEpoch(uint64 worldId)
{
    std::lock_guard<std::mutex> lock(LiveWorldsMutex());
    for (const World* world : LiveWorlds())
    {
        if (world->m_WorldId == worldId)
            return world->m_EntityHandleEpoch;
    }
    return std::nullopt;
}

bool World::IsEntityHandleRunLive(EntityHandleRun run)
{
    if (!run.IsValid())
        return false;
    return FindLiveEntityHandleEpoch(run.WorldId) == run.Epoch;
}

UnresolvedComponentStore& World::GetUnresolvedComponents()
{
    if (!m_UnresolvedComponents)
        m_UnresolvedComponents = std::make_unique<UnresolvedComponentStore>();
    return *m_UnresolvedComponents;
}

void World::RefreshArchetypeRemoveHooks()
{
    for (auto& [sig, archetype] : archetypes)
    {
        archetype->RefreshRemoveHooks();
    }
}

World::ComponentHookStorage World::GetComponentHookStorage(ComponentHookKind kind)
{
    switch (kind)
    {
    case ComponentHookKind::Add: return {m_OnAddHooks, m_AddHookSignature};
    case ComponentHookKind::Set: return {m_OnSetHooks, m_SetHookSignature};
    case ComponentHookKind::Remove: return {m_OnRemoveHooks, m_RemoveHookSignature};
    case ComponentHookKind::Capture: return {m_OnCaptureHooks, m_CaptureHookSignature};
    }
    throw std::invalid_argument("Unknown component hook kind");
}

ComponentHookToken World::InstallComponentHook(ComponentHookKind kind, ComponentTypeId typeId, ComponentHook hook)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    if (m_NextComponentHookId == 0)
        throw std::overflow_error("World component hook registration IDs exhausted");
    hook.RegistrationId = m_NextComponentHookId++;
    auto storage = GetComponentHookStorage(kind);
    const bool hadSignature = storage.Signature.Contains(typeId);
    // Both containers can allocate. Publish the hook only after its signature
    // exists, and roll back that signature if map insertion fails.
    storage.Signature.Add(typeId);
    try
    {
        storage.Hooks.InsertOrAssign(typeId, hook);
    }
    catch (...)
    {
        if (!hadSignature)
            storage.Signature.Remove(typeId);
        throw;
    }
    if (kind == ComponentHookKind::Remove)
        RefreshArchetypeRemoveHooks();
    return {m_WorldId, typeId, kind, hook.RegistrationId};
}

bool World::UnregisterComponentHook(ComponentHookToken token)
{
    if (!token || token.m_WorldId != m_WorldId)
        return false;
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    auto storage = GetComponentHookStorage(token.m_Kind);
    const ComponentHook* hook = storage.Hooks.Find(token.m_Component);
    if (!hook || hook->RegistrationId != token.m_RegistrationId)
        return false;
    storage.Hooks.Erase(token.m_Component);
    storage.Signature.Remove(token.m_Component);
    if (token.m_Kind == ComponentHookKind::Remove)
        RefreshArchetypeRemoveHooks();
    return true;
}

ScopedSubscription World::CreateComponentHookSubscription(ComponentHookToken token)
{
    if (!token)
        return {};
    try
    {
        if (!m_HookSubscriptionState)
            m_HookSubscriptionState = std::make_shared<ComponentHookSubscriptionState>();
        // Both the callable and its std::function manager are compiled here,
        // never in the subscribing native DLL. No raw World pointer is captured.
        return {m_HookSubscriptionState, [token] { UnregisterLiveComponentHook(token); }};
    }
    catch (...)
    {
        // A failed scope allocation must not leave an unreachable registration.
        UnregisterComponentHook(token);
        throw;
    }
}

void World::UnregisterLiveComponentHook(ComponentHookToken token)
{
    // Match the reload migrator's lifetime protocol: registry before worldMutex.
    // ~World removes itself under this lock before invoking hooks or destroying
    // storage. A locked weak marker alone would not protect the World itself.
    std::lock_guard<std::mutex> registryLock(LiveWorldsMutex());
    for (World* world : LiveWorlds())
    {
        if (world->GetWorldId() == token.m_WorldId)
        {
            world->UnregisterComponentHook(token);
            return;
        }
    }
}

void World::CheckRemovalReentry() const
{
    if (const Detail::RefusalRecord* record = FindRefusal(this))
        throw std::logic_error(DescribeRefusal(*record, record->Reason));
}

// No entity is under removal, so no destroy counts as a duplicate and every structural request throws.
StructuralChangeRefusal::StructuralChangeRefusal(const World& world, const char* reason)
    : m_Record{.Owner = &world, .Reason = reason, .Outer = t_Refusal}
{
    t_Refusal = &m_Record;
}

StructuralChangeRefusal::~StructuralChangeRefusal()
{
    t_Refusal = m_Record.Outer;
}

bool World::IsRemovingOnThisThread() const
{
    return FindRefusal(this) != nullptr;
}

bool World::IsDuplicateRemoval(EntityHandle entity) const
{
    const Detail::RefusalRecord* record = FindRefusal(this);
    return record && (record->Kind == Detail::RefusalKind::WorldEnds || record->Entity == entity);
}

bool World::IsQueued(const Command& command) const
{
    const Detail::RefusalRecord* record = FindRefusal(this);
    if (!record)
        return true;
    const bool isRemoval = command.type == Command::DESTROY_ENTITY || command.type == Command::REMOVE_COMPONENT;
    if (isRemoval && IsDuplicateRemoval(command.entity))
        return false;
    if (command.entity.IsValid() && command.entity == record->Entity)
        throw std::logic_error(DescribeRefusal(*record, kDestroyedEntityReason));
    switch (record->Kind)
    {
    case Detail::RefusalKind::ImmediateRequests: return true;
    case Detail::RefusalKind::UndoableDestroy:
        // The editor deletes the children first, so the other entity can be gone.
        if (command.type == Command::CREATE_ENTITY || IsValid(command.entity))
            Logger::Log::Warning("[ECS] {}", DescribeRefusal(*record, record->Reason));
        return false;
    case Detail::RefusalKind::WorldEnds:
        if (command.type != Command::CREATE_ENTITY)
            return false;
        break;
    case Detail::RefusalKind::EachRequest: break;
    }
    throw std::logic_error(DescribeRefusal(*record, record->Reason));
}

void World::InvokeRemoveHook(ComponentTypeId typeId, EntityHandle entity, void* ptr) const
{
    const ComponentHook* hook = m_OnRemoveHooks.Find(typeId);
    if (!hook)
        return;
    // The entity stays, so a destroy of it is a change like each other one.
    const HookScope scope(HookRecord(*this, typeId));
    hook->Invoke(*this, entity, ptr, hook->UserData);
}

void World::InvokeAddHook(ComponentTypeId typeId, EntityHandle entity, void* ptr) const
{
    const ComponentHook* hook = m_OnAddHooks.Find(typeId);
    if (!hook)
        return;
    const HookScope scope(HookRecord(*this, typeId));
    hook->Invoke(*this, entity, ptr, hook->UserData);
}

void World::InvokeSetHook(ComponentTypeId typeId, EntityHandle entity, void* ptr) const
{
    const ComponentHook* hook = m_OnSetHooks.Find(typeId);
    if (!hook)
        return;
    const HookScope scope(HookRecord(*this, typeId));
    hook->Invoke(*this, entity, ptr, hook->UserData);
}

void World::InvokeRemoveHooksForEntity(Archetype* archetype, EntityLocation loc, EntityHandle entity,
                                       bool preserveHandle)
{
    // Caller must hold worldMutex. Invokes OnRemove hooks for every component
    // column in the archetype that has a registered hook.
    if (!archetype || !archetype->HasRemoveHooks() || !archetype->HasTable())
        return;

    Detail::RefusalRecord record = HookRecord(*this, 0);
    record.Entity = entity;
    if (preserveHandle)
    {
        record.Reason = kUndoableDestroyReason;
        record.Kind = Detail::RefusalKind::UndoableDestroy;
    }
    HookScope scope(record);

    for (auto typeId : archetype->GetSignature().GetComponents())
    {
        const ComponentHook* hook = m_OnRemoveHooks.Find(typeId);
        if (!hook)
            continue;

        void* ptr = archetype->GetComponentRawAt(loc, typeId);
        if (ptr)
        {
            scope.Record.HookedComponent = typeId;
            try
            {
                hook->Invoke(*this, entity, ptr, hook->UserData);
            }
            catch (const std::exception& e)
            {
                ReportRemovalFailure(entity, typeId, e.what());
            }
            catch (...)
            {
                ReportRemovalFailure(entity, typeId, "non-standard exception");
            }
        }
    }
}

void World::InvokeAllRemoveHooks()
{
    // Caller must hold worldMutex. Invokes OnRemove hooks for every entity
    // in every archetype. Used by Clear().
    if (m_OnRemoveHooks.Empty())
        return;

    HookScope scope({.Owner = this, .Reason = kWorldEndsReason, .Kind = Detail::RefusalKind::WorldEnds});

    for (auto& [sig, archetype] : archetypes)
    {
        if (!archetype->HasRemoveHooks() || archetype->GetEntityCount() == 0 || !archetype->HasTable())
            continue;

        auto& table = archetype->GetTable();
        for (auto typeId : archetype->GetSignature().GetComponents())
        {
            const ComponentHook* hook = m_OnRemoveHooks.Find(typeId);
            if (!hook)
                continue;

            int colIdx = table.FindColumnIndex(typeId);
            if (colIdx < 0)
                continue;

            scope.Record.HookedComponent = typeId;
            for (auto& chunk : table.GetChunks())
            {
                uint32_t count = chunk.GetCount();
                if (count == 0)
                    continue;

                auto* bytePtr = static_cast<uint8_t*>(chunk.GetColumnRaw(colIdx));
                const EntityHandle* handles = chunk.GetEntityHandles();
                for (uint32_t i = 0; i < count; ++i)
                {
                    scope.Record.Entity = handles[i];
                    try
                    {
                        hook->Invoke(*this, handles[i], bytePtr + i * hook->ComponentSize, hook->UserData);
                    }
                    catch (const std::exception& e)
                    {
                        ReportRemovalFailure(handles[i], typeId, e.what());
                    }
                    catch (...)
                    {
                        ReportRemovalFailure(handles[i], typeId, "non-standard exception");
                    }
                }
            }
        }
    }
}

void World::UpdateEntityLocationUnsafe(EntityHandle entity, Archetype* archetype, EntityLocation loc)
{
    // Caller must already hold worldMutex.
    if (entity.Index >= entityMetadata.Size())
        return;
    auto& metadata = *entityMetadata.At(entity.Index);
    metadata.archetype = archetype;
    metadata.SetLocation(loc);
}

// ============================================================================
// Lifecycle-event recording helpers (§6.1 — signature-shaped family)
// ============================================================================

void World::RecordAddedForSignature(const ComponentSignature& sig, EntityHandle entity)
{
    for (ComponentTypeId typeId : m_LifecycleEventSignature.GetComponents())
    {
        if (sig.Contains(typeId))
            m_LifecycleEvents.AppendAdded(typeId, entity);
    }
}

void World::RecordAddedForSignatureBatch(const ComponentSignature& sig,
                                         const EntityHandle* entities, std::size_t count)
{
    if (count == 0)
        return;
    for (ComponentTypeId typeId : m_LifecycleEventSignature.GetComponents())
    {
        if (sig.Contains(typeId))
            m_LifecycleEvents.AppendAddedBatch(typeId, entities, count);
    }
}

void World::RecordRemovedForSignature(const ComponentSignature& sig, EntityHandle entity)
{
    for (ComponentTypeId typeId : m_LifecycleEventSignature.GetComponents())
    {
        if (sig.Contains(typeId))
            m_LifecycleEvents.AppendRemoved(typeId, entity);
    }
}

EntityHandle World::CreateEntity()
{
    EntityIndex index = 0;
    EntityVersion version = 0;

    {
        CheckRemovalReentry();
        std::unique_lock lock(worldMutex);

        EntityMetadata* metadata = TryTakeEntitySlot(index);
        if (!metadata)
            return EntityHandle{};

        version = NextIssuedVersion(index, *metadata);
        metadata->SetVersion(version, true);
        metadata->archetype = nullptr;
        metadata->SetLocation({});
    }

    entityCount.fetch_add(1, std::memory_order_relaxed);

    return EntityHandle(index, version);
}

EntityVersion World::NextIssuedVersion(EntityIndex index, const EntityMetadata& metadata) const
{
    return static_cast<EntityVersion>(std::max(LastIssuedVersion(index, metadata), m_VersionFloor) + 1u);
}

EntityVersion World::LastIssuedVersion(EntityIndex index, const EntityMetadata& metadata) const
{
    EntityVersion issued = metadata.GetVersion();
    if (index < m_IssuedVersionFloor.size())
        issued = std::max(issued, m_IssuedVersionFloor[index]);
    return issued;
}

EntityVersion World::LastIssuedVersion(EntityIndex index) const
{
    return LastIssuedVersion(index, *entityMetadata.At(index));
}

bool World::RetireSlotIfSpent(EntityIndex index)
{
    if (LastIssuedVersion(index) != kMaxEntityVersion)
        return false;
    ++m_RetiredSlotCount;
    return true;
}

EntityHandle World::CreateEntityUnsafe()
{
    // This method assumes worldMutex is already held by the caller
    EntityIndex index = 0;
    EntityMetadata* metadata = TryTakeEntitySlot(index);
    if (!metadata)
        return EntityHandle{};

    const EntityVersion version = NextIssuedVersion(index, *metadata);
    metadata->SetVersion(version, true);
    metadata->archetype = nullptr;
    metadata->SetLocation({});

    entityCount.fetch_add(1, std::memory_order_relaxed);

    return EntityHandle(index, version);
}

EntityMetadata* World::TryTakeEntitySlot(EntityIndex& index)
{
    if (!freeIndices.empty())
    {
        index = freeIndices.back();
        freeIndices.pop_back();
        EntityMetadata* metadata = entityMetadata.At(index);
        metadata->onFreeList = false;
        return metadata;
    }
    // A free index always fits, so the room check runs only where the world issues a new index.
    if (!HasRoomForEntities(1u))
        return nullptr;
    index = static_cast<EntityIndex>(entityMetadata.Size());
    // EmplaceBack allocates a block before it counts the slot, so a failure leaves the table as it was.
    try
    {
        return &entityMetadata.EmplaceBack();
    }
    catch (const std::bad_alloc&)
    {
    }
    ReportOutOfMemory();
    return nullptr;
}

bool World::ReserveSlotsForCreates(std::size_t count)
{
    // The creates take the free indexes first, so only the rest need new slots.
    const std::size_t newSlots = count - std::min(count, freeIndices.size());
    try
    {
        entityMetadata.Reserve(entityMetadata.Size() + newSlots);
        return true;
    }
    catch (const std::bad_alloc&)
    {
    }
    ReportOutOfMemory();
    return false;
}

bool World::ReserveRowsForCreates(Archetype& archetype, std::size_t count)
{
    try
    {
        archetype.Reserve(archetype.GetEntityCount() + count);
        return true;
    }
    catch (const std::bad_alloc&)
    {
    }
    ReportOutOfMemory();
    return false;
}

bool World::ReserveRowForCreate(Archetype& archetype)
{
    try
    {
        archetype.ReserveNextRowUnsafe();
        return true;
    }
    catch (const std::bad_alloc&)
    {
    }
    ReportOutOfMemory();
    return false;
}

bool World::ReserveAddedForCreates(const ComponentSignature& signature, std::size_t count)
{
    try
    {
        for (ComponentTypeId typeId : m_LifecycleEventSignature.GetComponents())
        {
            if (signature.Contains(typeId))
                m_LifecycleEvents.PrepareAdded(typeId, count);
        }
        return true;
    }
    catch (const std::bad_alloc&)
    {
    }
    ReportOutOfMemory();
    return false;
}

bool World::ReserveAddedForClone(const ClonePlan& plan)
{
    try
    {
        for (ComponentTypeId typeId : m_LifecycleEventSignature.GetComponents())
        {
            std::size_t added = 0;
            for (const ClonePlan::Group& group : plan.m_Groups)
            {
                if (group.Source && group.Source->GetSignature().Contains(typeId))
                    added += group.Count;
            }
            m_LifecycleEvents.PrepareAdded(typeId, added);
        }
        return true;
    }
    catch (const std::bad_alloc&)
    {
    }
    ReportOutOfMemory();
    return false;
}

void World::ReportOutOfMemory()
{
    if (m_OutOfMemoryReported)
        return;
    // Writing the line allocates, so it can fail when memory has run out. A failure keeps the refusal
    // and leaves the flag clear, so the next refusal tries the line again.
    try
    {
        Logger::Log::Error("[ECS] World {} refused an entity at {} entities: {}", m_WorldId,
                           FormatGroupedInteger(entityCount.load(std::memory_order_relaxed)), kOutOfMemorySentence);
        m_OutOfMemoryReported = true;
    }
    catch (...)
    {
    }
}

std::size_t World::EntityRoomLocked() const
{
    return freeIndices.size() + (m_EntityLimit - entityMetadata.Size());
}

std::size_t World::GetEntityRoom() const
{
    std::shared_lock lock(worldMutex);
    return EntityRoomLocked();
}

bool World::CheckEntityRoom(std::uint64_t count)
{
    std::unique_lock lock(worldMutex);
    return HasRoomForEntities(count, EntityRoomRefusal::RoomCheck);
}

std::size_t World::GetRetiredSlotCount() const
{
    std::shared_lock lock(worldMutex);
    return m_RetiredSlotCount;
}

std::string World::DescribeEntityLimit() const
{
    return "the scene needs more than the " + FormatGroupedInteger(m_EntityLimit) +
           " entities a world holds. Remove objects, or build each repeated object from fewer entities.";
}

std::string World::DescribeCreateRefusal() const
{
    if (GetEntityRoom() == 0)
        return DescribeEntityLimit();
    return std::string(kOutOfMemorySentence);
}

bool World::HasRoomForEntities(std::uint64_t count, EntityRoomRefusal refusal)
{
    if (count <= static_cast<std::uint64_t>(EntityRoomLocked()))
        return true;
    ReportEntityLimit(count, refusal);
    return false;
}

void World::ReportEntityLimit(std::uint64_t requestedCount, EntityRoomRefusal refusal)
{
    if (m_EntityLimitReported)
        return;
    m_EntityLimitReported = true;
    const std::string entities = FormatGroupedInteger(entityCount.load(std::memory_order_relaxed));
    const std::size_t room = EntityRoomLocked();
    const std::string what =
        refusal == EntityRoomRefusal::RoomCheck
            ? FormatGroupedInteger(static_cast<unsigned long long>(requestedCount)) +
                  (requestedCount == 1u ? " entity before creation (room for "
                                        : " entities before creation (room for ") +
                  FormatGroupedInteger(room) + ")"
            : std::string("an entity");
    if (m_RetiredSlotCount == 0)
    {
        const std::string cause =
            refusal == EntityRoomRefusal::RoomCheck && requestedCount <= static_cast<std::uint64_t>(m_EntityLimit)
                ? "the world has room for " + FormatGroupedInteger(room) +
                      " more. Unload a scene, or remove objects."
                : DescribeEntityLimit();
        Logger::Log::Error("[ECS] World {} refused {} at {} entities: {}", m_WorldId, what, entities, cause);
        return;
    }
    Logger::Log::Error("[ECS] World {} refused {} at {} entities: {} of its slots are spent, each by {} "
                       "entities created in it. Load the scene again or call World::Clear to free them, and reuse "
                       "short-lived entities instead of destroying and creating them.",
                       m_WorldId, what, entities, FormatGroupedInteger(m_RetiredSlotCount),
                       FormatGroupedInteger(kMaxEntityVersion));
}

// Deferred: queues the destroy to the thread-local command buffer; falls back
// to immediate execution when the buffer is full (unless structural-change
// deferral is active, in which case the destroy is dropped with an error).
void World::DestroyEntity(EntityHandle entity)
{
    Command cmd;
    cmd.type = Command::DESTROY_ENTITY;
    cmd.entity = entity;
    if (!TryPushCommand(std::move(cmd)))
    {
        if (m_DeferStructuralChanges)
        {
            Logger::Log::Error("[ECS] Command buffer full while deferral is active; destroy of entity {} dropped", entity.ToString());
            return;
        }

        DestroyEntityImmediate(entity);
    }
}

void World::DestroyEntityInternal(EntityHandle entity, bool preserveHandle)
{
    // Caller must hold worldMutex exclusively. Single body behind all three
    // per-entity destroy paths (immediate, preserve-handle, deferred playback).
    if (!IsValid(entity))
    {
        return;
    }

    auto& metadata = *entityMetadata.At(entity.Index);
    // Prepare every fallible ECS append before calling user code. A failure
    // here leaves the live row and its external ownership untouched.
    if (!preserveHandle)
        ReserveForAppend(freeIndices, 1);
    if (metadata.archetype && !m_LifecycleEvents.Empty())
    {
        for (auto typeId : m_LifecycleEventSignature.GetComponents())
            if (metadata.archetype->GetSignature().Contains(typeId))
                m_LifecycleEvents.PrepareRemoved(typeId, 1);
    }
    DestroyPreparedEntityInternal(entity, preserveHandle);
}

void World::DestroyPreparedEntityInternal(EntityHandle entity, bool preserveHandle)
{
    // Caller holds worldMutex and has validated/prepared this retirement. Read
    // the current location: an earlier batch removal may have moved this row.
    auto& metadata = *entityMetadata.At(entity.Index);
    if (metadata.archetype)
    {
        // OnRemove hooks fire before the row is destroyed (live T&).
        InvokeRemoveHooksForEntity(metadata.archetype, metadata.GetLocation(), entity, preserveHandle);

        // Lifecycle events (§6.1): one Removed per subscribed type present in
        // the dying archetype's signature. This single site covers batch and
        // per-entity destroy paths — immediate, preserve-handle (editor
        // undo/redo, C4), deferred playback. Clear()/~World stay on the bulk
        // teardown path and emit the WorldReset signal instead (Q4).
        RecordRemovedForSignature(metadata.archetype->GetSignature(), entity);

        metadata.archetype->RemoveEntityUnsafe(metadata.GetLocation());
    }
    metadata.SetAlive(false);
    metadata.archetype = nullptr;
    const bool retired = RetireSlotIfSpent(entity.Index);
    if (preserveHandle)
    {
        // Keep the index out of freeIndices so undo/redo can revive the same
        // EntityHandle (index+version) via ReviveEntityImmediatePreserveHandle.
        metadata.SetLocation({});
    }
    else
    {
        if (!retired)
        {
            freeIndices.push_back(entity.Index);
            metadata.onFreeList = true;
        }

        // The scene loader's preserved overrides describe components this entity no longer has, and
        // the slot goes back to the free list or retires. Only on this path: the preserve-handle destroy
        // above is undo/redo parking the same handle for revival, and the overrides must be there
        // when it comes back.
        if (m_UnresolvedComponents)
        {
            m_UnresolvedComponents->EraseEntity(entity);
        }
    }
    entityCount.fetch_sub(1, std::memory_order_relaxed);
    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
}

void World::DestroyEntityImmediate(EntityHandle entity)
{
    if (IsDuplicateRemoval(entity))
        return;
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    DestroyEntityInternal(entity, false);
}

void World::DestroyEntitiesImmediate(std::span<const EntityHandle> entities)
{
    if (entities.empty())
        return;
    if (IsRemovingOnThisThread() &&
        std::all_of(entities.begin(), entities.end(), [this](EntityHandle entity)
                    { return IsDuplicateRemoval(entity); }))
        return;
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);

    const auto count = static_cast<std::size_t>(std::count_if(
        entities.begin(), entities.end(), [this](EntityHandle entity)
        { return IsValid(entity); }));
    if (count == 0)
        return;
    // Sized construction: the default constructor is noexcept, and under the
    // debug CRT it allocates its iterator proxy, so a denied allocation there
    // would terminate instead of propagating.
    std::vector<EntityHandle> requested(count);
    std::copy_if(entities.begin(), entities.end(), requested.begin(),
                 [this](EntityHandle entity) { return IsValid(entity); });

    // This is the only fallible ECS preparation phase. Duplicates conservatively
    // contribute capacity, avoiding a hash set or sorting the caller's order.
    ReserveForAppend(freeIndices, count);
    for (const auto typeId : m_LifecycleEventSignature.GetComponents())
    {
        std::size_t removed = 0;
        for (const auto entity : requested)
        {
            const auto* archetype = entityMetadata.At(entity.Index)->archetype;
            if (archetype && archetype->GetSignature().Contains(typeId))
                ++removed;
        }
        m_LifecycleEvents.PrepareRemoved(typeId, removed);
    }

    // Hooks may mutate the caller's span storage, but cannot structurally edit
    // this World. Revalidation skips duplicates after their first retirement.
    for (const auto entity : requested)
        if (IsValid(entity))
            DestroyPreparedEntityInternal(entity, false);
}

void World::DestroyEntityImmediatePreserveHandle(EntityHandle entity)
{
    if (IsDuplicateRemoval(entity))
        return;
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    DestroyEntityInternal(entity, true);
}

bool World::ReviveEntityImmediatePreserveHandle(EntityHandle entity)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    if (entity.Index >= entityMetadata.Size())
    {
        return false;
    }
    auto& metadata = *entityMetadata.At(entity.Index);
    if (metadata.GetVersion() != entity.Version)
    {
        return false;
    }
    if (metadata.IsAlive())
    {
        return true; // idempotent
    }
    // Within one run of handles the slot's version names this entity alone, so a slot that a
    // restore or a destroy put back on the free list is this entity's again. The editor's
    // delete never frees the slot, so its undo skips the search. The erase keeps the order of
    // the other free indices, which a snapshot records and a restore brings back.
    if (metadata.onFreeList)
    {
        const auto freed = std::find(freeIndices.begin(), freeIndices.end(), entity.Index);
        assert(freed != freeIndices.end() && "a slot marked as on the free list is not on it");
        if (freed != freeIndices.end())
            freeIndices.erase(freed);
        else
            Logger::Log::Error("[ECS] Revive of entity {}: its slot is marked as on the free list but is not on it",
                               entity.ToString());
        metadata.onFreeList = false;
    }
    else if (LastIssuedVersion(entity.Index) == kMaxEntityVersion)
    {
        // The slot issued its last version, so it retired when this entity died.
        --m_RetiredSlotCount;
    }

    metadata.SetAlive(true);
    metadata.archetype = nullptr;
    metadata.SetLocation({});
    entityCount.fetch_add(1, std::memory_order_relaxed);
    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool World::IsValid(EntityHandle entity) const
{
    return FindLiveMetadata(entity) != nullptr;
}

Archetype* World::GetOrCreateArchetype(const ComponentSignature& signature)
{
    auto it = archetypes.find(signature);
    if (it != archetypes.end())
    {
        return it->second.get();
    }

    auto archetype = std::make_unique<Archetype>(signature, this);
    archetype->InitializeTable();

    Archetype* created = archetype.get();
    archetypes[signature] = std::move(archetype);
    m_ArchetypeMatches->AddArchetype(created);
    return created;
}

Archetype* World::GetOrCreateArchetypeForAdd(Archetype* source, ComponentTypeId typeId)
{
    if (Archetype* cached = source->GetAddEdge(typeId))
        return cached;

    ComponentSignature direct = source->GetSignature();
    direct.Add(typeId);
    ComponentSignature newSig = direct;
    AddRequiredClosure(newSig);
    Archetype* target = GetOrCreateArchetype(newSig);

    // No-op (source already had typeId, e.g. Add when present): don't cache a
    // self-loop on RemoveEdge. AddComponentImpl's fast-path normally catches
    // this case before we get here; this guard handles direct callers that
    // bypass the fast-path. Without it, a self-loop would later make
    // Remove(typeId) on source incorrectly resolve to source itself.
    if (target != source)
    {
        source->SetAddEdge(typeId, target);
        // Removing typeId from target leads back to source only when the add
        // brought no requirement with it.
        if (newSig == direct)
            target->SetRemoveEdge(typeId, source);
    }

    return target;
}

void World::AddRequiredClosure(ComponentSignature& signature)
{
    const auto requiresAny = [](ComponentTypeId id)
    {
        const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(id);
        return info && !info->Required.empty();
    };
    const auto& members = signature.GetComponents();
    if (std::none_of(members.begin(), members.end(), requiresAny))
        return;

    std::vector<ComponentTypeId> pending = members;
    while (!pending.empty())
    {
        const ComponentTypeId id = pending.back();
        pending.pop_back();
        const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(id);
        if (!info)
            continue;
        for (const ComponentTypeId required : info->Required)
        {
            if (signature.Contains(required))
                continue;
            const ComponentRegistry::ComponentInfo* requiredInfo = ComponentRegistry::GetComponentInfo(required);
            assert(requiredInfo && !requiredInfo->RequirementDefault.empty() &&
                   "A required component registers with its requirer (ComponentRegistry::RegisterRequirement)");
            if (!requiredInfo)
                continue;
            signature.Add(required);
            componentSizes.try_emplace(required, requiredInfo->Size);
            pending.push_back(required);
        }
    }
}

void World::ResolveRequiredColumns(Archetype& archetype, const ComponentSignature& supplied,
                                   std::vector<RequiredColumn>& out) const
{
    out.clear();
    if (!archetype.HasTable() || archetype.GetSignature() == supplied)
        return;
    const ColumnLayout& layout = archetype.GetTable().GetLayout();
    for (const ColumnDesc& column : layout.Columns)
    {
        if (supplied.Contains(column.TypeId))
            continue;
        const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(column.TypeId);
        assert(info && info->RequirementDefault.size() == column.Size &&
               "An archetype column the caller did not supply must be a requirement with a recorded default");
        if (!info || info->RequirementDefault.size() != column.Size)
            continue;
        out.push_back(RequiredColumn{column.Offset, info->RequirementDefault});
    }
}

void World::WriteRequiredColumns(Archetype& archetype, EntityLocation loc,
                                 std::span<const RequiredColumn> columns)
{
    if (columns.empty())
        return;
    std::byte* memory = archetype.GetTable().GetChunks()[loc.ChunkIndex].GetMemory();
    for (const RequiredColumn& column : columns)
    {
        std::memcpy(memory + column.Offset + static_cast<std::size_t>(loc.IndexInChunk) * column.Default.size(),
                    column.Default.data(), column.Default.size());
    }
}

void World::WriteRequiredDefaultsAfterAdd(EntityHandle entity, const ComponentSignature& from,
                                          Archetype& target, ComponentTypeId added)
{
    const EntityMetadata& metadata = *entityMetadata.At(entity.Index);
    for (const ComponentTypeId id : target.GetSignature().GetComponents())
    {
        if (id == added || from.Contains(id))
            continue;
        const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(id);
        if (!info || info->RequirementDefault.empty())
            continue;
        target.SetComponentRawAt(metadata.GetLocation(), id,
                                 info->RequirementDefault.data(), info->RequirementDefault.size());
    }
}

void World::SignalRequiredAdds(EntityHandle entity, const ComponentSignature& from,
                               const ComponentSignature& to, ComponentTypeId added)
{
    for (const ComponentTypeId id : to.GetComponents())
    {
        if (id == added || from.Contains(id))
            continue;
        if (m_AddHookSignature.Contains(id) || m_SetHookSignature.Contains(id))
        {
            const EntityMetadata& metadata = *entityMetadata.At(entity.Index);
            if (void* ptr = metadata.archetype->GetComponentRawAt(metadata.GetLocation(), id))
            {
                if (m_AddHookSignature.Contains(id))
                    InvokeAddHook(id, entity, ptr);
                if (m_SetHookSignature.Contains(id))
                    InvokeSetHook(id, entity, ptr);
            }
        }
        EmitComponentDirty(id, entity);
        RecordComponentAdded(id, entity);
    }
}

// The registration of a type that an entity holds, also while its module is not loaded. Null for an unloaded type that
// no file holds.
static const ComponentRegistry::ComponentInfo* InfoOfHeldType(ComponentTypeId typeId)
{
    const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(typeId);
    return info ? info : ComponentRegistry::GetPurgedComponentInfo(typeId);
}

ComponentTypeId World::FindRequirerOf(const ComponentSignature& signature, ComponentTypeId typeId)
{
    for (const ComponentTypeId held : signature.GetComponents())
    {
        const ComponentRegistry::ComponentInfo* info = InfoOfHeldType(held);
        if (info && std::find(info->Required.begin(), info->Required.end(), typeId) != info->Required.end())
            return held;
    }
    return 0;
}

Archetype* World::GetOrCreateArchetypeForRemove(Archetype* source, ComponentTypeId typeId)
{
    if (Archetype* cached = source->GetRemoveEdge(typeId))
        return cached;

    ComponentSignature newSig = source->GetSignature();
    newSig.Remove(typeId);
    Archetype* target = GetOrCreateArchetype(newSig);

    // No-op (source didn't have typeId): don't cache a self-loop on AddEdge.
    // Without this guard, RemoveComponent<T> on an entity that lacks T poisons
    // source's AddEdge[T] = source, which then makes any subsequent
    // AddComponent<T> on a sibling entity (in the same archetype) silently
    // skip the archetype migration, losing the component data.
    if (target != source)
    {
        source->SetRemoveEdge(typeId, target);
        // Adding typeId back leads to source only when source already holds
        // everything typeId requires.
        ComponentSignature readded = newSig;
        readded.Add(typeId);
        AddRequiredClosure(readded);
        if (readded == source->GetSignature())
            target->SetAddEdge(typeId, source);
    }

    return target;
}

Archetype* World::GetOrCreateArchetypeForActivity(Archetype* source, bool disable)
{
    if (Archetype* cached = disable ? source->GetDisableEdge() : source->GetEnableEdge())
        return cached;

    const ComponentTypeId disabledId = GetComponentTypeId<Disabled>();
    const ComponentSignature& sourceSignature = source->GetSignature();
    const bool hadInHierarchy = sourceSignature.Contains(GetComponentTypeId<DisabledInHierarchy>());

    // Only Disabled moves when the source already carries the derived tag (a
    // descendant of a disabled parent) or lacks it (an authored tag no pass has
    // seen yet): an ordinary single-type transition, resolved through the
    // per-type edges the archetype already caches in both directions.
    if (disable && hadInHierarchy)
        return GetOrCreateArchetypeForAdd(source, disabledId);
    if (!disable && !hadInHierarchy)
        return GetOrCreateArchetypeForRemove(source, disabledId);

    // Both tags move: the activity pair, cached in both directions.
    ComponentSignature targetSignature = sourceSignature;
    if (disable)
    {
        targetSignature.Add(GetComponentTypeId<Disabled>());
        targetSignature.Add(GetComponentTypeId<DisabledInHierarchy>());
    }
    else
    {
        targetSignature.Remove(GetComponentTypeId<Disabled>());
        targetSignature.Remove(GetComponentTypeId<DisabledInHierarchy>());
    }
    Archetype* target = GetOrCreateArchetype(targetSignature);
    if (target == source)
        return target;

    if (disable)
    {
        source->SetDisableEdge(target);
        target->SetEnableEdge(source);
    }
    else
    {
        source->SetEnableEdge(target);
        target->SetDisableEdge(source);
    }

    return target;
}

bool World::SetEntityEnabledImmediate(EntityHandle entity, bool enabled)
{
    CheckRemovalReentry();
    AutoComponentRegistrar<Disabled>::EnsureRegistered();
    AutoComponentRegistrar<DisabledInHierarchy>::EnsureRegistered();

    std::unique_lock lock(worldMutex);
    if (!IsValid(entity))
        return false;

    auto& metadata = *entityMetadata.At(entity.Index);
    Archetype* current = metadata.archetype;
    if (!current)
        return false;

    const ComponentTypeId disabledId = GetComponentTypeId<Disabled>();
    const ComponentTypeId inHierarchyId = GetComponentTypeId<DisabledInHierarchy>();
    const bool wasDisabled = current->GetSignature().Contains(disabledId);
    if (wasDisabled == !enabled)
        return false;

    componentSizes.try_emplace(disabledId, sizeof(Disabled));
    componentSizes.try_emplace(inHierarchyId, sizeof(DisabledInHierarchy));

    // The derived tag only moves when it is not already in the state the
    // transition wants: an entity under a disabled ancestor already carries it.
    // Switching on, it also stays while the parent is still off, so the entity
    // does not return to queries before the hierarchy pass would take it out.
    const bool hasInHierarchy = current->GetSignature().Contains(inHierarchyId);
    const bool keepsInHierarchy = enabled && hasInHierarchy && IsParentInactive(current, metadata);
    const bool inHierarchyMoves = hasInHierarchy == enabled && !keepsInHierarchy;

    // OnRemove hooks see live data, so they run before the move; OnAdd/OnSet
    // see the destination row, so they run after it.
    if (enabled)
    {
        InvokeActivityRemoveHooks(entity, current, metadata, disabledId);
        if (inHierarchyMoves)
            InvokeActivityRemoveHooks(entity, current, metadata, inHierarchyId);
    }

    Archetype* target = keepsInHierarchy ? GetOrCreateArchetypeForRemove(current, disabledId)
                                         : GetOrCreateArchetypeForActivity(current, !enabled);
    if (current != target)
        MoveEntity(entity, current, target);

    if (enabled)
    {
        RecordComponentRemoved(disabledId, entity);
        if (inHierarchyMoves)
            RecordComponentRemoved(inHierarchyId, entity);
    }
    else
    {
        InvokeActivityAddHooks(entity, target, metadata, disabledId);
        if (inHierarchyMoves)
            InvokeActivityAddHooks(entity, target, metadata, inHierarchyId);
        RecordComponentAdded(disabledId, entity);
        if (inHierarchyMoves)
            RecordComponentAdded(inHierarchyId, entity);
    }

    EmitComponentDirty(disabledId, entity);
    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void World::SetParentRelation(ComponentTypeId parentType, uint32 handleOffset)
{
    const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(parentType);
    assert(info != nullptr && "SetParentRelation: the parent component type is not registered");
    assert((info == nullptr || handleOffset + sizeof(EntityHandle) <= info->Size) &&
           "SetParentRelation: the handle offset lies outside the parent component");
    if (!info || handleOffset + sizeof(EntityHandle) > info->Size)
    {
        Logger::Log::Error("[ECS] SetParentRelation refused component type {} at offset {}: register the type "
                           "first and name the offset of an EntityHandle inside it",
                           parentType, handleOffset);
        return;
    }
    std::unique_lock lock(worldMutex);
    if (m_ParentRelationType == parentType && m_ParentRelationOffset == handleOffset)
        return;
    m_KnownParents = std::make_unique<KnownParents>(parentType, handleOffset);
    m_ParentRelationType = parentType;
    m_ParentRelationOffset = handleOffset;
}

bool World::MayHaveChildren(EntityHandle entity)
{
    KnownParents* known = nullptr;
    {
        std::shared_lock lock(worldMutex);
        known = m_KnownParents.get();
    }
    return known == nullptr || known->Contains(*this, entity);
}

bool World::IsParentInactive(const Archetype* archetype, const EntityMetadata& metadata) const
{
    if (m_ParentRelationType == 0 || !archetype->GetSignature().Contains(m_ParentRelationType))
        return false;
    const void* link = archetype->GetComponentRawAt(metadata.GetLocation(), m_ParentRelationType);
    if (!link)
        return false;
    EntityHandle parent;
    std::memcpy(&parent, static_cast<const uint8_t*>(link) + m_ParentRelationOffset, sizeof(parent));
    if (!IsValid(parent))
        return false;
    const Archetype* parentArchetype = entityMetadata.At(parent.Index)->archetype;
    if (!parentArchetype)
        return false;
    const ComponentSignature& signature = parentArchetype->GetSignature();
    return signature.Contains(GetComponentTypeId<Disabled>()) ||
           signature.Contains(GetComponentTypeId<DisabledInHierarchy>());
}

bool World::SetComponentEnabledImmediate(EntityHandle entity, ComponentTypeId componentType, bool enabled)
{
    const ComponentTypeId disabledTag = ComponentRegistry::RegisterComponentDisabledTag(componentType);
    if (disabledTag == 0 || !IsValid(entity))
        return false;
    // Idempotent, like Entity::SetEnabled<T>: a redundant call must not bump the
    // structural version and invalidate every cache keyed on it.
    const bool disabled = HasComponent(entity, disabledTag);
    if (enabled != disabled)
        return false;
    if (enabled)
        return RemoveComponentByTypeIdImmediate(entity, disabledTag);
    const uint8 tagByte = 0;
    return SetComponentBytesImmediate(entity, disabledTag, &tagByte, sizeof(tagByte));
}

bool World::IsComponentEnabled(EntityHandle entity, ComponentTypeId componentType) const
{
    const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(componentType);
    assert(info != nullptr && "IsComponentEnabled: the component type is not registered");
    if (!info)
    {
        Logger::Log::Error("[ECS] IsComponentEnabled asked about unregistered component type {}", componentType);
        return false;
    }
    return !HasComponent(entity, ComponentDisabledTypeId(info->Name));
}

void World::BuildDisabledEvents()
{
    const ComponentTypeId disabledId = GetComponentTypeId<Disabled>();
    const ComponentTypeId inHierarchyId = GetComponentTypeId<DisabledInHierarchy>();
    for (LifecycleEventBuffers::DisabledEvents& events : m_LifecycleEvents.DisabledEventTypes())
    {
        events.Disabled.clear();
        for (ComponentTypeId tag : {events.DisabledTag, disabledId, inHierarchyId})
        {
            for (EntityHandle entity : m_LifecycleEvents.CurrentAdded(tag))
            {
                if (!IsValid(entity) || !entityMetadata.At(entity.Index)->archetype)
                    continue;
                const ComponentSignature& signature = entityMetadata.At(entity.Index)->archetype->GetSignature();
                const bool off = signature.Contains(events.DisabledTag) || signature.Contains(disabledId) ||
                                 signature.Contains(inHierarchyId);
                if (off && signature.Contains(events.Component))
                    events.Disabled.push_back(entity);
            }
        }
        std::sort(events.Disabled.begin(), events.Disabled.end());
        events.Disabled.erase(std::unique(events.Disabled.begin(), events.Disabled.end()), events.Disabled.end());
    }
}

void World::InvokeActivityAddHooks(EntityHandle entity, Archetype* archetype,
                                   const EntityMetadata& metadata, ComponentTypeId typeId)
{
    if (!m_AddHookSignature.Contains(typeId) && !m_SetHookSignature.Contains(typeId))
        return;
    void* ptr = archetype->GetComponentRawAt(metadata.GetLocation(), typeId);
    if (!ptr)
        return;
    if (m_AddHookSignature.Contains(typeId))
        InvokeAddHook(typeId, entity, ptr);
    if (m_SetHookSignature.Contains(typeId))
        InvokeSetHook(typeId, entity, ptr);
}

void World::InvokeActivityRemoveHooks(EntityHandle entity, Archetype* archetype,
                                      const EntityMetadata& metadata, ComponentTypeId typeId)
{
    if (!HasOnRemoveHook(typeId))
        return;
    void* ptr = archetype->GetComponentRawAt(metadata.GetLocation(), typeId);
    if (ptr)
        InvokeRemoveHook(typeId, entity, ptr);
}

const std::vector<Archetype::CopyStep>& Archetype::GetOrBakeMovePlan(Archetype* target)
{
    if (const std::vector<CopyStep>* baked = m_MovePlans.Find(target))
        return *baked;

    std::vector<CopyStep> plan;
    if (HasTable() && target->HasTable())
    {
        const auto& srcCols = m_Table->GetLayout().Columns;
        const auto& dstCols = target->GetTable().GetLayout().Columns;
        plan.reserve(std::min(srcCols.size(), dstCols.size()));

        // Merge-join on sorted TypeId — identical logic to ArchetypeChunk::CopyRow.
        std::size_t si = 0, di = 0;
        while (si < srcCols.size() && di < dstCols.size())
        {
            if (srcCols[si].TypeId < dstCols[di].TypeId)       ++si;
            else if (srcCols[si].TypeId > dstCols[di].TypeId)  ++di;
            else {
                plan.push_back({srcCols[si].Offset, dstCols[di].Offset,
                                std::min(srcCols[si].Size, dstCols[di].Size)});
                ++si; ++di;
            }
        }
    }
    return m_MovePlans.InsertOrAssign(target, std::move(plan));
}

void World::MoveEntity(EntityHandle entity, Archetype* from, Archetype* to)
{
    if (!from || !to || from == to)
        return;

    auto& metadata = *entityMetadata.At(entity.Index);
    EntityLocation fromLoc = metadata.GetLocation();

    // The plan first: the first move through an edge bakes it (merge-join), and that can throw std::bad_alloc.
    // After the row is in `to`, a throw would leave the entity with a row in both archetypes.
    const std::vector<Archetype::CopyStep>* plan =
        from->HasTable() && to->HasTable() ? &from->GetOrBakeMovePlan(to) : nullptr;

    // Caller always holds worldMutex exclusively, so skip the per-archetype
    // lock on both add and remove.
    EntityLocation newLoc = to->AddEntityUnsafe(entity);

    // Copy the component data that both archetypes hold.
    if (plan)
    {
        auto fromChunks = from->GetTable().GetChunks();
        auto toChunks = to->GetTable().GetChunks();
        if (fromLoc.ChunkIndex < fromChunks.size() && newLoc.ChunkIndex < toChunks.size())
        {
            auto& srcChunk = fromChunks[fromLoc.ChunkIndex];
            auto& dstChunk = toChunks[newLoc.ChunkIndex];
            std::byte* srcBase = srcChunk.GetMemory();
            std::byte* dstBase = dstChunk.GetMemory();
            const uint32_t srcSlot = fromLoc.IndexInChunk;
            const uint32_t dstSlot = newLoc.IndexInChunk;
            for (const auto& step : *plan)
            {
                std::memcpy(
                    dstBase + step.DstOffset + static_cast<std::size_t>(dstSlot) * step.Size,
                    srcBase + step.SrcOffset + static_cast<std::size_t>(srcSlot) * step.Size,
                    step.Size);
            }
        }
    }

    // Remove from the old archetype; its table's last row moves into fromLoc.
    from->RemoveEntityUnsafe(fromLoc);

    // Update metadata to new location.
    metadata.archetype = to;
    metadata.SetLocation(newLoc);
}

CommandBuffer& World::GetCommandBuffer()
{
    // The thread-local hit needs no lock: an entry is written only after its buffer is in
    // commandBuffers, a WorldId is never reused, and the buffers live until ~World.
    if (CommandBuffer* const* cached = tlBuffers.PerWorldBuffer.Find(m_WorldId))
    {
        return **cached;
    }

    // A hook that queues runs on a thread that holds worldMutex already.
    std::unique_lock lock(worldMutex, std::defer_lock);
    if (!FindRefusal(this))
        lock.lock();
    commandBuffers.push_back(std::make_unique<CommandBuffer>(config.CommandBufferSize));
    auto* buf = commandBuffers.back().get();
    tlBuffers.PerWorldBuffer.InsertOrAssign(m_WorldId, buf);
    return *buf;
}

void World::ProcessCommands()
{
    CheckRemovalReentry();
    size_t commandsProcessed = 0;

    // Drain the buffers that exist at entry, in index order. Read the pointers in batches under
    // a shared lock: another thread's GetCommandBuffer() can append to the list and move it.
    // The list only grows, and only ~World() destroys its buffers, so each index keeps its buffer.
    CommandBufferBatch bufferBatch{};
    size_t bufferCount = 0;
    {
        std::shared_lock readLock(worldMutex);
        bufferCount = commandBuffers.size();
        ReadCommandBufferBatch(commandBuffers, 0, bufferCount, bufferBatch);
    }

    for (size_t bufferIndex = 0; bufferIndex < bufferCount; ++bufferIndex)
    {
        const size_t batchSlot = bufferIndex % kBuffersPerRead;
        if (batchSlot == 0 && bufferIndex > 0)
        {
            std::shared_lock readLock(worldMutex);
            ReadCommandBufferBatch(commandBuffers, bufferIndex, bufferCount, bufferBatch);
        }
        CommandBuffer* buffer = bufferBatch[batchSlot];
        Command cmd;
        // The cap check must precede TryPop: popping first dequeues a command
        // that the failed cap check would then silently discard (one lost per
        // non-empty buffer once the cap is reached).
        while (commandsProcessed < kMaxCommandsPerBatch && buffer->TryPop(cmd))
        {
            commandsProcessed++;
            switch (cmd.type)
            {
            case Command::CREATE_ENTITY:
                CreateEntity();
                break;

            case Command::DESTROY_ENTITY:
            {
                std::unique_lock lock(worldMutex);
                DestroyEntityInternal(cmd.entity, false);
                break;
            }

            case Command::ADD_COMPONENT:
            {
                auto* handler = ComponentRegistry::GetHandler(cmd.componentType);
                if (handler)
                {
                    std::span<const uint8_t> data(reinterpret_cast<const uint8_t*>(cmd.componentData.Data()), cmd.componentData.Size());
                    handler->AddComponentFromData(this, cmd.entity, data);
                }
                else
                {
                    Logger::Log::Warning("[ECS] No handler found for component type {} in ADD_COMPONENT command", cmd.componentType);
                }
                break;
            }

            case Command::REMOVE_COMPONENT:
            {
                auto* handler = ComponentRegistry::GetHandler(cmd.componentType);
                if (handler)
                {
                    handler->RemoveComponent(this, cmd.entity);
                }
                else
                {
                    Logger::Log::Warning("[ECS] No handler found for component type {} in REMOVE_COMPONENT command", cmd.componentType);
                }
                break;
            }

            case Command::SET_COMPONENT:
            {
                auto* handler = ComponentRegistry::GetHandler(cmd.componentType);
                if (handler)
                {
                    std::span<const uint8_t> data(reinterpret_cast<const uint8_t*>(cmd.componentData.Data()), cmd.componentData.Size());
                    handler->AddComponentFromData(this, cmd.entity, data);
                }
                else
                {
                    Logger::Log::Warning("[ECS] No handler found for component type {} in SET_COMPONENT command", cmd.componentType);
                }
                break;
            }

            case Command::SET_ENTITY_ENABLED:
                SetEntityEnabledImmediate(cmd.entity, cmd.entityEnabled);
                break;

            case Command::SET_COMPONENT_FROM_SCRIPT:
                SetComponentBytesFromScriptImmediate(cmd.entity, cmd.componentType, cmd.componentData.Data(),
                                                     cmd.componentData.Size(),
                                                     ComponentFieldRegistry::GetScriptWriteRule(cmd.componentType).Ranges);
                break;
            }
        }
    }

    if (commandsProcessed >= kMaxCommandsPerBatch)
    {
        Logger::Log::Warning("[ECS] Command processing limit reached ({} commands). Potential infinite loop detected.", commandsProcessed);
    }
}

bool World::HasComponent(EntityHandle entity, ComponentTypeId typeId) const
{
    std::shared_lock lock(worldMutex);

    if (!IsValid(entity))
        return false;

    const Archetype* archetype = entityMetadata.At(entity.Index)->archetype;
    return archetype && archetype->GetSignature().Contains(typeId);
}

ComponentTypeId World::FindRequirerOf(EntityHandle entity, ComponentTypeId typeId) const
{
    std::shared_lock lock(worldMutex);

    if (!IsValid(entity))
        return 0;

    const Archetype* archetype = entityMetadata.At(entity.Index)->archetype;
    return archetype ? FindRequirerOf(archetype->GetSignature(), typeId) : 0;
}

// The bytes that `archetype` stores for the component `typeId` at `location`, in the size of its column. They are the
// value of a component whose type has no handler. Empty when the archetype does not have the type.
static std::vector<uint8_t> StoredComponentBytesAt(const Archetype& archetype, EntityLocation location,
                                                   ComponentTypeId typeId)
{
    const auto* row = static_cast<const uint8_t*>(archetype.GetComponentRawAt(location, typeId));
    if (!row)
        return {};
    const ColumnLayout& layout = archetype.GetTable().GetLayout();
    return {row, row + layout.Columns[layout.FindColumnIndex(typeId)].Size};
}

// Says that a restore leaves out a component whose type is not registered, because its column has another size now.
static void ReportComponentNotRestored(EntityHandle entity, ComponentTypeId typeId, std::size_t storedSize,
                                       std::size_t columnSize)
{
    const ComponentRegistry::ComponentInfo* purged = ComponentRegistry::GetPurgedComponentInfo(typeId);
    Logger::Log::Error("[ECS] Restore: entity {} does not get the component {} back. The stored value has {} bytes, the "
                       "world stores {} now, and no loaded module knows its fields. Load its module, then add the "
                       "component again.",
                       entity.ToString(), purged ? purged->Name : std::to_string(typeId), storedSize, columnSize);
}

bool World::CaptureComponentBytes(EntityHandle entity,
                                  ComponentTypeId typeId,
                                  std::vector<uint8_t>& outBytes) const
{
    outBytes.clear();

    std::shared_lock lock(worldMutex);

    if (!IsValid(entity))
        return false;

    const auto& metadata = *entityMetadata.At(entity.Index);
    Archetype* archetype = metadata.archetype;
    if (!archetype)
        return false;

    if (!archetype->GetSignature().Contains(typeId))
        return false;

    auto* handler = ComponentRegistry::GetHandler(typeId);
    if (!handler)
    {
        outBytes = StoredComponentBytesAt(*archetype, metadata.GetLocation(), typeId);
        return !outBytes.empty();
    }

    outBytes = handler->SerializeComponent(archetype, metadata.GetLocation());

    if (outBytes.size() != handler->GetComponentSize())
    {
        outBytes.clear();
        return false;
    }

    InvokeCaptureHook(typeId, entity, outBytes.data());
    return true;
}

bool World::CaptureStoredBytes(EntityHandle entity, ComponentTypeId typeId, std::vector<uint8_t>& outBytes) const
{
    outBytes.clear();
    std::shared_lock lock(worldMutex);
    if (!IsValid(entity))
        return false;
    const auto& metadata = *entityMetadata.At(entity.Index);
    if (!metadata.archetype || !metadata.archetype->GetSignature().Contains(typeId))
        return false;
    outBytes = StoredComponentBytesAt(*metadata.archetype, metadata.GetLocation(), typeId);
    return !outBytes.empty();
}

void World::InvokeCaptureHook(ComponentTypeId typeId, EntityHandle entity, void* copy) const
{
    if (!m_CaptureHookSignature.Contains(typeId))
        return;
    const ComponentHook* hook = m_OnCaptureHooks.Find(typeId);
    if (!hook)
        return;
    const HookScope scope({.Owner = this, .Reason = kCaptureHookReason, .HookedComponent = typeId});
    hook->Invoke(*this, entity, copy, hook->UserData);
}

bool World::ReadComponentBytes(EntityHandle entity,
                               ComponentTypeId typeId,
                               void* dest,
                               std::size_t destCap,
                               std::size_t& outSize) const
{
    outSize = 0;

    std::shared_lock lock(worldMutex);

    if (!IsValid(entity))
        return false;

    const auto& metadata = *entityMetadata.At(entity.Index);
    const Archetype* archetype = metadata.archetype;
    if (!archetype)
        return false;

    if (!archetype->GetSignature().Contains(typeId))
        return false;

    auto* handler = ComponentRegistry::GetHandler(typeId);
    if (!handler)
        return false;

    outSize = handler->GetComponentSize();
    if (!dest || destCap == 0)
        return true; // size query only

    const void* src = archetype->GetComponentRawAt(metadata.GetLocation(), typeId);
    if (!src)
    {
        outSize = 0;
        return false;
    }

    std::memcpy(dest, src, std::min(destCap, outSize));
    return true;
}

bool World::ApplyComponentBytesImmediate(EntityHandle entity,
                                         ComponentTypeId typeId,
                                         const std::vector<uint8_t>& bytes)
{
    CheckRemovalReentry();
    // A create or a destroy writes a slot's alive flag and version, so IsValid runs under the shared lock.
    // The handler takes the unique lock, so the shared lock ends first; the handler checks the entity again
    // and does nothing for a destroyed one.
    {
        std::shared_lock readLock(worldMutex);
        if (!IsValid(entity))
            return false;
    }

    auto* handler = ComponentRegistry::GetHandler(typeId);
    if (!handler)
        return RestoreComponentWithoutHandler(entity, typeId, bytes);

    const std::size_t expectedSize = handler->GetComponentSize();
    if (bytes.size() != expectedSize)
        return false;

    handler->AddComponentFromData(this, entity, bytes);
    return true;
}

bool World::RestoreComponentWithoutHandler(EntityHandle entity, ComponentTypeId typeId, std::span<const uint8_t> bytes)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    const auto stored = componentSizes.find(typeId);
    if (stored == componentSizes.end())
        return false;
    if (stored->second != bytes.size())
    {
        ReportComponentNotRestored(entity, typeId, bytes.size(), stored->second);
        return false;
    }
    return AddOrSetComponentBytesInternal(entity, typeId, bytes.data(), bytes.size());
}

void World::AddComponentImpl(EntityHandle entity, ComponentTypeId typeId,
                             const void* data, std::size_t sizeBytes)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    AddOrSetComponentBytesInternal(entity, typeId, data, sizeBytes);
}

void World::RemoveComponentImpl(EntityHandle entity, ComponentTypeId typeId)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    if (RemoveComponentInternal(entity, typeId) == RemoveComponentResult::ComponentAbsent)
    {
        // C++ removal invalidates structural caches even when there is no column
        // to remove. Registered handler replay and typed calls use this same rule.
        structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    }
}

bool World::AddOrSetComponentBytesInternal(EntityHandle entity,
                                           ComponentTypeId typeId,
                                           const void* data,
                                           std::size_t sizeBytes)
{
    // Caller must hold worldMutex exclusively. Single body behind typed
    // AddComponentImpl<T>, type-erased SetComponentBytesImmediate, and (via
    // the component handlers) deferred ADD_COMPONENT/SET_COMPONENT
    // playback.
    if (!IsValid(entity))
        return false;

    auto& metadata = *entityMetadata.At(entity.Index);
    Archetype* current = metadata.archetype;

    // Data-only update fast path (no structural change) — SET semantics.
    if (current && current->GetSignature().Contains(typeId))
    {
#if GE_DEBUG_INSTRUMENTATION
        // A set that writes the bytes the component holds already is a false change mark.
        if (IsStampAuditArmed())
            StampAuditLog::RecordGrant(nullptr, current->GetTable(), metadata.chunkIndex,
                                       static_cast<std::size_t>(current->GetTable().FindColumnIndex(typeId)));
#endif
        current->SetComponentRawAt(metadata.GetLocation(), typeId, data, sizeBytes);

        // Change signaling: the P-1-unified body makes this the singular
        // data-only-set stamp site (typed immediate, ABI byte-sets, deferred
        // SET/ADD playback, editor undo restores all funnel here). The
        // structural branch below needs no stamp — its write lands in a chunk
        // AddEntityUnsafe/MoveEntity just stamped in full.
        current->StampColumnVersion(metadata.chunkIndex, typeId, NextGlobalSystemVersion());

        // Dirty-feed emission for the entire Set-shaped writer class (P2
        // amendment A1 — the producer lives HERE, not on an OnSet hook:
        // a type has one hook of each kind, and the last registration wins).
        // Covers undo byte-restores too: feed consumers key on Version !=,
        // so a backward restore is a legitimate entry.
        EmitComponentDirty(typeId, entity);

        // OnSet fires on value update
        if (m_SetHookSignature.Contains(typeId))
        {
            void* ptr = current->GetComponentRawAt(metadata.GetLocation(), typeId);
            if (ptr)
                InvokeSetHook(typeId, entity, ptr);
        }
        return true;
    }

    // Ensure component size registered for archetype init.
    componentSizes.try_emplace(typeId, sizeBytes);

    // Structural change: add component to entity — ADD semantics.
    Archetype* target;
    if (current)
    {
        target = GetOrCreateArchetypeForAdd(current, typeId);
    }
    else
    {
        ComponentSignature newSignature;
        newSignature.Add(typeId);
        AddRequiredClosure(newSignature);
        target = GetOrCreateArchetype(newSignature);
    }

    if (current != target)
    {
        if (current == nullptr)
        {
            EntityLocation newLoc = target->AddEntityUnsafe(entity);
            metadata.archetype = target;
            metadata.SetLocation(newLoc);
        }
        else
        {
            MoveEntity(entity, current, target);
        }
    }

    static const ComponentSignature kNoComponents;
    const ComponentSignature& from = current ? current->GetSignature() : kNoComponents;
    WriteRequiredDefaultsAfterAdd(entity, from, *target, typeId);
    target->SetComponentRawAt(metadata.GetLocation(), typeId, data, sizeBytes);

    // Requirements signal before the type that required them, every column
    // already holding its value.
    SignalRequiredAdds(entity, from, target->GetSignature(), typeId);

    // Invoke OnAdd and OnSet hooks
    if (m_AddHookSignature.Contains(typeId) || m_SetHookSignature.Contains(typeId))
    {
        const EntityMetadata& location = *entityMetadata.At(entity.Index);
        void* ptr = location.archetype->GetComponentRawAt(location.GetLocation(), typeId);
        if (ptr)
        {
            if (m_AddHookSignature.Contains(typeId))
                InvokeAddHook(typeId, entity, ptr);
            if (m_SetHookSignature.Contains(typeId))
                InvokeSetHook(typeId, entity, ptr);
        }
    }

    // Structural adds also emit (A1: both branches). The TLAS reconcile
    // path would catch them via structuralChangeVersion anyway; emitting
    // keeps the feed a complete record of Set-shaped writes and consumers
    // dedupe by their Version gate.
    EmitComponentDirty(typeId, entity);

    // Lifecycle events (§6.1): the P-1-unified body makes this the singular
    // Added site for the whole add-shaped writer class — typed immediate,
    // type-erased/ABI byte-sets, blob components, deferred ADD/SET playback,
    // deserialize-per-component, and undo revive+byte-restore (C4). The
    // data-only fast path above records nothing (SetIsNotAdd).
    RecordComponentAdded(typeId, entity);

    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool World::SetComponentBytesImmediate(EntityHandle entity,
                                       ComponentTypeId typeId,
                                       const void* data,
                                       std::size_t sizeBytes)
{
    if (!data && sizeBytes != 0)
        return false;

    auto* handler = ComponentRegistry::GetHandler(typeId);
    if (!handler)
        return false;

    const std::size_t expected = handler->GetComponentSize();
    if (expected != sizeBytes)
        return false;

    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    return AddOrSetComponentBytesInternal(entity, typeId, data, sizeBytes);
}

bool World::SetComponentBytesFromScriptImmediate(EntityHandle entity,
                                                 ComponentTypeId typeId,
                                                 const void* data,
                                                 std::size_t sizeBytes,
                                                 std::span<const ScriptWritableRange> writable)
{
    if (!data && sizeBytes != 0)
        return false;

    auto* handler = ComponentRegistry::GetHandler(typeId);
    if (!handler || handler->GetComponentSize() != sizeBytes)
        return false;

    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    if (!IsValid(entity))
        return false;

    // Every byte writable (one run over the whole component, as Transform's): the script's bytes are the value.
    if (writable.size() == 1 && writable.front().Begin == 0 && writable.front().End == sizeBytes)
        return AddOrSetComponentBytesInternal(entity, typeId, data, sizeBytes);

    // The merge target: the current value, or the defaults on an add. A component up to
    // kStackMergeBytes merges on the stack; a larger one allocates.
    constexpr std::size_t kStackMergeBytes = 512;
    std::array<std::uint8_t, kStackMergeBytes> stackTarget;
    std::vector<std::uint8_t> heapTarget;
    std::uint8_t* merged = stackTarget.data();
    if (sizeBytes > kStackMergeBytes)
    {
        heapTarget.resize(sizeBytes);
        merged = heapTarget.data();
    }
    const EntityMetadata& metadata = *entityMetadata.At(entity.Index);
    const Archetype* archetype = metadata.archetype;
    const void* current = archetype && archetype->GetSignature().Contains(typeId)
                              ? archetype->GetComponentRawAt(metadata.GetLocation(), typeId)
                              : nullptr;
    if (current)
    {
        std::memcpy(merged, current, sizeBytes);
    }
    else
    {
        std::vector<std::uint8_t> defaults;
        if (!ComponentFactory::GetDefaultBytes(typeId, defaults) || defaults.size() != sizeBytes)
            return false; // an add with no registered defaults has no engine bytes to keep: refused, not filled from the script
        std::memcpy(merged, defaults.data(), sizeBytes);
    }

    const auto* script = static_cast<const std::uint8_t*>(data);
    for (const ScriptWritableRange& range : writable)
    {
        if (range.End > sizeBytes)
            break;
        std::memcpy(merged + range.Begin, script + range.Begin, range.End - range.Begin);
    }
    return AddOrSetComponentBytesInternal(entity, typeId, merged, sizeBytes);
}

World::RemoveComponentResult World::RemoveComponentInternal(EntityHandle entity, ComponentTypeId typeId)
{
    // Caller must hold worldMutex exclusively. Single body behind typed
    // RemoveComponentImpl<T> and type-erased RemoveComponentByTypeIdImmediate.
    if (!IsValid(entity))
        return RemoveComponentResult::InvalidEntity;

    auto& metadata = *entityMetadata.At(entity.Index);
    Archetype* current = metadata.archetype;
    if (!current)
        return RemoveComponentResult::InvalidEntity;

    if (!current->GetSignature().Contains(typeId))
        return RemoveComponentResult::ComponentAbsent;

    // A requirement holds for as long as its requirer does: nothing puts a
    // removed requirement back, and every consumer of the requirer relies on it.
    if (const ComponentTypeId requirer = FindRequirerOf(current->GetSignature(), typeId); requirer != 0)
    {
        const ComponentRegistry::ComponentInfo* removedInfo = InfoOfHeldType(typeId);
        const ComponentRegistry::ComponentInfo* requirerInfo = InfoOfHeldType(requirer);
        Logger::Log::Error("[ECS] Cannot remove {} from entity {}: its {} requires it. Remove {} first.",
                           removedInfo ? removedInfo->Name : std::to_string(typeId), entity.ToString(),
                           requirerInfo ? requirerInfo->Name : std::to_string(requirer),
                           requirerInfo ? requirerInfo->Name : std::to_string(requirer));
        return RemoveComponentResult::RequiredByAnother;
    }

    // Invoke OnRemove hook for the specific component being removed —
    // before the data is destroyed (live T&).
    if (HasOnRemoveHook(typeId))
    {
        if (void* ptr = current->GetComponentRawAt(metadata.GetLocation(), typeId))
            InvokeRemoveHook(typeId, entity, ptr);
    }

    // The scene loader's preserved field overrides describe THIS component instance, which is about
    // to cease to exist — so they go with it. Otherwise a later re-add of the same type inherits the
    // previous load's authored text over its own defaults.
    if (m_UnresolvedComponents)
    {
        m_UnresolvedComponents->EraseFieldsOfComponent(entity, typeId);
    }

    Archetype* target = GetOrCreateArchetypeForRemove(current, typeId);
    if (current != target)
    {
        MoveEntity(entity, current, target);
    }

    // Lifecycle events (§6.1): the P-1-unified body makes this the singular
    // component-Removed site — typed, type-erased/ABI, blob, and deferred
    // REMOVE_COMPONENT playback. Absent-component calls returned above and
    // record nothing.
    RecordComponentRemoved(typeId, entity);

    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    return RemoveComponentResult::Removed;
}

bool World::RemoveComponentByTypeIdImmediate(EntityHandle entity, ComponentTypeId typeId)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    return RemoveComponentInternal(entity, typeId) == RemoveComponentResult::Removed;
}

namespace
{
// Writes one instance in the new layout: the new defaults, then each field that survived the change (matched by
// name+type+size). `destination` has room for NewSize bytes, `source` holds an instance of the old layout.
void RepackInstance(void* destination, const void* source, const ComponentLayoutChange& change,
                    const std::vector<FieldByteMove>& remap)
{
    auto* dst = static_cast<std::uint8_t*>(destination);
    const auto* src = static_cast<const std::uint8_t*>(source);
    std::memcpy(dst, change.NewDefaults.data(), change.NewSize);
    for (const FieldByteMove& move : remap)
        std::memcpy(dst + move.DstOffset, src + move.SrcOffset, move.Size);
}
} // namespace

bool World::MigrateSingleton(const ComponentLayoutChange& change, const std::vector<FieldByteMove>& remap)
{
    SingletonEntry* entry = m_Singletons.Find(change.Id);
    // Another size than the old one: the reloaded code set the value ahead of the migration, in the new layout.
    if (!entry || entry->Size != change.OldSize)
        return false;

    auto data = std::make_unique_for_overwrite<std::byte[]>(change.NewSize);
    RepackInstance(data.get(), entry->Data.get(), change, remap);
    entry->Data = std::move(data);
    entry->Size = change.NewSize;
    return true;
}

void World::MigrateArchetypeInstances(Archetype& arch, ComponentTypeId id,
                                      const ComponentLayoutChange& change,
                                      const std::vector<FieldByteMove>& remap)
{
    // New column metas at the (already-updated) componentSizes — same shared helper as
    // Archetype::InitializeTable, so the migrated column stride matches steady-state exactly.
    const std::vector<ComponentMeta> metas =
        BuildSortedComponentMetas(arch.GetSignature().GetComponents(), componentSizes);
    if (metas.empty())
        return;

    ArchetypeTable newTable{std::span<const ComponentMeta>(metas)};
    const int newIdCol = newTable.FindColumnIndex(id);

    ArchetypeTable& oldTable = arch.GetTable();
    const int oldIdCol = oldTable.FindColumnIndex(id);

    auto oldChunks = oldTable.GetChunks();
    for (auto& chunk : oldChunks)
    {
        const uint32_t count = chunk.GetCount();
        for (uint32_t i = 0; i < count; ++i)
        {
            const EntityHandle entity = chunk.GetEntityHandles()[i];
            const EntityLocation newLoc = newTable.AddEntity(entity);
            // Re-fetch the chunk span after AddEntity (it may have grown m_Chunks).
            ArchetypeChunk& newChunk = newTable.GetChunks()[newLoc.ChunkIndex];

            // Copy all shared columns at min-size: unchanged components come over verbatim,
            // the changed one comes over as a raw prefix that we overwrite next.
            ArchetypeChunk::CopyRow(chunk, i, newChunk, newLoc.IndexInChunk);

            if (newIdCol >= 0 && oldIdCol >= 0)
                RepackInstance(newChunk.GetComponentRaw(newIdCol, newLoc.IndexInChunk),
                               chunk.GetComponentRaw(oldIdCol, i), change, remap);

            EntityMetadata& metadata = *entityMetadata.At(entity.Index);
            metadata.archetype = &arch;
            // The new table throws at its chunk limit, so the location fits the location word of the slot
            // record also when a grown layout holds fewer rows per chunk.
            metadata.SetLocation(newLoc);
        }
    }

    arch.m_Table = std::move(newTable);
    // (Move-plans are invalidated globally by MigrateComponentLayout once all archetypes migrate.)

    // Change signaling: the rebuilt table's rows arrived via direct table
    // AddEntity + CopyRow, bypassing AddEntityUnsafe's stamp. Migration is a
    // rare full-rebuild event — stamp every chunk (design: STAMP-ALL).
    const uint64 migrateVersion = NextGlobalSystemVersion();
    ArchetypeTable& migrated = arch.GetTable();
    for (std::size_t c = 0; c < migrated.GetChunkCount(); ++c)
        migrated.StampAllColumnVersions(c, migrateVersion);
}

namespace
{
bool IsValidLayoutChange(const ComponentLayoutChange& change)
{
    return change.Id != 0 && change.NewSize != 0 && change.NewDefaults.size() == change.NewSize;
}
} // namespace

bool World::MigrateComponentLayout(const ComponentLayoutChange& change)
{
    if (!IsValidLayoutChange(change))
        return false;

    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    const ComponentTypeId id = change.Id;

    // The recorded size lives in two places: the process-global BlobComponentHandler (updated
    // here, idempotent across worlds — the reload guarded out RegisterBlobComponent, so without
    // this the Add-menu size check would still reject the new layout) and this World's per-world
    // componentSizes + archetype column strides (updated below). Every world that HOLDS
    // instances of `id` must migrate after a size change — reload paths go through
    // MigrateComponentLayoutAcrossWorlds, which sweeps the live-world registry so an
    // un-migrated world can never keep an old stride while the shared handler reports the
    // new size.
    ComponentRegistry::UpdateComponentLayout(id, change.NewDefaults);

    const std::vector<FieldByteMove> remap = BuildFieldRemap(change.OldFields, change.NewFields);
    bool migrated = MigrateSingleton(change, remap);

    // This world only has storage for the component if it has been placed or set as a singleton here.
    if (!migrated && componentSizes.find(id) == componentSizes.end())
        return false;
    componentSizes[id] = change.NewSize; // direct assign; other writers are first-write-wins
    ++m_LayoutMigrationCount;
    ++m_WorldGeneration; // CreateHandle's cached column offsets are stale

    for (auto& [sig, archPtr] : archetypes)
    {
        Archetype* arch = archPtr.get();
        if (!arch || !arch->HasTable() || !arch->GetSignature().Contains(id))
            continue;
        // Rebuild the table at the new stride and re-pack its rows. An empty archetype just gets
        // a fresh empty table at the new layout (the row loop is a no-op), so no special case.
        MigrateArchetypeInstances(*arch, id, change, remap);
        migrated = true;
    }

    if (!migrated)
        return false;

    // Per-field carry diagnostics, at the one choke point both reload paths
    // (native migrator + C# blob schema ABI) share. A type/size change under a
    // kept name drops the bytes (never a raw byte copy) and warrants a warning; a
    // removed field's bytes are dropped; added fields default quietly.
    {
        const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(id);
        const std::string_view compName =
            info ? std::string_view(info->Name) : std::string_view("<unregistered>");
        for (const FieldInfo& of : change.OldFields)
        {
            const FieldInfo* match = nullptr;
            for (const FieldInfo& nf : change.NewFields)
            {
                if (nf.Name == of.Name)
                {
                    match = &nf;
                    break;
                }
            }
            if (!match)
                Logger::Log::Info("[ECS] Component '{}' field '{}' removed by the reload — its bytes are dropped",
                                  compName, of.Name);
            else if (match->Type != of.Type || match->Size != of.Size)
                Logger::Log::Warning("[ECS] Component '{}' field '{}' changed type/size across the "
                                     "reload — its bytes are not carried",
                                     compName, of.Name);
        }
    }

    // Invalidate caches: baked move-plans hold stale column offsets; CachedQuery keys on the
    // structural version and re-resolves its column offsets on a bump. Query resolves them on
    // every iteration, and the archetype set it matches is unchanged.
    for (auto& [sig, archPtr] : archetypes)
        if (archPtr)
            archPtr->m_MovePlans.Clear();
    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    return true;
}

std::size_t World::CountComponentHooksOwnedByImage(uint64_t base, uint64_t size)
{
    if (base == 0 || size == 0)
        return 0;
    const auto inImage = [=](const void* pointer) {
        const auto address = reinterpret_cast<std::uintptr_t>(pointer);
        return address >= base && address - base < size;
    };
    std::size_t count = 0;
    std::lock_guard<std::mutex> registryLock(LiveWorldsMutex());
    for (const World* world : LiveWorlds())
    {
        std::shared_lock worldLock(world->worldMutex);
        const auto countHooks = [&](const auto& hooks) {
            for (const auto& [type, hook] : hooks)
            {
                if (inImage(reinterpret_cast<const void*>(hook.Invoke)) || inImage(hook.UserData))
                    ++count;
            }
        };
        countHooks(world->m_OnRemoveHooks);
        countHooks(world->m_OnAddHooks);
        countHooks(world->m_OnSetHooks);
        countHooks(world->m_OnCaptureHooks);
    }
    return count;
}

bool World::MigrateComponentLayoutAcrossWorlds(World& target, const ComponentLayoutChange& change)
{
    if (!IsValidLayoutChange(change))
        return false;
    ComponentLayoutHistory::Record(change);
    bool anyMigrated = false;
    bool sawTarget = false;
    std::size_t extraWorlds = 0;
    {
        // Held across the per-world migrations: consistent lock order with
        // ~World (registry mutex before worldMutex), and a world cannot be
        // destroyed mid-sweep.
        std::lock_guard<std::mutex> lock(LiveWorldsMutex());
        for (World* world : LiveWorlds())
        {
            if (world == &target)
                sawTarget = true;
            const bool migrated = world->MigrateComponentLayout(change);
            anyMigrated |= migrated;
            if (migrated && world != &target)
                ++extraWorlds;
        }
    }
    // A target invisible to this linked copy's registry (the scripting ABI's
    // statically-linked ECS operating on a host world) still always migrates.
    if (!sawTarget)
        anyMigrated |= target.MigrateComponentLayout(change);

    if (extraWorlds > 0)
        Logger::Log::Info("[ECS] Component layout change (id {}) migrated in {} additional live "
                          "world(s) beyond the target",
                          change.Id, extraWorlds);
    return anyMigrated;
}

std::size_t World::GetArchetypeCount() const
{
    std::shared_lock lock(worldMutex);
    return archetypes.size();
}

std::vector<Archetype*> World::GetAllArchetypes() const
{
    std::shared_lock lock(worldMutex);
    std::vector<Archetype*> result;
    result.reserve(archetypes.size());

    for (const auto& pair : archetypes)
    {
        result.push_back(pair.second.get());
    }

    return result;
}

void World::CollectMatchingArchetypes(const ArchetypeFilter& filter,
                                      std::vector<Archetype*>& out) const
{
    std::shared_lock lock(worldMutex);
    out.clear();
    out.reserve(archetypes.size());

    for (const auto& pair : archetypes)
    {
        if (filter.Matches(pair.second->GetSignature()))
            out.push_back(pair.second.get());
    }
}

World::MatchedArchetypes World::MatchArchetypes(const ArchetypeFilter& filter)
{
    {
        std::shared_lock lock(worldMutex);
        if (const ArchetypeMatchList* list = m_ArchetypeMatches->Find(filter))
            return {list, list->GetArchetypes(), structuralChangeVersion.load(std::memory_order_relaxed)};
    }
    std::unique_lock lock(worldMutex);
    const ArchetypeMatchList* list = m_ArchetypeMatches->Find(filter);
    if (list == nullptr)
        list = &m_ArchetypeMatches->Add(filter);
    return {list, list->GetArchetypes(), structuralChangeVersion.load(std::memory_order_relaxed)};
}

uint64 World::GetColumnStampCount() const
{
    std::shared_lock lock(worldMutex);
    uint64 total = 0;
    for (const auto& pair : archetypes)
    {
        const Archetype* archetype = pair.second.get();
        if (archetype->HasTable())
            total += archetype->GetTable().GetStampCount();
    }
    return total;
}

std::vector<EntityHandle> World::GetAliveEntitiesSnapshot() const
{
    std::vector<EntityHandle> out;
    GetAliveEntitiesSnapshot(out);
    return out;
}

void World::GetAliveEntitiesSnapshot(std::vector<EntityHandle>& out) const
{
    std::shared_lock lock(worldMutex);
    out.clear();
    out.reserve(entityCount.load(std::memory_order_relaxed));

    for (EntityIndex index = 0; index < static_cast<EntityIndex>(entityMetadata.Size()); ++index)
    {
        const auto& metadata = *entityMetadata.At(index);
        if (!metadata.IsAlive())
            continue;
        out.emplace_back(index, metadata.GetVersion());
    }
}

void World::RaiseVersionFloor()
{
    EntityVersion highest = m_VersionFloor;
    for (std::size_t i = 0; i < entityMetadata.Size(); ++i)
        highest = std::max(highest, LastIssuedVersion(static_cast<EntityIndex>(i)));
    // Each scene gets at least half of the versions. Past that they start again, and no restore goes back to a run
    // that issued them before.
    if (highest > kMaxEntityVersion / 2)
    {
        highest = 0;
        m_OldestSnapshotEpoch.store(kNoSnapshot, std::memory_order_relaxed);
    }
    m_VersionFloor = highest;
}

void World::Clear()
{
    if (const Detail::RefusalRecord* record = FindRefusal(this);
        record && record->Kind == Detail::RefusalKind::WorldEnds)
        return;
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);

    // Drop deferred commands before invalidating entity ids.
    for (auto& buffer : commandBuffers)
    {
        Command discarded;
        while (buffer->TryPop(discarded))
        {
        }
    }

    // Invoke OnRemove hooks for all live entities.
    InvokeAllRemoveHooks();

    archetypes.clear();
    m_ArchetypeMatches->Clear();
    if (m_OldestSnapshotEpoch.load(std::memory_order_relaxed) != kNoSnapshot)
        RaiseVersionFloor();
    entityMetadata.Clear();
    freeIndices.clear();
    entityCount.store(0);
    structuralChangeVersion.fetch_add(1);
    ++m_WorldGeneration; // Invalidate thread_local archetype caches in CreateHandle
    m_EntityHandleEpoch = ++m_LastEntityHandleEpoch;
    m_IssuedVersionFloor.clear();
    m_RetiredSlotCount = 0;
    m_EntityLimitReported = false;
    m_OutOfMemoryReported = false;
    bulkOperationMode = false;
    m_Singletons.Clear();

    // Preserved scene components and field overrides are keyed by EntityHandle; entity indices are
    // recycled after Clear (versions restart in a world without a snapshot), so a
    // stale entry would silently attach to an unrelated new entity, and
    // reopening a scene would accumulate duplicates.
    if (m_UnresolvedComponents)
        m_UnresolvedComponents->Clear();

    // Wipe the dirty feed — entity ids are recycled after Clear, so a
    // surviving entry would alias an unrelated new entity in the next scene.
    // The subscription itself persists (bootstrap-time property).
    m_DirtyFeed.Reset();

    // Lifecycle events: Clear is a single WorldReset SIGNAL, not a
    // per-entity Removed burst (Q4 — Clear already discarded all pending
    // deferred commands above, so per-entity event parity with "what
    // happened" is unattainable anyway). Wipes BOTH event windows (a buffer
    // surviving into the new scene would alias recycled entity indices) and
    // bumps the generation consumers key their full-reset on. OnRemove
    // hooks still fired per-entity above (HookParity carves out Clear).
    m_LifecycleEvents.SignalReset();
}

// BATCH CREATION IMPLEMENTATIONS

std::vector<EntityHandle> World::CreateBatchHandle(size_t count)
{
    std::vector<EntityHandle> entities;
    entities.reserve(count);

    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    if (!HasRoomForEntities(count) || !ReserveSlotsForCreates(count))
        return entities;

    for (size_t countIndex = 0; countIndex < count; ++countIndex)
    {
        EntityIndex index = 0;
        EntityMetadata* metadata = TryTakeEntitySlot(index);
        assert(metadata != nullptr && "the room check and the slot reserve admitted a batch that TryTakeEntitySlot refused");

        const EntityVersion version = NextIssuedVersion(index, *metadata);
        metadata->SetVersion(version, true);
        metadata->archetype = nullptr;
        metadata->SetLocation({});

        entities.emplace_back(index, version);
    }

    entityCount.fetch_add(count, std::memory_order_relaxed);

    if (config.EnableDebugLogging)
    {
        Logger::Log::Info("[ECS] Batch created {} entities", count);
    }

    return entities;
}

std::vector<Entity> World::CreateBatch(size_t count)
{
    auto handles = CreateBatchHandle(count);
    std::vector<Entity> entities;
    entities.reserve(count);

    for (auto handle : handles)
    {
        entities.push_back(Entity(this, handle));
    }

    return entities;
}

void World::ReserveEntities(size_t count)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    entityMetadata.Reserve(count);

    if (config.EnableDebugLogging)
    {
        Logger::Log::Info("[ECS] Reserved capacity for {} entities", count);
    }
}

void World::BeginBulkOperations()
{
    CheckRemovalReentry();
    bulkOperationMode = true;
    if (config.EnableDebugLogging)
    {
        Logger::Log::Info("[ECS] Bulk operations mode enabled");
    }
}

void World::EndBulkOperations()
{
    CheckRemovalReentry();
    if (bulkOperationMode)
    {
        ProcessCommands();
        bulkOperationMode = false;

        if (config.EnableDebugLogging)
        {
            Logger::Log::Info("[ECS] Bulk operations mode disabled");
        }
    }
}

EntityHandle World::CreateDirect()
{
    if (!bulkOperationMode)
    {
        return CreateEntity();
    }

    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);

    EntityIndex index = 0;
    EntityMetadata* metadata = TryTakeEntitySlot(index);
    if (!metadata)
        return EntityHandle{};

    const EntityVersion version = NextIssuedVersion(index, *metadata);
    metadata->SetVersion(version, true);
    metadata->archetype = nullptr;
    metadata->SetLocation({});

    entityCount.fetch_add(1, std::memory_order_relaxed);

    return EntityHandle(index, version);
}

Archetype* World::GetEntityArchetype(EntityHandle entity) const
{
    std::shared_lock lock(worldMutex);

    if (!IsValid(entity))
    {
        return nullptr;
    }

    return entityMetadata.At(entity.Index)->archetype;
}

uint64 World::GetEntityColumnVersion(EntityHandle entity, ComponentTypeId typeId) const
{
    std::shared_lock lock(worldMutex);

    if (!IsValid(entity))
    {
        return 0;
    }

    const auto& metadata = *entityMetadata.At(entity.Index);
    if (!metadata.archetype)
    {
        return 0;
    }
    return metadata.archetype->GetColumnVersion(typeId, metadata.chunkIndex);
}

void World::StampComponentWriteBatch(const EntityHandle* entities, std::size_t count,
                                     ComponentTypeId typeId)
{
    if (!entities || count == 0)
    {
        return;
    }

    // Shared lock, exactly as the GetComponentForWrite grant takes: a stamp is
    // a store into the owning chunk's version array, not a structural edit.
    // Taken once for the whole pass — the writes it covers already happened.
    std::shared_lock lock(worldMutex);

    // One version for the whole batch. Adjacent rows skip the column lookup.
    // Only this call stores this version, so a column that holds it is already stamped,
    // even when a hierarchy walk returns to its chunk.
    const uint64_t version = NextGlobalSystemVersion();
    const Archetype* runArchetype = nullptr;
    uint32_t runChunk = 0;
    for (std::size_t index = 0; index < count; ++index)
    {
        const EntityMetadata* metadata = FindLiveMetadata(entities[index]);
        if (!metadata || !metadata->archetype)
        {
            continue;
        }
        if (metadata->archetype == runArchetype && metadata->chunkIndex == runChunk)
        {
            continue;
        }
        runArchetype = metadata->archetype;
        runChunk = metadata->chunkIndex;
        if (!runArchetype->HasTable())
            continue;
        auto& table = metadata->archetype->GetTable();
        const int column = table.FindColumnIndex(typeId);
        if (column < 0 || runChunk >= table.GetChunkCount())
            continue;
        const auto columnIndex = static_cast<std::size_t>(column);
        if (table.GetColumnVersion(runChunk, columnIndex) == version)
            continue;
#if GE_DEBUG_INSTRUMENTATION
        if (IsStampAuditArmed())
            StampAuditLog::CountStampAfterWrite();
#endif
        table.StampColumnVersion(runChunk, columnIndex, version);
    }
}

EntityHandle World::CloneEntityBytes(EntityHandle source)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);

    if (!IsValid(source))
    {
        Logger::Log::Warning("[ECS] Cannot clone invalid entity {}", source.ToString());
        return EntityHandle{};
    }

    Archetype* sourceArchetype = entityMetadata.At(source.Index)->archetype;
    EntityLocation sourceLocation = entityMetadata.At(source.Index)->GetLocation();

    if (!sourceArchetype)
    {
        const EntityHandle copy = CreateEntityUnsafe();
        if (m_UnresolvedComponents && copy.IsValid())
            m_UnresolvedComponents->CopyEntity(*m_UnresolvedComponents, source, copy);
        return copy;
    }

    if (!ReserveRowForCreate(*sourceArchetype) || !ReserveAddedForCreates(sourceArchetype->GetSignature(), 1))
        return EntityHandle{};
    EntityHandle newHandle = CreateEntityUnsafe();
    if (!newHandle.IsValid())
        return newHandle;
    auto& metadata = *entityMetadata.At(newHandle.Index);
    metadata.archetype = sourceArchetype;
    EntityLocation newLoc = sourceArchetype->AddEntityUnsafe(newHandle);
    metadata.SetLocation(newLoc);

    // Copy all component data using CopyRow (merge-join of all columns).
    if (sourceArchetype->HasTable())
    {
        auto chunks = sourceArchetype->GetTable().GetChunks();
        if (sourceLocation.ChunkIndex < chunks.size() && newLoc.ChunkIndex < chunks.size())
        {
            ArchetypeChunk::CopyRow(
                chunks[sourceLocation.ChunkIndex], sourceLocation.IndexInChunk,
                chunks[newLoc.ChunkIndex], newLoc.IndexInChunk);
            CaptureCopiedRows(*sourceArchetype, chunks[newLoc.ChunkIndex], newLoc.IndexInChunk,
                              std::span<const EntityHandle>(&source, 1));
        }
    }

    // Lifecycle events (§6.1 C3): a duplicated entity (editor Ctrl+D) fires
    // Added per subscribed type in the cloned archetype's signature — the
    // clone never passes through the unified add body.
    RecordAddedForSignature(sourceArchetype->GetSignature(), newHandle);

    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    if (m_UnresolvedComponents)
        m_UnresolvedComponents->CopyEntity(*m_UnresolvedComponents, source, newHandle);
    return newHandle;
}

void World::CopyComponent(EntityHandle source, EntityHandle target, ComponentTypeId typeId)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);

    if (!IsValid(source) || !IsValid(target))
    {
        Logger::Log::Warning("[ECS] Cannot copy component - invalid entity handles");
        return;
    }

    auto* sourceArchetype = entityMetadata.At(source.Index)->archetype;
    if (!sourceArchetype)
    {
        Logger::Log::Warning("[ECS] Cannot copy component - source entity has no archetype");
        return;
    }

    auto& sourceMetadata = *entityMetadata.At(source.Index);
    auto& targetMetadata = *entityMetadata.At(target.Index);

    if (!sourceMetadata.archetype || !targetMetadata.archetype)
    {
        Logger::Log::Warning("[ECS] Cannot copy component - invalid archetype for source or target entity");
        return;
    }

    // Copy via type-erased raw access
    auto* handler = ComponentRegistry::GetHandler(typeId);
    if (handler)
    {
        handler->CopyComponent(sourceMetadata.archetype, sourceMetadata.GetLocation(),
                               targetMetadata.archetype, targetMetadata.GetLocation());
        // Change signaling: the handler wrote the target's column directly.
        targetMetadata.archetype->StampColumnVersion(targetMetadata.chunkIndex, typeId,
                                                     NextGlobalSystemVersion());
    }
    else
    {
        Logger::Log::Warning("[ECS] No handler found for component type {} in copyComponent", typeId);
    }
}

// SERIALIZATION IMPLEMENTATIONS
//
// Format per entity: <version: EntityVersion> <componentCount: uint32_t>
//                    [<typeId: ComponentTypeId 8 bytes LE><dataSize: uint32_t><data...>]*
//
// ComponentTypeId is the consteval FNV-1a hash of the normalized type name.
// The same component name produces the same 8-byte hash on every compiler and
// platform, so a scene saved on one OS loads identically on another.
//
// A type with no handler belongs to a module that is not loaded. Its data is the row of its column, so an undo
// keeps the values until the module registers the type again.

std::vector<uint8_t> World::SerializeEntityUnsafe(EntityHandle entity) const
{
    if (!IsValid(entity))
    {
        return {};
    }

    auto& metadata = *entityMetadata.At(entity.Index);
    std::vector<uint8_t> result;

    EntityVersion version = entity.Version;
    result.insert(result.end(), reinterpret_cast<const uint8_t*>(&version),
                  reinterpret_cast<const uint8_t*>(&version) + sizeof(version));

    const auto typeIds = metadata.archetype ? metadata.archetype->GetSignature().GetComponents()
                                          : std::span<const ComponentTypeId>{};
    auto componentCount = static_cast<uint32_t>(typeIds.size());
    result.insert(result.end(), reinterpret_cast<const uint8_t*>(&componentCount),
                  reinterpret_cast<const uint8_t*>(&componentCount) + sizeof(componentCount));

    // Serialize each component
    for (auto typeId : typeIds)
    {
        result.insert(result.end(), reinterpret_cast<const uint8_t*>(&typeId),
                      reinterpret_cast<const uint8_t*>(&typeId) + sizeof(typeId));

        std::vector<uint8_t> componentData;
        auto* handler = ComponentRegistry::GetHandler(typeId);
        if (handler)
        {
            componentData = handler->SerializeComponent(metadata.archetype, metadata.GetLocation());
            if (componentData.size() == handler->GetComponentSize())
                InvokeCaptureHook(typeId, entity, componentData.data());
        }
        else
        {
            componentData = StoredComponentBytesAt(*metadata.archetype, metadata.GetLocation(), typeId);
        }
        auto dataSize = static_cast<uint32_t>(componentData.size());
        result.insert(result.end(), reinterpret_cast<const uint8_t*>(&dataSize),
                      reinterpret_cast<const uint8_t*>(&dataSize) + sizeof(dataSize));
        result.insert(result.end(), componentData.begin(), componentData.end());
    }

    return result;
}

std::vector<uint8_t> World::SerializeEntity(EntityHandle entity)
{
    std::shared_lock lock(worldMutex);
    return SerializeEntityUnsafe(entity);
}

EntityHandle World::DeserializeEntity(std::span<const uint8_t> data, EntityHandle entity, uint64 layoutRevision,
                                      StoredRestoreLog& log, std::vector<StoredComponent>* changed)
{
    if (data.size() < sizeof(EntityVersion) + sizeof(uint32_t))
    {
        return EntityHandle{};
    }

    size_t offset = 0;

    EntityVersion version;
    std::memcpy(&version, data.data() + offset, sizeof(version));
    offset += sizeof(version);

    uint32_t componentCount;
    std::memcpy(&componentCount, data.data() + offset, sizeof(componentCount));
    offset += sizeof(componentCount);

    for (uint32_t i = 0; i < componentCount; ++i)
    {
        if (offset + sizeof(ComponentTypeId) + sizeof(uint32_t) > data.size())
        {
            break;
        }

        ComponentTypeId typeId;
        std::memcpy(&typeId, data.data() + offset, sizeof(typeId));
        offset += sizeof(typeId);

        uint32_t dataSize;
        std::memcpy(&dataSize, data.data() + offset, sizeof(dataSize));
        offset += sizeof(dataSize);

        if (offset + dataSize > data.size())
        {
            break;
        }

        std::span<const uint8_t> stored = data.subspan(offset, dataSize);
        offset += dataSize;

        auto* handler = ComponentRegistry::GetHandler(typeId);
        std::vector<uint8_t> componentData;
        const std::span<const uint8_t> captured = stored;
        if (!StoredBytesInCurrentLayout(typeId, layoutRevision, stored, componentData, &log, {}))
            continue;
        if (changed && !componentData.empty())
            changed->push_back({entity, typeId, layoutRevision, captured});
        if (handler)
        {
            if (componentData.empty())
                componentData.assign(stored.begin(), stored.end());
            {
                CheckRemovalReentry();
                std::unique_lock lock(worldMutex);
                componentSizes.try_emplace(typeId, handler->GetComponentSize());
            }

            handler->AddComponentFromData(this, entity, componentData);
        }
        else if (!stored.empty())
        {
            {
                CheckRemovalReentry();
                std::unique_lock lock(worldMutex);
                componentSizes.try_emplace(typeId, stored.size());
            }

            RestoreComponentWithoutHandler(entity, typeId, stored);
        }
    }

    ProcessCommands();
    return entity;
}

std::string World::GetEntityAsJsonUnsafe(EntityHandle entity) const
{
    if (!IsValid(entity))
    {
        return "{}";
    }

    auto& metadata = *entityMetadata.At(entity.Index);
    if (!metadata.archetype)
    {
        return "{\"entity\":{\"index\":" + std::to_string(entity.Index) +
               ",\"version\":" + std::to_string(entity.Version) + ",\"components\":[]}}";
    }

    std::ostringstream json;
    json << "{\"entity\":{";
    json << "\"index\":" << entity.Index << ",";
    json << "\"version\":" << entity.Version << ",";
    json << "\"components\":[";

    auto& signature = metadata.archetype->GetSignature();
    bool first = true;
    for (auto typeId : signature.GetComponents())
    {
        if (!first)
            json << ",";

        auto* handler = ComponentRegistry::GetHandler(typeId);
        if (handler)
        {
            json << handler->GetComponentAsJson(metadata.archetype, metadata.GetLocation());
        }
        first = false;
    }

    json << "]}}";
    return json.str();
}

std::string World::GetEntityAsJson(EntityHandle entity)
{
    std::shared_lock lock(worldMutex);
    return GetEntityAsJsonUnsafe(entity);
}

namespace
{
// True when `archetype` holds a type that declares NotInWorldSnapshot (ComponentFlags.h).
bool HoldsNotInWorldSnapshotType(const Archetype* archetype)
{
    if (!archetype)
        return false;
    for (const ComponentTypeId typeId : archetype->GetSignature().GetComponents())
    {
        const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(typeId);
        if (info && HasAnyFlag(info->Flags, ComponentFlags::NotInWorldSnapshot))
            return true;
    }
    return false;
}
}

std::vector<uint8_t> World::SerializeWorld()
{
    const std::vector<uint8_t> keptSceneData = StoreKeptSceneData(*this); // before the lock, which its reads take
    std::shared_lock lock(worldMutex);
    // The later snapshots have this run or a newer one.
    uint64 none = kNoSnapshot;
    m_OldestSnapshotEpoch.compare_exchange_strong(none, m_EntityHandleEpoch, std::memory_order_relaxed);

    std::vector<uint8_t> result;
    const auto append = [&result](const auto& value)
    {
        const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
        result.insert(result.end(), bytes, bytes + sizeof(value));
    };
    // The format is in WorldSnapshotEnvelope.h. Dead slots absent from the free list are undo-reserved or retired.
    // Explicit fields only: archetype pointers/locations are rebuilt, not serialized.
    append(kWorldSnapshotMagic);
    append(kWorldSnapshotVersion);
    append(static_cast<uint32_t>(entityMetadata.Size()));
    const std::size_t freeCountOffset = result.size();
    append(static_cast<uint32_t>(freeIndices.size()));
    append(m_WorldId);
    append(m_EntityHandleEpoch);
    append(uint64{CurrentLayoutRevision()});

    FlatMap<const Archetype*, bool> skippedArchetypes;
    std::vector<EntityIndex> skippedIndices;
    for (EntityIndex i = 0; i < entityMetadata.Size(); ++i)
    {
        const auto& metadata = *entityMetadata.At(i);
        append(metadata.GetVersion());
        bool skipped = false;
        if (metadata.IsAlive())
        {
            const bool* known = skippedArchetypes.Find(metadata.archetype);
            skipped = known ? *known
                            : skippedArchetypes.InsertOrAssign(metadata.archetype,
                                                               HoldsNotInWorldSnapshotType(metadata.archetype));
        }
        // An entity of a NotInWorldSnapshot type is a free slot, lowest index popped first.
        // Its version stays, so the next create in the slot issues a new handle.
        if (skipped)
        {
            skippedIndices.push_back(i);
            append(uint32_t{0});
        }
        else if (metadata.IsAlive())
        {
            EntityHandle entity(i, metadata.GetVersion());
            auto entityData = SerializeEntityUnsafe(entity);
            append(static_cast<uint32_t>(entityData.size()));
            result.insert(result.end(), entityData.begin(), entityData.end());
        }
        else
        {
            append(uint32_t{0});
        }
    }
    for (const auto index : freeIndices)
        append(index);
    for (auto it = skippedIndices.rbegin(); it != skippedIndices.rend(); ++it)
        append(*it);
    const auto freeCount = static_cast<uint32_t>(freeIndices.size() + skippedIndices.size());
    std::memcpy(result.data() + freeCountOffset, &freeCount, sizeof(freeCount));
    result.insert(result.end(), keptSceneData.begin(), keptSceneData.end());

    return result;
}

bool World::DeserializeWorld(const std::vector<uint8_t>& data, std::vector<StoredComponent>* changed)
{
    CheckRemovalReentry();
    m_LatestRestoreClearNs = 0;
    // Logs each return before the restore starts.
    struct RefusalReport
    {
        bool IsRefused = true;
        ~RefusalReport()
        {
            if (IsRefused)
                Logger::Log::Error("[ECS] World snapshot refused: its data is damaged or has another format version. "
                                   "The world keeps its current state.");
        }
    } report;

    // The whole envelope is checked before Clear: malformed snapshots must not replace the current scene with a
    // partially restored world.
    WorldSnapshotEnvelope envelope;
    if (!ReadWorldSnapshotEnvelope(data, envelope))
        return false;
    const std::vector<WorldSnapshotEnvelope::Slot>& slots = envelope.Slots;
    const std::vector<bool>& isFree = envelope.IsFree;
    const auto slotCount = static_cast<uint32_t>(slots.size());
    UnresolvedComponentStore storedSceneData;
    if (!ReadKeptSceneData(envelope.KeptSceneData, storedSceneData))
        return false;
    report.IsRefused = false;

    // A snapshot restore brings back the same document with the same entity handles, so the scene
    // data this binary could not represent stays with it: Clear would otherwise hand the next save a
    // world that silently lost its preserved components, fields and reference paths.
    // A snapshot of the run the world is in keeps the run: every version each slot issued
    // since the snapshot stays issued, so none is handed out again.
    const bool sameRun = envelope.WorldId == m_WorldId && envelope.HandleEpoch == m_EntityHandleEpoch;
    const EntityVersion versionFloor = m_VersionFloor;
    const uint64 oldestSnapshotEpoch = m_OldestSnapshotEpoch.load(std::memory_order_relaxed);
    std::vector<EntityVersion> issued;
    if (sameRun)
    {
        std::shared_lock lock(worldMutex);
        issued.resize(entityMetadata.Size());
        for (std::size_t i = 0; i < issued.size(); ++i)
            issued[i] = LastIssuedVersion(static_cast<EntityIndex>(i));
    }

    std::unique_ptr<UnresolvedComponentStore> unresolved = std::move(m_UnresolvedComponents);
    const uint64 clearBeginNs = SystemWaveTrace::NowNs();
    Clear();
    m_LatestRestoreClearNs = SystemWaveTrace::NowNs() - clearBeginNs;
    m_UnresolvedComponents = std::move(unresolved);
    {
        CheckRemovalReentry();
        std::unique_lock lock(worldMutex);
        const std::size_t slotTotal = std::max<std::size_t>(slotCount, issued.size());
        entityMetadata.GrowTo(slotTotal);
        std::vector<EntityVersion> floors;
        // Slots past the snapshot's go back on the free list below its own free indices, lowest
        // index popped first, so the next creates take the indices they would have taken.
        freeIndices.clear();
        for (std::size_t i = slotTotal; i > slotCount; --i)
            freeIndices.push_back(static_cast<EntityIndex>(i - 1));
        freeIndices.insert(freeIndices.end(), envelope.FreeIndices.begin(), envelope.FreeIndices.end());
        for (std::size_t i = 0; i < slotTotal; ++i)
        {
            const EntityVersion issuedVersion = i < issued.size() ? issued[i] : EntityVersion{0};
            auto& metadata = *entityMetadata.At(i);
            metadata.onFreeList = i >= slotCount || isFree[i];
            if (metadata.onFreeList)
            {
                metadata.SetVersion(std::max(i < slotCount ? slots[i].Version : EntityVersion{0}, issuedVersion), false);
                // A free slot that issued its last version retires instead.
                if (metadata.GetVersion() == kMaxEntityVersion)
                {
                    metadata.onFreeList = false;
                    ++m_RetiredSlotCount;
                }
                continue;
            }
            metadata.SetVersion(slots[i].Version, !slots[i].Data.empty());
            if (issuedVersion > metadata.GetVersion())
            {
                floors.resize(slotTotal, EntityVersion{0});
                floors[i] = issuedVersion;
            }
            if (!metadata.IsAlive() && std::max(metadata.GetVersion(), issuedVersion) == kMaxEntityVersion)
                ++m_RetiredSlotCount;
        }
        std::erase_if(freeIndices, [this](EntityIndex index) { return !entityMetadata.At(index)->onFreeList; });
        entityCount.store(envelope.AliveCount, std::memory_order_relaxed);
        m_IssuedVersionFloor = std::move(floors);
        if (sameRun)
        {
            // In one run the floor of each slot is enough, and the versions go on as if there was no clear.
            m_VersionFloor = versionFloor;
            m_OldestSnapshotEpoch.store(oldestSnapshotEpoch, std::memory_order_relaxed);
        }
        if (sameRun || (envelope.WorldId == m_WorldId &&
                        envelope.HandleEpoch >= m_OldestSnapshotEpoch.load(std::memory_order_relaxed)))
            m_EntityHandleEpoch = envelope.HandleEpoch;
    }
    StoredRestoreLog log;
    log.KeepsValuesInScene = changed != nullptr;
    for (uint32_t i = 0; i < slotCount; ++i)
    {
        if (!slots[i].Data.empty())
            DeserializeEntity(slots[i].Data, EntityHandle(i, slots[i].Version), envelope.LayoutRevision, log, changed);
    }
    if (m_UnresolvedComponents)
    {
        // Entries of an entity the snapshot does not hold (created after it, or its slot free in it)
        // go: that handle may be handed to an unrelated entity next. An undo-reserved slot (dead and
        // not free) keeps its entries, as the preserve-handle destroy does.
        const auto isStale = [&](EntityHandle entity)
        {
            return entity.Index >= slotCount || slots[entity.Index].Version != entity.Version ||
                   isFree[entity.Index];
        };
        std::erase_if(m_UnresolvedComponents->Map(), [&](const auto& entry) { return isStale(entry.first); });
        std::erase_if(m_UnresolvedComponents->FieldMap(),
                      [&](const auto& entry) { return isStale(entry.first); });
        // A component that the snapshot does not hold is removed, and its lines go with it.
        for (auto& [entity, lines] : m_UnresolvedComponents->FieldMap())
        {
            if (IsValid(entity))
                std::erase_if(lines, [this, holder = entity](const PreservedField& line)
                              { return line.TypeId != 0 && !HasComponent(holder, line.TypeId); });
        }
        std::erase_if(m_UnresolvedComponents->FieldMap(), [](const auto& entry) { return entry.second.empty(); });
    }
    // An entity that the snapshot leaves out has a free slot in it (NotInWorldSnapshot).
    const auto isLeftOut = [&](const auto& entry)
    { return entry.first.Index >= slotCount || isFree[entry.first.Index]; };
    std::erase_if(storedSceneData.Map(), isLeftOut);
    std::erase_if(storedSceneData.FieldMap(), isLeftOut);
    RestoreKeptSceneData(*this, envelope.LayoutRevision, storedSceneData);
    return true;
}

std::string World::GetWorldAsJson()
{
    std::shared_lock lock(worldMutex);

    std::ostringstream json;
    json << "{\"world\":{";
    json << "\"entityCount\":" << entityCount.load(std::memory_order_relaxed) << ",";
    json << "\"archetypeCount\":" << archetypes.size() << ",";
    json << "\"entities\":[";

    bool first = true;
    for (EntityIndex i = 0; i < entityMetadata.Size(); ++i)
    {
        const auto& metadata = *entityMetadata.At(i);
        if (metadata.IsAlive())
        {
            if (!first)
                json << ",";
            EntityHandle entity(i, metadata.GetVersion());
            json << GetEntityAsJsonUnsafe(entity);
            first = false;
        }
    }

    json << "]}}";
    return json.str();
}

// ============================================================================
// DYNAMIC ENTITY CREATION IMPLEMENTATIONS
// ============================================================================

Entity World::CreateFromBundle(const ComponentBundle& bundle)
{
    EntityHandle handle = CreateFromBundleHandle(bundle);
    return Entity(this, handle);
}

EntityHandle World::CreateFromBundleHandle(const ComponentBundle& bundle)
{
    const auto& signature = bundle.GetSignature();

    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);

    // Register component sizes for archetype table creation.
    for (ComponentTypeId typeId : signature.GetComponents())
    {
        componentSizes.try_emplace(typeId, bundle.GetComponentSize(typeId));
    }

    ComponentSignature withRequired = signature;
    AddRequiredClosure(withRequired);
    Archetype* archetype = GetOrCreateArchetype(withRequired);
    std::vector<RequiredColumn> required;
    ResolveRequiredColumns(*archetype, signature, required);

    if (!ReserveRowForCreate(*archetype) || !ReserveAddedForCreates(archetype->GetSignature(), 1))
        return EntityHandle{};
    EntityHandle entity = CreateEntityUnsafe();
    if (!entity.IsValid())
        return entity;
    auto& metadata = *entityMetadata.At(entity.Index);
    metadata.archetype = archetype;
    EntityLocation loc = archetype->AddEntityUnsafe(entity);
    metadata.SetLocation(loc);
    WriteRequiredColumns(*archetype, loc, required);

    // Set all components from bundle via type-erased raw write.
    for (ComponentTypeId typeId : signature.GetComponents())
    {
        const void* componentData = bundle.GetComponentData(typeId);
        size_t componentSize = bundle.GetComponentSize(typeId);

        if (componentData && componentSize > 0)
        {
            archetype->SetComponentRawAt(
                metadata.GetLocation(),
                typeId, componentData, componentSize);
        }
    }

    // Lifecycle events (§6.1): bundle creation bypasses the unified add body.
    RecordAddedForSignature(archetype->GetSignature(), entity);

    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    return entity;
}

Entity World::CreateFromSignature(const ComponentSignature& signature)
{
    EntityHandle handle = CreateFromSignatureHandle(signature);
    return Entity(this, handle);
}

EntityHandle World::CreateFromSignatureHandle(const ComponentSignature& signature)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    ComponentSignature withRequired = signature;
    AddRequiredClosure(withRequired);
    Archetype* archetype = GetOrCreateArchetype(withRequired);
    std::vector<RequiredColumn> required;
    ResolveRequiredColumns(*archetype, signature, required);

    if (!ReserveRowForCreate(*archetype) || !ReserveAddedForCreates(archetype->GetSignature(), 1))
        return EntityHandle{};
    EntityHandle entity = CreateEntityUnsafe();
    if (!entity.IsValid())
        return entity;
    auto& metadata = *entityMetadata.At(entity.Index);
    metadata.archetype = archetype;
    EntityLocation loc = archetype->AddEntityUnsafe(entity);
    metadata.SetLocation(loc);

    WriteRequiredColumns(*archetype, loc, required);

    // Lifecycle events (§6.1 C3): signature-create makes query-visible
    // entities without writing data — Added still fires per subscribed type.
    RecordAddedForSignature(archetype->GetSignature(), entity);

    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    return entity;
}

namespace
{
// One run of EntityHandle values inside a component of `TypeId`: an entity field or the parent relation.
struct EntityFieldSlot
{
    ComponentTypeId TypeId = 0;
    uint32 Offset = 0;
    uint32 Count = 0;
};

// Appends to `out` the entity fields of the components of `signature`. `fields` is working storage that a caller keeps
// for its next call.
void CollectEntityFields(const ComponentSignature& signature, ComponentTypeId parentType, uint32 parentOffset,
                         std::vector<EntityFieldRun>& fields, std::vector<EntityFieldSlot>& out)
{
    for (const ComponentTypeId typeId : signature.GetComponents())
    {
        fields.clear();
        ComponentFieldRegistry::AppendEntityFields(typeId, fields);
        for (const EntityFieldRun& field : fields)
            out.push_back({typeId, field.Offset, field.Count});
    }
    if (parentType == 0 || !signature.Contains(parentType))
        return;
    const bool reflected = std::any_of(out.begin(), out.end(), [parentType, parentOffset](const EntityFieldSlot& slot)
                                       { return slot.TypeId == parentType && slot.Offset == parentOffset; });
    if (!reflected)
        out.push_back({parentType, parentOffset, 1});
}

// Points each entity of `namedEntities`, which the copy at `position` holds, at its copy in `targets`.
void RemapNamedEntities(std::vector<std::pair<std::string, EntityHandle>>& namedEntities, const CloneCopies& copies,
                        std::size_t position, std::span<const EntityHandle> targets)
{
    for (auto& [id, named] : namedEntities)
    {
        const std::optional<uint32> target = copies.TargetOf(named, position);
        named = target ? targets[*target] : EntityHandle{};
    }
}

// The kept components and kept field lines that a clone of `sources` copied to `targets` in `store`
// name the copies as an entity field of the rows does: the same copy's entry of a listed entity, else
// no entity.
void RemapKeptNamedEntities(std::span<const EntityHandle> sources, std::span<const EntityHandle> targets,
                            UnresolvedComponentStore& store)
{
    const CloneCopies copies(sources);
    for (std::size_t position = 0; position < targets.size(); ++position)
    {
        if (const auto it = store.Map().find(targets[position]); it != store.Map().end())
        {
            for (PreservedComponent& kept : it->second)
                RemapNamedEntities(kept.NamedEntities, copies, position, targets);
        }
        if (const auto it = store.FieldMap().find(targets[position]); it != store.FieldMap().end())
        {
            for (PreservedField& kept : it->second)
                RemapNamedEntities(kept.NamedEntities, copies, position, targets);
        }
    }
}

} // namespace

template <typename Replacement>
void World::RewriteEntityReferences(std::span<const EntityHandle> holders, const Replacement& replacementOf)
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    std::vector<EntityFieldRun> fields;
    std::vector<EntityFieldSlot> slots;
    std::vector<std::byte> row;
    for (const EntityHandle holder : holders)
    {
        if (!IsValid(holder))
            continue;
        const Archetype* archetype = entityMetadata.At(holder.Index)->archetype;
        if (!archetype || !archetype->HasTable())
            continue;
        slots.clear();
        CollectEntityFields(archetype->GetSignature(), 0, 0, fields, slots);
        // The slots of one component are adjacent; each component that changes is written once.
        for (std::size_t first = 0; first < slots.size();)
        {
            const ComponentTypeId typeId = slots[first].TypeId;
            std::size_t end = first;
            while (end < slots.size() && slots[end].TypeId == typeId)
                ++end;
            const IComponentHandler* handler = ComponentRegistry::GetHandler(typeId);
            const EntityMetadata& metadata = *entityMetadata.At(holder.Index);
            const auto* bytes =
                static_cast<const std::byte*>(archetype->GetComponentRawAt(metadata.GetLocation(), typeId));
            if (typeId != m_ParentRelationType && handler && bytes)
            {
                row.assign(bytes, bytes + handler->GetComponentSize());
                bool changed = false;
                for (std::size_t slot = first; slot < end; ++slot)
                {
                    for (uint32 i = 0; i < slots[slot].Count; ++i)
                    {
                        const uint32 offset = slots[slot].Offset + i * static_cast<uint32>(sizeof(EntityHandle));
                        EntityHandle value;
                        std::memcpy(&value, row.data() + offset, sizeof(value));
                        const EntityHandle replacement = value.IsValid() ? replacementOf(value) : value;
                        if (replacement == value)
                            continue;
                        std::memcpy(row.data() + offset, &replacement, sizeof(replacement));
                        changed = true;
                    }
                }
                if (changed)
                    AddOrSetComponentBytesInternal(holder, typeId, row.data(), row.size());
            }
            first = end;
        }
    }

    if (!m_UnresolvedComponents)
        return;
    UnresolvedComponentStore& store = *m_UnresolvedComponents;
    const auto rewriteNames = [&replacementOf](std::vector<std::pair<std::string, EntityHandle>>& namedEntities)
    {
        for (auto& [id, named] : namedEntities)
        {
            if (named.IsValid())
                named = replacementOf(named);
        }
    };
    for (const EntityHandle holder : holders)
    {
        if (const auto it = store.Map().find(holder); it != store.Map().end())
        {
            for (PreservedComponent& kept : it->second)
                rewriteNames(kept.NamedEntities);
        }
        if (const auto it = store.FieldMap().find(holder); it != store.FieldMap().end())
        {
            for (PreservedField& kept : it->second)
                rewriteNames(kept.NamedEntities);
        }
    }
}

void World::ClearEntityReferences(std::span<const EntityHandle> holders, std::span<const EntityHandle> targets)
{
    if (holders.empty() || targets.empty())
        return;
    RewriteEntityReferences(holders,
                            [targets](EntityHandle named)
                            {
                                const bool isTarget = std::find(targets.begin(), targets.end(), named) != targets.end();
                                return isTarget ? EntityHandle{} : named;
                            });
}

void World::RedirectEntityReferences(std::span<const EntityHandle> originals, std::span<const EntityHandle> copies)
{
    assert(originals.size() == copies.size() && "RedirectEntityReferences takes the copy of each original");
    FastHashMap<EntityHandle, EntityHandle, EntityHandleHash> copyOf;
    copyOf.reserve(originals.size());
    for (std::size_t position = 0; position < originals.size(); ++position)
        copyOf.emplace(originals[position], copies[position]);
    RewriteEntityReferences(copies,
                            [&copyOf](EntityHandle named)
                            {
                                const auto copy = copyOf.find(named);
                                return copy != copyOf.end() ? copy->second : named;
                            });
}

bool World::PlanClone(std::span<const EntityHandle> entities, ClonePlan& plan) const
{
    plan = ClonePlan{};
    for (const EntityHandle entity : entities)
    {
        if (!IsValid(entity))
        {
            Logger::Log::Error("[ECS] PlanClone refused entity {}: it is not alive in this world. Plan only live "
                               "entities of the source world",
                               entity.ToString());
            return false;
        }
    }
    const std::size_t count = entities.size();
    plan.m_Sources.assign(entities.begin(), entities.end());
    plan.m_GroupOfPosition.resize(count);
    plan.m_GroupedIndexOfPosition.resize(count);

    // One group per source archetype, in first-seen order.
    for (std::size_t position = 0; position < count; ++position)
    {
        const Archetype* archetype = entityMetadata.At(entities[position].Index)->archetype;
        auto groupIt = std::find_if(plan.m_Groups.begin(), plan.m_Groups.end(),
                                    [archetype](const ClonePlan::Group& group) { return group.Source == archetype; });
        if (groupIt == plan.m_Groups.end())
        {
            plan.m_Groups.push_back({archetype, 0, 0});
            groupIt = plan.m_Groups.end() - 1;
        }
        ++groupIt->Count;
        plan.m_GroupOfPosition[position] = static_cast<uint32>(groupIt - plan.m_Groups.begin());
    }
    uint32 firstTarget = 0;
    for (ClonePlan::Group& group : plan.m_Groups)
    {
        group.FirstTarget = firstTarget;
        firstTarget += group.Count;
    }
    std::vector<uint32> placedInGroup(plan.m_Groups.size(), 0);
    plan.m_GroupedSources.resize(count);
    for (std::size_t position = 0; position < count; ++position)
    {
        const uint32 group = plan.m_GroupOfPosition[position];
        const uint32 groupedIndex = plan.m_Groups[group].FirstTarget + placedInGroup[group]++;
        plan.m_GroupedIndexOfPosition[position] = groupedIndex;
        plan.m_GroupedSources[groupedIndex] = entities[position];
    }

    // Entity fields name source entities; each names the same copy's entry of that entity.
    const CloneCopies copies(entities);
    std::vector<EntityFieldRun> fields;
    std::vector<std::vector<EntityFieldSlot>> slotsOfGroup(plan.m_Groups.size());
    for (std::size_t group = 0; group < plan.m_Groups.size(); ++group)
    {
        if (const Archetype* archetype = plan.m_Groups[group].Source; archetype && archetype->HasTable())
            CollectEntityFields(archetype->GetSignature(), m_ParentRelationType, m_ParentRelationOffset, fields,
                                slotsOfGroup[group]);
    }
    for (std::size_t position = 0; position < count; ++position)
    {
        const uint32 group = plan.m_GroupOfPosition[position];
        const EntityMetadata& metadata = *entityMetadata.At(entities[position].Index);
        for (const EntityFieldSlot& slot : slotsOfGroup[group])
        {
            const auto* bytes = static_cast<const std::byte*>(plan.m_Groups[group].Source->GetComponentRawAt(
                metadata.GetLocation(), slot.TypeId));
            if (!bytes)
                continue;
            for (uint32 i = 0; i < slot.Count; ++i)
            {
                const uint32 offset = slot.Offset + i * static_cast<uint32>(sizeof(EntityHandle));
                EntityHandle value;
                std::memcpy(&value, bytes + offset, sizeof(value));
                // Most slots of a list are empty, and the row's bytes hold them as they are.
                if (value == EntityHandle{})
                    continue;
                const uint32 target = copies.TargetOf(value, position).value_or(ClonePlan::kNoPosition);
                plan.m_FieldTargets.push_back({slot.TypeId, static_cast<uint32>(position), offset, target});
            }
        }
    }
    // Last, so that a plan whose allocation failed matches no world.
    plan.m_SourceWorldId = m_WorldId;
    plan.m_SourceLayoutMigrations = m_LayoutMigrationCount;
    return true;
}

bool World::PlanMatchesLayouts(const ClonePlan& plan) const
{
    return plan.m_SourceWorldId == m_WorldId && plan.m_SourceLayoutMigrations == m_LayoutMigrationCount;
}

void World::CopyGroupRows(const World& source, const ClonePlan& plan, uint32 group, Archetype& target,
                          const EntityRemap& remap)
{
    const ClonePlan::Group& planned = plan.m_Groups[group];
    const std::span<const EntityHandle> targets(remap.m_GroupedTargets.data() + planned.FirstTarget, planned.Count);
    const std::span<const EntityHandle> sources(plan.m_GroupedSources.data() + planned.FirstTarget, planned.Count);
    if (!target.HasTable())
    {
        // A signature of tags only has no rows to place.
        for (const EntityHandle entity : targets)
            entityMetadata.At(entity.Index)->archetype = &target;
        return;
    }
    // A source world that sized none of the columns has no rows to copy from; the rows stay as placed.
    const std::span<const ArchetypeChunk> sourceChunks =
        planned.Source->HasTable() ? planned.Source->GetTable().GetChunks() : std::span<const ArchetypeChunk>{};
    uint32 placed = 0;
    while (placed < planned.Count)
    {
        const RowRun run = target.AddEntitiesUnsafe(targets.subspan(placed));
        ArchetypeChunk& targetChunk = target.GetTable().GetChunks()[run.ChunkIndex];
        for (uint32 row = 0; row < run.Count; ++row)
        {
            EntityMetadata& metadata = *entityMetadata.At(targets[placed + row].Index);
            metadata.archetype = &target;
            metadata.SetLocation(EntityLocation{run.ChunkIndex, run.FirstIndex + row});
        }
        uint32 copied = sourceChunks.empty() ? run.Count : 0;
        while (copied < run.Count)
        {
            const EntityLocation from = source.entityMetadata.At(sources[placed + copied].Index)->GetLocation();
            uint32 length = 1;
            while (copied + length < run.Count)
            {
                const EntityLocation next = source.entityMetadata.At(sources[placed + copied + length].Index)->GetLocation();
                if (next.ChunkIndex != from.ChunkIndex || next.IndexInChunk != from.IndexInChunk + length)
                    break;
                ++length;
            }
            ArchetypeChunk::CopyRows(sourceChunks[from.ChunkIndex], from.IndexInChunk, targetChunk,
                                     run.FirstIndex + copied, length);
            copied += length;
        }
        if (!sourceChunks.empty())
            source.CaptureCopiedRows(target, targetChunk, run.FirstIndex, sources.subspan(placed, run.Count));
        placed += run.Count;
    }
}

void World::CaptureCopiedRows(const Archetype& target, ArchetypeChunk& chunk, uint32 firstRow,
                              std::span<const EntityHandle> sources) const
{
    for (const ComponentTypeId typeId : target.GetSignature().GetComponents())
    {
        if (!m_CaptureHookSignature.Contains(typeId))
            continue;
        const int column = target.GetTable().FindColumnIndex(typeId);
        if (column < 0)
            continue;
        for (uint32 row = 0; row < sources.size(); ++row)
            InvokeCaptureHook(typeId, sources[row], chunk.GetComponentRaw(column, firstRow + row));
    }
}

void World::UndoCloneTargets(EntityRemap& remap, UnresolvedComponentStore& store)
{
    // Each group's rows were appended in plan order to an archetype of its own, so each removal takes
    // the archetype's last row and moves no other row.
    for (auto it = remap.m_GroupedTargets.rbegin(); it != remap.m_GroupedTargets.rend(); ++it)
    {
        store.EraseEntity(*it);
        EntityMetadata& metadata = *entityMetadata.At(it->Index);
        if (metadata.archetype)
            metadata.archetype->RemoveEntityUnsafe(metadata.GetLocation());
    }
    // Reverse take order gives the free list back its order; the caller reserved room for the new slots.
    for (auto it = remap.m_Targets.rbegin(); it != remap.m_Targets.rend(); ++it)
    {
        EntityMetadata& metadata = *entityMetadata.At(it->Index);
        metadata.SetAlive(false);
        metadata.archetype = nullptr;
        if (!RetireSlotIfSpent(it->Index))
        {
            freeIndices.push_back(it->Index);
            metadata.onFreeList = true;
        }
    }
    entityCount.fetch_sub(remap.m_Targets.size(), std::memory_order_relaxed);
    remap.m_Targets.clear();
    remap.m_GroupedTargets.clear();
    remap.m_TargetArchetypes.clear();
}

CloneResult World::CreateBatchFromWorld(const World& source, const ClonePlan& plan, EntityRemap& remap)
{
    assert(&source != this &&
           "CreateBatchFromWorld copies between two worlds; use Scene::CopyEntitySubtrees inside one world");
    remap.m_Targets.clear();
    if (&source == this)
    {
        Logger::Log::Error("[ECS] CreateBatchFromWorld refused: the source is this world. Use "
                           "Scene::CopyEntitySubtrees to copy inside one world");
        return CloneResult::StalePlan;
    }
    if (source.m_WorldId != plan.m_SourceWorldId)
    {
        Logger::Log::Error("[ECS] CreateBatchFromWorld refused: the plan was built from another world. Build it with "
                           "PlanClone on the source world");
        return CloneResult::StalePlan;
    }
    if (!source.PlanMatchesLayouts(plan))
    {
        Logger::Log::Error("[ECS] CreateBatchFromWorld refused: a component's layout changed after the plan was built, "
                           "so its field offsets are wrong. Build a new plan with PlanClone; nothing was created");
        return CloneResult::StalePlan;
    }
    const std::size_t count = plan.m_Sources.size();
    if (count == 0)
        return CloneResult::Created;
    for (std::size_t position = 0; position < count; ++position)
    {
        const EntityHandle entity = plan.m_Sources[position];
        if (!source.IsValid(entity) ||
            source.entityMetadata.At(entity.Index)->archetype != plan.m_Groups[plan.m_GroupOfPosition[position]].Source)
        {
            Logger::Log::Error("[ECS] CreateBatchFromWorld refused entity {}: it died or changed archetype after its "
                               "plan was built. Build a new plan with PlanClone; nothing was created",
                               entity.ToString());
            return CloneResult::StalePlan;
        }
    }

    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    if (!HasRoomForEntities(count))
        return CloneResult::NoRoom;
    if (!ReserveSlotsForCreates(count))
        return CloneResult::NoMemory;

    // The target archetype keeps the source signature: every column is copied, so the
    // source row already holds what its requirements need.
    remap.m_Targets.resize(count);
    remap.m_GroupedTargets.resize(count);
    remap.m_TargetArchetypes.assign(plan.m_Groups.size(), nullptr);
    for (std::size_t group = 0; group < plan.m_Groups.size(); ++group)
    {
        const ClonePlan::Group& planned = plan.m_Groups[group];
        if (!planned.Source)
            continue;
        const ComponentSignature& signature = planned.Source->GetSignature();
        Archetype* target = nullptr;
        if (const auto it = archetypes.find(signature); it != archetypes.end())
        {
            target = it->second.get();
        }
        else
        {
            for (const ComponentTypeId typeId : signature.GetComponents())
            {
                const auto sizeIt = source.componentSizes.find(typeId);
                if (sizeIt != source.componentSizes.end())
                    componentSizes.try_emplace(typeId, sizeIt->second);
            }
            target = GetOrCreateArchetype(signature);
        }
        if (!ReserveRowsForCreates(*target, planned.Count))
        {
            remap.m_Targets.clear();
            return CloneResult::NoMemory;
        }
        remap.m_TargetArchetypes[group] = target;
    }
    if (!ReserveAddedForClone(plan))
    {
        remap.m_Targets.clear();
        return CloneResult::NoMemory;
    }

    // The source's preserved unknown components and fields belong to the rows. Their copy can fail after the
    // take, so what its rollback needs is allocated here: the store, and room for every slot on the free list.
    const UnresolvedComponentStore* sourceStore = source.TryGetUnresolvedComponents();
    UnresolvedComponentStore* store = nullptr;
    if (sourceStore && (!sourceStore->Empty() || !sourceStore->FieldsEmpty()))
    {
        try
        {
            freeIndices.reserve(freeIndices.size() + count);
            store = &GetUnresolvedComponents();
            store->CopyReferences(*sourceStore);
        }
        catch (const std::bad_alloc&)
        {
            remap.m_Targets.clear();
            ReportOutOfMemory();
            return CloneResult::NoMemory;
        }
    }

    // Handles in plan order, so the k-th entity of a template is created k-th (handle determinism).
    for (std::size_t position = 0; position < count; ++position)
    {
        const EntityHandle entity = CreateEntityUnsafe();
        remap.m_Targets[position] = entity;
        remap.m_GroupedTargets[plan.m_GroupedIndexOfPosition[position]] = entity;
    }
    for (std::size_t group = 0; group < plan.m_Groups.size(); ++group)
    {
        if (Archetype* target = remap.m_TargetArchetypes[group])
            CopyGroupRows(source, plan, static_cast<uint32>(group), *target, remap);
    }

    for (const ClonePlan::FieldTarget& field : plan.m_FieldTargets)
    {
        Archetype* target = remap.m_TargetArchetypes[plan.m_GroupOfPosition[field.Position]];
        const EntityMetadata& metadata = *entityMetadata.At(remap.m_Targets[field.Position].Index);
        auto* bytes =
            static_cast<std::byte*>(target->GetComponentRawAt(metadata.GetLocation(), field.TypeId));
        if (!bytes)
            continue;
        const EntityHandle value =
            field.TargetPosition == ClonePlan::kNoPosition ? EntityHandle{} : remap.m_Targets[field.TargetPosition];
        std::memcpy(bytes + field.Offset, &value, sizeof(value));
    }

    if (store)
    {
        try
        {
            for (std::size_t position = 0; position < count; ++position)
                store->CopyEntity(*sourceStore, plan.m_Sources[position], remap.m_Targets[position]);
            RemapKeptNamedEntities(plan.m_Sources, remap.m_Targets, *store);
        }
        catch (const std::bad_alloc&)
        {
            UndoCloneTargets(remap, *store);
            ReportOutOfMemory();
            return CloneResult::NoMemory;
        }
    }

    for (std::size_t group = 0; group < plan.m_Groups.size(); ++group)
    {
        if (const Archetype* target = remap.m_TargetArchetypes[group])
            RecordAddedForSignatureBatch(target->GetSignature(),
                                         remap.m_GroupedTargets.data() + plan.m_Groups[group].FirstTarget,
                                         plan.m_Groups[group].Count);
    }

    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    return CloneResult::Created;
}

std::vector<EntityHandle> World::CreateBatchFromBundle(size_t count, const ComponentBundle& bundle)
{
    const auto& signature = bundle.GetSignature();

    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);
    if (!HasRoomForEntities(count) || !ReserveSlotsForCreates(count))
        return {};

    for (ComponentTypeId typeId : signature.GetComponents())
    {
        componentSizes.try_emplace(typeId, bundle.GetComponentSize(typeId));
    }

    ComponentSignature withRequired = signature;
    AddRequiredClosure(withRequired);
    Archetype* archetype = GetOrCreateArchetype(withRequired);

    if (!ReserveRowsForCreates(*archetype, count) || !ReserveAddedForCreates(archetype->GetSignature(), count))
        return {};
    std::vector<RequiredColumn> required;
    ResolveRequiredColumns(*archetype, signature, required);

    std::vector<EntityHandle> entities;
    entities.reserve(count);

    for (size_t i = 0; i < count; ++i)
    {
        EntityHandle entity = CreateEntityUnsafe();
        auto& metadata = *entityMetadata.At(entity.Index);
        metadata.archetype = archetype;
        EntityLocation loc = archetype->AddEntityUnsafe(entity);
        metadata.SetLocation(loc);
        WriteRequiredColumns(*archetype, loc, required);
        entities.push_back(entity);
    }

    for (EntityHandle entity : entities)
    {
        auto& metadata = *entityMetadata.At(entity.Index);
        for (ComponentTypeId typeId : signature.GetComponents())
        {
            const void* componentData = bundle.GetComponentData(typeId);
            size_t componentSize = bundle.GetComponentSize(typeId);

            if (componentData && componentSize > 0)
            {
                archetype->SetComponentRawAt(
                    metadata.GetLocation(),
                    typeId, componentData, componentSize);
            }
        }
    }

    // Lifecycle events (§6.1 C3): batch-bundle is a separate body from
    // CreateFromBundleHandle — recorded per batch, per subscribed type.
    RecordAddedForSignatureBatch(archetype->GetSignature(), entities.data(), entities.size());

    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    return entities;
}

// ============================================================================
// SPARE CHUNKS
// ============================================================================

uint32_t Archetype::FreeSpareChunks()
{
    return m_Table ? m_Table->FreeSpareChunks() : 0;
}

// ============================================================================
// ARCHETYPE COMPATIBILITY METHODS
// ============================================================================

std::vector<EntityHandle> Archetype::CollectEntities() const
{
    std::vector<EntityHandle> result;
    if (!m_Table)
        return result;
    result.reserve(m_Table->GetEntityCount());
    for (const auto& chunk : m_Table->GetChunks())
    {
        const EntityHandle* handles = chunk.GetEntityHandles();
        uint32_t count = chunk.GetCount();
        for (uint32_t i = 0; i < count; ++i)
            result.push_back(handles[i]);
    }
    return result;
}

std::pair<void*, std::size_t> Archetype::GetChunkDataRaw(ComponentTypeId typeId, std::size_t chunkIndex)
{
    if (!m_Table)
        return {nullptr, 0};
    int colIdx = m_Table->FindColumnIndex(typeId);
    if (colIdx < 0)
        return {nullptr, 0};
    auto chunks = m_Table->GetChunks();
    if (chunkIndex >= chunks.size())
        return {nullptr, 0};
    // Change signaling: this hands out a mutable span over the column — a
    // write grant (managed/ABI writers, including the v1.6 slice paths).
    // Managed READS should migrate to the read-only ABI entry (v1.7) so they
    // stop over-stamping (design Q7/M11).
    if (world)
    {
#if GE_DEBUG_INSTRUMENTATION
        if (world->IsStampAuditArmed())
            StampAuditLog::RecordGrant(nullptr, *m_Table, chunkIndex, static_cast<std::size_t>(colIdx));
#endif
        m_Table->StampColumnVersion(chunkIndex, static_cast<std::size_t>(colIdx),
                                    world->NextGlobalSystemVersion());
        // Dirty-feed coverage for the span-writer class (P2 amendment A4):
        // a mutable span is invisible to both the unified Set body and the
        // in-place bump helper, so a subscribed-type grant emits the whole
        // chunk — coarse over-report, symmetric with the coarse
        // stamp-at-grant above. Without this a managed WorldTransform span
        // write would freeze feed consumers indefinitely (data-only write:
        // no reconcile trigger, no feed entry).
        if (world->IsComponentDirtyFeedEnabledFor(typeId))
        {
            auto& chunk = chunks[chunkIndex];
            world->EmitComponentDirtyBatch(typeId, chunk.GetEntityHandles(),
                                           chunk.GetCount());
        }
    }
    return {chunks[chunkIndex].GetColumnRaw(colIdx), chunks[chunkIndex].GetCount()};
}

std::pair<const void*, std::size_t> Archetype::GetChunkDataRaw(ComponentTypeId typeId, std::size_t chunkIndex) const
{
    if (!m_Table)
        return {nullptr, 0};
    int colIdx = m_Table->FindColumnIndex(typeId);
    if (colIdx < 0)
        return {nullptr, 0};
    auto chunks = m_Table->GetChunks();
    if (chunkIndex >= chunks.size())
        return {nullptr, 0};
    return {chunks[chunkIndex].GetColumnRaw(colIdx), chunks[chunkIndex].GetCount()};
}

// ============================================================================
// ARCHETYPE MANAGEMENT IMPLEMENTATIONS
// ============================================================================

size_t World::FreeSpareChunks()
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);

    size_t totalFreed = 0;
    for (auto& [sig, archetype] : archetypes)
    {
        totalFreed += archetype->FreeSpareChunks();
    }

    // Chunk memory was freed (no row moved). Bump the structural version so that
    // caches keyed on it drop any chunk address they hold.
    if (totalFreed > 0)
        structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);

    return totalFreed;
}

size_t World::PruneEmptyArchetypes()
{
    CheckRemovalReentry();
    std::unique_lock lock(worldMutex);

    // Two-pass prune: first collect the set of archetypes to remove, then erase
    // all graph edges in surviving archetypes that point to them, THEN destroy.
    // This prevents dangling Archetype* pointers in m_AddEdges / m_RemoveEdges.
    FlatSet<Archetype*> toPrune;
    for (auto& [sig, arch] : archetypes)
    {
        // Without a table, an archetype cannot tell whether an entity is in it.
        if (arch->HasTable() && arch->GetEntityCount() == 0)
            toPrune.Insert(arch.get());
    }

    if (toPrune.Empty())
        return 0;

    // Scrub edges in surviving archetypes.
    for (auto& [sig, arch] : archetypes)
    {
        if (toPrune.Contains(arch.get()))
            continue;
        arch->EraseEdgesTo(toPrune);
    }
    m_ArchetypeMatches->RemoveArchetypes(toPrune);

    // Now safe to destroy the archetypes themselves.
    size_t prunedCount = 0;
    for (auto it = archetypes.begin(); it != archetypes.end();)
    {
        if (toPrune.Contains(it->second.get()))
        {
            it = archetypes.erase(it);
            ++prunedCount;
        }
        else
        {
            ++it;
        }
    }

    // Invalidate CachedQuery's archetype copies and the CreateHandle caches (so
    // thread_local cached Archetype* is discarded).
    structuralChangeVersion.fetch_add(1, std::memory_order_relaxed);
    ++m_WorldGeneration;

    Logger::Log::Info("[ECS] Pruned {} empty archetypes", prunedCount);
    return prunedCount;
}

} // namespace ECS
} // namespace GameEngine
