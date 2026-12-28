#pragma once

#include "UI/UIElement.h"

#include <functional>
#include <string>
#include <vector>

namespace GameEngine
{

class Checkbox;

/// Asks which groups of an exported settings file to import. All groups start checked.
/// Takes the focus when it gets into a window.
class SettingsImportModal final : public UIElement
{
public:
    /// Import removes the dialog and gives `onImport` one value for each of `groupLabels`. Cancel and Escape remove it
    /// without a call.
    SettingsImportModal(const std::vector<std::string>& groupLabels,
                        std::function<void(const std::vector<bool>&)> onImport);

private:
    void OnOwnerManagerChanged(UIManager* owner) override;
    void AddGroupRow(const std::string& label);
    void Import();
    void Close();

    std::function<void(const std::vector<bool>&)> m_OnImport;
    // One for each label. Null for a row without a layout.
    std::vector<const Checkbox*> m_Groups;
    bool m_IsClosed = false;
};

} // namespace GameEngine
