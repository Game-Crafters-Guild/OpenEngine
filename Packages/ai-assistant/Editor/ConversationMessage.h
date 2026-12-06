#pragma once

#include "PromptFiles/PromptFile.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace GameEngine
{
/// Who wrote a conversation message. The system prompt is not a message: it travels
/// on AgentTurnRequest::SystemPrompt.
enum class MessageRole : uint8_t
{
    User,
    Assistant,
};

/// Where a message stands. An assistant message is Queued while an earlier turn runs,
/// InProgress while its turn streams, and ends Complete, Failed, Stopped (the user
/// stopped its turn) or Cancelled (Stop cleared it from the queue before it ran).
enum class MessageStatus : uint8_t
{
    Queued,
    InProgress,
    Complete,
    Failed,
    Stopped,
    Cancelled,
};

/// How a reported tool call ended.
enum class ToolCallEnd : uint8_t
{
    /// No error was reported (it ran, or the provider reports no results).
    Unknown,
    /// Its result was an error.
    Failed,
    /// The CLI refused it itself: it never reached the tool.
    Refused,
};

/// One tool call an assistant message made, as the provider reported it. The editor's
/// own record of a call (AssistantActionLedger) is what its row shows; a reported call
/// the editor never received gets a row of its own (AgentCallRowModel::For).
struct ToolCall
{
    /// The tool's name as the provider reported it.
    std::string Name;
    /// The call's input, as the JSON text the provider sent.
    std::string InputJson;
    /// The provider's id for the call; empty when it reports none.
    std::string Id;
    /// How the call ended, as the provider reported it.
    ToolCallEnd End = ToolCallEnd::Unknown;
    /// The first line of the error the call's result carried (ClaudeSessionProvider::FirstErrorLine),
    /// on a Failed call and on a Refused one alike; a later report with no text keeps it. Empty
    /// when no report carried one.
    std::string Error;
};

/// A mark-up token a user message holds, with the mark-up's title when the message was sent.
struct MarkupMention
{
    /// The token as typed (MarkupToken::Text).
    std::string Token;
    /// The title of the mark-up it named then; empty when it named none, the mark-up had no
    /// title, or mark-ups could not be read (play mode).
    std::string Title;
};

/// What a user message's mark-up tokens add to it when it is sent (MarkupContext::ForPrompt).
struct SentMarkups
{
    /// What the turn sends after the message's text: the mark-up blocks; empty when it named none.
    std::string Blocks;
    /// One per token, in the prompt's order.
    std::vector<MarkupMention> Mentions;
};

/// One message of a conversation in the AI Assistant panel.
struct ConversationMessage
{
    /// Who wrote the message.
    MessageRole Role = MessageRole::User;
    /// The message text: what the user sent, or the assistant's reply so far; at most
    /// Conversation::kMaxMessageBytes.
    std::string Text;
    /// On a user message: the mark-ups its tokens named when it was sent. The row shows Text, with
    /// a chip per token named by its mention's title.
    SentMarkups Markups;
    /// On a user message: the files sent with it, as they were read when they were added. Its text
    /// files and folders reach the provider in SentText; its images reach it with this message's turn only.
    std::vector<PromptFile> Files;
    /// The `<file>` blocks and `<folder>` tags of Files (PromptFiles::Blocks), built once by AddTurn.
    std::string FileBlocks;
    /// What a provider receives for a user message: its text, its mark-up blocks, its file blocks.
    std::string SentText() const
    {
        std::string sent = Text;
        if (!Markups.Blocks.empty())
            sent += "\n\n" + Markups.Blocks;
        if (!FileBlocks.empty())
            sent += "\n\n" + FileBlocks;
        return sent;
    }
    /// The reply ran past Conversation::kMaxMessageBytes and Text holds its first part.
    bool Truncated = false;
    /// The reply failed and its prompt was sent again as a later turn (Retry).
    bool Retried = false;
    /// IAgentProvider::Id() of the provider that answered (empty on a user message).
    std::string ProviderId;
    /// The model the reply asked for, as named in settings; empty for the provider's
    /// default and on a user message.
    std::string Model;
    /// The effort the reply asked for (an AiAssistantSettings::EffortChoices() id);
    /// empty for the provider's default and on a user message.
    std::string Effort;
    /// The model that answered, as the provider reported it (TurnResult::Model); empty
    /// until the turn finishes and when the provider reports none.
    std::string AnsweredModel;
    /// When the message was created.
    std::chrono::system_clock::time_point Time;
    /// Where the message stands; a user message is always Complete.
    MessageStatus Status = MessageStatus::Complete;
    /// The tool calls the assistant made while writing this message, in order.
    std::vector<ToolCall> ToolCalls;
    /// On a finished assistant message: what the turn said beside its text (the
    /// failure and its fix, or why a reply ended short); empty otherwise.
    std::string Notice;
    /// On a Failed assistant message: the setup check refused the turn before a reply was
    /// asked for (TurnResult::NotReady), so Notice is the failed step's finding and fix.
    bool NotReady = false;
    /// The provider's cost estimate for the turn that wrote the message, in US
    /// dollars; shown, never summed. Zero where the provider reports none.
    double CostUsd = 0.0;
    /// Tokens the model read for the turn, cached ones included.
    uint64_t InputTokens = 0;
    /// Tokens the model wrote for the turn.
    uint64_t OutputTokens = 0;
};
} // namespace GameEngine
