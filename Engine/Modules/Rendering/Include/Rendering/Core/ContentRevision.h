#pragma once

#include <cstdint>
#include <utility>

namespace GameEngine
{
namespace Rendering
{

/// A number that names the content of its owner. The owner calls Invalidate on each content change, and a consumer
/// that keeps a result derived from the content compares one number instead of the content.
class ContentRevision
{
  public:
    ContentRevision() = default;
    ContentRevision(const ContentRevision&) = default;
    ContentRevision& operator=(const ContentRevision&) = default;
    /// A move takes the content from the source, so the source reads as changed.
    ContentRevision(ContentRevision&& other) noexcept : m_Value(std::exchange(other.m_Value, 0u)) {}
    ContentRevision& operator=(ContentRevision&& other) noexcept
    {
        m_Value = std::exchange(other.m_Value, 0u);
        return *this;
    }

    void Invalidate() { m_Value = 0u; }

    /// Names the content as it is now. A call after a change gives a new value, and a call without one gives the
    /// same value. Only a copy with the same content shares a value. Never 0.
    uint64_t Get() const;

  private:
    mutable uint64_t m_Value = 0u; // 0: changed since the last Get call
};

} // namespace Rendering
} // namespace GameEngine
