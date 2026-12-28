// HLOD member gather (design v0.2 §3.2). Bridges the ECS scene to the pure
// baker: mirrors the extraction eligibility query, resolves each eligible static
// member's bake-key + spatial inputs, and emits the parallel MemberInput/Mesh*
// arrays. Pure enough to exercise with a World(nullptr) + in-memory ModelAssets;
// no device, no RenderServices, no AssetManager.

#include "Assets/HlodMemberGather.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/ModelMaterialBridge.h"

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/SceneEntityTag.h"
#include "Components/Transform.h"

#include "ECS/Components.h"
#include "ECS/ECSTemplates.h" // World::AddComponent<T> bodies (component e.Set paths)
#include "ECS/Entity.h"
#include "ECS/World.h"

#include "ModelAssetFbxTestAccess.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Components;
using namespace GameEngine::Hlod;

namespace {

Mesh MakeTriangle(uint32 lodCount = 1u) {
    Mesh mesh;
    mesh.PrimitiveTopology = MeshPrimitiveTopology::Triangles;
    for (int i = 0; i < 3; ++i) {
        Vertex v{};
        v.Position[0] = static_cast<float>(i);
        v.Normal[2] = 1.0f;
        mesh.Vertices.push_back(v);
    }
    mesh.Indices = {0, 1, 2};
    // Add generated (index-only) LODs sharing the LOD0 vertices.
    for (uint32 l = 1; l < lodCount; ++l) {
        mesh.ExtraLODs.push_back({0, 1, 2});
        mesh.ExtraLODErrors.push_back(0.1f * static_cast<float>(l));
        mesh.ExtraLODSloppy.push_back(0);
    }
    mesh.MinBounds[0] = 0.0f; mesh.MinBounds[1] = 0.0f; mesh.MinBounds[2] = 0.0f;
    mesh.MaxBounds[0] = 2.0f; mesh.MaxBounds[1] = 1.0f; mesh.MaxBounds[2] = 0.0f;
    return mesh;
}

SceneEntityTag MakeTag(const char* id) {
    return MakeSceneEntityTag(id);
}

// A model registry the resolver reads from. Owns the assets so the Mesh
// pointers the gather returns stay valid across the whole test.
struct ModelBank {
    std::unordered_map<GUID, std::unique_ptr<ModelAsset>> Models;

    const ModelAsset* Add(const GUID& guid, Vector<Mesh> meshes) {
        auto asset = std::make_unique<ModelAsset>(guid, std::filesystem::path{});
        asset->SetMeshesForTest(std::move(meshes));
        const ModelAsset* raw = asset.get();
        Models[guid] = std::move(asset);
        return raw;
    }

    ModelResolver Resolver() {
        return [this](const GUID& g) -> const ModelAsset* {
            auto it = Models.find(g);
            return it == Models.end() ? nullptr : it->second.get();
        };
    }
};

WorldTransform WorldAt(float x, float y, float z) {
    WorldTransform wt{};
    wt.Position = Mathematics::WorldPosition{x, y, z};
    return wt;
}

LocalBounds UnitBounds() {
    LocalBounds lb{};
    lb.Box = Mathematics::BoundingBox::FromMinMax(Mathematics::Vector3{0, 0, 0},
                                                  Mathematics::Vector3{2, 1, 0});
    lb.CastShadows = true;
    return lb;
}

} // namespace

