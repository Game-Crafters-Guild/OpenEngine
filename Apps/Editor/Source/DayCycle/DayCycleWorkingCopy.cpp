#include "DayCycle/DayCycleWorkingCopy.h"

#include "Assets/AssetManager.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "UI/UIElement.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/UndoRedoService.h"
#include "UnsavedDocuments/ChangedFileQuestion.h"
#include "UnsavedDocuments/UnsavedDocumentOwner.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <optional>
#include <span>

namespace GameEngine::Editor
{
namespace
{
// All open copies. The discard closes them, as the project switch that follows it does.
struct WorkingCopies final : UnsavedDocumentOwner
{
    std::vector<std::string> UnsavedDocumentNames() const override;
    void SaveUnsavedDocuments(UIElement* questionRoot, DocumentsSaved onDone) override;
    void DiscardUnsavedDocuments() override { DayCycleWorkingCopy::CloseAll(); }
    void TakeNewTexts() override;

    std::vector<std::shared_ptr<DayCycleWorkingCopy>> Open;
    std::weak_ptr<DayCycleWorkingCopy> MostRecent;
    std::uint64_t MostRecentGeneration = 0;
};

WorkingCopies& Copies()
{
    static WorkingCopies copies;
    return copies;
}

void WorkingCopies::TakeNewTexts()
{
    for (const std::shared_ptr<DayCycleWorkingCopy>& copy : Open)
        copy->TakeNewText();
}

std::vector<std::string> WorkingCopies::UnsavedDocumentNames() const
{
    std::vector<std::string> names;
    for (const std::shared_ptr<DayCycleWorkingCopy>& copy : Open)
    {
        if (!copy->IsDirty())
            continue;
        std::string name = PathToUtf8(copy->GetPath().filename());
        if (copy->GetSaveAction() != DayCycleSaveAction::SaveInPlace)
            name += " (as a copy in the project)";
        names.push_back(std::move(name));
    }
    return names;
}

// Saves the edits of a copy that do not go into its own file as a new profile of the project. Says where they are, or why
// they are not saved.
std::string SaveAsANewProfile(DayCycleWorkingCopy& copy, const std::string& reason, bool& outSaved)
{
    std::string error;
    const std::string name = PathToUtf8(copy.GetPath().filename());
    const std::shared_ptr<DayCycleWorkingCopy> saved = copy.SaveCopy(error);
    outSaved = saved != nullptr;
    return saved ? std::format("{} Your edits are in the new profile '{}'. The scene keeps '{}'.", reason,
                               PathToUtf8(saved->GetPath()), name)
                 : std::format("Day Cycle profile '{}' was not saved. {}", name, error);
}

// Saves `copies` from `next` on. A profile that changed on disk waits for its answer in `questionRoot`; without one, its
// edits go into a new profile.
void SaveCopies(std::vector<std::shared_ptr<DayCycleWorkingCopy>> copies, std::size_t next, UIElement* questionRoot,
                std::vector<std::string> notInTheirFiles, DocumentsSaved onDone)
{
    for (; next < copies.size(); ++next)
    {
        const std::shared_ptr<DayCycleWorkingCopy> copy = copies[next];
        if (!copy->IsDirty())
            continue;
        const std::string name = PathToUtf8(copy->GetPath().filename());
        bool saved = false;
        if (copy->GetSaveAction() != DayCycleSaveAction::SaveInPlace)
        {
            std::string text = SaveAsANewProfile(
                *copy, std::format("The Day Cycle profile '{}' is a shipped one.", name), saved);
            // The question said that the save makes a copy, so its answer is not a question again.
            if (saved && questionRoot)
                Logger::Log::Info("Day Cycle: {}", text);
            else
                notInTheirFiles.push_back(std::move(text));
            continue;
        }
        std::string error;
        const DocumentSave save = copy->Save(error);
        if (save == DocumentSave::Saved)
            continue;
        if (save == DocumentSave::Failed)
        {
            notInTheirFiles.push_back(std::format("Day Cycle profile '{}' was not saved. {}", name, error));
            continue;
        }
        if (!questionRoot)
        {
            notInTheirFiles.push_back(SaveAsANewProfile(
                *copy, std::format("The Day Cycle profile '{}' changed on disk.", name), saved));
            // The edits are safe, so a file that does not parse leaves the copy as it is.
            if (saved && !copy->Reload(error))
                Logger::Log::Warning("Day Cycle: '{}' was not read again: {}", name, error);
            continue;
        }
        AskAboutChangedDayCycleProfile(
            *questionRoot, copy,
            [copies = std::move(copies), next, root = UIElement::MakeWeakRef(questionRoot),
             notInTheirFiles = std::move(notInTheirFiles), onDone = std::move(onDone)](const std::string& error) mutable
            {
                if (!error.empty())
                    notInTheirFiles.push_back(std::format("Day Cycle profile '{}' was not saved. {}",
                                                          PathToUtf8(copies[next]->GetPath().filename()), error));
                SaveCopies(copies, error.empty() ? next : next + 1, root.Get(), notInTheirFiles, onDone);
            });
        return;
    }
    onDone(std::move(notInTheirFiles));
}

void WorkingCopies::SaveUnsavedDocuments(UIElement* questionRoot, DocumentsSaved onDone)
{
    // A save as a copy opens the copy, so the saves run over the list as it was.
    SaveCopies(Open, 0, questionRoot, {}, std::move(onDone));
}

// One committed edit of a working copy: the profile before and after it. The step is passed over when the copy is closed.
// It is refused when the copy read another profile from its file since (HistoryReplayScope::Ask).
class DayCycleProfileEditCommand final : public IEditorCommand
{
  public:
    DayCycleProfileEditCommand(std::weak_ptr<DayCycleWorkingCopy> copy, std::string label, DayCycleProfileData before,
                               DayCycleProfileData after)
        : m_Copy(std::move(copy)), m_Label(std::move(label)), m_Before(std::move(before)), m_After(std::move(after))
    {
    }

