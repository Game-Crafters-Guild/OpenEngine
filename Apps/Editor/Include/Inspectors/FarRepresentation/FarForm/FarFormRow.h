#pragma once

#include "UI/UIElement.h"

#include <functional>
#include <string>

namespace GameEngine::Editor
{

/// One far form in the model inspector's list, a row like the LOD rows beside it: its materials on the first
/// line with its state as the state pill at their right, a detail (placements and size) under them, and the size on
/// screen below which it is used on a line of its own. A click selects it. Its parts come from FarFormRow.uxml in the
/// constructor.
class FarFormRow final : public UIElement
{
  public:
    /// The text of one row. `Tooltip` names each material by its submesh. `Switch` is empty when the row states no
    /// size, and then its line is hidden. `StateVariant` is the pill's variant class (`.inspector-state-pill`).
    struct Content
    {
        std::string Materials;
        std::string Tooltip;
        std::string Detail;
        std::string Switch;
        std::string State;
        std::string StateVariant;
    };

    FarFormRow(const Content& content, bool selected, std::function<void()> onSelect);
};

} // namespace GameEngine::Editor
