// Tests for ModelRenderSetup's submesh resolution and MeshRenderer GPU-field
// population — the scene-load path that binds a model-asset MeshRenderer to a
// GPU mesh handle. A regression here shows up as scene entities that load but
// never bind a meshGpuHandle, so extraction builds zero GPU instances and the
// viewport renders only sky. #433 (submesh-by-name) introduced the name-based
// selection exercised here; these cases pin the default binding path plus the
// known Synty multi-material-part limitation.

#include <gtest/gtest.h>

#include "Engine/Rendering/MeshNameRegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "Engine/Rendering/RenderServices.h"
#include "ECS/ChangeFilter.h"
#include "Assets/AuthoredLodImport.h"
#include "Assets/HlodMemberGather.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Name.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkinnedMeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Transform.h"
#include "AssetCore/GUID.h"
#include "ECS/World.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Types/Fnv1a.h"

#include "Engine/Rendering/Camera.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"

#include "EngineLogCapture.h"
#include "ModelAssetFbxTestAccess.h"
#include "TestCameraEye.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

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

} // namespace

// The default scene-load case (no positional meshId, no name selector) must
// resolve to submesh 0 — never a skip. This is the exact contract whose failure
// would leave every converted-scene MeshRenderer unbound (zero GPU instances).
TEST(ModelRenderSetupTest, ResolveSubmesh_DefaultNoIdNoName_BindsSubmeshZero)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_Roof_01", 1}}));

    Components::MeshRenderer mr{};
    mr.meshId = 0;
    mr.MeshNameId = 0;

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
}

// An explicit positional meshId always wins, even when a name selector is set.
TEST(ModelRenderSetupTest, ResolveSubmesh_ExplicitMeshIdWinsOverName)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_Roof_01", 1}, {"SM_Door_01", 2}}));

    Components::MeshRenderer mr{};
    mr.meshId = 2;
    mr.MeshNameId = Components::HashMeshName("SM_Wall_01"); // would pick 0 if consulted

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 2u);
}

// A non-zero MeshNameId selects the submesh whose name matches.
TEST(ModelRenderSetupTest, ResolveSubmesh_NameMatchSelectsNamedSubmesh)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_Roof_01", 1}, {"SM_Door_01", 2}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("SM_Door_01");

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 2u);
}

// Name matching is ASCII case-folded so importer/DCC casing never blocks a match.
TEST(ModelRenderSetupTest, ResolveSubmesh_NameMatchIsCaseFolded)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_Roof_01", 1}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("sm_roof_01"); // lowercase authored form

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 1u);
}

// A name miss falls back to submesh 0 (still binds) rather than skipping.
TEST(ModelRenderSetupTest, ResolveSubmesh_NameMissFallsBackToZero)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_Roof_01", 1}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("SM_DoesNotExist");

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
}

// Known limitation (documented, not desired): when an FBX node carries multiple
// material parts, the loader splits it into submeshes suffixed `_<partIdx>`
// (e.g. Synty `SM_Bld_Roof_Convex_Tower_02_0..3`), but the Unity-scene converter
// authors the bare node name (no suffix). The bare name therefore matches none
// of the suffixed submeshes and falls back to submesh 0. A real fix belongs in
// the converter (emit per-submesh names) or the loader, not here — this case
// pins current behavior so such a change is a deliberate, visible edit.
TEST(ModelRenderSetupTest, ResolveSubmesh_SyntyPartSuffix_KnownFallbackToZero)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Tower_02_0", 0}, {"SM_Tower_02_1", 1}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("SM_Tower_02"); // bare node name, no _<partIdx>

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
}

// Phase C1 (#3): the CONFIRMED-BROKEN collision case. Two distinct submeshes
// whose names differ only by a trailing "_LOD<N>" must resolve EXACTLY — a
// symmetric fold in the hash would collapse both to hash("Torso") and
// first-match-wins would misroute the "Torso_LOD1" query to submesh 0. The
// exact (raw) pass must resolve each to its own index.
TEST(ModelRenderSetupTest, ResolveSubmesh_DistinctLodSiblingsResolveExactly)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"Torso", 0}, {"Torso_LOD1", 1}, {"Head", 2}}));

    Components::MeshRenderer torso{};
    torso.MeshNameId = Components::HashMeshName("Torso");
    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, torso), 0u);

    Components::MeshRenderer lod1{};
    lod1.MeshNameId = Components::HashMeshName("Torso_LOD1");
    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, lod1), 1u)
        << "the _LOD1 sibling must resolve to its own index, not collapse onto Torso";
}

// Fallback pass: a bare base-name query resolves to a submesh that still carries
// a "_LOD0" suffix (no exact hit, so the folded pass strips the submesh suffix).
// The consumed base is the only such submesh, so nothing shadows it.
TEST(ModelRenderSetupTest, ResolveSubmesh_BareQueryFoldsToSuffixedConsumedBase)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"Torso_LOD0", 0}, {"Head", 1}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("Torso"); // bare base name, no exact hit

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
}

