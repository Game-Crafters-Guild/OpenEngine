#pragma once

// Synthetic pointer event helpers shared by Editor UI tests.

#include "UI/UIElement.h"
#include "UI/UIEvents.h"

namespace EditorTesting
{

// Dispatches a primary-button pointer event directly to `element` at horizontal position `positionX`.
inline void SendLabelMouse(GameEngine::UIElement& element, GameEngine::EventId eventId, float positionX)
{
    GameEngine::UIEvent event{};
    event.Id = eventId;
    event.Target = &element;
    event.CurrentTarget = &element;
    event.Button = 0;
    event.X = positionX;
    element.DispatchEvent(event);
}

} // namespace EditorTesting
