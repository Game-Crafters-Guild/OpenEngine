#pragma once

namespace GameEngine
{
class UIManager;
}

namespace GameEngine::Editor
{
/// True while a window holds typed text that nothing took yet: in its focused text field, or in a text area of an
/// Inspector, where a comment also waits without the focus. A panel with a document of its own is not asked.
bool HoldsUncommittedText(const UIManager& window);

/// True while the user drags something in a window, or has a drop-down list, a menu or a search dialog open there.
bool HoldsDragOrPopup(const UIManager& window);
} // namespace GameEngine::Editor
