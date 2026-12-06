#pragma once

#include "Types/SerialUseCheck.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace GameEngine
{

/// A vector whose elements and fixed-size block table never move; a block stays until the vector is destroyed.
/// `At` and `Size()` need no lock beside one writer (`EmplaceBack`, `Reserve`, `GrowTo`); `Clear` runs alone.
/// A write to an element after it is added needs the caller's own lock or atomics.
template <typename T>
class GrowOnlyVector
{
  public:
    GrowOnlyVector() = default;
    GrowOnlyVector(const GrowOnlyVector&) = delete;
    GrowOnlyVector& operator=(const GrowOnlyVector&) = delete;

    ~GrowOnlyVector()
    {
        const std::size_t count = m_Size.load(std::memory_order_relaxed);
        for (std::size_t index = 0; index < count; ++index)
            std::destroy_at(Slot(index));
        for (std::size_t block = 0; block < kBlockCount && m_Blocks[block] != nullptr; ++block)
            std::allocator<T>{}.deallocate(m_Blocks[block], BlockSize(block));
    }

    /// Constructs an element from `args` at index `Size()`, then counts it. Call from one thread at a time: in Debug
    /// and DebugFast, a call that starts while another runs stops at the `SerialUseCheck` assert.
    /// If the constructor throws, nothing is counted and the next call uses the same slot.
    template <typename... Args>
    T& EmplaceBack(Args&&... args)
    {
        GE_SERIAL_USE_SCOPE(m_Writing);
        const std::size_t index = m_Size.load(std::memory_order_relaxed);
        const Location location = Locate(index);
        if (m_Blocks[location.Block] == nullptr)
            m_Blocks[location.Block] = std::allocator<T>{}.allocate(BlockSize(location.Block));
        T* element = std::construct_at(m_Blocks[location.Block] + location.Offset, std::forward<Args>(args)...);
        m_Size.store(index + 1, std::memory_order_release);
        return *element;
    }

    /// Allocates the blocks that hold the indexes below `count`, so the appends up to `count` allocate nothing.
    /// Constructs no element and leaves `Size()` as it is; a failed allocation keeps the blocks allocated before it.
    /// A `count` past the elements that all blocks hold throws `std::length_error` and allocates nothing.
    void Reserve(std::size_t count)
    {
        GE_SERIAL_USE_SCOPE(m_Writing);
        if (count > kMaxCount)
            throw std::length_error("GrowOnlyVector::Reserve: the count is larger than all blocks hold");
        if (count == 0)
            return;
        const std::size_t lastBlock = Locate(count - 1).Block;
        for (std::size_t block = 0; block <= lastBlock; ++block)
        {
            if (m_Blocks[block] == nullptr)
                m_Blocks[block] = std::allocator<T>{}.allocate(BlockSize(block));
        }
    }

    /// Appends value-initialized elements until `Size()` is `count`. A `count` at or below `Size()` changes nothing.
    /// Call from one thread at a time, as `EmplaceBack`.
    void GrowTo(std::size_t count)
    {
        Reserve(count);
        for (std::size_t index = m_Size.load(std::memory_order_relaxed); index < count; ++index)
            EmplaceBack();
    }

    /// Destroys every element and sets `Size()` to 0. The blocks stay, so index `i` takes its old address again and
    /// the appends up to the old count allocate nothing. No other call, `At` and `Size()` included, may run during it.
    void Clear()
    {
        GE_SERIAL_USE_SCOPE(m_Writing);
        const std::size_t count = m_Size.load(std::memory_order_relaxed);
        m_Size.store(0, std::memory_order_release);
        for (std::size_t index = 0; index < count; ++index)
            std::destroy_at(Slot(index));
    }

    /// The number of elements. It pairs with `EmplaceBack`, so the counted elements are fully constructed
    /// for the thread that read it.
    std::size_t Size() const { return m_Size.load(std::memory_order_acquire); }

    /// The element at `index`, or null at or past `Size()`: an acquire load, a bit scan and one more load, no lock.
    T* At(std::size_t index) { return index < Size() ? Slot(index) : nullptr; }

    /// The element at `index`, or null at or past `Size()`.
    const T* At(std::size_t index) const { return index < Size() ? Slot(index) : nullptr; }

  private:
    static constexpr std::size_t kFirstBlockShift = 4;
    // Blocks 0 to kBlockCount - 1 hold the indexes 0 to SIZE_MAX - 16.
    static constexpr std::size_t kBlockCount = std::numeric_limits<std::size_t>::digits - kFirstBlockShift;
    // The elements that blocks 0 to kBlockCount - 1 hold together.
    static constexpr std::size_t kMaxCount = ((std::size_t{1} << kBlockCount) - 1) << kFirstBlockShift;
    static_assert(kBlockCount - 1 + kFirstBlockShift < std::numeric_limits<std::size_t>::digits,
                  "the largest block's size must fit in std::size_t");

    struct Location
    {
        std::size_t Block;
        std::size_t Offset;
    };

    // Block k starts at index (2^k - 1) * 16 and holds 2^k * 16 elements.
    static Location Locate(std::size_t index)
    {
        const std::size_t block = static_cast<std::size_t>(std::bit_width((index >> kFirstBlockShift) + 1) - 1);
        return {block, index - (((std::size_t{1} << block) - 1) << kFirstBlockShift)};
    }

    static std::size_t BlockSize(std::size_t block) { return std::size_t{1} << (block + kFirstBlockShift); }

    // The slot of `index`, with no check against `Size()`.
    T* Slot(std::size_t index) const
    {
        const Location location = Locate(index);
        return m_Blocks[location.Block] + location.Offset;
    }

    std::array<T*, kBlockCount> m_Blocks{};
    std::atomic<std::size_t> m_Size{0};
#if GE_DEBUG_INSTRUMENTATION
    SerialUseCheck m_Writing{"GrowOnlyVector's writer"};
#endif
};

} // namespace GameEngine
