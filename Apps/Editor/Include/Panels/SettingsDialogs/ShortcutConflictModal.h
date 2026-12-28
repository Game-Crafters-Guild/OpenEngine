#pragma once

#include "UI/UIElement.h"

#include <functional>
#include <string>

namespace GameEngine
{

/// Asks what to do with a shortcut that another action has. Removes itself after the answer.
/// Takes the focus when it gets into a window.
class ShortcutConflictModal final : public UIElement
{
public:
    /// The text of the question, and what each answer does. The button of an empty answer is hidden.
    struct Question
    {
        std::string Title;
        std::string Message;
        std::string ReassignLabel;
        std::function<void()> Reassign;     ///< Enter gives this answer too.
        std::function<void()> Swap;
        std::function<void()> AddAlternate;
        std::function<void()> Cancel;       ///< Escape gives this answer too.
    };

    explicit ShortcutConflictModal(Question question);

private:
    void OnOwnerManagerChanged(UIManager* owner) override;
    void BindButton(StringId button, const std::function<void()>& answer);
    // Runs `answer` once and closes the dialog.
    void Give(const std::function<void()>& answer);

    Question m_Question;
    bool m_IsAnswered = false;
};

} // namespace GameEngine
