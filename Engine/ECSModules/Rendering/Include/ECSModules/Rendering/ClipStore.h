#pragma once

#include "Assets/AnimationClip.h"   // shim that exposes ::GameEngine::AnimationClip via using-alias
#include "Types/Types.h"
#include "AssetCore/GUID.h"
#include <atomic>
#include <deque>
#include <mutex>
#include <unordered_map>

namespace GameEngine {
class AssetManager;
class AssetEventDispatcher;
struct AssetEvent;
}

namespace GameEngine { namespace Engine { namespace Renderer {

// Store for AnimationClips with numeric indices, for ECS-friendly AnimatorRef usage.
// A GUID keeps its index for the whole session: when its asset leaves memory the slot is emptied,
// and the next request or publish fills the same index again.
class ClipStore {
public:
    static ClipStore& Instance();

    // Returns a numeric clip index for the GUID, loading it via AssetManager if needed.
    uint32 GetOrLoadClipIndex(const GUID& guid, AssetManager& am);

    // Register a clip that was created at runtime (e.g., extracted from a container).
    // If the GUID already exists, replaces the stored clip and returns that index.
    // `container` is the asset that published the clip: its unload empties the slot.
    uint32 RegisterRuntimeClip(const GUID& guid, SharedPtr<AnimationClip> clip, const GUID& container = GUID::Null());

    // Insert only when the GUID has no clip. Returns its 1-based index, or 0
    // if the GUID holds a clip (`clip` is not consumed). One lock so a
    // worker cannot first-insert then clobber a concurrent first-insert.
    uint32 TryInsertRuntimeClip(const GUID& guid, SharedPtr<AnimationClip>& clip,
                                const GUID& container = GUID::Null());

    // Direct access by index (1-based IDs; 0 invalid). Null while the slot is empty.
    SharedPtr<AnimationClip> Get(uint32 clipIndex);

    // Index of a GUID whose clip is in the store (0 when absent or its slot is empty).
    uint32 GetIndexIfPresent(const GUID& guid) const;

    // Moves each time that a clip arrives in a slot or leaves it.
    uint64 GetChangeCount() const { return m_ChangeCount.load(std::memory_order_relaxed); }

    struct MemoryUsage
    {
        uint64 ClipCount = 0;
        uint64 Bytes = 0; // AnimationClip::GetMemoryUsage of each stored clip
    };
    // The clips in the store and their bytes. A clip asset of its own is also in the AssetManager's statistics.
    MemoryUsage GetMemoryUsage() const;

    // Empties the slots of clips whose asset, or the container that published them, raises AssetUnloaded.
    // A late event keeps a clip that a load after the unload stored. Detach before `assets` is destroyed.
    void AttachAssetEvents(AssetManager& assets);
    void DetachAssetEvents();

    // Testing utility: clears all registered clips (runtime cache only)
    void ClearForTest();

private:
    ClipStore() = default;

    struct Slot {
        SharedPtr<AnimationClip> Clip;
        GUID Container;
    };

    uint32 FillLocked(const GUID& guid, SharedPtr<AnimationClip> clip, const GUID& container);
    void OnAssetUnloaded(const AssetEvent& event);

    // Guards RegisterRuntimeClip replace of a published slot (model bake
    // reload) against concurrent Get() copies of the same shared_ptr.
    mutable std::mutex m_Mutex;
    std::deque<Slot> m_Clips;                      // index = id-1; deque for pointer stability
    std::atomic<size_t> m_ClipCount{0};            // size published after emplace_back; Get() also locks
    std::unordered_map<GUID, uint32> m_GuidToIndex;
    // Written under m_Mutex. Relaxed: a reader that sees it move asks for a clip after it, and m_Mutex orders that.
    std::atomic<uint64> m_ChangeCount{0};
    AssetEventDispatcher* m_Dispatcher = nullptr;
    AssetManager* m_Assets = nullptr;              // read and set under m_Mutex
    uint32 m_UnloadedCallback = 0;
};

}}} // namespace GameEngine::Engine::Renderer
