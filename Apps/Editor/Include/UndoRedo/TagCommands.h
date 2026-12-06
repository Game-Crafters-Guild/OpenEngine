#pragma once

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "UI/EditorTags.h"
#include "UndoRedo/IEditorCommand.h"

namespace GameEngine::Editor
{
// Undoable "remove project tag" command. The tag list and the assets' "tags" meta change together: the list is
// saved first, and the assets change only after that save worked. Undo re-adds the tag to the list and re-applies
// it to the assets that had it (when getPathsWithTag and restoreTagToPaths are given).
class RemoveTagCommand final : public IEditorCommand
{
public:
    /// getPathsWithTag: if set, called before stripping to record which paths had the tag (for Undo).
    /// onStripFromAssets: if set, called with the tag name to remove it from all assets' tags meta.
    /// restoreTagToPaths: if set, called in Undo with (tagName, paths) to re-apply the tag to those assets.
    RemoveTagCommand(GameEngine::EditorTagDefinition tag, size_t index,
                     std::function<void()> onChanged = nullptr,
                     std::function<void(const std::string&)> onStripFromAssets = nullptr,
                     std::function<std::vector<std::filesystem::path>(const std::string&)> getPathsWithTag = nullptr,
                     std::function<void(const std::string&, const std::vector<std::filesystem::path>&)> restoreTagToPaths = nullptr)
        : m_Tag(std::move(tag)), m_Index(index), m_OnChanged(std::move(onChanged)),
          m_OnStripFromAssets(std::move(onStripFromAssets)),
          m_GetPathsWithTag(std::move(getPathsWithTag)),
          m_RestoreTagToPaths(std::move(restoreTagToPaths))
    {
    }

    const char* GetName() const override { return "Remove Tag"; }

    /// Removes the tag from the saved list, then from the assets. False when the list has no tag at the index or
    /// the settings file refused the save (logged with the fix); nothing changed then. The caller records the step
    /// only when this is true, and refreshes the page itself.
    bool Apply()
    {
        if (m_GetPathsWithTag && !m_Tag.Name.empty())
            m_PathsThatHadTag = m_GetPathsWithTag(m_Tag.Name);
        m_Applied = RemoveFromListThenAssets() == ReplayResult::Written;
        return m_Applied;
    }

    void Do() override { Apply(); }
    void Undo() override
    {
        if (TryUndo() == ReplayResult::Written)
            NotifyReplay();
    }
    void Redo() override
    {
        if (TryRedo() == ReplayResult::Written)
            NotifyReplay();
    }

    /// Refused when the settings file refused the list; the assets then keep their tags. When the list has the name
    /// again (the user added it, or a reset put it back), that entry stays as it is and the assets get the tag back:
    /// assets refer to a tag by its name. The list is saved in both cases, so the assets change only after a save.
    ReplayResult TryUndo() override
    {
        if (!m_Applied)
            return ReplayResult::Written;
        std::vector<GameEngine::EditorTagDefinition> tags = GameEngine::EditorTags::Load();
        const bool listHasName = std::any_of(tags.begin(), tags.end(),
            [this](const GameEngine::EditorTagDefinition& tag) { return tag.Name == m_Tag.Name; });
        if (!listHasName)
        {
            const size_t insertAt = std::min(m_Index, tags.size());
            tags.insert(tags.begin() + static_cast<std::ptrdiff_t>(insertAt), m_Tag);
        }
        if (!SaveOrLog(tags, "restore"))
            return ReplayResult::Refused;
        if (m_RestoreTagToPaths && !m_Tag.Name.empty() && !m_PathsThatHadTag.empty())
            m_RestoreTagToPaths(m_Tag.Name, m_PathsThatHadTag);
        return ReplayResult::Written;
    }

    ReplayResult TryRedo() override { return m_Applied ? RemoveFromListThenAssets() : ReplayResult::Written; }

    void NotifyReplay() override
    {
        if (m_OnChanged)
            m_OnChanged();
    }

private:
    // Passes over when the list no longer has this tag at the index: a change that records no step (a reset) can
    // put another tag there.
    ReplayResult RemoveFromListThenAssets()
    {
        std::vector<GameEngine::EditorTagDefinition> tags = GameEngine::EditorTags::Load();
        if (m_Index >= tags.size() || tags[m_Index].Name != m_Tag.Name)
            return ReplayResult::PassedOver;
        tags.erase(tags.begin() + static_cast<std::ptrdiff_t>(m_Index));
        if (!SaveOrLog(tags, "remove"))
            return ReplayResult::Refused;
        if (m_OnStripFromAssets && !m_Tag.Name.empty())
            m_OnStripFromAssets(m_Tag.Name);
        return ReplayResult::Written;
    }

    bool SaveOrLog(const std::vector<GameEngine::EditorTagDefinition>& tags, const char* action) const
    {
        return GameEngine::EditorTags::SaveOrLog(tags, std::string(action) + " the tag '" + m_Tag.Name + "'");
    }

    GameEngine::EditorTagDefinition m_Tag;
    size_t m_Index = 0;
    // False when Apply changed nothing: Undo and Redo then change nothing either.
    bool m_Applied = false;
    std::vector<std::filesystem::path> m_PathsThatHadTag;
    std::function<void()> m_OnChanged;
    std::function<void(const std::string&)> m_OnStripFromAssets;
    std::function<std::vector<std::filesystem::path>(const std::string&)> m_GetPathsWithTag;
    std::function<void(const std::string&, const std::vector<std::filesystem::path>&)> m_RestoreTagToPaths;
};

} // namespace GameEngine::Editor
