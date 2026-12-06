#include "DayCycle/DayCycleWindow/DayCycleWindowRegistration.h"

#include "DayCycle/DayCycleEditorServices.h"
#include "DayCycle/DayCycleWindow/DayCycleWindow.h"
#include "DayCycle/DayCycleWorkingCopy.h"
#include "Editor/Registries/EditorPanelRegistry.h"
#include "EditorChangeNotifications.h"
#include "UI/Controls/EntityLink.h"

#include <memory>
#include <utility>

namespace GameEngine::Editor
{

void RegisterDayCycleWindow(UndoRedoService* undo, EditorChangeNotifications& notifications,
                            std::function<bool()> isPlaying)
{
    // The editor's notifications outlive every registration: the subscription is never ended.
    DayCycleWorkingCopy::CloseAllOnProjectSwitch(notifications);

    EditorPanelDescriptor descriptor;
    descriptor.PanelId = kDayCycleWindowPanelId;
    descriptor.Title = "Day Cycle";
    descriptor.Factory = [undo, notifications = &notifications,
                          isPlaying = std::move(isPlaying)]() -> std::unique_ptr<UIElement> {
        return std::make_unique<DayCycleWindow>(
            EditorDayCycleServices(undo, notifications, &EditorUI::EditorSelectedEntities, isPlaying));
    };
    EditorPanelRegistry::Get().RegisterPanel(std::move(descriptor));
}

} // namespace GameEngine::Editor
