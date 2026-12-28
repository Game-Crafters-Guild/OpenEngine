#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace GameEngine
{
class UIElement;
} // namespace GameEngine

namespace GameEngine::Editor
{
/// Keeps the keyboard focus of an inspector over a rebuild of its rows. Construct it before the rebuild. Its destructor
/// gives the focus to the control in the same place: the same section and foldout, the row with the same label, the
/// same part of the row. Use it only when the inspector shows the same target again. The next key must not act on
/// another entry of a list, so a place that is not certain gets no focus: a row without a label, or two rows with one
/// label. It also does nothing when the place is gone or the focus went elsewhere during the rebuild.
class InspectorFocusKeeper
{
  public:
    /// `inspector` holds the rows and must stay alive over the rebuild.
    explicit InspectorFocusKeeper(UIElement& inspector);
    ~InspectorFocusKeeper();
    InspectorFocusKeeper(const InspectorFocusKeeper&) = delete;
    InspectorFocusKeeper& operator=(const InspectorFocusKeeper&) = delete;

  private:
    // An element among the children of its parent: the `Index`-th one with the name `Name`. Only inside a row can there
    // be more than one.
    struct Step
    {
        std::string Name;
        std::size_t Index = 0;
    };

    UIElement* FindPlace() const;

    UIElement& m_Inspector;
    // From a child of the inspector down to the focused element. Empty when the focus was not in the inspector.
    std::vector<Step> m_Place;
};
} // namespace GameEngine::Editor