    const char* GetName() const override { return m_Label.c_str(); }
    const char* GetTypeName() const override { return "DayCycleProfileEditCommand"; }
    void Do() override
    {
        if (const std::shared_ptr<DayCycleWorkingCopy> copy = m_Copy.lock())
            copy->Restore(m_After);
    }
    void Undo() override { TryUndo(); }
    void Redo() override { TryRedo(); }
    ReplayResult TryUndo() override { return Replay(m_After, m_Before); }
    ReplayResult TryRedo() override { return Replay(m_Before, m_After); }

  private:
    // `expected` takes the profile that the replay replaces, so that the way back brings it back.
    ReplayResult Replay(DayCycleProfileData& expected, const DayCycleProfileData& shown) const
    {
        const std::shared_ptr<DayCycleWorkingCopy> copy = m_Copy.lock();
        if (!copy)
            return ReplayResult::PassedOver;
        const DayCycleProfileData& current = copy->GetCommittedData();
        const std::string currentText = WriteDayCycleProfile(current);
        const std::string expectedText = WriteDayCycleProfile(expected);
        const std::string shownText = WriteDayCycleProfile(shown);
        const TextReplayAnswer answer = HistoryReplayScope::Ask({.Step = this,
                                                                 .File = copy->GetPath(),
                                                                 .Current = currentText,
                                                                 .Expected = expectedText,
                                                                 .Shown = shownText});
        if (answer == TextReplayAnswer::Refuse)
            return ReplayResult::Refused;
        if (answer == TextReplayAnswer::Write)
        {
            expected = current;
            copy->Restore(shown);
        }
        return ReplayResult::Written;
    }

