#include "UndoRedo/UndoRedoService.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Types/Color.h"
#include "Panels/Script/ScriptTextEditCommand.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using GameEngine::Editor::EditChangeKind;
using GameEngine::Editor::UndoRedoService;

namespace
{
using Snapshot = UndoRedoService::SnapshotTarget::Snapshot;

// The state of a test target: the value it edits and the switches a test turns on.
struct IntegerState
{
    int* Value = nullptr;
    const bool* RefuseApply = nullptr;
    const bool* RefuseCapture = nullptr;
    UndoRedoService* History = nullptr;
    const void* Document = nullptr;
    const std::function<void(EditChangeKind)>* Observe = nullptr;
};

bool CaptureInteger(const IntegerState& state, Snapshot& bytes)
{
    if (state.RefuseCapture && *state.RefuseCapture)
        return false;
    bytes.resize(sizeof(int));
    std::memcpy(bytes.data(), state.Value, sizeof(int));
    return true;
}

bool ApplyInteger(const IntegerState& state, const Snapshot& bytes)
{
    if ((state.RefuseApply && *state.RefuseApply) || bytes.size() != sizeof(int))
        return false;
    std::memcpy(state.Value, bytes.data(), sizeof(int));
    return true;
}

void NotifyInteger(const IntegerState& state, EditChangeKind kind)
{
    if (state.History && state.Document)
        state.History->MarkDocumentChanged(state.Document);
    if (state.Observe && *state.Observe)
        (*state.Observe)(kind);
}

std::string DescribeInteger(const IntegerState&, const Snapshot& before, const Snapshot& after)
{
    int oldValue = 0;
    int newValue = 0;
    std::memcpy(&oldValue, before.data(), sizeof(oldValue));
    std::memcpy(&newValue, after.data(), sizeof(newValue));
    return std::to_string(oldValue) + " -> " + std::to_string(newValue);
}

UndoRedoService::SnapshotTarget IntegerTarget(IntegerState state)
{
    return UndoRedoService::SnapshotTarget(state, &CaptureInteger, &ApplyInteger, &NotifyInteger);
}

UndoRedoService::SnapshotTarget IntegerTarget(int& value)
{
    return IntegerTarget(IntegerState{&value});
}

UndoRedoService::SnapshotTarget DocumentIntegerTarget(UndoRedoService& history, const void* document, int& value)
{
    IntegerState state{&value};
    state.History = &history;
    state.Document = document;
    return IntegerTarget(state);
}

void SetDocumentValue(UndoRedoService& history, const void* document, int& value, int after)
{
    auto edit = history.BeginInteractiveEdit("Document Value", DocumentIntegerTarget(history, document, value));
    edit.Preview([&value, after] { value = after; });
    edit.Commit();
}

void SetValue(UndoRedoService& history, int& value, int after, const char* name)
{
    auto edit = history.BeginInteractiveEdit(name, IntegerTarget(value));
    edit.Preview([&value, after] { value = after; });
    edit.Commit();
}
} // namespace

TEST(UndoHistory, ReleasingAGestureRecordsItsRevision)
{
    UndoRedoService history;
    int value = 0;
    auto edit = history.BeginInteractiveEdit("Value", IntegerTarget(value));
    edit.Preview([&value] { value = 3; });
    EXPECT_TRUE(history.GetHistoryNodes().empty()) << "a held drag is not a revision yet";
    edit.Commit();
    EXPECT_EQ(history.GetHistoryNodes().size(), 1u);
    EXPECT_EQ(history.GetPendingName(), nullptr);
    history.Undo();
    EXPECT_EQ(value, 0);
    history.Redo();
    EXPECT_EQ(value, 3);
}

TEST(UndoHistory, StartingAnotherActionCommitsBeforeItsCapture)
{
    UndoRedoService history;
    int value = 0;
    auto edit = history.BeginInteractiveEdit("Position", IntegerTarget(value));
    edit.Preview([&value] { value = 3; });
    edit.Commit();
    auto rotation = history.BeginInteractiveEdit("Rotation", IntegerTarget(value));
    EXPECT_EQ(history.GetUndoCount(), 1u);
    rotation.Preview([&value] { value = 7; });
    rotation.Commit();
    history.Undo();
    EXPECT_EQ(value, 3);
    history.Undo();
    EXPECT_EQ(value, 0);
}

TEST(UndoHistory, EachReleasedGestureOnOneTargetIsItsOwnRevision)
{
    UndoRedoService history;
    int value = 0;
    for (int gesture = 1; gesture <= 4; ++gesture)
    {
        auto edit = history.BeginInteractiveEdit("Position", IntegerTarget(value));
        for (int sample = 0; sample < 100; ++sample)
            edit.Preview([&value, gesture, sample] { value = gesture * 100 + sample; });
        edit.Commit();
    }
    EXPECT_EQ(history.GetHistoryNodes().size(), 4u);
    EXPECT_EQ(history.GetUndoCount(), 4u);
    history.Undo();
    EXPECT_EQ(value, 399);
    history.Undo();
    EXPECT_EQ(value, 299);
    history.Undo();
    EXPECT_EQ(value, 199);
    history.Undo();
    EXPECT_EQ(value, 0);
    history.Redo();
    EXPECT_EQ(value, 199);
}

TEST(UndoHistory, AGestureThatEndsAtItsStartValueCreatesNoRevision)
{
    UndoRedoService history;
    int value = 5;
    auto edit = history.BeginInteractiveEdit("Scale", IntegerTarget(value));
    edit.Preview([&value] { value = 10; });
    edit.Preview([&value] { value = 5; });
    edit.Commit();
    EXPECT_FALSE(history.CanUndo());
    EXPECT_TRUE(history.GetHistoryNodes().empty());
}

TEST(UndoHistory, CancelRestoresOnlyItsOwnGesture)
{
    UndoRedoService history;
    int value = 5;
    SetValue(history, value, 10, "Scale");
    auto second = history.BeginInteractiveEdit("Scale", IntegerTarget(value));
    second.Preview([&value] { value = 15; });
    second.Cancel();
    EXPECT_EQ(value, 10);
    EXPECT_EQ(history.GetHistoryNodes().size(), 1u);
}

