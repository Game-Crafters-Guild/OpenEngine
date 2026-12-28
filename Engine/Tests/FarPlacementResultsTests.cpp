// The placement result of a world with no editor (designs/rendering/far-representation.md, 3i and 9a): each marked
// root of a model whose Impostor switch is on gets its combination, the identity of its far form and its admission
// by the bound, and the results form again only when a change reaches a placement. Device-gated: the parts bind
// registered GPU meshes.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementSystem.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneBuildPump.h"
#include "Rendering/Core/Device.h"

#include "SharedHeadlessDevice.h"
#include "TestTempDir.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <string>

namespace
{

using namespace GameEngine;
using Engine::Renderer::FarCombinationRank;
using Engine::Renderer::FarPlacementResult;
using Engine::Renderer::FarPlacementResults;
using Engine::Renderer::FarPlacementState;
namespace fs = std::filesystem;

constexpr uint32 kBark = 0;
constexpr uint32 kLeaves = 1;

GUID Material(const std::string& name)
{
    return GUID::Derive(GUID{}, "far-placement-results-test/" + name);
}

Mesh Triangle(const char* name)
{
    Mesh mesh;
    mesh.Name = name;
    mesh.Vertices.resize(3);
    mesh.Vertices[1].Position[0] = 1.0f;
    mesh.Vertices[2].Position[1] = 1.0f;
    mesh.Indices = {0u, 1u, 2u};
    return mesh;
}

bool EveryModel(const GUID&)
{
    return true;
}

// A tree of two submeshes, Bark and Leaves, in a project of its own; its Impostor switch starts On.
class FarPlacementResultsTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        m_Workspace = TestUtils::MakeUniqueTempDirectory("ge-far-placement-results");
        fs::create_directories(m_Workspace / "Assets");
        m_PreviousDirectory = fs::current_path();
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = m_Workspace.string();
        config.EnableEditor = false;
        ASSERT_TRUE(engine.Initialize(config));
        m_Services = std::make_unique<Engine::Renderer::RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));

        AssetManager& assets = engine.GetAssetManager();
        m_ModelPath = m_Workspace / "Assets" / "tree.obj";
        std::ofstream(m_ModelPath) << "o tree\n";
        m_ModelGuid = assets.ResolveAssetGuid(m_ModelPath);
        ASSERT_FALSE(m_ModelGuid.IsNull());
        m_Model = MakeShared<ModelAsset>(m_ModelGuid, m_ModelPath.string());
        Vector<Mesh> meshes;
        meshes.push_back(Triangle("Bark"));
        meshes.push_back(Triangle("Leaves"));
        m_Model->SetMeshesForTest(std::move(meshes));
        assets.RegisterLoadedAsset(m_ModelGuid, m_Model);
        SetImpostor(true);
        Engine::Renderer::EnableFarPlacementLifecycleEvents(m_World);
        m_Results = std::make_unique<FarPlacementResults>(m_Services->GetMeshGPURegistry(), assets);
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Build.Reset();
        m_Results.reset();
        m_Device->WaitForIdle();
        if (m_Services)
            m_Services->Shutdown();
        m_Services.reset();
        m_Device->Shutdown();
        m_Device.reset();
        EngineCore::GetInstance().Shutdown();
        if (!m_PreviousDirectory.empty())
            fs::current_path(m_PreviousDirectory);
        std::error_code error;
        fs::remove_all(m_Workspace, error);
    }

    void SetImpostor(bool on)
    {
        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        LodAssetSettings settings = LodAssetSettings::Load(registry, m_ModelPath);
        settings.Impostor = on;
        ASSERT_TRUE(settings.Save(registry, m_ModelPath));
    }

    // One frame: the commands land, the lifecycle window turns, and the results update.
    void Frame()
    {
        m_World.ProcessCommands();
        m_World.SwapLifecycleEvents();
        m_Results->Update(m_World);
    }

    // Destroys the world and makes a new one at the same address, with the same reset generation: only the id of the
    // world tells the two apart.
    void ReplaceWorldInPlace()
    {
        std::destroy_at(&m_World);
        std::construct_at(&m_World);
        Engine::Renderer::EnableFarPlacementLifecycleEvents(m_World);
    }

    // Places the tree through the model placement path, which marks its root, with the bark and leaves given.
    ECS::EntityHandle PlaceTree(const GUID& bark, const GUID& leaves)
    {
        const auto placed =
            Engine::Renderer::ModelEntityFactory::CreateFromModel(*m_Services, m_World, *m_Model, m_ModelGuid, "Tree");
        EXPECT_TRUE(placed.rootEntity.IsValid());
        for (ECS::EntityHandle part : placed.submeshEntities)
            Renderer(part).materialAssetGuid.Set(SubmeshOf(part) == kBark ? bark : leaves);
        m_World.ProcessCommands();
        return placed.rootEntity;
    }

    ECS::EntityHandle PartOf(ECS::EntityHandle root, uint32 submesh)
    {
        for (const Engine::Renderer::FarPlacementParts& placement :
             Engine::Renderer::GatherFarPlacements(m_World, EveryModel).Placements)
            if (placement.Root == root)
                for (ECS::EntityHandle part : placement.Parts)
                    if (SubmeshOf(part) == submesh)
                        return part;
        ADD_FAILURE() << "no part draws submesh " << submesh;
        return {};
    }

    uint32 SubmeshOf(ECS::EntityHandle part)
    {
        const uint64 handle = m_World.GetComponent<Components::MeshRenderer>(part)->meshGpuHandleId;
        return handle == static_cast<uint64>(m_Services->GetMeshGPURegistry().FindHandle({m_ModelGuid, kBark})) ? kBark
                                                                                                                 : kLeaves;
    }

    Components::MeshRenderer& Renderer(ECS::EntityHandle part)
    {
        return *m_World.GetComponentForWrite<Components::MeshRenderer>(part);
    }

    // Opens a scene build that stays active until EndSceneBuild: it waits on one renderer of a model that no source
    // resolves, and the test never steps it.
    void BeginSceneBuild()
    {
        Components::MeshRenderer waiting;
        waiting.modelAssetGuid.Set(GUID::Derive(GUID{}, "far-placement-results-test/unresolvable-model"));
        m_World.Create<Components::MeshRenderer>(waiting);
        m_Build.Begin(m_World, *m_Services);
        ASSERT_TRUE(Engine::Renderer::IsSceneBuildPumpActive());
    }

    void EndSceneBuild()
    {
        m_Build.Reset();
        ASSERT_FALSE(Engine::Renderer::IsSceneBuildPumpActive());
    }

    // Every part of every placement, with its bound renderer, in the order of the roots.
    Vector<std::pair<ECS::EntityHandle, Components::MeshRenderer>> BoundParts()
    {
        Vector<std::pair<ECS::EntityHandle, Components::MeshRenderer>> bound;
        for (const Engine::Renderer::FarPlacementParts& placement :
             Engine::Renderer::GatherFarPlacements(m_World, EveryModel).Placements)
            for (ECS::EntityHandle part : placement.Parts)
                bound.emplace_back(part, *m_World.GetComponent<Components::MeshRenderer>(part));
        return bound;
    }

    // Adds each part's renderer again with no mesh handle, as a scene instantiate leaves it.
    void Unbind(const Vector<std::pair<ECS::EntityHandle, Components::MeshRenderer>>& bound)
    {
        for (const auto& [part, renderer] : bound)
        {
            Components::MeshRenderer unbound = renderer;
            unbound.meshGpuHandleId = 0;
            m_World.AddComponentImmediate(part, unbound);
        }
    }

    // Binds the parts in `slices` slices, one slice a frame, as the scene resolve does.
    void BindInSlices(const Vector<std::pair<ECS::EntityHandle, Components::MeshRenderer>>& bound, uint32 slices)
    {
        const std::size_t perSlice = bound.size() / slices;
        for (uint32 slice = 0; slice < slices; ++slice)
        {
            for (std::size_t index = slice * perSlice; index < (slice + 1) * perSlice; ++index)
                m_World.AddComponentImmediate(bound[index].first, bound[index].second);
            Frame();
        }
    }

    uint64 IdentityOf(const GUID& bark, const GUID& leaves) const
    {
        return ComputeFarIdentityHash(m_ModelGuid, FarCombination{{bark, leaves}});
    }

    std::unique_ptr<Rendering::IDevice> m_Device;
    std::unique_ptr<Engine::Renderer::RenderServices> m_Services;
    fs::path m_Workspace;
    fs::path m_PreviousDirectory;
    fs::path m_ModelPath;
    GUID m_ModelGuid;
    SharedPtr<ModelAsset> m_Model;
    ECS::World m_World;
    std::unique_ptr<FarPlacementResults> m_Results;
    Engine::Renderer::SceneBuildPump m_Build;
};

