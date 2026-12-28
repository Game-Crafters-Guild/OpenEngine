#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "Core/CpuProfiler.h"
#include "ECS/ECS.h"
#include "UndoRedo/History/EditChangeKind.h"

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Editor
{
// Lightweight publish/subscribe channel for editor-side state changes.
// This intentionally stays small and concrete (no generic "event bus" naming)
// and can be expanded with additional event types as the editor grows.
class EditorChangeNotifications
{
public:
    using ChangeKind = EditChangeKind;

    struct ComponentChangedEvent
    {
        ECS::World* world = nullptr;
        ECS::EntityHandle entity{};
        ECS::ComponentTypeId componentType = 0;
        ChangeKind kind = ChangeKind::Commit;
        // Observer-authored data outside the active history snapshot.
        bool Untracked = false;
    };

    using ComponentChangedCallback = std::function<void(const ComponentChangedEvent&)>;

    // What a structural change did to the world.
    enum class StructureChange : std::uint8_t
    {
        Composition, // entities, components or parents were added, removed or moved
        EnableState, // entities were only switched on or off: no entity, component or asset reference changed
        PlayBegan,   // Play began: the game's start hooks can have made entities; the scene's own entities are unchanged
        PlayEnded,   // Play ended: the scene is as it was before Play, and the entities that Play made are gone
        PrefabFile   // the file of a prefab went or came back: only what the views show of its instances changed
    };

    // A structural change of a world: entities created, destroyed, reparented or switched on or off.
    // `change` tells a switch, the two ends of Play and a prefab file from the others. The event is not tied to a single
    // component type.
    struct WorldStructureChangedEvent
    {
        ECS::World* world = nullptr;
        ChangeKind kind = ChangeKind::Commit;
        StructureChange change = StructureChange::Composition;
    };

    using WorldStructureChangedCallback = std::function<void(const WorldStructureChangedEvent&)>;
    // The editor switched to another project: per-project editor state (open documents, previews)
    // belongs to the project that is gone.
    using ProjectSwitchedCallback = std::function<void()>;

    struct SubscriptionToken
    {
        std::uint64_t id = 0;
        explicit operator bool() const { return id != 0; }
    };

    // The id of this channel, unique in the process: a channel made at the address of a destroyed one
    // has another id.
    std::uint64_t GetChannelId() const { return m_ChannelId; }

    SubscriptionToken SubscribeComponentChanged(ComponentChangedCallback cb)
    {
        if (!cb)
            return {};
        std::lock_guard<std::mutex> lock(m_Mutex);
        const std::uint64_t id = m_NextId++;
        m_ComponentChanged.emplace(id, std::make_shared<ComponentSlot>(std::move(cb)));
        return SubscriptionToken{id};
    }

    SubscriptionToken SubscribeWorldStructureChanged(WorldStructureChangedCallback cb)
    {
        if (!cb)
            return {};
        std::lock_guard<std::mutex> lock(m_Mutex);
        const std::uint64_t id = m_NextId++;
        m_WorldStructureChanged.emplace(id, std::make_shared<WorldStructureSlot>(std::move(cb)));
        return SubscriptionToken{id};
    }

    SubscriptionToken SubscribeProjectSwitched(ProjectSwitchedCallback cb)
    {
        if (!cb)
            return {};
        std::lock_guard<std::mutex> lock(m_Mutex);
        const std::uint64_t id = m_NextId++;
        m_ProjectSwitched.emplace(id, std::make_shared<ProjectSwitchedSlot>(std::move(cb)));
        return SubscriptionToken{id};
    }
    // Unsubscribe marks the slot dead before erasing so any in-flight dispatch
    // snapshot that still holds a shared_ptr to the slot will skip the callback
    // rather than call it on a destroyed subscriber.
    void Unsubscribe(SubscriptionToken token)
    {
        if (!token)
            return;
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (auto it = m_ComponentChanged.find(token.id); it != m_ComponentChanged.end())
        {
            if (it->second)
                it->second->Alive.store(false, std::memory_order_release);
            m_ComponentChanged.erase(it);
        }
        if (auto it = m_WorldStructureChanged.find(token.id); it != m_WorldStructureChanged.end())
        {
            if (it->second)
                it->second->Alive.store(false, std::memory_order_release);
            m_WorldStructureChanged.erase(it);
        }
        if (auto it = m_ProjectSwitched.find(token.id); it != m_ProjectSwitched.end())
        {
            if (it->second)
                it->second->Alive.store(false, std::memory_order_release);
            m_ProjectSwitched.erase(it);
        }
    }

    template<typename T>
    void NotifyComponentCommit(ECS::World* world, ECS::EntityHandle entity)
    {
        NotifyComponentChanged({world, entity, ECS::GetComponentTypeId<T>(), ChangeKind::Commit});
    }

    template<typename T>
    void NotifyComponentChange(ECS::World* world, ECS::EntityHandle entity, ChangeKind kind)
    {
        NotifyComponentChanged({world, entity, ECS::GetComponentTypeId<T>(), kind});
    }

    void NotifyComponentChanged(const ComponentChangedEvent& e)
    {
        GE_CPU_PROFILE_SCOPE("EditorChangeNotifications.NotifyComponentChanged");
        // Snapshot slots so subscribe/unsubscribe is safe during dispatch.
        // The Alive flag on each slot lets Unsubscribe invalidate in-flight
        // snapshots when an earlier callback tears down later subscribers
        // (e.g. InspectorPanel rebuilding sections mid-notify after Ctrl+Z).
        std::vector<std::shared_ptr<ComponentSlot>> snap;
        {
            GE_CPU_PROFILE_SCOPE("EditorChangeNotifications.NotifyComponentChanged.Snapshot");
            std::lock_guard<std::mutex> lock(m_Mutex);
            snap.reserve(m_ComponentChanged.size());
            for (auto& kv : m_ComponentChanged)
            {
                if (kv.second)
                    snap.push_back(kv.second);
            }
        }

        for (auto& slot : snap)
        {
            GE_CPU_PROFILE_SCOPE("EditorChangeNotifications.NotifyComponentChanged.Dispatch");
            if (slot && slot->Alive.load(std::memory_order_acquire) && slot->Cb)
                slot->Cb(e);
        }
    }

    void NotifyWorldStructureChanged(const WorldStructureChangedEvent& e)
    {
        std::vector<std::shared_ptr<WorldStructureSlot>> snap;
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            snap.reserve(m_WorldStructureChanged.size());
            for (auto& kv : m_WorldStructureChanged)
            {
                if (kv.second)
                    snap.push_back(kv.second);
            }
        }

        for (auto& slot : snap)
        {
            if (slot && slot->Alive.load(std::memory_order_acquire) && slot->Cb)
                slot->Cb(e);
        }
    }

    void NotifyProjectSwitched()
    {
        std::vector<std::shared_ptr<ProjectSwitchedSlot>> snap;
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            snap.reserve(m_ProjectSwitched.size());
            for (auto& kv : m_ProjectSwitched)
            {
                if (kv.second)
                    snap.push_back(kv.second);
            }
        }

        for (auto& slot : snap)
        {
            if (slot && slot->Alive.load(std::memory_order_acquire) && slot->Cb)
                slot->Cb();
        }
    }