TEST(UndoHistory, StartingAnotherActionInvalidatesThePreviousHandle)
{
    UndoRedoService history;
    int value = 0;
    auto first = history.BeginInteractiveEdit("Position", IntegerTarget(value));
    first.Preview([&value] { value = 10; });
    auto second = history.BeginInteractiveEdit("Rotation", IntegerTarget(value));
    EXPECT_FALSE(static_cast<bool>(first));
    first.Preview([&value] { value = 999; });
    first.Cancel();
    EXPECT_EQ(value, 10);
    second.Cancel();
    history.Undo();
    EXPECT_EQ(value, 0);
}

TEST(UndoHistory, AnEditMayOutliveItsService)
{
    UndoRedoService::InteractiveEdit edit;
    int value = 0;
    {
        UndoRedoService history;
        edit = history.BeginInteractiveEdit("Value", IntegerTarget(value));
        edit.Preview([&value] { value = 3; });
    }
    EXPECT_FALSE(static_cast<bool>(edit));
    edit.Cancel();
    EXPECT_EQ(value, 3);
}

TEST(UndoHistory, EditingAfterUndoPreservesBothFutures)
{
    UndoRedoService history;
    int value = 0;
    SetValue(history, value, 1, "A");
    const auto fork = history.GetCurrentNodeId();
    SetValue(history, value, 2, "B");
    const auto original = history.GetCurrentNodeId();
    history.Undo();
    SetValue(history, value, 3, "C");
    const auto alternate = history.GetCurrentNodeId();
    EXPECT_EQ(history.GetHistoryNodes().size(), 3u);
    ASSERT_TRUE(history.Checkout(original));
    EXPECT_EQ(value, 2);
    ASSERT_TRUE(history.Checkout(alternate));
    EXPECT_EQ(value, 3);
    ASSERT_TRUE(history.Checkout(fork));
    history.Redo();
    EXPECT_EQ(value, 3);
    history.Redo();
    EXPECT_EQ(value, 3) << "Redo at a leaf must not return to the root";
}

TEST(UndoHistory, ReplayingDoesNotRecordNewCommands)
{
    UndoRedoService history;
    int value = 0;
    const std::function<void(EditChangeKind)> observe = [&history](EditChangeKind kind)
    {
        if (kind == EditChangeKind::UndoRedo)
        {
            EXPECT_FALSE(static_cast<bool>(history.BeginInteractiveEdit("Recursive", {})));
        }
    };
    IntegerState state{&value};
    state.Observe = &observe;
    auto edit = history.BeginInteractiveEdit("Value", IntegerTarget(state));
    edit.Preview([&value] { value = 1; });
    edit.Commit();
    history.Undo();
    history.Redo();
    EXPECT_EQ(history.GetHistoryNodes().size(), 1u);
}

TEST(UndoHistory, FailedUndoDoesNotMoveTheRevision)
{
    UndoRedoService history;
    int value = 0;
    bool refuse = false;
    IntegerState state{&value};
    state.RefuseApply = &refuse;
    auto edit = history.BeginInteractiveEdit("Value", IntegerTarget(state));
    edit.Preview([&value] { value = 1; });
    edit.Commit();
    const auto revision = history.GetCurrentNodeId();
    refuse = true;
    history.Undo();
    EXPECT_EQ(value, 1);
    EXPECT_EQ(history.GetCurrentNodeId(), revision);
    EXPECT_FALSE(history.GetLastError().empty());
    refuse = false;
    history.Undo();
    EXPECT_EQ(value, 0);
    EXPECT_TRUE(history.GetLastError().empty());
}

// A step whose target cannot be read is passed over: the undo moves with no error, the step is
// marked, and a later replay that writes the target clears the mark.
TEST(UndoHistory, AStepWhoseTargetIsGoneIsPassedOverAndMarked)
{
    UndoRedoService history;
    int value = 0;
    bool gone = false;
    IntegerState state{&value};
    state.RefuseApply = &gone;
    state.RefuseCapture = &gone;
    auto edit = history.BeginInteractiveEdit("Value", IntegerTarget(state));
    edit.Preview([&value] { value = 1; });
    edit.Commit();
    const auto step = history.GetCurrentNodeId();
    gone = true;
    history.Undo();
    EXPECT_TRUE(history.GetLastError().empty()) << history.GetLastError();
    EXPECT_EQ(history.GetCurrentNodeId(), history.GetRootNodeId());
    ASSERT_EQ(history.GetHistoryNodes().size(), 1u);
    EXPECT_TRUE(history.GetHistoryNodes().front().PassedOver);
    gone = false;
    history.Redo();
    EXPECT_EQ(history.GetCurrentNodeId(), step);
    EXPECT_FALSE(history.GetHistoryNodes().front().PassedOver);
}

// A step of several edits is passed over only when the target of every edit in it is gone.
TEST(UndoHistory, AStepIsPassedOverOnlyWhenEveryTargetInItIsGone)
{
    UndoRedoService history;
    int kept = 0;
    int lost = 0;
    bool keptGone = false;
    bool lostGone = false;
    history.BeginCompound("Two Values");
    auto keptEdit = history.BeginInteractiveEdit("Kept", IntegerTarget(IntegerState{&kept, &keptGone, &keptGone}));
    keptEdit.Preview([&kept] { kept = 1; });
    keptEdit.Commit();
    auto lostEdit = history.BeginInteractiveEdit("Lost", IntegerTarget(IntegerState{&lost, &lostGone, &lostGone}));
    lostEdit.Preview([&lost] { lost = 1; });
    lostEdit.Commit();
    history.EndCompound();
    ASSERT_EQ(history.GetHistoryNodes().size(), 1u);
    lostGone = true;
    history.Undo();
    EXPECT_EQ(kept, 0);
    EXPECT_FALSE(history.GetHistoryNodes().front().PassedOver);
    keptGone = true;
    history.Redo();
    EXPECT_TRUE(history.GetHistoryNodes().front().PassedOver);
}