using FarPlacementResultsDeathTest = FarPlacementResultsTest;

} // namespace

TEST_F(FarPlacementResultsTest, APlacementWhosePartsResolveGetsAFormedResult)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();

    const FarPlacementResult* result = m_Results->Find(root);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->Model, m_ModelGuid);
    ASSERT_EQ(result->Placement.State, FarPlacementState::Formed);
    EXPECT_EQ(result->Placement.Combination, (FarCombination{{Material("bark"), Material("leaves")}}));
    EXPECT_EQ(result->Identity, IdentityOf(Material("bark"), Material("leaves")));
    EXPECT_TRUE(result->Admitted);
}

// The draw of the far form binds the placement's parts, so a formed result holds the counted parts of its root.
TEST_F(FarPlacementResultsTest, AFormedResultHoldsTheCountedPartsOfItsPlacement)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();

    const FarPlacementResult* result = m_Results->Find(root);
    ASSERT_NE(result, nullptr);
    ASSERT_EQ(result->Placement.State, FarPlacementState::Formed);
    Vector<ECS::EntityHandle> parts = result->Parts;
    std::sort(parts.begin(), parts.end());
    Vector<ECS::EntityHandle> expected = {PartOf(root, kBark), PartOf(root, kLeaves)};
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(parts, expected);
}

