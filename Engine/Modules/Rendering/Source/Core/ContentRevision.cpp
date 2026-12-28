#include "Rendering/Core/ContentRevision.h"

#include <atomic>

namespace GameEngine
{
namespace Rendering
{
namespace
{
// One counter for every owner, so two owners never mint the same value.
std::atomic<uint64_t> s_LastRevision{0};
} // namespace

uint64_t ContentRevision::Get() const
{
    if (m_Value == 0u)
        m_Value = s_LastRevision.fetch_add(1, std::memory_order_relaxed) + 1;
    return m_Value;
}

} // namespace Rendering
} // namespace GameEngine
