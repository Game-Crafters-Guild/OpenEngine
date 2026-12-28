#pragma once

#include "UI/Controls/Button.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{
namespace Editor
{
class EditWindowScope;
}
class SearchDialog;
struct ISearchProvider;
struct SearchDialogFilterOption;
struct SearchResultItem;

namespace EditorUI
{

/// A wide inspector button, centered in its column, that opens a SearchDialog picker under itself
/// (Add Effect, Add Post FX, Add Rule). A button opens one picker at a time. The look comes from
/// UI/controls/InspectorPickerButton/InspectorPickerButton.css.
class InspectorPickerButton final : public Button
{
  public:
    /// Makes the picker's rows when the button is pressed. A null provider keeps the picker shut.
    using ProviderFactory = std::function<std::shared_ptr<ISearchProvider>()>;
    /// Runs after a pick closes the picker, on the next UI drain. `root` is the window root the
    /// picker opened on: a question that follows the pick goes there.
    using PickFn = std::function<void(const SearchResultItem& item, UIElement& root)>;

    InspectorPickerButton(const std::string& text, const std::string& tooltip, ProviderFactory makeProvider,
                          PickFn onPick);

    /// The picker's width in logical pixels. The picker is centered under the button.
    void SetPopupWidth(float widthPx);

    /// The scope that closes the picker (InspectorContext::EditWindows). The button asks for it when it
    /// opens the picker, and a null scope keeps the picker shut.
    void SetEditWindows(std::function<Editor::EditWindowScope*()> editWindows);

    /// The filter choices beside the picker's search field.
    void SetFilterOptions(std::vector<SearchDialogFilterOption> options);

  private:
    struct Picker;

    void OpenPicker();
    static void ClosePicker(Picker& picker, UIElement& root, SearchDialog* dialog);

    std::shared_ptr<Picker> m_Picker;
};

} // namespace EditorUI
} // namespace GameEngine
