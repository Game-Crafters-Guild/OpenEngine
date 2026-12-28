#include "UndoRedo/History/CompoundHistoryCommand.h"
#include "UndoRedo/UndoRedoService.h"
#include "Mathematics/Quaternion.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "Mathematics/Vector3.h"
#include "Types/Color.h"
#include "Types/PathUtils.h"
#include "Panels/Script/ScriptTextEditCommand.h"
#include "UndoRedo/History/HistoryReplayScope.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using GameEngine::Editor::EditChangeKind;
using GameEngine::Editor::HistorySnapshotTarget;
using GameEngine::Editor::ReplayResult;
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

Snapshot IntegerSnapshot(int value)
{
    Snapshot bytes(sizeof(value));
    std::memcpy(bytes.data(), &value, sizeof(value));
    return bytes;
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

class SelectionStep final : public GameEngine::Editor::IEditorCommand
{
public:
    const char* GetName() const override { return "Select"; }
    const char* GetTypeName() const override { return GameEngine::Editor::kSelectionStepTypeName; }
    void Do() override {}
    void Undo() override {}
};

// A step that keeps the text of a file.
class FileStep final : public GameEngine::Editor::IEditorCommand
{
public:
    const char* GetName() const override { return "Create File"; }
    bool HoldsFileContent() const override { return true; }
    void Do() override {}
    void Undo() override {}
};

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
            EXPECT_FALSE(static_cast<bool>(history.BeginInteractiveEdit("Recursive", {})));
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

// A byte that another program can change, as a file.
struct SharedByte
{
    std::uint8_t* Value;
};
constexpr std::uint8_t kFileIsGone = 255;

HistorySnapshotTarget SharedTarget(std::uint8_t& shared)
{
    return HistorySnapshotTarget(
        SharedByte{&shared},
        +[](const SharedByte& state, HistorySnapshotTarget::Snapshot& out)
        {
            out = {*state.Value};
            return *state.Value != kFileIsGone;
        },
        +[](const SharedByte& state, const void* step, HistorySnapshotTarget::Snapshot& left,
            const HistorySnapshotTarget::Snapshot& entered, std::string& skipReason)
        {
            // The cancel of an edit, which saved nothing.
            if (!step)
                return ReplayResult::PassedOver;
            if (*state.Value != left.front())
            {
                skipReason = "in Wall.material: another file has its name now";
                return ReplayResult::PassedOver;
            }
            *state.Value = entered.front();
            return ReplayResult::Written;
        });
}

// Another program writes a file while an edit of it is open, such as a color window. That write is never a part of a step
// of the user: an edit that ends without a save records nothing, and one that saves starts at the file as it is then.
TEST(UndoHistory, AnOpenEditOfAFileRecordsOnlyItsOwnSave)
{
    enum class End
    {
        AnotherAction,
        Save,
        SaveAfterAnotherAction,
        RefusedSave,
        SaveOfAFileThatIsGone,
    };
    for (const End end : {End::AnotherAction, End::Save, End::SaveAfterAnotherAction, End::RefusedSave,
                          End::SaveOfAFileThatIsGone})
    {
        SCOPED_TRACE(static_cast<int>(end));
        UndoRedoService history;
        std::uint8_t file = 1;
        auto edit = history.BeginInteractiveEdit("Color", SharedTarget(file));
        file = end == End::SaveOfAFileThatIsGone ? kFileIsGone : 7;
        if (end == End::AnotherAction || end == End::SaveAfterAnotherAction)
        {
            const std::uint64_t changes = history.GetChangeCount();
            history.CommitPendingEdit();
            EXPECT_EQ(history.GetChangeCount(), changes + 1u);
        }
        EXPECT_EQ(history.GetUndoCount(), 0u) << "the write of the other program is a step of the user";
        if (end == End::AnotherAction)
            continue;
        const bool isSaved = end != End::RefusedSave;
        EXPECT_EQ(edit.CommitSave([&file, isSaved]
        {
            if (isSaved)
                file = 8;
            return isSaved;
        }), isSaved);
        const bool isStep = isSaved && end != End::SaveOfAFileThatIsGone;
        EXPECT_EQ(history.GetUndoCount(), isStep ? 1u : 0u);
        history.Undo();
        EXPECT_EQ(file, end == End::SaveOfAFileThatIsGone ? 8 : 7) << "the undo wrote a content that nobody left";
    }
}

// Another program changed one of the two things that a step changed. The undo writes the other one, and the user still
// reads what it skipped.
TEST(UndoHistory, AStepThatSkipsAPartTellsTheUser)
{
    UndoRedoService history;
    std::vector<std::string> notices;
    history.SetSkippedStepNotice([&notices](const std::string& sentence) { notices.push_back(sentence); });
    std::uint8_t shared = 0;
    int own = 0;
    history.BeginCompound("Paint Wall");
    auto ownEdit = history.BeginInteractiveEdit("Own", IntegerTarget(IntegerState{&own}));
    ownEdit.Preview([&own] { own = 1; });
    ownEdit.Commit();
    auto sharedEdit = history.BeginInteractiveEdit("Shared", SharedTarget(shared));
    sharedEdit.CommitSave([&shared]
    {
        shared = 1;
        return true;
    });
    history.EndCompound();

    shared = 7;
    history.Undo();
    EXPECT_EQ(own, 0);
    EXPECT_EQ(shared, 7);
    EXPECT_EQ(notices, (std::vector<std::string>{
                           "Undo skipped a part of \"Paint Wall\" in Wall.material: another file has its name now."}));
    EXPECT_FALSE(history.GetHistoryNodes().front().PassedOver) << "a part of the step was undone";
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

namespace
{
// A history of three steps that set Value to 1, 2 and 3. While Refuse is true, no step can write the value. Announced
// counts the replays that the editor hears of.
struct ThreeStepHistory
{
    ThreeStepHistory()
    {
        IntegerState state{&Value};
        state.RefuseApply = &Refuse;
        state.Observe = &Observe;
        for (int next = 1; next <= 3; ++next)
        {
            auto edit = History.BeginInteractiveEdit("Value", IntegerTarget(state));
            edit.Preview([this, next] { Value = next; });
            edit.Commit();
        }
    }

    UndoRedoService History;
    int Value = 0;
    bool Refuse = false;
    int Announced = 0;
    std::function<void(EditChangeKind)> Observe = [this](EditChangeKind kind)
    { Announced += kind == EditChangeKind::UndoRedo ? 1 : 0; };
};
} // namespace

// The jump undoes the third step, the second one refuses, and then the third one refuses the way back. The history
// stays where the document is, says so, and goes on from there.
TEST(UndoHistory, AJumpThatIsRefusedOnItsWayBackStaysAtTheStepThatItReached)
{
    ThreeStepHistory steps;
    UndoRedoService& history = steps.History;
    const auto second = history.GetUndoPath()[1];
    {
        const auto refuseAfterOneStep = history.StepReplayed().Subscribe([&steps] { steps.Refuse = true; });
        EXPECT_FALSE(history.Checkout(history.GetRootNodeId()));
    }
    EXPECT_EQ(steps.Value, 2);
    EXPECT_EQ(history.GetCurrentNodeId(), second);
    EXPECT_NE(history.GetLastError().find("The history is now at the marked step."), std::string::npos)
        << history.GetLastError();
    EXPECT_EQ(steps.Announced, 1) << "the editor hears of the step that stays undone, and of no other";

    steps.Refuse = false;
    history.Undo();
    EXPECT_EQ(steps.Value, 1);
    history.Redo();
    history.Redo();
    EXPECT_EQ(steps.Value, 3);
}

// An exception stops the jump after its first step. The editor hears of that step and of the new current revision.
TEST(UndoHistory, AJumpThatThrowsTellsTheEditorWhatItChanged)
{
    ThreeStepHistory steps;
    UndoRedoService& history = steps.History;
    const auto second = history.GetUndoPath()[1];
    int changed = 0;
    const auto countChanges = history.HistoryChanged().Subscribe([&changed] { ++changed; });
    const auto throwAfterOneStep = history.StepReplayed().Subscribe([] { throw std::bad_alloc(); });
    EXPECT_THROW((void)history.Checkout(history.GetRootNodeId()), std::bad_alloc);
    EXPECT_EQ(steps.Value, 2);
    EXPECT_EQ(history.GetCurrentNodeId(), second);
    EXPECT_EQ(steps.Announced, 1);
    EXPECT_EQ(changed, 1);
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

// The trim removes a branch from its end: a step whose last child went is the next end. The path then keeps the oldest
// steps that the limit allows.
TEST(UndoHistory, RetentionRemovesAWholeBranchBeforeAStepOfThePath)
{
    UndoRedoService history({3});
    int value = 0;
    SetValue(history, value, 1, "A");
    const auto first = history.GetCurrentNodeId();
    SetValue(history, value, 2, "B");
    SetValue(history, value, 3, "C");
    history.Undo();
    history.Undo();
    SetValue(history, value, 4, "D");
    SetValue(history, value, 5, "E");
    ASSERT_EQ(history.GetHistoryNodes().size(), 3u);
    EXPECT_EQ(history.GetHistoryNodes().front().Id, first) << "a step of the path went before a step of the branch";

    SetValue(history, value, 6, "F");
    EXPECT_EQ(history.GetHistoryNodes().size(), 3u);
    EXPECT_EQ(history.GetRootNodeId(), first);
    for (int step = 0; step < 3; ++step)
        history.Undo();
    EXPECT_EQ(value, 1);
    EXPECT_FALSE(history.CanUndo());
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
            EXPECT_EQ(first, second);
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

// What a Clear removes beside the applied steps of one document.
TEST(UndoHistory, WorkOutsideADocumentIsEachStepOfAnotherOneAndEachStepThatIsNotApplied)
{
    const int scene = 0;
    const int material = 0;
    int value = 0;
    UndoRedoService history;
    EXPECT_FALSE(history.HoldsWorkOutside(&scene)) << "an empty history";
    SetDocumentValue(history, &scene, value, 1);
    SetDocumentValue(history, &scene, value, 2);
    history.Execute(std::make_unique<SelectionStep>());
    EXPECT_FALSE(history.HoldsWorkOutside(&scene)) << "steps of the document and a selection";

    history.Undo();
    EXPECT_FALSE(history.HoldsWorkOutside(&scene)) << "an undone selection";
    history.Undo();
    EXPECT_TRUE(history.HoldsWorkOutside(&scene)) << "a step to redo";
    SetDocumentValue(history, &scene, value, 3);
    EXPECT_TRUE(history.HoldsWorkOutside(&scene)) << "a branch beside the applied one";

    history.Clear();
    SetDocumentValue(history, &material, value, 4);
    EXPECT_TRUE(history.HoldsWorkOutside(&scene)) << "a step of another document";

    history.Clear();
    auto both = std::make_unique<GameEngine::Editor::CompoundHistoryCommand>("Apply to Prefab");
    both->Add(std::make_unique<FileStep>());
    history.CommitAlreadyApplied(std::move(both), [&history, &scene] { history.MarkDocumentChanged(&scene); });
    EXPECT_TRUE(history.HoldsWorkOutside(&scene)) << "a step of the document that also holds a file";
}

// "Create Terrain Material" edits a library file and the scene in one step, and "Apply Play Mode Changes" runs each step of
// Play again inside one step, also a joined one. The step has the only copy of the old content of the file.
TEST(UndoHistory, AJoinedStepWithAnEditOfAFileIsWorkOutsideADocument)
{
    const int scene = 0;
    int value = 0;
    std::uint8_t file = 0;
    UndoRedoService history;
    for (const bool hasFile : {false, true})
    {
        SCOPED_TRACE(hasFile ? "with a file" : "the scene alone");
        const auto editBoth = [&](UndoRedoService& target)
        {
            SetDocumentValue(target, &scene, value, value + 1);
            if (!hasFile)
                return;
            EXPECT_TRUE(target.BeginInteractiveEdit("Roughness", SharedTarget(file)).CommitSave([&file]
            {
                ++file;
                return true;
            }));
        };
        history.Clear();
        history.BeginCompound("Create Terrain Material");
        editBoth(history);
        history.EndCompound();
        ASSERT_EQ(history.GetUndoCount(), 1u);
        EXPECT_EQ(history.HoldsWorkOutside(&scene), hasFile) << "one step";

        const auto part = [](UndoRedoService::SnapshotTarget target, Snapshot before, Snapshot after)
        {
            return std::make_unique<GameEngine::Editor::HistorySnapshotCommand>("Part", std::move(target),
                                                                                std::move(before), std::move(after));
        };
        auto stepOfPlay = std::make_unique<GameEngine::Editor::CompoundHistoryCommand>("Create Terrain Material");
        stepOfPlay->Add(part(DocumentIntegerTarget(history, &scene, value), IntegerSnapshot(value),
                             IntegerSnapshot(value + 1)));
        if (hasFile)
            stepOfPlay->Add(part(SharedTarget(file), Snapshot{file}, Snapshot{static_cast<std::uint8_t>(file + 1)}));
        history.Clear();
        history.BeginCompound("Apply Play Mode Changes");
        history.Execute(std::move(stepOfPlay));
        history.EndCompound();
        ASSERT_EQ(history.GetUndoCount(), 1u);
        EXPECT_EQ(history.HoldsWorkOutside(&scene), hasFile) << "a joined step that runs again";
    }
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

namespace
{
// Sets a value, which is a document too, and tells `listener`.
class AnnouncedValueCommand final : public GameEngine::Editor::IEditorCommand
{
public:
    AnnouncedValueCommand(UndoRedoService& history, int& value, int after, std::function<void()> listener = {})
        : m_History(history), m_Value(value), m_Before(value), m_After(after), m_Listener(std::move(listener))
    {
    }

    const char* GetName() const override { return "Announced Value"; }
    void Do() override
    {
        m_Value = m_After;
        m_History.MarkDocumentChanged(&m_Value);
        if (m_Listener)
            m_Listener();
    }
    void Undo() override { m_Value = m_Before; }

private:
    UndoRedoService& m_History;
    int& m_Value;
    int m_Before;
    int m_After;
    std::function<void()> m_Listener;
};

// A change that its creator made already. The next one joins it while it is the pending command.
class ScrubCommand final : public GameEngine::Editor::IEditorCommand
{
public:
    ScrubCommand(int& value, int after, const char* typeName = "Scrub")
        : m_Value(value), m_Before(value), m_After(after), m_TypeName(typeName)
    {
        m_Value = after;
    }
    const char* GetName() const override { return "Scrub"; }
    const char* GetTypeName() const override { return m_TypeName; }
    void Do() override { m_Value = m_After; }
    void Undo() override { m_Value = m_Before; }
    bool IsContinuous() const override { return true; }
    bool CanMergeWith(const IEditorCommand& next) const override
    {
        return dynamic_cast<const ScrubCommand*>(&next) != nullptr;
    }
    bool MergeWith(const IEditorCommand& next) override
    {
        m_After = static_cast<const ScrubCommand&>(next).m_After;
        return true;
    }

private:
    int& m_Value;
    int m_Before;
    int m_After;
    const char* m_TypeName;
};
} // namespace

// The command is no step then, and what it changed is in no file. The next command has its own step.
TEST(UndoHistory, ACommandThatThrowsKeepsNoCompoundOpen)
{
    for (const bool opensCompound : {false, true})
    {
        SCOPED_TRACE(opensCompound ? "the listener opened a compound" : "the listener threw at once");
        UndoRedoService history;
        int scene = 0;
        history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
        const auto listener = [&history, opensCompound]
        {
            if (opensCompound)
                history.BeginCompound("Listener");
            throw std::runtime_error("a listener");
        };
        EXPECT_THROW(history.Execute(std::make_unique<AnnouncedValueCommand>(history, scene, 1, listener)),
                     std::runtime_error);
        EXPECT_FALSE(history.HasOpenCompound());
        EXPECT_EQ(history.GetUndoCount(), 0u);
        EXPECT_FALSE(history.IsAtSavedRevision(&scene)) << "the scene has a change that no save wrote";

        history.Execute(std::make_unique<AnnouncedValueCommand>(history, scene, 2));
        EXPECT_EQ(history.GetUndoCount(), 1u);
        history.Undo();
        EXPECT_EQ(scene, 1);
    }
}

// The command ends between its write and its announcement, so the history does not hear which document it changed.
TEST(UndoHistory, ACommandThatThrowsBeforeItsAnnouncementLeavesTheDocumentUnsaved)
{
    class ThrowingCommand final : public GameEngine::Editor::IEditorCommand
    {
    public:
        explicit ThrowingCommand(const char* typeName) : m_TypeName(typeName) {}
        const char* GetName() const override { return "Throwing"; }
        const char* GetTypeName() const override { return m_TypeName; }
        void Do() override { throw std::runtime_error("before the announcement"); }
        void Undo() override {}

    private:
        const char* m_TypeName;
    };
    for (const bool isSelection : {false, true})
    {
        SCOPED_TRACE(isSelection ? "a selection step changes no document" : "an edit");
        UndoRedoService history;
        int scene = 0;
        history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
        const std::uint64_t changes = history.GetChangeCount();
        EXPECT_THROW(history.Execute(std::make_unique<ThrowingCommand>(
                         isSelection ? GameEngine::Editor::kSelectionStepTypeName : "Edit")),
                     std::runtime_error);
        EXPECT_EQ(history.IsAtSavedRevision(&scene), isSelection);
        EXPECT_GT(history.GetChangeCount(), changes) << "no listener heard of it";
    }
}

// The listener that names the document is not the first one that hears of a change. The step is there, and the save of
// the document before the change no longer counts.
TEST(UndoHistory, AnAppliedChangeWhoseAnnouncementThrowsLeavesTheDocumentUnsaved)
{
    const std::function<void()> throwing = [] { throw std::runtime_error("a listener"); };
    const std::function<void(EditChangeKind)> throwingAtCommit = [](EditChangeKind kind)
    {
        if (kind == EditChangeKind::Commit)
            throw std::runtime_error("a listener");
    };
    enum class Way
    {
        Command,
        MergedCommand,
        Drag
    };
    for (const Way way : {Way::Command, Way::MergedCommand, Way::Drag})
    {
        SCOPED_TRACE(way == Way::Command         ? "an applied command"
                     : way == Way::MergedCommand ? "a command that joins the pending one"
                                                 : "a drag");
        UndoRedoService history;
        int scene = 0;
        if (way == Way::MergedCommand)
            history.CommitAlreadyApplied(std::make_unique<ScrubCommand>(scene, 1));
        history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
        const std::uint64_t changes = history.GetChangeCount();
        if (way == Way::Drag)
        {
            IntegerState state{&scene};
            state.Observe = &throwingAtCommit;
            auto drag = history.BeginInteractiveEdit("Drag", IntegerTarget(state));
            drag.Preview([&scene] { scene = 2; });
            EXPECT_THROW(drag.Commit(), std::runtime_error);
        }
        else
        {
            EXPECT_THROW(history.CommitAlreadyApplied(std::make_unique<ScrubCommand>(scene, 2), throwing),
                         std::runtime_error);
        }
        EXPECT_FALSE(history.IsAtSavedRevision(&scene));
        EXPECT_GT(history.GetChangeCount(), changes) << "no listener of the history heard of it";
        EXPECT_EQ(history.GetUndoCount(), 1u);
        history.CommitPendingEdit();
        history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
        EXPECT_TRUE(history.IsAtSavedRevision(&scene));
        history.Undo();
        EXPECT_EQ(scene, 0);
        EXPECT_FALSE(history.IsAtSavedRevision(&scene)) << "the file holds the change that the undo took back";
    }
}

// The command wrote its value and then threw, so the document is at no revision of the history.
TEST(UndoHistory, AReplayThatThrowsLeavesTheDocumentUnsavedAndTheHistoryUsable)
{
    class ThrowingReplayCommand final : public GameEngine::Editor::IEditorCommand
    {
    public:
        ThrowingReplayCommand(int& value, const bool& throws) : m_Value(value), m_Throws(throws) {}
        const char* GetName() const override { return "Throwing Replay"; }
        void Do() override { Set(1); }
        void Undo() override { Set(0); }

    private:
        void Set(int value)
        {
            m_Value = value;
            if (m_Throws)
                throw std::runtime_error("after the write");
        }

        int& m_Value;
        const bool& m_Throws;
    };
    const struct
    {
        const char* Name;
        bool IsUndone;
        std::function<void(UndoRedoService&)> Replay;
    } ways[] = {{"undo", false, [](UndoRedoService& history) { history.Undo(); }},
                {"redo", true, [](UndoRedoService& history) { history.Redo(); }},
                {"jump", false, [](UndoRedoService& history) { (void)history.Checkout(history.GetRootNodeId()); }}};
    for (const auto& way : ways)
    {
        SCOPED_TRACE(way.Name);
        UndoRedoService history;
        int scene = 0;
        bool throws = false;
        history.Execute(std::make_unique<ThrowingReplayCommand>(scene, throws));
        if (way.IsUndone)
            history.Undo();
        history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
        throws = true;
        EXPECT_THROW(way.Replay(history), std::runtime_error);
        EXPECT_FALSE(history.IsAtSavedRevision(&scene));
        EXPECT_FALSE(history.GetAnnouncedEditEntryId().has_value());
        throws = false;
        way.Replay(history);
        EXPECT_EQ(history.GetUndoCount(), way.IsUndone ? 1u : 0u) << "the history takes no step after the exception";
        EXPECT_EQ(scene, way.IsUndone ? 1 : 0);
    }
}

TEST(UndoHistory, ASelectionStepWhoseAnnouncementThrowsLeavesTheDocumentSaved)
{
    UndoRedoService history;
    int scene = 0;
    int selection = 0;
    history.MarkSaved(&scene, UndoRedoService::RevisionScope::Document);
    EXPECT_THROW(history.CommitAlreadyApplied(
                     std::make_unique<ScrubCommand>(selection, 1, GameEngine::Editor::kSelectionStepTypeName),
                     [] { throw std::runtime_error("a panel"); }),
                 std::runtime_error);
    EXPECT_TRUE(history.IsAtSavedRevision(&scene));
}

// A guard of the UI stops an exception between the two calls of a listener, and the command goes on.
TEST(UndoHistory, ACompoundThatAListenerLeavesOpenJoinsTheStep)
{
    UndoRedoService history;
    int value = 0;
    int other = 0;
    history.Execute(std::make_unique<AnnouncedValueCommand>(history, value, 1,
                                                            [&history, &other]
                                                            {
                                                                history.BeginCompound("Listener");
                                                                SetValue(history, other, 1, "Record");
                                                            }));
    EXPECT_FALSE(history.HasOpenCompound());
    EXPECT_EQ(history.GetUndoCount(), 1u);
    history.Undo();
    EXPECT_EQ(value, 0);
    EXPECT_EQ(other, 0);
}

TEST(UndoHistory, ACommandWithoutAChangeKeepsTheStepOfItsListener)
{
    class NothingCommand final : public GameEngine::Editor::IEditorCommand
    {
    public:
        explicit NothingCommand(std::function<void()> listener) : m_Listener(std::move(listener)) {}
        const char* GetName() const override { return "Nothing"; }
        bool IsNoOp() const override { return true; }
        void Do() override { m_Listener(); }
        void Undo() override {}

    private:
        std::function<void()> m_Listener;
    };
    UndoRedoService history;
    int other = 0;
    history.Execute(std::make_unique<NothingCommand>([&history, &other] { SetValue(history, other, 1, "Record"); }));
    EXPECT_EQ(history.GetUndoCount(), 1u);
    history.Undo();
    EXPECT_EQ(other, 0);
}

TEST(UndoHistory, ACommandThatThrowsLeavesTheCompoundOfItsCallerOpen)
{
    UndoRedoService history;
    int value = 0;
    history.BeginCompound("Caller");
    EXPECT_THROW(history.Execute(std::make_unique<AnnouncedValueCommand>(
                     history, value, 1, [] { throw std::runtime_error("a listener"); })),
                 std::runtime_error);
    EXPECT_TRUE(history.HasOpenCompound());
    history.Execute(std::make_unique<AnnouncedValueCommand>(history, value, 2));
    history.EndCompound();
    EXPECT_EQ(history.GetUndoCount(), 1u);
}

// The memory ends when the command has made its change.
TEST(UndoHistory, AChangeGetsItsStepWithoutMemory)
{
    const struct
    {
        const char* Name;
        bool IsInCompound;
        bool IsListenerRecording;
    } ways[] = {{"alone", false, false}, {"in a compound", true, false}, {"with a step of the listener", false, true}};
    for (const auto& way : ways)
    {
        SCOPED_TRACE(way.Name);
        UndoRedoService history;
        int value = 0;
        int other = 0;
        history.MarkSaved(&value, UndoRedoService::RevisionScope::Document);
        std::optional<GameEngine::Memory::Testing::ScopedAllocationFault> fault;
        const auto listener = [&]
        {
            if (way.IsListenerRecording)
                SetValue(history, other, 1, "Listener");
            fault.emplace(0, 1u, GameEngine::Memory::Testing::FaultRepeat::Every);
        };
        auto command = std::make_unique<AnnouncedValueCommand>(history, value, 1, listener);
        if (way.IsInCompound)
            history.BeginCompound("Caller");
        try
        {
            history.Execute(std::move(command));
        }
        catch (const std::bad_alloc&)
        {
        }
        fault.reset();
        if (way.IsInCompound)
            history.EndCompound();

        EXPECT_EQ(history.GetUndoCount(), 1u);
        EXPECT_FALSE(history.IsAtSavedRevision(&value));
        history.Undo();
        EXPECT_EQ(value, 0);
        EXPECT_EQ(other, 0);
    }
}

// Its creator made the change already, so the step waits until there is memory.
TEST(UndoHistory, AnAppliedCommandStaysPendingWithoutMemory)
{
    UndoRedoService history;
    int value = 0;
    auto command = std::make_unique<AnnouncedValueCommand>(history, value, 1);
    value = 1;
    std::optional<GameEngine::Memory::Testing::ScopedAllocationFault> fault;
    const std::function<void()> notify = [&fault]
    { fault.emplace(0, 1u, GameEngine::Memory::Testing::FaultRepeat::Every); };
    EXPECT_THROW(history.CommitAlreadyApplied(std::move(command), notify), std::bad_alloc);
    fault.reset();

    EXPECT_EQ(history.GetUndoCount(), 1u);
    history.Undo();
    EXPECT_EQ(value, 0);
}

TEST(UndoHistory, AListenerOfTheHistoryThatThrowsLosesNoStep)
{
    UndoRedoService history;
    int value = 0;
    bool throws = true;
    const auto subscription = history.HistoryChanged().Subscribe(
        [&throws]
        {
            if (std::exchange(throws, false))
                throw std::runtime_error("a panel");
        });
    EXPECT_THROW(history.Execute(std::make_unique<AnnouncedValueCommand>(history, value, 1)), std::runtime_error);
    history.Execute(std::make_unique<AnnouncedValueCommand>(history, value, 2));
    EXPECT_EQ(history.GetUndoCount(), 2u);
}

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
    EXPECT_EQ(history.GetUndoPath().at(0), stepIds[3]);
    EXPECT_EQ(history.GetUndoPath().at(1), stepIds[4]);
    EXPECT_EQ(history.GetUndoPath().at(2), stepIds[5]);

    while (history.CanUndo())
        history.Undo();
    EXPECT_EQ(value, 3);
    EXPECT_EQ(history.GetUndoCount(), 0u);
    EXPECT_EQ(history.GetRedoCount(), 3u);
    EXPECT_EQ(history.GetRedoPath().at(0), stepIds[3]);
    EXPECT_EQ(history.GetRedoPath().at(2), stepIds[5]);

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
    EXPECT_EQ(history.GetUndoPath().at(0), giantId);

    history.Undo();
    EXPECT_EQ(value, 6);
    history.Redo();
    EXPECT_EQ(value, 7);

    // The next normal step evicts the oversized step and brings the total back within budget.
    history.Execute(std::make_unique<SizedValueCommand>(&value, 7, 8, kStepBytes));
    const UndoRedoService::NodeId afterGiantId = history.GetCurrentNodeId();
    ASSERT_EQ(history.GetUndoCount(), 1u);
    EXPECT_EQ(history.GetUndoPath().at(0), afterGiantId);

    // A second normal step fits beside it now that the oversized step is gone.
    history.Execute(std::make_unique<SizedValueCommand>(&value, 8, 9, kStepBytes));
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetUndoPath().at(0), afterGiantId);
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
    EXPECT_EQ(history.GetRedoPath().at(0), branchAId);

    history.Execute(std::make_unique<SizedValueCommand>(&value, 1, 3, kStepBytes));
    const UndoRedoService::NodeId branchBId = history.GetCurrentNodeId();
    EXPECT_EQ(history.GetHistoryNodes().size(), 2u);
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetRedoCount(), 0u);
    EXPECT_EQ(history.GetUndoPath().at(0), firstId);
    EXPECT_EQ(history.GetUndoPath().at(1), branchBId);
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
    EXPECT_EQ(history.GetUndoPath().at(0), compoundId);

    // 900 + 100 == kBudgetBytes fits exactly.
    history.Execute(std::make_unique<SizedValueCommand>(&first, 1, 2, 100u));
    const UndoRedoService::NodeId edgeId = history.GetCurrentNodeId();
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetUndoPath().at(0), compoundId);
    EXPECT_EQ(history.GetUndoPath().at(1), edgeId);

    // Detach and re-attach keep the tracked sum: one more byte pushes the total past kBudgetBytes.
    auto detached = history.DetachHistory();
    EXPECT_EQ(history.GetUndoCount(), 0u);
    history.AttachHistory(std::move(detached));
    ASSERT_EQ(history.GetUndoCount(), 2u);

    history.Execute(std::make_unique<SizedValueCommand>(&first, 2, 3, 1u));
    const UndoRedoService::NodeId overflowId = history.GetCurrentNodeId();
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetUndoPath().at(0), edgeId);
    EXPECT_EQ(history.GetUndoPath().at(1), overflowId);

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
    EXPECT_EQ(history.GetUndoPath().at(0), scriptId);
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
    EXPECT_EQ(history.GetUndoPath().at(0), joinedStepId);
    EXPECT_EQ(history.FindHistoryNode(oldStepId), nullptr);

    // After eviction, tracked bytes equal the surviving 500-byte joined step, so a 500-byte step fits beside it.
    history.Execute(std::make_unique<SizedValueCommand>(&first, 6, 7, 500u));
    ASSERT_EQ(history.GetUndoCount(), 2u);
    EXPECT_EQ(history.GetUndoPath().at(0), joinedStepId);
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
    EXPECT_EQ(history.GetUndoPath().at(0), stepIds[0]);
    EXPECT_EQ(history.GetUndoPath().at(4), stepIds[4]);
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

namespace
{
// The end of a held gesture that wrote `value` from `before` to `after` at once: it records that step.
void RecordHeldStep(UndoRedoService& history, int& value, int before, int after, int& ends)
{
    ++ends;
    history.CommitAlreadyApplied(std::make_unique<SizedValueCommand>(&value, before, after, 0u));
}
} // namespace

// Undo, Redo and Checkout end a held gesture first, so its step is recorded and they move from it.
TEST(UndoHistory, UndoRedoAndCheckoutEndTheHeldGestureFirstAndMoveFromItsStep)
{
    UndoRedoService history;
    int value = 0;
    int ends = 0;
    SetValue(history, value, 1, "First");
    const UndoRedoService::NodeId first = history.GetCurrentNodeId();

    value = 2;
    GameEngine::Editor::HeldGesture gesture =
        history.OpenHeldGesture([&history, &value, &ends] { RecordHeldStep(history, value, 1, 2, ends); });
    history.Undo();
    EXPECT_EQ(ends, 1);
    EXPECT_EQ(value, 1) << "the undo did not undo the held gesture's step";
    history.Redo();
    EXPECT_EQ(value, 2);

    value = 3;
    gesture = history.OpenHeldGesture([&history, &value, &ends] { RecordHeldStep(history, value, 2, 3, ends); });
    history.Redo();
    EXPECT_EQ(ends, 2) << "the redo did not end the held gesture";
    EXPECT_EQ(history.GetUndoCount(), 3u);

    value = 4;
    gesture = history.OpenHeldGesture([&history, &value, &ends] { RecordHeldStep(history, value, 3, 4, ends); });
    ASSERT_TRUE(history.Checkout(first));
    EXPECT_EQ(ends, 3) << "the checkout did not end the held gesture";
    EXPECT_EQ(value, 1);

    // A gesture that the tool closed itself is not ended again.
    gesture = history.OpenHeldGesture([&ends] { ++ends; });
    gesture.Close();
    history.Undo();
    EXPECT_EQ(ends, 3);
    EXPECT_EQ(value, 0);
}

// A tool that only stays open is no gesture in the hand, so a dialog can come. An undo ends it first as every other one.
TEST(UndoHistory, AToolThatStaysOpenIsNotHeldAndAnUndoEndsItFirst)
{
    using GameEngine::Editor::GestureHold;
    UndoRedoService history;
    int value = 1;
    int ends = 0;
    GameEngine::Editor::HeldGesture gesture = history.OpenHeldGesture([] {});
    EXPECT_TRUE(history.HasHeldGesture());
    gesture = history.OpenHeldGesture([&history, &value, &ends] { RecordHeldStep(history, value, 0, 1, ends); },
                                      GestureHold::OpenTool);
    EXPECT_FALSE(history.HasHeldGesture());
    history.Undo();
    EXPECT_EQ(ends, 1);
    EXPECT_EQ(value, 0) << "the undo did not undo the step of the tool";
}

// Play mode detaches the history at enter and at exit: a held gesture ends first, so its step goes with the detached
// history. At Play enter that is the history of the scene's state; at Play exit the gesture ends after the restore.
TEST(UndoHistory, DetachHistoryEndsTheHeldGestureFirstAndItsStepGoesWithTheDetachedHistory)
{
    UndoRedoService history;
    int value = 0;
    int ends = 0;
    SetValue(history, value, 1, "First");

    value = 2;
    GameEngine::Editor::HeldGesture gesture =
        history.OpenHeldGesture([&history, &value, &ends] { RecordHeldStep(history, value, 1, 2, ends); });
    UndoRedoService::History detached = history.DetachHistory();
    EXPECT_EQ(ends, 1) << "the detach did not end the held gesture";
    EXPECT_EQ(history.GetUndoCount(), 0u) << "the held gesture's step went into the history left behind";

    history.AttachHistory(std::move(detached));
    EXPECT_EQ(history.GetUndoCount(), 2u) << "the detached history does not hold the held gesture's step";
    history.Undo();
    EXPECT_EQ(value, 1);
}

// A gesture that is still open ends, and records its step, before the next gesture opens.
TEST(UndoHistory, ASecondHeldGestureEndsTheOpenOneFirst)
{
    UndoRedoService history;
    int value = 1;
    int ends = 0;
    GameEngine::Editor::HeldGesture first =
        history.OpenHeldGesture([&history, &value, &ends] { RecordHeldStep(history, value, 0, 1, ends); });

    value = 2;
    GameEngine::Editor::HeldGesture second =
        history.OpenHeldGesture([&history, &value, &ends] { RecordHeldStep(history, value, 1, 2, ends); });
    EXPECT_EQ(ends, 1) << "the second gesture did not end the first";
    EXPECT_EQ(history.GetUndoCount(), 1u);
    history.Undo();
    EXPECT_EQ(ends, 2);
    EXPECT_EQ(value, 1) << "the undo did not undo the second gesture's step";
}

// A script without unsaved edits took the text that a pull brought. An undo of the edit from before would put the old
// text back, and the next save would write it. Undo Anyway does it, for the change that the user saw, and a redo brings
// the pulled text back.
TEST(UndoHistory, AnUndoKeepsATextThatCameFromOutsideUntilTheUserGivesItUp)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto script = ScriptHistoryDocument::Open("history-pulled.cs", "one");
    EditScript(history, script, "two");
    script->MarkSaved();
    script->ReconcileDiskText("pulled");
    ASSERT_EQ(script->GetText(), "pulled");
    std::vector<UndoRedoService::ReplayRefusal> told;
    const auto subscription = history.ReplayRefused().Subscribe(
        [&told](const UndoRedoService::ReplayRefusal& refusal) { told.push_back(refusal); });

    EXPECT_FALSE(history.Undo());
    EXPECT_EQ(script->GetText(), "pulled");
    EXPECT_EQ(history.GetUndoCount(), 1u);
    ASSERT_EQ(told.size(), 1u);
    EXPECT_EQ(told[0].Text, "'history-pulled.cs' changed since this step. Undo would take that change away.");
    EXPECT_EQ(told[0].AnywayLabel, "Undo Anyway");
    EXPECT_EQ(history.GetLastError(), told[0].Text);

    script->ReconcileDiskText("pulled again");
    EXPECT_FALSE(history.ReplayAnyway(told[0])) << "the user did not see the second pull";
    EXPECT_EQ(script->GetText(), "pulled again");
    ASSERT_EQ(told.size(), 2u);
    EXPECT_EQ(told[1].AnywayLabel, "Undo Anyway");
    EXPECT_TRUE(history.ReplayAnyway(told[1]));
    EXPECT_EQ(script->GetText(), "one");
    EXPECT_FALSE(history.GetRefusal().has_value());

    EXPECT_TRUE(history.Redo());
    EXPECT_EQ(script->GetText(), "pulled again");
    EXPECT_EQ(told.size(), 2u);
}

