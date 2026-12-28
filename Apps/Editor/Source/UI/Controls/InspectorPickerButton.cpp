#include "UI/Controls/InspectorPickerButton.h"

#include "Inspectors/EditWindows/EditWindowScope.h"
#include "UI/Controls/SearchDialog.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <utility>

namespace GameEngine::EditorUI
{
namespace
{

constexpr const char* kStyleAssetPath = "UI/controls/InspectorPickerButton/InspectorPickerButton.css";

// The width SearchDialog takes when no caller sets one.
constexpr float kDefaultPopupWidthPx = 360.0f;

} // namespace

// What the open picker's callbacks share. They hold it instead of the button: an Inspector rebuild
// removes the button while its picker stays open on the window root.
struct InspectorPickerButton::Picker
{
    ProviderFactory MakeProvider;
    PickFn OnPick;
    float PopupWidthPx = kDefaultPopupWidthPx;
    std::vector<SearchDialogFilterOption> FilterOptions;
    std::function<Editor::EditWindowScope*()> EditWindows;
    bool Open = false;
};

InspectorPickerButton::InspectorPickerButton(const std::string& text, const std::string& tooltip,
                                             ProviderFactory makeProvider, PickFn onPick)
    : m_Picker(std::make_shared<Picker>())
{
    AddClass("inspector-picker-button");
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    SetText(text);
    SetTooltip(tooltip);
    m_Picker->MakeProvider = std::move(makeProvider);
    m_Picker->OnPick = std::move(onPick);
    RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { OpenPicker(); });
}

void InspectorPickerButton::SetPopupWidth(float widthPx)
{
    m_Picker->PopupWidthPx = widthPx;
}

void InspectorPickerButton::SetFilterOptions(std::vector<SearchDialogFilterOption> options)
{
    m_Picker->FilterOptions = std::move(options);
}

void InspectorPickerButton::SetEditWindows(std::function<Editor::EditWindowScope*()> editWindows)
{
    m_Picker->EditWindows = std::move(editWindows);
}

void InspectorPickerButton::ClosePicker(Picker& picker, UIElement& root, SearchDialog* dialog)
{
    picker.Open = false;
    root.RemoveChild(dialog);
}

void InspectorPickerButton::OpenPicker()
{
    UIManager* manager = GetOwnerManager();
    UIElement* root = manager ? manager->GetRootElement() : nullptr;
    if (m_Picker->Open || !root || !m_Picker->MakeProvider)
        return;
    Editor::EditWindowScope* scope = m_Picker->EditWindows ? m_Picker->EditWindows() : nullptr;
    if (m_Picker->EditWindows && !scope)
        return;
    std::shared_ptr<ISearchProvider> provider = m_Picker->MakeProvider();
    if (!provider)
        return;
    m_Picker->Open = true;

    auto dialog = std::make_unique<SearchDialog>();
    SearchDialog* dialogPtr = dialog.get();
    dialog->SetProvider(provider.get());
    dialog->SetFixedHeight(true);
    dialog->SetPanelWidth(m_Picker->PopupWidthPx);
    if (!m_Picker->FilterOptions.empty())
        dialog->SetFilterOptions(m_Picker->FilterOptions);

    // The dialog keeps a raw provider pointer: each callback holds the provider until the dialog goes.
    const std::function<bool()> mayPick = scope ? scope->OpenCheck() : [] { return true; };
    dialog->SetOnResult([picker = m_Picker, provider, dialogPtr, root, mayPick](const SearchResultItem& item) {
        root->PostSafeAction([picker, dialogPtr, root, mayPick, picked = item] {
            // The scope can have closed the picker since the pick.
            if (!picker->Open)
                return;
            ClosePicker(*picker, *root, dialogPtr);
            if (picker->OnPick && mayPick())
                picker->OnPick(picked, *root);
        });
    });
    if (scope)
        scope->AddCloseAction([picker = m_Picker, root, dialog = UIElement::MakeWeakRef(dialogPtr)] {
            if (SearchDialog* open = dialog.Get())
                ClosePicker(*picker, *root, open);
        });
    dialog->SetOnCancel(
        [picker = m_Picker, provider, dialogPtr, root] { ClosePicker(*picker, *root, dialogPtr); });

    const float anchorX = GetLayoutX() + GetLayoutWidth() * 0.5f - m_Picker->PopupWidthPx * 0.5f;
    const float anchorY = GetLayoutY() + GetLayoutHeight();
    root->AddChild(std::move(dialog));
    dialogPtr->SetAnchorPosition(anchorX, anchorY, SearchDialogHorizontalAnchor::LeadingLeft, GetLayoutHeight());
    dialogPtr->Show();
}

} // namespace GameEngine::EditorUI
