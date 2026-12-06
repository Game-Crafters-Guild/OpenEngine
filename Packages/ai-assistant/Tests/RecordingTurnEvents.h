#pragma once

#include "PromptFiles/PromptFile.h"
#include "Providers/IAgentProvider.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace GameEngine
{
/// A PNG picked for a prompt: its name, the path its tag names, and its bytes.
inline PromptFile PromptImage(std::string name, std::string blockPath, std::string bytes)
{
    PromptFile image;
    image.Name = std::move(name);
    image.BlockPath = std::move(blockPath);
    image.Kind = PromptFileKind::Image;
    image.MediaType = "image/png";
    image.Bytes = std::move(bytes);
    return image;
}

/// Records a turn's events as "kind:payload" lines in arrival order, and the result.
class RecordingTurnEvents : public AgentTurnEvents
{
public:
    void OnTextDelta(std::string_view text) override { Log.push_back("delta:" + std::string(text)); }
    void OnToolActivity(const ToolActivity& activity) override { Log.push_back("tool:" + activity.Name); }
    void OnToolFailed(const ToolFailure& failure) override
    {
        Log.push_back((failure.Refused ? "refused:" : "failed:") + failure.CallId + ":" + failure.Error);
    }
    void OnSessionId(std::string_view sessionId) override { Log.push_back("session:" + std::string(sessionId)); }
    void OnFinished(const TurnResult& result) override
    {
        Log.push_back("finished:" + result.Text);
        Result = result;
        ++FinishedCount;
    }

    std::vector<std::string> Log;
    TurnResult Result;
    int FinishedCount = 0;
};
} // namespace GameEngine
