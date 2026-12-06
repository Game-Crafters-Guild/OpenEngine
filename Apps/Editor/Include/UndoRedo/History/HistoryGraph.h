#pragma once

#include "UndoRedo/IEditorCommand.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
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
        NodeId PreferredChild = 0;
        /// The order in which the revision was made in this history, from 1. A trim keeps it.
        std::size_t Number = 0;
        std::chrono::system_clock::time_point Timestamp;
        FlatSet<const void*> Documents;
        /// True when the last replay of this revision passed over it: what it changed is gone.
        bool PassedOver = false;
        const char* GetName() const;
        std::string GetDescription() const;
        std::string GetTitle() const;
        const char* GetTypeName() const;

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
    /// The revisions the last successful Checkout, Undo or Redo passed over, in replay order.
    const std::vector<NodeId>& GetLastPassedOver() const { return m_LastPassedOver; }

    const Node* Find(NodeId id) const;

    /// Last revision that changes this document, excluding unrelated actions.
    NodeId GetDocumentRevision(const void* document) const;

    std::vector<NodeId> GetAncestors() const;
    std::vector<NodeId> GetFuture() const;

    void Append(NodeId id, std::unique_ptr<IEditorCommand> command, std::size_t maxCount, std::size_t maxBytes,
                FlatSet<const void*> documents);

    /// Ties `document` to revision `id`: the revision changes that document.
    void AddDocument(NodeId id, const void* document);

    /// Adds `command`, already applied, to the current revision, which keeps its name and id. The
    /// current revision must have no later revision: a later one was recorded on the state before it.
    bool JoinCurrent(std::unique_ptr<IEditorCommand> command, std::size_t maxCount, std::size_t maxBytes);

    bool Undo();
    bool Redo();

    /// Replays through the common ancestor. A refused step restores the starting revision and returns
    /// false; a passed-over step moves and is listed in GetLastPassedOver.
    bool Checkout(NodeId destination);

    std::vector<std::unique_ptr<IEditorCommand>> TakeActiveCommands();

private:
    Node* FindMutable(NodeId id);
    NodeId PreferredChild(NodeId id) const;
    void SetPreferredChild(NodeId id, NodeId child);
    void RestoreUndone(const std::vector<NodeId>& backwards, std::size_t count);
    bool ExceedsBudget(std::size_t maxCount, std::size_t maxBytes) const;
    // Removes the oldest revisions off the current path first, then the root end of the path, until
    // both `maxCount` and `maxBytes` are met (keeping at least the newest revision on the current path).
    void Trim(std::size_t maxCount, std::size_t maxBytes);
    NodeId NewestChild(NodeId parent) const;

    std::vector<Node> m_Nodes;
    FlatMap<const void*, NodeId> m_RootDocumentRevisions;
    std::vector<NodeId> m_LastPassedOver;
    NodeId m_Current = 0;
    NodeId m_Root = 0;
    NodeId m_RootPreferredChild = 0;
    std::size_t m_MadeCount = 0;
    std::size_t m_TotalMemoryBytes = 0;
};

} // namespace GameEngine::Editor
