#pragma once

#include "VCSIntegration/VCSCommandExecutor.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine
{

// Helper class for executing git commands
class GitCommandExecutor
{
public:
    using Result = VCSCommandExecutor::Result;

    // Runs git with args as its argument vector, no shell in between, and interactive credential prompts disabled.
    static Result Execute(const std::filesystem::path& gitExecutable,
                          const std::filesystem::path& workingDir,
                          const std::vector<std::string>& args,
                          bool captureOutput = true,
                          std::optional<std::chrono::milliseconds> timeout = std::nullopt,
                          const std::atomic<bool>* cancelFlag = nullptr);

    // Find git executable in PATH
    static std::filesystem::path FindGitExecutable();
};

} // namespace GameEngine
