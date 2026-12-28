#pragma once

#include "AgentSetupWatch.h"

#include "UI/Controls/StatusDot.h"

#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
class AgentConversationController;

/// What decides the state a provider shows: its setup watch and the controller's tools answer.
struct ProviderStateInput
{
    std::string_view ProviderId;
    AgentSetupWatch::State Setup = AgentSetupWatch::State::Checking;
    AgentSetupWatch::ProblemKind Problem = AgentSetupWatch::ProblemKind::None;
    /// While NotReady: the finding and its fix (AgentSetupWatch::Problem()).
    std::string_view ProblemText;
    /// Why the provider answers as a conversation only; empty when it can act or no check answered.
    std::string_view ActingRefusal;
    bool ActingCheckRunning = false;
};

/// The state of one provider in words and as a dot, as the provider button, its menu and the
/// panel's status line show it. The dot never stands alone: Word and Sentence say the state.
struct ProviderStateView
{
    EditorUI::StatusDot::State Dot = EditorUI::StatusDot::State::Idle;
    /// The menu row's word: "Ready", "Signed out", "Not installed".
    std::string Word;
    /// The tooltip's and the menu's state sentence, with the fix when something failed.
    std::string Sentence;
    /// The status line before the first message: "Claude (Subscription): Not checked".
    std::string StatusLine;

    bool operator==(const ProviderStateView&) const = default;
};

/// The state `input` shows. Pure: no UI and no I/O.
ProviderStateView DescribeProviderState(const ProviderStateInput& input);

/// The provider button's texts for `providerId` as the settings store its choice now, whole first,
/// then shorter: without "(latest)", without the sign-in method, without the effort, then the
/// assistant alone. Each text differs from the one before it.
std::vector<std::string> ProviderButtonTexts(std::string_view providerId);
/// The whole choice for the tooltip's first line: "Claude (Subscription) · Opus (latest) · High";
/// "Codex (Subscription) · Codex's own model, set in its config.toml" while no Codex model is set.
std::string ProviderTooltipChoice(std::string_view providerId);
/// Every whole text the button can show over all providers, models and efforts, so its width
/// never moves with the choice.
std::vector<std::string> ProviderButtonWidthTexts();

/// Check setup, from the provider menu and the setup notice: a program installed since is found
/// (AiAssistantSettings::CheckSetupAgain), then `watch` runs the whole check of its provider and
/// `controller` its tools check. Both run as jobs; the call returns at once. UI thread only.
void CheckProviderSetup(AgentSetupWatch& watch, AgentConversationController& controller);
} // namespace GameEngine
