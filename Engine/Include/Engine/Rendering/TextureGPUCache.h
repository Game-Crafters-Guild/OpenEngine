// GUID-keyed GPU texture residency map owned by TextureService.

#pragma once

#include "AssetCore/GUID.h"
#include "Rendering/Core/Handle.h"
#include "Types/Types.h"

#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace Engine::Renderer
{

// The GUID -> GPU TextureHandle map behind TextureService::GetOrUpload.
//
// Threading: ECS extraction systems reach GetOrUpload, and SystemManager can fork
// a run of two or more systems of one wave that are not exclusive onto JobSystem
// workers, while the render thread uploads, evicts and hot-swaps through the same
// map. Read-mostly by construction: an entry is written once on
// first touch and then read every frame, so lookups take a shared lock and only
// first-touch publishes, evictions and hot-reload swaps take the exclusive one.
//
// The map is private and every operation locks, so a caller cannot reach the
// storage unsynchronized — which is the property that a bare map member could
// not hold.
class TextureGPUCache
{
  public:
    // A cached texture and the textures it owns. The entry is the companion's only owner:
    // it is published, removed and taken with its parent, under the same lock.
    struct Entry
    {
        Rendering::TextureHandle Texture;
        // The half-resolution normal-variance texture cooked with a normal map, or invalid.
        Rendering::TextureHandle NormalVarianceCompanion;

        bool operator==(const Entry&) const = default;
    };

    bool TryGet(const GUID& guid, Entry& out) const
    {
        std::shared_lock lock(m_Mutex);
        const auto it = m_Map.find(guid);
        if (it == m_Map.end())
            return false;
        out = it->second;
        return true;
    }

    bool Contains(const GUID& guid) const
    {
        std::shared_lock lock(m_Mutex);
        return m_Map.find(guid) != m_Map.end();
    }

    // First-touch publish. Returns the handle now cached for `guid`: `candidate`
    // when this call installed it, otherwise the handle another thread published
    // while this one was still loading and uploading.
    //
    // Uploading outside the lock is what makes the losing case reachable, and it
    // is deliberate — holding the exclusive lock across a multi-millisecond
    // upload would stall every cache hit in the extraction wave behind it. A
    // caller whose candidate was not adopted therefore owns a duplicate GPU
    // texture (and its companion) and must retire it; overwriting instead would orphan the handle
    // other callers are already using.
    Entry PublishOrAdopt(const GUID& guid, const Entry& candidate)
    {
        std::unique_lock lock(m_Mutex);
        return m_Map.emplace(guid, candidate).first->second;
    }

    // Unconditional overwrite, for the render-thread paths that already own the
    // entry (the upload drain, and the hot-swap restore whose failed re-upload
    // may have left a negative entry behind).
    void Set(const GUID& guid, const Entry& entry)
    {
        std::unique_lock lock(m_Mutex);
        m_Map[guid] = entry;
    }

    bool Remove(const GUID& guid, Entry& out)
    {
        std::unique_lock lock(m_Mutex);
        const auto it = m_Map.find(guid);
        if (it == m_Map.end())
            return false;
        out = it->second;
        m_Map.erase(it);
        return true;
    }

    // Move the entries out and leave the cache empty, so shutdown can destroy
    // the textures without holding the lock across IDevice calls.
    FastHashMap<GUID, Entry> Take()
    {
        std::unique_lock lock(m_Mutex);
        FastHashMap<GUID, Entry> taken;
        taken.swap(m_Map);
        return taken;
    }

    // A copy of every entry, so a debug list can ask the device about each one without the lock.
    std::vector<std::pair<GUID, Entry>> Snapshot() const
    {
        std::shared_lock lock(m_Mutex);
        return {m_Map.begin(), m_Map.end()};
    }

    // Drop every entry without destroying anything (the handles are already dead
    // after a device rebuild).
    void Clear()
    {
        std::unique_lock lock(m_Mutex);
        m_Map.clear();
    }

  private:
    mutable std::shared_mutex m_Mutex;
    FastHashMap<GUID, Entry> m_Map;
};

} // namespace Engine::Renderer
} // namespace GameEngine
