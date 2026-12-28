#pragma once

#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <atomic>
#include <filesystem>
#include <vector>

namespace GameEngine::Editor
{

enum class SceneLockAction
{
    Acquire,
    Release,
    Request,
};

struct SceneLockQuery
{
    struct Action
    {
        std::filesystem::path ScenePath;
        SceneLockAction Kind;
    };

    EditorVcsProviderDescriptor Provider;
    std::filesystem::path ScenePath;
    // Run in this order before the lock is read. An action can name a scene that was active before.
    std::vector<Action> Actions;
};

struct SceneLockAnswer
{
    std::filesystem::path ScenePath; // of the query
    VCSLockInfo Lock;
};

// Runs the actions, then reads the lock of the scene file. Each starts provider processes, and Git LFS talks to a
// server: for a job. `abort` ends the process that runs.
SceneLockAnswer RunSceneLockQuery(const SceneLockQuery& query, const std::atomic<bool>& abort);

} // namespace GameEngine::Editor
