#pragma once

#include <functional>
#include <utility>
#include <vector>

namespace GameEngine
{
class UIElement;

namespace Editor
{

// The elements of the registered rows that have an IsVisible condition. Track
// sets an element's display from its condition at once; Apply sets it again,
// once each layout, while the page stays open.
class SettingsRowVisibility
{
  public:
    void Track(UIElement* element, std::function<bool()> isVisible);
    void Apply() const;
    void Clear() { m_Rows.clear(); }

  private:
    std::vector<std::pair<UIElement*, std::function<bool()>>> m_Rows;
};

} // namespace Editor
} // namespace GameEngine
