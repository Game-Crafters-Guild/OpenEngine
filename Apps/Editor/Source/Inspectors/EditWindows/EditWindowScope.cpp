#include "Inspectors/EditWindows/EditWindowScope.h"

#include <utility>

namespace GameEngine
{
namespace Editor
{

EditWindowScope::EditWindowScope(std::function<bool()> isTargetThere)
    : m_Generation(std::make_shared<Generation>(std::move(isTargetThere)))
{
}

EditWindowScope::~EditWindowScope()
{
    CloseAll();
}

void EditWindowScope::CloseAll()
{
    m_Generation = std::make_shared<Generation>(*m_Generation);
    RunCloseActions();
}

std::function<bool()> EditWindowScope::OpenCheck() const
{
    return [generation = std::weak_ptr<Generation>(m_Generation)]
    {
        const std::shared_ptr<Generation> open = generation.lock();
        return open && (!open->IsTargetThere || open->IsTargetThere());
    };
}

ColorPickerCallbacks EditWindowScope::Bind(ColorPickerCallbacks callbacks) const
{
    const std::function<bool()> isOpen = OpenCheck();
    ColorPickerCallbacks bound;
    if (callbacks.onApply)
    {
        bound.onApply = [isOpen, fn = std::move(callbacks.onApply)](uint32_t argb, float intensity)
        {
            if (isOpen())
                fn(argb, intensity);
        };
    }
    if (callbacks.onCancel)
    {
        bound.onCancel = [isOpen, fn = std::move(callbacks.onCancel)]()
        {
            if (isOpen())
                fn();
        };
    }
    if (callbacks.onValueChanging)
    {
        bound.onValueChanging = [isOpen, fn = std::move(callbacks.onValueChanging)](uint32_t argb, float intensity)
        {
            if (isOpen())
                fn(argb, intensity);
        };
    }
    return bound;
}

void EditWindowScope::AddCloseAction(std::function<void()> close)
{
    m_CloseActions.push_back(std::move(close));
}

void EditWindowScope::RunCloseActions()
{
    // Taken out first, so a close action that re-enters this scope sees an empty list.
    std::vector<std::function<void()>> closeActions = std::exchange(m_CloseActions, {});
    for (const std::function<void()>& close : closeActions)
        close();
}

} // namespace Editor
} // namespace GameEngine
