#pragma once

#include "Core/Engine.h"

/// An export of the BindingTestScene module, which the managed binding tests call through DllImport.
#if defined(_WIN32)
#define GE_TEST_SCENE_EXPORT extern "C" __declspec(dllexport)
#else
#define GE_TEST_SCENE_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace GameEngine::BindingTests
{

/// The scene world: the engine's primary world, which the generated bindings read. Null before the engine runs.
inline ECS::World* SceneWorld()
{
    EngineCore& engine = EngineCore::GetInstance();
    return engine.IsInitialized() ? engine.EnsurePrimaryWorld() : nullptr;
}

} // namespace GameEngine::BindingTests
