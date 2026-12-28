#include "Panels/SettingsDialogs/SettingsImportModal.h"

#include "Input/KeyCodes.h"
#include "UI/ControlLayoutLoader.h"
#include "UI/Controls/Checkbox.h"
#include "UI/Controls/ScrollView.h"
#include "UI/UIEvents.h"

#include <array>
#include <memory>
#include <string_view>
#include <utility>

namespace GameEngine
{

namespace
{
constexpr const char* kLayoutAssetPath = "UI/controls/SettingsDialogs/SettingsImportModal.uxml";
constexpr const char* kRowLayoutAssetPath = "UI/controls/SettingsDialogs/SettingsImportRow.uxml";
constexpr const char* kStyleAssetPath = "UI/controls/SettingsDialogs/SettingsDialog.css";
// The ids the constructor looks up. A layout that lacks one does not load.
constexpr std::array<std::string_view, 3> kRequiredIds = {
    "settings-import-groups",
    "settings-import-cancel",
    "settings-import-confirm",
};
} // namespace

SettingsImportModal::SettingsImportModal(const std::vector<std::string>& groupLabels,
                                         std::function<void(const std::vector<bool>&)> onImport)
    : m_OnImport(std::move(onImport))
{
    std::unique_ptr<UIElement> window = Editor::ControlLayoutLoader::Load(kLayoutAssetPath, kRequiredIds);
    if (!window)
        return;
    AddClass("settings-dialog");
    SetOverlayLayer(OverlayLayer::BlockingDialog);
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    // Its Escape needs the focus. It is no stop of Tab.
    SetFocusable(true);
    SetTabIndex(-1);
    AddChild(std::move(window));

    m_Groups.reserve(groupLabels.size());
    for (const std::string& label : groupLabels)
        AddGroupRow(label);
    FindById("settings-import-cancel"_sid)->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { Close(); });
    FindById("settings-import-confirm"_sid)->RegisterEventHandler(kEventButtonClick, [this](UIEvent&) { Import(); });
    RegisterEventHandler(kEventKeyDown, [this](UIEvent& e)
    {
        if (e.Key != Input::kKeyCode_Escape)
            return;
        e.Handled = true;
        Close();
    });
}

void SettingsImportModal::OnOwnerManagerChanged(UIManager* owner)
{
    if (owner)
        RequestFocus();
}

void SettingsImportModal::AddGroupRow(const std::string& label)
{
    auto* const list = dynamic_cast<ScrollView*>(FindById("settings-import-groups"_sid));
    if (!list)
        return;
    std::unique_ptr<UIElement> row = Editor::ControlLayoutLoader::Load(kRowLayoutAssetPath, {});
    auto* const group =
        row && !row->GetChildren().empty() ? dynamic_cast<Checkbox*>(row->GetChildren().front().get()) : nullptr;
    m_Groups.push_back(group);
    if (!group)
        return;
    group->SetText(label);
    list->AddContent(std::move(row));
}

void SettingsImportModal::Import()
{
    if (m_IsClosed)
        return;
    std::vector<bool> isChosen;
    isChosen.reserve(m_Groups.size());
    for (const Checkbox* const group : m_Groups)
        isChosen.push_back(group && group->IsChecked());
    Close();
    m_OnImport(isChosen);
}

void SettingsImportModal::Close()
{
    if (std::exchange(m_IsClosed, true))
        return;
    if (UIElement* const parent = GetParent())
        parent->RemoveChild(this);
}

} // namespace GameEngine