// The notice of a refused undo stays for some seconds. When another edit came in that time, its button does nothing and
// says why.
TEST(UndoHistory, UndoAnywayAfterANewerEditSaysWhyNothingWasUndone)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto pulled = ScriptHistoryDocument::Open("history-late-pulled.cs", "one");
    auto other = ScriptHistoryDocument::Open("history-late-other.cs", "one");
    EditScript(history, pulled, "two");
    pulled->MarkSaved();
    pulled->ReconcileDiskText("pulled");
    ASSERT_FALSE(history.Undo());
    const UndoRedoService::ReplayRefusal refusal = *history.GetRefusal();
    EditScript(history, other, "two");
    history.CommitPendingEdit();

    EXPECT_FALSE(history.ReplayAnyway(refusal));
    EXPECT_EQ(pulled->GetText(), "pulled");
    EXPECT_EQ(other->GetText(), "two");
    EXPECT_FALSE(history.GetRefusal().has_value());
    EXPECT_EQ(history.GetLastError(),
              "The history changed since that message, so nothing was undone or redone. Go to the step again.");
}

// An undo is refused, and the redo after it throws. The refusal goes, so nobody is asked about the older undo.
TEST(UndoHistory, AReplayThatThrowsEndsTheRefusalOfTheOneBefore)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto pulled = ScriptHistoryDocument::Open("history-throw-pulled.cs", "one");
    EditScript(history, pulled, "two");
    int value = 0;
    std::function<void(EditChangeKind)> observe;
    IntegerState state{&value};
    state.Observe = &observe;
    auto edit = history.BeginInteractiveEdit("Value", IntegerTarget(state));
    edit.Preview([&value] { value = 1; });
    edit.Commit();
    EXPECT_TRUE(history.Undo());
    pulled->MarkSaved();
    pulled->ReconcileDiskText("pulled");
    EXPECT_FALSE(history.Undo());
    ASSERT_TRUE(history.GetRefusal().has_value());

    observe = [](EditChangeKind) { throw std::runtime_error("a listener"); };
    EXPECT_THROW(history.Redo(), std::runtime_error);
    EXPECT_FALSE(history.GetRefusal().has_value());
}

