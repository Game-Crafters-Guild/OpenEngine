#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace GameEngine::Editor
{
/// The GetTypeName of a step that only changes a panel's selection.
inline constexpr const char* kSelectionStepTypeName = "Selection";

/// True when `typeName` (a step's GetTypeName) is a selection step's: the step changes no document.
inline bool IsSelectionStepTypeName(const char* typeName)
{
    return std::strcmp(typeName, kSelectionStepTypeName) == 0;
}

/// What one replay of a step did to its target.
enum class ReplayResult : std::uint8_t
{
    /// The target took the write.
    Written,
    /// The target is gone, so nothing was written. The step still moves.
    PassedOver,
    /// The target exists and refused the write. Nothing changed, and the replay stops.
    Refused,
};

// Editor-side command interface used by UndoRedoService.
// Commands are expected to be deterministic and reversible.
class IEditorCommand
{
public:
    virtual ~IEditorCommand() = default;

    // Human-readable label for debugging/UI (ownership stays with command).
    virtual const char* GetName() const = 0;
    /// Stored before/after values for the history row, independent of the current document state.
    virtual std::string GetDescription() const { return {}; }
    /// The history row's title: the object the step changed and what changed on it ("Sun: Position"),
    /// read when the step was made. The name when the step does not know its object.
    virtual std::string GetTitle() const { return GetName(); }

    // Stable type identifier for tooling/inspection (e.g. undo-stack dumps).
    // Defaults to a generic label; commands whose identity matters for debugging
    // (DeleteEntitiesCommand vs WorldSnapshotCommand, etc.) override it.
    virtual const char* GetTypeName() const { return "Command"; }

    // Apply the command.
    virtual void Do() = 0;

    // Revert the command.
    virtual void Undo() = 0;

    // Optional explicit redo hook (default re-applies Do()).
    virtual void Redo() { Do(); }

    /// A replay that is not Written leaves the command's targets unchanged.
    virtual ReplayResult TryUndo() { Undo(); return ReplayResult::Written; }
    virtual ReplayResult TryRedo() { Redo(); return ReplayResult::Written; }
    virtual void NotifyReplay() {}

    virtual bool IsContinuous() const { return false; }
    virtual bool IsNoOp() const { return false; }

    // Optional merge/coalescing support (not required for interactive edits that
    // already commit a single command).
    virtual bool CanMergeWith(const IEditorCommand& /*other*/) const { return false; }
    virtual bool MergeWith(const IEditorCommand& /*other*/) { return false; }

    /// The bytes of state this step keeps for undo and redo that no earlier step keeps,
    /// such as the chunks a stroke wrote. The history's memory limit adds them up.
    virtual std::size_t EstimateMemoryBytes() const { return 0; }
};

} // namespace GameEngine::Editor
