#pragma once

#include "UndoRedo/UndoRedoService.h"

#include <cstddef>

namespace GameEngine::Editor
{

/// The applied step at `index`; index 0 is the oldest. An index out of range throws, which fails the test.
inline const HistoryGraph::Node& UndoStepAt(const UndoRedoService& undo, std::size_t index)
{
    return *undo.FindHistoryNode(undo.GetUndoPath().at(index));
}

/// The applied step that Undo reverts next. An empty history throws, which fails the test.
inline const HistoryGraph::Node& NewestUndoStep(const UndoRedoService& undo)
{
    return UndoStepAt(undo, undo.GetUndoPath().size() - 1);
}

} // namespace GameEngine::Editor