// A jump over two scripts stops at the one that a pull changed. Then the other one is as it was too.
TEST(UndoHistory, AJumpThatATextFromOutsideStopsChangesNoOtherText)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto pulled = ScriptHistoryDocument::Open("history-jump-pulled.cs", "one");
    auto other = ScriptHistoryDocument::Open("history-jump-other.cs", "one");
    EditScript(history, pulled, "two");
    EditScript(history, other, "two");
    history.CommitPendingEdit();
    pulled->MarkSaved();
    pulled->ReconcileDiskText("pulled");

    EXPECT_FALSE(history.Checkout(history.GetRootNodeId()));
    EXPECT_EQ(pulled->GetText(), "pulled");
    EXPECT_EQ(other->GetText(), "two");
    ASSERT_TRUE(history.GetRefusal().has_value());
    EXPECT_EQ(history.GetRefusal()->AnywayLabel, "Go Anyway");
    EXPECT_TRUE(history.ReplayAnyway(*history.GetRefusal()));
    EXPECT_EQ(pulled->GetText(), "one");
    EXPECT_EQ(other->GetText(), "one");
}

// The user gave up the pulled text, and then another target of the step does not take its value. The user hears of that
// cause, and not the question that is answered already.
TEST(UndoHistory, AReplayThatFailsAfterTheUserAgreedDoesNotAskAgain)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    int value = 0;
    bool refuse = false;
    IntegerState state{&value};
    state.RefuseApply = &refuse;
    auto script = ScriptHistoryDocument::Open("history-agreed.cs", "one");
    history.BeginCompound("Two Targets");
    auto edit = history.BeginInteractiveEdit("Value", IntegerTarget(state));
    edit.Preview([&value] { value = 1; });
    edit.Commit();
    EditScript(history, script, "two");
    history.EndCompound();
    script->MarkSaved();
    script->ReconcileDiskText("pulled");
    int asked = 0;
    const auto subscription =
        history.ReplayRefused().Subscribe([&asked](const UndoRedoService::ReplayRefusal&) { ++asked; });
    ASSERT_FALSE(history.Undo());
    ASSERT_EQ(asked, 1);
    const UndoRedoService::ReplayRefusal refusal = *history.GetRefusal();

    refuse = true;
    EXPECT_FALSE(history.ReplayAnyway(refusal));
    EXPECT_EQ(asked, 1);
    EXPECT_FALSE(history.GetRefusal().has_value());
    EXPECT_EQ(history.GetLastError(),
              "Undo failed: a change could not be written back. The current step was kept.");
    EXPECT_EQ(script->GetText(), "pulled") << "the refused step changes nothing";
    EXPECT_EQ(value, 1);

    refuse = false;
    EXPECT_TRUE(history.Undo()) << "the user gave this text up already";
    EXPECT_EQ(script->GetText(), "one");
    EXPECT_TRUE(history.Redo());
    EXPECT_EQ(script->GetText(), "pulled");
}

