#pragma once

#include "Mathematics/Vector2.h"

namespace GameEngine
{
class UIElement;
class UIManager;

namespace UI
{

/// True when the manager's keyboard focus resolves to this element or one of
/// its descendants.
///
/// An ad-hoc key handler that acts on a chord must gate on this. UIManager
/// bubbles an unhandled key from the HOVERED element as well as the focused one
/// (UIManager::DispatchInputEvent), so a handler that tests only the chord also
/// runs while its element is merely under the pointer — and the e.Stop() that
/// keeps one keystroke from firing twice then swallows the application binding
/// on that keystroke instead.
bool FocusIsInside(const UIElement& element);

/// True when the manager's focused element edits text: a text field, a text area, or an element
/// inside one. With `within`, the focused element is also `within` or one of its descendants.
///
/// A shortcut that is also a typed character, and a rebuild that would end an edit, gate on this.
bool FocusIsInTextInput(const UIManager& manager, const UIElement* within = nullptr);

/// True when a primary press at `point` (UI pixels, last layout) goes to an element other than the root, or an
/// open popup takes it, by the router's own press rule (UIManager::RoutePointerPress). `outReceiver` gets the
/// receiving element, or null. The call moves no hover, sends no event and allocates nothing. Main thread only.
bool TakesPointerPressAt(const UIManager& manager, Mathematics::Vector2 point, UIElement** outReceiver = nullptr);

} // namespace UI
} // namespace GameEngine