private:
    struct ComponentSlot
    {
        std::atomic<bool> Alive{true};
        ComponentChangedCallback Cb;
        explicit ComponentSlot(ComponentChangedCallback c) : Cb(std::move(c)) {}
    };
    struct WorldStructureSlot
    {
        std::atomic<bool> Alive{true};
        WorldStructureChangedCallback Cb;
        explicit WorldStructureSlot(WorldStructureChangedCallback c) : Cb(std::move(c)) {}
    };
    struct ProjectSwitchedSlot
    {
        std::atomic<bool> Alive{true};
        ProjectSwitchedCallback Cb;
        explicit ProjectSwitchedSlot(ProjectSwitchedCallback c) : Cb(std::move(c)) {}
    };

    static std::uint64_t NextChannelId()
    {
        static std::atomic<std::uint64_t> s_NextChannelId{1};
        return s_NextChannelId.fetch_add(1, std::memory_order_relaxed);
    }

    const std::uint64_t m_ChannelId = NextChannelId();
    std::mutex m_Mutex;
    std::uint64_t m_NextId = 1;
    std::unordered_map<std::uint64_t, std::shared_ptr<ComponentSlot>> m_ComponentChanged;
    std::unordered_map<std::uint64_t, std::shared_ptr<WorldStructureSlot>> m_WorldStructureChanged;
    std::unordered_map<std::uint64_t, std::shared_ptr<ProjectSwitchedSlot>> m_ProjectSwitched;
};

/** Publish a committed structure change of `world`. A null `notifications` is a no-op. */
inline void NotifyWorldStructure(EditorChangeNotifications* notifications, ECS::World* world,
                                 EditorChangeNotifications::StructureChange change =
                                     EditorChangeNotifications::StructureChange::Composition)
{
    if (!notifications)
        return;
    EditorChangeNotifications::WorldStructureChangedEvent e{};
    e.world = world;
    e.kind = EditorChangeNotifications::ChangeKind::Commit;
    e.change = change;
    notifications->NotifyWorldStructureChanged(e);
}

/** NotifyWorldStructure for `world`, as a call an API makes later: the announcement of a recorded command. */
inline std::function<void()> WorldStructureNotifier(EditorChangeNotifications* notifications, ECS::World* world)
{
    return [notifications, world]() { NotifyWorldStructure(notifications, world); };
}

} // namespace GameEngine::Editor