// The user gives a pulled text up, and the jump stops at another step, so that text is back. A second pull is another
// change: the undo asks about it.
TEST(UndoHistory, AYesOfAJumpThatStoppedIsNoneForALaterPull)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    int value = 0;
    bool refuse = false;
    IntegerState state{&value};
    state.RefuseApply = &refuse;
    auto edit = history.BeginInteractiveEdit("Value", IntegerTarget(state));
    edit.Preview([&value] { value = 1; });
    edit.Commit();
    auto script = ScriptHistoryDocument::Open("history-second-pull.cs", "one");
    EditScript(history, script, "two");
    history.CommitPendingEdit();
    script->MarkSaved();
    script->ReconcileDiskText("pulled");
    ASSERT_FALSE(history.Checkout(history.GetRootNodeId()));
    ASSERT_TRUE(history.GetRefusal().has_value());
    refuse = true;
    EXPECT_FALSE(history.ReplayAnyway(*history.GetRefusal()));
    ASSERT_EQ(script->GetText(), "pulled");

    script->ReconcileDiskText("pulled again");
    EXPECT_FALSE(history.Undo()) << "nobody gave the second pull up";
    EXPECT_EQ(script->GetText(), "pulled again");
    EXPECT_EQ(history.GetLastError(),
              "'history-second-pull.cs' changed since this step. Undo would take that change away.");
}

