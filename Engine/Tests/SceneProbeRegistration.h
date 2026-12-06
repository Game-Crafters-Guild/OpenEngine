#pragma once

#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/ComponentTypeName.h"
#include "ECS/Reflection.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneSchemaRegistry.h"

#include <memory>

namespace GameEngine
{
// Joins the registries a scene load and save read the test component `Probe` through, under `schemaName`.
// The registries are process-wide: a test registers each probe once per process.
template <typename Probe>
void RegisterProbe(const char* schemaName)
{
    const auto type = ECS::GetComponentTypeId<Probe>();
    ECS::ComponentFieldRegistry::Register(type, ECS::Reflection<Probe>::Fields, ECS::ComponentTypeName<Probe>());
    const Probe defaults{};
    ECS::ComponentFactory::RegisterDefaultBytes(type, &defaults, sizeof(defaults), true);
    Scene::SceneSchemaRegistry::Register(std::make_unique<Scene::ReflectionSceneSchema>(type, schemaName));
}
} // namespace GameEngine
