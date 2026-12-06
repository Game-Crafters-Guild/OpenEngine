// Explicit cross-DLL instantiation for WindECS's components.
// See ECS/ECSTemplates.h for the rationale (GE_INSTANTIATE_ENGINE_COMPONENT).
#include "Components/SceneWind.h"

#include "ECS/ECSTemplates.h"

namespace GameEngine::ECS
{
    GE_INSTANTIATE_ENGINE_COMPONENT(Components::SceneWind);
} // namespace GameEngine::ECS
