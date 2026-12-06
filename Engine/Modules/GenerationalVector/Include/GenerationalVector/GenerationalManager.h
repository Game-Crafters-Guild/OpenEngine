#pragma once

#include "GenerationalHandle.h"

#include <cassert>
#include <limits>
#include <vector>

namespace GenerationalVector {

/**
 * @brief Manages generation tracking for handles
 * 
 * This class tracks which slots are alive and their current generation.
 * It provides efficient allocation and validation of handles.
 */
class GenerationalManager {
public:
    GenerationalManager() = default;
    ~GenerationalManager() = default;

    // Non-copyable but movable
    GenerationalManager(const GenerationalManager&) = delete;
    GenerationalManager& operator=(const GenerationalManager&) = delete;
    GenerationalManager(GenerationalManager&&) = default;
    GenerationalManager& operator=(GenerationalManager&&) = default;

    /**
     * @brief Create a new handle
     * @return A new valid handle
     */
    Handle Create() {
        const Handle::IndexType index = AllocateSlot();
        const Handle::GenerationType generation = m_Generations[index].Generation;
        m_Generations[index].Alive = true;
        ++m_AliveCount;
        return Handle(index, generation);
    }

    /**
     * @brief Destroy a handle, making it invalid
     * @param handle The handle to destroy
     */
    void Destroy(Handle handle) {
        if (!IsAlive(handle)) {
            return;
        }
        const Handle::IndexType index = handle.Index();
        m_Generations[index].Alive = false;
        --m_AliveCount;
        // Retire an exhausted slot instead of wrapping, so no generation
        // repeats on the same index.
        if (m_Generations[index].Generation != std::numeric_limits<Handle::GenerationType>::max()) {
            ++m_Generations[index].Generation;
            FreeSlot(index);
        }
    }

    /**
     * @brief Check if a handle is currently alive
     * @param handle The handle to check
     * @return True if the handle is valid and alive
     */
    bool IsAlive(Handle handle) const {
        if (!handle.IsValid()) {
            return false;
        }
        const Handle::IndexType index = handle.Index();
        if (index >= m_Generations.size()) {
            return false;
        }
        const SlotInfo& slot = m_Generations[index];
        return slot.Alive && slot.Generation == handle.Generation();
    }

    /**
     * @brief Get the live handle occupying a slot
     * @param index The slot index
     * @return The slot's current handle, or an invalid handle if the slot is dead
     */
    Handle HandleAt(Handle::IndexType index) const {
        if (index >= m_Generations.size() || !m_Generations[index].Alive) {
            return Handle{};
        }
        return Handle(index, m_Generations[index].Generation);
    }

    /**
     * @brief Get the current size (number of allocated slots)
     * @return Number of slots that have been allocated
     */
    size_t Size() const { return m_Generations.size(); }

    /**
     * @brief Get the number of currently alive handles
     * @return Number of handles that are currently valid
     */
    size_t AliveCount() const { return m_AliveCount; }

    /**
     * @brief Reserve space for a certain number of handles
     * @param capacity The number of handles to reserve space for
     */
    void Reserve(size_t capacity) {
        m_Generations.reserve(capacity);
        m_FreeList.reserve(capacity);
    }

    /**
     * @brief Clear all handles, making them invalid
     */
    void Clear() {
        m_Generations.clear();
        m_FreeList.clear();
        m_AliveCount = 0;
    }

private:
    friend struct GenerationalManagerTestAccess;

    struct SlotInfo {
        Handle::GenerationType Generation = Handle::kInvalidGeneration + 1; // Start at 1
        bool Alive = false;
    };

    std::vector<SlotInfo> m_Generations;
    std::vector<Handle::IndexType> m_FreeList;
    size_t m_AliveCount = 0;

    Handle::IndexType AllocateSlot() {
        if (!m_FreeList.empty()) {
            const Handle::IndexType index = m_FreeList.back();
            m_FreeList.pop_back();
            return index;
        }
        const auto index = static_cast<Handle::IndexType>(m_Generations.size());
        m_Generations.emplace_back();
        return index;
    }

    void FreeSlot(Handle::IndexType index) {
        m_FreeList.push_back(index);
    }
};

} // namespace GenerationalVector
