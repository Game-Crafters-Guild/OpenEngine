#pragma once

// A model file for the navigation suites that bake a mesh renderer's model.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"

#include <filesystem>
#include <fstream>
#include <string>

namespace GameEngine::PathfindingECS::Testing
{

// Writes an 8 m floor quad of two triangles as the .obj `file` under the asset root and registers it. Nothing
// loads it. Returns its GUID, null when the registry refuses the file.
inline GUID RegisterFloorModel(AssetManager& assets, const std::string& file = "NavigationFloor.obj")
{
    const std::filesystem::path floorPath = assets.GetAssetRoot() / file;
    {
        std::ofstream out(floorPath, std::ios::binary);
        out << "v -4 0 -4\nv 4 0 -4\nv 4 0 4\nv -4 0 4\nf 1 3 2\nf 1 4 3\n";
    }
    const auto registered = assets.GetRegistry().RegisterAssetByPath(floorPath);
    return registered.IsOk() ? registered.Value() : GUID::Null();
}

// A mesh renderer that shows `model` at the origin. The entity exists once the world processes its commands.
inline ECS::Entity CreateModelRenderer(ECS::World& world, const GUID& model)
{
    auto renderer = world.Create();
    Components::MeshRenderer meshRenderer{};
    meshRenderer.modelAssetGuid.Set(model);
    renderer.Set(meshRenderer);
    renderer.Set(Components::WorldTransform{});
    return renderer;
}

} // namespace GameEngine::PathfindingECS::Testing