// Two scripts of one step were pulled. The second question names only the one that the user was not asked about.
TEST(UndoHistory, ASecondQuestionNamesOnlyTheChangeThatIsNew)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto first = ScriptHistoryDocument::Open("history-two-first.cs", "one");
    auto second = ScriptHistoryDocument::Open("history-two-second.cs", "one");
    history.BeginCompound("Two Scripts");
    EditScript(history, first, "two");
    EditScript(history, second, "two");
    history.EndCompound();
    for (const auto& script : {first, second})
    {
        script->MarkSaved();
        script->ReconcileDiskText("pulled");
    }
    ASSERT_FALSE(history.Undo());
    EXPECT_EQ(history.GetLastError(), "'history-two-second.cs' changed since this step. Undo would take that change away.");
    ASSERT_FALSE(history.ReplayAnyway(*history.GetRefusal()));
    EXPECT_EQ(history.GetLastError(),
              "'history-two-first.cs' changed since this step. Undo would take that change away.");
    ASSERT_TRUE(history.GetRefusal().has_value());
    EXPECT_TRUE(history.ReplayAnyway(*history.GetRefusal()));
    EXPECT_EQ(first->GetText(), "one");
    EXPECT_EQ(second->GetText(), "one");
}

// Two scripts in two folders have one name, and a pull gives both the same text. The user is asked for each of the two,
// and the second question says which one it is about.
TEST(UndoHistory, AYesForOneFileIsNoneForAnotherFileWithItsName)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto oak = ScriptHistoryDocument::Open("Trees/Oak/history-bark.cs", "one");
    auto birch = ScriptHistoryDocument::Open("Trees/Birch/history-bark.cs", "one");
    EditScript(history, oak, "two");
    EditScript(history, birch, "two");
    history.CommitPendingEdit();
    for (const auto& script : {oak, birch})
    {
        script->MarkSaved();
        script->ReconcileDiskText("pulled");
    }

    EXPECT_FALSE(history.Checkout(history.GetRootNodeId()));
    EXPECT_EQ(history.GetLastError(),
              "'history-bark.cs' changed since this step. Going to that step would take that change away.");
    ASSERT_TRUE(history.GetRefusal().has_value());
    EXPECT_FALSE(history.ReplayAnyway(*history.GetRefusal())) << "nobody was asked about the script in Oak";
    EXPECT_EQ(oak->GetText(), "pulled");
    EXPECT_EQ(birch->GetText(), "pulled");
    const std::string second = GameEngine::PathToNativeUtf8(std::filesystem::path("Oak") / "history-bark.cs");
    EXPECT_EQ(history.GetLastError(),
              "'" + second + "' changed since this step. Going to that step would take that change away.");
    ASSERT_TRUE(history.GetRefusal().has_value());
    EXPECT_TRUE(history.ReplayAnyway(*history.GetRefusal()));
    EXPECT_EQ(oak->GetText(), "one");
    EXPECT_EQ(birch->GetText(), "one");
}

