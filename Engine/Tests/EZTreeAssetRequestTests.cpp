// The tree extraction system asks for a tree's authored materials and goes on: a frame never
// waits for their load, and a later frame uses them once they are resident. Each held load
// waits at a gate the test owns until the test opens it.

#include "EngineLogCapture.h"
#include "HeldAssetImportFixture.h"

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/WindVolume.h"
#include "WindECS/Systems/SceneWindSystem.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EZTree/EZTreeOptions.h"
#include "EZTreeECS/Components/EZTreeComponent.h"
#include "EZTreeECS/EZTreePlugin.h"
#include "EZTreeECS/EZTreeService.h"
#include "EZTreeECS/Systems/EZTreeExtractionSystem.h"
#include "EZTreeECS/Systems/EZTreeWorldHooks.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialVertexAnimation.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Memory/AllocationCountScope.h"
#include "PluginAPI/EnginePlugin.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "StagedTestPaths.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <thread>

#ifndef GE_RENDERER_REPO_ROOT
#error "GE_RENDERER_REPO_ROOT must be defined by CMake (the tree package's assets)"
#endif

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using GameEngine::Testing::HeldAssetImportFixture;
using GameEngine::Testing::ImportGate;

namespace
{

constexpr float32 kDt = 1.0f / 60.0f;

// Frames after the tree settles over which its heap requests are counted.
constexpr int kSettledFrames = 16;

// The tree extraction system as the system builder names it.
class TreeExtractionSystem final : public EZTreeECS::EZTreeExtractionSystem
{
  public:
    using EZTreeExtractionSystem::EZTreeExtractionSystem;
    const char* GetName() const override { return "EZTreeExtraction"; }
};

class EZTreeAssetRequestTest : public HeldAssetImportFixture
{
  protected:
    void SetUp() override
    {
        HeldAssetImportFixture::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        // The tree package's mount, as the engine mounts a package: its Shaders/ folder holds the
        // tree's surface and wind shaders.
        const std::filesystem::path packageAssets =
            std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Packages" / "eztree" / "Assets";
        ASSERT_TRUE(Assets().RegisterSource(MakePackageMount(std::string(EZTree::kPackageAlias), packageAssets)));
        ConfigureTreeMaterialBuildContext();
        EZTreeECS::EZTreeService::Get().Initialize(&*m_Services);
        m_TreeServiceStarted = true;
    }

    void ConfigureTreeMaterialBuildContext()
    {
        // The workspace has no editor mount, so the adapter shaders come from their staged copy.
        Rendering::MaterialBuildContext context{};
        context.AdapterShaderDir = TestPaths::StagedRenderingShadersDir();
        context.IncludeDirs = {context.AdapterShaderDir};
        context.PackageShaderDirs = CollectPackageShaderDirs(Assets());
        context.CacheRoot = m_Root / "ShaderCache";
        ASSERT_FALSE(context.PackageShaderDirs.empty()) << "the tree package's Shaders/ folder is not mounted";
        m_Services->Materials().SetMaterialBuildContext(context);
    }

    void TearDown() override
    {
        // A decode still held at the gate would stop the engine's shutdown.
        m_FrameGate.Release();
        if (m_FrameWatchdog.joinable())
            m_FrameWatchdog.join();
        if (m_TreeServiceStarted)
            EZTreeECS::EZTreeService::Get().Shutdown();
        HeldAssetImportFixture::TearDown();
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    static AssetRequestState StateOf(const GUID& guid) { return Assets().GetAssetOrRequestLoad(guid).State; }

    // Makes every material asset a held material on the frame gate and registers one; returns its GUID.
    GUID RegisterHeldTreeMaterial(const char* fileName)
    {
        if (!m_MaterialOverridden)
        {
            Types().UnregisterAssetType(AssetType::Material);
            AssetTypeRegistration held = m_MaterialRegistration;
            held.factory = [this](const AssetMetadata& metadata) -> SharedPtr<Asset> {
                return std::make_shared<Testing::HeldMaterialAsset>(metadata.Guid, metadata.Path, m_FrameGate, false);
            };
            EXPECT_TRUE(Types().RegisterAssetType(held));
            m_MaterialOverridden = true;
        }
        return RegisterFile(fileName, Testing::kHeldMinimalMaterial);
    }

    // A world with one tree whose bark, leaf and trellis materials are the given ids.
    static ECS::EntityHandle CreateTree(ECS::World& world, const GUID& bark, const GUID& leaf, const GUID& trellis,
                                        uint32 seed = 0)
    {
        Components::EZTree tree{};
        tree.Options.seed = seed;
        std::copy(bark.GetData().begin(), bark.GetData().end(), tree.Options.barkMaterialGuid.begin());
        std::copy(leaf.GetData().begin(), leaf.GetData().end(), tree.Options.leafMaterialGuid.begin());
        std::copy(trellis.GetData().begin(), trellis.GetData().end(), tree.Options.trellisMaterialGuid.begin());
        ECS::Entity entity = world.Create();
        entity.Set(tree);
        entity.Set(Components::WorldTransform{});
        world.ProcessCommands();
        return entity.GetHandle();
    }

    // A tree with no authored material, in a world of its own. Its entity id differs from the first
    // entity's of another world, so its runtime materials are not the other tree's in the shared registry.
    static ECS::EntityHandle CreatePlainTree(ECS::World& world)
    {
        (void)world.Create();
        return CreateTree(world, GUID::Null(), GUID::Null(), GUID::Null());
    }

    // The tree part's runtime material, under the GUID the tree system derives for it.
    static GUID TreeMaterialGuid(uint64 worldId, ECS::EntityHandle tree, const char* part)
    {
        return GUID::Derive(GUID::Null(),
                            "engine/ez-tree/world/" + std::to_string(worldId) + "/entity/" +
                                std::to_string(tree.Bits()) + "/material/" + part);
    }

    const Material* TreeMaterial(const ECS::World& world, ECS::EntityHandle tree, const char* part) const
    {
        return m_Services->Materials().Registry().Find(TreeMaterialGuid(world.GetWorldId(), tree, part));
    }

    std::string TreeMaterialName(const ECS::World& world, ECS::EntityHandle tree, const char* part) const
    {
        const Material* material = TreeMaterial(world, tree, part);
        return material ? material->GetName() : std::string{"<none>"};
    }

    bool TreeMaterialsValid(const ECS::World& world, ECS::EntityHandle tree) const
    {
        for (const char* part : {"bark", "leaves", "trellis"})
        {
            const Material* material = TreeMaterial(world, tree, part);
            if (!material || !material->GetGraphicsPipelineId().IsValid())
                return false;
        }
        return true;
    }

    static bool AwaitsLoad(ECS::World& world, ECS::EntityHandle tree)
    {
        return world.GetComponent<Components::EZTree>(tree)->RuntimeMaterialsAwaitLoad;
    }

    // One frame of the system, then the world's command flush, as an engine frame runs them.
    static void RunFrame(TreeExtractionSystem& system, ECS::World& world)
    {
        system.Update(world, kDt);
        world.ProcessCommands();
    }

    // True when the tree's runtime fields after its first frame are its own: the material hash
    // the frame wrote belongs to the options it made the mesh from.
    static bool KeptItsFirstFrameWrites(ECS::World& world, ECS::EntityHandle tree)
    {
        const auto* component = world.GetComponent<Components::EZTree>(tree);
        return component->RuntimeOptionsHash != 0u && component->RuntimeMaterialHash == component->RuntimeOptionsHash;
    }

    // The heap requests of `frames` frames of the system on this thread.
    static uint64 HeapRequestsOver(TreeExtractionSystem& system, ECS::World& world, int frames)
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = 0; frame < frames; ++frame)
            RunFrame(system, world);
        return scope.Count();
    }