TEST_F(FarPlacementResultsTest, APartThatTakesAnotherMaterialChangesTheIdentity)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    ASSERT_NE(m_Results->Find(root), nullptr);

    Renderer(PartOf(root, kLeaves)).materialAssetGuid.Set(Material("sparse"));
    Frame();

    const FarPlacementResult* result = m_Results->Find(root);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->Identity, IdentityOf(Material("bark"), Material("sparse")));
}

// Nine placements with nine combinations and no build ranks: the bound ranks by identity, admits eight and says
// that the rank is provisional.
TEST_F(FarPlacementResultsTest, ANinthCombinationIsNotAdmittedAndTheFirstEightAre)
{
    Vector<FarCombinationRank> ranks;
    for (uint32 index = 0; index <= Engine::Renderer::kMaxFarFormsPerModel; ++index)
    {
        const GUID bark = Material("bark-" + std::to_string(index));
        PlaceTree(bark, Material("leaves"));
        ranks.push_back({IdentityOf(bark, Material("leaves")), 0u});
    }
    Frame();

    const Vector<uint64> firstEight = Engine::Renderer::AdmitFarCombinations(ranks);
    uint32 refused = 0;
    for (const auto& [root, result] : m_Results->All())
    {
        ASSERT_EQ(result.Placement.State, FarPlacementState::Formed);
        const bool ranked = std::find(firstEight.begin(), firstEight.end(), result.Identity) != firstEight.end();
        EXPECT_EQ(result.Admitted, ranked);
        EXPECT_TRUE(result.RankProvisional);
        refused += result.Admitted ? 0u : 1u;
    }
    EXPECT_EQ(m_Results->All().size(), Engine::Renderer::kMaxFarFormsPerModel + 1);
    EXPECT_EQ(refused, 1u);
    EXPECT_TRUE(m_Results->AnyModelOverTheBound());
}

// The host's build ranks give the most placements to the combination that ranks last by identity: the bound admits
// it, and the rank is final. With the ranks dropped, the bound ranks by identity again, provisionally.
TEST_F(FarPlacementResultsTest, TheBuildRanksAdmitTheCombinationThatRanksLastByIdentity)
{
    Vector<FarCombinationRank> unranked;
    for (uint32 index = 0; index <= Engine::Renderer::kMaxFarFormsPerModel; ++index)
    {
        const GUID bark = Material("bark-" + std::to_string(index));
        PlaceTree(bark, Material("leaves"));
        unranked.push_back({IdentityOf(bark, Material("leaves")), 0u});
    }
    Frame();
    const Vector<uint64> byIdentity = Engine::Renderer::AdmitFarCombinations(unranked);
    uint64 lastIdentity = 0;
    for (const FarCombinationRank& rank : unranked)
        if (std::find(byIdentity.begin(), byIdentity.end(), rank.Identity) == byIdentity.end())
            lastIdentity = rank.Identity;
    ASSERT_NE(lastIdentity, 0u);

    m_Results->SetBuildRanks(Vector<FarCombinationRank>{FarCombinationRank{lastIdentity, 5u}});
    Frame();
    uint32 refused = 0;
    for (const auto& [root, result] : m_Results->All())
    {
        if (result.Identity == lastIdentity)
            EXPECT_TRUE(result.Admitted) << "the ranks admit the combination that the build places most";
        EXPECT_FALSE(result.RankProvisional);
        refused += result.Admitted ? 0u : 1u;
    }
    EXPECT_EQ(refused, 1u);

    m_Results->ClearBuildRanks();
    Frame();
    for (const auto& [root, result] : m_Results->All())
    {
        const bool ranked = std::find(byIdentity.begin(), byIdentity.end(), result.Identity) != byIdentity.end();
        EXPECT_EQ(result.Admitted, ranked);
        EXPECT_TRUE(result.RankProvisional);
    }
}