// Phase C2a end-to-end (R3): after _LOD-suffix consumption, an entity referencing
// the BARE base name binds the assembled LOD0 submesh, and the consumed siblings
// are gone so none can shadow it (exact-first pass hits the base directly).
TEST(ModelRenderSetupTest, ResolveSubmesh_ConsumedLodFamilyResolvesBaseName)
{
    Vector<Mesh> meshes = NamedMeshes({{"Torso", 0}, {"Torso_LOD1", 0}, {"Torso_LOD2", 0}, {"Head", 1}});
    for (Mesh& m : meshes) // give the siblings real geometry to consume
    {
        m.Vertices.resize(3);
        m.Indices = {0u, 1u, 2u};
    }
    ConsumeLodSuffixFamilies(meshes);

    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(std::move(meshes));
    ASSERT_EQ(model.GetMeshCount(), 2u); // Torso (authored) + Head; siblings consumed
    EXPECT_TRUE(model.GetMesh(0).HasAuthoredLODs());

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("Torso");
    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
}

// A plain part suffix ("_0", no "_LOD") is NOT folded — only "_LOD<N>" is.
TEST(ModelRenderSetupTest, ResolveSubmesh_PartSuffixIsNotFolded)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"Bolt_0", 0}, {"Bolt_1", 1}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("Bolt_1"); // exact match, no fold

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 1u);
}

// Phase C1 (#3): an explicit meshId past the submesh count must fall back to 0
// rather than flow out-of-range into GetMesh.
TEST(ModelRenderSetupTest, ResolveSubmesh_MeshIdOutOfRangeFallsBackToZero)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_Roof_01", 1}}));

    Components::MeshRenderer mr{};
    mr.meshId = 5; // only 2 submeshes exist

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
}

// A single-submesh model ignores the name selector entirely (early out).
TEST(ModelRenderSetupTest, ResolveSubmesh_SingleMeshIgnoresName)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Only_01", 0}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("SM_Something_Else");

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
}

// A miss names the mesh it wanted. The hash alone told nobody which submesh was
// missing, which is what made a wrong-submesh draw silent.
TEST(ModelRenderSetupTest, ResolveSubmesh_MissWarnsNamingTheMesh)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_Roof_01", 1}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = InternMeshName("SM_Absent_Leaves_07");

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("MeshNameProbe: sink is live");
        EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(lines, "MeshNameProbe: sink is live"), 1u)
        << "capture saw nothing at all, so an absent warning would prove nothing";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "SM_Absent_Leaves_07"), 1u)
        << "the miss must name the mesh: " << TestLog::FirstLineContaining(lines, "ModelRenderSetup");
}

// An id that never came through InternMeshName has no name to print — a scene
// that stored only `meshNameHash`. Say so rather than printing a bare number
// and leaving the reader to guess whether a name was lost or never existed.
TEST(ModelRenderSetupTest, ResolveSubmesh_MissWithoutANameSaysTheNameIsUnknown)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_Roof_01", 1}}));

    Components::MeshRenderer mr{};
    // Deliberately NOT interned: this is what reading a raw hash out of a file gives.
    mr.MeshNameId = Components::HashMeshName("SM_NeverInterned_Unique_31337");

    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        Logger::Log::Warning("MeshNameProbe: sink is live");
        EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(lines, "MeshNameProbe: sink is live"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "name unknown"), 1u)
        << TestLog::FirstLineContaining(lines, "ModelRenderSetup");
}

// The migration bridge: an id loaded as a bare hash gains its name the moment it
// binds, so saving that scene writes `meshName` and the file stops depending on
// the hash function.
TEST(ModelRenderSetupTest, ResolveSubmesh_ExactMatchInternsTheMatchedName)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_MigrateMe_02", 1}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("SM_MigrateMe_02"); // as read from meshNameHash
    ASSERT_TRUE(FindMeshName(mr.MeshNameId).empty()) << "precondition: no name known yet";

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 1u);
    EXPECT_EQ(FindMeshName(mr.MeshNameId), "SM_MigrateMe_02");
}

// The folded pass must intern the FOLDED spelling: that is the string whose hash
// is the id, so it is the one a save can write and a reload can re-derive.
TEST(ModelRenderSetupTest, ResolveSubmesh_FoldedMatchInternsTheFoldedSpelling)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_FoldMe_09_LOD0", 0}, {"Head", 1}}));

    Components::MeshRenderer mr{};
    mr.MeshNameId = Components::HashMeshName("SM_FoldMe_09"); // bare base, folded pass hits
    ASSERT_TRUE(FindMeshName(mr.MeshNameId).empty());

    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, mr), 0u);
    EXPECT_EQ(FindMeshName(mr.MeshNameId), "SM_FoldMe_09");
    EXPECT_EQ(Components::HashMeshName(FindMeshName(mr.MeshNameId)), mr.MeshNameId);
}

