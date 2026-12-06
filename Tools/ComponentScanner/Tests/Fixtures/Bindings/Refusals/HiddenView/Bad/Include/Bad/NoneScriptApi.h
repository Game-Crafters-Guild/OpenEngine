#pragma once

// The None script module: its event alone gives it a view of an entity, and the member Entity.None hides that view.
// Never compiled: the scanner reads it.

#include "ECS/ECS.h"
#include "Types/ScriptCallback.h"

namespace GameEngine::Bad
{

/// The entity was pushed.
// @ge-script
struct Pushed
{
    ECS::EntityHandle self;
};

} // namespace GameEngine::Bad

namespace GameEngine::Bad::Script
{

/// Calls the handler when the entity is pushed.
// @ge-script-event PhysicsStep
SubscriptionId SubscribePushed(ECS::EntityHandle scope, ScriptCallback<Pushed> callback);

/// Stops the calls of SubscribePushed.
// @ge-script-event
void UnsubscribePushed(SubscriptionId subscription);

} // namespace GameEngine::Bad::Script