TEST(UndoHistory, FailedBranchTraversalRestoresTheStartingState)
{
    UndoRedoService history;
    int value = 0;
    bool refuse = false;
    IntegerState state{&value};
    state.RefuseApply = &refuse;
    auto edit = history.BeginInteractiveEdit("Old branch", IntegerTarget(state));
    edit.Preview([&value] { value = 1; });
    edit.Commit();
    const auto original = history.GetCurrentNodeId();
    history.Undo();
    SetValue(history, value, 2, "New branch");
    SetValue(history, value, 3, "New branch child");
    const auto current = history.GetCurrentNodeId();
    refuse = true;
    EXPECT_FALSE(history.Checkout(original));
    EXPECT_EQ(value, 3);
    EXPECT_EQ(history.GetCurrentNodeId(), current);
    EXPECT_FALSE(history.GetLastError().empty());
}

TEST(UndoHistory, DetachedHistoryPreservesBranchesAndNodeIds)
{
    UndoRedoService history;
    int value = 0;
    SetValue(history, value, 1, "A");
    const auto original = history.GetCurrentNodeId();
    history.Undo();
    SetValue(history, value, 2, "B");
    auto detached = history.DetachHistory();
    EXPECT_TRUE(history.GetHistoryNodes().empty());
    SetValue(history, value, 99, "Play edit");
    history.AttachHistory(std::move(detached));
    value = 2; // Play Mode restores the authored world before attaching its history.
    ASSERT_TRUE(history.Checkout(original));
    EXPECT_EQ(value, 1);
    EXPECT_EQ(history.GetHistoryNodes().size(), 2u);
}

TEST(UndoHistory, RetentionKeepsEveryRemainingRevisionReachable)
{
    UndoRedoService history({3});
    int value = 0;
    SetValue(history, value, 1, "A");
    SetValue(history, value, 2, "B");
    history.Undo();
    SetValue(history, value, 3, "C");
    SetValue(history, value, 4, "D");
    SetValue(history, value, 5, "E");
    EXPECT_EQ(history.GetHistoryNodes().size(), 3u);
    while (history.CanUndo())
        history.Undo();
    EXPECT_EQ(value, 1);
    while (history.CanRedo())
        history.Redo();
    EXPECT_EQ(value, 5);
}

// The trim removes the branch that redo follows; redo then follows the remaining branch.
TEST(UndoHistory, RetentionMovesRedoToTheRemainingBranch)
{
    UndoRedoService history({4});
    int value = 0;
    SetValue(history, value, 1, "A");
    const auto start = history.GetCurrentNodeId();
    SetValue(history, value, 2, "Fork");
    const auto fork = history.GetCurrentNodeId();
    SetValue(history, value, 3, "Old");
    const auto old = history.GetCurrentNodeId();
    history.Undo();
    SetValue(history, value, 4, "Kept");
    ASSERT_TRUE(history.Checkout(old));
    ASSERT_TRUE(history.Checkout(start));
    SetValue(history, value, 5, "New");
    ASSERT_TRUE(history.Checkout(fork));
    ASSERT_TRUE(history.CanRedo());
    history.Redo();
    EXPECT_EQ(value, 4);
}

namespace
{
struct AuthoredValues
{
    GameEngine::Mathematics::Vector3 Position;
    GameEngine::Mathematics::Quaternion Rotation;
    GameEngine::Mathematics::Vector3 Scale;
    GameEngine::ColorLinear Color;
    std::int32_t Count = 0;
    bool Enabled = false;
};

bool CaptureAuthoredValues(AuthoredValues* const& values, Snapshot& bytes)
{
    bytes.resize(sizeof(AuthoredValues));
    std::memcpy(bytes.data(), values, sizeof(AuthoredValues));
    return true;
}

bool ApplyAuthoredValues(AuthoredValues* const& values, const Snapshot& bytes)
{
    if (bytes.size() != sizeof(AuthoredValues))
        return false;
    std::memcpy(values, bytes.data(), sizeof(AuthoredValues));
    return true;
}
} // namespace

TEST(UndoHistory, ExactAuthoredValuesSurviveUndoAndRedo)
{
    AuthoredValues values{};
    const AuthoredValues before = values;
    UndoRedoService history;
    auto edit = history.BeginInteractiveEdit(
        "Compound values", UndoRedoService::SnapshotTarget(&values, &CaptureAuthoredValues, &ApplyAuthoredValues));
    edit.Preview([&values]
    {
        values.Position = {0.000001f, -2.0f, 10.0f};
        values.Rotation = {0.0f, 0.5f, 0.0f, 0.8660254f};
        values.Scale = {-1.0f, 2.0f, 0.5f};
        values.Color = {2.0f, 0.4f, 0.3f, 0.25f};
        values.Count = 42;
        values.Enabled = true;
    });
    const AuthoredValues after = values;
    edit.Commit();
    history.Undo();
    EXPECT_EQ(std::memcmp(&values, &before, sizeof(values)), 0);
    history.Redo();
    EXPECT_EQ(std::memcmp(&values, &after, sizeof(values)), 0);
}

TEST(UndoHistory, ObserversSeeOnlyTheCompletedTraversal)
{
    UndoRedoService history;
    int first = 0;
    int second = 0;
    const std::function<void(EditChangeKind)> observe = [&first, &second](EditChangeKind kind)
    {
        if (kind == EditChangeKind::UndoRedo)
        {
            EXPECT_EQ(first, second);
        }
    };
    IntegerState state{&first};
    state.Observe = &observe;
    auto edit = history.BeginInteractiveEdit("First", IntegerTarget(state));
    edit.Preview([&first] { first = 1; });
    edit.Commit();
    SetValue(history, second, 1, "Second");
    ASSERT_TRUE(history.Checkout(history.GetRootNodeId()));
    EXPECT_EQ(first, 0);
    EXPECT_EQ(second, 0);
}

TEST(UndoHistory, ADragWhoseTargetCannotBeReadIsDroppedAndTheNextActionRuns)
{
    UndoRedoService history;
    int value = 0;
    bool refuse = false;
    IntegerState state{&value};
    state.RefuseCapture = &refuse;
    auto edit = history.BeginInteractiveEdit("Position", IntegerTarget(state));
    edit.Preview([&value] { value = 3; });
    refuse = true;
    history.CommitPendingEdit();
    EXPECT_FALSE(history.GetLastError().empty());
    EXPECT_TRUE(history.GetHistoryNodes().empty());
    EXPECT_FALSE(history.HasOpenInteractiveEdit());
    SetValue(history, value, 7, "Rotation");
    EXPECT_EQ(history.GetHistoryNodes().size(), 1u);
    history.Undo();
    EXPECT_EQ(value, 3);
}