// #1671's fold, from the file's point of view. A scene authored before the fold
// named the part `..._LOD1_0`; the model now exposes `..._LOD0_0`.
//   - the NAME the file stored re-hashes today into the id that binds;
//   - the HASH a pre-fold editor would have saved is a number today's function
//     never produces, so it misses both passes and silently draws submesh 0.
// This is the whole reason the selector is saved as text.
TEST(ModelRenderSetupTest, ResolveSubmesh_PreFoldNameBindsWherePreFoldHashOrphans)
{
    // Part _1 is the leaves; part _0 is the bark. Binding the wrong one is the
    // #1671 symptom, so the wanted submesh sits at a non-zero index and the
    // fallback-to-zero is visibly the wrong answer.
    constexpr const char* kAuthoredBeforeFold = "SM_Farm_GenTree_A_FullTree_01_LOD1_1";

    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Farm_GenTree_A_FullTree_01_LOD0_0", 0},
                                        {"SM_Farm_GenTree_A_FullTree_01_LOD0_1", 1}}));

    // The name the scene file carries, re-hashed by today's engine.
    Components::MeshRenderer byName{};
    byName.MeshNameId = InternMeshName(kAuthoredBeforeFold);
    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, byName), 1u)
        << "the stored NAME still selects the leaves after the hash function changed";

    // What a pre-fold editor save stored instead: FNV-1a over the whole
    // case-folded name, with no interior "_LOD<N>" split.
    uint64_t preFoldHash = Hashing::kFnv1a64OffsetBasis;
    for (const char* p = kAuthoredBeforeFold; *p != '\0'; ++p)
    {
        const char folded = (*p >= 'A' && *p <= 'Z') ? static_cast<char>(*p - 'A' + 'a') : *p;
        preFoldHash ^= static_cast<unsigned char>(folded);
        preFoldHash *= Hashing::kFnv1a64Prime;
    }
    ASSERT_NE(preFoldHash, byName.MeshNameId) << "the fold must actually have changed this id";

    Components::MeshRenderer byHash{};
    byHash.MeshNameId = preFoldHash;
    EXPECT_EQ(ResolveSubmeshIndex(GUID::Generate(), model, byHash), 0u)
        << "an orphaned hash falls back to submesh 0 — bark drawn where leaves belong";
}

// PopulateMeshRenderer binds the GPU handle for a valid submesh and records the
// model GUID. This is the write half of the resolve path; if it left the handle
// zero, the entity would load but never render.
TEST(ModelRenderSetupTest, PopulateMeshRenderer_ValidSubmesh_BindsHandle)
{
    ModelRenderResources resources{};
    resources.modelGuid = GUID::Generate();
    resources.meshHandles = {Rendering::MeshGPUHandle(1u, static_cast<uint8_t>(1))};

    Components::MeshRenderer mr{};
    PopulateMeshRenderer(mr, resources, 0);

    EXPECT_NE(mr.meshGpuHandleId, 0u);
    EXPECT_EQ(mr.modelAssetGuid.ToGuid(), resources.modelGuid);
}

// An out-of-range submesh leaves the handle unbound (zero) rather than reading
// past the handle array.
TEST(ModelRenderSetupTest, PopulateMeshRenderer_OutOfRangeSubmesh_LeavesHandleUnbound)
{
    ModelRenderResources resources{};
    resources.modelGuid = GUID::Generate();
    resources.meshHandles = {Rendering::MeshGPUHandle(1u, static_cast<uint8_t>(1))};

    Components::MeshRenderer mr{};
    PopulateMeshRenderer(mr, resources, 5);

    EXPECT_EQ(mr.meshGpuHandleId, 0u);
}

// The part's material is its own: the fill never writes it. A part with no material stays
// without one (it follows the model's slot), and a part's own material survives the fill.
TEST(ModelRenderSetupTest, PopulateMeshRenderer_NeverWritesThePartsMaterial)
{
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest(NamedMeshes({{"SM_Wall_01", 0}, {"SM_Roof_01", 1}}));
    auto state = std::make_shared<Rendering::ModelMaterialState>();
    state->SlotMaterials = {GUID::Generate(), GUID::Generate()};
    state->FollowMaterials = state->SlotMaterials;

    ModelRenderResources resources{};
    resources.modelGuid = GUID::Generate();
    resources.modelAsset = &model;
    resources.meshHandles = {Rendering::MeshGPUHandle(1u, static_cast<uint8_t>(1)),
                             Rendering::MeshGPUHandle(2u, static_cast<uint8_t>(1))};
    resources.materialState = state;

    Components::MeshRenderer following{};
    PopulateMeshRenderer(following, resources, 1);
    EXPECT_TRUE(following.materialAssetGuid.IsNull()) << "a part with no material follows its model";
    EXPECT_NE(following.meshGpuHandleId, 0u);

    const GUID own = GUID::Generate();
    Components::MeshRenderer owning{};
    owning.materialAssetGuid.Set(own);
    PopulateMeshRenderer(owning, resources, 1);
    EXPECT_EQ(owning.materialAssetGuid.ToGuid(), own) << "the part's own material wins over the model's slot";
}

