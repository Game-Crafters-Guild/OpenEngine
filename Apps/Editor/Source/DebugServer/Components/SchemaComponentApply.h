#pragma once

#include "ECS/ECS.h"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>

namespace GameEngine::Scene
{
class ISceneComponentSchema;
}

namespace GameEngine::Editor
{

// Apply a `set_component` values object onto a component that has a hand-written scene schema
// (Terrain, ...) rather than GE_REFLECT field metadata. Drives the SAME ISceneComponentSchema the
// .scene loader uses, so the field set and its clamps stay single-sourced: each key is lower-cased
// to the schema's property name and each JSON value rendered as the schema text its parsers read.
// An empty values object adds the component with its defaults. The request is all or nothing for the
// entity: a refused key restores every component on it as the request found it.
// Returns an empty string on success, else the refusal message.
std::string ApplyComponentViaSchema(ECS::World& world, ECS::EntityHandle entity,
                                    const std::string& componentName,
                                    const Scene::ISceneComponentSchema& schema,
                                    const nlohmann::json& values);

// The component as `schema` saves it: one key per saved line ("point0.tangentIn"), the value as JSON
// (a number, a bool, [x, y, z], else the scene text). ApplyComponentViaSchema takes it back unchanged.
nlohmann::json ReadComponentViaSchema(const ECS::World& world, ECS::EntityHandle entity,
                                      const Scene::ISceneComponentSchema& schema);

// True for "SplineComponent" and "Spline" in any case. A spline's knots live in the spline service,
// not in its component bytes, so its reflected field table cannot carry them.
bool IsSplineComponentName(std::string_view componentName);

// The ECS type id of a debug-port component name: a reflected component through the field registry,
// a schema-only one (Terrain, ...) through the ECS component-name registry ("::" suffix match), and a
// schema token that names no component ("Spline", any case) through the type its schema owns. 0 when none matches.
ECS::ComponentTypeId ResolveComponentTypeIdByName(const std::string& componentName);

// set_component for a spline, through the "Spline" scene schema: a key not named keeps its value, and
// a refusal also puts back the knots, the type and `closed`, which are not component bytes. When the
// entity had no live spline, a refusal can leave the spline the write created in the spline service.
// Returns an empty string on success, else the refusal message.
std::string ApplySplineComponentValues(ECS::World& world, ECS::EntityHandle entity, const nlohmann::json& values);

} // namespace GameEngine::Editor