    // A frame that waits for the held load returns only after the watchdog opened the gate.
    void StartFrameWatchdog()
    {
        m_FrameWatchdog = std::thread([this] { m_FrameGate.OpenAfterHangGuard(); });
    }

    // Opens the gate and joins the held loads from this thread, which is no job worker.
    void ReleaseAndJoin(std::initializer_list<GUID> guids)
    {
        m_FrameGate.Release();
        for (const GUID& guid : guids)
            ASSERT_NE(Assets().LoadAssetAsync(guid).get(), nullptr);
    }

    ImportGate m_FrameGate;
    std::thread m_FrameWatchdog;
    bool m_TreeServiceStarted = false;
};

} // namespace

TEST_F(EZTreeAssetRequestTest, TheFrameDoesNotWaitOnAMaterialLoadThatIsNotReady)
{
    const GUID bark = RegisterHeldTreeMaterial("held_bark.material");
    const GUID leaf = RegisterHeldTreeMaterial("held_leaf.material");
    const GUID trellis = RegisterHeldTreeMaterial("held_trellis.material");
    TreeExtractionSystem treeSystem(&*m_Services);
    ECS::World world(nullptr);
    const ECS::EntityHandle tree = CreateTree(world, bark, leaf, trellis);

    StartFrameWatchdog();
    RunFrame(treeSystem, world);
    EXPECT_FALSE(m_FrameGate.IsReleased()) << "the frame waited for a held material";
    ASSERT_NE(world.GetComponent<Components::EZTree>(tree)->RuntimeBranchMeshHandleId, 0u)
        << "the frame made no tree mesh";
    // Only the frame has asked for the materials so far: their three loads reach the gate.
    EXPECT_TRUE(m_FrameGate.WaitForEntered(3)) << "the frame did not request the tree's materials";
    // While a material loads, its part has the material of a part with no authored material.
    EXPECT_EQ(TreeMaterialName(world, tree, "bark"), "Tree Generator Bark");
    EXPECT_EQ(TreeMaterialName(world, tree, "leaves"), "Tree Generator Leaves");
    EXPECT_EQ(TreeMaterialName(world, tree, "trellis"), "Tree Generator Trellis");
    ASSERT_TRUE(TreeMaterialsValid(world, tree)) << "the tree has no valid pipeline while its materials load";

    ReleaseAndJoin({bark, leaf, trellis});
    EXPECT_EQ(m_FrameGate.Entered(), 3);
    RunFrame(treeSystem, world);
    EXPECT_EQ(TreeMaterialName(world, tree, "bark"), "HeldMaterial (Tree Generator)")
        << "the frame after the load did not use the bark material";
    EXPECT_EQ(TreeMaterialName(world, tree, "leaves"), "HeldMaterial (Tree Generator)")
        << "the frame after the load did not use the leaf material";
    EXPECT_EQ(TreeMaterialName(world, tree, "trellis"), "HeldMaterial (Tree Generator)")
        << "the frame after the load did not use the trellis material";
    ASSERT_TRUE(TreeMaterialsValid(world, tree)) << "the tree has no valid pipeline with its authored materials";
}

// A tree resolved while its material loads waits without resolving again, resolves again once
// when the material is resident, and its later frames cost what a settled tree's frames cost.
TEST_F(EZTreeAssetRequestTest, AWaitingTreeResolvesAgainOnceItsMaterialIsResident)
{
    const GUID bark = RegisterHeldTreeMaterial("held_bark.material");
    TreeExtractionSystem treeSystem(&*m_Services);
    ECS::World world(nullptr);
    const ECS::EntityHandle tree = CreateTree(world, bark, GUID::Null(), GUID::Null());
    TreeExtractionSystem plainTreeSystem(&*m_Services);
    ECS::World plainWorld(nullptr);
    ASSERT_NE(CreatePlainTree(plainWorld), tree);

    StartFrameWatchdog();
    RunFrame(treeSystem, world);
    RunFrame(plainTreeSystem, plainWorld);
    ASSERT_TRUE(TreeMaterialsValid(world, tree));
    EXPECT_TRUE(AwaitsLoad(world, tree)) << "a tree resolved while its material loads does not wait for it";
    const uint64 plainRequests = HeapRequestsOver(plainTreeSystem, plainWorld, kSettledFrames);
    RecordProperty("PlainTreeHeapRequests", std::to_string(plainRequests));
    EXPECT_EQ(HeapRequestsOver(treeSystem, world, kSettledFrames), plainRequests)
        << "a tree whose material loads resolved its materials again while it loads";
    // The count above is valid only while the material loads.
    EXPECT_FALSE(m_FrameGate.IsReleased()) << "the watchdog opened the gate before the count ended";
    EXPECT_EQ(TreeMaterialName(world, tree, "bark"), "Tree Generator Bark");

    ReleaseAndJoin({bark});
    RunFrame(treeSystem, world);
    EXPECT_EQ(TreeMaterialName(world, tree, "bark"), "HeldMaterial (Tree Generator)")
        << "the tree did not resolve again when its material became resident";
    EXPECT_FALSE(AwaitsLoad(world, tree));
    EXPECT_EQ(HeapRequestsOver(treeSystem, world, kSettledFrames), plainRequests)
        << "a tree whose material is resident resolved its materials again on a later frame";
}

// A material that failed to load and an id the registry does not know: the tree resolves its
// materials once, and its later frames cost what the frames of a tree with no authored material cost.
TEST_F(EZTreeAssetRequestTest, AMaterialThatCannotLoadIsResolvedOnce)
{
    const GUID failed = RegisterFile("broken.material", "not a material");
    ASSERT_EQ(Assets().LoadAssetAsync(failed).get(), nullptr);
    const GUID unknown = GUID::Generate();
    TreeExtractionSystem treeSystem(&*m_Services);
    ECS::World world(nullptr);
    const ECS::EntityHandle tree = CreateTree(world, failed, unknown, GUID::Null());
    TreeExtractionSystem plainTreeSystem(&*m_Services);
    ECS::World plainWorld(nullptr);
    ASSERT_NE(CreatePlainTree(plainWorld), tree);

    RunFrame(treeSystem, world);
    RunFrame(plainTreeSystem, plainWorld);
    EXPECT_EQ(TreeMaterialName(world, tree, "bark"), "Tree Generator Bark");
    EXPECT_EQ(TreeMaterialName(world, tree, "leaves"), "Tree Generator Leaves");
    ASSERT_TRUE(TreeMaterialsValid(world, tree));
    EXPECT_FALSE(AwaitsLoad(world, tree));

    const uint64 plainRequests = HeapRequestsOver(plainTreeSystem, plainWorld, kSettledFrames);
    RecordProperty("PlainTreeHeapRequests", std::to_string(plainRequests));
    EXPECT_EQ(HeapRequestsOver(treeSystem, world, kSettledFrames), plainRequests)
        << "a material that cannot load made heap requests on later frames";
    EXPECT_EQ(StateOf(failed), AssetRequestState::CannotLoad);
    EXPECT_EQ(StateOf(unknown), AssetRequestState::CannotLoad);
}

