#pragma once

#include <atomic>
#include <cstdint>

namespace GameEngine
{
namespace Rendering
{

// Movable atomic boolean for acceleration-structure slots stored in resizable
// containers while parallel pass recording updates per-slot build state.
struct MovableAtomicBool
{
    std::atomic<uint8_t> Value{0u};

    MovableAtomicBool() noexcept = default;
    MovableAtomicBool(const MovableAtomicBool& other) noexcept
        : Value(other.Value.load(std::memory_order_relaxed))
    {
    }
    MovableAtomicBool& operator=(const MovableAtomicBool& other) noexcept
    {
        Value.store(other.Value.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
    MovableAtomicBool(MovableAtomicBool&& other) noexcept
        : Value(other.Value.load(std::memory_order_relaxed))
    {
    }
    MovableAtomicBool& operator=(MovableAtomicBool&& other) noexcept
    {
        Value.store(other.Value.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }

    bool Load(std::memory_order order = std::memory_order_acquire) const noexcept
    {
        return Value.load(order) != 0u;
    }
    void Store(bool flag, std::memory_order order = std::memory_order_release) noexcept
    {
        Value.store(flag ? 1u : 0u, order);
    }
};

}  // namespace Rendering
}  // namespace GameEngine
