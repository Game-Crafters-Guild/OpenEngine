#include "ProviderButton/ProviderButtonState.h"

#include "AgentConversationController.h"
#include "AgentStatusMessages.h"
#include "AiAssistantSettings.h"
#include "ModelDisplayName.h"
#include "Providers/ClaudeApiProvider.h"

#include "Types/StringUtils.h"

#include <span>

namespace GameEngine
{
namespace
{
constexpr const char* kSeparator = " · ";
constexpr const char* kCodexOwnModel = "Codex's own model, set in its config.toml";
constexpr const char* kCheckingSentence = "Checking the setup...";
constexpr const char* kReadySentence = "Ready.";
constexpr const char* kLimitedLead = "Ready, limited: conversation only. ";
constexpr const char* kKeyNotCheckedSentence =
    "Ready, limited: the key could not be checked. Check the network, then click Check setup.";
constexpr const char* kProgramNotCheckedSentence =
    "Not checked yet: the program and its login are checked at the first prompt, or by Check setup.";
constexpr const char* kKeyNotCheckedYetSentence =
    "Not checked yet: the key is checked at the first prompt, or by Check setup.";

// `parts` joined by " · ", the empty ones left out.
std::string Joined(std::initializer_list<std::string_view> parts)
{
    std::vector<std::string_view> shown;
    for (const std::string_view part : parts)
        if (!part.empty())
            shown.push_back(part);
    return Join(shown, kSeparator);
}

// The label of the effort `effortId` of `providerId`; empty for a provider without effort levels.
std::string_view EffortLabel(std::string_view providerId, std::string_view effortId)
{
    for (const AiAssistantSettings::Choice& choice : AiAssistantSettings::EffortChoices(providerId))
        if (choice.Id == effortId)
            return choice.Label;
    return {};
}

// The menu row's word for a failed setup.
const char* FailedWord(AgentSetupWatch::ProblemKind problem)
{
    switch (problem)
    {
    case AgentSetupWatch::ProblemKind::ProgramMissing:
        return "Not installed";
    case AgentSetupWatch::ProblemKind::SignedOut:
        return "Signed out";
    case AgentSetupWatch::ProblemKind::KeyMissing:
        return "No key";
    case AgentSetupWatch::ProblemKind::None:
    case AgentSetupWatch::ProblemKind::Other:
        break;
    }
    return kNotReadyStatus;
}

ProviderStateView Limited(std::string_view refusal)
{
    return {.Dot = EditorUI::StatusDot::State::Warning,
            .Word = kReadyLimitedStatus,
            .Sentence = refusal.empty() ? std::string(kKeyNotCheckedSentence) : kLimitedLead + std::string(refusal),
            .StatusLine = kReadyLimitedStatus};
}
} // namespace

ProviderStateView DescribeProviderState(const ProviderStateInput& input)
{
    ProviderStateView view;
    if (input.Setup == AgentSetupWatch::State::Checking || input.ActingCheckRunning)
        view = {.Dot = EditorUI::StatusDot::State::Running,
                .Word = kCheckingSetupStatus,
                .Sentence = kCheckingSentence,
                .StatusLine = kCheckingSetupStatus};
    else if (input.Setup == AgentSetupWatch::State::NotReady)
    {
        // One word for one state: the row's word names the state in the status line, and leads the sentence
        // unless the finding already names it ("Signed out.", "No Claude API key is saved.").
        const std::string word = FailedWord(input.Problem);
        const bool findingNamesState = input.Problem == AgentSetupWatch::ProblemKind::SignedOut ||
                                       input.Problem == AgentSetupWatch::ProblemKind::KeyMissing;
        std::string sentence = input.ProblemText.empty() ? word + "."
                               : findingNamesState       ? std::string(input.ProblemText)
                                                         : word + ": " + std::string(input.ProblemText);
        view = {.Dot = EditorUI::StatusDot::State::Failed,
                .Word = word,
                .Sentence = std::move(sentence),
                .StatusLine = word};
    }
    else if (input.Setup == AgentSetupWatch::State::ReadyLimited)
        view = Limited(input.ActingRefusal);
    else if (input.Setup == AgentSetupWatch::State::Ready)
        view = input.ActingRefusal.empty()
                   ? ProviderStateView{.Dot = EditorUI::StatusDot::State::Ready,
                                       .Word = kReadyStatus,
                                       .Sentence = kReadySentence,
                                       .StatusLine = kReadyStatus}
                   : Limited(input.ActingRefusal);
    else
        view = {.Dot = EditorUI::StatusDot::State::Idle,
                .Word = kNotCheckedStatus,
                .Sentence = input.ProviderId == ClaudeApiProvider::kId ? kKeyNotCheckedYetSentence
                                                                       : kProgramNotCheckedSentence,
                .StatusLine = kNotCheckedStatus};
    view.StatusLine = std::string(AiAssistantSettings::ProviderChoiceOf(input.ProviderId).Label) + ": " +
                      view.StatusLine;
    return view;
}

std::vector<std::string> ProviderButtonTexts(std::string_view providerId)
{
    const AiAssistantSettings::ProviderChoice& choice = AiAssistantSettings::ProviderChoiceOf(providerId);
    const std::string model = AiAssistantSettings::Model(providerId);
    const std::string_view effort = EffortLabel(providerId, AiAssistantSettings::Effort(providerId));
    std::string wholeModel = model;
    std::string shortModel = model;
    if (!AiAssistantSettings::ModelChoices(providerId).empty())
    {
        const std::string answered = AiAssistantSettings::AnsweredModel(providerId, model);
        wholeModel = AiAssistantSettings::ModelLabel(providerId, model);
        shortModel = ModelDisplayName(answered.empty() ? model : answered);
    }
    std::vector<std::string> texts;
    for (std::string text : {Joined({choice.Label, wholeModel, effort}), Joined({choice.Label, shortModel, effort}),
                             Joined({choice.Assistant, shortModel, effort}), Joined({choice.Assistant, shortModel}),
                             std::string(choice.Assistant)})
        if (texts.empty() || texts.back() != text)
            texts.push_back(std::move(text));
    return texts;
}

std::string ProviderTooltipChoice(std::string_view providerId)
{
    if (AiAssistantSettings::ModelChoices(providerId).empty() && AiAssistantSettings::Model(providerId).empty())
        return Joined({AiAssistantSettings::ProviderChoiceOf(providerId).Label, kCodexOwnModel});
    return ProviderButtonTexts(providerId).front();
}

std::vector<std::string> ProviderButtonWidthTexts()
{
    std::vector<std::string> texts;
    for (const AiAssistantSettings::ProviderChoice& provider : AiAssistantSettings::ProviderChoices())
    {
        const std::span<const AiAssistantSettings::Choice> models = AiAssistantSettings::ModelChoices(provider.Id);
        // A model typed as free text does not widen the button: the label cuts a long one.
        if (models.empty())
        {
            texts.push_back(std::string(provider.Label));
            continue;
        }
        const std::span<const AiAssistantSettings::Choice> efforts = AiAssistantSettings::EffortChoices(provider.Id);
        for (const AiAssistantSettings::Choice& model : models)
            for (const std::string& name :
                 {std::string(model.Label), AiAssistantSettings::ModelLabel(provider.Id, model.Id)})
            {
                if (efforts.empty())
                    texts.push_back(Joined({provider.Label, name}));
                for (const AiAssistantSettings::Choice& effort : efforts)
                    texts.push_back(Joined({provider.Label, name, effort.Label}));
            }
    }
    return texts;
}

void CheckProviderSetup(AgentSetupWatch& watch, AgentConversationController& controller)
{
    // First, so the watch and the controller both take the new setup generation as seen.
    AiAssistantSettings::CheckSetupAgain();
    watch.CheckNow();
    controller.CheckActing();
}
} // namespace GameEngine