    std::weak_ptr<DayCycleWorkingCopy> m_Copy;
    std::string m_Label;
    DayCycleProfileData m_Before;
    DayCycleProfileData m_After;
};
} // namespace

void AskAboutChangedDayCycleProfile(UIElement& anchor, const std::shared_ptr<DayCycleWorkingCopy>& profile,
                                    std::function<void(const std::string& error)> onAnswer)
{
    AskAboutChangedFile(anchor, "Day Cycle Profile", profile->GetPath(),
                        {.Replace =
                             [profile, onAnswer]
                         {
                             profile->AcceptDiskChange();
                             onAnswer({});
                         },
                         .Reload =
                             [profile, onAnswer]
                         {
                             std::string error;
                             profile->Reload(error);
                             onAnswer(error);
                         },
                         .Cancel = {}});
}

std::shared_ptr<DayCycleWorkingCopy> DayCycleWorkingCopy::Open(AssetManager& assets,
                                                               const std::filesystem::path& profilePath,
                                                               std::string& outError)
{
    // Not by GUID: after a rename the copy keeps its file, and a new file at the old path gets the GUID. A copy whose file
    // a delete took keeps its edits, and another file at that path gets a copy of its own.
    WorkingCopies& copies = Copies();
    for (const std::shared_ptr<DayCycleWorkingCopy>& copy : copies.Open)
    {
        if (copy->m_File.IsFor(profilePath))
        {
            Show(copy);
            return copy;
        }
    }
    auto copy = std::make_shared<DayCycleWorkingCopy>(assets, profilePath);
    if (!copy->Reload(outError))
        return nullptr;
    copies.Open.push_back(copy);
    Show(copy);
    return copy;
}

std::shared_ptr<DayCycleWorkingCopy> DayCycleWorkingCopy::MostRecent()
{
    return Copies().MostRecent.lock();
}

void DayCycleWorkingCopy::Show(const std::shared_ptr<DayCycleWorkingCopy>& copy)
{
    WorkingCopies& copies = Copies();
    if (copies.MostRecent.lock() == copy)
        return;
    copies.MostRecent = copy;
    ++copies.MostRecentGeneration;
}

std::uint64_t DayCycleWorkingCopy::MostRecentGeneration()
{
    return Copies().MostRecentGeneration;
}

void DayCycleWorkingCopy::CloseAll()
{
    WorkingCopies& copies = Copies();
    copies.Open.clear();
    copies.MostRecent.reset();
    ++copies.MostRecentGeneration;
}

EditorChangeNotifications::SubscriptionToken
DayCycleWorkingCopy::CloseAllOnProjectSwitch(EditorChangeNotifications& notifications)
{
    return notifications.SubscribeProjectSwitched([]() { CloseAll(); });
}

DayCycleWorkingCopy::DayCycleWorkingCopy(AssetManager& assets, std::filesystem::path path)
    : m_Assets(assets), m_File(std::move(path), &assets)
{
    m_FileChanges = assets.FilesChanged.Subscribe(
        [this](std::span<const GUID> changed) { m_File.NoteFilesChanged(m_Assets, changed); });
}

void DayCycleWorkingCopy::TakeNewText()
{
    if (!m_File.LooksAtFile() || IsDirty() || m_IsPreviewing || !m_File.FindsNewText())
        return;
    // A text that does not parse, such as one with the marks of a merge, stays out. The next save asks.
    std::string error;
    if (!Reload(error))
        Logger::Log::Warning("Day Cycle: '{}' changed on disk and was not read again: {}", PathToUtf8(GetPath()), error);
}

bool DayCycleWorkingCopy::Reload(std::string& outError)
{
    const std::filesystem::path path = GetPath();
    String text;
    if (!ReadFileTextShared(path, text))
    {
        outError = "Could not read " + path.string() + ".";
        return false;
    }
    DayCycleProfileData data;
    if (!ParseDayCycleProfile(text, data, outError))
        return false;
    m_File.NoteRead(AssetFileContentOf(std::move(text)));
    m_Saved = data;
    m_SavedText = WriteDayCycleProfile(data);
    Restore(data);
    return true;
}

DayCycleSaveAction DayCycleWorkingCopy::GetSaveAction() const
{
    return DayCycleSaveActionFor(m_Assets, GetPath());
}

void DayCycleWorkingCopy::Preview(const DayCycleProfileData& data)
{
    m_IsPreviewing = true;
    SetData(data);
}

void DayCycleWorkingCopy::Commit(const DayCycleProfileData& data, const std::string& label, UndoRedoService* undo)
{
    DayCycleProfileData before = m_Committed;
    if (!undo)
    {
        Restore(data);
        return;
    }
    undo->Execute(std::make_unique<DayCycleProfileEditCommand>(weak_from_this(), label, std::move(before), data));
}

void DayCycleWorkingCopy::Restore(const DayCycleProfileData& data)
{
    m_IsPreviewing = false;
    m_Committed = data;
    SetData(data);
}

DocumentSave DayCycleWorkingCopy::Save(std::string& outError)
{
    if (const std::optional<DocumentSave> stopped = m_File.FindWhatStopsASave(outError))
        return *stopped;
    if (!SaveDayCycleProfile(m_Assets, GetPath(), m_Data, outError))
        return DocumentSave::Failed;
    m_Saved = m_Data;
    m_SavedText = WriteDayCycleProfile(m_Data);
    m_IsDirty = false;
    m_File.NoteWritten(AssetFileContentOf(m_SavedText));
    NotifyChanged();
    return DocumentSave::Saved;
}

std::shared_ptr<DayCycleWorkingCopy> DayCycleWorkingCopy::SaveCopy(std::string& outError)
{
    const std::filesystem::path path = SaveDayCycleProfileCopy(m_Assets, m_Data, outError);
    if (path.empty())
        return nullptr;
    std::shared_ptr<DayCycleWorkingCopy> copy = Open(m_Assets, path, outError);
    if (copy)
        Restore(m_Saved);
    return copy;
}

std::uint64_t DayCycleWorkingCopy::Subscribe(std::function<void()> callback)
{
    const std::uint64_t token = m_NextToken++;
    m_Subscribers.emplace_back(token, std::move(callback));
    return token;
}

void DayCycleWorkingCopy::Unsubscribe(std::uint64_t token)
{
    std::erase_if(m_Subscribers, [token](const auto& subscriber) { return subscriber.first == token; });
}

void DayCycleWorkingCopy::SetData(const DayCycleProfileData& data)
{
    m_Data = data;
    m_IsDirty = WriteDayCycleProfile(m_Data) != m_SavedText;
    NotifyChanged();
}

void DayCycleWorkingCopy::NotifyChanged()
{
    // A callback may rebuild its surface and unsubscribe; run a snapshot.
    const auto subscribers = m_Subscribers;
    for (const auto& [token, callback] : subscribers)
    {
        const bool stillSubscribed = std::any_of(m_Subscribers.begin(), m_Subscribers.end(),
                                                 [token](const auto& subscriber) { return subscriber.first == token; });
        if (stillSubscribed && callback)
            callback();
    }
}

} // namespace GameEngine::Editor