TEST_F(FarPlacementResultsTest, ARootThatLosesTheFarMarkLosesItsResult)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    ASSERT_NE(m_Results->Find(root), nullptr);

    m_World.RemoveComponent<Components::FarRepresentation>(root);
    Frame();

    EXPECT_EQ(m_Results->Find(root), nullptr);
}

TEST_F(FarPlacementResultsTest, AMarkedRootOfAModelWhoseImpostorSwitchIsOffGetsNoResult)
{
    SetImpostor(false);
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();

    EXPECT_EQ(m_Results->Find(root), nullptr);
    EXPECT_EQ(m_Results->PlacementsOf(m_ModelGuid), nullptr);
}

// A game creates and destroys entities elsewhere in the world: an entity with no mesh, a part of another model at
// no root, and a child of the first. None reaches a placement, so the results form nothing again; a new part of the
// placement does.
TEST_F(FarPlacementResultsTest, AnEntityCreatedElsewhereFormsNoPlacementAgain)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    ASSERT_NE(m_Results->Find(root), nullptr);
    Frame();
    const uint64 settled = m_Results->GetVersion();

    ECS::Entity bare = m_World.Create();
    bare.Set(Components::Transform{});
    Components::MeshRenderer other;
    other.modelAssetGuid.Set(GUID::Derive(GUID{}, "far-placement-results-test/other-model"));
    ECS::Entity loose = m_World.Create();
    loose.Set(Components::Transform{});
    loose.Set(other);
    ECS::Entity child = m_World.Create();
    child.Set(Components::Transform{});
    child.Set(Components::Parent{bare.GetHandle()});
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "created";
    m_World.DestroyEntity(loose.GetHandle());
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "destroyed";

    Components::MeshRenderer leaves = *m_World.GetComponent<Components::MeshRenderer>(PartOf(root, kLeaves));
    ECS::Entity part = m_World.Create();
    part.Set(Components::Transform{});
    part.Set(Components::Parent{root});
    part.Set(leaves);
    Frame();
    EXPECT_GT(m_Results->GetVersion(), settled) << "a new part of the placement forms it again";
}

// The world's schedule keeps one results object for the world it runs, and shares it through the world singleton.
TEST_F(FarPlacementResultsTest, TheSystemSharesTheResultsOfTheWorldItUpdates)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    m_World.ProcessCommands();
    m_World.SwapLifecycleEvents();
    {
        Engine::Renderer::FarPlacementSystem system(m_Services.get());
        system.Update(m_World, 0.0f);

        const Engine::Renderer::FarPlacementResultsState* state =
            m_World.GetSingleton<Engine::Renderer::FarPlacementResultsState>();
        ASSERT_NE(state, nullptr);
        ASSERT_NE(state->Results, nullptr);
        EXPECT_NE(state->Results->Find(root), nullptr);
    }
    const Engine::Renderer::FarPlacementResultsState* released =
        m_World.GetSingleton<Engine::Renderer::FarPlacementResultsState>();
    ASSERT_NE(released, nullptr);
    EXPECT_EQ(released->Results, nullptr) << "a system that goes leaves no results behind";
}

