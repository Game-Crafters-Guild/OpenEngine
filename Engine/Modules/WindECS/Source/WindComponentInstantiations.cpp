// Explicit cross-DLL instantiation for WindECS's components.
// See ECS/ECSTemplates.h for the rationale (GE_INSTANTIATE_ENGINE_COMPONENT).
#include "Components/Rendering/WindVolume.h"

#include "ECS/ECSTemplates.h"

namespace GameEngine::ECS
{
    GE_INSTANTIATE_ENGINE_COMPONENT(Components::WindVolume);
} // namespace GameEngine::ECS