namespace
{
void EditScript(UndoRedoService& history, const std::shared_ptr<GameEngine::Editor::ScriptHistoryDocument>& document,
                const std::string& text)
{
    const std::string before = document->GetText();
    document->SetText(text);
    history.CommitAlreadyApplied(std::make_unique<GameEngine::Editor::ScriptTextEditCommand>(document, before, text));
}
} // namespace

TEST(UndoHistory, ScriptHistoryRestoresItsDocumentWithoutAnOpenView)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto first = ScriptHistoryDocument::Open("history-first.cs", "first");
    auto second = ScriptHistoryDocument::Open("history-second.cs", "second");
    EditScript(history, first, "first edited");
    EditScript(history, second, "second edited");
    history.Undo();
    EXPECT_EQ(second->GetText(), "second");
    history.Undo();
    EXPECT_EQ(first->GetText(), "first");
    history.Redo();
    EXPECT_EQ(first->GetText(), "first edited");
    EXPECT_EQ(second->GetText(), "second");
    auto reopened = ScriptHistoryDocument::Open("history-first.cs", "first");
    EXPECT_EQ(reopened, first);
    EXPECT_EQ(reopened->GetText(), "first edited");
}

TEST(UndoHistory, ReopeningACleanScriptRetainedByHistoryLoadsExternalChanges)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto document = ScriptHistoryDocument::Open("history-external-clean.cs", "original");
    EditScript(history, document, "saved");
    history.CommitPendingEdit();
    document->MarkSaved();
    int changes = 0;
    auto subscription = document->Changed().Subscribe([&changes] { ++changes; });
    std::weak_ptr<ScriptHistoryDocument> retained = document;
    document.reset();

    auto reopened = ScriptHistoryDocument::Open("history-external-clean.cs", "external");
    EXPECT_EQ(reopened, retained.lock());
    EXPECT_EQ(reopened->GetText(), "external");
    EXPECT_EQ(reopened->GetSavedText(), "external");
    EXPECT_FALSE(reopened->IsDirty());
    EXPECT_EQ(changes, 1);
}

TEST(UndoHistory, ReopeningADirtyScriptPreservesEditsAndTracksTheExternalDiskVersion)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto document = ScriptHistoryDocument::Open("history-external-dirty.cs", "original");
    EditScript(history, document, "local");
    history.CommitPendingEdit();

    auto reopened = ScriptHistoryDocument::Open("history-external-dirty.cs", "external");
    EXPECT_EQ(reopened, document);
    EXPECT_EQ(reopened->GetText(), "local");
    EXPECT_EQ(reopened->GetSavedText(), "external");
    EXPECT_TRUE(reopened->IsDirty());
    history.Undo();
    EXPECT_TRUE(reopened->IsDirty());
    EXPECT_EQ(reopened->GetText(), "original");
}

TEST(UndoHistory, ReopeningAScriptWhoseEditsMatchDiskMarksItClean)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto document = ScriptHistoryDocument::Open("history-external-matching.cs", "original");
    EditScript(history, document, "matching");
    auto reopened = ScriptHistoryDocument::Open("history-external-matching.cs", "matching");
    EXPECT_EQ(reopened, document);
    EXPECT_EQ(reopened->GetSavedText(), "matching");
    EXPECT_FALSE(reopened->IsDirty());
}

TEST(UndoHistory, ReopeningACleanScriptAcceptsAnEmptyDiskFile)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    auto document = ScriptHistoryDocument::Open("history-external-empty.cs", "original");
    auto reopened = ScriptHistoryDocument::Open("history-external-empty.cs", "");
    EXPECT_EQ(reopened, document);
    EXPECT_TRUE(reopened->GetText().empty());
    EXPECT_TRUE(reopened->GetSavedText().empty());
    EXPECT_FALSE(reopened->IsDirty());
}

TEST(UndoHistory, ScriptTypingDoesNotMutateAnAlreadyCommittedNode)
{
    UndoRedoService history;
    auto document = GameEngine::Editor::ScriptHistoryDocument::Open("history-immutable.cs", "a");
    EditScript(history, document, "ab");
    history.CommitPendingEdit();
    const auto first = history.GetCurrentNodeId();
    EditScript(history, document, "abc");
    history.Undo();
    EXPECT_EQ(document->GetText(), "ab");
    EXPECT_EQ(history.GetCurrentNodeId(), first);
    history.Undo();
    EXPECT_EQ(document->GetText(), "a");
}

TEST(UndoHistory, ScriptTypingBackToTheOriginalTextCreatesNoNode)
{
    UndoRedoService history;
    auto document = GameEngine::Editor::ScriptHistoryDocument::Open("history-noop.cs", "a");
    EditScript(history, document, "ab");
    EditScript(history, document, "a");
    EXPECT_FALSE(history.CanUndo());
    history.CommitPendingEdit();
    EXPECT_TRUE(history.GetHistoryNodes().empty());
}

TEST(UndoHistory, SavedRevisionsFollowTheirDetachedDocumentHistory)
{
    UndoRedoService history;
    int value = 0;
    int document = 0;
    history.MarkSaved(&document);
    SetValue(history, value, 1, "Position");
    EXPECT_FALSE(history.IsAtSavedRevision(&document));
    auto authored = history.DetachHistory();
    SetValue(history, value, 99, "Play edit");
    history.MarkSaved(&document);
    history.AttachHistory(std::move(authored));
    value = 1;
    EXPECT_FALSE(history.IsAtSavedRevision(&document));
    history.Undo();
    EXPECT_EQ(value, 0);
    EXPECT_TRUE(history.IsAtSavedRevision(&document));
}

TEST(UndoHistory, ClearingHistoryKeepsAnUnsavedDocumentUnsaved)
{
    UndoRedoService history;
    int value = 0;
    int document = 0;
    history.MarkSaved(&document);
    SetValue(history, value, 1, "Position");
    history.Clear();
    EXPECT_EQ(value, 1);
    EXPECT_FALSE(history.IsAtSavedRevision(&document));
    EXPECT_FALSE(history.CanUndo());
    history.MarkSaved(&document);
    history.Clear();
    EXPECT_TRUE(history.IsAtSavedRevision(&document));
}

