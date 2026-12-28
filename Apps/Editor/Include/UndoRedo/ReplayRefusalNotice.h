#pragma once

#include "Events/Event.h"

#include <memory>

namespace GameEngine::Editor
{
class UndoRedoService;

/// Tells the user why an undo or a redo was refused. When a document changed since the step, a button takes the change
/// away anyway. It shows the notice for each refusal of `history`, whoever asked for the replay. Main thread only.
class ReplayRefusalNotice
{
  public:
    explicit ReplayRefusalNotice(UndoRedoService& history);

  private:
    // The history while this object lives: the notice, and its button, can stay longer.
    std::shared_ptr<UndoRedoService*> m_History;
    EventSubscription m_Refused;
};

} // namespace GameEngine::Editor
