// The spline recipes while the material that they name still loads: no update waits for it. A piece is bound to the
// material at once and shows nothing before the material is registered, as every other mesh does; a material that
// cannot load gives way to the material that the recipe has without one. A model or a material whose file comes later
// is taken then.

#include "HeldAssetImportFixture.h"

#include "Components/Hierarchy.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineFence.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Spline/SplinePlacement.h"
#include "Components/Spline/SplineWall.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Mathematics/Vector3.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineNetwork.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/RecipeBuildStates.h"
#include "SplineRecipes/RecipeControllers.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/TerrainService.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine
{
namespace
{

using Mathematics::Vector3;
using SplineRecipes::BuildState;

constexpr float32 kFrameSeconds = 0.3f;
// Past the settle window of every recipe and the rebuild that it gates.
constexpr uint32 kMaxUpdates = 12;
constexpr uint32 kStripsAtRest = 40;
constexpr const char* kRoughMaterial =
    R"({"schemaVersion": 3, "materialName": "Rough", "lightingModel": "StandardPBR", "properties": {"roughness": 0.9}})";

class RecipeMaterialLoadTest : public Testing::HeldAssetImportFixture
{
  protected:
    void SetUp() override
    {
        HeldAssetImportFixture::SetUp();
        if (!m_ServicesInitialized)
            return;
        m_OwnsSplines = !SplineECS::SplineService::IsInitialized();
        if (m_OwnsSplines)
            SplineECS::SplineService::Initialize();
        m_OwnsNetwork = !SplineECS::SplineNetwork::IsInitialized();
        if (m_OwnsNetwork)
            SplineECS::SplineNetwork::Initialize();
        m_OwnsTerrain = !TerrainECS::TerrainService::IsInitialized();
        if (m_OwnsTerrain)
            TerrainECS::TerrainService::Initialize();
        m_World.emplace();
        m_Controllers.emplace(m_Services->GetMeshGPURegistry());
    }

    void TearDown() override
    {
        if (m_Controllers)
        {
            EXPECT_EQ(m_Controllers->WakeCounts().Missed, 0u) << "only the audit saw a change of a material";
            m_Controllers->ReleaseSceneScoped(*m_World, &*m_Services);
        }
        m_Controllers.reset();
        m_World.reset();
        if (m_OwnsTerrain)
            TerrainECS::TerrainService::Shutdown();
        if (m_OwnsNetwork)
            SplineECS::SplineNetwork::Shutdown();
        if (m_OwnsSplines)
            SplineECS::SplineService::Shutdown();
        HeldAssetImportFixture::TearDown();
    }

    ECS::EntityHandle CreateSpline(std::initializer_list<Vector3> points)
    {
        auto& splines = SplineECS::SplineService::Get();
        const auto handle = splines.CreateSpline(Spline::SplineType::Linear, false);
        Spline::SplineData* data = splines.GetSplineData(handle);
        for (const Vector3& point : points)
            data->AddPoint(point, 2.0f);
        splines.RebuildCache(handle);
        Components::SplineComponent spline{};
        spline.SplineDataIndex = handle.Index();
        spline.SplineDataGeneration = handle.Generation();
        const ECS::EntityHandle entity = m_World->CreateEntity();
        m_World->AddComponentImmediate(entity, spline);
        m_World->AddComponentImmediate(entity, Components::WorldTransform{});
        return entity;
    }

    // `recipe` on a straight spline of 24 m.
    template <typename Recipe>
    ECS::EntityHandle CreateRecipe(const Recipe& recipe)
    {
        const ECS::EntityHandle entity = CreateSpline({Vector3(0.0f, 0.0f, 0.0f), Vector3(24.0f, 0.0f, 0.0f)});
        m_World->AddComponentImmediate(entity, recipe);
        return entity;
    }

    static Components::MaterialRef Reference(const GUID& material) { return Components::MaterialRef(material); }

    // A resident model of one cube, whose slot 0 has no assigned material.
    static GUID RegisterCubeModel()
    {
        const GUID guid = GUID::Generate();
        auto model = std::make_shared<ModelAsset>(guid, "cube.fbx");
        Vector<Mesh> meshes;
        meshes.push_back(Engine::Renderer::PrimitiveGenerator::GenerateCube(0.5f));
        model->SetMeshesForTest(std::move(meshes));
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(guid, model);
        return guid;
    }

    // Flat terrain at y = 0, 40 m square about the origin: a paving reads the ground under it.
    void CreateFlatTerrain()
    {
        Terrain::TerrainConfig config{};
        config.HeightmapWidth = 9;
        config.HeightmapHeight = 9;
        config.WorldSizeX = 40.0f;
        config.WorldSizeZ = 40.0f;
        config.HeightScale = 1.0f;
        config.LODLevels = 1;
        config.PatchGridSize = 8;
        const auto handle = TerrainECS::TerrainService::Get().CreateTerrain(config);
        ASSERT_NE(handle.Generation, 0u);
        Components::Terrain terrain{};
        terrain.SizeX = config.WorldSizeX;
        terrain.SizeZ = config.WorldSizeZ;
        terrain.HeightScale = config.HeightScale;
        terrain.TerrainDataHandle = handle.Index;
        terrain.TerrainDataGeneration = handle.Generation;
        const ECS::EntityHandle entity = m_World->CreateEntity();
        m_World->AddComponentImmediate(entity, terrain);
        m_World->AddComponentImmediate(entity, Components::WorldTransform{});
    }

    // A road paved with `material` and a road that yields to it: the paving has a lid and a seam band.
    ECS::EntityHandle CreatePavedJunction(const Components::MaterialRef& material)
    {
        CreateFlatTerrain();
        Components::SplineExtrude crown{};
        crown.Profile = Components::SplineExtrudeProfile::Crown;
        const ECS::EntityHandle through = CreateSpline({Vector3(-18.0f, 0.0f, 0.0f), Vector3(18.0f, 0.0f, 0.0f)});
        const ECS::EntityHandle yielding = CreateSpline({Vector3(0.0f, 0.0f, 18.0f), Vector3(0.0f, 0.0f, 0.0f)});
        for (const ECS::EntityHandle road : {through, yielding})
        {
            m_World->AddComponentImmediate(
                road, Components::SplineNetworkMember{Components::SplineNetworkMemberKind::Road});
            m_World->AddComponentImmediate(road, crown);
        }
        Components::SplinePaving paving{};
        paving.Material = material;
        m_World->AddComponentImmediate(through, paving);
        return through;
    }

    void Update()
    {
        EngineCore::GetInstance().GetAssetManager().Update();
        SplineECS::SplineNetwork::Get().Update(*m_World);
        m_Controllers->Update(*m_World, &*m_Services, nullptr, kFrameSeconds);
        m_World->ProcessCommands();
    }

    BuildState StateOf(ECS::EntityHandle recipe)
    {
        return m_Controllers->BuildStates().StateOf(*m_World, recipe).State;
    }

    // Updates until `recipe` is built. False when an update waited for the held material: the gate is open then.
    testing::AssertionResult IsBuiltWhileTheMaterialLoads(ECS::EntityHandle recipe)
    {
        for (uint32 i = 0; i < kMaxUpdates && StateOf(recipe) != BuildState::Built; ++i)
            Update();
        if (m_Gate.IsReleased())
            return testing::AssertionFailure() << "an update waited for the material";
        if (StateOf(recipe) != BuildState::Built)
            return testing::AssertionFailure() << "the recipe did not build";
        return testing::AssertionSuccess();
    }

    template <typename Done>
    testing::AssertionResult UpdatesUntil(Done done)
    {
        return Tests::HoldsBeforeHangGuard([this, &done] {
            Update();
            return done();
        });
    }

    // Strips with no material, at rest: the audit takes one recipe an update, so it does not reach the tested one.
    void AddStripsAtRest()
    {
        Components::SplineExtrude plain{};
        plain.ConformMode = Components::SplinePlacementConform::None;
        for (uint32 i = 0; i < kStripsAtRest; ++i)
            CreateRecipe(plain);
    }

    // Updates until no recipe is observed.
    testing::AssertionResult ComesToRest()
    {
        return UpdatesUntil([this, before = m_Controllers->WakeCounts().Observed]() mutable
                            { return std::exchange(before, m_Controllers->WakeCounts().Observed) ==
                                     m_Controllers->WakeCounts().Observed; });
    }

    // Lets the held load of `material` end, with no update of the recipes. It waits for the future that the recipe asks:
    // the manager holds the asset a moment before that future is ready.
    testing::AssertionResult Lands(const GUID& material)
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        AssetFuture load = assets.LoadAssetAsync(material);
        m_Gate.Release();
        return Tests::HoldsBeforeHangGuard([&assets, &load] {
            assets.Update();
            return load.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        });
    }

    // Saves `contents` as the asset file `fileName`, as an editor does while the engine runs.
    void SaveFile(const char* fileName, const char* contents)
    {
        const std::filesystem::path path = m_Root / "Assets" / fileName;
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        auto write = assets.ExpectWrite(path);
        std::ofstream(path, std::ios::binary | std::ios::trunc) << contents;
        write.Report(path);
    }

    // The materials of the meshes under `recipe` whose mesh name contains `part`.
    std::set<GUID> MaterialsUnder(ECS::EntityHandle recipe, std::string_view part = {})
    {
        std::set<GUID> materials;
        const Rendering::MeshGPURegistry& registry = m_Services->GetMeshGPURegistry();
        m_World->Query<ECS::Read<Components::MeshRenderer>, ECS::Read<Components::Parent>>().Each(
            [&](ECS::EntityHandle, const Components::MeshRenderer& renderer, const Components::Parent& link)
            {
                if (link.Entity != recipe)
                    return;
                const auto* entry = registry.Find(Rendering::MeshGPUHandle(renderer.meshGpuHandleId));
                if (part.empty() ||
                    (entry && entry->cpuMesh && entry->cpuMesh->Name.find(part) != std::string::npos))
                    materials.insert(renderer.materialAssetGuid.ToGuid());
            });
        return materials;
    }

    bool IsRegistered(const GUID& material) { return m_Services->Materials().Registry().Find(material) != nullptr; }

    // Rises when the values of a registered material change.
    uint32 ContentRevisionOf(const GUID& material)
    {
        const Engine::Renderer::Material* registered = m_Services->Materials().Registry().Find(material);
        return registered ? registered->GetContentRevision() : 0u;
    }

    // Builds `recipe` while its material `authored` loads, lets the load fail, and expects `fallback` on each piece.
    void ExpectFallbackAfterAFailedLoad(ECS::EntityHandle recipe, const GUID& authored, const GUID& fallback)
    {
        ASSERT_TRUE(IsBuiltWhileTheMaterialLoads(recipe));
        EXPECT_EQ(MaterialsUnder(recipe), std::set<GUID>{authored}) << "a piece shows another material during the load";
        m_Gate.Release();
        EXPECT_TRUE(UpdatesUntil([&] { return MaterialsUnder(recipe) != std::set<GUID>{authored}; }))
            << "the pieces stay bound to a material that never draws";
        EXPECT_EQ(MaterialsUnder(recipe), std::set<GUID>{fallback});
    }

    std::optional<ECS::World> m_World;
    std::optional<SplineRecipes::RecipeControllers> m_Controllers;
    bool m_OwnsSplines = false;
    bool m_OwnsNetwork = false;
    bool m_OwnsTerrain = false;
};

GUID BuiltInMaterial(const char* name)
{
    return GUID::Derive(GUID::Null(), std::string("engine/material/") + name);
}

TEST_F(RecipeMaterialLoadTest, ARoadIsBuiltAndBoundWhileItsMaterialLoads)
{
    const GUID material = RegisterHeldMaterial(/*fails=*/false);
    Components::SplineExtrude recipe{};
    recipe.ConformMode = Components::SplinePlacementConform::None;
    recipe.Material = Reference(material);
    const ECS::EntityHandle road = CreateRecipe(recipe);

    ASSERT_TRUE(IsBuiltWhileTheMaterialLoads(road));
    EXPECT_EQ(MaterialsUnder(road), std::set<GUID>{material});
    EXPECT_FALSE(IsRegistered(material)) << "the material is registered before it loaded";

    m_Gate.Release();
    EXPECT_TRUE(UpdatesUntil([&] { return IsRegistered(material); })) << "the material landed and nothing registered it";
    EXPECT_EQ(MaterialsUnder(road), std::set<GUID>{material});
}

// No update observes a road at rest while its material loads, and the first update after the load shows it.
TEST_F(RecipeMaterialLoadTest, AMaterialThatLandsUnderARoadAtRestIsRegisteredInTheNextUpdate)
{
    AddStripsAtRest();
    const GUID material = RegisterHeldMaterial(/*fails=*/false);
    Components::SplineExtrude recipe{};
    recipe.ConformMode = Components::SplinePlacementConform::None;
    recipe.Material = Reference(material);
    const ECS::EntityHandle road = CreateRecipe(recipe);
    ASSERT_TRUE(IsBuiltWhileTheMaterialLoads(road));
    ASSERT_TRUE(ComesToRest());
    const uint64 observed = m_Controllers->WakeCounts().Observed;
    for (uint32 i = 0; i < 10; ++i)
        Update();
    EXPECT_EQ(m_Controllers->WakeCounts().Observed, observed) << "a recipe is observed because its material loads";

    ASSERT_TRUE(Lands(material));
    ASSERT_FALSE(IsRegistered(material));
    Update();
    EXPECT_TRUE(IsRegistered(material)) << "the road shows nothing until something else wakes it";
}

// A material that leaves memory under a road at rest, released as RenderServices' drain releases it, is registered
// again by the road's updates. No MeshRenderer pass (SceneResolveService::EvictMaterials) asks for it here.
TEST_F(RecipeMaterialLoadTest, AMaterialThatLeavesMemoryUnderARoadAtRestIsRegisteredAgain)
{
    const GUID material = RegisterHeldMaterial(/*fails=*/false);
    m_Gate.Release();
    Components::SplineExtrude recipe{};
    recipe.ConformMode = Components::SplinePlacementConform::None;
    recipe.Material = Reference(material);
    const ECS::EntityHandle road = CreateRecipe(recipe);
    ASSERT_TRUE(UpdatesUntil([&] { return IsRegistered(material) && StateOf(road) == BuildState::Built; }));
    ASSERT_TRUE(ComesToRest());

    EngineCore::GetInstance().GetAssetManager().UnloadAsset(material);
    m_Services->Materials().Registry().Unregister(material);
    ASSERT_FALSE(IsRegistered(material));
    EXPECT_TRUE(UpdatesUntil([&] { return IsRegistered(material); })) << "the material left and nothing loads it again";
    EXPECT_EQ(MaterialsUnder(road), std::set<GUID>{material});
}

// A material file that did not load is repaired: the road at rest takes it.
TEST_F(RecipeMaterialLoadTest, ARoadTakesItsMaterialWhenTheBrokenFileIsRepaired)
{
    EngineCore::GetInstance().GetAssetManager().SetHotReloadEnabled(true); // as the editor runs
    AddStripsAtRest();
    const GUID material = RegisterFile("repaired.material", "not a material");
    Components::SplineExtrude recipe{};
    recipe.ConformMode = Components::SplinePlacementConform::None;
    recipe.Material = Reference(material);
    const ECS::EntityHandle road = CreateRecipe(recipe);
    const std::set<GUID> builtIn{BuiltInMaterial("spline-extrude-default")};
    ASSERT_TRUE(UpdatesUntil([&] { return MaterialsUnder(road) == builtIn; }));
    ASSERT_TRUE(ComesToRest());

    SaveFile("repaired.material", Testing::kHeldMinimalMaterial);
    EXPECT_TRUE(UpdatesUntil([&] { return IsRegistered(material); })) << "the repaired material did not load";
    EXPECT_EQ(MaterialsUnder(road), std::set<GUID>{material});
}

// A fence names a model whose file is missing, by an older GUID of the model. The file comes: the fence at rest builds.
TEST_F(RecipeMaterialLoadTest, AFenceIsBuiltWhenTheFileOfItsMissingModelComes)
{
    EngineCore::GetInstance().GetAssetManager().SetHotReloadEnabled(true); // as the editor runs
    AddStripsAtRest();
    const GUID older = GUID::Generate();
    ASSERT_TRUE(Registry().AddRedirect(
        older, AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, "panel.gltf")));
    Components::SplineFence recipe{};
    recipe.Parts[0].Mesh.Set(older);
    recipe.ConformMode = Components::SplinePlacementConform::None;
    const ECS::EntityHandle fence = CreateRecipe(recipe);
    ASSERT_TRUE(ComesToRest());
    ASSERT_TRUE(MaterialsUnder(fence).empty()) << "the fence has a piece of a model without a file";

    SaveFile("panel.gltf", Testing::kHeldTriangleGltf);
    EXPECT_TRUE(UpdatesUntil([&] { return !MaterialsUnder(fence).empty(); })) << "the fence stays empty";
}