// A scene load and a Play restore clear the world, which removes its singletons: the system's next update shares the
// same results again.
TEST_F(FarPlacementResultsTest, TheSystemSharesItsResultsAgainAfterTheWorldIsCleared)
{
    using Engine::Renderer::FarPlacementResultsState;
    Engine::Renderer::FarPlacementSystem system(m_Services.get());
    system.Update(m_World, 0.0f);
    const FarPlacementResultsState* shared = m_World.GetSingleton<FarPlacementResultsState>();
    ASSERT_NE(shared, nullptr);
    FarPlacementResults* results = shared->Results;
    ASSERT_NE(results, nullptr);

    m_World.Clear();
    ASSERT_EQ(m_World.GetSingleton<FarPlacementResultsState>(), nullptr) << "the clear removes the singleton";
    system.Update(m_World, 0.0f);

    const FarPlacementResultsState* again = m_World.GetSingleton<FarPlacementResultsState>();
    ASSERT_NE(again, nullptr);
    EXPECT_EQ(again->Results, results);
}

// Destroying FarPlacementSystem after its RenderServices ends skips ForgetWorld and still clears
// the live world's shared results singleton.
TEST_F(FarPlacementResultsTest, TheSystemDestroysCleanlyAfterRenderServicesEnds)
{
    using Engine::Renderer::FarPlacementResultsState;
    using Engine::Renderer::RenderServices;
    struct alignas(RenderServices) PoisonedRenderServicesStorage
    {
        std::byte Bytes[sizeof(RenderServices)];
    };
    auto storage = std::make_unique<PoisonedRenderServicesStorage>();
    auto* services = new (storage->Bytes) RenderServices();
    if (!services->Initialize(m_Device.get()))
    {
        services->~RenderServices();
        FAIL() << "RenderServices::Initialize failed";
    }

    auto system = std::make_unique<Engine::Renderer::FarPlacementSystem>(services);
    system->Update(m_World, 0.0f);
    const FarPlacementResultsState* shared = m_World.GetSingleton<FarPlacementResultsState>();
    ASSERT_NE(shared, nullptr);
    ASSERT_NE(shared->Results, nullptr);

    m_Device->WaitForIdle();
    services->Shutdown();
    services->~RenderServices();
    std::memset(storage->Bytes, 0xDD, sizeof(storage->Bytes));

    system.reset();
    const FarPlacementResultsState* released = m_World.GetSingleton<FarPlacementResultsState>();
    ASSERT_NE(released, nullptr);
    EXPECT_EQ(released->Results, nullptr);
}

// A results object made again for the same world gives out no version that the old object gave out, so a reader
// that keeps the last version reads the new results.
TEST_F(FarPlacementResultsTest, ANewResultsObjectGivesOutANewVersion)
{
    PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    const uint64 old = m_Results->GetVersion();
    ASSERT_GT(old, 0u);

    m_Results = std::make_unique<FarPlacementResults>(m_Services->GetMeshGPURegistry(),
                                                      EngineCore::GetInstance().GetAssetManager());
    Frame();
    EXPECT_GT(m_Results->GetVersion(), old);
}

// A changed mesh of another model forms nothing again. A changed mesh of the placement's model forms it once.
TEST_F(FarPlacementResultsTest, AChangedMeshFormsOnlyThePlacementsOfItsModel)
{
    PlaceTree(Material("bark"), Material("leaves"));
    Rendering::MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const Rendering::MeshGPUKey elsewhere{Material("wall"), 0};
    ASSERT_TRUE(meshes.RegisterSubmesh(elsewhere, Triangle("Wall")).IsValid());
    Frame();
    Frame();
    const uint64 settled = m_Results->GetVersion();

    Mesh taller = Triangle("Taller");
    taller.Vertices[0].Position[1] += 1.0f;
    meshes.RegisterSubmesh(elsewhere, taller);
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "replaced elsewhere";
    ASSERT_TRUE(meshes.UnregisterSubmesh(elsewhere));
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "unregistered elsewhere";
    meshes.RegisterSubmesh({m_ModelGuid, kBark}, taller);
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled + 1) << "a mesh of the placement";
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled + 1) << "the change is read once";
}

// With a lost log any mesh can have changed, so every placement is formed again.
TEST_F(FarPlacementResultsTest, MoreMeshChangesThanTheRegistryKeepsFormThePlacementsOnce)
{
    PlaceTree(Material("bark"), Material("leaves"));
    Rendering::MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const Rendering::MeshGPUKey elsewhere{Material("wall"), 0};
    Mesh wall = Triangle("Wall");
    ASSERT_TRUE(meshes.RegisterSubmesh(elsewhere, wall).IsValid());
    Frame();
    Frame();
    const uint64 settled = m_Results->GetVersion();

    for (uint64 change = 0; change <= Rendering::MeshGPURegistry::kRetainedChanges; ++change)
    {
        wall.Vertices[0].Position[1] += 1.0f;
        meshes.RegisterSubmesh(elsewhere, wall);
    }
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled + 1);
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled + 1) << "a lost log is read once";
}

