#pragma once

#include <chrono>
#include <cstddef>
#include <string>

namespace GameEngine
{
struct CliSessionSummary;
struct ConversationMessage;

/// The setup states the panel's status line and the settings page's Setup row share: before a
/// check has run, while a look or a check runs, and after it passed.
inline constexpr const char* kNotCheckedStatus = "Not checked";
inline constexpr const char* kCheckingSetupStatus = "Checking setup...";
inline constexpr const char* kReadyStatus = "Ready";
/// After a check that passed with a warning, on the page and in the panel: the assistant runs
/// as a conversation only.
inline constexpr const char* kReadyLimitedStatus = "Ready, limited";
/// After a failed step: a check that failed, the panel's look that found the program or the key
/// missing, or a refused turn (ConversationMessage::NotReady).
inline constexpr const char* kNotReadyStatus = "Not ready";
/// The setup actions of the panel's notice and its provider menu: one name for one action.
inline constexpr const char* kCheckSetupLabel = "Check setup";
inline constexpr const char* kCheckSetupTooltip =
    "Runs the setup checks now: the program, its login and the editor's tools, or the API key.";
inline constexpr const char* kOpenSettingsLabel = "Open settings";
inline constexpr const char* kOpenSettingsTooltip = "Opens Settings > AI Assistant, where the provider is set up.";
/// The tooltip of the panel's status line before a check has run: when the check runs.
inline constexpr const char* kNotCheckedTooltip = "Checked at the first prompt, or by Check setup in the provider menu.";

/// What the panel's status line says after a turn's session could not be continued
/// (AgentConversationController::SessionWasLost).
inline constexpr const char* kSessionLostStatus =
    "Reply failed: the session could not be continued, so Retry starts a new session";

/// What the panel's status line says after the Failed reply `reply`: kNotReadyStatus when
/// the setup check refused the turn, kSessionLostStatus when `sessionWasLost`, else "Reply failed".
std::string FailedReplyStatus(const ConversationMessage& reply, bool sessionWasLost);

/// What the panel's status line says after Copy: "Reply copied", or, for a reply
/// truncated at Conversation::kMaxMessageBytes, that only its first 64 KB was copied.
std::string CopyReplyFeedback(const ConversationMessage& reply);
/// What the panel's status line says when a prompt of `promptBytes` is refused for
/// being over Conversation::kMaxMessageBytes: its size in KB (rounded up) and the limit.
std::string PromptTooLongStatus(size_t promptBytes);
/// A session's time as the session list and the "Continued session" row show it: the
/// local date and time to the minute ("2026-10-07 14:05").
std::string SessionTimeText(std::chrono::system_clock::time_point time);
/// The first row of a conversation that continues `session`: "Continued session from
/// <SessionTimeText> · N earlier turns not shown", or "Continued session · earlier
/// turns not shown" for a session the list did not hold (a zero Time).
std::string ContinuedSessionText(const CliSessionSummary& session);
} // namespace GameEngine