TEST_F(RecipeMaterialLoadTest, ARoadWhoseMaterialCannotLoadDrawsWithTheBuiltInOne)
{
    const GUID material = RegisterHeldMaterial(/*fails=*/true);
    Components::SplineExtrude recipe{};
    recipe.ConformMode = Components::SplinePlacementConform::None;
    recipe.Material = Reference(material);
    ExpectFallbackAfterAFailedLoad(CreateRecipe(recipe), material, BuiltInMaterial("spline-extrude-default"));
    EXPECT_TRUE(IsRegistered(BuiltInMaterial("spline-extrude-default")));
}

TEST_F(RecipeMaterialLoadTest, AWallWhoseMaterialCannotLoadDrawsWithTheBuiltInOne)
{
    const GUID material = RegisterHeldMaterial(/*fails=*/true);
    Components::SplineWall recipe{};
    recipe.ConformMode = Components::SplinePlacementConform::None;
    recipe.Material = Reference(material);
    ExpectFallbackAfterAFailedLoad(CreateRecipe(recipe), material, BuiltInMaterial("spline-wall-default"));
}

TEST_F(RecipeMaterialLoadTest, AFenceWhoseOverrideCannotLoadFollowsItsModels)
{
    const GUID material = RegisterHeldMaterial(/*fails=*/true);
    const GUID model = RegisterCubeModel();
    Components::SplineFence recipe{};
    recipe.Parts[0].Kind = Components::SplineFencePartKind::Post;
    recipe.Parts[0].Mesh.Set(model);
    recipe.Parts[1].Kind = Components::SplineFencePartKind::Span;
    recipe.Parts[1].Mesh.Set(model);
    recipe.ConformMode = Components::SplinePlacementConform::None;
    recipe.OverrideMaterial = Reference(material);
    ExpectFallbackAfterAFailedLoad(CreateRecipe(recipe), material, GUID::Null());
}

