#pragma once

#include <Metal/Metal.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

namespace GameEngine::Rendering
{

// Per device, after translation and shipped-library lookup. Compile options are fixed for the
// process. Pass formats and vertex layouts affect the pipeline, not this Metal function.
class MetalVertexFunctions
{
  public:
    // Returns an owned reference. An eviction on another worker cannot invalidate the caller's function.
    MTL::Function* Acquire(const std::string& source, const std::string& entry)
    {
        std::lock_guard lock(m_Mutex);
        if (Entry* cached = Find(source, entry))
        {
            cached->LastUse = ++m_Clock;
            return cached->Function->retain();
        }
        return nullptr;
    }

    // Workers compile outside the lock. If another worker finished first, keep just its reference.
    void Remember(std::string&& source, std::string&& entry, MTL::Function* function)
    {
        const size_t bytes = source.capacity() + entry.capacity();
        if (!function || bytes > kMaxSourceBytes)
            return;

        std::lock_guard lock(m_Mutex);
        if (Find(source, entry))
            return;

        while (m_Count == m_Entries.size() || m_SourceBytes + bytes > kMaxSourceBytes)
        {
            Entry* oldest = std::min_element(m_Entries.data(), m_Entries.data() + m_Count,
                [](const Entry& a, const Entry& b) { return a.LastUse < b.LastUse; });
            m_SourceBytes -= oldest->Source.capacity() + oldest->Name.capacity();
            Entry& last = m_Entries[--m_Count];
            if (oldest != &last)
                *oldest = std::move(last);
            last = {};
        }
        m_Entries[m_Count++] = {std::move(source), std::move(entry), NS::RetainPtr(function), ++m_Clock};
        m_SourceBytes += bytes;
    }

    void Clear()
    {
        std::lock_guard lock(m_Mutex);
        while (m_Count)
            m_Entries[--m_Count] = {};
        m_SourceBytes = 0;
    }

  private:
    struct Entry
    {
        std::string Source;
        std::string Name;
        NS::SharedPtr<MTL::Function> Function;
        uint64_t LastUse = 0;
    };

    // The caller holds m_Mutex. Compare the complete inputs, including the exact MSL bytes.
    Entry* Find(const std::string& source, const std::string& entry)
    {
        for (size_t i = 0; i < m_Count; ++i)
            if (m_Entries[i].Source == source && m_Entries[i].Name == entry)
                return &m_Entries[i];
        return nullptr;
    }

    // Bound retained string capacity separately from the number of driver objects.
    static constexpr size_t kMaxSourceBytes = 1u << 20;
    std::mutex m_Mutex;
    std::array<Entry, 64> m_Entries;
    size_t m_Count = 0;
    size_t m_SourceBytes = 0;
    uint64_t m_Clock = 0;
};

} // namespace GameEngine::Rendering