TEST_F(FarPlacementResultsTest, AReloadThatAddsAMeshFormsThePlacementsOfTheModelAgain)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    const uint64 settled = m_Results->GetVersion();

    Vector<Mesh> meshes;
    meshes.push_back(Triangle("Bark"));
    meshes.push_back(Triangle("Leaves"));
    meshes.push_back(Triangle("Fruit"));
    m_Model->SetMeshesForTest(std::move(meshes));
    const Rendering::MeshGPUReloadReport report =
        m_Services->GetMeshGPURegistry().ReloadModelMeshes(m_ModelGuid, *m_Model);
    ASSERT_EQ(report.SubmeshesUnchanged, 2u) << "premise: only the new mesh changes the model";
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled + 1);
    const FarPlacementResult* result = m_Results->Find(root);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->Placement.Combination, (FarCombination{{Material("bark"), Material("leaves"), GUID{}}}))
        << "one material for each mesh that the model has now";
}

// With the switch off, a placement placed, turned off, turned on again, its mark turned off, and the placement
// deleted forms nothing again. A prefab instance reaches the results as the same add of a marked root and its parts.
TEST_F(FarPlacementResultsTest, AMarkOfAModelWithImpostorOffFormsNothingAgain)
{
    SetImpostor(false);
    PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    const uint64 settled = m_Results->GetVersion();

    const ECS::EntityHandle second = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "placed";
    ECS::Entity(&m_World, second).SetEnabled(false);
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "turned off";
    ECS::Entity(&m_World, second).SetEnabled(true);
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "turned on again";
    ECS::Entity(&m_World, second).SetEnabled<Components::FarRepresentation>(false);
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "its mark turned off";
    m_World.DestroyEntity(second);
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "deleted";
}

// With the switch on, a mark turned off on a placement forms it again: the root is no placement while it is off.
TEST_F(FarPlacementResultsTest, AMarkTurnedOffOnAPlacementOfAModelWithImpostorOnFormsItAgain)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_NE(m_Results->Find(root), nullptr);

    ECS::Entity(&m_World, root).SetEnabled<Components::FarRepresentation>(false);
    Frame();
    EXPECT_EQ(m_Results->Find(root), nullptr);
}

// A write of another setting moves the registry's count but changes no switch: nothing forms again.
TEST_F(FarPlacementResultsTest, AWriteOfAnotherSettingFormsNothingAgain)
{
    PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    const uint64 settled = m_Results->GetVersion();

    AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
    ASSERT_TRUE(registry.SetMetaValue(m_ModelPath, LodAssetSettings::kCountKey, "3"));
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled);
}

// The model's file re-bound to another GUID, whose switch is off: the placements of the old GUID are not followed on
// the next frame. The rebind erases one record and inserts one, so the registry's count of assets does not change.
TEST_F(FarPlacementResultsTest, AModelFileReboundToAnotherGuidIsFollowedByTheNewSwitch)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_NE(m_Results->Find(root), nullptr);

    AssetMetadata rebound{};
    rebound.Guid = GUID::Derive(m_ModelGuid, "rebound");
    rebound.Path = m_ModelPath;
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetMetadata(rebound));
    Frame();
    EXPECT_EQ(m_Results->Find(root), nullptr);
}

// A part destroyed, and a part turned off: each forms the placement again, through the MeshRenderer events.
TEST_F(FarPlacementResultsTest, APartDestroyedOrTurnedOffFormsThePlacementAgain)
{
    const ECS::EntityHandle first = PlaceTree(Material("bark"), Material("leaves"));
    const ECS::EntityHandle second = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_EQ(m_Results->Find(first)->Placement.State, FarPlacementState::Formed);
    ASSERT_EQ(m_Results->Find(second)->Placement.State, FarPlacementState::Formed);

    // The leaves have one node, so with its part gone the placement draws no leaves.
    const FarCombination barkOnly{{Material("bark"), GUID::Null()}};
    m_World.DestroyEntity(PartOf(first, kLeaves));
    Frame();
    EXPECT_EQ(m_Results->Find(first)->Placement.Combination, barkOnly) << "destroyed";

    ECS::Entity(&m_World, PartOf(second, kLeaves)).SetEnabled<Components::MeshRenderer>(false);
    Frame();
    EXPECT_EQ(m_Results->Find(second)->Placement.Combination, barkOnly) << "turned off";
}