// Two trees in one archetype make their meshes in the same frame. Each keeps what the frame wrote
// to it, and neither takes the other's writes; the world's next flush gives each its bounds.
TEST_F(EZTreeAssetRequestTest, TwoTreesKeepTheirOwnWritesOnTheFrameThatMakesTheirMeshes)
{
    TreeExtractionSystem treeSystem(&*m_Services);
    ECS::World world(nullptr);
    const ECS::EntityHandle first = CreateTree(world, GUID::Null(), GUID::Null(), GUID::Null(), 1u);
    const ECS::EntityHandle second = CreateTree(world, GUID::Null(), GUID::Null(), GUID::Null(), 2u);

    RunFrame(treeSystem, world);
    EXPECT_TRUE(KeptItsFirstFrameWrites(world, first)) << "the first tree lost what the frame wrote to it";
    EXPECT_TRUE(KeptItsFirstFrameWrites(world, second)) << "the second tree lost what the frame wrote to it";
    EXPECT_NE(world.GetComponent<Components::EZTree>(second)->RuntimeMaterialHash,
              world.GetComponent<Components::EZTree>(first)->RuntimeOptionsHash)
        << "the other tree in the archetype took the first tree's writes";
    EXPECT_NE(world.GetComponent<Components::LocalBounds>(first), nullptr) << "the flush gave the tree no bounds";
    EXPECT_NE(world.GetComponent<Components::LocalBounds>(second), nullptr) << "the flush gave the tree no bounds";
}

// A tree that holds a mesh renderer before its first frame keeps what the frame writes to it.
// The flush after the frame takes the mesh renderer away and gives the tree its bounds.
TEST_F(EZTreeAssetRequestTest, ATreeWithAMeshRendererKeepsItsFirstFrameWrites)
{
    TreeExtractionSystem treeSystem(&*m_Services);
    ECS::World world(nullptr);
    const ECS::EntityHandle tree = CreateTree(world, GUID::Null(), GUID::Null(), GUID::Null());
    world.AddComponentImmediate(tree, Components::MeshRenderer{});

    treeSystem.Update(world, kDt);
    EXPECT_TRUE(KeptItsFirstFrameWrites(world, tree)) << "the tree lost what the frame wrote to it";
    world.ProcessCommands();
    EXPECT_EQ(world.GetComponent<Components::MeshRenderer>(tree), nullptr)
        << "the tree keeps the mesh renderer after the flush";
    EXPECT_NE(world.GetComponent<Components::LocalBounds>(tree), nullptr) << "the flush gave the tree no bounds";
    EXPECT_TRUE(KeptItsFirstFrameWrites(world, tree)) << "the flush lost what the frame wrote to the tree";
}

// A resident material whose payload is not loaded is a material that loads: the part draws its
// runtime shape, the tree waits, and it takes the material once the payload is loaded.
TEST_F(EZTreeAssetRequestTest, AResidentMaterialThatIsNotLoadedIsWaitedFor)
{
    const GUID bark = RegisterFile("resident_bark.material", Testing::kHeldMinimalMaterial);
    const auto material = std::make_shared<MaterialAsset>(bark, m_Root / "Assets" / "resident_bark.material");
    Assets().RegisterLoadedAsset(bark, material);
    ASSERT_EQ(StateOf(bark), AssetRequestState::Resident);
    ASSERT_FALSE(material->IsLoaded());
    TreeExtractionSystem treeSystem(&*m_Services);
    ECS::World world(nullptr);
    const ECS::EntityHandle tree = CreateTree(world, bark, GUID::Null(), GUID::Null());

    RunFrame(treeSystem, world);
    EXPECT_EQ(TreeMaterialName(world, tree, "bark"), "Tree Generator Bark");
    EXPECT_TRUE(AwaitsLoad(world, tree)) << "the tree took a resident material that is not loaded as loaded";

    ASSERT_TRUE(material->Load());
    RunFrame(treeSystem, world);
    EXPECT_EQ(TreeMaterialName(world, tree, "bark"), "HeldMaterial (Tree Generator)")
        << "the tree did not take the material once its payload loaded";
    EXPECT_FALSE(AwaitsLoad(world, tree));
}

namespace
{

// Small tree geometry so shadow-flag extraction tests generate minimal meshes.
EZTree::TreeOptions MakeCompactTreeOptions(bool windEnabled, bool withTrellis)
{
    EZTree::TreeOptions options = EZTree::MakeDefaultOptions();
    options.seed = 7923u;
    options.branch.levels = 0u;
    options.branch.length[0] = 4.0f;
    options.branch.radius[0] = 0.35f;
    options.branch.sections[0] = 4u;
    options.branch.segments[0] = 6u;
    options.branch.children = {0u, 0u, 0u, 0u};
    options.leaves.count = 2u;
    options.leaves.size = 0.5f;
    options.leaves.sizeVariance = 0.0f;
    options.wind.enabled = windEnabled;
    options.trellis.enabled = withTrellis;
    options.trellis.visible = withTrellis;
    options.trellis.width = 4.0f;
    options.trellis.height = 4.0f;
    options.trellis.spacing = 2.0f;
    return options;
}

ECS::EntityHandle CreateTreeWithOptions(ECS::World& world, const EZTree::TreeOptions& options)
{
    Components::EZTree tree{};
    tree.Options = options;
    ECS::Entity entity = world.Create();
    entity.Set(tree);
    entity.Set(Components::WorldTransform{});
    world.ProcessCommands();
    return entity.GetHandle();
}

uint32 InstanceFlagsAt(const RenderServices& services, uint32 instanceIndex)
{
    const auto* scene = services.GetGPUScene();
    if (!scene || instanceIndex == Rendering::GPUScene::kInvalidInstanceIndex ||
        instanceIndex >= scene->GetInstances().size())
        return 0u;
    return scene->GetInstances()[instanceIndex].flags;
}

} // namespace

