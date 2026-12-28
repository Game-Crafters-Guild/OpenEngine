#pragma once

#include "Assets/DayCycleProfile.h"
#include "Assets/DocumentFile.h"
#include "DayCycle/DayCycleProfile/DayCycleProfileSave.h"
#include "EditorChangeNotifications.h"
#include "Events/Event.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{
class AssetManager;
class UIElement;
}

namespace GameEngine::Editor
{
class UndoRedoService;

/// The one editable copy of a Day Cycle profile that every editing surface shares: the Day Cycle
/// window and the profile's inspector edit the same object, so they have one undo history (the
/// editor's), one unsaved mark and one Save. A copy lives for the editor session, so an unsaved
/// edit survives closing both surfaces. Main thread only.
class DayCycleWorkingCopy : public std::enable_shared_from_this<DayCycleWorkingCopy>
{
  public:
    /// The working copy of the profile at `profilePath`, read from the file the first time it is asked for. A file has
    /// one copy, also when its path comes in another letter case or with other separators. Null, with the reason in
    /// `outError`, when the file does not parse.
    static std::shared_ptr<DayCycleWorkingCopy> Open(AssetManager& assets, const std::filesystem::path& profilePath,
                                                     std::string& outError);
    /// The copy the last Open or Show named: the profile the Day Cycle window shows. Null before any.
    static std::shared_ptr<DayCycleWorkingCopy> MostRecent();
    /// Makes `copy` the most recent, as an Open of it does.
    static void Show(const std::shared_ptr<DayCycleWorkingCopy>& copy);
    /// A number that changes whenever the most recent copy changes.
    static std::uint64_t MostRecentGeneration();
    /// Drops every copy: a project switch, and each test's start and end.
    static void CloseAll();
    /// Closes every copy whenever `notifications` reports a project switch, so no surface shows or
    /// saves the previous project's profile. The subscription lasts as long as `notifications`.
    static EditorChangeNotifications::SubscriptionToken CloseAllOnProjectSwitch(EditorChangeNotifications& notifications);

    /// Shows nothing before the first Reload. Open makes the copies.
    DayCycleWorkingCopy(AssetManager& assets, std::filesystem::path path);

    /// The path of the profile's file, also after a move of the file.
    std::filesystem::path GetPath() const { return m_File.GetPath(); }
    const DayCycleProfileData& GetData() const { return m_Data; }
    /// The profile without a drag in progress, as the undo history knows it.
    const DayCycleProfileData& GetCommittedData() const { return m_Committed; }
    /// The profile differs from what its file holds.
    bool IsDirty() const { return m_IsDirty; }
    /// Save in place for a project profile; Save a copy to the project for any other.
    DayCycleSaveAction GetSaveAction() const;

    /// Shows `data` on every surface without an undo step: a drag in progress.
    void Preview(const DayCycleProfileData& data);
    /// Makes `data` the profile as one undo step named `label`, taken from the last committed
    /// profile, so a drag's previews and its end are one step. Without an undo service the edit
    /// still applies.
    void Commit(const DayCycleProfileData& data, const std::string& label, UndoRedoService* undo);
    /// Puts back a committed state: the undo history's own write.
    void Restore(const DayCycleProfileData& data);

    /// Writes the profile into its file. Failed, with the reason in `outError`, also for a profile that is not the
    /// project's, and when another file took the place of the profile's deleted one.
    DocumentSave Save(std::string& outError);
    /// The user chose that the next save replaces the text for which the last save returned ChangedOnDisk.
    void AcceptDiskChange() { m_File.AcceptChange(); }
    /// Shows the profile that the file has now, without the unsaved edits. False with the reason in `outError` when the
    /// file does not read or parse: the copy then stays as it is. A copy without unsaved edits does this by itself when
    /// the file changes.
    bool Reload(std::string& outError);
    /// UnsavedDocumentOwner::TakeNewTexts for this copy.
    void TakeNewText();
    /// Writes the profile as a new project profile, opens its working copy and makes it the most
    /// recent; this copy goes back to its file's profile, since its edits now live in the new one. The
    /// new copy, or null with the reason in `outError`.
    std::shared_ptr<DayCycleWorkingCopy> SaveCopy(std::string& outError);

    /// Called after every change of the profile or its unsaved mark. The token unsubscribes.
    std::uint64_t Subscribe(std::function<void()> callback);
    void Unsubscribe(std::uint64_t token);

  private:
    void SetData(const DayCycleProfileData& data);
    void NotifyChanged();

    AssetManager& m_Assets;
    DocumentFile m_File;
    EventSubscription m_FileChanges; // AssetManager::FilesChanged
    DayCycleProfileData m_Data;
    // The profile as the undo history knows it: the last commit or restore.
    DayCycleProfileData m_Committed;
    // The file's profile and its text at the last read or save.
    DayCycleProfileData m_Saved;
    std::string m_SavedText;
    bool m_IsDirty = false; // set by SetData and Save; each frame can ask while a changed file waits
    // From Preview to Restore. A drag against a limit shows the data of its start, so m_IsDirty does not tell it.
    bool m_IsPreviewing = false;
    std::uint64_t m_NextToken = 1;
    std::vector<std::pair<std::uint64_t, std::function<void()>>> m_Subscribers;
};

/// Asks in the window of `anchor` about `profile`, for which a save returned ChangedOnDisk (AskAboutChangedFile).
/// `onAnswer` runs after Replace, when the next save writes, and after Reload, when the profile has no unsaved edits. It
/// gets the reason when the file does not open for the Reload, else an empty text.
void AskAboutChangedDayCycleProfile(UIElement& anchor, const std::shared_ptr<DayCycleWorkingCopy>& profile,
                                    std::function<void(const std::string& error)> onAnswer);

} // namespace GameEngine::Editor
