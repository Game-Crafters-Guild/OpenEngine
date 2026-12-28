#include "DebugServer/DebugHandlers.h"

#include "Core/Engine.h"
#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "ECS/Systems.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "SplineRecipes/RecipeControllers.h"
#include "SplineRecipes/SplineRecipeSystem.h"

#include <nlohmann/json.hpp>

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

// get_spline_recipes, no parameters. Reply, counted since the editor started:
//   observed: recipes compared with their inputs because a signal named them or because they waited.
//   audited: recipes and ground authorities compared with no signal, at most one an update: the audited recipe can be
//   one that a signal named.
//   missed: audited recipes that were out of date. Each one is also an error in the log.
//   auditRound: the updates in which the audit reaches every recipe of the scene. settled: no recipe waits or builds.
json HandleSplineRecipes(const EditorDebugServer::RequestContext&)
{
    EngineCore& engine = EngineCore::GetInstance();
    auto* loop = engine.GetRenderingLoop();
    auto* systems = loop ? loop->GetSystemManager() : nullptr;
    const auto* recipes = systems ? systems->GetSystem<SplineRecipes::SplineRecipeSystem>() : nullptr;
    ECS::World* world = engine.GetPrimaryWorld();
    if (!recipes || !world)
        return Editor::RefuseRequest("The spline recipes do not run (the rendering loop has not started)");
    const SplineRecipes::RecipeControllers& controllers = recipes->GetControllers();
    const SplineRecipes::RecipeWakeCounts& counts = controllers.WakeCounts();
    return {{"observed", counts.Observed},
            {"audited", counts.Audited},
            {"missed", counts.Missed},
            {"auditRound", controllers.AuditRound()},
            {"settled", controllers.BuildStates().IsSceneSettledAtLastUpdate(*world)}};
}

} // namespace

void RegisterSplineRecipeDebugHandlers(EditorDebugServer& server)
{
    server.RegisterHandler("get_spline_recipes", HandleSplineRecipes);
}

} // namespace GameEngine
