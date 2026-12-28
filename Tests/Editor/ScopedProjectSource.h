#pragma once

#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "EarlierProjectSession.h"

#include <chrono>
#include <filesystem>
#include <memory>

namespace GameEngine::EditorTesting
{

/// How often the editor had the project open before.
enum class ProjectSession
{
    First, ///< the asset database has no cache
    Later, ///< as on nearly each day of a project
};

/// Lets a test open projects of its own in the process's engine, and puts the engine's project source and workspace
/// back when it goes out of scope. Declare it after the folder of the projects, so that the folder outlives it.
class ScopedProjectSource
{
public:
    ScopedProjectSource()
    {
        EngineCore& engine = EngineCore::GetInstance();
        m_Workspace = engine.GetWorkspaceRoot();
        m_Source = {engine.GetAssetManager().GetAssetRoot(), engine.GetAuthoritativeAssetDbFile(),
                    engine.GetAssetDbCacheRoot()};
    }

    ~ScopedProjectSource()
    {
        Rebind(m_Source);
        EngineCore::GetInstance().SetWorkspaceRoot(m_Workspace);
    }

    ScopedProjectSource(const ScopedProjectSource&) = delete;
    ScopedProjectSource& operator=(const ScopedProjectSource&) = delete;

    /// Opens the project in the folder `project` as a project switch does: the project source, then the workspace.
    static void Open(const std::filesystem::path& project, ProjectSession session = ProjectSession::Later)
    {
        const std::filesystem::path database = project / "AssetDatabase.assetdb";
        if (session == ProjectSession::Later)
            TestUtils::LeaveDatabaseOfEarlierSession(database);
        ASSERT_NO_FATAL_FAILURE(Rebind({project / "Assets", database, project / ".Cache" / "AssetDatabase"}));
        EngineCore::GetInstance().SetWorkspaceRoot(project);
    }

private:
    static void Rebind(const AssetManager::SourceRebindDesc& source)
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        const auto done = std::make_shared<bool>(false); // the completion can run after a wait that timed out
        ASSERT_TRUE(assets.BeginRebindSource(kAssetSourceAliasProject, source,
                                             [done](bool rebound)
                                             {
                                                 EXPECT_TRUE(rebound);
                                                 *done = true;
                                             }));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!*done && std::chrono::steady_clock::now() < deadline)
            assets.Update();
        ASSERT_TRUE(*done) << "the assets of the closed project did not leave";
        assets.WaitForStartupScan(kAssetSourceAliasProject);
    }

    std::filesystem::path m_Workspace;
    AssetManager::SourceRebindDesc m_Source;
};

} // namespace GameEngine::EditorTesting
