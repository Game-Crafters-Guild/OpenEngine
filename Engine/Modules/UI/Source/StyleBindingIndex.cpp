#include "UI/Internal/StyleBindingIndex.h"

#include <algorithm>
#include <utility>

namespace GameEngine::UI
{

bool StyleBindingIndex::Add(UIElement* element, const GUID& style, std::vector<StylesheetHandle> cascade)
{
    const uint64 id = IdOf(element);
    Target& target = m_Targets[id];
    CountReads(target.Bindings.size());
    if (std::ranges::find(target.Bindings, style, &Binding::Style) != target.Bindings.end())
        return false;
    if (target.Bindings.empty())
        target.Element = UIElement::MakeWeakRef(element);
    m_TargetsOfStyle[style].push_back(id);
    target.Bindings.push_back({style, std::move(cascade)});
    return true;
}

void StyleBindingIndex::Remove(const UIElement* element, const GUID& style)
{
    const auto target = m_Targets.find(IdOf(element));
    if (target == m_Targets.end())
        return;
    CountReads(target->second.Bindings.size());
    if (std::erase_if(target->second.Bindings, [&](const Binding& binding) { return binding.Style == style; }) == 0)
        return;
    const auto users = m_TargetsOfStyle.find(style);
    std::erase(users->second, target->first);
    if (users->second.empty())
        m_TargetsOfStyle.erase(users);
    if (target->second.Bindings.empty())
        m_Targets.erase(target);
}

void StyleBindingIndex::RemoveDestroyed()
{
    const size_t destroyed = std::erase_if(m_Targets,
                                           [this](const auto& entry)
                                           {
                                               CountReads(entry.second.Bindings.size());
                                               return entry.first != kWholeTree && !entry.second.Element.Get();
                                           });
    if (destroyed == 0)
        return;
    for (auto& [style, targets] : m_TargetsOfStyle)
        std::erase_if(targets, [this](uint64 id) { return !m_Targets.contains(id); });
    std::erase_if(m_TargetsOfStyle, [](const auto& entry) { return entry.second.empty(); });
}

StyleBindingIndex::Target* StyleBindingIndex::Find(uint64 targetId)
{
    const auto target = m_Targets.find(targetId);
    if (target == m_Targets.end())
        return nullptr;
    CountReads(target->second.Bindings.size());
    return &target->second;
}

std::span<const uint64> StyleBindingIndex::TargetsOf(const GUID& style) const
{
    const auto users = m_TargetsOfStyle.find(style);
    return users == m_TargetsOfStyle.end() ? std::span<const uint64>() : std::span<const uint64>(users->second);
}

} // namespace GameEngine::UI
