#include "InstanceRowOverrides.h"

#include <algorithm>
#include <atomic>

namespace GameEngine::Engine::Renderer
{

namespace
{

std::atomic<uint64> s_LastVersion{0};

bool EntityBefore(const InstanceRowOverride& rowOverride, ECS::EntityHandle entity)
{
    return rowOverride.Entity < entity;
}

bool ByEntity(const InstanceRowOverride& first, const InstanceRowOverride& second)
{
    return first.Entity < second.Entity;
}

} // namespace

const InstanceRowOverride* InstanceRowOverrides::Find(ECS::EntityHandle entity) const
{
    const auto it = std::lower_bound(m_Overrides.begin(), m_Overrides.end(), entity, EntityBefore);
    return it != m_Overrides.end() && it->Entity == entity ? &*it : nullptr;
}

void InstanceRowOverrides::Assign(Vector<InstanceRowOverride> overrides)
{
    std::sort(overrides.begin(), overrides.end(), ByEntity);
    if (overrides == m_Overrides)
        return;
    m_Overrides = std::move(overrides);
    m_Version = s_LastVersion.fetch_add(1, std::memory_order_relaxed) + 1;
}

} // namespace GameEngine::Engine::Renderer