namespace
{

// A two-part model whose parts use file materials 0 and 1, with a third submesh that names a
// material the file does not have.
void BuildTwoMaterialModel(ModelAsset& model)
{
    Vector<Mesh> meshes;
    Vector<ImportedMaterialData> materials;
    for (uint32 index = 0; index < 3; ++index)
    {
        Mesh mesh;
        mesh.Name = "Part" + std::to_string(index);
        mesh.Vertices.resize(3);
        mesh.Vertices[1].Position[0] = 1.0f;
        mesh.Vertices[2].Position[1] = 1.0f;
        mesh.Indices = {0u, 1u, 2u};
        mesh.MaterialIndex = index;
        meshes.push_back(mesh);
    }
    for (const char* name : {"Bark", "Leaves"})
    {
        ImportedMaterialData material{};
        material.Name = name;
        std::fill_n(material.DiffuseColor, 4, 1.0f);
        materials.push_back(material);
    }
    ModelAssetFbxTestAccess::DemoteMasks(model, meshes, materials, {});
    model.SetMeshesForTest(std::move(meshes));
}

} // namespace

// What a part draws: its own material, else its submesh's slot material from the model, else nothing.
TEST(ModelRenderSetupTest, DrawnMaterialIsThePartsOwnElseItsModelsSlot)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    const GUID modelGuid = GUID::Generate();
    ModelAsset model(modelGuid, "synthetic://tree.gltf");
    BuildTwoMaterialModel(model);
    const auto resources = RegisterLoadedModelRenderResources(rs, modelGuid, model);
    ASSERT_TRUE(resources);
    const auto& registry = rs.GetMeshGPURegistry();

    Components::MeshRenderer leaves{};
    PopulateMeshRenderer(leaves, *resources, 1);
    EXPECT_EQ(DrawnMaterialGuid(registry, leaves), ModelMaterialBridge::DeriveMaterialGuid(modelGuid, 1));
    EXPECT_NE(rs.Materials().Registry().Find(DrawnMaterialGuid(registry, leaves)), nullptr)
        << "the file's material is registered with the model";

    const GUID own = GUID::Generate();
    Components::MeshRenderer owning = leaves;
    owning.materialAssetGuid.Set(own);
    EXPECT_EQ(DrawnMaterialGuid(registry, owning), own);

    Components::MeshRenderer noFileMaterial{};
    PopulateMeshRenderer(noFileMaterial, *resources, 2);
    EXPECT_TRUE(DrawnMaterialGuid(registry, noFileMaterial).IsNull())
        << "a submesh whose file material does not exist draws nothing";

    EXPECT_TRUE(DrawnMaterialGuid(registry, Components::MeshRenderer{}).IsNull()) << "no model, no material";

    device->Shutdown();
}

