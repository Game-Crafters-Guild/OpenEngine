#pragma once

#include "UI/UiCoalescedPost.h"
#include "VersionControl/EditorVersionControlService.h"
#include "VersionControl/SceneDiff/SceneDiff.h"

#include <memory>

namespace GameEngine
{
struct EditorContext;
class InspectorPanel;
class INativeContextMenu;

namespace Editor
{
// Owns Inspector scene-diff state, VCS notifications, decoration, and property
// actions. InspectorPanel delegates to this controller and remains concerned
// with building and refreshing the underlying Inspector UI.
class InspectorVcsController final
{
  public:
    explicit InspectorVcsController(InspectorPanel& panel);
    ~InspectorVcsController();

    void SetContext(const EditorContext* context);
    void ApplyDecorations();

  private:
    void ShowPropertyContextMenu(const ScenePropertyDiff& property, float x, float y);
    void RevertProperty(const ScenePropertyDiff& property);
    void DetachService();

    InspectorPanel& m_Panel;
    EventSubscription m_AnswersSubscription;
    // Cancelled before this controller dies, so an already-queued refresh cannot reach it.
    UI::UiCoalescedPost m_AnswersRefresh;
    std::unique_ptr<INativeContextMenu> m_ContextMenu;
};

} // namespace Editor
} // namespace GameEngine
