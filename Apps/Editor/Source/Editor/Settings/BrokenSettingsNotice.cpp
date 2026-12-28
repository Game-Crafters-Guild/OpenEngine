#include "Editor/Settings/BrokenSettingsNotice.h"

#include "Editor/Settings/SettingsFiles.h"
#include "Platform/Shell.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <format>
#include <functional>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
constexpr std::chrono::seconds kTimeBetweenLooks{1};
constexpr SceneViewStandingNoticeKind kKind = SceneViewStandingNoticeKind::BrokenSettings;

// False when there is nothing to show.
bool ShowNotSaved(const std::vector<std::string>& texts)
{
    std::string notSaved;
    for (const std::string& text : texts)
        notSaved += (notSaved.empty() ? "" : " ") + text;
    if (notSaved.empty())
        return false;
    ShowSceneViewNoticeOrDialog("A change of a setting is not saved", std::move(notSaved));
    return true;
}

void StartWithDefaults(const std::filesystem::path& file)
{
    std::filesystem::path oldFile;
    std::string text;
    if (!SettingsFiles::StartWithDefaults(file, oldFile, text))
        ShowSceneViewNotice(std::move(text));
    else if (!oldFile.empty())
        ShowSceneViewNotice(std::format("{} is new, with the default settings. The old file is now {}.",
                                        PathToUtf8(file.filename()), PathToUtf8(oldFile.filename())));
    else
        ShowNotSaved({text});
}

SceneViewNoticeAction RepairAction(const SettingsFiles::BrokenFile& broken, std::function<void()> saveAgain)
{
    if (broken.Why == SettingsFiles::Fault::Unwritable)
        return {.Label = "Try Again",
                .Tooltip = PathToUtf8(broken.File),
                .OnAction = std::move(saveAgain),
                .DismissLabel = "Later"};
    return {.Label = "Open the File",
            .Tooltip = PathToUtf8(broken.File),
            .OnAction = [file = broken.File]
            { Platform::OpenPath(file); },
            .DismissLabel = "Later"};
}

// What the notice offers besides a repair, for a file whose text is broken.
SceneViewNoticeAction DefaultsAction(const SettingsFiles::BrokenFile& broken)
{
    if (broken.Why == SettingsFiles::Fault::Unreadable || broken.Why == SettingsFiles::Fault::Unwritable)
        return {};
    return {.Label = "Start with Default Settings",
            .Tooltip = std::format("Keeps the old file under a new name beside it, and makes a new {}.",
                                   PathToUtf8(broken.File.filename())),
            .OnAction = [file = broken.File]
            { StartWithDefaults(file); }};
}
} // namespace

BrokenSettingsNotice::BrokenSettingsNotice(EditorChangeNotifications& notifications)
    : m_Notifications(notifications),
      m_ProjectSwitched(notifications.SubscribeProjectSwitched([]
                                                               { SettingsFiles::ForgetUnchanged(); }))
{
}

BrokenSettingsNotice::~BrokenSettingsNotice()
{
    m_Notifications.Unsubscribe(m_ProjectSwitched);
}

void BrokenSettingsNotice::Update(std::chrono::steady_clock::time_point now)
{
    if (now < m_NextLook)
        return;
    m_NextLook = now + kTimeBetweenLooks;
    ShowNotSaved(SettingsFiles::TryAgain());
    ShowNext();
}

void BrokenSettingsNotice::SaveAgain()
{
    const bool isAnswered = ShowNotSaved(SettingsFiles::TryAgainNow());
    const std::vector<SettingsFiles::BrokenFile> allBroken = SettingsFiles::ListBroken();
    const auto refused =
        std::ranges::find(allBroken, SettingsFiles::Fault::Unwritable, &SettingsFiles::BrokenFile::Why);
    if (refused == allBroken.end())
        return;
    if (!isAnswered)
        ShowSceneViewNotice(
            std::format("The changes are still not saved in {}.", PathToUtf8(refused->File.filename())));
    m_ShowsAgain = true;
    m_NextLook = {};
}

void BrokenSettingsNotice::ShowNext()
{
    const bool showsAgain = std::exchange(m_ShowsAgain, false);
    const std::vector<SettingsFiles::BrokenFile> allBroken = SettingsFiles::ListBroken();
    std::string text = allBroken.empty() ? std::string() : SettingsFiles::Describe(allBroken.front());
    if (text == m_ShownText && !showsAgain)
        return;
    m_ShownText = std::move(text);
    if (allBroken.empty())
    {
        m_ShownFile.clear();
        m_ShownTitle.clear();
        ClearSceneViewStandingNotice(kKind);
        return;
    }
    const SettingsFiles::BrokenFile& broken = allBroken.front();
    const std::string title = broken.Why == SettingsFiles::Fault::Unwritable
                                  ? "The editor cannot save a settings file"
                                  : "The editor cannot read a settings file";
    // A new text about the same trouble opens no dialog.
    const bool isNew = showsAgain || m_ShownFile != broken.File || m_ShownTitle != title;
    m_ShownFile = broken.File;
    m_ShownTitle = title;
    ShowSceneViewStandingNotice(kKind, m_ShownText, RepairAction(broken, [this] { SaveAgain(); }),
                                DefaultsAction(broken), isNew ? title : "");
}

std::vector<std::string> BrokenSettingsNotice::UnsavedDocumentNames() const
{
    std::vector<std::string> names;
    for (const SettingsFiles::BrokenFile& broken : SettingsFiles::ListBroken())
        if (broken.HasChanges)
            names.push_back(PathToUtf8(broken.File.filename()));
    return names;
}

void BrokenSettingsNotice::SaveUnsavedDocuments(UIElement* questionRoot, DocumentsSaved onDone)
{
    std::vector<std::string> notInTheirFiles = SettingsFiles::TryAgainNow();
    for (const SettingsFiles::BrokenFile& broken : SettingsFiles::ListBroken())
    {
        if (!broken.HasChanges)
            continue;
        std::filesystem::path newFile;
        std::string error;
        if (questionRoot)
            notInTheirFiles.push_back(SettingsFiles::Describe(broken));
        else if (!SettingsFiles::WriteChangesApart(broken.File, newFile, error))
            notInTheirFiles.push_back(std::format("The changes of the settings in '{}' are not saved. {}",
                                                  PathToUtf8(broken.File), error));
        else if (broken.Why == SettingsFiles::Fault::Unwritable)
            notInTheirFiles.push_back(std::format("The editor cannot write '{0}', so the changes of its settings are "
                                                  "in the new file '{1}'. Make the first file writable, then copy "
                                                  "them into it.",
                                                  PathToUtf8(broken.File), PathToUtf8(newFile)));
        else
            notInTheirFiles.push_back(std::format("The editor cannot read '{0}', so the changes of its settings are in "
                                                  "the new file '{1}'. Correct {2} first, then copy them into it.",
                                                  PathToUtf8(broken.File), PathToUtf8(newFile), broken.Place));
    }
    onDone(std::move(notInTheirFiles));
}

void BrokenSettingsNotice::DiscardUnsavedDocuments()
{
    SettingsFiles::ForgetBroken();
}

} // namespace GameEngine::Editor