namespace
{

void MakeMaterialDrawable(Material& material, uint32 gpuSceneMaterialIndex)
{
    Material::TestFactory::SetGraphicsPipelineId(material, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(material, gpuSceneMaterialIndex);
}

ECS::Entity SpawnScenePart(ECS::World& world, const ModelRenderResources& resources, uint32 submeshIndex,
                           const GUID& ownMaterialGuid, float positionX)
{
    ECS::Entity entity = world.Create();
    entity.Set(Components::Transform::FromTRS(Mathematics::WorldPosition{positionX, 0.0f, 0.0f},
                                              Mathematics::Quaternion{},
                                              Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
    Components::LocalBounds bounds{};
    bounds.Box = Mathematics::BoundingBox::FromMinMax(Mathematics::Vector3{0.0f, 0.0f, 0.0f},
                                                      Mathematics::Vector3{1.0f, 1.0f, 0.0f});
    entity.Set(bounds);

    Components::MeshRenderer meshRenderer{};
    meshRenderer.meshId = submeshIndex;
    meshRenderer.RenderLayers = Rendering::RenderLayerMask::Default();
    PopulateMeshRenderer(meshRenderer, resources, submeshIndex);
    if (!ownMaterialGuid.IsNull())
        meshRenderer.materialAssetGuid.Set(ownMaterialGuid);
    entity.Set(meshRenderer);
    return entity;
}

void StepExtractionFrame(ECS::World& world, TransformHierarchySystem& hierarchy, RenderExtractionSystem& extraction)
{
    constexpr float32 kFrameDeltaSeconds = 1.0f / 60.0f;
    world.ProcessCommands();
    hierarchy.Update(world, kFrameDeltaSeconds);
    extraction.Update(world, kFrameDeltaSeconds);
    world.SwapComponentDirtyFeed();
}

bool PrimeExtractionFastPath(ECS::World& world, TransformHierarchySystem& hierarchy, RenderExtractionSystem& extraction)
{
    constexpr int kMaxPrimeFrames = 6;
    for (int frame = 0; frame < kMaxPrimeFrames; ++frame)
    {
        StepExtractionFrame(world, hierarchy, extraction);
        if (extraction.GetStats().FastFrame != 0u)
            return true;
    }
    return false;
}

GUID ExtractedMaterialOf(const ECS::World& world, const RenderExtractionSystem& extraction, ECS::EntityHandle entity)
{
    const auto* gpuData = world.GetComponent<Components::MeshGPUData>(entity);
    if (!gpuData || gpuData->instanceIndex == Rendering::GPUScene::kInvalidInstanceIndex)
        return GUID::Null();
    for (const WorldSubmissionRecord& submission : extraction.GetSubmissionsForTest())
    {
        if (submission.instanceIndex == gpuData->instanceIndex && submission.material)
            return submission.material->GetGuid();
    }
    return GUID::Null();
}

GUID GatheredMaterialOf(const Hlod::GatheredMembers& gathered, ECS::EntityHandle entity)
{
    for (size_t memberIndex = 0; memberIndex < gathered.Entities.size(); ++memberIndex)
    {
        if (gathered.Entities[memberIndex] == entity)
            return gathered.Members[memberIndex].MaterialGuid;
    }
    return GUID::Null();
}

} // namespace

// Extraction (both full and always-refresh lanes) and HLOD member gather agree on the material each
// part draws: its own material, its model's slot material when it has none, and null when the
// submesh has no file material.
TEST(ModelRenderSetupTest, ExtractionAndHlodGatherAgreeOnDrawnMaterial)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    {
        RenderServices renderServices;
        ASSERT_TRUE(renderServices.Initialize(device.get()));

        const GUID modelGuid = GUID::Generate();
        ModelAsset model(modelGuid, "synthetic://tree.gltf");
        BuildTwoMaterialModel(model);
        const auto resources = RegisterLoadedModelRenderResources(renderServices, modelGuid, model);
        ASSERT_TRUE(resources);

        const GUID leavesSlotGuid = ModelMaterialBridge::DeriveMaterialGuid(modelGuid, 1);
        Material* leavesMaterial = renderServices.Materials().Registry().Find(leavesSlotGuid);
        ASSERT_NE(leavesMaterial, nullptr);
        MakeMaterialDrawable(*leavesMaterial, 1u);

        const GUID ownGuid = GUID::Generate();
        MaterialDocument ownDoc{};
        ownDoc.materialName = "OwnOverrideMaterial";
        ownDoc.lightingModel = "StandardPBR";
        ownDoc.surfaceShader = "surfaces/standard_surface.glsl";
        Material* ownMaterial = renderServices.Materials().Registry().Register(ownGuid, ownDoc);
        ASSERT_NE(ownMaterial, nullptr);
        MakeMaterialDrawable(*ownMaterial, 2u);

        {
            ECS::World world(nullptr);
            world.EnableComponentDirtyFeed(ECS::GetComponentTypeId<Components::WorldTransform>());
            Rendering::CameraData cameraData{};
            cameraData.view = Mathematics::Matrix4x4::Identity();
            cameraData.proj = Mathematics::Matrix4x4::Identity();
            cameraData.viewProj = Mathematics::Matrix4x4::Identity();
            constexpr Rendering::CameraRanges kCameraRanges{0.1f, 1000.0f};
            const Rendering::CameraId cameraId = renderServices.Views().AllocateCamera("AgreementTestCamera");
            renderServices.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(cameraData),
                                                 kCameraRanges);
            const Rendering::ViewId viewId = renderServices.Views().AllocateView("AgreementTestView", cameraId);
            renderServices.Views().SetViewWorldId(viewId, world.GetWorldId());
            renderServices.Views().SetViewRenderLayerMask(viewId, Rendering::RenderLayerMask::Default());

            const ECS::Entity owningEntity = SpawnScenePart(world, *resources, 0u, ownGuid, 0.0f);
            const ECS::Entity followingEntity = SpawnScenePart(world, *resources, 1u, GUID::Null(), 2.0f);
            const ECS::Entity noFileMaterialEntity = SpawnScenePart(world, *resources, 2u, GUID::Null(), 4.0f);
            ECS::Entity alwaysRefreshFollowingEntity = SpawnScenePart(world, *resources, 1u, GUID::Null(), 6.0f);
            alwaysRefreshFollowingEntity.Set(Components::AnimatorRef{});

            const ECS::EntityHandle owning = owningEntity.GetHandle();
            const ECS::EntityHandle following = followingEntity.GetHandle();
            const ECS::EntityHandle noFileMaterial = noFileMaterialEntity.GetHandle();
            const ECS::EntityHandle alwaysRefreshFollowing = alwaysRefreshFollowingEntity.GetHandle();

            TransformHierarchySystem hierarchy;
            RenderExtractionSystem extraction(&renderServices);
            ASSERT_TRUE(PrimeExtractionFastPath(world, hierarchy, extraction));

            constexpr double kMovedPositionX = 12.0;
            alwaysRefreshFollowingEntity.Set(Components::Transform::FromTRS(
                Mathematics::WorldPosition{kMovedPositionX, 0.0, 0.0},
                Mathematics::Quaternion{},
                Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
            StepExtractionFrame(world, hierarchy, extraction);

            ASSERT_EQ(extraction.GetStats().FastFrame, 1u);
            EXPECT_EQ(extraction.GetStats().FeedPatchedCount, 0u);
            EXPECT_EQ(extraction.GetStats().SubsetRefreshedCount, 1u);
            const auto* alwaysRefreshGpu = world.GetComponent<Components::MeshGPUData>(alwaysRefreshFollowing);
            ASSERT_NE(alwaysRefreshGpu, nullptr);
            ASSERT_NE(alwaysRefreshGpu->instanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
            const Rendering::GPUInstance& refreshedInstance =
                renderServices.GetGPUScene()->GetInstances()[alwaysRefreshGpu->instanceIndex];
            EXPECT_FLOAT_EQ(refreshedInstance.transform.Data()[12], static_cast<float>(kMovedPositionX));
            EXPECT_EQ(refreshedInstance.materialIndex, leavesMaterial->GetGpuSceneMaterialIndex());

            const Hlod::ModelResolver resolver = [&model, &modelGuid](const GUID& guid) -> const ModelAsset* {
                return guid == modelGuid ? &model : nullptr;
            };
            const Hlod::GatheredMembers gathered = Hlod::GatherHlodMembers(world, resolver);

            const GUID ownExtracted = ExtractedMaterialOf(world, extraction, owning);
            const GUID followExtracted = ExtractedMaterialOf(world, extraction, following);
            const GUID alwaysRefreshExtracted = ExtractedMaterialOf(world, extraction, alwaysRefreshFollowing);
            const GUID noneExtracted = ExtractedMaterialOf(world, extraction, noFileMaterial);

            EXPECT_EQ(ownExtracted, ownGuid);
            EXPECT_EQ(followExtracted, leavesSlotGuid);
            EXPECT_EQ(alwaysRefreshExtracted, leavesSlotGuid);
            EXPECT_TRUE(noneExtracted.IsNull());

            EXPECT_EQ(GatheredMaterialOf(gathered, owning), ownExtracted);
            EXPECT_EQ(GatheredMaterialOf(gathered, following), followExtracted);
            EXPECT_EQ(GatheredMaterialOf(gathered, alwaysRefreshFollowing), alwaysRefreshExtracted);
            EXPECT_EQ(GatheredMaterialOf(gathered, noFileMaterial), noneExtracted);
            EXPECT_EQ(gathered.SkippedNoMaterial, 1u);

            const auto& meshRegistry = renderServices.GetMeshGPURegistry();
            EXPECT_EQ(DrawnMaterialGuid(meshRegistry, *world.GetComponent<Components::MeshRenderer>(owning)),
                      ownExtracted);
            EXPECT_EQ(DrawnMaterialGuid(meshRegistry, *world.GetComponent<Components::MeshRenderer>(following)),
                      followExtracted);
            EXPECT_EQ(
                DrawnMaterialGuid(meshRegistry, *world.GetComponent<Components::MeshRenderer>(alwaysRefreshFollowing)),
                alwaysRefreshExtracted);
            EXPECT_EQ(DrawnMaterialGuid(meshRegistry, *world.GetComponent<Components::MeshRenderer>(noFileMaterial)),
                      noneExtracted);
        }

        renderServices.Shutdown();
    }

    device->Shutdown();
}

// --- Cache-seeded resolve-body parity (P2) -----------------------------------
// ResolveOneModelEntity is the per-entity body the scene-load resolve and the
// incremental SceneBuildPump share. These drive it directly with a PRE-SEEDED
// ModelResolveCache (so no AssetManager load, no real GPU model resolve) and
// pin the exact component set it writes — the guard against future drift when
// the body is edited. Device-gated only because ResolveOneModelEntity's bounds
// fallback queries RenderServices' mesh registry.

namespace
{

Mesh StaticMesh(const char* name, uint32 materialIndex)
{
    Mesh m;
    m.Name = name;
    m.MaterialIndex = materialIndex;
    m.Vertices.resize(3);
    m.Indices = {0u, 1u, 2u};
    return m;
}

Mesh SkinnedMesh(const char* name, uint32 materialIndex)
{
    Mesh m = StaticMesh(name, materialIndex);
    m.Skinned = true;
    m.Joints0.resize(m.Vertices.size() * 4); // IsSkinned() checks size == Vertices*4
    m.Weights0.resize(m.Vertices.size() * 4);
    return m;
}

// Synthetic resources for `model`, keyed by `modelGuid`, with a distinct derived
// material GUID per slot and handles that are NOT in any real registry (so the
// bounds path takes the ComputeModelBounds fallback rather than a GPU lookup).
ModelRenderResources SeededResources(const GUID& modelGuid, ModelAsset& model,
                                     GUID& outSlot0, GUID& outSlot1)
{
    outSlot0 = GUID::Generate();
    outSlot1 = GUID::Generate();
    ModelRenderResources res{};
    res.modelGuid = modelGuid;
    res.modelAsset = &model;
    res.meshHandles = {Rendering::MeshGPUHandle(1u, static_cast<uint8_t>(1)),
                       Rendering::MeshGPUHandle(2u, static_cast<uint8_t>(1))};
    ConvertedModelMaterial slot0{};
    slot0.materialIndex = 0;
    slot0.derivedGuid = outSlot0;
    ConvertedModelMaterial slot1{};
    slot1.materialIndex = 1;
    slot1.derivedGuid = outSlot1;
    auto state = std::make_shared<Rendering::ModelMaterialState>();
    state->Converted = std::make_shared<const std::vector<ConvertedModelMaterial>>(std::vector{slot0, slot1});
    state->SlotMaterials = {outSlot0, outSlot1};
    state->FollowMaterials = state->SlotMaterials;
    res.materialState = state;
    return res;
}

} // namespace

// A static (non-skinned, no morph) entity gains a bound mesh handle, LocalBounds,
// and WorldTransform — and NO SkinnedMeshRenderer / MorphTargetWeights.
TEST(ModelRenderSetupTest, ResolveOneModelEntity_Static_WritesExpectedComponentSet)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    ECS::World world;
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest([]{ Vector<Mesh> v; v.push_back(StaticMesh("SM_Wall_01", 0)); return v; }());

    const GUID modelGuid = GUID::Generate();
    GUID slot0, slot1;
    ModelResolveCache cache;
    cache.emplace(modelGuid, SeededResources(modelGuid, model, slot0, slot1));

    Components::MeshRenderer mr{};
    mr.modelAssetGuid.Set(modelGuid); // meshGpuHandleId == 0 (unresolved)
    ECS::EntityHandle e = world.Create<Components::MeshRenderer>(mr).GetHandle();

    ResolveOneModelEntity(world, rs, e, modelGuid, cache);

    const auto* out = world.GetComponent<Components::MeshRenderer>(e);
    ASSERT_NE(out, nullptr);
    EXPECT_NE(out->meshGpuHandleId, 0u) << "static entity must bind its GPU mesh handle";
    EXPECT_TRUE(out->materialAssetGuid.IsNull()) << "a part with no material follows its model's slot";
    EXPECT_EQ(world.GetComponent<Components::SkinnedMeshRenderer>(e), nullptr);
    EXPECT_EQ(world.GetComponent<Components::MorphTargetWeights>(e), nullptr);
    EXPECT_NE(world.GetComponent<Components::LocalBounds>(e), nullptr);
    EXPECT_NE(world.GetComponent<Components::WorldTransform>(e), nullptr);

    device->Shutdown();
}

// A skinned submesh additionally gains a SkinnedMeshRenderer (scene files author
// only the MeshRenderer; the resolve reconstructs the skinned component).
TEST(ModelRenderSetupTest, ResolveOneModelEntity_Skinned_AddsSkinnedMeshRenderer)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    ECS::World world;
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest([]{ Vector<Mesh> v; v.push_back(SkinnedMesh("SM_Body_01", 0)); return v; }());

    const GUID modelGuid = GUID::Generate();
    GUID slot0, slot1;
    ModelResolveCache cache;
    cache.emplace(modelGuid, SeededResources(modelGuid, model, slot0, slot1));

    Components::MeshRenderer mr{};
    mr.modelAssetGuid.Set(modelGuid);
    ECS::EntityHandle e = world.Create<Components::MeshRenderer>(mr).GetHandle();

    ResolveOneModelEntity(world, rs, e, modelGuid, cache);

    EXPECT_NE(world.GetComponent<Components::MeshRenderer>(e)->meshGpuHandleId, 0u);
    EXPECT_NE(world.GetComponent<Components::SkinnedMeshRenderer>(e), nullptr)
        << "a skinned submesh must reconstruct its SkinnedMeshRenderer";

    device->Shutdown();
}

// A scene-authored material on a multi-material submesh (k>0) is the part's own and
// survives the resolve — the [mat k] recolor path.
TEST(ModelRenderSetupTest, ResolveOneModelEntity_KeepsThePartsOwnMaterial)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    ECS::World world;
    ModelAsset model(GUID::Generate(), "test.fbx");
    model.SetMeshesForTest([]{
        Vector<Mesh> v;
        v.push_back(StaticMesh("SM_Wall_01", 0));
        v.push_back(StaticMesh("SM_Roof_01", 1));
        return v;
    }());

    const GUID modelGuid = GUID::Generate();
    GUID slot0, slot1;
    ModelResolveCache cache;
    cache.emplace(modelGuid, SeededResources(modelGuid, model, slot0, slot1));

    const GUID authored = GUID::Generate();
    Components::MeshRenderer mr{};
    mr.modelAssetGuid.Set(modelGuid);
    mr.meshId = 1;                       // target submesh 1 (embedded material = slot1)
    mr.materialAssetGuid.Set(authored);  // explicit scene override
    ECS::EntityHandle e = world.Create<Components::MeshRenderer>(mr).GetHandle();

    ResolveOneModelEntity(world, rs, e, modelGuid, cache);

    const auto* out = world.GetComponent<Components::MeshRenderer>(e);
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(out->materialAssetGuid.ToGuid(), authored)
        << "explicit scene material must win over the embedded submesh material";
    EXPECT_NE(out->materialAssetGuid.ToGuid(), slot1);
    EXPECT_NE(out->meshGpuHandleId, 0u);

    device->Shutdown();
}

// A model with no mesh (an animation-only file) leaves the renderer unbound. A second resolve of it writes the same
// values, so it must not mark the MeshRenderer changed: the changed-renderer bind walk would resolve it again each frame.
TEST(ModelRenderSetupTest, ResolveOneModelEntity_MarksTheRendererOnlyWhenItsBindingChanges)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    ECS::World world;
    ModelAsset meshModel(GUID::Generate(), "mesh.fbx");
    meshModel.SetMeshesForTest([]{ Vector<Mesh> v; v.push_back(StaticMesh("SM_Wall_01", 0)); return v; }());
    ModelAsset clipModel(GUID::Generate(), "clip.fbx");

