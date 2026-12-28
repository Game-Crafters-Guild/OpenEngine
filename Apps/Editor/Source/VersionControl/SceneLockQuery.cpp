#include "VersionControl/SceneLockQuery.h"

#include "VCSIntegration/VCSOperationHelpers.h"
#include "VersionControl/SceneDiff/SceneDiffVcs.h"

namespace GameEngine::Editor
{
namespace
{
void RunAction(IVCSIntegration& integration, const SceneLockQuery::Action& action)
{
    const std::filesystem::path path = ResolveSceneFilePath(action.ScenePath);
    switch (action.Kind)
    {
        case SceneLockAction::Acquire: (void)integration.AcquireLock(path); break;
        case SceneLockAction::Release: (void)integration.ReleaseLock(path); break;
        case SceneLockAction::Request: (void)integration.RequestLock(path); break;
    }
    integration.RefreshStatus(path);
}
} // namespace

SceneLockAnswer RunSceneLockQuery(const SceneLockQuery& query, const std::atomic<bool>& abort)
{
    SceneLockAnswer answer{.ScenePath = query.ScenePath, .Lock = {}};
    const auto run = [&query, &answer]
    {
        IVCSIntegration& integration = query.Provider.Integration();
        for (const SceneLockQuery::Action& action : query.Actions)
            RunAction(integration, action);
        answer.Lock = integration.GetLockInfo(ResolveSceneFilePath(query.ScenePath));
        return true;
    };
    // Binds `abort` to the provider's processes: a lock server that does not answer cannot hold a project close.
    (void)VCS::RunRemoteCommand(abort, run);
    return answer;
}

} // namespace GameEngine::Editor
