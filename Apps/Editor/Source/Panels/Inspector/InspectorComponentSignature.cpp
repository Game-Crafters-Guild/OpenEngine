#include "Panels/Inspector/InspectorComponentSignature.h"

#include <algorithm>

namespace GameEngine::Editor
{
bool InspectorComponentSignature::Update(std::span<const ECS::ComponentTypeId> components, HideFn hide)
{
    m_Current.clear();
    for (const ECS::ComponentTypeId typeId : components)
    {
        if (!hide(typeId))
            m_Current.push_back(typeId);
    }
    std::sort(m_Current.begin(), m_Current.end());
    if (m_Current == m_Last)
        return false;
    m_Last = m_Current;
    return true;
}
} // namespace GameEngine::Editor