TEST(HlodMemberGather, GathersEligibleStaticMember) {
    ECS::World world(nullptr);
    ModelBank bank;
    const GUID modelGuid = GUID::Derive(GUID::Null(), "model/A");
    const GUID materialGuid = GUID::Derive(GUID::Null(), "material/A");
    bank.Add(modelGuid, {MakeTriangle(3u)});

    ECS::Entity e = world.Create();
    e.Set(WorldAt(10.0f, 0.0f, 20.0f));
    e.Set(UnitBounds());
    e.Set(MakeTag("cube_1"));
    MeshRenderer mr{};
    mr.materialAssetGuid.Set(materialGuid);
    mr.modelAssetGuid.Set(modelGuid);
    e.Set(mr);
    world.ProcessCommands();

    GatheredMembers gathered = GatherHlodMembers(world, bank.Resolver());

    ASSERT_EQ(gathered.Members.size(), 1u);
    ASSERT_EQ(gathered.Geometry.size(), 1u);
    ASSERT_EQ(gathered.Entities.size(), 1u);

    const MemberInput& m = gathered.Members[0];
    EXPECT_EQ(m.MaterialGuid, materialGuid);
    EXPECT_EQ(m.StableId, GUID::Derive(GUID::Null(), "hlod-member:cube_1"));
    EXPECT_EQ(m.ChosenLod, 2u); // LODCount()-1 for a 3-LOD mesh
    EXPECT_EQ(m.VertexCount, 3u);
    EXPECT_TRUE(m.CastsShadow);
    EXPECT_EQ(m.Position, (Mathematics::WorldPosition{10.0, 0.0, 20.0}));
    // The local bounds [0,2]x[0,1]x0, and in the frame at the origin they sit at (10,0,20).
    const Mathematics::AABB bounds = m.LocalBounds.TransformToAABB(MemberFrameMatrix(m, Mathematics::WorldPosition{}).Data());
    EXPECT_FLOAT_EQ(bounds.min.x, 10.0f);
    EXPECT_FLOAT_EQ(bounds.max.x, 12.0f);
    EXPECT_FLOAT_EQ(bounds.max.y, 1.0f);
    EXPECT_FLOAT_EQ(bounds.min.z, 20.0f);
    EXPECT_EQ(gathered.Geometry[0], &bank.Models[modelGuid]->GetMesh(0));
    EXPECT_EQ(gathered.Entities[0], e.GetHandle());
    EXPECT_NE(m.MeshContentHash, 0ull);
    EXPECT_NE(m.MeshHandleKey, 0ull);
}

// A proxy shows its members' baked levels at every distance past its switch, and a continuation level is
// correct only where the per-instance error pick selects it, so the bake takes the last configured level.
TEST(HlodMemberGather, BakesTheCoarsestConfiguredLevelOfAChainThatContinues) {
    ECS::World world(nullptr);
    ModelBank bank;
    const GUID modelGuid = GUID::Derive(GUID::Null(), "model/continued");
    Mesh mesh = MakeTriangle(7u);
    mesh.ContinuationLODCount = 3u;
    bank.Add(modelGuid, {mesh});

    ECS::Entity e = world.Create();
    e.Set(WorldAt(0.0f, 0.0f, 0.0f));
    e.Set(UnitBounds());
    e.Set(MakeTag("continued_1"));
    MeshRenderer mr{};
    mr.materialAssetGuid.Set(GUID::Derive(GUID::Null(), "material/continued"));
    mr.modelAssetGuid.Set(modelGuid);
    e.Set(mr);
    world.ProcessCommands();

    const GatheredMembers gathered = GatherHlodMembers(world, bank.Resolver());
    ASSERT_EQ(gathered.Members.size(), 1u);
    EXPECT_EQ(gathered.Members[0].ChosenLod, 3u);
}