// One step writes three files, and two of them have one name. The question tells the two apart.
TEST(UndoHistory, TheChangedFilesWithOneNameAreNamedWithTheirFolders)
{
    using GameEngine::Editor::HistoryReplayScope;
    HistoryReplayScope scope{GameEngine::Editor::ReplayConsent{}};
    const std::array<std::filesystem::path, 3> files{"Trees/Oak/Bark.material", "Trees/Birch/Bark.material",
                                                     "Trees/Oak/Leaf.material"};
    for (const std::filesystem::path& file : files)
        EXPECT_EQ(HistoryReplayScope::Ask(
                      {.Step = &file, .File = file, .Current = "pulled", .Expected = "two", .Shown = "one"}),
                  GameEngine::Editor::TextReplayAnswer::Refuse);

    std::vector<std::filesystem::path> names;
    for (const GameEngine::Editor::ChangedSinceStep& change : scope.GetStoppingChanges())
        names.push_back(GameEngine::PathFromUtf8(change.Name));
    EXPECT_EQ(names,
              (std::vector<std::filesystem::path>{"Oak/Bark.material", "Birch/Bark.material", "Leaf.material"}));
}

// Git gives a script other line ends, and no text changed.
TEST(UndoHistory, OtherLineEndsStopNoUndo)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto script = ScriptHistoryDocument::Open("history-line-ends.cs", "one\n");
    EditScript(history, script, "one\ntwo\n");
    script->MarkSaved();
    script->ReconcileDiskText("one\r\ntwo\r\n");
    EXPECT_TRUE(history.Undo());
    EXPECT_EQ(script->GetText(), "one\n");
}

