#pragma once

#include "Core/CpuProfiler.h"
#include "Events/Event.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/ScopedValue.h"
#include "UndoRedo/HeldGesture.h"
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
#include <new>
#include <optional>
#include <string>
#include <string_view>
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
        // InteractiveEdit::CommitSave wrote the target.
        bool Saved = false;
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
    /// The revision of a SavedRevision whose document has a change that no save wrote and no revision holds.
    static constexpr NodeId kNoRevision = std::numeric_limits<NodeId>::max();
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
    bool CanRedo() const { return !HasPendingCommand() && !HasPendingEdit() && m_Graph.GetRedoRevision() != 0; }
    /// The revisions from the root to the current revision, and a pending command. An open drag is not counted.
    std::size_t GetUndoCount() const { return m_Graph.GetAncestors().size() + (HasPendingCommand() ? 1u : 0u); }
    std::size_t GetRedoCount() const { return m_Graph.GetFuture().size(); }
    /// The id of the pending command, or of the revision Undo reverts next; 0 for none. An open drag is not counted.
    NodeId GetNewestStepId() const { return HasPendingCommand() ? m_PendingCommandId : m_Graph.GetUndoRevision(); }
    NodeId GetCurrentNodeId() const { return m_Graph.GetCurrent(); }
    NodeId GetRootNodeId() const { return m_Graph.GetRoot(); }
    /// The newest revision of every branch. A revision that is made later has a greater id.
    NodeId GetNewestNodeId() const
    {
        const auto& nodes = m_Graph.GetNodes();
        return nodes.empty() ? m_Graph.GetRoot() : nodes.back().Id;
    }
    /// Every recorded revision of every branch, in the order they were made. A pending action is not in it.
    const std::vector<HistoryGraph::Node>& GetHistoryNodes() const { return m_Graph.GetNodes(); }
    /// The revision with `id`; null for the root and for an id the history does not hold. An id is never reused and
    /// stays the same through Undo, Redo, Checkout and DetachHistory.
    const HistoryGraph::Node* FindHistoryNode(NodeId id) const { return m_Graph.Find(id); }
    /// True when an Undo takes back `command` next, alone or with the other commands of its step.
    bool IsNewestStep(const IEditorCommand& command) const
    {
        return !HasPendingCommand() && !HasPendingEdit() && m_Graph.IsAt(command);
    }
    /// The applied revisions, from the oldest to the current one.
    std::vector<NodeId> GetUndoPath() const { return m_Graph.GetAncestors(); }
    /// The revisions Redo applies one by one from the current revision, along the branch visited last.
    std::vector<NodeId> GetRedoPath() const { return m_Graph.GetFuture(); }
    /// The Number of the next revision: the pending action's when it is recorded.
    std::size_t GetNextStepNumber() const { return m_Graph.GetNextNumber(); }
    /// What the last Undo, Redo, Checkout or settle could not do, and why. Empty after a success.
    const std::string& GetLastError() const { return m_LastError; }

    enum class ReplayKind : uint8_t
    {
        Undo,
        Redo,
        Checkout
    };
    /// An Undo, Redo or Checkout that kept the current revision, because a document holds a change from outside the
    /// history that the step would take away (HistoryReplayScope::Ask), or for a cause that the user must remove
    /// first (HistoryReplayScope::ExplainRefusal).
    struct ReplayRefusal
    {
        NodeId Start = 0;
        NodeId Destination = 0;
        ReplayKind Kind = ReplayKind::Checkout;
        std::vector<ChangedSinceStep> Changes; // empty for such a cause
        std::string Text;                      // what happened, for the user
        std::string AnywayLabel;               // of the button that calls ReplayAnyway; empty for no button
        std::string AnywayTooltip;             // what that button does, and how to take it back
    };
    /// The last Undo, Redo or Checkout, when it was refused so.
    const std::optional<ReplayRefusal>& GetRefusal() const { return m_Refusal; }
    /// Fires after such a replay.
    Event<const ReplayRefusal&>& ReplayRefused() { return m_ReplayRefused; }
    /// Goes to the destination of `refusal` and takes its changes away; the way back brings them back. False
    /// when a document has a newer change, which refuses again, and when the history is not at the start any more; the
    /// reason is in GetLastError.
    bool ReplayAnyway(const ReplayRefusal& refusal);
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
    /// True when Clear would remove more than the applied steps of `document`: work of another panel, the content of a
    /// file, or undone steps. An open interactive edit does not count.
    bool HoldsWorkOutside(const void* document) const
    {
        const bool pendingOutside = HasPendingCommand() && (!m_PendingCommandDocuments.Contains(document) ||
                                                            m_PendingCommand->HoldsFileContent());
        return pendingOutside || m_Graph.HoldsWorkOutside(document);
    }
    /// Ties a synchronous, recorded change to the document it changes. False when no recorded action
    /// runs now: the caller then treats the change as one the history does not hold.
    bool MarkDocumentChanged(const void* document)
    {
        if (!document || !HistoryMutationScope::IsActiveFor(this) || HistoryMutationScope::IsRestoringFor(this))
            return false;
        return AddDocumentToChange(document, m_AnnouncedEntryId.value_or(0));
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
    /// The type name of the pending command; null for none and for an open drag.
    const char* GetPendingTypeName() const { return HasPendingCommand() ? m_PendingCommand->GetTypeName() : nullptr; }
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
        const auto* node = CanRedo() ? m_Graph.Find(m_Graph.GetRedoRevision()) : nullptr;
        return node ? StepTitle{node->Number, node->GetTitle()} : StepTitle{};
    }

    /// Fires after every change to the revisions, the current revision or the pending action.
    Event<>& HistoryChanged() { return m_HistoryChanged; }
    /// The number of times HistoryChanged fired. A reader that polls compares it and reads the steps only when it moves.
    std::uint64_t GetChangeCount() const { return m_ChangeCount; }

    /// Fires in a Checkout after each step, before the next one runs. A document makes the references that the step
    /// brought back valid here, as it does in HistoryChanged after one Undo. GetCurrentNodeId is the revision that the
    /// step reached. A listener records no edit.
    Event<>& StepReplayed() { return m_StepReplayed; }

    /// Shows the user a sentence after an Undo, a Redo or a Checkout that moved past a target with a reason of its own
    /// (IEditorCommand::GetSkipReason): the key press seems to do nothing then.
    void SetSkippedStepNotice(std::function<void(const std::string& sentence)> show)
    {
        m_ShowSkippedStep = std::move(show);
    }

    /// Runs before BeginInteractiveEdit, or before Execute, CommitAlreadyApplied, CommitJoiningTop,
    /// Undo, Redo, or Checkout when at least one affected step is not a selection step.
    /// The editor drains a deferred scene build here so no step records or restores unresolved entities.
    void SetBeforeMutation(std::function<void()> callback) { m_BeforeMutation = std::move(callback); }

    // The revision of the interactive edit that announces its Commit or Cancel now; 0 when no revision
    // holds the edit (no change, cancelled, in a compound) and while Execute, Undo, Redo or Checkout runs.
    // Empty at every other time: a change announced then is not in the undo history.
    std::optional<NodeId> GetAnnouncedEditEntryId() const { return m_AnnouncedEntryId; }

    /// Ends the open held gesture, if any: its end function records its step. Call before a save, because a save can
    /// give the target of the gesture another file.
    void EndHeldGesture()
    {
        const std::shared_ptr<HeldGesture::State> gesture = std::exchange(m_HeldGesture, nullptr);
        if (!gesture || !gesture->Open)
            return;
        gesture->Open = false;
        gesture->End();
    }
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
        MakeRoomForStep(); // before the command moves: it stays the pending one without memory
        auto command = std::move(m_PendingCommand);
        auto documents = std::move(m_PendingCommandDocuments);
        m_PendingCommandDocuments.Clear();
        const NodeId id = std::exchange(m_PendingCommandId, 0);
        if (!command->IsNoOp())
            CommitInternal(std::move(command), id, std::move(documents));
        else
            NotifyHistoryChanged();
    }
    /// Takes the revisions and the save marks out. A held gesture ends and an open drag records first, so their
    /// steps go with the revisions. A document saved at the current revision stays saved at the start of the empty
    /// history left behind, as Clear keeps it.
    History DetachHistory()
    {
        EndHeldGesture();
        CommitPendingEdit();
        History result{std::move(m_Graph), m_SavedRevisions};
        for (auto& [document, saved] : m_SavedRevisions)
        {
            const bool atSaved = saved.Scope == RevisionScope::Document
                ? saved.Revision == result.Graph.GetDocumentRevision(document)
                : saved.Revision == result.Graph.GetCurrent();
            saved.Revision = atSaved ? 0 : kNoRevision;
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
        m_NextEntryId = std::max(m_NextEntryId, GetNewestNodeId() + 1);
        NotifyHistoryChanged();
    }
    /// Removes every revision of every branch. A document saved at the current revision stays saved.
    void Clear()
    {
        m_LastError.clear();
        for (auto& [document, saved] : m_SavedRevisions)
            saved.Revision = IsAtSavedRevision(document) ? 0 : kNoRevision;
        DiscardPendingEdit();
        m_Graph = {};
        m_CompoundStack.clear();
        NotifyHistoryChanged();
    }
    void Execute(std::unique_ptr<IEditorCommand> command)
    {
        if (!command || m_Replaying)
            return;
        CommitPendingEdit();
        if (!IsSelectionStepTypeName(command->GetTypeName()))
            FireBeforeMutation();
        // What is committed while the command runs (the records its announcements write) joins the command's step.
        // The command is the first there: an undo reverts what it caused before the command itself.
        IEditorCommand& running = *command;
        auto step = std::make_unique<CompoundHistoryCommand>(command->GetName());
        step->Add(std::move(command));
        PendingCompound done;
        try
        {
            RunningStep runningStep(*this, std::move(step));
            {
                const HistoryMutationScope mutationScope(this);
                AnnounceWithEntry(0, [&running]() { running.Do(); });
            }
            done = runningStep.Take();
        }
        catch (...)
        {
            // The unwinding ended the step before this handler, so a command can still see the exception when it goes.
            NotifyHistoryChanged();
            throw;
        }
        command = CompoundHistoryCommand::Unwrap(std::move(done.Command));
        if (command->IsNoOp())
        {
            NotifyHistoryChanged();
            return;
        }
        CommitInternal(std::move(command), 0, std::move(done.Documents));
    }

    // True when a command can join the newest revision: a revision is current, it has no later
    // revision on any branch, and no compound or pending command is open.
    bool CanJoinTop() const
    {
        return m_Graph.GetUndoRevision() != 0 && m_Graph.GetRedoRevision() == 0 && m_CompoundStack.empty() &&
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
        const bool isSelection = IsSelectionStepTypeName(command->GetTypeName());
        RunChange(isSelection,
                  [&]
                  {
                      if (!isSelection)
                          FireBeforeMutation();
                      m_Graph.JoinCurrent(std::move(command), m_Config.maxUndo, m_Config.maxUndoBytes);
                  });
        NotifyHistoryChanged();
    }

    /// Records `command`, already applied to the world. `notify` announces the write while the
    /// command is the pending action, so the documents it changes join its revision. A command that
    /// is continuous stays pending, and the next command that it can merge with joins it.
    void CommitAlreadyApplied(std::unique_ptr<IEditorCommand> command, const std::function<void()>& notify = {})
    {
        if (!command || m_Replaying)
            return;
        const bool isSelection = IsSelectionStepTypeName(command->GetTypeName());
        bool isPending = true;
        RunChange(isSelection,
                  [&]
                  {
                      if (!m_PendingCommand || !m_PendingCommand->CanMergeWith(*command) ||
                          !m_PendingCommand->MergeWith(*command))
                      {
                          CommitPendingEdit();
                          if (!isSelection)
                              FireBeforeMutation();
                          m_PendingCommandId = m_NextEntryId++;
                          isPending = command->IsContinuous();
                          m_PendingCommand = std::move(command);
                      }
                      if (!notify)
                          return;
                      const HistoryMutationScope mutationScope(this);
                      notify();
                  });
        if (isPending)
            NotifyHistoryChanged();
        else
            CommitPendingEdit();
    }
    /// Moves to `destination` on any branch: undoes back to the common ancestor, then redoes forward. A step whose
    /// target is gone is passed over and logged. A refused write restores the revision that the checkout started from,
    /// or stops at the step that refuses the way back; the reason is in GetLastError. `consent` is what the replay may
    /// take away, and `kind` what the user asked for, for the text of a refusal.
    bool Checkout(NodeId destination, ReplayConsent consent = {}, ReplayKind kind = ReplayKind::Checkout)
    {
        if (m_Replaying)
            return false;
        EndHeldGesture();
        CommitPendingEdit();
        const bool isSelection = !m_Graph.CheckoutHasNonSelectionStep(destination);
        if (!isSelection)
            FireBeforeMutation();
        const NodeId start = m_Graph.GetCurrent();
        bool success = false;
        Replay(isSelection, std::move(consent),
               [this, destination, &success]()
               { success = m_Graph.Checkout(destination, [this] { m_StepReplayed.Invoke(); }); });
        EndReplay(success, start, destination, kind);
        return success;
    }
    /// One step back. False when there is none and when the step was refused; the reason is then in GetLastError.
    bool Undo(ReplayConsent consent = {})
    {
        if (m_Replaying)
            return false;
        EndHeldGesture();
        CommitPendingEdit();
        if (m_Graph.GetCurrent() == m_Graph.GetRoot())
            return false;
        const HistoryGraph::Node* current = m_Graph.Find(m_Graph.GetCurrent());
        const bool isSelection = !current || IsSelectionStepTypeName(current->GetTypeName());
        if (!isSelection)
            FireBeforeMutation();
        const NodeId start = m_Graph.GetCurrent();
        const NodeId destination = m_Graph.Find(start)->Parent;
        bool success = false;
        Replay(isSelection, std::move(consent), [this, &success]() { success = m_Graph.Undo(); });
        EndReplay(success, start, destination, ReplayKind::Undo);
        return success;
    }
    /// One step forward, along the branch visited last. False as for Undo.
    bool Redo(ReplayConsent consent = {})
    {
        if (m_Replaying)
            return false;
        EndHeldGesture();
        CommitPendingEdit();
        const HistoryGraph::Node* next = m_Graph.Find(m_Graph.GetRedoRevision());
        if (!next)
            return false;
        const NodeId destination = next->Id;
        const bool isSelection = IsSelectionStepTypeName(next->GetTypeName());
        if (!isSelection)
            FireBeforeMutation();
        const NodeId start = m_Graph.GetCurrent();
        bool success = false;
        Replay(isSelection, std::move(consent), [this, &success]() { success = m_Graph.Redo(); });
        EndReplay(success, start, destination, ReplayKind::Redo);
        return success;
    }

    // --- Compound commands -------------------------------------------------

    void BeginCompound(std::string name)
    {
        CommitPendingEdit();
        OpenCompound(std::make_unique<CompoundHistoryCommand>(std::move(name)));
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

        // True after the history ended this edit: Stop, a save, an undo or the next edit recorded it, or a clear of the
        // history dropped it. The drag that owns it must write no more, because no step would hold what it writes.
        bool HasEndedEarly() const { return m_Edit && !m_Edit->Active; }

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

        /// Ends an edit of a file with `save`, which writes the file, and records what it wrote as one step. The step
        /// starts at the file as it is now, so what another program wrote since the edit began is no part of it. A file
        /// that does not read now gives no start, and then the save is no step. When `save` gives false, the edit is
        /// cancelled. Without an edit this only runs `save`. Returns what `save` gave.
        template <typename SaveFn>
        bool CommitSave(SaveFn&& save)
        {
            // The edit that is open until now ends here without a step (FinishEdit).
            if (m_Edit)
                *this = m_Service->BeginInteractiveEdit(m_Edit->Name, m_Edit->Target);
            const bool saved = save();
            if (!saved)
                Cancel();
            else if (m_Edit)
            {
                m_Edit->Saved = true;
                Commit();
            }
            return saved;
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

    /// Opens the held gesture of a tool that records its step when the gesture ends (a brush stroke). `end` ends the
    /// gesture and records its step: Undo, Redo, Checkout and DetachHistory call it first, so they move from that step,
    /// or take it with the detached history. A save of a scene calls it too (EndHeldGesture). A gesture
    /// that is still open ends before the next one opens.
    HeldGesture OpenHeldGesture(std::function<void()> end, GestureHold hold = GestureHold::Hand)
    {
        EndHeldGesture();
        m_HeldGesture = std::make_shared<HeldGesture::State>();
        m_HeldGesture->End = std::move(end);
        m_HeldGesture->Hold = hold;
        return HeldGesture(m_HeldGesture);
    }

    /// True while the user holds a gesture that OpenHeldGesture opened, such as a brush stroke. A dialog would end it. False
    /// for a tool that only stays open (GestureHold::OpenTool).
    bool HasHeldGesture() const
    {
        return m_HeldGesture && m_HeldGesture->Open && m_HeldGesture->Hold == GestureHold::Hand;
    }

private:
    // Drops the pending action without a revision.
    void DiscardPendingEdit()
    {
        if (m_Pending)
            m_Pending->Active = false;
        m_Pending.reset();
        m_PendingCommand.reset();
        m_PendingCommandDocuments.Clear();
        m_PendingCommandId = 0;
    }

    // Runs `announce` with `entryId` as GetAnnouncedEditEntryId, then gives back the value from before.
    // An announcement made inside `announce` sets its own entry the same way.
    template <typename Announce>
    void AnnounceWithEntry(NodeId entryId, const Announce& announce)
    {
        const ScopedValue<std::optional<NodeId>> announcedEntry(m_AnnouncedEntryId, entryId);
        announce();
    }
    // Adds `document` to the change that the history takes now: the open drag, the compound, the pending command or the
    // revision `entry`, 0 for none. False when there is no such change.
    bool AddDocumentToChange(const void* document, NodeId entry)
    {
        if (m_Pending && m_Pending->Active)
            m_Pending->Documents.Insert(document);
        else if (!m_CompoundStack.empty())
            m_CompoundStack.back().Documents.Insert(document);
        else if (m_PendingCommand)
            m_PendingCommandDocuments.Insert(document);
        else if (entry != 0)
            m_Graph.AddDocument(entry, document);
        else
            return false;
        return true;
    }
    // After an exception the history cannot say which document has a change: a command throws between its write and its
    // announcement, or a listener throws before the one that names the document. So each document counts as unsaved.
    void CountDocumentsAsUnsaved()
    {
        for (auto& [document, saved] : m_SavedRevisions)
            saved.Revision = kNoRevision;
    }
    // The step of a change can stay without its document after an exception. It then changes each document, so a save
    // and an undo of the step do not leave a document as saved. `entry` is the step's revision, 0 for none.
    void AddEachDocumentToChange(NodeId entry)
    {
        try
        {
            for (const auto& [document, saved] : m_SavedRevisions)
                AddDocumentToChange(document, entry);
        }
        catch (const std::bad_alloc&)
        {
            // The documents count as unsaved now without this too, and the exception of the change goes on.
        }
    }
    // Runs a part of a change until the history has its documents. An exception ends the change, and the listeners of
    // the history hear that the documents count as unsaved. A selection step changes no document.
    template <typename Change>
    void RunChange(bool isSelection, const Change& change)
    {
        const NodeId newest = GetNewestNodeId();
        try
        {
            change();
        }
        catch (...)
        {
            if (!isSelection)
            {
                AddEachDocumentToChange(GetNewestNodeId() == newest ? 0 : GetNewestNodeId());
                CountDocumentsAsUnsaved();
            }
            NotifyHistoryChanged();
            throw;
        }
    }
    // A command can throw std::bad_alloc: its step then stays current, and the history goes on from there.
    template <typename Traverse>
    void Replay(bool isSelection, ReplayConsent consent, const Traverse& traverse)
    {
        m_Refusal.reset();
        m_StoppingChanges.clear();
        m_StoppingReason.clear();
        RunChange(isSelection,
                  [&]
                  {
                      const HistoryReplayScope replayScope(std::move(consent));
                      const HistoryMutationScope mutationScope(this, HistoryMutationScope::Phase::Restore);
                      const ScopedValue<bool> replaying(m_Replaying, true);
                      AnnounceWithEntry(0, traverse);
                      m_StoppingChanges = replayScope.GetStoppingChanges();
                      m_StoppingReason = replayScope.GetReason();
                  });
    }
    // Ends `edit`: records it when its target changed, then announces the commit.
    // Takes `edit` by value: the caller may pass m_Pending, which this resets.
    void FinishEdit(std::shared_ptr<PendingEdit> edit)
    {
        if (!edit->Active)
            return;
        RunChange(false, [&] { RecordEdit(edit); });
        NotifyHistoryChanged();
    }
    void RecordEdit(const std::shared_ptr<PendingEdit>& edit)
    {
        edit->Active = false;
        if (m_Pending == edit)
            m_Pending.reset();
        // Without a save of its own, the edit changed nothing in the file: a change of it is from another program.
        if (edit->Target.CanChangeOutsideTheEditor() && !edit->Saved)
            return;
        const bool changesRows = edit->Target.Settle();
        SnapshotTarget::Snapshot after;
        if (!edit->Target.Capture(after))
        {
            m_LastError = "Could not record \"" + edit->Name + "\": an entity or asset it changes no longer exists.";
            return;
        }
        const bool changed = !edit->Target.Equal(edit->Before, after);
        NodeId entry = 0;
        if (changed)
            entry = CommitInternal(std::make_unique<HistorySnapshotCommand>(edit->Name, edit->Target,
                                                                            std::move(edit->Before), std::move(after)),
                                   edit->Id, std::move(edit->Documents));
        const HistoryMutationScope mutationScope(
            this, changed ? HistoryMutationScope::Phase::Edit : HistoryMutationScope::Phase::Restore);
        AnnounceWithEntry(entry, [&edit]() { edit->Target.Notify(EditChangeKind::Commit); });
        if (changesRows)
            edit->Target.Notify(EditChangeKind::InspectorRebuild);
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
    // The step of a running command, on the compound stack. An exception of the command takes it off again with what
    // the command opened, so the next step goes into the history.
    class RunningStep
    {
    public:
        RunningStep(UndoRedoService& service, std::unique_ptr<CompoundHistoryCommand> step)
            : m_Service(service), m_Depth(service.m_CompoundStack.size()),
              m_IsSelection(IsSelectionStepTypeName(step->GetTypeName()))
        {
            service.OpenCompound(std::move(step));
        }
        // Each document counts as unsaved, but not after a selection step that named none.
        ~RunningStep()
        {
            if (m_IsTaken)
                return;
            auto& stack = m_Service.m_CompoundStack;
            for (; stack.size() > m_Depth; stack.pop_back())
                m_IsSelection = m_IsSelection && stack.back().Documents.Empty();
            if (!m_IsSelection)
                m_Service.CountDocumentsAsUnsaved();
        }
        RunningStep(const RunningStep&) = delete;
        RunningStep& operator=(const RunningStep&) = delete;

        // After the command. Nothing from here to the commit needs memory.
        PendingCompound Take()
        {
            m_IsTaken = true;
            auto& stack = m_Service.m_CompoundStack;
            // A listener leaves a compound open when a guard of the UI stops its exception. It joins this step.
            while (stack.size() > m_Depth + 1)
            {
                PendingCompound left = std::move(stack.back());
                stack.pop_back();
                if (!left.Command->Empty())
                    stack.back().Command->Add(std::move(left.Command));
                m_Service.AddDocuments(left.Documents);
            }
            PendingCompound step = std::move(stack.back());
            stack.pop_back();
            return step;
        }

    private:
        UndoRedoService& m_Service;
        std::size_t m_Depth;
        bool m_IsSelection;
        bool m_IsTaken = false;
    };
    // The open compound changes `documents`. Without memory for that they count as unsaved, and the step stays.
    void AddDocuments(const FlatSet<const void*>& documents)
    {
        try
        {
            for (const void* document : documents)
                m_CompoundStack.back().Documents.Insert(document);
        }
        catch (const std::bad_alloc&)
        {
            for (const void* document : documents)
                if (SavedRevision* saved = m_SavedRevisions.Find(document))
                    saved->Revision = kNoRevision;
        }
    }
    // The room for the compound's own step comes first: a change that is made while it is open always gets its step.
    void OpenCompound(std::unique_ptr<CompoundHistoryCommand> compound)
    {
        MakeRoomForStep();
        m_CompoundStack.push_back({std::move(compound), {}});
    }
    // The next CommitInternal then holds its command before it needs memory.
    void MakeRoomForStep()
    {
        if (m_CompoundStack.empty())
            m_Graph.MakeRoom();
        else
            m_CompoundStack.back().Command->MakeRoom();
    }
    // Adds `command` to the open compound, or as a revision after the current one. Returns the
    // revision's id; 0 inside a compound.
    NodeId CommitInternal(std::unique_ptr<IEditorCommand> command, NodeId id, FlatSet<const void*> documents)
    {
        NodeId entry = 0;
        if (!m_CompoundStack.empty())
        {
            m_CompoundStack.back().Command->Add(std::move(command));
            AddDocuments(documents);
        }
        else
        {
            entry = id ? id : m_NextEntryId++;
            m_Graph.Append(entry, std::move(command), m_Config.maxUndo, m_Config.maxUndoBytes, std::move(documents));
        }
        NotifyHistoryChanged();
        return entry;
    }
    // Logs the steps that the last replay, which `verb` names, passed over or skipped a part of, and shows the user the
    // ones with a reason.
    void ReportSkippedSteps(std::string_view verb);
    // Tells the user and the listeners how the replay from `start` to `destination` ended.
    void EndReplay(bool success, NodeId start, NodeId destination, ReplayKind kind);
    void NotifyHistoryChanged()
    {
        ++m_ChangeCount;
        m_HistoryChanged.Invoke();
    }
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
    std::shared_ptr<HeldGesture::State> m_HeldGesture;
    std::optional<NodeId> m_AnnouncedEntryId;
    bool m_Replaying = false;
    std::function<void()> m_BeforeMutation;
    std::string m_LastError;
    // Of the replay that runs or ran last, as HistoryReplayScope tells them.
    std::vector<ChangedSinceStep> m_StoppingChanges;
    std::string m_StoppingReason;
    std::optional<ReplayRefusal> m_Refusal;
    Event<const ReplayRefusal&> m_ReplayRefused;
    Event<> m_HistoryChanged;
    std::uint64_t m_ChangeCount = 0;
    Event<> m_StepReplayed;
    std::function<void(const std::string&)> m_ShowSkippedStep;
};
} // namespace GameEngine::Editor