TEST(HlodMemberGather, ExcludesSkinnedMorphDisabledAndUnresolved) {
    ECS::World world(nullptr);
    ModelBank bank;
    const GUID modelGuid = GUID::Derive(GUID::Null(), "model/B");
    const GUID materialGuid = GUID::Derive(GUID::Null(), "material/B");
    bank.Add(modelGuid, {MakeTriangle()});

    // Skinned member.
    {
        ECS::Entity e = world.Create();
        e.Set(WorldAt(0, 0, 0));
        MeshRenderer mr{};
        mr.materialAssetGuid.Set(materialGuid);
        mr.modelAssetGuid.Set(modelGuid);
        e.Set(mr);
        SkinnedMeshRenderer smr{};
        smr.skeletonId = 42u;
        e.Set(smr);
    }
    // Morph member.
    {
        ECS::Entity e = world.Create();
        e.Set(WorldAt(1, 0, 0));
        MeshRenderer mr{};
        mr.materialAssetGuid.Set(materialGuid);
        mr.modelAssetGuid.Set(modelGuid);
        e.Set(mr);
        MorphTargetWeights morph{};
        e.Set(morph);
    }
    // Disabled member: its renderer is switched off, so the gather never visits it.
    {
        ECS::Entity e = world.Create();
        e.Set(WorldAt(2, 0, 0));
        MeshRenderer mr{};
        mr.materialAssetGuid.Set(materialGuid);
        mr.modelAssetGuid.Set(modelGuid);
        e.Set(mr);
        e.SetEnabled<MeshRenderer>(false);
    }
    // No material.
    {
        ECS::Entity e = world.Create();
        e.Set(WorldAt(3, 0, 0));
        MeshRenderer mr{};
        mr.modelAssetGuid.Set(modelGuid);
        e.Set(mr);
    }
    // Unresolvable model.
    {
        ECS::Entity e = world.Create();
        e.Set(WorldAt(4, 0, 0));
        MeshRenderer mr{};
        mr.materialAssetGuid.Set(materialGuid);
        mr.modelAssetGuid.Set(GUID::Derive(GUID::Null(), "model/missing"));
        e.Set(mr);
    }
    // Shadows-only member: a proxy draws in color, so the member stays itself.
    {
        ECS::Entity e = world.Create();
        e.Set(WorldAt(5, 0, 0));
        MeshRenderer mr{};
        mr.materialAssetGuid.Set(materialGuid);
        mr.modelAssetGuid.Set(modelGuid);
        mr.shadowCasting = ShadowCasting::ShadowsOnly;
        e.Set(mr);
    }
    world.ProcessCommands();

    GatheredMembers gathered = GatherHlodMembers(world, bank.Resolver());

    EXPECT_TRUE(gathered.Members.empty());
    EXPECT_EQ(gathered.SkippedSkinned, 1u);
    EXPECT_EQ(gathered.SkippedMorph, 1u);
    EXPECT_EQ(gathered.SkippedNoMaterial, 1u);
    EXPECT_EQ(gathered.SkippedNoModel, 1u);
    EXPECT_EQ(gathered.SkippedShadowsOnly, 1u);
}

TEST(HlodMemberGather, StableIdAndKeysAreDeterministic) {
    ModelBank bank;
    const GUID modelGuid = GUID::Derive(GUID::Null(), "model/C");
    const GUID materialGuid = GUID::Derive(GUID::Null(), "material/C");
    bank.Add(modelGuid, {MakeTriangle()});

    auto gatherOnce = [&]() {
        ECS::World world(nullptr);
        ECS::Entity e = world.Create();
        e.Set(WorldAt(5, 6, 7));
        e.Set(MakeTag("stable_entity"));
        MeshRenderer mr{};
        mr.materialAssetGuid.Set(materialGuid);
        mr.modelAssetGuid.Set(modelGuid);
        e.Set(mr);
        world.ProcessCommands();
        return GatherHlodMembers(world, bank.Resolver());
    };

    GatheredMembers a = gatherOnce();
    GatheredMembers b = gatherOnce();
    ASSERT_EQ(a.Members.size(), 1u);
    ASSERT_EQ(b.Members.size(), 1u);
    EXPECT_EQ(a.Members[0].StableId, b.Members[0].StableId);
    EXPECT_EQ(a.Members[0].MeshContentHash, b.Members[0].MeshContentHash);
    EXPECT_EQ(a.Members[0].MeshHandleKey, b.Members[0].MeshHandleKey);
}

// A member with no material of its own bakes with what it draws: its model's slot material, here the
// material made from the file.
TEST(HlodMemberGather, AFollowingMemberGathersItsModelsSlotMaterial) {
    ECS::World world(nullptr);
    ModelBank bank;
    const GUID modelGuid = GUID::Derive(GUID::Null(), "model/Following");
    auto model = std::make_unique<ModelAsset>(modelGuid, std::filesystem::path{});
    ImportedMaterialData bark{};
    bark.Name = "Bark";
    ModelAssetFbxTestAccess::DemoteMasks(*model, {MakeTriangle()}, {bark}, {});
    model->SetMeshesForTest({MakeTriangle()});
    bank.Models[modelGuid] = std::move(model);

    ECS::Entity e = world.Create();
    e.Set(WorldAt(0.0f, 0.0f, 0.0f));
    e.Set(UnitBounds());
    MeshRenderer mr{};
    mr.modelAssetGuid.Set(modelGuid);
    e.Set(mr);
    world.ProcessCommands();

    const GatheredMembers gathered = GatherHlodMembers(world, bank.Resolver());

    ASSERT_EQ(gathered.Members.size(), 1u);
    EXPECT_EQ(gathered.Members[0].MaterialGuid,
              Engine::Renderer::ModelMaterialBridge::DeriveMaterialGuid(modelGuid, 0));
    EXPECT_EQ(gathered.SkippedNoMaterial, 0u);
}
