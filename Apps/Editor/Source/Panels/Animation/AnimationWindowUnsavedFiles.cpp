// The part of AnimationWindowPanel that keeps unsaved changes: which file has them, and how they reach a file.

#include "Panels/Animation/AnimationWindowPanel.h"

#include "Assets/AssetCreation.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/ClipSetAsset.h"
#include "Assets/SourceAssetSaveFailure.h"
#include "Core/Engine.h"
#include "FileSystem/FileSystem.h"
#include "Panels/SaveSceneChangesModal.h"
#include "Platform/Shell.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Label.h"

#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace GameEngine
{

AnimationWindowPanel::AnimationFile AnimationWindowPanel::ShownFile() const
{
    switch (m_ActiveView)
    {
    case ActiveView::TimeComposite:
        return AnimationFile::Timeline;
    case ActiveView::ClipEditor:
        return AnimationFile::ClipSet;
    case ActiveView::DopeSheet:
    case ActiveView::Curves:
        break;
    }
    return AnimationFile::Clip;
}

bool AnimationWindowPanel::HasUnsavedChanges(const std::filesystem::path& path) const
{
    return (path == FileOfClip() && HasUnsavedChanges(AnimationFile::Clip)) ||
           (path == m_CurrentTimelinePath && HasUnsavedChanges(AnimationFile::Timeline)) ||
           (path == m_CurrentClipSetPath && HasUnsavedChanges(AnimationFile::ClipSet));
}

bool AnimationWindowPanel::HasUnsavedChanges(AnimationFile file) const
{
    const FileContent& content = ContentOf(file);
    return content.Shown != content.Saved && (file != AnimationFile::Clip || m_CurrentClipAsset);
}

void AnimationWindowPanel::MarkChanged(AnimationFile file)
{
    ContentOf(file).Shown = ++m_LastContentId;
}

void AnimationWindowPanel::MarkSaved(AnimationFile file)
{
    ContentOf(file).Saved = ContentOf(file).Shown;
}

void AnimationWindowPanel::MarkOpened(AnimationFile file)
{
    MarkChanged(file);
    MarkSaved(file);
}

bool AnimationWindowPanel::HasUnsavedChanges() const
{
    return HasUnsavedChanges(AnimationFile::Clip) || HasUnsavedChanges(AnimationFile::Timeline) ||
           HasUnsavedChanges(AnimationFile::ClipSet);
}

std::vector<std::string> AnimationWindowPanel::UnsavedDocumentNames() const
{
    std::vector<std::string> names;
    for (const AnimationFile file : kAnimationFiles)
        if (HasUnsavedChanges(file))
            names.push_back(FileName(file));
    return names;
}

void AnimationWindowPanel::SaveUnsavedDocuments(UIElement* questionRoot, Editor::DocumentsSaved onDone)
{
    using Editor::SourceAssetSave;
    CancelUnsavedChangesQuestion();
    std::vector<std::string> notInTheirFiles;
    for (const AnimationFile file : kAnimationFiles)
    {
        if (!HasUnsavedChanges(file))
            continue;
        std::string reason;
        if (!FilePath(file).empty())
        {
            if (!SaveToItsFile(file, reason))
                notInTheirFiles.push_back(Editor::DescribeSourceAssetNotSaved(
                    KindName(file), FilePath(file), SourceAssetSave::SaveCommand, reason));
            continue;
        }
        if (!questionRoot)
        {
            notInTheirFiles.push_back(SaveToARecoveredFile(file));
            continue;
        }
        const std::filesystem::path path = AskForNewFile(file);
        if (path.empty())
            return; // a Cancel ends the save
        if (!SaveFileTo(file, path, reason))
            notInTheirFiles.push_back(Editor::DescribeSourceAssetNotSaved(
                KindName(file), path, SourceAssetSave::NewFile, reason));
    }
    onDone(std::move(notInTheirFiles));
}

std::string AnimationWindowPanel::SaveToARecoveredFile(AnimationFile file)
{
    const std::string name = FileName(file);
    if (EngineCore::GetInstance().GetAssetManager().GetAssetRoot().empty())
        return std::format("'{}' was not saved: it has no file, and no project is open. Open a project, then save again.", name);
    const std::filesystem::path path = FreeRecoveredPath(SuggestedPath(file));
    std::string reason;
    if (!SaveFileTo(file, path, reason))
        return std::format("'{}' has no file. {}", name,
                           Editor::DescribeSourceAssetNotSaved(KindName(file), path, Editor::SourceAssetSave::NewFile,
                                                               reason));
    return std::format("'{}' had no file. It is in the new file '{}'.", name, PathToUtf8(path));
}

void AnimationWindowPanel::DiscardUnsavedDocuments()
{
    CancelUnsavedChangesQuestion();
    if (!HasUnsavedChanges())
        return;
    if (HasUnsavedChanges(AnimationFile::Clip))
        CloseClip();
    if (HasUnsavedChanges(AnimationFile::Timeline))
        ShowTimeline(std::make_unique<TimeCompositeModel>(), {});
    if (HasUnsavedChanges(AnimationFile::ClipSet))
        ShowClipSet(std::make_unique<LaneClipModel>(), nullptr);
    RefreshClipDropdown();
    RefreshSequencerSidebar();
    ClearDirty();
}

const std::filesystem::path& AnimationWindowPanel::FilePath(AnimationFile file) const
{
    switch (file)
    {
    case AnimationFile::Clip:
        break;
    case AnimationFile::Timeline:
        return m_CurrentTimelinePath;
    case AnimationFile::ClipSet:
        return m_CurrentClipSetPath;
    }
    return m_CurrentClipPath;
}

std::string AnimationWindowPanel::FileName(AnimationFile file) const
{
    const std::filesystem::path& path = FilePath(file);
    return path.empty() ? "Untitled" + PathToUtf8(SuggestedPath(file).extension()) : OnDiskFileName(path);
}

const char* AnimationWindowPanel::KindName(AnimationFile file)
{
    switch (file)
    {
    case AnimationFile::Clip:
        break;
    case AnimationFile::Timeline:
        return "Timeline";
    case AnimationFile::ClipSet:
        return "Clip Set";
    }
    return "Animation Clip";
}

void AnimationWindowPanel::MarkShownFileDirty()
{
    if (ShownFile() == AnimationFile::Clip)
        return; // Only the markers come here, and no file has them. An edit of the keys marks the clip itself.
    MarkChanged(ShownFile());
    UpdateTitle();
}

std::filesystem::path AnimationWindowPanel::SuggestedPath(AnimationFile file)
{
    const char* name = "NewAnimation.anim";
    if (file == AnimationFile::Timeline)
        name = "NewTimeline.timeline";
    else if (file == AnimationFile::ClipSet)
        name = "NewClipSet.clipset";
    return EngineCore::GetInstance().GetAssetManager().GetAssetRoot() / name;
}

std::filesystem::path AnimationWindowPanel::AskForNewFile(AnimationFile file)
{
    const std::filesystem::path suggested = SuggestedPath(file);
    const std::filesystem::path extension = suggested.extension();
    std::filesystem::path path = Platform::SaveFile(suggested, KindName(file), ("*" + PathToUtf8(extension)).c_str());
    if (!path.empty() && path.extension() != extension)
        path += extension;
    return path;
}

bool AnimationWindowPanel::SaveFileTo(AnimationFile file, const std::filesystem::path& path, std::string& reason)
{
    switch (file)
    {
    case AnimationFile::Clip:
        return SaveClipToPath(path, reason);
    case AnimationFile::Timeline:
        return SaveTimelineToPath(path, reason);
    case AnimationFile::ClipSet:
        return SaveClipSetToPath(path, reason);
    }
    return false;
}

bool AnimationWindowPanel::SaveToItsFile(AnimationFile file, std::string& reason)
{
    // A clip of a model gets a name of its own first, so the save never writes the model.
    if (file == AnimationFile::Clip && !EnsureEditableClip())
        return false;
    if (file == AnimationFile::Clip && !m_CopyStem.empty())
        return SaveCopyToItsFirstFile(reason);
    return SaveFileTo(file, FilePath(file), reason);
}

bool AnimationWindowPanel::SaveCopyToItsFirstFile(std::string& reason)
{
    // Since the first edit, a file of another window or program can have taken the name of the copy.
    const std::filesystem::path named = m_CurrentClipPath;
    std::error_code error;
    std::filesystem::create_directories(named.parent_path(), error);
    std::filesystem::path file = named;
    if (!FileSystem::CreateNewFile(named, error))
        file = error == std::errc::file_exists ? Editor::CreateUniqueFile(named.parent_path(), m_CopyStem, ".anim", error)
                                               : std::filesystem::path();
    if (file.empty())
    {
        reason = FileSystem::SystemReason(error);
        return false;
    }
    if (!SaveClipToPath(file, reason))
    {
        if (std::filesystem::file_size(file, error) == 0u)
            std::filesystem::remove(file, error);
        return false;
    }
    // The save found the empty file, so it did not register a new one (WriteAssetFile). A scene can still have the clip of
    // a deleted file with this name.
    (void)EngineCore::GetInstance().GetAssetManager().RegisterCreatedFile(file);
    if (file != named)
        Editor::ShowSceneViewNoticeOrDialog(
            "Animation Clip saved", std::format("Saved as \"{}\", because another file has the name \"{}\" now.",
                                                PathToUtf8(file.filename()), PathToUtf8(named.filename())));
    return true;
}

bool AnimationWindowPanel::SaveOpenFile(AnimationFile file)
{
    std::string reason;
    if (SaveToItsFile(file, reason))
        return true;
    if (const std::filesystem::path& path = FilePath(file); !path.empty())
        Editor::ReportSourceAssetNotSaved(KindName(file), path, Editor::SourceAssetSave::SaveCommand, reason);
    return false;
}

bool AnimationWindowPanel::SaveFile(AnimationFile file)
{
    if (!FilePath(file).empty())
        return SaveOpenFile(file);
    const std::filesystem::path path = AskForNewFile(file);
    if (path.empty())
        return false;
    std::string reason;
    if (SaveFileTo(file, path, reason))
        return true;
    Editor::ReportSourceAssetNotSaved(KindName(file), path, Editor::SourceAssetSave::NewFile, reason);
    return false;
}

void AnimationWindowPanel::SaveShownFile()
{
    const AnimationFile file = ShownFile();
    if (file == AnimationFile::Clip && !m_CurrentClipAsset)
        CreateNewFile(file);
    else
        (void)SaveFile(file);
}

void AnimationWindowPanel::CreateNewFile(AnimationFile file)
{
    const auto create = [this, file]()
    {
        const std::filesystem::path path = AskForNewFile(file);
        if (path.empty())
            return;
        switch (file)
        {
        case AnimationFile::Clip:
            CreateNewAnimationAtPath(path);
            break;
        case AnimationFile::Timeline:
            CreateNewTimelineAtPath(path);
            break;
        case AnimationFile::ClipSet:
            CreateNewClipSetAtPath(path);
            break;
        }
    };
    if (!AskBeforeReplacing(file, "creating a new file", create))
        create();
}

void AnimationWindowPanel::CancelUnsavedChangesQuestion()
{
    // The project closes next. An answer after that would open a file of the closed project.
    if (SaveSceneChangesModal* question = m_UnsavedChangesQuestion.Get(); question && question->IsVisible())
        question->ChooseCancel();
}

bool AnimationWindowPanel::AskBeforeReplacing(AnimationFile file, const std::string& action, std::function<void()> replace)
{
    if (!HasUnsavedChanges(file))
        return false;
    SaveSceneChangesModal& question = UnsavedChangesQuestion();
    question.SetOnSave([this, file, replace]()
    {
        // A file that was not saved stays open with its changes. The save has shown why.
        if (SaveFile(file))
            replace();
        else
            RefreshClipDropdown();
    });
    question.SetOnDontSave(std::move(replace));
    question.SetOnCancel([this]() { RefreshClipDropdown(); });
    question.Show("Unsaved Changes",
                  std::format("\"{}\" has unsaved changes.\nSave before {}?", FileName(file), action));
    return true;
}

bool AnimationWindowPanel::IsAskingAboutUnsavedChanges() const
{
    const SaveSceneChangesModal* question = m_UnsavedChangesQuestion.Get();
    return question && question->IsVisible();
}

} // namespace GameEngine
