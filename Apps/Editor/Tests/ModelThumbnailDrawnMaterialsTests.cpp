// A model thumbnail waits for the materials its spawned parts draw: a part's own material, else its
// model's slot material on the part's mesh entry. A part that draws nothing adds no material to wait for.

#include <gtest/gtest.h>

#include "Thumbnails/ModelThumbnail/ModelThumbnailHandlerShared.h"

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/MeshRenderer.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"

#include <memory>
#include <vector>

using namespace GameEngine;

namespace
{

Mesh Triangle()
{
    Mesh mesh{};
    mesh.Vertices.resize(3);
    mesh.Vertices[1].Position[0] = 1.0f;
    mesh.Vertices[2].Position[1] = 1.0f;
    mesh.Indices = {0u, 1u, 2u};
    return mesh;
}

ECS::EntityHandle SpawnPart(ECS::World& world, const GUID& model, Rendering::MeshGPUHandle handle, const GUID& own)
{
    Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(model);
    renderer.meshGpuHandleId = static_cast<uint64>(handle);
    if (!own.IsNull())
        renderer.materialAssetGuid.Set(own);
    return world.Create<Components::MeshRenderer>(renderer).GetHandle();
}

} // namespace

TEST(ModelThumbnailDrawnMaterials, AThumbnailWaitsForTheMaterialsItsPartsDraw)
{
    Rendering::MeshGPURegistry registry;
    const GUID model = GUID::Generate();
    const Rendering::MeshGPUHandle following = registry.RegisterSubmesh({model, 0}, Triangle());
    const Rendering::MeshGPUHandle empty = registry.RegisterSubmesh({model, 1}, Triangle());
    const GUID slotMaterial = GUID::Generate();
    auto state = std::make_shared<Rendering::ModelMaterialState>();
    state->FollowMaterials = {slotMaterial, GUID::Null()};
    registry.KeepModelMaterials(model, state);

    ECS::World world;
    const GUID own = GUID::Generate();
    const std::vector<ECS::EntityHandle> parts{SpawnPart(world, model, following, GUID::Null()),
                                               SpawnPart(world, model, following, own),
                                               SpawnPart(world, model, empty, GUID::Null())};

    const std::vector<GUID> drawn = ModelThumbnailShared::DrawnMaterialsOf(registry, world, parts);
    ASSERT_EQ(drawn.size(), 2u) << "the part whose submesh has no material adds nothing to wait for";
    EXPECT_EQ(drawn[0], slotMaterial) << "a part with no material of its own waits for its model's slot material";
    EXPECT_EQ(drawn[1], own);
    registry.Shutdown();
}
