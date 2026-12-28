#pragma once

#include "AgentSetupWatch.h"

#include <functional>
#include <string>

namespace GameEngine
{
class UIElement;
namespace EditorUI
{
class InspectorNotice;
}

/// The AI Assistant panel's setup notice above the prompt: shown while the provider is not ready,
/// with the finding, Open settings and Check setup. Show() sets it from the watch's state any number
/// of times; a state shown before Bind() shows once the layout binds.
class AgentSetupNotice
{
public:
    AgentSetupNotice(std::function<void()> setUp, std::function<void()> check);

    /// The notice's elements from the panel's layout; they must outlive this object or a later Bind().
    void Bind(UIElement& host, EditorUI::InspectorNotice& notice);
    /// Forgets the elements of a layout that no longer binds; the state is kept for the next Bind().
    void Unbind();
    /// `checkFirst`: Check setup is the notice's main action (a login the user fixes outside the
    /// editor); otherwise Open settings is.
    void Show(AgentSetupWatch::State state, const std::string& problem, bool checkFirst);

private:
    void Apply();

    std::function<void()> m_SetUp;
    std::function<void()> m_Check;
    UIElement* m_Host = nullptr;
    EditorUI::InspectorNotice* m_Notice = nullptr;
    AgentSetupWatch::State m_State = AgentSetupWatch::State::Checking;
    std::string m_Problem;
    bool m_CheckFirst = false;
};
} // namespace GameEngine
