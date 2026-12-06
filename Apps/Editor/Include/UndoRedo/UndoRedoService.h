#pragma once

#include "Core/CpuProfiler.h"
#include "Events/Event.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "UndoRedo/History/CompoundHistoryCommand.h"
#include "UndoRedo/History/HistoryGraph.h"
#include "UndoRedo/History/HistoryMutationScope.h"
#include "UndoRedo/History/HistoryReplayScope.h"
#include "UndoRedo/History/HistorySnapshotCommand.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor
{
/// The editor's undo history: a graph of revisions. An edit after an undo starts a new branch and keeps
/// the old one; redo follows the branch visited last. A drag is one revision, recorded when it ends; a
/// continuous command (IsContinuous) stays pending until a different action starts.
class UndoRedoService
{
    // The open interactive edit: the drag or scrub between BeginInteractiveEdit and its Commit or Cancel.
    struct PendingEdit
    {
        std::uint64_t Id = 0;
        std::string Name;
        HistorySnapshotTarget Target;
        HistorySnapshotTarget::Snapshot Before;
        bool Active = true;
        bool Previewed = false;
        FlatSet<const void*> Documents;
    };

    struct PendingCompound
    {
        std::unique_ptr<CompoundHistoryCommand> Command;
        FlatSet<const void*> Documents;
    };

public:
    using SnapshotTarget = HistorySnapshotTarget;
    using NodeId = HistoryGraph::NodeId;
    /// History: a document is saved at one revision of the whole history. Document: a document is
    /// saved at the last revision that changed it, so revisions of other documents keep it saved.
    enum class RevisionScope
    {
        History,
        Document
    };
    struct SavedRevision
    {
        NodeId Revision = 0;
        RevisionScope Scope = RevisionScope::History;
    };
    /// Default byte limit (256 MiB) on the step state retained across all branches of the undo history.
    static constexpr std::size_t kDefaultMaxUndoBytes = std::size_t{256} * 1024u * 1024u;
    struct Config
    {
        // The most revisions the graph keeps, over all branches. 0 keeps every revision.
        std::size_t maxUndo = 1024;
        // The most bytes of step state the graph keeps, over all branches. 0 keeps every revision.
        std::size_t maxUndoBytes = kDefaultMaxUndoBytes;
    };
    /// The revisions and the save marks, for Play Mode isolation and tools.
    struct History
    {
        HistoryGraph Graph;
        FlatMap<const void*, SavedRevision> SavedRevisions;
    };

    UndoRedoService() = default;
    explicit UndoRedoService(Config config) : m_Config(config) {}
    UndoRedoService(const UndoRedoService&) = delete;
    UndoRedoService& operator=(const UndoRedoService&) = delete;
    ~UndoRedoService()
    {
        if (m_Pending)
            m_Pending->Active = false;
    }

    bool CanUndo() const { return HasPendingCommand() || HasPendingEdit() || m_Graph.GetCurrent() != m_Graph.GetRoot(); }
    bool CanRedo() const { return !HasPendingCommand() && !HasPendingEdit() && !m_Graph.GetFuture().empty(); }
    /// The revisions from the root to the current revision, and a pending command. An open drag is not counted.
    std::size_t GetUndoCount() const { return m_Graph.GetAncestors().size() + (HasPendingCommand() ? 1u : 0u); }
    std::size_t GetRedoCount() const { return m_Graph.GetFuture().size(); }
    NodeId GetCurrentNodeId() const { return m_Graph.GetCurrent(); }
    NodeId GetRootNodeId() const { return m_Graph.GetRoot(); }
    /// Every recorded revision of every branch, in the order they were made. A pending action is not in it.
    const std::vector<HistoryGraph::Node>& GetHistoryNodes() const { return m_Graph.GetNodes(); }
    /// The revision with `id`; null for the root and for an id the history does not hold.
    const HistoryGraph::Node* FindHistoryNode(NodeId id) const { return m_Graph.Find(id); }
    /// The applied revisions, from the oldest to the current one.
    std::vector<NodeId> GetUndoPath() const { return m_Graph.GetAncestors(); }
    /// The revisions Redo applies one by one from the current revision, along the branch visited last.
    std::vector<NodeId> GetRedoPath() const { return m_Graph.GetFuture(); }
    /// The Number of the next revision: the pending action's when it is recorded.
    std::size_t GetNextStepNumber() const { return m_Graph.GetNextNumber(); }
    /// What the last Undo, Redo, Checkout or settle could not do, and why. Empty after a success.
    const std::string& GetLastError() const { return m_LastError; }
    /// Marks `document` saved now. Document scope ignores revisions that change other documents.
    void MarkSaved(const void* document, RevisionScope scope = RevisionScope::History)
    {
        const NodeId revision =
            scope == RevisionScope::Document ? m_Graph.GetDocumentRevision(document) : GetCurrentNodeId();
        m_SavedRevisions.InsertOrAssign(document, SavedRevision{revision, scope});
    }
    bool IsAtSavedRevision(const void* document) const
    {
        const SavedRevision* saved = m_SavedRevisions.Find(document);
        if (!saved)
            return false;
        if (saved->Scope == RevisionScope::Document)
            return saved->Revision == m_Graph.GetDocumentRevision(document) && !HasPendingDocumentChange(document);
        return saved->Revision == GetCurrentNodeId() && !HasPendingEdit() && !HasPendingCommand();
    }
    /// Ties a synchronous, recorded change to the document it changes. False when no recorded action
    /// runs now: the caller then treats the change as one the history does not hold.
    bool MarkDocumentChanged(const void* document)
    {
        if (!document || !HistoryMutationScope::IsActiveFor(this) || HistoryMutationScope::IsRestoringFor(this))
            return false;
        if (m_Pending && m_Pending->Active)
            m_Pending->Documents.Insert(document);
        else if (!m_CompoundStack.empty())
            m_CompoundStack.back().Documents.Insert(document);
        else if (m_PendingCommand)
            m_PendingCommandDocuments.Insert(document);
        else if (m_AnnouncedEntryId && *m_AnnouncedEntryId != 0)
            m_Graph.AddDocument(*m_AnnouncedEntryId, document);
        else
            return false;
        return true;
    }
    /// An open drag has written a preview.
    bool HasPendingEdit() const { return m_Pending && m_Pending->Active && m_Pending->Previewed; }
    /// An interactive edit (a drag or a scrub) is open: BeginInteractiveEdit returned it and it has not
    /// committed, cancelled or been destroyed.
    bool HasOpenInteractiveEdit() const { return m_Pending && m_Pending->Active; }
    /// The name of the pending command or of the open drag that has written a preview; null for none.
    const char* GetPendingName() const
    {
        return HasPendingCommand() ? m_PendingCommand->GetName() : HasPendingEdit() ? m_Pending->Name.c_str() : nullptr;
    }
    /// The title the pending action's revision gets: the object and what changes. Empty for none.
    std::string GetPendingTitle() const
    {
        if (HasPendingCommand())
            return m_PendingCommand->GetTitle();
        if (!HasPendingEdit())
            return {};
        SnapshotTarget::Snapshot now;
        const std::string title = m_Pending->Target.Capture(now) ? m_Pending->Target.Title(m_Pending->Before, now) : "";
        return title.empty() ? m_Pending->Name : title;
    }
    /// The before and after values of the pending command. Empty for an open drag.
    std::string GetPendingDescription() const
    {
        return HasPendingCommand() ? m_PendingCommand->GetDescription() : std::string{};
    }
    /// The id the pending action's revision gets; 0 for none.
    NodeId GetPendingActionId() const
    {
        return HasPendingCommand() ? m_PendingCommandId : HasPendingEdit() ? m_Pending->Id : 0;
    }
    /// The step that Undo or Redo takes next, as the Undo History panel shows it.
    struct StepTitle
    {
        /// The step's number; 0 when there is no step to take.
        std::size_t Number = 0;
        std::string Title;
    };
    /// The step Undo takes next. A pending action comes first: Undo records it as a step, then undoes it.
    StepTitle GetNextUndoStep() const
    {
        if (GetPendingActionId() != 0)
            return {m_Graph.GetNextNumber(), GetPendingTitle()};
        const auto* node = m_Graph.Find(m_Graph.GetCurrent());
        return node ? StepTitle{node->Number, node->GetTitle()} : StepTitle{};
    }
    /// The step Redo takes next, along the branch visited last.
    StepTitle GetNextRedoStep() const
    {
        const auto* node = CanRedo() ? m_Graph.Find(m_Graph.GetFuture().front()) : nullptr;
        return node ? StepTitle{node->Number, node->GetTitle()} : StepTitle{};
    }

    // A revision's id is never reused and stays the same through Undo, Redo, Checkout and DetachHistory.
    // Index 0 is the oldest revision; the last index is the pending command when there is one.
    // 0 for an index out of range.
    NodeId GetUndoEntryIdAt(std::size_t index) const
    {
        const auto path = m_Graph.GetAncestors();
        if (index < path.size())
            return path[index];
        return index == path.size() && HasPendingCommand() ? m_PendingCommandId : 0;
    }
    // Redo: index 0 = next to redo, along the branch visited last.
    NodeId GetRedoEntryIdAt(std::size_t index) const
    {
        const auto path = m_Graph.GetFuture();
        return index < path.size() ? path[index] : 0;
    }
    const char* GetUndoNameAt(std::size_t index) const
    {
        if (const auto* node = m_Graph.Find(GetUndoEntryIdAt(index)))
            return node->GetName();
        return index == m_Graph.GetAncestors().size() && HasPendingCommand() ? m_PendingCommand->GetName() : nullptr;
    }
    const char* GetRedoNameAt(std::size_t index) const
    {
        const auto* node = m_Graph.Find(GetRedoEntryIdAt(index));
        return node ? node->GetName() : nullptr;
    }
    const char* GetUndoTypeNameAt(std::size_t index) const
    {
        if (const auto* node = m_Graph.Find(GetUndoEntryIdAt(index)))
            return node->GetTypeName();
        return index == m_Graph.GetAncestors().size() && HasPendingCommand() ? m_PendingCommand->GetTypeName() : nullptr;
    }
    const char* GetRedoTypeNameAt(std::size_t index) const
    {
        const auto* node = m_Graph.Find(GetRedoEntryIdAt(index));
        return node ? node->GetTypeName() : nullptr;
    }
    std::chrono::system_clock::time_point GetUndoTimestampAt(std::size_t index) const
    {
        const auto* node = m_Graph.Find(GetUndoEntryIdAt(index));
        return node ? node->Timestamp : std::chrono::system_clock::time_point{};
    }

    /// Fires after every change to the revisions, the current revision or the pending action.
    Event<>& HistoryChanged() { return m_HistoryChanged; }

    // Runs before Execute, CommitAlreadyApplied, Undo, Redo, Checkout and BeginInteractiveEdit capture or
    // apply state. The editor drains a deferred scene build here, so no step records or restores a
    // MeshRenderer whose meshGpuHandleId is still 0.
    void SetBeforeMutation(std::function<void()> callback) { m_BeforeMutation = std::move(callback); }

    // The revision of the interactive edit that announces its Commit or Cancel now; 0 when no revision
    // holds the edit (no change, cancelled, in a compound) and while Execute, Undo, Redo or Checkout runs.
    // Empty at every other time: a change announced then is not in the undo history.
    std::optional<NodeId> GetAnnouncedEditEntryId() const { return m_AnnouncedEntryId; }

    /// Records the pending command or the open drag as a revision. Call before a save, a document
    /// switch or a discrete operation. A drag whose target cannot be read records nothing; the reason
    /// is in GetLastError.
    void CommitPendingEdit()
    {
        m_LastError.clear();
        if (m_Pending)
            FinishEdit(m_Pending);
        if (!m_PendingCommand)
            return;
        auto command = std::move(m_PendingCommand);
        auto documents = std::move(m_PendingCommandDocuments);
        m_PendingCommandDocuments.Clear();
        const NodeId id = std::exchange(m_PendingCommandId, 0);
        if (!command->IsNoOp())
            CommitInternal(std::move(command), id, std::move(documents));
        else
            NotifyHistoryChanged();
    }
    /// Takes the revisions and the save marks out. A document saved at the current revision stays
    /// saved at the start of the empty history left behind, as Clear keeps it.
    History DetachHistory()
    {
        CommitPendingEdit();
        History result{std::move(m_Graph), m_SavedRevisions};
        for (auto& [document, saved] : m_SavedRevisions)
        {
            const bool atSaved = saved.Scope == RevisionScope::Document
                ? saved.Revision == result.Graph.GetDocumentRevision(document)
                : saved.Revision == result.Graph.GetCurrent();
            saved.Revision = atSaved ? 0 : std::numeric_limits<NodeId>::max();
        }
        m_Graph = {};
        m_CompoundStack.clear();
        NotifyHistoryChanged();
        return result;
    }
    void AttachHistory(History&& history)
    {
        Clear();
        m_Graph = std::move(history.Graph);
        m_SavedRevisions = std::move(history.SavedRevisions);
        const auto& nodes = m_Graph.GetNodes();
        const NodeId greatest = nodes.empty() ? m_Graph.GetRoot() : nodes.back().Id;
        m_NextEntryId = std::max(m_NextEntryId, greatest + 1);
        NotifyHistoryChanged();
    }
    /// Removes every revision of every branch. A document saved at the current revision stays saved.
    void Clear()
    {
        m_LastError.clear();
        for (auto& [document, saved] : m_SavedRevisions)
            saved.Revision = IsAtSavedRevision(document) ? 0 : std::numeric_limits<NodeId>::max();
        DiscardPendingEdit();
        m_Graph = {};
        m_CompoundStack.clear();
        NotifyHistoryChanged();
    }
    /// Drops the pending action without a revision. Only for a world that is about to be replaced.
    void DiscardPendingEdit()
    {
        if (m_Pending)
            m_Pending->Active = false;
        m_Pending.reset();
        m_PendingCommand.reset();
        m_PendingCommandDocuments.Clear();
        m_PendingCommandId = 0;
    }
    void Execute(std::unique_ptr<IEditorCommand> command)
    {
        if (!command || m_Replaying)
            return;
        CommitPendingEdit();
        FireBeforeMutation();
        // What is committed while the command runs (the records its announcements write) collects in a compound
        // of the service's own and joins the command's step.
        m_CompoundStack.push_back({std::make_unique<CompoundHistoryCommand>(command->GetName()), {}});
        {
            const HistoryMutationScope mutationScope(this);
            AnnounceWithEntry(0, [&command]() { command->Do(); });
        }
        PendingCompound joined = std::move(m_CompoundStack.back());
        m_CompoundStack.pop_back();
        if (!joined.Command->Empty())
        {
            // The command first: an undo reverts what it caused before the command itself.
            auto step = std::make_unique<CompoundHistoryCommand>(command->GetName());
            step->Add(std::move(command));
            step->Add(std::move(joined.Command));
            command = std::move(step);
        }
        CommitInternal(std::move(command), 0, std::move(joined.Documents));
    }

    // True when a command can join the newest revision: a revision is current, it has no later
    // revision on any branch, and no compound or pending command is open.
    bool CanJoinTop() const
    {
        return m_Graph.GetCurrent() != m_Graph.GetRoot() && m_Graph.GetFuture().empty() && m_CompoundStack.empty() &&
               !m_PendingCommand;
    }

    // True between BeginCompound and its EndCompound: a command committed now joins the compound.
    bool HasOpenCompound() const { return !m_CompoundStack.empty(); }

    // Adds `command`, already applied to the world, to the newest revision, which keeps its name and
    // id: one undo reverts both. For the consequence of an edit that lands a frame after it. Does
    // nothing unless CanJoinTop.
    void CommitJoiningTop(std::unique_ptr<IEditorCommand> command)
    {
        if (!command || !CanJoinTop())
            return;
        FireBeforeMutation();
        m_Graph.JoinCurrent(std::move(command), m_Config.maxUndo, m_Config.maxUndoBytes);
        NotifyHistoryChanged();
    }

    /// Records `command`, already applied to the world. `notify` announces the write while the
    /// command is the pending action, so the documents it changes join its revision. A command that
    /// is continuous stays pending, and the next command that it can merge with joins it.
    void CommitAlreadyApplied(std::unique_ptr<IEditorCommand> command, const std::function<void()>& notify = {})
    {
        if (!command || m_Replaying)
            return;
        if (m_PendingCommand && m_PendingCommand->CanMergeWith(*command) && m_PendingCommand->MergeWith(*command))
        {
            NotifyAlreadyApplied(notify);
            NotifyHistoryChanged();
            return;
        }
        CommitPendingEdit();
        FireBeforeMutation();
        m_PendingCommandId = m_NextEntryId++;
        const bool continuous = command->IsContinuous();
        m_PendingCommand = std::move(command);
        NotifyAlreadyApplied(notify);
        if (!continuous)
            CommitPendingEdit();
        else
            NotifyHistoryChanged();
    }
    /// Moves to `destination` on any branch: undoes back to the common ancestor, then redoes forward.
    /// A step whose target is gone is passed over and logged. A step whose target refuses the
    /// write stops the checkout, which restores the revision it started from; the reason is in GetLastError.
    bool Checkout(NodeId destination)
    {
        if (m_Replaying)
            return false;
        CommitPendingEdit();
        FireBeforeMutation();
        bool success = false;
        Replay([this, destination, &success]() { success = m_Graph.Checkout(destination); });
        if (success)
            ReportPassedOverSteps();
        else
            m_LastError = "Could not go to that step: a change could not be written back. The current step was kept.";
        NotifyHistoryChanged();
        return success;
    }
    void Undo()
    {
        if (m_Replaying)
            return;
        CommitPendingEdit();
        if (m_Graph.GetCurrent() == m_Graph.GetRoot())
            return;
        FireBeforeMutation();
        bool success = false;
        Replay([this, &success]() { success = m_Graph.Undo(); });
        if (success)
            ReportPassedOverSteps();
        else
            m_LastError = "Undo failed: a change could not be written back. The current step was kept.";
        NotifyHistoryChanged();
    }
    void Redo()
    {
        if (m_Replaying)
            return;
        CommitPendingEdit();
        if (m_Graph.GetFuture().empty())
            return;
        FireBeforeMutation();
        bool success = false;
        Replay([this, &success]() { success = m_Graph.Redo(); });
        if (success)
            ReportPassedOverSteps();
        else
            m_LastError = "Redo failed: a change could not be written back. The current step was kept.";
        NotifyHistoryChanged();
    }

    // --- Compound commands -------------------------------------------------

    void BeginCompound(std::string name)
    {
        CommitPendingEdit();
        m_CompoundStack.push_back({std::make_unique<CompoundHistoryCommand>(std::move(name)), {}});
    }
    void EndCompound()
    {
        CommitPendingEdit();
        if (m_CompoundStack.empty())
            return;
        PendingCompound finished = std::move(m_CompoundStack.back());
        m_CompoundStack.pop_back();
        if (!finished.Command->Empty())
            CommitInternal(std::move(finished.Command), 0, std::move(finished.Documents));
    }

    // --- Interactive snapshot edits ---------------------------------------

    class InteractiveEdit
    {
    public:
        InteractiveEdit() = default;
        InteractiveEdit(const InteractiveEdit&) = delete;
        InteractiveEdit& operator=(const InteractiveEdit&) = delete;
        InteractiveEdit(InteractiveEdit&& other) noexcept { *this = std::move(other); }
        InteractiveEdit& operator=(InteractiveEdit&& other) noexcept
        {
            if (this != &other)
            {
                Cancel();
                m_Service = other.m_Service;
                m_Edit = std::move(other.m_Edit);
                other.m_Service = nullptr;
            }
            return *this;
        }
        ~InteractiveEdit() { Cancel(); }

        explicit operator bool() const { return m_Edit && m_Edit->Active; }

        // Apply a live preview update (drag/scrub step). The caller performs the
        // domain-specific mutation; we only emit notifications.
        template <typename ApplyFn>
        void Preview(ApplyFn&& apply)
        {
            GE_CPU_PROFILE_SCOPE("UndoRedo.InteractiveEdit.Preview");
            if (!*this || !m_Edit->Target.IsValid())
                return;
            const auto edit = m_Edit;
            UndoRedoService* service = m_Service;
            const HistoryMutationScope mutationScope(service);
            const bool firstPreview = !edit->Previewed;
            {
                GE_CPU_PROFILE_SCOPE("UndoRedo.InteractiveEdit.Preview.Apply");
                apply();
            }
            edit->Previewed = true;
            {
                GE_CPU_PROFILE_SCOPE("UndoRedo.InteractiveEdit.Preview.Notify");
                edit->Target.Notify(EditChangeKind::Preview);
            }
            if (firstPreview)
                service->NotifyHistoryChanged();
        }

        // Records the edit as one revision when the target differs from its "before" snapshot. Assumes
        // the world is already in the final state (from Preview).
        void Commit()
        {
            if (!*this)
                return;
            const auto edit = std::move(m_Edit);
            m_Service->FinishEdit(edit);
        }

        // Cancel the edit by restoring the captured "before" snapshot.
        void Cancel()
        {
            if (!*this)
            {
                m_Edit.reset();
                return;
            }
            const auto edit = std::move(m_Edit);
            UndoRedoService* service = m_Service;
            edit->Active = false;
            if (service->m_Pending == edit)
                service->m_Pending.reset();
            {
                const HistoryMutationScope mutationScope(service, HistoryMutationScope::Phase::Restore);
                (void)edit->Target.Apply(edit->Before);
                // Use Commit (not UndoRedo) so observers that already show
                // the reverted value via their own updateUI callback don't
                // trigger a redundant full rebuild.
                service->AnnounceWithEntry(0, [&edit]() { edit->Target.Notify(EditChangeKind::Commit); });
            }
            service->NotifyHistoryChanged();
        }

    private:
        friend class UndoRedoService;
        InteractiveEdit(UndoRedoService* service, std::shared_ptr<PendingEdit> edit)
            : m_Service(service), m_Edit(std::move(edit))
        {
        }
        UndoRedoService* m_Service = nullptr;
        std::shared_ptr<PendingEdit> m_Edit;
    };

    /// Opens a drag or a scrub on `target`. It records the open edit before it starts a new one, so
    /// each gesture is its own revision.
    InteractiveEdit BeginInteractiveEdit(std::string name, SnapshotTarget target)
    {
        if (m_Replaying)
            return {};
        // Resolve any in-flight scene build before the "before" snapshot is
        // captured, or a mid-pump edit would bake unresolved components into it.
        FireBeforeMutation();
        CommitPendingEdit();
        SnapshotTarget::Snapshot before;
        if (!target.Capture(before))
            return {};
        m_Pending = std::make_shared<PendingEdit>();
        m_Pending->Id = m_NextEntryId++;
        m_Pending->Name = std::move(name);
        m_Pending->Target = std::move(target);
        m_Pending->Before = std::move(before);
        return InteractiveEdit(this, m_Pending);
    }

private:
    // Runs `announce` with `entryId` as GetAnnouncedEditEntryId, then gives back the value from before.
    // An announcement made inside `announce` sets its own entry the same way.
    template <typename Announce>
    void AnnounceWithEntry(NodeId entryId, const Announce& announce)
    {
        const std::optional<NodeId> outer = m_AnnouncedEntryId;
        m_AnnouncedEntryId = entryId;
        announce();
        m_AnnouncedEntryId = outer;
    }
    template <typename Traverse>
    void Replay(const Traverse& traverse)
    {
        const HistoryReplayScope replayScope;
        const HistoryMutationScope mutationScope(this, HistoryMutationScope::Phase::Restore);
        m_Replaying = true;
        AnnounceWithEntry(0, traverse);
        m_Replaying = false;
    }
    // Ends `edit`: records it when its target changed, then announces the commit.
    // Takes `edit` by value: the caller may pass m_Pending, which this resets.
    void FinishEdit(std::shared_ptr<PendingEdit> edit)
    {
        if (!edit->Active)
            return;
        edit->Active = false;
        if (m_Pending == edit)
            m_Pending.reset();
        SnapshotTarget::Snapshot after;
        if (!edit->Target.Capture(after))
        {
            m_LastError = "Could not record \"" + edit->Name + "\": an entity or asset it changes no longer exists.";
            NotifyHistoryChanged();
            return;
        }
        const bool changed = !edit->Target.Equal(edit->Before, after);
        NodeId entry = 0;
        if (changed)
            entry = CommitInternal(std::make_unique<HistorySnapshotCommand>(edit->Name, edit->Target,
                                                                            std::move(edit->Before), std::move(after)),
                                   edit->Id, std::move(edit->Documents));
        {
            const HistoryMutationScope mutationScope(
                this, changed ? HistoryMutationScope::Phase::Edit : HistoryMutationScope::Phase::Restore);
            AnnounceWithEntry(entry, [&edit]() { edit->Target.Notify(EditChangeKind::Commit); });
        }
        NotifyHistoryChanged();
    }
    void NotifyAlreadyApplied(const std::function<void()>& notify)
    {
        if (!notify)
            return;
        const HistoryMutationScope mutationScope(this);
        notify();
    }
    bool HasPendingDocumentChange(const void* document) const
    {
        if (HasPendingEdit() && m_Pending->Documents.Contains(document))
            return true;
        if (HasPendingCommand() && m_PendingCommandDocuments.Contains(document))
            return true;
        return std::any_of(m_CompoundStack.begin(), m_CompoundStack.end(),
                           [document](const PendingCompound& compound) { return compound.Documents.Contains(document); });
    }
    bool HasPendingCommand() const { return m_PendingCommand && !m_PendingCommand->IsNoOp(); }
    // Adds `command` to the open compound, or as a revision after the current one. Returns the
    // revision's id; 0 inside a compound.
    NodeId CommitInternal(std::unique_ptr<IEditorCommand> command, NodeId id, FlatSet<const void*> documents)
    {
        NodeId entry = 0;
        if (!m_CompoundStack.empty())
        {
            m_CompoundStack.back().Command->Add(std::move(command));
            for (const void* document : documents)
                m_CompoundStack.back().Documents.Insert(document);
        }
        else
        {
            entry = id ? id : m_NextEntryId++;
            m_Graph.Append(entry, std::move(command), m_Config.maxUndo, m_Config.maxUndoBytes, std::move(documents));
        }
        NotifyHistoryChanged();
        return entry;
    }
    // Logs one warning that names the steps the last replay passed over, if any.
    void ReportPassedOverSteps() const;
    void NotifyHistoryChanged() { m_HistoryChanged.Invoke(); }
    void FireBeforeMutation()
    {
        if (m_BeforeMutation)
            m_BeforeMutation();
    }

    Config m_Config{};
    HistoryGraph m_Graph;
    FlatMap<const void*, SavedRevision> m_SavedRevisions;
    NodeId m_NextEntryId = 1;
    std::shared_ptr<PendingEdit> m_Pending;
    std::unique_ptr<IEditorCommand> m_PendingCommand;
    FlatSet<const void*> m_PendingCommandDocuments;
    NodeId m_PendingCommandId = 0;
    std::vector<PendingCompound> m_CompoundStack;
    std::optional<NodeId> m_AnnouncedEntryId;
    bool m_Replaying = false;
    std::function<void()> m_BeforeMutation;
    std::string m_LastError;
    Event<> m_HistoryChanged;
};
} // namespace GameEngine::Editor
