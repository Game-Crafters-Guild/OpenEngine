#pragma once

#include "UndoRedo/History/HistoryGraph.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace GameEngine::Editor
{
/// Joins the selection that the reveal of a created file makes to the undo step of the create, so that one Undo takes
/// back the file and that selection. Only a selection of exactly the created file joins. Any other selection change
/// ends the join, so a selection that the user makes before the reveal lands stays a step of its own. Main thread only.
class CreatedFileSelectionJoin
{
  public:
    using NodeId = HistoryGraph::NodeId;

    /// A folder menu action starts; `newest` is the undo step that is current before it runs.
    void BeginAction(NodeId newest);
    /// The folder menu action ends.
    void EndAction();

    /// The action created `file`, and its reveal starts; `newest` is the undo step that is current now. While the
    /// returned holder or a copy of it lives, the selection of `file` joins the step that the action recorded. A
    /// create outside an action, or one that recorded no step, joins nothing. A later hold replaces this one.
    [[nodiscard]] std::shared_ptr<void> HoldForReveal(const std::filesystem::path& file, NodeId newest);

    /// The step that a selection change to `selection` joins, 0 for none. Every selection change that the Assets panel
    /// records ends the hold.
    NodeId TakeJoin(std::span<const std::filesystem::path> selection);

    /// The one path of `selection` when the panel does not list it (`listed` false) and it is a file on disk in
    /// `folderOnScreen`; else an empty path. The Redo of a create needs it.
    static std::filesystem::path FileToListBeforeSelect(std::span<const std::filesystem::path> selection, bool listed,
                                                        const std::filesystem::path& folderOnScreen);

  private:
    struct Hold
    {
        std::string FileKey;
        NodeId Step = 0;
        uint64_t Token = 0;
    };

    std::optional<NodeId> m_NewestBeforeAction;
    // Shared with the holders, which end the hold they made and no later one.
    std::shared_ptr<std::optional<Hold>> m_Hold = std::make_shared<std::optional<Hold>>();
    uint64_t m_NextToken = 0;
};
} // namespace GameEngine::Editor
