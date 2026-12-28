#pragma once

#include "AssistantMode.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace Editor
{
struct SettingsCategoryDescriptor;
}

/// The AI Assistant's user settings: which connection the panel talks to, each
/// connection's model, the Claude session's effort (and, in memory, the model that
/// answered each), the two CLI executables, the Node.js executable that runs the
/// editor's MCP server and the mode new conversations start in, kept in the editor
/// preferences under `aiAssistant.*`; and each local session's last session and its
/// mode per project, kept in the per-user settings of that project. The Claude API key is not a
/// setting: it is kept in the system's credential store (ApiKeyStore).
class AiAssistantSettings
{
public:
    /// The settings page id and the prefix of every preference key.
    static constexpr std::string_view kCategoryId = "aiAssistant";

    /// A value the user can choose: a model or an effort.
    struct Choice
    {
        /// The stored value: a model as the connection names it, an effort level.
        std::string_view Id;
        /// What the settings page and the panel show.
        std::string_view Label;
    };
    /// An assistant the setup page offers as its first step.
    struct AssistantChoice
    {
        std::string_view Name;
        /// One line under the name: who makes it and what it can do in the editor.
        std::string_view Line;
    };
    /// A connection: an assistant and the way it signs in, the setup page's second step.
    struct ProviderChoice
    {
        /// The stored value: the provider's IAgentProvider::Id().
        std::string_view Id;
        /// "Assistant (Method)", the name the settings page and the panel show.
        std::string_view Label;
        /// An AssistantChoice::Name.
        std::string_view Assistant;
        /// How the assistant signs in: "Subscription", "API key".
        std::string_view Method;
        /// One line under the method: whose account or key it uses.
        std::string_view MethodLine;
        /// What the method needs and what the assistant can do with it.
        std::string_view MethodNeeds;
    };
    /// Every assistant that has a connection, in the order the setup page shows them.
    static std::span<const AssistantChoice> AssistantChoices();
    /// Every connection, grouped by assistant, in the order the settings page and the panel list them.
    static std::span<const ProviderChoice> ProviderChoices();
    /// The connections of `assistant`, its first method first; empty for an unknown assistant.
    static std::vector<ProviderChoice> MethodChoices(std::string_view assistant);
    /// The connection of `providerId`; the Claude session's for an unknown id.
    static const ProviderChoice& ProviderChoiceOf(std::string_view providerId);

    /// The connection id the panel uses (an IAgentProvider::Id()); the Claude
    /// session when none was chosen or the stored one is unknown.
    static std::string Provider();
    /// Stores the connection id; an unknown id is ignored.
    static void SetProvider(const std::string& providerId);
    /// Chooses `assistant` with its first method, unless the stored connection is already one of
    /// its methods; an assistant without a connection is ignored.
    static void SetAssistant(std::string_view assistant);
    /// Counts the SetProvider() calls that changed the stored connection in this
    /// process, so an open panel can follow a choice made on the settings page.
    static uint64_t ProviderGeneration();

    /// The models the settings page and the panel offer for `providerId`, the initial
    /// choice first; empty for a connection whose model is free text (Codex). The
    /// Claude session offers the CLI's family aliases, never a version.
    static std::span<const Choice> ModelChoices(std::string_view providerId);
    /// The model a turn of `providerId` asks for: the stored ModelChoices() id, the
    /// first one when none is stored or the stored one is no longer offered (said once
    /// in the log); Codex's free text, empty for its own default.
    static std::string Model(std::string_view providerId);
    /// Stores `modelId` for `providerId`: Codex's free text as typed (empty for its own default), else
    /// a ModelChoices() id; an id outside ModelChoices() is ignored.
    static void SetModel(std::string_view providerId, std::string_view modelId);
    /// What the panel and the settings page call `modelId` of `providerId`: the model
    /// that last answered a turn asking for it ("Opus 5.5", AnsweredModel()), else its
    /// ModelChoices() label ("Opus (latest)"), else the id in its vendor's words.
    static std::string ModelLabel(std::string_view providerId, std::string_view modelId);
    /// The model that answered this process's last successful turn of `providerId`
    /// that asked for `modelId`, as the provider named it; empty until one has.
    static std::string AnsweredModel(std::string_view providerId, std::string_view modelId);
    /// Records the model that answered a successful turn of `providerId` that asked
    /// for `modelId`; a change bumps ModelGeneration().
    static void SetAnsweredModel(std::string_view providerId, std::string_view modelId,
                                 std::string_view answeredModel);

