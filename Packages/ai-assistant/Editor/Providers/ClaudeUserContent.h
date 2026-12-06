#pragma once

#include <cstddef>
#include <string>

#include <nlohmann/json_fwd.hpp>

namespace GameEngine
{
struct AgentTurnRequest;
struct ProviderCapabilities;

/// The largest request the Claude API takes, in bytes.
inline constexpr std::size_t kMaxClaudeRequestBytes = 128'000'000;

/// The `content` of the new user message in Claude's message format, which the Messages API and a
/// Claude Code session's stream-json input share: the text alone, or with images, the tag text block
/// (PromptFiles::ImageTag) of each image, followed by its base64 image block when `connection`
/// sends it as bytes (PromptFiles::SentAsBytes), then the text block.
nlohmann::json ClaudeUserContent(const AgentTurnRequest& request, const ProviderCapabilities& connection);

/// The base64 text of the images that `connection` sends as bytes: a lower bound of the request,
/// known before the request is built.
std::size_t ClaudeEncodedImageBytes(const AgentTurnRequest& request, const ProviderCapabilities& connection);

/// Why a request of `requestBytes` cannot go to the Claude API over `connection`, with the fix;
/// empty when it is at most kMaxClaudeRequestBytes.
std::string ClaudeRequestRefusal(std::size_t requestBytes, const ProviderCapabilities& connection);
} // namespace GameEngine
