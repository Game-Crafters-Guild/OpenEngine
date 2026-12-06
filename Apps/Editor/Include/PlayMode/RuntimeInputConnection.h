#pragma once

namespace GameEngine
{
class UIElement;
}

namespace GameEngine::Input
{
class InputSystem;
}

namespace GameEngine::Editor
{

/// Tells the game's input system where the window feeding it stands, when game
/// input switches on (play starts with the Game View active, or the Game View
/// becomes the active tab). The window reports focus only when it changes, so
/// the sink is told now; the pointer is placed by the next move that reaches it.
void ConnectRuntimeInput(Input::InputSystem& runtimeInput, bool windowFocused);

/// Puts the game's input system into the state of one that hears nothing from
/// the editor window: called when game input switches off (play stops, or the
/// Game View stops being the active tab). Nothing is routed to the sink until it
/// switches back on, so anything it still held would outlive the input that set it.
void DisconnectRuntimeInput(Input::InputSystem& runtimeInput);

/// Gives the game's input system the Game View's viewport as the play surface: its size in
/// layout units, the units of the pointer that WindowInputRouter::ClientToSurfaceLocal maps
/// onto the viewport, and `uiContentScale`, the pixels the Game View draws per layout unit.
/// Called every frame for the window whose Game View is the active tab.
void PublishPlaySurfaceSize(Input::InputSystem& runtimeInput, const UIElement& gameViewport, float uiContentScale);

} // namespace GameEngine::Editor
