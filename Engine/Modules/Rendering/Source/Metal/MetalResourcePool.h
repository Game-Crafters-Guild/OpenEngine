#pragma once

#include "Memory/ObjectPool.h"
#include "Rendering/Core/Handle.h"

#include <string_view>
#include <utility>

namespace GameEngine::Rendering
{

// A command list uses a record after the device releases its lookup lock. Workers
// may grow the handle table in the meantime. Only pointers move with the table.
// The caller still owns the record's lifetime and serializes table operations.
template <class T, class Table = GenerationalVector<T*>>
class MetalResourcePool
{
  public:
    explicit MetalResourcePool(std::string_view name) : m_Records(name) {}

    auto Create(T&& record)
    {
        return m_Handles.Create(m_Records.New(std::move(record)));
    }

    T* Get(auto handle)
    {
        T** slot = m_Handles.Get(handle);
        return slot != nullptr ? *slot : nullptr;
    }

    const T* Get(auto handle) const
    {
        T* const* slot = m_Handles.Get(handle);
        return slot != nullptr ? *slot : nullptr;
    }

    void Destroy(auto handle)
    {
        T* record = Get(handle);
        m_Handles.Destroy(handle);
        m_Records.Delete(record);
    }

    bool IsValid(auto handle) const { return m_Handles.IsValid(handle); }
    size_t Size() const { return m_Handles.Size(); }

    void ForEach(auto&& visit)
    {
        m_Handles.ForEach([&](auto handle, T* record) { visit(handle, *record); });
    }

    void ForEach(auto&& visit) const
    {
        m_Handles.ForEach([&](auto handle, const T* record) { visit(handle, *record); });
    }

    void Clear()
    {
        m_Handles.ForEach([this](auto, T* record) { m_Records.Delete(record); });
        m_Handles.Clear();
    }

  private:
    Memory::ObjectPool<T> m_Records;
    Table m_Handles;
};

} // namespace GameEngine::Rendering