TEST(UndoHistory, ChangeDescriptionsKeepTheirCommittedValues)
{
    UndoRedoService history;
    int value = 1;
    auto edit = history.BeginInteractiveEdit(
        "Value", UndoRedoService::SnapshotTarget(IntegerState{&value}, &CaptureInteger, &ApplyInteger, nullptr,
                                                 &DescribeInteger));
    edit.Preview([&value] { value = 3; });
    edit.Commit();
    value = 8;
    EXPECT_EQ(history.GetHistoryNodes().front().GetDescription(), "1 -> 3");
    history.Undo();
    EXPECT_EQ(value, 1);
    history.Redo();
    EXPECT_EQ(value, 3);
    EXPECT_EQ(history.GetHistoryNodes().front().GetDescription(), "1 -> 3");
}

TEST(UndoHistory, DocumentSaveMarksIgnoreOtherDocumentsPendingChanges)
{
    UndoRedoService history;
    int scene = 0;
    int asset = 0;
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    history.MarkSaved(&asset, UndoRedoService::RevisionScope::Document);
    auto edit = history.BeginInteractiveEdit("Asset", DocumentIntegerTarget(history, &asset, asset));
    edit.Preview([&asset] { asset = 1; });
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    EXPECT_FALSE(history.IsAtSavedRevision(&asset));
    edit.Cancel();
    EXPECT_TRUE(history.IsAtSavedRevision(&asset));
    SetDocumentValue(history, &asset, asset, 2);
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    history.Undo();
    EXPECT_TRUE(history.IsAtSavedRevision(&asset));
}

TEST(UndoHistory, TrimmedRootsRetainTheLastRevisionForEachDocument)
{
    UndoRedoService history({2});
    int scene = 0;
    int asset = 0;
    SetDocumentValue(history, &scene, scene, 1);
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    const auto saved = history.GetCurrentNodeId();
    for (int value = 1; value <= 5; ++value)
        SetDocumentValue(history, &asset, asset, value);
    EXPECT_GT(history.GetRootNodeId(), saved);
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    history.Undo();
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    SetDocumentValue(history, &scene, scene, 2);
    EXPECT_FALSE(history.IsAtSavedRevision(&scene));
    history.Undo();
    EXPECT_EQ(scene, 1);
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
}

TEST(UndoHistory, AStepKeepsItsNumberWhenTheLimitRemovesOlderSteps)
{
    UndoRedoService history({2});
    int value = 0;
    for (int step = 1; step <= 4; ++step)
        SetValue(history, value, step, "Value");
    ASSERT_EQ(history.GetHistoryNodes().size(), 2u);
    EXPECT_EQ(history.GetHistoryNodes().front().Number, 3u);
    EXPECT_EQ(history.GetHistoryNodes().back().Number, 4u);
    EXPECT_EQ(history.GetNextStepNumber(), 5u);
    history.AttachHistory(history.DetachHistory());
    EXPECT_EQ(history.GetHistoryNodes().back().Number, 4u);
    EXPECT_EQ(history.GetNextStepNumber(), 5u);
}

TEST(UndoHistory, NestedCompoundsCombineTheDocumentsChangedByTheirChildren)
{
    UndoRedoService history;
    int scene = 0;
    int asset = 0;
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    history.MarkSaved(&asset, UndoRedoService::RevisionScope::Document);
    history.BeginCompound("Scene And Asset");
    SetDocumentValue(history, &scene, scene, 1);
    EXPECT_FALSE(history.IsAtSavedRevision(&scene));
    EXPECT_TRUE(history.IsAtSavedRevision(&asset));
    history.BeginCompound("Asset");
    SetDocumentValue(history, &asset, asset, 2);
    history.EndCompound();
    history.EndCompound();
    ASSERT_EQ(history.GetHistoryNodes().size(), 1u);
    EXPECT_FALSE(history.IsAtSavedRevision(&scene));
    EXPECT_FALSE(history.IsAtSavedRevision(&asset));
    history.Undo();
    EXPECT_EQ(scene, 0);
    EXPECT_EQ(asset, 0);
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    EXPECT_TRUE(history.IsAtSavedRevision(&asset));
    history.Redo();
    EXPECT_FALSE(history.IsAtSavedRevision(&scene));
    EXPECT_FALSE(history.IsAtSavedRevision(&asset));
}

TEST(UndoHistory, DocumentRevisionsTravelWithDetachedHistory)
{
    UndoRedoService history({1});
    int scene = 0;
    int asset = 0;
    SetDocumentValue(history, &scene, scene, 1);
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    SetDocumentValue(history, &asset, asset, 2);
    SetDocumentValue(history, &asset, asset, 3);
    auto authored = history.DetachHistory();
    SetDocumentValue(history, &scene, scene, 99);
    history.AttachHistory(std::move(authored));
    scene = 1;
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    history.Undo();
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    history.Redo();
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
}

TEST(UndoHistory, ClearingUnrelatedPendingEditsPreservesADocumentsSaveMark)
{
    UndoRedoService history;
    int scene = 0;
    int asset = 0;
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    auto unrelated = history.BeginInteractiveEdit("Asset", DocumentIntegerTarget(history, &asset, asset));
    unrelated.Preview([&asset] { asset = 2; });
    history.Clear();
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    auto sceneEdit = history.BeginInteractiveEdit("Scene", DocumentIntegerTarget(history, &scene, scene));
    sceneEdit.Preview([&scene] { scene = 1; });
    history.Clear();
    EXPECT_FALSE(history.IsAtSavedRevision(&scene));
    EXPECT_EQ(scene, 1);
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    history.Clear();
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
}

TEST(UndoHistory, ReturningADocumentToItsStartingValueDoesNotTagTheNextAction)
{
    UndoRedoService history;
    int scene = 0;
    int asset = 0;
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    auto edit = history.BeginInteractiveEdit("Scene", DocumentIntegerTarget(history, &scene, scene));
    edit.Preview([&scene] { scene = 1; });
    edit.Preview([&scene] { scene = 0; });
    edit.Commit();
    SetDocumentValue(history, &asset, asset, 2);
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    EXPECT_EQ(history.GetHistoryNodes().size(), 1u);
}

