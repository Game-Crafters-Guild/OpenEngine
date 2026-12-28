#pragma once

#include <functional>
#include <string>

namespace GameEngine
{
class UIElement;
}

namespace GameEngine::Editor
{
class EditWindowScope;

/// What a question before an edit shows.
struct EditQuestion
{
    std::string Title;
    std::string Text;
    std::string ConfirmLabel;
};

/// Asks `question` on `host`, a window root, before an edit of an object. `onConfirm` runs on the confirming answer.
/// When `scope`, the scope of the object, closes or loses its object, the question goes without an answer. A null
/// `scope` is for an opener without one: the question stays until the answer.
void AskBeforeEdit(UIElement& host, EditWindowScope* scope, const EditQuestion& question,
                   std::function<void()> onConfirm);

} // namespace GameEngine::Editor
