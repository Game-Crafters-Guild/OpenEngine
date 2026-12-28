// A stand-in for a game's native script module: it names the height fog effect as a script that adds the
// component does, through the component's type name. MaterialVariantCookToolTests searches the built module.
#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "ECS/Component/ComponentTypeName.h"

#if defined(_WIN32)
#  define GE_REACH_FIXTURE_EXPORT __declspec(dllexport)
#else
#  define GE_REACH_FIXTURE_EXPORT __attribute__((visibility("default")))
#endif

extern "C" GE_REACH_FIXTURE_EXPORT const char* GE_ReachNameFixtureModule()
{
    return GameEngine::ECS::ComponentTypeNameCStr<GameEngine::Components::HeightFogEffect>();
}