TEST(UndoHistory, AlreadyAppliedNotificationsRetainOwnershipWhenCommandsMerge)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    using GameEngine::Editor::ScriptTextEditCommand;
    UndoRedoService history;
    auto document = ScriptHistoryDocument::Open("history-applied-owner.cs", "before");
    history.MarkSaved(document.get(), UndoRedoService::RevisionScope::Document);
    int notifications = 0;
    document->SetText("first");
    history.CommitAlreadyApplied(std::make_unique<ScriptTextEditCommand>(document, "before", "first"),
        [&history, &notifications, document]
        {
            EXPECT_NE(history.GetPendingActionId(), 0u);
            EXPECT_TRUE(history.GetHistoryNodes().empty());
            EXPECT_TRUE(history.MarkDocumentChanged(document.get()));
            ++notifications;
        });
    const auto action = history.GetPendingActionId();
    document->SetText("second");
    history.CommitAlreadyApplied(std::make_unique<ScriptTextEditCommand>(document, "first", "second"),
        [&history, &notifications, document, action]
        {
            EXPECT_EQ(history.GetPendingActionId(), action);
            EXPECT_TRUE(history.MarkDocumentChanged(document.get()));
            ++notifications;
        });
    EXPECT_EQ(notifications, 2);
    EXPECT_FALSE(history.IsAtSavedRevision(document.get()));
    history.Undo();
    EXPECT_EQ(document->GetText(), "before");
    EXPECT_TRUE(history.IsAtSavedRevision(document.get()));
    history.Redo();
    EXPECT_EQ(document->GetText(), "second");
    EXPECT_FALSE(history.IsAtSavedRevision(document.get()));
    EXPECT_EQ(notifications, 2);
}

TEST(UndoHistory, ACommitAnnouncementTiesItsDocumentToTheRevision)
{
    UndoRedoService history;
    int scene = 0;
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    // The target marks the document only in its notifications, so the Commit announcement made after
    // the revision is recorded is what ties the document to it.
    auto edit = history.BeginInteractiveEdit("Scene", DocumentIntegerTarget(history, &scene, scene));
    scene = 1;
    edit.Commit();
    ASSERT_EQ(history.GetHistoryNodes().size(), 1u);
    EXPECT_FALSE(history.IsAtSavedRevision(&scene));
    history.Undo();
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
}

TEST(UndoHistory, ANewCommandJoinsOnlyTheNewestRevisionOfABranch)
{
    UndoRedoService history;
    int value = 0;
    int consequence = 0;
    SetValue(history, value, 1, "A");
    EXPECT_TRUE(history.CanJoinTop());
    consequence = 5;
    history.CommitJoiningTop(std::make_unique<GameEngine::Editor::HistorySnapshotCommand>(
        "Consequence", IntegerTarget(consequence), Snapshot(sizeof(int), 0), Snapshot{5, 0, 0, 0}));
    EXPECT_EQ(history.GetHistoryNodes().size(), 1u);
    history.Undo();
    EXPECT_EQ(value, 0);
    EXPECT_EQ(consequence, 0);
    EXPECT_FALSE(history.CanJoinTop()) << "the root has no revision to join";
    history.Redo();
    EXPECT_EQ(consequence, 5);
    SetValue(history, value, 2, "B");
    history.Undo();
    EXPECT_FALSE(history.CanJoinTop()) << "a later revision was recorded on the state of this one";
    history.Undo();
    SetValue(history, value, 3, "C");
    EXPECT_TRUE(history.CanJoinTop()) << "the newest revision of the new branch";
}

TEST(UndoHistory, ADocumentSavedBeforeDetachingStaysSavedInTheNewHistory)
{
    UndoRedoService history;
    int value = 0;
    int scene = 0;
    int other = 0;
    SetValue(history, value, 1, "Position");
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    history.MarkSaved(&other);
    SetValue(history, value, 2, "Position");
    ASSERT_FALSE(history.IsAtSavedRevision(&other));
    auto authored = history.DetachHistory();
    EXPECT_TRUE(history.IsAtSavedRevision(&scene)) << "Play Mode starts from the saved scene";
    EXPECT_FALSE(history.IsAtSavedRevision(&other));
    history.AttachHistory(std::move(authored));
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
    EXPECT_FALSE(history.IsAtSavedRevision(&other));
}

namespace
{
class SizedValueCommand final : public GameEngine::Editor::IEditorCommand
{
public:
    SizedValueCommand(int* target, int beforeValue, int afterValue, std::size_t memoryBytes)
        : m_Target(target), m_BeforeValue(beforeValue), m_AfterValue(afterValue), m_MemoryBytes(memoryBytes)
    {
    }

    const char* GetName() const override { return "Sized Value"; }
    void Do() override { *m_Target = m_AfterValue; }
    void Undo() override { *m_Target = m_BeforeValue; }
    std::size_t EstimateMemoryBytes() const override { return m_MemoryBytes; }

private:
    int* m_Target = nullptr;
    int m_BeforeValue = 0;
    int m_AfterValue = 0;
    std::size_t m_MemoryBytes = 0;
};
} // namespace

