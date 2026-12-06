#include "AgentSetupNotice.h"

#include "UI/Controls/InspectorNotice.h"
#include "UI/UIElement.h"

#include <utility>

namespace GameEngine
{
namespace
{
constexpr const char* kHiddenClass = "hidden";
constexpr const char* kSetUpLabel = "Set up...";
constexpr const char* kSetUpTooltip = "Opens Settings > AI Assistant, where the connection is set up.";
constexpr const char* kCheckLabel = "Check";
constexpr const char* kCheckTooltip = "Runs the setup checks now: the program and its login, or the API key.";
} // namespace

AgentSetupNotice::AgentSetupNotice(std::function<void()> setUp, std::function<void()> check)
    : m_SetUp(std::move(setUp))
    , m_Check(std::move(check))
{
}

void AgentSetupNotice::Bind(UIElement& host, EditorUI::InspectorNotice& notice)
{
    m_Host = &host;
    m_Notice = &notice;
    Apply();
}

void AgentSetupNotice::Unbind()
{
    m_Host = nullptr;
    m_Notice = nullptr;
}

void AgentSetupNotice::Show(AgentSetupWatch::State state, const std::string& problem, bool checkFirst)
{
    m_State = state;
    m_Problem = problem;
    m_CheckFirst = checkFirst;
    Apply();
}

// The main action is the notice's first; InspectorNotice draws both actions alike.
void AgentSetupNotice::Apply()
{
    if (!m_Host || !m_Notice)
        return;
    if (m_State != AgentSetupWatch::State::NotReady)
    {
        m_Host->AddClass(kHiddenClass);
        return;
    }
    if (m_CheckFirst)
    {
        m_Notice->SetAction(kCheckLabel, kCheckTooltip, m_Check);
        m_Notice->SetSecondAction(kSetUpLabel, kSetUpTooltip, m_SetUp);
    }
    else
    {
        m_Notice->SetAction(kSetUpLabel, kSetUpTooltip, m_SetUp);
        m_Notice->SetSecondAction(kCheckLabel, kCheckTooltip, m_Check);
    }
    m_Notice->SetText(m_Problem);
    m_Host->RemoveClass(kHiddenClass);
}
} // namespace GameEngine