    const GUID meshGuid = GUID::Generate();
    const GUID clipGuid = GUID::Generate();
    GUID slot0, slot1;
    ModelResolveCache cache;
    cache.emplace(meshGuid, SeededResources(meshGuid, meshModel, slot0, slot1));
    ModelRenderResources clipResources = SeededResources(clipGuid, clipModel, slot0, slot1);
    clipResources.meshHandles.clear();
    cache.emplace(clipGuid, std::move(clipResources));

    Components::MeshRenderer authored{};
    authored.modelAssetGuid.Set(clipGuid);
    const ECS::EntityHandle clip = world.Create<Components::MeshRenderer>(authored).GetHandle();
    ResolveOneModelEntity(world, rs, clip, clipGuid, cache);
    ASSERT_EQ(world.GetComponent<Components::MeshRenderer>(clip)->meshGpuHandleId, 0u);

    authored.modelAssetGuid.Set(meshGuid);
    const ECS::EntityHandle mesh = world.Create<Components::MeshRenderer>(authored).GetHandle();
    world.AddComponentImmediate(mesh, Components::MakeName("mesh")); // a chunk of its own

    const uint64 before = world.GetGlobalSystemVersion();
    ResolveOneModelEntity(world, rs, clip, clipGuid, cache);
    ResolveOneModelEntity(world, rs, mesh, meshGuid, cache);

