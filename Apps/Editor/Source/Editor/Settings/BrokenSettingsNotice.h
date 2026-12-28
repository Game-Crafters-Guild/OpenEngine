#pragma once

#include "EditorChangeNotifications.h"
#include "UnsavedDocuments/UnsavedDocumentOwner.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

/// Tells the user which settings file is broken and what to do about it, reads the file again once a second, and asks
/// before a quit loses a change that waits for the repair. The editor has one. Main thread only.
class BrokenSettingsNotice final : public UnsavedDocumentOwner
{
  public:
    explicit BrokenSettingsNotice(EditorChangeNotifications& notifications);
    ~BrokenSettingsNotice() override;

    /// Once in each frame.
    void Update(std::chrono::steady_clock::time_point now);

    std::vector<std::string> UnsavedDocumentNames() const override;
    void SaveUnsavedDocuments(UIElement* questionRoot, DocumentsSaved onDone) override;
    void DiscardUnsavedDocuments() override;

  private:
    void ShowNext();
    // A person asks for another try to save the changes that wait.
    void SaveAgain();

    EditorChangeNotifications& m_Notifications;
    EditorChangeNotifications::SubscriptionToken m_ProjectSwitched;
    std::chrono::steady_clock::time_point m_NextLook{};
    std::filesystem::path m_ShownFile;
    std::string m_ShownTitle;
    std::string m_ShownText;
    // The person clicked a button that did not help: the same text shows again, also in the dialog.
    bool m_ShowsAgain = false;
};

} // namespace GameEngine::Editor