// Swaying bark and leaves deform their vertices, so their GPU scene rows carry
// kInstanceFlagShadowDynamic and leave static shadow layers. A rigid trellis keeps the flag clear.
TEST_F(EZTreeAssetRequestTest, ASwayingTreeMarksDeformingPartsShadowDynamicAndKeepsTrellisStatic)
{
    TreeExtractionSystem treeSystem(&*m_Services);
    ECS::World world(nullptr);
    Components::WindVolume volume{};
    volume.IsGlobal = true;
    volume.Speed = 8.0f;
    world.AddComponentImmediate(world.CreateEntity(), volume);
    WindECS::SceneWindSystem wind;
    wind.Update(world, 0.0f);
    const EZTree::TreeOptions options = MakeCompactTreeOptions(true, true);
    const ECS::EntityHandle tree = CreateTreeWithOptions(world, options);

    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();

    ASSERT_TRUE(TreeMaterialsValid(world, tree));
    const Material* bark = TreeMaterial(world, tree, "bark");
    const Material* leaves = TreeMaterial(world, tree, "leaves");
    const Material* trellis = TreeMaterial(world, tree, "trellis");
    ASSERT_NE(bark, nullptr);
    ASSERT_NE(leaves, nullptr);
    ASSERT_NE(trellis, nullptr);
    ASSERT_TRUE(MaterialDeformsVertices(*bark));
    ASSERT_TRUE(MaterialDeformsVertices(*leaves));
    ASSERT_FALSE(MaterialDeformsVertices(*trellis));

    const auto* component = world.GetComponent<Components::EZTree>(tree);
    ASSERT_NE(component, nullptr);
    ASSERT_NE(component->RuntimeBranchInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    ASSERT_NE(component->RuntimeLeafInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    ASSERT_NE(component->RuntimeTrellisInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);

    const uint32 branchFlags = InstanceFlagsAt(*m_Services, component->RuntimeBranchInstanceIndex);
    const uint32 leafFlags = InstanceFlagsAt(*m_Services, component->RuntimeLeafInstanceIndex);
    const uint32 trellisFlags = InstanceFlagsAt(*m_Services, component->RuntimeTrellisInstanceIndex);

    EXPECT_NE(branchFlags & Rendering::kInstanceFlagCastsShadows, 0u);
    EXPECT_NE(branchFlags & Rendering::kInstanceFlagReceivesShadows, 0u);
    EXPECT_NE(branchFlags & Rendering::kInstanceFlagShadowDynamic, 0u)
        << "a swaying bark caster in a static shadow layer goes stale";
    EXPECT_FALSE(Rendering::IsStaticShadowCaster(branchFlags));

    EXPECT_NE(leafFlags & Rendering::kInstanceFlagCastsShadows, 0u);
    EXPECT_NE(leafFlags & Rendering::kInstanceFlagReceivesShadows, 0u);
    EXPECT_NE(leafFlags & Rendering::kInstanceFlagShadowDynamic, 0u)
        << "a swaying leaf caster in a static shadow layer goes stale";
    EXPECT_FALSE(Rendering::IsStaticShadowCaster(leafFlags));

    EXPECT_NE(trellisFlags & Rendering::kInstanceFlagCastsShadows, 0u);
    EXPECT_NE(trellisFlags & Rendering::kInstanceFlagReceivesShadows, 0u);
    EXPECT_EQ(trellisFlags & Rendering::kInstanceFlagShadowDynamic, 0u)
        << "a rigid trellis belongs in the static shadow layer";
    EXPECT_TRUE(Rendering::IsStaticShadowCaster(trellisFlags));

    // Moving the tree posts Dynamic caster changes for the swaying parts and Static for the rigid trellis.
    (void)m_Services->ReadShadowCasterChanges(world.GetWorldId());
    Components::WorldTransform movedTransform{};
    movedTransform.Position = Mathematics::WorldPosition(3.0, 0.0, 0.0);
    ECS::Entity(&world, tree).Set(movedTransform);
    world.ProcessCommands();

    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();

    const ShadowCasterChangeSet changes = m_Services->ReadShadowCasterChanges(world.GetWorldId());
    uint32 dynamicSpheres = 0;
    uint32 staticSpheres = 0;
    for (const ShadowCasterChangeSphere& sphere : changes.Spheres)
    {
        if (sphere.Class == ShadowCasterClass::Dynamic)
            ++dynamicSpheres;
        else
            ++staticSpheres;
    }
    EXPECT_EQ(dynamicSpheres, 2u) << "moving swaying bark and leaves should post dynamic caster changes";
    EXPECT_EQ(staticSpheres, 1u) << "moving the rigid trellis should post one static caster change";
}

// A tree with wind off or zero wind stays a static shadow caster; when a wind volume turns its
// sway on and off at runtime, the dynamic flag and static-layer invalidation follow the snapshot.
TEST_F(EZTreeAssetRequestTest, AStillTreeStaysStaticAndFollowsRuntimeWindChanges)
{
    TreeExtractionSystem treeSystem(&*m_Services);
    ECS::World world(nullptr);

    const EZTree::TreeOptions disabledWind = MakeCompactTreeOptions(false, false);
    const ECS::EntityHandle windOffTree = CreateTreeWithOptions(world, disabledWind);

    const EZTree::TreeOptions enabledWind = MakeCompactTreeOptions(true, false);
    const ECS::EntityHandle volumeTree = CreateTreeWithOptions(world, enabledWind);

    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();
    (void)m_Services->ReadShadowCasterChanges(world.GetWorldId());

    for (const ECS::EntityHandle handle : {windOffTree, volumeTree})
    {
        ASSERT_TRUE(TreeMaterialsValid(world, handle));
        ASSERT_FALSE(MaterialDeformsVertices(*TreeMaterial(world, handle, "bark")));
        ASSERT_FALSE(MaterialDeformsVertices(*TreeMaterial(world, handle, "leaves")));
        const auto* component = world.GetComponent<Components::EZTree>(handle);
        ASSERT_NE(component, nullptr);
        const uint32 branchFlags = InstanceFlagsAt(*m_Services, component->RuntimeBranchInstanceIndex);
        const uint32 leafFlags = InstanceFlagsAt(*m_Services, component->RuntimeLeafInstanceIndex);
        EXPECT_EQ(branchFlags & Rendering::kInstanceFlagShadowDynamic, 0u);
        EXPECT_TRUE(Rendering::IsStaticShadowCaster(branchFlags));
        EXPECT_EQ(leafFlags & Rendering::kInstanceFlagShadowDynamic, 0u);
        EXPECT_TRUE(Rendering::IsStaticShadowCaster(leafFlags));
    }

    // Add a global wind volume: the first frame writes windStrength, and the next frame's snapshot flips the flag.
    ECS::Entity windEntity = world.Create();
    Components::WindVolume volume{};
    volume.IsGlobal = true;
    volume.DirectionX = 1.0f;
    volume.DirectionY = 0.0f;
    volume.DirectionZ = 0.0f;
    const auto mesh = world.GetComponent<Components::EZTree>(volumeTree)->RuntimeBranchMeshHandleId;
    WindECS::SceneWindSystem wind;
    volume.Speed = 8.0f;
    volume.GustFrequency = 1.125f;
    volume.GustScale = 20.0f;
    windEntity.Set(volume);
    windEntity.Set(Components::WorldTransform{});
    world.ProcessCommands();

    // The volume exists, but no field has been published for this world yet.
    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();
    (void)m_Services->ReadShadowCasterChanges(world.GetWorldId());
    // The caster classification observes the material on the following frame.
    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();
    EXPECT_FALSE(MaterialDeformsVertices(*TreeMaterial(world, volumeTree, "bark")));
    EXPECT_FALSE(MaterialDeformsVertices(*TreeMaterial(world, volumeTree, "leaves")));
    (void)m_Services->ReadShadowCasterChanges(world.GetWorldId());

    wind.Update(world, 0.0f);

    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();
    (void)m_Services->ReadShadowCasterChanges(world.GetWorldId());

    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();

    ASSERT_TRUE(MaterialDeformsVertices(*TreeMaterial(world, volumeTree, "bark")));
    ASSERT_TRUE(MaterialDeformsVertices(*TreeMaterial(world, volumeTree, "leaves")));
    const auto* volumeComponent = world.GetComponent<Components::EZTree>(volumeTree);
    ASSERT_NE(volumeComponent, nullptr);
    EXPECT_NE(InstanceFlagsAt(*m_Services, volumeComponent->RuntimeBranchInstanceIndex) & Rendering::kInstanceFlagShadowDynamic, 0u);
    EXPECT_NE(InstanceFlagsAt(*m_Services, volumeComponent->RuntimeLeafInstanceIndex) & Rendering::kInstanceFlagShadowDynamic, 0u);
    Mathematics::Vector4 strength{};
    ASSERT_TRUE(TreeMaterial(world, volumeTree, "bark")->GetVector(HashStringId("windStrength"), strength.v, 4));
    EXPECT_NEAR(strength.x, std::sqrt(0.5f), 1.0e-5f);
    for (const auto* part : {"bark", "leaves"})
    {
        Mathematics::Vector4 animation{};
        ASSERT_TRUE(TreeMaterial(world, volumeTree, part)->GetVector(HashStringId("windParams"), animation.v, 4));
        EXPECT_FLOAT_EQ(animation.x, enabledWind.wind.frequency);
        EXPECT_FLOAT_EQ(animation.y, enabledWind.wind.scale);
    }
    EXPECT_EQ(volumeComponent->RuntimeBranchMeshHandleId, mesh);
    const ShadowCasterChangeSet startChanges = m_Services->ReadShadowCasterChanges(world.GetWorldId());
    uint32 startStaticSpheres = 0;
    for (const ShadowCasterChangeSphere& sphere : startChanges.Spheres)
    {
        if (sphere.Class == ShadowCasterClass::Static)
            ++startStaticSpheres;
    }
    EXPECT_EQ(startStaticSpheres, 2u) << "leaving the static shadow layer must invalidate it for bark and leaves";

    // The tree with wind.enabled == false ignores wind volumes and remains static.
    const auto* windOffComponent = world.GetComponent<Components::EZTree>(windOffTree);
    ASSERT_NE(windOffComponent, nullptr);
    EXPECT_TRUE(Rendering::IsStaticShadowCaster(InstanceFlagsAt(*m_Services, windOffComponent->RuntimeBranchInstanceIndex)));
    EXPECT_TRUE(Rendering::IsStaticShadowCaster(InstanceFlagsAt(*m_Services, windOffComponent->RuntimeLeafInstanceIndex)));

    // Calm the wind volume: the snapshot returns to zero and both parts rejoin the static caster class.
    volume.Speed = 0.0f;
    windEntity.Set(volume);
    world.ProcessCommands();
    wind.Update(world, 0.0f);

    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();
    (void)m_Services->ReadShadowCasterChanges(world.GetWorldId());

    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();

    ASSERT_FALSE(MaterialDeformsVertices(*TreeMaterial(world, volumeTree, "bark")));
    ASSERT_FALSE(MaterialDeformsVertices(*TreeMaterial(world, volumeTree, "leaves")));
    EXPECT_TRUE(Rendering::IsStaticShadowCaster(InstanceFlagsAt(*m_Services, volumeComponent->RuntimeBranchInstanceIndex)));
    EXPECT_TRUE(Rendering::IsStaticShadowCaster(InstanceFlagsAt(*m_Services, volumeComponent->RuntimeLeafInstanceIndex)));
}

// An authored trellis material with an active vertex modifier marks the trellis shadow-dynamic too.
TEST_F(EZTreeAssetRequestTest, AnAuthoredDeformingTrellisMaterialMarksTheTrellisShadowDynamic)
{
    constexpr const char* kDeformingTrellisMaterial = R"({
        "schemaVersion": 3,
        "materialName": "SwayingTrellis",
        "lightingModel": "StandardPBR",
        "vertexModifier": "VertexModifiers/ez_tree_wind.glsl",
        "properties": {
            "windStrength": [0.5, 0.0, 0.0, 1.0]
        }
    })";
    const GUID trellisGuid = RegisterFile("swaying_trellis.material", kDeformingTrellisMaterial);
    ASSERT_NE(Assets().LoadAssetAsync(trellisGuid).get(), nullptr);

    TreeExtractionSystem treeSystem(&*m_Services);
    ECS::World world(nullptr);
    EZTree::TreeOptions options = MakeCompactTreeOptions(false, true);
    std::copy(trellisGuid.GetData().begin(), trellisGuid.GetData().end(), options.trellisMaterialGuid.begin());
    const ECS::EntityHandle tree = CreateTreeWithOptions(world, options);

    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);

    ASSERT_TRUE(TreeMaterialsValid(world, tree));
    const Material* trellis = TreeMaterial(world, tree, "trellis");
    ASSERT_NE(trellis, nullptr);
    ASSERT_TRUE(MaterialDeformsVertices(*trellis));

    const auto* component = world.GetComponent<Components::EZTree>(tree);
    ASSERT_NE(component, nullptr);
    ASSERT_NE(component->RuntimeTrellisInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    const uint32 trellisFlags = InstanceFlagsAt(*m_Services, component->RuntimeTrellisInstanceIndex);
    EXPECT_NE(trellisFlags & Rendering::kInstanceFlagShadowDynamic, 0u)
        << "an authored deforming trellis material must set kInstanceFlagShadowDynamic";
    EXPECT_FALSE(Rendering::IsStaticShadowCaster(trellisFlags));
}