TEST(UndoHistory, ByteBudgetEvictsOldestStepsAndKeepsAtLeastTheNewestStep)
{
    constexpr std::size_t kStepBytes = 1024u;
    constexpr std::size_t kBudgetBytes = 3u * kStepBytes;
    constexpr std::size_t kGiantBytes = 5u * kStepBytes;
    UndoRedoService::Config config{};
    config.maxUndo = 1024u;
    config.maxUndoBytes = kBudgetBytes;
    UndoRedoService history(config);

    int value = 0;
    std::vector<UndoRedoService::NodeId> stepIds;
    for (int step = 1; step <= 6; ++step)
    {
        history.Execute(std::make_unique<SizedValueCommand>(&value, step - 1, step, kStepBytes));
        stepIds.push_back(history.GetCurrentNodeId());
    }

    ASSERT_EQ(history.GetUndoCount(), 3u);
    EXPECT_EQ(history.GetRedoCount(), 0u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), stepIds[3]);
    EXPECT_EQ(history.GetUndoEntryIdAt(1), stepIds[4]);
    EXPECT_EQ(history.GetUndoEntryIdAt(2), stepIds[5]);

    while (history.CanUndo())
        history.Undo();
    EXPECT_EQ(value, 3);
    EXPECT_EQ(history.GetUndoCount(), 0u);
    EXPECT_EQ(history.GetRedoCount(), 3u);
    EXPECT_EQ(history.GetRedoEntryIdAt(0), stepIds[3]);
    EXPECT_EQ(history.GetRedoEntryIdAt(2), stepIds[5]);

    while (history.CanRedo())
        history.Redo();
    EXPECT_EQ(value, 6);
    EXPECT_EQ(history.GetUndoCount(), 3u);
    EXPECT_EQ(history.GetRedoCount(), 0u);

    // One step larger than the budget evicts older steps and survives alone.
    history.Execute(std::make_unique<SizedValueCommand>(&value, 6, 7, kGiantBytes));
    const UndoRedoService::NodeId giantId = history.GetCurrentNodeId();
    EXPECT_TRUE(history.CanUndo());
    ASSERT_EQ(history.GetUndoCount(), 1u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), giantId);

    history.Undo();
    EXPECT_EQ(value, 6);
    history.Redo();
    EXPECT_EQ(value, 7);

    // The next normal step evicts the oversized step and brings the total back within budget.
    history.Execute(std::make_unique<SizedValueCommand>(&value, 7, 8, kStepBytes));
    const UndoRedoService::NodeId afterGiantId = history.GetCurrentNodeId();
    ASSERT_EQ(history.GetUndoCount(), 1u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), afterGiantId);

    // A second normal step fits beside it now that the oversized step is gone.
    history.Execute(std::make_unique<SizedValueCommand>(&value, 8, 9, kStepBytes));
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), afterGiantId);
}

TEST(UndoHistory, ByteBudgetEvictsOffPathBranchesBeforeActiveUndoSteps)
{
    constexpr std::size_t kStepBytes = 1000u;
    constexpr std::size_t kBudgetBytes = 2u * kStepBytes;
    UndoRedoService history({1024u, kBudgetBytes});

    int value = 0;
    history.Execute(std::make_unique<SizedValueCommand>(&value, 0, 1, kStepBytes));
    const UndoRedoService::NodeId firstId = history.GetCurrentNodeId();
    history.Execute(std::make_unique<SizedValueCommand>(&value, 1, 2, kStepBytes));
    const UndoRedoService::NodeId branchAId = history.GetCurrentNodeId();
    history.Undo();
    EXPECT_EQ(history.GetUndoCount(), 1u);
    EXPECT_EQ(history.GetRedoCount(), 1u);
    EXPECT_EQ(history.GetRedoEntryIdAt(0), branchAId);

    history.Execute(std::make_unique<SizedValueCommand>(&value, 1, 3, kStepBytes));
    const UndoRedoService::NodeId branchBId = history.GetCurrentNodeId();
    EXPECT_EQ(history.GetHistoryNodes().size(), 2u);
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetRedoCount(), 0u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), firstId);
    EXPECT_EQ(history.GetUndoEntryIdAt(1), branchBId);
    EXPECT_EQ(history.FindHistoryNode(branchAId), nullptr);

    history.Undo();
    EXPECT_EQ(value, 1);
    history.Undo();
    EXPECT_EQ(value, 0);
}

TEST(UndoHistory, ByteBudgetEvictionPreservesDocumentAndHistorySaveMarks)
{
    constexpr std::size_t kStepBytes = 512u;
    UndoRedoService history({1024u, 2u * kStepBytes});

    int sceneValue = 0;
    int assetValue = 0;
    int sceneDocument = 0;
    int historyDocument = 0;
    history.MarkSaved(&historyDocument, UndoRedoService::RevisionScope::History);

    sceneValue = 1;
    history.CommitAlreadyApplied(
        std::make_unique<SizedValueCommand>(&sceneValue, 0, 1, kStepBytes),
        [&history, &sceneDocument] { history.MarkDocumentChanged(&sceneDocument); });
    history.MarkSaved(&sceneDocument, UndoRedoService::RevisionScope::Document);
    const auto savedNodeId = history.GetCurrentNodeId();

    for (int step = 1; step <= 3; ++step)
    {
        assetValue = step;
        history.CommitAlreadyApplied(std::make_unique<SizedValueCommand>(&assetValue, step - 1, step, kStepBytes));
    }

    EXPECT_GT(history.GetRootNodeId(), savedNodeId);
    EXPECT_TRUE(history.IsAtSavedRevision(&sceneDocument));
    while (history.CanUndo())
        history.Undo();
    EXPECT_TRUE(history.IsAtSavedRevision(&sceneDocument));
    EXPECT_FALSE(history.IsAtSavedRevision(&historyDocument));
}

