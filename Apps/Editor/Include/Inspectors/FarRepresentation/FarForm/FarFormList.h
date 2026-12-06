#pragma once

#include "Inspectors/FarRepresentation/FarForm/FarFormRow.h"
#include "UI/Controls/InspectorNotice.h"
#include "UI/UIElement.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace GameEngine::Editor
{

class FarFormStatusView;

/// The impostors of one model: the count and the limit, a line for each reason that stops placements from making
/// one, with a button that selects one, one row per impostor, and the view of the selected one. With no row, the
/// count's line says why. Its parts come from FarFormList.uxml in the constructor.
class FarFormList final : public UIElement
{
  public:
    /// A notice under the count and the button that answers it; an empty Action shows no button.
    struct Notice
    {
        std::string Text;
        std::string Action;
        std::string ActionTooltip;
        EditorUI::InspectorNotice::Kind Kind = EditorUI::InspectorNotice::Kind::Warning;
    };

    struct Content
    {
        /// The count line; with no row, the line that says why the list is empty.
        std::string Count;
        std::string CountTooltip;
        Vector<Notice> Notices;
        Vector<FarFormRow::Content> Rows;
        std::size_t Selected = 0;
    };

    /// A click on row i calls `onSelect(i)`; the button of notice i calls `onNotice(i)`. `view` shows the
    /// selected far form; null with no row.
    FarFormList(const Content& content, std::function<void(std::size_t)> onSelect,
                std::function<void(std::size_t)> onNotice, std::unique_ptr<FarFormStatusView> view);
};

} // namespace GameEngine::Editor
