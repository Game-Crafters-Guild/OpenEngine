#include "UndoRedo/History/HistoryGraph.h"

#include "UndoRedo/History/CompoundHistoryCommand.h"

#include <algorithm>
#include <cassert>
#include <iterator>
#include <utility>

namespace GameEngine::Editor
{

const char* HistoryGraph::Node::GetName() const
{
    return Command->GetName();
}

std::string HistoryGraph::Node::GetDescription() const
{
    return Command->GetDescription();
}

std::string HistoryGraph::Node::GetSkipReason() const
{
    return Command->GetSkipReason();
}

std::string HistoryGraph::Node::GetTitle() const
{
    return Command->GetTitle();
}

const char* HistoryGraph::Node::GetTypeName() const
{
    return Command->GetTypeName();
}

const HistoryGraph::Node* HistoryGraph::Find(NodeId id) const
{
    const auto found = std::lower_bound(m_Nodes.begin(), m_Nodes.end(), id,
                                        [](const Node& node, NodeId value) { return node.Id < value; });
    return found != m_Nodes.end() && found->Id == id ? &*found : nullptr;
}

bool HistoryGraph::IsAt(const IEditorCommand& command) const
{
    const Node* current = Find(m_Current);
    return current && current->Command->Holds(command);
}

HistoryGraph::NodeId HistoryGraph::GetDocumentRevision(const void* document) const
{
    for (const Node* node = Find(m_Current); node; node = Find(node->Parent))
        if (node->Documents.Contains(document))
            return node->Id;
    const NodeId* rootRevision = m_RootDocumentRevisions.Find(document);
    return rootRevision ? *rootRevision : 0;
}

bool HistoryGraph::HoldsWorkOutside(const void* document) const
{
    std::size_t notApplied = 0;
    for (const Node& node : m_Nodes)
    {
        if (IsSelectionStepTypeName(node.GetTypeName()))
            continue;
        if (!node.Documents.Contains(document) || node.Command->HoldsFileContent())
            return true;
        ++notApplied;
    }
    for (const Node* node = Find(m_Current); node; node = Find(node->Parent))
        notApplied -= IsSelectionStepTypeName(node->GetTypeName()) ? 0u : 1u;
    return notApplied != 0;
}

std::vector<HistoryGraph::NodeId> HistoryGraph::GetAncestors() const
{
    std::vector<NodeId> result;
    for (NodeId id = m_Current; id != m_Root;)
    {
        const Node* node = Find(id);
        if (!node)
            break;
        result.push_back(id);
        id = node->Parent;
    }
    std::reverse(result.begin(), result.end());
    return result;
}

std::vector<HistoryGraph::NodeId> HistoryGraph::GetFuture() const
{
    std::vector<NodeId> result;
    NodeId id = PreferredChild(m_Current);
    while (const Node* node = Find(id))
    {
        result.push_back(id);
        id = node->PreferredChild;
    }
    return result;
}

void HistoryGraph::Append(NodeId id, std::unique_ptr<IEditorCommand> command, std::size_t maxCount,
                          std::size_t maxBytes, FlatSet<const void*> documents)
{
    SetPreferredChild(m_Current, id);
    Node node;
    node.Id = id;
    node.Parent = m_Current;
    node.Number = ++m_MadeCount;
    node.MemoryBytes = command ? command->EstimateMemoryBytes() : 0u;
    node.Timestamp = std::chrono::system_clock::now();
    node.Command = std::move(command);
    node.Documents = std::move(documents);
    m_TotalMemoryBytes += node.MemoryBytes;
    m_Nodes.push_back(std::move(node));
    m_Current = id;
    Trim(maxCount, maxBytes);
}

void HistoryGraph::MakeRoom()
{
    m_Nodes.emplace_back(); // by the growth rule of the vector, which keeps the room
    m_Nodes.pop_back();
}

void HistoryGraph::AddDocument(NodeId id, const void* document)
{
    if (Node* node = FindMutable(id))
        node->Documents.Insert(document);
}

bool HistoryGraph::JoinCurrent(std::unique_ptr<IEditorCommand> command, std::size_t maxCount, std::size_t maxBytes)
{
    Node* node = FindMutable(m_Current);
    if (!node || !command || node->PreferredChild != 0)
        return false;
    const std::size_t previousBytes = node->MemoryBytes;
    auto joined = std::make_unique<CompoundHistoryCommand>(node->Command->GetName());
    joined->Add(std::move(node->Command));
    joined->Add(std::move(command));
    node->MemoryBytes = joined->EstimateMemoryBytes();
    node->Command = std::move(joined);
    m_TotalMemoryBytes = m_TotalMemoryBytes - previousBytes + node->MemoryBytes;
    Trim(maxCount, maxBytes);
    return true;
}

bool HistoryGraph::Undo()
{
    const Node* node = Find(m_Current);
    return node && Checkout(node->Parent);
}

bool HistoryGraph::Redo()
{
    const NodeId child = PreferredChild(m_Current);
    return child != 0 && Checkout(child);
}

bool HistoryGraph::CheckoutHasNonSelectionStep(NodeId destination) const
{
    std::vector<NodeId> steps;
    if (!CollectPath(destination, steps))
        return false;
    for (const NodeId id : steps)
    {
        if (const Node* node = Find(id); node && !IsSelectionStepTypeName(node->GetTypeName()))
            return true;
    }
    return false;
}

ReplayResult HistoryGraph::ReplayStep(NodeId id, const std::function<void()>& stepReplayed)
{
    const Node& node = *Find(id);
    const bool isUndo = m_Current == id;
    assert((isUndo || m_Current == node.Parent) && "A step starts at its revision or at the parent of it");
    const NodeId reached = isUndo ? node.Parent : id;
    const ReplayResult result = isUndo ? node.Command->TryUndo() : node.Command->TryRedo();
    if (result != ReplayResult::Refused)
    {
        m_Current = reached;
        FindMutable(id)->PassedOver = result == ReplayResult::PassedOver;
    }
    if (stepReplayed)
        stepReplayed();
    return result;
}

bool HistoryGraph::Checkout(NodeId destination, const std::function<void()>& stepReplayed)
{
    m_LastSkipped.clear();
    if (destination == m_Current)
        return true;

    std::vector<NodeId> steps;
    if (!CollectPath(destination, steps))
        return false;

    std::size_t done = 0;
    bool arrived = false;
    try
    {
        while (done < steps.size() && ReplayStep(steps[done], stepReplayed) != ReplayResult::Refused)
            ++done;
        arrived = done == steps.size();
        while (!arrived && done > 0 && ReplayStep(steps[done - 1], stepReplayed) != ReplayResult::Refused)
            --done;
    }
    catch (...)
    {
        // With the step that threw, because the exception can come after its change.
        steps.resize(done + 1);
        FinishReplay(steps);
        throw;
    }
    steps.resize(done);
    FinishReplay(steps);
    if (arrived)
        std::copy_if(steps.begin(), steps.end(), std::back_inserter(m_LastSkipped),
                     [this](NodeId id) { return Find(id)->PassedOver || !Find(id)->GetSkipReason().empty(); });
    return arrived;
}

void HistoryGraph::FinishReplay(const std::vector<NodeId>& steps)
{
    for (NodeId id : steps)
        SetPreferredChild(Find(id)->Parent, id);
    for (NodeId id : steps)
        Find(id)->Command->NotifyReplay();
}

std::vector<std::unique_ptr<IEditorCommand>> HistoryGraph::TakeActiveCommands()
{
    std::vector<std::unique_ptr<IEditorCommand>> commands;
    for (NodeId id : GetAncestors())
        commands.push_back(std::move(FindMutable(id)->Command));
    *this = {};
    return commands;
}

bool HistoryGraph::CollectPath(NodeId destination, std::vector<NodeId>& steps) const
{
    steps.clear();
    if (destination == m_Current)
        return true;
    if (destination != m_Root && !Find(destination))
        return false;

    std::vector<NodeId> forwards;
    NodeId left = m_Current;
    NodeId right = destination;
    // Parents precede their children because node IDs are never reused.
    while (left != right)
    {
        if (left > right)
        {
            steps.push_back(left);
            left = Find(left)->Parent;
        }
        else
        {
            forwards.push_back(right);
            right = Find(right)->Parent;
        }
    }
    steps.insert(steps.end(), forwards.rbegin(), forwards.rend());
    return true;
}

HistoryGraph::Node* HistoryGraph::FindMutable(NodeId id)
{
    return const_cast<Node*>(Find(id));
}

HistoryGraph::NodeId HistoryGraph::PreferredChild(NodeId id) const
{
    const Node* node = Find(id);
    return node ? node->PreferredChild : m_RootPreferredChild;
}

void HistoryGraph::SetPreferredChild(NodeId id, NodeId child)
{
    if (Node* node = FindMutable(id))
        node->PreferredChild = child;
    else
        m_RootPreferredChild = child;
}

bool HistoryGraph::ExceedsBudget(std::size_t maxCount, std::size_t maxBytes) const
{
    if (maxCount != 0 && m_Nodes.size() > maxCount)
        return true;
    return maxBytes != 0 && m_TotalMemoryBytes > maxBytes && m_Nodes.size() > 1;
}

void HistoryGraph::Trim(std::size_t maxCount, std::size_t maxBytes)
{
    while (ExceedsBudget(maxCount, maxBytes) && RemoveOldestBranchEnd())
    {
    }
    while (ExceedsBudget(maxCount, maxBytes))
        MoveRootToOldestRevision();
}

bool HistoryGraph::RemoveOldestBranchEnd()
{
    // Every revision before the current one on its path has a child, so a childless one is off the path.
    const auto end = std::find_if(m_Nodes.begin(), m_Nodes.end(), [this](const Node& node)
                                  { return node.PreferredChild == 0 && node.Id != m_Current; });
    if (end == m_Nodes.end())
        return false;
    const NodeId parent = end->Parent;
    const bool preferred = PreferredChild(parent) == end->Id;
    m_TotalMemoryBytes -= end->MemoryBytes;
    m_Nodes.erase(end);
    if (preferred)
        SetPreferredChild(parent, NewestChild(parent));
    return true;
}

void HistoryGraph::MoveRootToOldestRevision()
{
    assert(m_Nodes.size() > 1 && m_Nodes.front().Parent == m_Root && "the newest revision stays");
    const Node& oldest = m_Nodes.front();
    for (const void* document : oldest.Documents)
        m_RootDocumentRevisions.InsertOrAssign(document, oldest.Id);
    m_RootPreferredChild = oldest.PreferredChild;
    m_Root = oldest.Id;
    m_TotalMemoryBytes -= oldest.MemoryBytes;
    m_Nodes.erase(m_Nodes.begin());
}

HistoryGraph::NodeId HistoryGraph::NewestChild(NodeId parent) const
{
    for (auto node = m_Nodes.rbegin(); node != m_Nodes.rend(); ++node)
        if (node->Parent == parent)
            return node->Id;
    return 0;
}

} // namespace GameEngine::Editor