TEST(UndoHistory, CompoundJoinedAndMergedCommandsKeepTrackedBytesExact)
{
    constexpr std::size_t kPartABytes = 200u;
    constexpr std::size_t kPartBBytes = 300u;
    constexpr std::size_t kJoinBytes = 400u;
    constexpr std::size_t kBudgetBytes = 1000u;
    UndoRedoService history({1024u, kBudgetBytes});

    int first = 0;
    int second = 0;
    history.BeginCompound("Group");
    history.Execute(std::make_unique<SizedValueCommand>(&first, 0, 1, kPartABytes));
    history.BeginCompound("Inner");
    history.Execute(std::make_unique<SizedValueCommand>(&second, 0, 2, kPartBBytes));
    history.EndCompound();
    history.EndCompound();
    const UndoRedoService::NodeId compoundId = history.GetCurrentNodeId();
    ASSERT_EQ(history.GetUndoCount(), 1u);

    second = 3;
    history.CommitJoiningTop(std::make_unique<SizedValueCommand>(&second, 2, 3, kJoinBytes));
    ASSERT_EQ(history.GetUndoCount(), 1u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), compoundId);

    // 900 + 100 == kBudgetBytes fits exactly.
    history.Execute(std::make_unique<SizedValueCommand>(&first, 1, 2, 100u));
    const UndoRedoService::NodeId edgeId = history.GetCurrentNodeId();
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), compoundId);
    EXPECT_EQ(history.GetUndoEntryIdAt(1), edgeId);

    // Detach and re-attach keep the tracked sum: one more byte pushes the total past kBudgetBytes.
    auto detached = history.DetachHistory();
    EXPECT_EQ(history.GetUndoCount(), 0u);
    history.AttachHistory(std::move(detached));
    ASSERT_EQ(history.GetUndoCount(), 2u);

    history.Execute(std::make_unique<SizedValueCommand>(&first, 2, 3, 1u));
    const UndoRedoService::NodeId overflowId = history.GetCurrentNodeId();
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), edgeId);
    EXPECT_EQ(history.GetUndoEntryIdAt(1), overflowId);

    // Clear resets the tracked sum so a fresh pair of 500-byte steps fits cleanly.
    history.Clear();
    history.Execute(std::make_unique<SizedValueCommand>(&first, 3, 4, 500u));
    history.Execute(std::make_unique<SizedValueCommand>(&second, 3, 4, 500u));
    EXPECT_EQ(history.GetUndoCount(), 2u);

    // Merging a continuous command updates its committed size so the merged bytes enforce the budget.
    history.Clear();
    history.Execute(std::make_unique<SizedValueCommand>(&first, 4, 5, 980u));
    const UndoRedoService::NodeId baseId = history.GetCurrentNodeId();
    auto scriptDocument = GameEngine::Editor::ScriptHistoryDocument::Open("history-bytes-merge.cs", "init");
    scriptDocument->SetText("init_one");
    history.CommitAlreadyApplied(
        std::make_unique<GameEngine::Editor::ScriptTextEditCommand>(scriptDocument, "init", "init_one"));
    scriptDocument->SetText("init_one_two_three");
    history.CommitAlreadyApplied(
        std::make_unique<GameEngine::Editor::ScriptTextEditCommand>(scriptDocument, "init_one", "init_one_two_three"));
    history.CommitPendingEdit();
    const UndoRedoService::NodeId scriptId = history.GetCurrentNodeId();
    ASSERT_EQ(history.GetUndoCount(), 1u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), scriptId);
    EXPECT_EQ(history.FindHistoryNode(baseId), nullptr);

    // Joining onto the newest step triggers byte-budget eviction when the combined total exceeds the budget.
    history.Clear();
    history.Execute(std::make_unique<SizedValueCommand>(&first, 5, 6, 600u));
    const UndoRedoService::NodeId oldStepId = history.GetCurrentNodeId();
    history.Execute(std::make_unique<SizedValueCommand>(&second, 4, 5, 300u));
    const UndoRedoService::NodeId joinedStepId = history.GetCurrentNodeId();
    second = 6;
    history.CommitJoiningTop(std::make_unique<SizedValueCommand>(&second, 5, 6, 200u));
    ASSERT_EQ(history.GetUndoCount(), 1u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), joinedStepId);
    EXPECT_EQ(history.FindHistoryNode(oldStepId), nullptr);

    // After eviction, tracked bytes equal the surviving 500-byte joined step, so a 500-byte step fits beside it.
    history.Execute(std::make_unique<SizedValueCommand>(&first, 6, 7, 500u));
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), joinedStepId);
}

TEST(UndoHistory, ZeroByteBudgetDisablesByteEviction)
{
    constexpr std::size_t kStepBytes = 1024u * 1024u;
    UndoRedoService history({1024u, 0u});

    int value = 0;
    std::vector<UndoRedoService::NodeId> stepIds;
    for (int step = 1; step <= 5; ++step)
    {
        history.Execute(std::make_unique<SizedValueCommand>(&value, step - 1, step, kStepBytes));
        stepIds.push_back(history.GetCurrentNodeId());
    }

    ASSERT_EQ(history.GetUndoCount(), 5u);
    EXPECT_EQ(history.GetUndoEntryIdAt(0), stepIds[0]);
    EXPECT_EQ(history.GetUndoEntryIdAt(4), stepIds[4]);
}

namespace
{
struct PaddedPayload
{
    int Value = 0;
    std::uint8_t Tag = 0;
};

bool CapturePaddedPayload(PaddedPayload* const& state, Snapshot& bytes)
{
    bytes.resize(sizeof(PaddedPayload));
    std::memcpy(bytes.data(), state, sizeof(PaddedPayload));
    return true;
}

bool ApplyPaddedPayload(PaddedPayload* const& state, const Snapshot& bytes)
{
    if (bytes.size() != sizeof(PaddedPayload))
        return false;
    std::memcpy(state, bytes.data(), sizeof(PaddedPayload));
    return true;
}

bool EqualPaddedPayload(PaddedPayload* const&, const Snapshot& before, const Snapshot& after)
{
    if (before.size() != sizeof(PaddedPayload) || after.size() != sizeof(PaddedPayload))
        return false;
    return std::memcmp(before.data() + offsetof(PaddedPayload, Value),
                       after.data() + offsetof(PaddedPayload, Value), sizeof(PaddedPayload::Value)) == 0;
}
} // namespace

// A target's Equal callback decides whether a commit changed anything, so non-semantic bytes do not add a step.
TEST(UndoHistory, SnapshotTargetEqualPredicateSuppressesNoOpRevision)
{
    constexpr std::uint8_t kInitialTag = 0x11u;
    constexpr std::uint8_t kUpdatedTag = 0x99u;
    constexpr std::uint8_t kChangedTag = 0xAAu;
    UndoRedoService history;
    PaddedPayload payload{42, kInitialTag};
    const UndoRedoService::SnapshotTarget target(
        &payload, &CapturePaddedPayload, &ApplyPaddedPayload, nullptr, nullptr, nullptr, nullptr, &EqualPaddedPayload);

    auto sameValueEdit = history.BeginInteractiveEdit("Edit Payload", target);
    sameValueEdit.Preview([&payload] { payload.Tag = kUpdatedTag; });
    sameValueEdit.Commit();
    EXPECT_EQ(history.GetUndoCount(), 0u);

    auto changedValueEdit = history.BeginInteractiveEdit("Edit Payload", target);
    changedValueEdit.Preview([&payload] {
        payload.Value = 77;
        payload.Tag = kChangedTag;
    });
    changedValueEdit.Commit();
    ASSERT_EQ(history.GetUndoCount(), 1u);

    history.Undo();
    EXPECT_EQ(payload.Value, 42);
    EXPECT_EQ(payload.Tag, kUpdatedTag);
    history.Redo();
    EXPECT_EQ(payload.Value, 77);
    EXPECT_EQ(payload.Tag, kChangedTag);
}