TEST_F(RecipeMaterialLoadTest, APlacementWhoseOverrideCannotLoadFollowsItsModels)
{
    const GUID material = RegisterHeldMaterial(/*fails=*/true);
    Components::SplinePlacement recipe{};
    recipe.StraightPool[0].Set(RegisterCubeModel());
    recipe.ConformMode = Components::SplinePlacementConform::None;
    recipe.OverrideMaterial = Reference(material);
    ExpectFallbackAfterAFailedLoad(CreateRecipe(recipe), material, GUID::Null());
}

// The seam band draws a copy of the paving's material, which exists only after the material landed.
TEST_F(RecipeMaterialLoadTest, APavingsBandTakesTheCrossfadeWhenItsMaterialLands)
{
    const GUID material = RegisterHeldMaterial(/*fails=*/false);
    const ECS::EntityHandle paving = CreatePavedJunction(Reference(material));

    ASSERT_TRUE(IsBuiltWhileTheMaterialLoads(paving));
    EXPECT_EQ(MaterialsUnder(paving, "_Lid"), std::set<GUID>{material});
    EXPECT_EQ(MaterialsUnder(paving, "_Band"), std::set<GUID>{material});

    m_Gate.Release();
    const GUID crossfade = GUID::Derive(material, "spline-paving/seam-crossfade");
    EXPECT_TRUE(UpdatesUntil([&] { return MaterialsUnder(paving, "_Band") == std::set<GUID>{crossfade}; }))
        << "the band kept the material without the crossfade";
    EXPECT_TRUE(IsRegistered(crossfade));
    EXPECT_EQ(MaterialsUnder(paving, "_Lid"), std::set<GUID>{material});
}