    /// The efforts the settings page and the panel offer for `providerId`, lowest
    /// first; empty for a connection without effort levels.
    static std::span<const Choice> EffortChoices(std::string_view providerId);
    /// The effort a turn of `providerId` asks for: the stored EffortChoices() id,
    /// High when none is stored or the stored one is no longer offered (said once in
    /// the log); empty for a connection without effort levels.
    static std::string Effort(std::string_view providerId);
    /// Stores `effortId` for `providerId`; an id outside EffortChoices() is ignored.
    static void SetEffort(std::string_view providerId, std::string_view effortId);
    /// Counts the changes of a stored model or effort and of an answered model in this
    /// process, so the panel's provider button follows a choice made on the settings page
    /// and names the model that answered.
    static uint64_t ModelGeneration();

    /// The `claude` executable: a program name searched for on PATH or a full path;
    /// `claude` when the setting is empty.
    static std::string ClaudeExecutable();
    /// The `codex` executable: a program name searched for on PATH or a full path;
    /// `codex` when the setting is empty.
    static std::string CodexExecutable();

    /// The Node.js executable that runs the editor's MCP server for a conversation
    /// that acts in the editor: a program name searched for on PATH or a full path.
    static std::string NodeExecutable();
    /// Each stores its executable as the user typed, pasted or picked it, without the whitespace and
    /// the pair of quotes around it (UnquotedTextView); a change moves SetupGeneration().
    static void SetClaudeExecutable(const std::string& executable);
    static void SetCodexExecutable(const std::string& executable);
    static void SetNodeExecutable(const std::string& executable);
    /// Moves whenever the connection or the Claude, Codex or Node executable changes, so the
    /// setup page checks the new setup at once.
    static uint64_t SetupGeneration();
    /// Moves SetupGeneration() with no setting changed (Check again): the page, the panel and
    /// the providers' cached answers check again, so a program installed since is found.
    static void CheckSetupAgain();

    /// The conversation's text size in px, the size slider's value (its body text; the
    /// smaller tiers scale with it): kDefaultTextSizePx until the user changes it, never
    /// below the default, so no text falls under the editor's 12 px floor.
    static constexpr float kDefaultTextSizePx = 14.0f;
    static constexpr float kMaxTextSizePx = 24.0f;
    static float TextSize();
    /// Stores `px`, clamped to the slider's range.
    static void SetTextSize(float px);

    /// Dictation (where the platform offers speech input): whether the microphone is
    /// held to speak (a press starts, the release stops) instead of clicked on and off.
    static bool HoldToSpeak();
    static void SetHoldToSpeak(bool hold);
    /// Whether stopping the microphone sends the dictated prompt once its last words
    /// arrive. Typing or sending never triggers it.
    static bool SendWhenMicStops();
    static void SetSendWhenMicStops(bool send);

    /// The mode a new conversation starts in: the one last chosen, Auto until the
    /// user first chooses.
    static AssistantMode LastMode();
    /// Stores the mode last chosen.
    static void SetLastMode(AssistantMode mode);

    /// The mode the session `sessionId` of `providerId` last ran in, in the project at
    /// `projectRoot`; nullopt when that session is not the connection's last session
    /// there (a session this editor never ran, or an older one).
    static std::optional<AssistantMode> SessionMode(std::string_view providerId,
                                                    const std::filesystem::path& projectRoot,
                                                    std::string_view sessionId);
    /// Stores `mode` as the mode of the session `sessionId` of `providerId`, beside its
    /// last session (`aiAssistant.sessionMode.<providerId>`). Does nothing when
    /// `projectRoot` or `sessionId` is empty.
    static void SetSessionMode(std::string_view providerId, const std::filesystem::path& projectRoot,
                               std::string_view sessionId, AssistantMode mode);

    /// The session `providerId` last ran in the project at `projectRoot`, kept in the
    /// editor's per-user settings for that project (`aiAssistant.session.<providerId>`)
    /// so a later editor run can resume it; empty when none is stored or
    /// `projectRoot` is empty.
    static std::string LastSession(std::string_view providerId, const std::filesystem::path& projectRoot);
    /// Stores the session `providerId` runs in the project at `projectRoot`; an empty
    /// `sessionId` removes it. Does nothing when `projectRoot` is empty. Reads and
    /// writes the settings file: call it off the UI thread when it may run often.
    static void SetLastSession(std::string_view providerId, const std::filesystem::path& projectRoot,
                               const std::string& sessionId);

    /// The settings page: AiAssistantSetupPage, which owns its rows, and their names as search words.
    static Editor::SettingsCategoryDescriptor BuildCategory();
    /// Registers BuildCategory() with the editor's settings registry.
    static void Register();
};
} // namespace GameEngine