// A scene build unbinds the parts of a forest and binds them in slices, one slice a frame, as the scene resolve does:
// it adds each part's renderer again with its mesh handle. Over the whole build, the results form each placement a
// bounded number of times, not once for each slice.
TEST_F(FarPlacementResultsTest, AForestWhosePartsBindInSlicesFormsEachPlacementABoundedNumberOfTimes)
{
    constexpr uint32 kTrees = 512;
    constexpr uint32 kSlices = 16;
    constexpr uint32 kFormsPerPlacement = 2;
    for (uint32 tree = 0; tree < kTrees; ++tree)
        PlaceTree(Material("bark"), Material("leaves"));
    const Vector<std::pair<ECS::EntityHandle, Components::MeshRenderer>> bound = BoundParts();
    ASSERT_EQ(bound.size(), std::size_t{2} * kTrees);
    Frame();
    const uint64 beforeBuild = m_Results->GetVersion();

    BeginSceneBuild();
    Unbind(bound);
    Frame();
    BindInSlices(bound, kSlices);
    EndSceneBuild();
    Frame();

    EXPECT_GT(m_Results->GetVersion(), beforeBuild) << "the build ended";
    const uint64 forms = (m_Results->GetVersion() - beforeBuild) * m_Results->All().size();
    EXPECT_LE(forms, uint64{kFormsPerPlacement} * kTrees) << "the results formed every placement for each slice";
    for (const auto& [root, result] : m_Results->All())
        ASSERT_EQ(result.Placement.State, FarPlacementState::Formed);
}

// Outside a scene build, a change that reaches a placement forms it again in the same update.
TEST_F(FarPlacementResultsTest, AChangeOutsideASceneBuildFormsThePlacementInTheSameUpdate)
{
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    const uint64 settled = m_Results->GetVersion();

    Renderer(PartOf(root, kLeaves)).materialAssetGuid.Set(Material("sparse"));
    Frame();

    EXPECT_EQ(m_Results->GetVersion(), settled + 1);
    ASSERT_NE(m_Results->Find(root), nullptr);
    EXPECT_EQ(m_Results->Find(root)->Identity, IdentityOf(Material("bark"), Material("sparse")));
}

// Inside a scene build, the slices form nothing, so no reader of the results passes over them for each slice. The
// first update after the build forms the placements once.
TEST_F(FarPlacementResultsTest, TheSlicesOfASceneBuildFormThePlacementsOnceWhenTheBuildEnds)
{
    for (uint32 tree = 0; tree < 8; ++tree)
        PlaceTree(Material("bark"), Material("leaves"));
    const Vector<std::pair<ECS::EntityHandle, Components::MeshRenderer>> bound = BoundParts();
    Frame();
    Frame();
    const uint64 settled = m_Results->GetVersion();

    BeginSceneBuild();
    Unbind(bound);
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled) << "unbound";
    BindInSlices(bound, 4);
    EXPECT_EQ(m_Results->GetVersion(), settled) << "bound in slices";

    EndSceneBuild();
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled + 1) << "the build ended";
    Frame();
    EXPECT_EQ(m_Results->GetVersion(), settled + 1) << "the frame after";
    for (const auto& [root, result] : m_Results->All())
        EXPECT_EQ(result.Placement.State, FarPlacementState::Formed);
}

// A placement destroyed inside a scene build stays in the held results until the build ends, and the world refuses
// its root. The update after the build drops it.
TEST_F(FarPlacementResultsTest, APlacementDestroyedInASceneBuildIsRefusedWhileHeldAndAbsentAfter)
{
    const ECS::EntityHandle kept = PlaceTree(Material("bark"), Material("leaves"));
    const ECS::EntityHandle destroyed = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    const ECS::EntityHandle bark = PartOf(destroyed, kBark);
    const ECS::EntityHandle leaves = PartOf(destroyed, kLeaves);

    BeginSceneBuild();
    m_World.DestroyEntity(bark);
    m_World.DestroyEntity(leaves);
    m_World.DestroyEntity(destroyed);
    Frame();
    EXPECT_NE(m_Results->Find(destroyed), nullptr) << "the held results still name the root";
    EXPECT_FALSE(m_World.IsValid(destroyed));
    EXPECT_EQ(m_World.GetComponent<Components::FarRepresentation>(destroyed), nullptr);

    EndSceneBuild();
    Frame();
    EXPECT_EQ(m_Results->Find(destroyed), nullptr);
    EXPECT_NE(m_Results->Find(kept), nullptr);
}