// The band draws a copy of the paving's material, so an import of the material reaches it through the paving.
TEST_F(RecipeMaterialLoadTest, APavingsBandTakesANewImportOfItsMaterial)
{
    EngineCore::GetInstance().GetAssetManager().SetHotReloadEnabled(true); // as the editor runs
    const GUID material = RegisterFile("paving.material", Testing::kHeldMinimalMaterial);
    // Another owner registered it, as a model that uses it does.
    Engine::Renderer::RegisterOneStandaloneMaterial(*m_Services, material);
    const ECS::EntityHandle paving = CreatePavedJunction(Reference(material));
    const GUID crossfade = GUID::Derive(material, "spline-paving/seam-crossfade");
    ASSERT_TRUE(UpdatesUntil([&] { return MaterialsUnder(paving, "_Band") == std::set<GUID>{crossfade}; }));
    ASSERT_TRUE(ComesToRest());
    const uint32 materialBefore = ContentRevisionOf(material);
    const uint32 bandBefore = ContentRevisionOf(crossfade);

    SaveFile("paving.material", kRoughMaterial);
    ASSERT_TRUE(UpdatesUntil([&] { return ContentRevisionOf(material) != materialBefore; }))
        << "the import did not arrive";
    EXPECT_TRUE(UpdatesUntil([&] { return ContentRevisionOf(crossfade) != bandBefore; }))
        << "the band shows the old material";
}

TEST_F(RecipeMaterialLoadTest, APavingWhoseMaterialCannotLoadDrawsWithTheBuiltInOne)
{
    const GUID material = RegisterHeldMaterial(/*fails=*/true);
    const ECS::EntityHandle paving = CreatePavedJunction(Reference(material));

    ASSERT_TRUE(IsBuiltWhileTheMaterialLoads(paving));
    m_Gate.Release();
    const GUID builtIn = BuiltInMaterial("spline-paving-default");
    EXPECT_TRUE(UpdatesUntil([&] { return MaterialsUnder(paving, "_Lid") == std::set<GUID>{builtIn}; }))
        << "the lid stays bound to a material that never draws";
    EXPECT_EQ(MaterialsUnder(paving, "_Band"),
              std::set<GUID>{GUID::Derive(builtIn, "spline-paving/seam-crossfade")});
}

} // namespace
} // namespace GameEngine
