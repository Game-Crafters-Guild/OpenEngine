#pragma once

#include "Handle.h"
#include "Types/GrowOnlyVector.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <mutex>
#include <vector>

namespace GameEngine::Rendering
{

/// The opaque backend object of each live handle of one resource type. Any thread may make any call at any time:
/// Get and IsAlive take no lock, and every other call takes the table's lock.
/// The table does not own the objects. A caller that frees one knows that no thread still uses it.
template <typename HandleT>
class ResourceHandleTable
{
  public:
    ResourceHandleTable() = default;
    ResourceHandleTable(const ResourceHandleTable&) = delete;
    ResourceHandleTable& operator=(const ResourceHandleTable&) = delete;

    /// Stores `object` under a new handle. A thread that gets the handle also sees what was written to the object
    /// before this call.
    HandleT Create(void* object);

    /// Ends the handle: from here on it resolves to null, also after its slot has a new handle.
    void Destroy(HandleT handle);

    /// Ends every live handle, as Destroy does.
    void Clear();

    /// The object stored under `handle`, or null when the handle is not live. Beside a Destroy of the same handle
    /// the result is its object or null, never the object of another handle.
    void* Get(HandleT handle) const;

    bool IsAlive(HandleT handle) const { return FindLiveSlot(handle) != nullptr; }

    size_t Size() const;

    /// The live handles in slot order.
    std::vector<HandleT> CopyLiveHandles() const;

  private:
    friend struct ResourceHandleTableTestAccess;

    struct Slot
    {
        // The id of the slot's live handle, or the invalid id. HandleManager gives no id out twice.
        std::atomic<Detail::HandleType> LiveId{Detail::kInvalidHandle};
        std::atomic<void*> Object{nullptr};
    };
    static_assert(decltype(Slot::LiveId)::is_always_lock_free && decltype(Slot::Object)::is_always_lock_free,
                  "a lookup must take no lock");

    // The two steps of a lookup, which another thread can come between.
    const Slot* FindLiveSlot(HandleT handle) const;
    static void* ReadObject(const Slot& slot, HandleT handle);

    // Called under m_Mutex, before m_Handles releases the slot.
    void EndSlot(HandleT handle);

    mutable std::mutex m_Mutex;
    HandleManager m_Handles;
    // One slot for each index of m_Handles. Its blocks never move, so a lookup needs no lock beside a Create.
    GrowOnlyVector<Slot> m_Slots;
};

template <typename HandleT>
HandleT ResourceHandleTable<HandleT>::Create(void* object)
{
    std::lock_guard lock(m_Mutex);
    const HandleT handle = m_Handles.Create();
    const size_t index = static_cast<size_t>(handle.Index());
    m_Slots.GrowTo(index + 1);
    Slot& slot = *m_Slots.At(index);
    // Release: a thread that reads this object also reads that the slot's earlier ids ended (ReadObject).
    slot.Object.store(object, std::memory_order_release);
    slot.LiveId.store(handle.id, std::memory_order_release);
    return handle;
}

template <typename HandleT>
void ResourceHandleTable<HandleT>::Destroy(HandleT handle)
{
    std::lock_guard lock(m_Mutex);
    const bool isAlive = m_Handles.IsAlive(handle);
    assert(isAlive && "Attempting to destroy invalid handle");
    if (!isAlive)
        return;
    EndSlot(handle);
    m_Handles.Destroy(handle);
}

template <typename HandleT>
void ResourceHandleTable<HandleT>::Clear()
{
    std::lock_guard lock(m_Mutex);
    m_Handles.ForEachAlive([this](Handle handle) { EndSlot(handle); });
    m_Handles.Clear();
}

template <typename HandleT>
void* ResourceHandleTable<HandleT>::Get(HandleT handle) const
{
    const Slot* slot = FindLiveSlot(handle);
    return slot ? ReadObject(*slot, handle) : nullptr;
}

template <typename HandleT>
size_t ResourceHandleTable<HandleT>::Size() const
{
    std::lock_guard lock(m_Mutex);
    return m_Handles.Size();
}

template <typename HandleT>
std::vector<HandleT> ResourceHandleTable<HandleT>::CopyLiveHandles() const
{
    std::lock_guard lock(m_Mutex);
    std::vector<HandleT> handles;
    handles.reserve(m_Handles.Size());
    m_Handles.ForEachAlive([&handles](Handle handle) { handles.push_back(handle); });
    return handles;
}

template <typename HandleT>
auto ResourceHandleTable<HandleT>::FindLiveSlot(HandleT handle) const -> const Slot*
{
    if (!handle.IsValid())
        return nullptr;
    const Slot* slot = m_Slots.At(static_cast<size_t>(handle.Index()));
    return slot && slot->LiveId.load(std::memory_order_acquire) == handle.id ? slot : nullptr;
}

template <typename HandleT>
void* ResourceHandleTable<HandleT>::ReadObject(const Slot& slot, HandleT handle)
{
    void* object = slot.Object.load(std::memory_order_acquire);
    // The handle can end and its slot can get another object after FindLiveSlot. The id changes before the object
    // does and never comes back, so an id that is still the handle's means that the object is too.
    return slot.LiveId.load(std::memory_order_relaxed) == handle.id ? object : nullptr;
}

template <typename HandleT>
void ResourceHandleTable<HandleT>::EndSlot(HandleT handle)
{
    Slot& slot = *m_Slots.At(static_cast<size_t>(handle.Index()));
    slot.LiveId.store(Detail::kInvalidHandle, std::memory_order_relaxed);
    slot.Object.store(nullptr, std::memory_order_relaxed);
}

} // namespace GameEngine::Rendering