// A world cleared inside a scene build is a reset: the next update forms the new scene's placements at once, so the
// results name no root of the old scene, whose handles the cleared world gives out again.
TEST_F(FarPlacementResultsTest, AWorldClearedInASceneBuildHoldsNoRootOfTheOldSceneAfterTheNextUpdate)
{
    for (uint32 tree = 0; tree < 3; ++tree)
        PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_EQ(m_Results->All().size(), 3u);

    BeginSceneBuild();
    m_World.Clear();
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();

    ASSERT_EQ(m_Results->All().size(), 1u);
    EXPECT_EQ(m_Results->All()[0].first, root);
    EndSceneBuild();
}

// A world destroyed inside a scene build, and a new one at the same address, is a switch of the world: the next update
// forms the new world's placements at once, so the results name no root of the destroyed world.
TEST_F(FarPlacementResultsTest, AWorldSwitchedInASceneBuildFormsTheNewWorldAtOnce)
{
    for (uint32 tree = 0; tree < 3; ++tree)
        PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_EQ(m_Results->All().size(), 3u);

    BeginSceneBuild();
    ReplaceWorldInPlace();
    const ECS::EntityHandle root = PlaceTree(Material("bark"), Material("leaves"));
    Frame();

    ASSERT_EQ(m_Results->All().size(), 1u);
    EXPECT_EQ(m_Results->All()[0].first, root);
    EndSceneBuild();
}

// Two lifecycle windows that turn inside a scene build with no update between them are a reset: the next update forms
// at once, so a placement destroyed in those windows is gone.
TEST_F(FarPlacementResultsTest, AMissedLifecycleWindowInASceneBuildFormsAtOnce)
{
    const ECS::EntityHandle kept = PlaceTree(Material("bark"), Material("leaves"));
    const ECS::EntityHandle destroyed = PlaceTree(Material("bark"), Material("leaves"));
    Frame();
    Frame();
    const uint64 settled = m_Results->GetVersion();
    const ECS::EntityHandle bark = PartOf(destroyed, kBark);
    const ECS::EntityHandle leaves = PartOf(destroyed, kLeaves);

    BeginSceneBuild();
    m_World.DestroyEntity(bark);
    m_World.DestroyEntity(leaves);
    m_World.DestroyEntity(destroyed);
    m_World.ProcessCommands();
    m_World.SwapLifecycleEvents();
    m_World.SwapLifecycleEvents();
    m_Results->Update(m_World);

    EXPECT_EQ(m_Results->GetVersion(), settled + 1);
    EXPECT_EQ(m_Results->Find(destroyed), nullptr);
    EXPECT_NE(m_Results->Find(kept), nullptr);
    EndSceneBuild();
}

// A part written under another root, with no add or remove: the old placement forms again without it.
TEST_F(FarPlacementResultsTest, APartWrittenUnderAnotherRootFormsItsOldPlacementAgain)
{
    const ECS::EntityHandle first = PlaceTree(Material("bark"), Material("leaves"));
    const ECS::EntityHandle second = PlaceTree(Material("stone"), Material("leaves"));
    Frame();
    Frame();
    ASSERT_EQ(m_Results->Find(first)->Placement.State, FarPlacementState::Formed);
    const ECS::EntityHandle leaves = PartOf(first, kLeaves);
    auto* parent = m_World.GetComponentForWrite<Components::Parent>(leaves);
    ASSERT_NE(parent, nullptr);

    parent->Entity = second;
    Frame();
    EXPECT_EQ(m_Results->Find(first)->Placement.Combination, (FarCombination{{Material("bark"), GUID::Null()}}));
}

// A set-up that stops after it makes the device can leave no services and no saved working folder. Its tear-down must
// return, so that the failure stops one test and not the process. A child process makes that state again.
TEST_F(FarPlacementResultsDeathTest, ATearDownAfterASetUpThatStoppedAfterTheDeviceReturns)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_EXIT(
        {
            TearDown();
            m_Device = MakeHeadlessDevice();
            ASSERT_NE(m_Device, nullptr);
            m_PreviousDirectory.clear();
            TearDown();
            std::_Exit(0);
        },
        testing::ExitedWithCode(0), "");
}
