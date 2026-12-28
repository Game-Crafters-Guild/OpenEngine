#pragma once

// A prefab instance whose prefab did not load. The scene opens with the root of the instance alone
// (Components::SceneLostPrefab), and a save writes the section of the instance again. Private to the scene IO sources.

#include "ECS/Entity.h"
#include "Scene/SceneDoc.h"

#include <filesystem>
#include <string>

namespace GameEngine::Components
{
struct SceneLostPrefab;
}

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Scene
{

class SavedComponentSchemas;
struct SceneWriteContext;

// The component for the root of an instance of the prefab `source`, which did not load because of `fault`.
Components::SceneLostPrefab MakeSceneLostPrefab(const SceneDoc::Resource& source, const SceneIOError& fault,
                                                const std::filesystem::path& projectRoot);

// Gives `root`, an entity with SceneLostPrefab and the scene id `id`, the place, the name and the switch of its section
// in `file`, and keeps every line of the section in the world. `degradation` gets a row for each text that is no line.
void KeepLostPrefabLines(ECS::World& world, const SceneReadContext& ctx, ECS::EntityHandle root, const std::string& id,
                         const SceneDoc::PrefabInstanceSection& section, const std::filesystem::path& file,
                         SceneDegradation* degradation);

// Writes the body of the section `id` of `root`, an entity with SceneLostPrefab: the kept lines, with what a person
// changed on the root since the load. `scratch` is a world of the save, for the root as the kept lines alone make it.
void WriteLostPrefabBody(ECS::World& world, ECS::EntityHandle root, const std::string& id, ECS::World& scratch,
                         const SceneWriteContext& context, SavedComponentSchemas& schemas, std::string& out);

} // namespace GameEngine::Scene
