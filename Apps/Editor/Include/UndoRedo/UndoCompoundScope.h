#pragma once

#include "UndoRedo/UndoRedoService.h"

#include <string>
#include <utility>

namespace GameEngine::Editor
{

/// Holds one undo compound open for a scope, so each return and each exception closes it. A compound that stays open
/// takes every later command of the session.
class UndoCompoundScope
{
public:
    /// Does nothing when `undo` is null.
    UndoCompoundScope(UndoRedoService* undo, std::string name) : m_Undo(undo)
    {
        if (m_Undo)
            m_Undo->BeginCompound(std::move(name));
    }
    ~UndoCompoundScope()
    {
        if (m_Undo)
            m_Undo->EndCompound();
    }
    UndoCompoundScope(const UndoCompoundScope&) = delete;
    UndoCompoundScope& operator=(const UndoCompoundScope&) = delete;

private:
    UndoRedoService* m_Undo = nullptr;
};

} // namespace GameEngine::Editor
