#pragma once

#include "UndoRedo/History/HistoryFileStep.h"
#include "UndoRedo/IEditorCommand.h"

#include "AssetCore/AssetFileContent.h"
#include "Assets/FollowedAssetPath.h"
#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "Types/PathUtils.h"
#include "VCSIntegration/IVCSIntegration.h"
#include "VCSIntegration/VCSPathKey.h"

#include <cstddef>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine::Editor
{

/// The revert of a file to its committed version, through the active version control provider, as an undo step. Undo
/// puts the text from before the revert back, and Redo the text that the undo took out. Both find the file also where
/// the user moved it, and ask the user when it changed since or is gone (FindWhatStopsAFileReplay).
class VcsRevertCommand final : public IEditorCommand
{
  public:
    VcsRevertCommand(const std::filesystem::path& path, AssetManager* assets)
        : m_Name("Revert " + PathToUtf8(path.filename())), m_File(path, assets)
    {
    }

    const char* GetName() const override { return m_Name.c_str(); }
    bool HoldsFileContent() const override { return true; }

    // Once: Play Mode's Apply runs the step again, and the file can have edits by then.
    void Do() override
    {
        if (!std::exchange(m_IsDone, true))
            RevertToCommitted();
    }
    void Undo() override { (void)TryUndo(); }
    void Redo() override { (void)TryRedo(); }
    ReplayResult TryUndo() override { return Exchange("undo", m_TextBefore, m_TextAfter); }
    ReplayResult TryRedo() override { return Exchange("redo", m_TextAfter, m_TextBefore); }
    bool IsNoOp() const override { return !m_TextBefore && !m_TextAfter; }
    std::string GetSkipReason() const override { return m_SkipReason; }
    std::size_t EstimateMemoryBytes() const override
    {
        return (m_TextBefore ? m_TextBefore->size() : 0u) + (m_TextAfter ? m_TextAfter->size() : 0u);
    }

  private:
    void RevertToCommitted()
    {
        const std::filesystem::path path = m_File.Get();
        if (path.empty())
            return;

        auto* vcs = EditorVcsProviderRegistry::Get().ActiveIntegration();
        if (!vcs || !vcs->IsRepository())
        {
            Logger::Log::Warning("VcsRevertCommand: no active VCS repository");
            return;
        }

        std::string text;
        const bool isRead = ReadFileTextShared(path, text);
        if (!isRead && ReadAssetFileContent(path) != kMissingAssetFile)
        {
            ShowNotChanged(path, "Not reverted",
                           "because it cannot be read, so the undo would have no text to put back. Make sure that no "
                           "other program has it open, then revert it again.");
            return;
        }

        const bool isReverted = vcs->Revert(path);
        // The provider can fail after it wrote the file: Git does so when a hook of the repository fails.
        std::string now;
        const bool isReadNow = ReadFileTextShared(path, now);
        const bool isChanged = isReverted || (isRead && (!isReadNow || now != text));
        if (isRead && isChanged)
        {
            m_TextBefore = std::move(text);
            if (isReadNow)
                m_TextAfter = std::move(now);
        }

        // The provider warns for a path outside the repository; a second warning would repeat it.
        if (isReverted)
        {
            Logger::Log::Info("VcsRevertCommand: reverted '{}'", PathToUtf8(path.filename()));
        }
        else if (isChanged)
        {
            Logger::Log::Warning("VcsRevertCommand: reverted '{}', but the version control system then reported a "
                                 "failure. A hook of the repository that fails does this.",
                                 PathToUtf8(path.filename()));
            vcs->RefreshStatus(path);
        }
        else if (VCS::ResolveRepositoryPath(path, vcs->GetRepositoryRoot()).Refusal == VCS::RepositoryPathRefusal::None)
        {
            ShowNotChanged(path, "Not reverted",
                           "because the version control system did not revert it. Revert it with the command line of "
                           "that system to see the reason.");
        }
    }

    // PassedOver when the step has no text for the file. `kept` is the text that the step left in the file, and takes the
    // one that `text` replaces.
    ReplayResult Exchange(std::string_view replay, const std::optional<std::string>& text,
                          std::optional<std::string>& kept)
    {
        m_SkipReason.clear();
        if (!text)
            return ReplayResult::PassedOver;
        std::optional<std::string> current; // the exchange keeps it
        const FileReplay replayOfText{.File = m_File, .Step = this, .Expected = kept, .Shown = *text};
        if (const std::optional<ReplayResult> stop = FindWhatStopsAFileReplay(replayOfText, current, m_SkipReason))
            return *stop;
        const std::filesystem::path path = m_File.Get();
        std::string reason;
        if (!FileSystem::ExchangeFileText(path, *text, kept, reason))
        {
            ShowNotChanged(path, std::format("Revert not {}ne", replay),
                           std::format("because the {} cannot read or write it ({}). Make sure that you can write to "
                                       "the file and its folder and that the disk has free space, then {} again.",
                                       replay, reason, replay));
            return ReplayResult::Refused;
        }
        m_File.MarkFileRestored();
        if (auto* vcs = EditorVcsProviderRegistry::Get().ActiveIntegration())
            vcs->RefreshStatus(path);
        return ReplayResult::Written;
    }

    void ShowNotChanged(const std::filesystem::path& path, std::string title, std::string_view reasonAndFix) const
    {
        Logger::Log::Error("{}: '{}' was not changed, {}", m_Name, PathToNativeUtf8(path), reasonAndFix);
        ShowSceneViewNoticeOrDialog(std::move(title), std::format("\"{}\" was not changed, {}",
                                                                  PathToUtf8(path.filename()), reasonAndFix));
    }

    std::string m_Name;
    FollowedAssetPath m_File;
    std::optional<std::string> m_TextBefore; // what the revert, or the last redo, took out of the file
    std::optional<std::string> m_TextAfter;  // what the revert left in the file, or the last undo took out of it
    std::string m_SkipReason;                // of the last replay
    bool m_IsDone = false;
};

} // namespace GameEngine::Editor
