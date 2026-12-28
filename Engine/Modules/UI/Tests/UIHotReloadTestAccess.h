#pragma once

#include "UI/UIHotReload.h"
#include "UI/UIManager.h"

#include <cstddef>

namespace GameEngine
{

// What a UIManager's hot reload holds.
struct UIHotReloadTestAccess
{
    static size_t LayoutBindingCount(const UIManager& ui)
    {
        return ui.m_HotReload ? ui.m_HotReload->m_LayoutBindings.size() : 0u;
    }

    static size_t StyleBindingCount(const UIManager& ui)
    {
        if (!ui.m_HotReload)
            return 0u;
        size_t total = 0u;
        for (const auto& [id, target] : ui.m_HotReload->m_StyleBindings.m_Targets)
            total += target.Bindings.size();
        return total;
    }

    static void ApplyStyleReload(UIHotReload& hotReload, const GUID& style) { hotReload.ApplyStyleReload(style); }

    // The entries of the other side: how many targets the styles name together.
    static size_t StyleUserCount(const UIManager& ui)
    {
        if (!ui.m_HotReload)
            return 0u;
        size_t total = 0u;
        for (const auto& [style, targets] : ui.m_HotReload->m_StyleBindings.m_TargetsOfStyle)
            total += targets.size();
        return total;
    }

#if GE_DEBUG_INSTRUMENTATION
    static uint64 ReadStyleBindings(const UIManager& ui)
    {
        return ui.m_HotReload ? ui.m_HotReload->m_StyleBindings.DebugReadBindings() : 0u;
    }
#endif

    static size_t AppliedRootClassCount(const UIManager& ui)
    {
        if (!ui.m_HotReload)
            return 0u;
        size_t total = 0u;
        for (const auto& binding : ui.m_HotReload->m_LayoutBindings)
            total += binding.appliedRootClasses.size();
        return total;
    }
};

} // namespace GameEngine