namespace
{

ECS::EntityHandle CreateRenderLoopTree(ECS::World& world, uint32 seed)
{
    EZTree::TreeOptions options = MakeCompactTreeOptions(false, true);
    options.seed = seed;
    Components::EZTree tree{};
    tree.Options = options;
    ECS::Entity entity = world.Create();
    entity.Set(tree);
    entity.Set(Components::Transform{});
    entity.Set(Components::WorldTransform{});
    world.ProcessCommands();
    return entity.GetHandle();
}

void UnregisterActiveEZTreePlugin()
{
    auto& registry = Plugins::EnginePluginRegistry::Get();
    for (Plugins::IEnginePlugin* plugin : registry.GetPlugins())
    {
        if (plugin && plugin->GetDescriptor().Id && std::string_view(plugin->GetDescriptor().Id) == EZTree::kPluginId)
        {
            registry.UnregisterPlugin(*plugin);
            return;
        }
    }
}

} // namespace

TEST_F(EZTreeAssetRequestTest, RemovingTreeComponentReleasesGpuSceneRowsAndMeshes)
{
    EZTreeECS::RegisterEZTreeEnginePlugin();
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();

    const ECS::EntityHandle tree = CreateRenderLoopTree(*world, 786401u);
    StepFrame();
    world->ProcessCommands();

    const auto* component = world->GetComponent<Components::EZTree>(tree);
    ASSERT_NE(component, nullptr);
    ASSERT_NE(component->RuntimeBranchInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    ASSERT_NE(component->RuntimeLeafInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    ASSERT_NE(component->RuntimeTrellisInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    const Rendering::MeshGPUHandle branchMesh(component->RuntimeBranchMeshHandleId);
    const Rendering::MeshGPUHandle leafMesh(component->RuntimeLeafMeshHandleId);
    const Rendering::MeshGPUHandle trellisMesh(component->RuntimeTrellisMeshHandleId);
    ASSERT_NE(m_Services->GetMeshGPURegistry().Find(branchMesh), nullptr);
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);

    world->RemoveComponentImmediate<Components::EZTree>(tree);

    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive)
        << "removing EZTree left its GPU scene rows live";
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound)
        << "removing EZTree pinned the GPU scene scan bound";
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(branchMesh), nullptr);
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(leafMesh), nullptr);
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(trellisMesh), nullptr);
}

TEST_F(EZTreeAssetRequestTest, DestroyingTreeEntityReleasesGpuSceneRowsAndMeshes)
{
    EZTreeECS::RegisterEZTreeEnginePlugin();
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();

    const ECS::EntityHandle tree = CreateRenderLoopTree(*world, 786402u);
    StepFrame();
    world->ProcessCommands();

    const auto* component = world->GetComponent<Components::EZTree>(tree);
    ASSERT_NE(component, nullptr);
    const Rendering::MeshGPUHandle branchMesh(component->RuntimeBranchMeshHandleId);
    ASSERT_NE(m_Services->GetMeshGPURegistry().Find(branchMesh), nullptr);
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);

    world->DestroyEntityImmediate(tree);

    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive)
        << "destroying a tree entity left its GPU scene rows live";
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound)
        << "destroying a tree entity pinned the GPU scene scan bound";
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(branchMesh), nullptr);
}

TEST_F(EZTreeAssetRequestTest, ClearingWorldReleasesTreeGpuSceneRowsAndKeepsHookForNextScene)
{
    EZTreeECS::RegisterEZTreeEnginePlugin();
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();

    const ECS::EntityHandle firstTree = CreateRenderLoopTree(*world, 786403u);
    const ECS::EntityHandle secondTree = CreateRenderLoopTree(*world, 786404u);
    StepFrame();
    world->ProcessCommands();

    const Rendering::MeshGPUHandle firstBranchMesh(world->GetComponent<Components::EZTree>(firstTree)->RuntimeBranchMeshHandleId);
    const Rendering::MeshGPUHandle secondBranchMesh(world->GetComponent<Components::EZTree>(secondTree)->RuntimeBranchMeshHandleId);
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 6u);

    world->Clear();

    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive)
        << "clearing the world left tree rows live in the GPU scene";
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound)
        << "clearing the world left the GPU scene scan bound pinned";
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(firstBranchMesh), nullptr);
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(secondBranchMesh), nullptr);

    // Next scene in the same world reuses the lowest slots and still releases on clear.
    const ECS::EntityHandle nextSceneTree = CreateRenderLoopTree(*world, 786405u);
    StepFrame();
    world->ProcessCommands();

    const auto* nextComponent = world->GetComponent<Components::EZTree>(nextSceneTree);
    ASSERT_NE(nextComponent, nullptr);
    EXPECT_LT(nextComponent->RuntimeBranchInstanceIndex, baselineScanBound + 3u);
    EXPECT_LT(nextComponent->RuntimeLeafInstanceIndex, baselineScanBound + 3u);
    EXPECT_LT(nextComponent->RuntimeTrellisInstanceIndex, baselineScanBound + 3u);
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);

    world->Clear();
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive);
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound);
}