// A pull took the saved edit out again. The undo then has nothing to write, and the edit stays in the step for the redo.
TEST(UndoHistory, AnUndoToTheTextThatAPullBroughtKeepsTheEditForTheRedo)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    for (const char* pulled : {"one\n", "one\r\n"})
    {
        SCOPED_TRACE(pulled);
        UndoRedoService history;
        auto script = ScriptHistoryDocument::Open("history-pulled-back.cs", "one\n");
        EditScript(history, script, "two\n");
        script->MarkSaved();
        script->ReconcileDiskText(pulled);

        EXPECT_TRUE(history.Undo()) << history.GetLastError();
        EXPECT_EQ(script->GetText(), pulled);
        EXPECT_EQ(history.GetUndoCount(), 0u);
        EXPECT_TRUE(history.Redo()) << history.GetLastError();
        EXPECT_EQ(script->GetText(), "two\n");
    }
}

// A step of an animation window can change the selection and not the text. Its replay is not left out.
TEST(UndoHistory, AStepWithOneTextOnBothSidesIsReplayed)
{
    using GameEngine::Editor::HistoryReplayScope;
    using GameEngine::Editor::TextReplayAnswer;
    const int step = 0;
    const HistoryReplayScope scope{GameEngine::Editor::ReplayConsent{}};
    EXPECT_EQ(HistoryReplayScope::Ask(
                  {.Step = &step, .File = "Walk.anim", .Current = "one", .Expected = "one", .Shown = "one"}),
              TextReplayAnswer::Write);
    EXPECT_EQ(HistoryReplayScope::Ask(
                  {.Step = &step, .File = "Walk.anim", .Current = "one", .Expected = "two", .Shown = "one"}),
              TextReplayAnswer::Nothing);
}

