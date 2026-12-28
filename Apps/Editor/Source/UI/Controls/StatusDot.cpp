#include "UI/Controls/StatusDot.h"

#include "UI/Registration/ElementRegistration.h"

#include <memory>

namespace GameEngine::EditorUI
{
namespace
{

constexpr const char* kStyleAssetPath = "UI/controls/StatusDot/StatusDot.css";
constexpr const char* kBaseClass = "status-dot";
constexpr const char* kStateClasses[] = {"status-dot-idle", "status-dot-running", "status-dot-ready",
                                         "status-dot-warning", "status-dot-failed"};

const char* StateClass(StatusDot::State state)
{
    return kStateClasses[static_cast<size_t>(state)];
}

} // namespace

StatusDot::StatusDot()
{
    RequestSubtreeStyleAssetPath(kStyleAssetPath, "editor");
    AddClass(kBaseClass);
    AddClass(StateClass(m_State));
}

void StatusDot::SetState(State state)
{
    if (state == m_State)
        return;
    RemoveClass(StateClass(m_State));
    m_State = state;
    AddClass(StateClass(m_State));
}

} // namespace GameEngine::EditorUI

namespace RegisterStatusDot
{
static auto s_RegisterStatusDot = GameEngine::UIRegistration::RegisterWithFactory<GameEngine::EditorUI::StatusDot>(
    "StatusDot", []() { return std::make_unique<GameEngine::EditorUI::StatusDot>(); });
}