TEST_F(EZTreeAssetRequestTest, LateRegisteredTreePluginInstallsWorldHookAndReleasesOnClear)
{
    UnregisterActiveEZTreePlugin();
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::ComponentTypeId treeTypeId = ECS::GetComponentTypeId<Components::EZTree>();
    ASSERT_FALSE(world->HasOnRemoveHook(treeTypeId));

    EZTreeECS::RegisterEZTreeEnginePlugin();
    EXPECT_TRUE(world->HasOnRemoveHook(treeTypeId))
        << "late-registered EZTree plugin did not install its world removal hook";

    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();

    const ECS::EntityHandle tree = CreateRenderLoopTree(*world, 786406u);
    StepFrame();
    world->ProcessCommands();
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);
    const Rendering::MeshGPUHandle branchMesh(world->GetComponent<Components::EZTree>(tree)->RuntimeBranchMeshHandleId);

    world->Clear();

    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive);
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound);
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(branchMesh), nullptr);
}

TEST_F(EZTreeAssetRequestTest, DisabledTreeRemovedAfterPartReleaseIsIdempotent)
{
    EZTreeECS::RegisterEZTreeEnginePlugin();
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();

    const ECS::EntityHandle firstTree = CreateRenderLoopTree(*world, 786407u);
    const ECS::EntityHandle secondTree = CreateRenderLoopTree(*world, 786408u);
    StepFrame();
    world->ProcessCommands();
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 6u);

    const Rendering::MeshGPUHandle firstBranchMesh(world->GetComponent<Components::EZTree>(firstTree)->RuntimeBranchMeshHandleId);
    const Rendering::MeshGPUHandle secondBranchMesh(world->GetComponent<Components::EZTree>(secondTree)->RuntimeBranchMeshHandleId);

    // Disabling releases firstTree's GPU scene rows through ReleasePartInstances while keeping its mesh cached.
    world->AddComponentImmediate(firstTree, ECS::ComponentDisabled<Components::EZTree>{});
    StepFrame();
    world->ProcessCommands();
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);
    ASSERT_EQ(world->GetComponent<Components::EZTree>(firstTree)->RuntimeBranchInstanceIndex,
              Rendering::GPUScene::kInvalidInstanceIndex);
    ASSERT_NE(m_Services->GetMeshGPURegistry().Find(firstBranchMesh), nullptr);

    // A third tree reuses the slots firstTree vacated; destroying firstTree must not release those slots again.
    const ECS::EntityHandle thirdTree = CreateRenderLoopTree(*world, 786409u);
    StepFrame();
    world->ProcessCommands();
    const Rendering::MeshGPUHandle thirdBranchMesh(world->GetComponent<Components::EZTree>(thirdTree)->RuntimeBranchMeshHandleId);
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 6u);

    world->DestroyEntityImmediate(firstTree);

    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 6u)
        << "destroying an already-disabled tree released reused GPU scene rows";
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(firstBranchMesh), nullptr);
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(secondBranchMesh), nullptr);
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(thirdBranchMesh), nullptr);

    world->Clear();
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive);
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound);
}

TEST_F(EZTreeAssetRequestTest, DisablingRenderingLoopDetachesTreeWorldHookAndReenablingRestoresIt)
{
    EZTreeECS::RegisterEZTreeEnginePlugin();
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::ComponentTypeId treeTypeId = ECS::GetComponentTypeId<Components::EZTree>();
    EXPECT_TRUE(world->HasOnRemoveHook(treeTypeId));

    EngineCore::GetInstance().DisableRenderingLoop();
    EXPECT_FALSE(world->HasOnRemoveHook(treeTypeId))
        << "disabling the rendering loop left an active EZTree removal hook on the world";

    world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    EXPECT_TRUE(world->HasOnRemoveHook(treeTypeId))
        << "re-enabling the rendering loop did not restore the EZTree removal hook";

    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();

    const ECS::EntityHandle tree = CreateRenderLoopTree(*world, 786410u);
    StepFrame();
    world->ProcessCommands();
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);

    world->Clear();
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive);
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound);
}

TEST_F(EZTreeAssetRequestTest, ClearingTreeWorldAfterServiceShutdownDoesNotCrash)
{
    TreeExtractionSystem treeSystem(&*m_Services);
    EZTreeECS::EZTreeWorldHookSubscriptions worldHook;
    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();
    {
        ECS::World world(nullptr);
        worldHook = EZTreeECS::RegisterEZTreeWorldHooks(world);
        const EZTree::TreeOptions options = MakeCompactTreeOptions(false, true);
        const ECS::EntityHandle tree = CreateTreeWithOptions(world, options);
        m_Services->BeginWorldDrawFrame();
        RunFrame(treeSystem, world);
        const auto* component = world.GetComponent<Components::EZTree>(tree);
        ASSERT_NE(component, nullptr);
        ASSERT_NE(component->RuntimeBranchInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
        const Rendering::MeshGPUHandle branchMesh(component->RuntimeBranchMeshHandleId);
        ASSERT_NE(m_Services->GetMeshGPURegistry().Find(branchMesh), nullptr);

        // Tear down EZTreeService while EngineCore has no RenderServices attached.
        EZTreeECS::EZTreeService::Get().Shutdown();
        m_TreeServiceStarted = false;
        ASSERT_EQ(EngineCore::GetInstance().GetRenderServices(), nullptr);
        EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive);
        EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound);
        EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(branchMesh), nullptr);

        // Removing and clearing must not dereference a null or torn-down service.
        world.Clear();
    }
    // Resetting the subscription after the world is destroyed is a safe no-op.
    worldHook.Reset();
}

// Leaving play mode and snapshot undo both serialize the world, call World::DeserializeWorld
// (which clears the world and copies component bytes back), and continue stepping frames.
// Restored trees must treat old serialized runtime ids as dead and rebuild their rows and meshes.
TEST_F(EZTreeAssetRequestTest, SnapshotRestoreRebuildsTreeGpuRowsAndMeshes)
{
    EZTreeECS::RegisterEZTreeEnginePlugin();
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();

    const ECS::EntityHandle tree = CreateRenderLoopTree(*world, 786411u);
    StepFrame();
    world->ProcessCommands();

    const auto* beforeComponent = world->GetComponent<Components::EZTree>(tree);
    ASSERT_NE(beforeComponent, nullptr);
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);
    ASSERT_NE(m_Services->GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(beforeComponent->RuntimeBranchMeshHandleId)),
              nullptr);
    ASSERT_NE(m_Services->GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(beforeComponent->RuntimeLeafMeshHandleId)),
              nullptr);

    const std::vector<uint8_t> snapshot = world->SerializeWorld();
    ASSERT_FALSE(snapshot.empty());

    world->DeserializeWorld(snapshot);
    world->ProcessCommands();
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive)
        << "world clear inside DeserializeWorld must free the pre-restore GPU scene rows";

    constexpr int kRestoreFrames = 3;
    for (int frame = 0; frame < kRestoreFrames; ++frame)
    {
        StepFrame();
        world->ProcessCommands();
    }

    const auto* restoredComponent = world->GetComponent<Components::EZTree>(tree);
    ASSERT_NE(restoredComponent, nullptr);
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u)
        << "a tree restored from a world snapshot must rebuild its three GPU scene rows";
    EXPECT_NE(restoredComponent->RuntimeBranchInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    EXPECT_NE(restoredComponent->RuntimeLeafInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    EXPECT_NE(restoredComponent->RuntimeTrellisInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(restoredComponent->RuntimeBranchMeshHandleId)),
              nullptr)
        << "the restored branch mesh must exist in MeshGPURegistry";
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(restoredComponent->RuntimeLeafMeshHandleId)),
              nullptr)
        << "the restored foliage mesh must exist in MeshGPURegistry";
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(restoredComponent->RuntimeTrellisMeshHandleId)),
              nullptr)
        << "the restored trellis mesh must exist in MeshGPURegistry";
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(restoredComponent->RuntimeMeshHandleId)),
              nullptr);

    world->Clear();
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive);
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound);
}