    std::vector<ECS::EntityHandle> marked;
    auto renderers = world.Query<ECS::Read<Components::MeshRenderer>>();
    renderers.Changed<Components::MeshRenderer>(ECS::ChangeGate{before});
    renderers.Each([&marked](ECS::EntityHandle entity, const Components::MeshRenderer&) { marked.push_back(entity); });
    EXPECT_EQ(marked, std::vector<ECS::EntityHandle>{mesh}) << "only the renderer whose mesh handle it bound is marked";
    EXPECT_NE(world.GetComponent<Components::MeshRenderer>(mesh)->meshGpuHandleId, 0u);

    device->Shutdown();
}

// Runtime bind walks Changed MeshRenderers and hands the unresolved ones to the
// resolve service. An unresolvable model GUID is a miss the service records
// once: the contract is "no crash, no retry once the miss is recorded".
TEST(ModelRenderSetupTest, BindChangedMeshRenderers_UnresolvableGuidDoesNotCrash)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    ECS::World world;
    Components::MeshRenderer mr{};
    mr.meshGpuHandleId = 0;
    uint8_t bytes[16] = {0xEE, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                         0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
    mr.modelAssetGuid.Set(GUID::FromBytes(bytes));
    world.Create<Components::MeshRenderer>(mr);

    ECS::ChangeGate gate{};
    SceneResolveService resolves;
    BindChangedMeshRenderers(world, &rs, gate, resolves);
    EXPECT_NE(gate.LastRunVersion, 0u);
    EXPECT_EQ(resolves.Counts().HeldEntities, 1u) << "the unresolved entity was handed to the service";
    resolves.Step(world, &rs, std::chrono::milliseconds(5));
    EXPECT_EQ(resolves.Counts().HeldEntities, 0u);
    EXPECT_EQ(resolves.Counts().MissedEntities, 1u);

    BindChangedMeshRenderers(world, &rs, gate, resolves);
    EXPECT_EQ(resolves.Counts().HeldEntities, 0u) << "an unchanged entity was handed over again";

    device->Shutdown();
}
