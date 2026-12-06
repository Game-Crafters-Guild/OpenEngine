// The material of a spawned spline piece: the recipe's override when set and renderable, else none, so the
// piece follows its model's slot. The bind needs no RenderServices and is tested here; the override's
// registration needs a live RenderServices (see the note at the end of this file).

#include <gtest/gtest.h>

#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "Components/AssetRef.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "SplineRecipes/SplinePieceMaterial.h"

#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using Components::MaterialRef;
using SplineRecipes::BindPieceMaterial;

namespace
{

Vector<Mesh> NamedMeshes(std::initializer_list<std::pair<const char*, uint32>> items)
{
    Vector<Mesh> meshes;
    for (const auto& item : items)
    {
        Mesh mesh;
        mesh.Name = item.first;
        mesh.MaterialIndex = item.second;
        meshes.push_back(std::move(mesh));
    }
    return meshes;
}

// A two-submesh model whose submeshes carry distinct embedded materials, so a
// bind that silently fell back to the model can never be mistaken for a bind
// that honoured the override.
ModelRenderResources TwoSubmeshResources(ModelAsset& model, GUID& embeddedSlot0,
                                         GUID& embeddedSlot1)
{
    model.SetMeshesForTest(NamedMeshes({{"SM_Path_01", 0}, {"SM_Path_02", 1}}));

    embeddedSlot0 = GUID::Generate();
    embeddedSlot1 = GUID::Generate();

    ModelRenderResources resources{};
    resources.modelGuid = GUID::Generate();
    resources.modelAsset = &model;
    resources.meshHandles = {Rendering::MeshGPUHandle(1u, static_cast<uint8_t>(1)),
                             Rendering::MeshGPUHandle(2u, static_cast<uint8_t>(1))};

    ConvertedModelMaterial slot0{};
    slot0.materialIndex = 0;
    slot0.derivedGuid = embeddedSlot0;
    ConvertedModelMaterial slot1{};
    slot1.materialIndex = 1;
    slot1.derivedGuid = embeddedSlot1;
    auto state = std::make_shared<Rendering::ModelMaterialState>();
    state->Converted = std::make_shared<const std::vector<ConvertedModelMaterial>>(std::vector{slot0, slot1});
    state->SlotMaterials = {embeddedSlot0, embeddedSlot1};
    state->FollowMaterials = state->SlotMaterials;
    resources.materialState = state;
    return resources;
}

} // namespace

// A recipe with no override places pieces with no material of their own: each piece
// follows its model's slot for its submesh, and binds the same mesh and model as the fill.
TEST(SplinePieceMaterial, NullOverrideLeavesThePieceFollowingItsModel)
{
    ModelAsset model(GUID::Generate(), "kit.fbx");
    GUID embeddedSlot0, embeddedSlot1;
    const ModelRenderResources resources = TwoSubmeshResources(model, embeddedSlot0, embeddedSlot1);

    for (uint32 submesh = 0; submesh < 2u; ++submesh)
    {
        Components::MeshRenderer viaOverride{};
        BindPieceMaterial(viaOverride, resources, submesh, MaterialRef{});

        Components::MeshRenderer viaFill{};
        PopulateMeshRenderer(viaFill, resources, submesh);

        EXPECT_TRUE(viaOverride.materialAssetGuid.IsNull()) << "submesh " << submesh;
        EXPECT_EQ(viaOverride.modelAssetGuid, viaFill.modelAssetGuid) << "submesh " << submesh;
        EXPECT_EQ(viaOverride.meshGpuHandleId, viaFill.meshGpuHandleId) << "submesh " << submesh;
    }
}

// A set override replaces the embedded material on EVERY submesh — the whole
// point being that one material covers a placement whose pieces disagree about
// what they embed.
TEST(SplinePieceMaterial, SetOverrideReplacesEmbeddedMaterialOnEverySubmesh)
{
    ModelAsset model(GUID::Generate(), "kit.fbx");
    GUID embeddedSlot0, embeddedSlot1;
    const ModelRenderResources resources = TwoSubmeshResources(model, embeddedSlot0, embeddedSlot1);

    const MaterialRef override_(GUID::Generate());

    for (uint32 submesh = 0; submesh < 2u; ++submesh)
    {
        Components::MeshRenderer mr{};
        BindPieceMaterial(mr, resources, submesh, override_);

        EXPECT_EQ(mr.materialAssetGuid, override_) << "submesh " << submesh;
        EXPECT_NE(mr.materialAssetGuid.ToGuid(), embeddedSlot0) << "submesh " << submesh;
        EXPECT_NE(mr.materialAssetGuid.ToGuid(), embeddedSlot1) << "submesh " << submesh;
    }
}

// Overriding the material must not cost the piece its geometry: the mesh handle
// and model GUID still bind, or the tile would vanish instead of retexturing.
TEST(SplinePieceMaterial, OverrideStillBindsMeshHandleAndModelGuid)
{
    ModelAsset model(GUID::Generate(), "kit.fbx");
    GUID embeddedSlot0, embeddedSlot1;
    const ModelRenderResources resources = TwoSubmeshResources(model, embeddedSlot0, embeddedSlot1);

    Components::MeshRenderer mr{};
    BindPieceMaterial(mr, resources, 1, MaterialRef(GUID::Generate()));

    EXPECT_NE(mr.meshGpuHandleId, 0u);
    EXPECT_EQ(mr.modelAssetGuid.ToGuid(), resources.modelGuid);
}

// Both controllers build fresh piece storage every rebuild, but the bind must
// still be order-independent on a reused MeshRenderer: a stale override would
// survive any future caller that does reuse one. This pins the clear rather
// than trusting callers.
TEST(SplinePieceMaterial, ClearingTheOverrideLetsThePieceFollowItsModel)
{
    ModelAsset model(GUID::Generate(), "kit.fbx");
    GUID embeddedSlot0, embeddedSlot1;
    const ModelRenderResources resources = TwoSubmeshResources(model, embeddedSlot0, embeddedSlot1);

    Components::MeshRenderer mr{};
    BindPieceMaterial(mr, resources, 1, MaterialRef(GUID::Generate()));
    ASSERT_FALSE(mr.materialAssetGuid.IsNull());

    BindPieceMaterial(mr, resources, 1, MaterialRef{});
    EXPECT_TRUE(mr.materialAssetGuid.IsNull())
        << "a cleared override must leave the piece following its model, not keep the old override";
}

// Registration note — why EnsureOverrideMaterialRegistered has no test here.
//
// It needs a live RenderServices, and every RenderServices fixture in the tree
// requires a real Vulkan device (MaterialBridgeIntegrationTests GTEST_SKIPs
// without one), so a unit test here would silently skip headless. What the
// function must guarantee is instead stated in its contract and checked by the
// arc's runtime editor gate: RegisterOneStandaloneMaterial is void with silent
// failure exits, so Ensure* re-reads the registry after the attempt, warns once
// per GUID on failure, and returns renderability; callers bind the override
// only on true, so a failed registration degrades to the caller's registered
// fallback instead of binding a GUID render extraction refuses (what that
// refusal looks like per piece is stated in SplinePieceMaterial.h). The return
// is re-evaluated per rebuild, so a GUID registered later by any other path
// starts applying without an editor restart.
