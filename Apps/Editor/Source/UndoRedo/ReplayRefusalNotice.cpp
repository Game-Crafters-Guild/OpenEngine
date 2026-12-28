#include "UndoRedo/ReplayRefusalNotice.h"

#include "SceneView/SceneViewNoticeOverlay.h"
#include "UndoRedo/UndoRedoService.h"

#include <utility>

namespace GameEngine::Editor
{

ReplayRefusalNotice::ReplayRefusalNotice(UndoRedoService& history)
    : m_History(std::make_shared<UndoRedoService*>(&history))
{
    m_Refused = history.ReplayRefused().Subscribe(
        [held = std::weak_ptr(m_History)](const UndoRedoService::ReplayRefusal& refusal)
        {
            SceneViewNoticeAction anyway;
            if (!refusal.AnywayLabel.empty())
                anyway = {.Label = refusal.AnywayLabel,
                          .Tooltip = refusal.AnywayTooltip,
                          .OnAction = [held, refusal]
                          {
                              const std::shared_ptr<UndoRedoService*> history = held.lock();
                              // A newer change of the document has a notice of its own.
                              if (history && !(*history)->ReplayAnyway(refusal) && !(*history)->GetRefusal())
                                  ShowSceneViewNoticeOrDialog("Undo History", (*history)->GetLastError());
                          }};
            ShowSceneViewNoticeOrDialog("Undo History", refusal.Text, std::move(anyway));
        });
}

} // namespace GameEngine::Editor
