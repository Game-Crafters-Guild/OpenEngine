#include "ClaudeUserContent.h"

#include "IAgentProvider.h"
#include "PromptFiles/PromptFiles.h"

#include "Types/FormatNumber.h"
#include "Types/StringUtils.h"

#include <cstdint>
#include <span>

#include <nlohmann/json.hpp>

namespace GameEngine
{
nlohmann::json ClaudeUserContent(const AgentTurnRequest& request, const ProviderCapabilities& connection)
{
    if (request.Images.empty())
        return request.UserText;
    nlohmann::json content = nlohmann::json::array();
    for (const PromptFile& image : request.Images)
    {
        // The model reads the blocks in order, so the tag just before an image names that image.
        content.push_back({{"type", "text"}, {"text", PromptFiles::ImageTag(image)}});
        if (!PromptFiles::SentAsBytes(image, connection))
            continue;
        const std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(image.Bytes.data()), image.Bytes.size());
        content.push_back({{"type", "image"},
                           {"source", {{"type", "base64"}, {"media_type", image.MediaType}, {"data", Base64Encode(bytes)}}}});
    }
    content.push_back({{"type", "text"}, {"text", request.UserText}});
    return content;
}

std::size_t ClaudeEncodedImageBytes(const AgentTurnRequest& request, const ProviderCapabilities& connection)
{
    // Base64 writes four characters for each group of up to three bytes.
    constexpr std::size_t kGroupBytes = 3;
    constexpr std::size_t kGroupCharacters = 4;
    std::size_t encoded = 0;
    for (const PromptFile& image : request.Images)
        if (PromptFiles::SentAsBytes(image, connection))
            encoded += (image.Bytes.size() + kGroupBytes - 1) / kGroupBytes * kGroupCharacters;
    return encoded;
}

std::string ClaudeRequestRefusal(std::size_t requestBytes, const ProviderCapabilities& connection)
{
    if (requestBytes <= kMaxClaudeRequestBytes)
        return {};
    const std::string fix = connection.OpensProjectImages
                                ? "Remove an image, or save the images in the project, where Claude (Subscription) "
                                  "opens them itself, then send it again."
                                : "Remove an image, then send it again.";
    return "This prompt is " + FormatDecimalByteSize(requestBytes) + " once encoded; the Claude API takes at most " +
           FormatDecimalByteSize(kMaxClaudeRequestBytes) + " in one request. " + fix;
}
} // namespace GameEngine
