#pragma once

#include "UndoRedo/IEditorCommand.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::Editor
{

/// Branch-preserving revisions. The root is the state before its children.
class HistoryGraph
{
public:
    using NodeId = std::uint64_t;

    struct Node
    {
        NodeId Id = 0;
        NodeId Parent = 0;
        /// The child visited last; 0 only when the revision has no child.
        NodeId PreferredChild = 0;
        /// The order in which the revision was made in this history, from 1. A trim keeps it.
        std::size_t Number = 0;
        std::chrono::system_clock::time_point Timestamp;
        FlatSet<const void*> Documents;
        /// True when the last replay of this revision passed over it (ReplayResult::PassedOver).
        bool PassedOver = false;
        const char* GetName() const;
        std::string GetDescription() const;
        std::string GetTitle() const;
        const char* GetTypeName() const;
        std::string GetSkipReason() const;

    private:
        friend class HistoryGraph;
        std::unique_ptr<IEditorCommand> Command;
        std::size_t MemoryBytes = 0;
    };

    NodeId GetCurrent() const { return m_Current; }
    NodeId GetRoot() const { return m_Root; }
    /// The Number the next appended revision gets.
    std::size_t GetNextNumber() const { return m_MadeCount + 1; }
    const std::vector<Node>& GetNodes() const { return m_Nodes; }
    /// The revisions that the last successful Checkout, Undo or Redo passed over or skipped a part of, in replay order.
    const std::vector<NodeId>& GetLastSkipped() const { return m_LastSkipped; }

    const Node* Find(NodeId id) const;

    /// True when the current revision is `command`, alone or with others.
    bool IsAt(const IEditorCommand& command) const;

    /// Last revision that changes this document, excluding unrelated actions.
    NodeId GetDocumentRevision(const void* document) const;

    /// The revision Undo reverts next; 0 at the root.
    NodeId GetUndoRevision() const { return m_Current != m_Root ? m_Current : 0; }
    /// The revision Redo applies next, along the branch visited last; 0 for none.
    NodeId GetRedoRevision() const { return PreferredChild(m_Current); }

    /// True when the history holds more than the applied steps of `document`: a step that does not change it, a step
    /// that holds the content of a file, or a step on a branch that is not applied. Selection steps do not count.
    bool HoldsWorkOutside(const void* document) const;

    std::vector<NodeId> GetAncestors() const;
    std::vector<NodeId> GetFuture() const;

    void Append(NodeId id, std::unique_ptr<IEditorCommand> command, std::size_t maxCount, std::size_t maxBytes,
                FlatSet<const void*> documents);
    /// The next Append then holds its command before it needs memory.
    void MakeRoom();

    /// Ties `document` to revision `id`: the revision changes that document.
    void AddDocument(NodeId id, const void* document);

    /// Adds `command`, already applied, to the current revision, which keeps its name and id. The
    /// current revision must have no later revision: a later one was recorded on the state before it.
    bool JoinCurrent(std::unique_ptr<IEditorCommand> command, std::size_t maxCount, std::size_t maxBytes);

    bool Undo();
    bool Redo();

    /// True when moving from the current revision to `destination` replays at least one
    /// non-selection step. False for a no-op or unknown `destination`.
    bool CheckoutHasNonSelectionStep(NodeId destination) const;

    /// Replays through the common ancestor; a passed-over step moves and is listed in GetLastSkipped. A refused step
    /// restores the starting revision, or stops at the step that refuses the way back, and returns false. The current
    /// revision moves with each step, also when a later one throws. `stepReplayed` runs after each step, and GetCurrent
    /// is then the revision that the step reached.
    bool Checkout(NodeId destination, const std::function<void()>& stepReplayed = {});

    std::vector<std::unique_ptr<IEditorCommand>> TakeActiveCommands();

private:
    // The revisions to undo from the current one to the common ancestor, then those to redo to `destination`.
    bool CollectPath(NodeId destination, std::vector<NodeId>& steps) const;
    Node* FindMutable(NodeId id);
    NodeId PreferredChild(NodeId id) const;
    void SetPreferredChild(NodeId id, NodeId child);
    // Undoes `id` when it is the current revision, else redoes it on its parent, and moves there. A second call takes
    // the first one back.
    ReplayResult ReplayStep(NodeId id, const std::function<void()>& stepReplayed);
    // For the steps that stay replayed: redo follows them, and the editor hears what they changed.
    void FinishReplay(const std::vector<NodeId>& steps);
    bool ExceedsBudget(std::size_t maxCount, std::size_t maxBytes) const;
    // Removes the oldest revisions off the current path first, then the root end of the path, until
    // both `maxCount` and `maxBytes` are met (keeping at least the newest revision on the current path).
    void Trim(std::size_t maxCount, std::size_t maxBytes);
    // Removes the oldest revision that ends a branch the current path is not on. False when there is none.
    bool RemoveOldestBranchEnd();
    // Makes the oldest revision the root. Every revision must be on the current path.
    void MoveRootToOldestRevision();
    NodeId NewestChild(NodeId parent) const;

    std::vector<Node> m_Nodes;
    FlatMap<const void*, NodeId> m_RootDocumentRevisions;
    std::vector<NodeId> m_LastSkipped;
    NodeId m_Current = 0;
    NodeId m_Root = 0;
    NodeId m_RootPreferredChild = 0;
    std::size_t m_MadeCount = 0;
    std::size_t m_TotalMemoryBytes = 0;
};

} // namespace GameEngine::Editor
