#include "ECSModules/Rendering/Systems/UndrawnRenderables.h"

#include <algorithm>
#include <cassert>

namespace GameEngine::Engine::Renderer
{
void UndrawnRenderables::Clear()
{
    m_Entries.clear();
    m_Counts.fill(0u);
    m_Rowless = 0;
}

void UndrawnRenderables::Add(std::span<const Entry> entries)
{
    if (entries.empty())
        return;
    for (const Entry& entry : entries)
    {
        assert(entry.State != RenderableState::Drawn && "a drawn renderer is counted by its row");
        ++m_Counts[static_cast<std::size_t>(entry.State)];
        m_Rowless += entry.OwnsRow() ? 0u : 1u;
    }
    m_Entries.insert(m_Entries.end(), entries.begin(), entries.end());
    std::ranges::sort(m_Entries, {}, &Entry::Entity);
    assert(std::ranges::adjacent_find(m_Entries, {}, &Entry::Entity) == m_Entries.end() &&
           "a renderer has one state");
}

uint64 UndrawnRenderables::Remove(std::span<const ECS::EntityHandle> entities)
{
    if (entities.empty() || m_Entries.empty())
        return 0;
    return RemoveIf([entities](const Entry& entry)
                    { return std::binary_search(entities.begin(), entities.end(), entry.Entity); });
}

uint64 UndrawnRenderables::RemoveIf(FunctionRef<bool(const Entry&)> isGone)
{
    uint64 digest = 0;
    std::erase_if(m_Entries, [&](const Entry& entry)
                  {
                      if (!isGone(entry))
                          return false;
                      --m_Counts[static_cast<std::size_t>(entry.State)];
                      if (!entry.OwnsRow())
                      {
                          --m_Rowless;
                          digest += entry.DigestTerm;
                      }
                      return true;
                  });
    return digest;
}

uint32 UndrawnRenderables::PendingCount() const
{
    uint32 pending = 0;
    for (std::size_t state = 0; state < m_Counts.size(); ++state)
        pending += IsPending(static_cast<RenderableState>(state)) ? m_Counts[state] : 0u;
    return pending;
}

bool UndrawnRenderables::OwnsRow(ECS::EntityHandle entity) const
{
    const auto entry = std::ranges::lower_bound(m_Entries, entity, {}, &Entry::Entity);
    return entry != m_Entries.end() && entry->Entity == entity && entry->OwnsRow();
}

} // namespace GameEngine::Engine::Renderer