// Restoring a tree that is disabled before its next extraction must never trust or index
// stale serialized row indices, and re-enabling it later must rebuild its rows and meshes.
TEST_F(EZTreeAssetRequestTest, SnapshotRestoreOfDisabledTreeDoesNotReadFreedRows)
{
    EZTreeECS::RegisterEZTreeEnginePlugin();
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();

    const ECS::EntityHandle tree = CreateRenderLoopTree(*world, 786412u);
    StepFrame();
    world->ProcessCommands();
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);

    const std::vector<uint8_t> snapshot = world->SerializeWorld();
    ASSERT_FALSE(snapshot.empty());

    world->DeserializeWorld(snapshot);
    world->ProcessCommands();
    world->AddComponentImmediate(tree, ECS::ComponentDisabled<Components::EZTree>{});

    const auto* disabledBeforeFrame = world->GetComponent<Components::EZTree>(tree);
    ASSERT_NE(disabledBeforeFrame, nullptr);
    EXPECT_EQ(disabledBeforeFrame->RuntimeBranchInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex)
        << "restored tree component must not retain freed row indices";
    EXPECT_EQ(disabledBeforeFrame->RuntimeLeafInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);
    EXPECT_EQ(disabledBeforeFrame->RuntimeTrellisInstanceIndex, Rendering::GPUScene::kInvalidInstanceIndex);

    StepFrame();
    world->ProcessCommands();
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive);
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound);

    world->RemoveComponentImmediate<ECS::ComponentDisabled<Components::EZTree>>(tree);
    StepFrame();
    world->ProcessCommands();

    const auto* reenabledComponent = world->GetComponent<Components::EZTree>(tree);
    ASSERT_NE(reenabledComponent, nullptr);
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(reenabledComponent->RuntimeBranchMeshHandleId)),
              nullptr);
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(reenabledComponent->RuntimeLeafMeshHandleId)),
              nullptr);

    world->Clear();
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive);
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound);
}

// Releasing tree rows through the removal hook (component removal or world clear) must queue
// one shadow-caster change per released row so shadow caches invalidate on the next update.
TEST_F(EZTreeAssetRequestTest, RemovingTreeComponentAndClearingWorldPostShadowCasterChanges)
{
    EZTreeECS::RegisterEZTreeEnginePlugin();
    ECS::World world(nullptr);
    Plugins::EnginePluginRegistry::Get().RegisterWorldHooks(world);
    ASSERT_TRUE(world.HasOnRemoveHook(ECS::GetComponentTypeId<Components::EZTree>()));

    TreeExtractionSystem treeSystem(&*m_Services);
    const EZTree::TreeOptions baseOptions = MakeCompactTreeOptions(false, true);
    const ECS::EntityHandle singleTree = CreateTreeWithOptions(world, baseOptions);
    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();
    const uint64 versionBeforeRemove = m_Services->ReadShadowCasterChanges(world.GetWorldId()).Version;

    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();
    ASSERT_EQ(m_Services->ReadShadowCasterChanges(world.GetWorldId()).Version, versionBeforeRemove);

    world.RemoveComponentImmediate<Components::EZTree>(singleTree);
    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();

    const ShadowCasterChangeSet removeChanges = m_Services->ReadShadowCasterChanges(world.GetWorldId());
    EXPECT_GT(removeChanges.Version, versionBeforeRemove)
        << "removing a tree component must advance the shadow-caster change version";
    EXPECT_FALSE(removeChanges.Unbounded);
    EXPECT_EQ(removeChanges.Spheres.size(), 3u)
        << "removing a tree component must post one shadow-caster change per released row";

    EZTree::TreeOptions firstClearOptions = baseOptions;
    firstClearOptions.seed = 786414u;
    EZTree::TreeOptions secondClearOptions = baseOptions;
    secondClearOptions.seed = 786415u;
    (void)CreateTreeWithOptions(world, firstClearOptions);
    (void)CreateTreeWithOptions(world, secondClearOptions);
    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();
    const uint64 versionBeforeClear = m_Services->ReadShadowCasterChanges(world.GetWorldId()).Version;

    world.Clear();
    m_Services->BeginWorldDrawFrame();
    RunFrame(treeSystem, world);
    m_Services->BuildWorldBatchKeys();

    const ShadowCasterChangeSet clearChanges = m_Services->ReadShadowCasterChanges(world.GetWorldId());
    EXPECT_GT(clearChanges.Version, versionBeforeClear)
        << "clearing a world must advance the shadow-caster change version";
    EXPECT_FALSE(clearChanges.Unbounded);
    EXPECT_EQ(clearChanges.Spheres.size(), 6u)
        << "clearing a world must post one shadow-caster change per released tree row";
}

