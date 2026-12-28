#pragma once

#include <filesystem>
#include <functional>
#include <string_view>

namespace GameEngine
{
class UIElement;
}

namespace GameEngine::Editor
{

/// The root of the window that shows `element`, or `element` itself when no window shows it.
UIElement& WindowRootOf(UIElement& element);

/// What each answer of AskAboutChangedFile does. An empty one only closes the question.
struct ChangedFileAnswers
{
    std::function<void()> Replace;
    std::function<void()> Reload;
    std::function<void()> Cancel;
};

/// Asks what a save does when `file` changed on disk and its document, a `kind` ("Graph"), did not take the new text:
/// Replace Disk Version, Reload from Disk or Cancel. Enter answers Cancel, because each of the other two loses a text.
/// The question covers the window of `anchor`, or `anchor` itself when no window shows it. A window shows one such
/// question: a second one cancels the first. The function that it gives cancels this question while it waits, for a panel
/// that closes with its document, and does nothing after an answer.
std::function<void()> AskAboutChangedFile(UIElement& anchor, std::string_view kind, const std::filesystem::path& file,
                                          ChangedFileAnswers answers);

/// Cancels each question of AskAboutChangedFile that waits, in every window. For a discard of all unsaved edits: an
/// answer after it would write edits that the user chose not to save. Main thread only.
void CancelChangedFileQuestions();

} // namespace GameEngine::Editor