// The jump passes a step that needs no write first and is then refused by another one. Its way back writes nothing into
// the first script either: the pulled text is still there.
TEST(UndoHistory, TheWayBackOfARefusedJumpKeepsATextThatNeededNoWrite)
{
    using GameEngine::Editor::ScriptHistoryDocument;
    UndoRedoService history;
    auto changed = ScriptHistoryDocument::Open("history-way-back-changed.cs", "one");
    auto pulledBack = ScriptHistoryDocument::Open("history-way-back-pulled.cs", "one");
    EditScript(history, changed, "two");
    EditScript(history, pulledBack, "two");
    history.CommitPendingEdit();
    changed->MarkSaved();
    changed->ReconcileDiskText("pulled");
    pulledBack->MarkSaved();
    pulledBack->ReconcileDiskText("one");

    EXPECT_FALSE(history.Checkout(history.GetRootNodeId()));
    EXPECT_EQ(changed->GetText(), "pulled");
    EXPECT_EQ(pulledBack->GetText(), "one") << "the way back took the pulled text away";

    ASSERT_TRUE(history.GetRefusal().has_value());
    EXPECT_TRUE(history.ReplayAnyway(*history.GetRefusal()));
    EXPECT_TRUE(history.Redo());
    EXPECT_EQ(changed->GetText(), "pulled");
    EXPECT_TRUE(history.Redo());
    EXPECT_EQ(pulledBack->GetText(), "two");
}