// Registering plugin world hooks on a non-primary world isolates that world's teardown
// and shadow-caster invalidation from the primary world.
TEST_F(EZTreeAssetRequestTest, SecondaryWorldPluginHooksReleaseItsTreesWithoutTouchingPrimaryWorld)
{
    EZTreeECS::RegisterEZTreeEnginePlugin();
    ECS::World* primaryWorld = EnableRenderingLoop();
    ASSERT_NE(primaryWorld, nullptr);
    auto* gpuScene = m_Services->GetGPUScene();
    ASSERT_NE(gpuScene, nullptr);
    const uint32 baselineLive = gpuScene->GetLiveInstanceCount();
    const uint32 baselineScanBound = gpuScene->GetInstanceCount();

    const ECS::EntityHandle primaryTree = CreateRenderLoopTree(*primaryWorld, 786416u);
    StepFrame();
    primaryWorld->ProcessCommands();
    const uint64 primaryVersionBefore = m_Services->ReadShadowCasterChanges(primaryWorld->GetWorldId()).Version;
    const Rendering::MeshGPUHandle primaryBranchMesh(
        primaryWorld->GetComponent<Components::EZTree>(primaryTree)->RuntimeBranchMeshHandleId);
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u);

    ECS::World secondaryWorld(nullptr);
    ASSERT_NE(secondaryWorld.GetWorldId(), primaryWorld->GetWorldId());
    Plugins::EnginePluginRegistry::Get().RegisterWorldHooks(secondaryWorld);
    ASSERT_TRUE(secondaryWorld.HasOnRemoveHook(ECS::GetComponentTypeId<Components::EZTree>()));

    TreeExtractionSystem secondarySystem(&*m_Services);
    EZTree::TreeOptions secondaryOptions = MakeCompactTreeOptions(false, true);
    // Match the primary tree's seed and entity index so mesh GUID isolation by world id is exercised too.
    secondaryOptions.seed = 786416u;
    const ECS::EntityHandle secondaryTree = CreateTreeWithOptions(secondaryWorld, secondaryOptions);
    m_Services->BeginWorldDrawFrame();
    RunFrame(secondarySystem, secondaryWorld);
    m_Services->BuildWorldBatchKeys();
    const uint64 secondaryVersionBeforeClear = m_Services->ReadShadowCasterChanges(secondaryWorld.GetWorldId()).Version;

    const Rendering::MeshGPUHandle secondaryBranchMesh(
        secondaryWorld.GetComponent<Components::EZTree>(secondaryTree)->RuntimeBranchMeshHandleId);
    ASSERT_EQ(secondaryTree.Bits(), primaryTree.Bits())
        << "secondary tree must match primary tree entity bits to exercise world-scoped GUID isolation";
    EXPECT_NE(primaryBranchMesh, secondaryBranchMesh)
        << "trees with matching entity bits and seed in different worlds must use different mesh handles";
    const auto* primaryComponent = primaryWorld->GetComponent<Components::EZTree>(primaryTree);
    const auto* secondaryComponent = secondaryWorld.GetComponent<Components::EZTree>(secondaryTree);
    ASSERT_NE(primaryComponent, nullptr);
    ASSERT_NE(secondaryComponent, nullptr);
    const uint32 primaryBarkMaterialIndex =
        gpuScene->GetInstances()[primaryComponent->RuntimeBranchInstanceIndex].materialIndex;
    const uint32 secondaryBarkMaterialIndex =
        gpuScene->GetInstances()[secondaryComponent->RuntimeBranchInstanceIndex].materialIndex;
    EXPECT_NE(primaryBarkMaterialIndex, secondaryBarkMaterialIndex)
        << "trees with matching entity bits in different worlds must not share a bark GPU material slot";
    const Material* primaryBarkMaterial = TreeMaterial(*primaryWorld, primaryTree, "bark");
    const Material* secondaryBarkMaterial = TreeMaterial(secondaryWorld, secondaryTree, "bark");
    ASSERT_NE(primaryBarkMaterial, nullptr);
    ASSERT_NE(secondaryBarkMaterial, nullptr);
    EXPECT_NE(primaryBarkMaterial->GetGuid(), secondaryBarkMaterial->GetGuid())
        << "trees with matching entity bits in different worlds must resolve to different bark material GUIDs";
    EXPECT_EQ(primaryBarkMaterialIndex, primaryBarkMaterial->GetGpuSceneMaterialIndex());
    EXPECT_EQ(secondaryBarkMaterialIndex, secondaryBarkMaterial->GetGpuSceneMaterialIndex());
    ASSERT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 6u);

    secondaryWorld.Clear();

    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive + 3u)
        << "clearing the secondary world must release only its own rows";
    EXPECT_EQ(m_Services->GetMeshGPURegistry().Find(secondaryBranchMesh), nullptr);
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(primaryBranchMesh), nullptr);
    EXPECT_EQ(TreeMaterial(*primaryWorld, primaryTree, "bark"), primaryBarkMaterial);
    EXPECT_TRUE(primaryBarkMaterial->GetGraphicsPipelineId().IsValid());

    m_Services->BeginWorldDrawFrame();
    RunFrame(secondarySystem, secondaryWorld);
    m_Services->BuildWorldBatchKeys();
    const ShadowCasterChangeSet secondaryChanges = m_Services->ReadShadowCasterChanges(secondaryWorld.GetWorldId());
    EXPECT_GT(secondaryChanges.Version, secondaryVersionBeforeClear)
        << "clearing the secondary world must advance its shadow-caster change version";
    EXPECT_EQ(secondaryChanges.Spheres.size(), 3u);
    EXPECT_EQ(m_Services->ReadShadowCasterChanges(primaryWorld->GetWorldId()).Version, primaryVersionBefore);

    primaryWorld->Clear();
    EXPECT_EQ(gpuScene->GetLiveInstanceCount(), baselineLive);
    EXPECT_EQ(gpuScene->GetInstanceCount(), baselineScanBound);
}

// Clearing a world while RenderServices is down must free package-owned table state,
// warn once with the unfreed counts, and leave zero stale state for a later RenderServices start.
TEST_F(EZTreeAssetRequestTest, ClearingTreeWorldWhileRenderServicesIsDownFreesPackageStateAndWarnsOnce)
{
    ECS::World world(nullptr);
    auto worldHook = EZTreeECS::RegisterEZTreeWorldHooks(world);
    const EZTree::TreeOptions firstOptions = MakeCompactTreeOptions(false, true);
    EZTree::TreeOptions secondOptions = firstOptions;
    secondOptions.seed = 786417u;
    const ECS::EntityHandle firstTree = CreateTreeWithOptions(world, firstOptions);
    const ECS::EntityHandle secondTree = CreateTreeWithOptions(world, secondOptions);

    {
        TreeExtractionSystem treeSystem(&*m_Services);
        m_Services->BeginWorldDrawFrame();
        RunFrame(treeSystem, world);
    }
    ASSERT_NE(world.GetComponent<Components::EZTree>(firstTree)->RuntimeBranchInstanceIndex,
              Rendering::GPUScene::kInvalidInstanceIndex);
    ASSERT_NE(world.GetComponent<Components::EZTree>(secondTree)->RuntimeBranchInstanceIndex,
              Rendering::GPUScene::kInvalidInstanceIndex);

    const std::vector<uint8_t> snapshot = world.SerializeWorld();
    ASSERT_FALSE(snapshot.empty());

    // Shut down RenderServices before clearing the world so GPUScene is unreachable.
    m_Services->Shutdown();
    m_ServicesInitialized = false;

    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        world.Clear();
        Logger::Log::Flush();
    }
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "[EZTree]"), 1u)
        << "clearing multiple trees while RenderServices is unavailable must log one warning";

    // Start a fresh RenderServices and verify zero stale state carries over from before shutdown.
    m_Services.emplace();
    ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
    m_ServicesInitialized = true;
    ConfigureTreeMaterialBuildContext();
    EZTreeECS::EZTreeService::Get().Initialize(&*m_Services);

    TreeExtractionSystem freshSystem(&*m_Services);
    m_Services->BeginWorldDrawFrame();
    RunFrame(freshSystem, world);
    m_Services->BuildWorldBatchKeys();
    EXPECT_TRUE(m_Services->ReadShadowCasterChanges(world.GetWorldId()).Spheres.empty())
        << "a fresh RenderServices start must not see queued caster changes from before shutdown";

    world.DeserializeWorld(snapshot);
    world.ProcessCommands();
    m_Services->BeginWorldDrawFrame();
    RunFrame(freshSystem, world);

    auto* freshGpuScene = m_Services->GetGPUScene();
    ASSERT_NE(freshGpuScene, nullptr);
    EXPECT_EQ(freshGpuScene->GetLiveInstanceCount(), 6u);
    EXPECT_EQ(freshGpuScene->GetInstanceCount(), 6u);
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(
                  Rendering::MeshGPUHandle(world.GetComponent<Components::EZTree>(firstTree)->RuntimeBranchMeshHandleId)),
              nullptr);
    EXPECT_NE(m_Services->GetMeshGPURegistry().Find(
                  Rendering::MeshGPUHandle(world.GetComponent<Components::EZTree>(secondTree)->RuntimeBranchMeshHandleId)),
              nullptr);

    world.Clear();
    EXPECT_EQ(freshGpuScene->GetLiveInstanceCount(), 0u);
    EXPECT_EQ(freshGpuScene->GetInstanceCount(), 0u);
    worldHook.Reset();
}
