// The placement that asks for a far form (designs/rendering/far-representation.md, 3h): its combination is
// formed from its parts as they are resolved, and the bound admits at most kMaxFarFormsPerModel combinations
// of a model in an order that depends only on the content. Device-gated: the parts bind registered GPU meshes.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Engine/Rendering/RenderServices.h"
#include "Rendering/Core/Device.h"

#include "TestDeviceHelper.h"

#include <algorithm>
#include <memory>
#include <random>
#include <string>

namespace
{

using namespace GameEngine;
using Engine::Renderer::FarCombinationRank;
using Engine::Renderer::FarCombinationResult;
using Engine::Renderer::FarCombinationScratch;
using Engine::Renderer::FarPlacementParts;
using Engine::Renderer::FarPlacementState;

const GUID kBark = GUID::Derive(GUID{}, "far-placement-test/bark");
const GUID kLeaves = GUID::Derive(GUID{}, "far-placement-test/leaves");
const GUID kCap = GUID::Derive(GUID{}, "far-placement-test/cap");
const GUID kStone = GUID::Derive(GUID{}, "far-placement-test/stone");
const GUID kSparse = GUID::Derive(GUID{}, "far-placement-test/sparse");

// A gather that follows every model, as the build's count does.
bool EveryModel(const GUID&)
{
    return true;
}

constexpr uint32 kTrunk = 0;  // one node
constexpr uint32 kCanopy = 1; // two nodes
constexpr uint32 kTop = 2;    // one node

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

// A tree: a trunk, a canopy drawn by two nodes, and a top.
void BuildTree(ModelAsset& model)
{
    Vector<Mesh> meshes;
    meshes.push_back(Triangle("Trunk"));
    Mesh canopy = Triangle("Canopy");
    MeshPlacement second;
    second.SourceNodeIndex = 1;
    second.SourceNodeTransform[12] = 2.0f;
    canopy.ExtraPlacements.push_back(second);
    meshes.push_back(canopy);
    meshes.push_back(Triangle("Top"));
    model.SetMeshesForTest(std::move(meshes));
}

class FarPlacementTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(m_Services.Initialize(m_Device.get()));
        BuildTree(m_Model);
        m_Nodes = Engine::Renderer::CountFarModelNodes(m_Model);
    }

    void TearDown() override
    {
        if (m_Device)
            m_Device->Shutdown();
    }

    // Places the tree through the model placement path, which marks its root; its parts follow the slot
    // materials `follow`.
    ECS::EntityHandle Place(const Vector<GUID>& follow = {kBark, kLeaves, kCap})
    {
        const auto result =
            Engine::Renderer::ModelEntityFactory::CreateFromModel(m_Services, m_World, m_Model, m_ModelGuid, "Tree");
        EXPECT_TRUE(result.rootEntity.IsValid());
        auto state = std::make_shared<Rendering::ModelMaterialState>();
        state->FollowMaterials = follow;
        m_Services.GetMeshGPURegistry().KeepModelMaterials(m_ModelGuid, state);
        return result.rootEntity;
    }

    void AddFarRepresentation(ECS::EntityHandle root)
    {
        Components::FarRepresentation far;
        far.Model.Set(m_ModelGuid);
        m_World.AddComponent(root, far);
        m_World.ProcessCommands();
    }

    void RemoveFarRepresentation(ECS::EntityHandle root)
    {
        m_World.RemoveComponent<Components::FarRepresentation>(root);
        m_World.ProcessCommands();
    }

    // The parts of the placement at `root` that draw `submesh`.
    Vector<ECS::EntityHandle> PartsOf(ECS::EntityHandle root, uint32 submesh)
    {
        const uint64 handle =
            static_cast<uint64>(m_Services.GetMeshGPURegistry().FindHandle({m_ModelGuid, submesh}));
        Vector<ECS::EntityHandle> parts;
        for (const FarPlacementParts& placement : Engine::Renderer::GatherFarPlacements(m_World, EveryModel).Placements)
            if (placement.Root == root)
                for (ECS::EntityHandle part : placement.Parts)
                    if (m_World.GetComponent<Components::MeshRenderer>(part)->meshGpuHandleId == handle)
                        parts.push_back(part);
        return parts;
    }

    Components::MeshRenderer& Renderer(ECS::EntityHandle part)
    {
        return *m_World.GetComponentForWrite<Components::MeshRenderer>(part);
    }

    FarCombinationResult Form(ECS::EntityHandle root)
    {
        for (const FarPlacementParts& placement : Engine::Renderer::GatherFarPlacements(m_World, EveryModel).Placements)
            if (placement.Root == root)
                return Engine::Renderer::FormFarCombination(m_World, placement, m_Services.GetMeshGPURegistry(),
                                                            m_Nodes, m_Scratch);
        ADD_FAILURE() << "no placement at the root";
        return {};
    }

    std::unique_ptr<Rendering::IDevice> m_Device;
    Engine::Renderer::RenderServices m_Services;
    ECS::World m_World;
    GUID m_ModelGuid = GUID::Derive(GUID{}, "far-placement-test/tree");
    ModelAsset m_Model{GUID::Derive(GUID{}, "far-placement-test/tree"), "tree.glb"};
    Vector<uint32> m_Nodes;
    FarCombinationScratch m_Scratch;
};

TEST_F(FarPlacementTest, AssignedMaterialsFormTheCombination)
{
    const ECS::EntityHandle root = Place();
    Renderer(PartsOf(root, kTrunk)[0]).materialAssetGuid.Set(kStone);
    for (ECS::EntityHandle part : PartsOf(root, kCanopy))
        Renderer(part).materialAssetGuid.Set(kSparse);

    const FarCombinationResult placement = Form(root);
    ASSERT_EQ(placement.State, FarPlacementState::Formed);
    EXPECT_EQ(placement.Combination, (FarCombination{{kStone, kSparse, kCap}}))
        << "an assigned material wins; the top follows its slot";
}

TEST_F(FarPlacementTest, APartPlacedByTheModelPathFollowsItsModelsSlot)
{
    const ECS::EntityHandle root = Place({kStone, kLeaves, kCap});
    for (uint32 submesh : {kTrunk, kCanopy, kTop})
        for (ECS::EntityHandle part : PartsOf(root, submesh))
            ASSERT_TRUE(Renderer(part).materialAssetGuid.IsNull()) << "the model path writes no material on a part";

    const FarCombinationResult placement = Form(root);
    ASSERT_EQ(placement.State, FarPlacementState::Formed);
    EXPECT_EQ(placement.Combination, (FarCombination{{kStone, kLeaves, kCap}}));
}

TEST_F(FarPlacementTest, APartThatResolvesToNoMaterialDoesNotDraw)
{
    const ECS::EntityHandle root = Place({kBark, kLeaves, GUID::Null()});

    const FarCombinationResult placement = Form(root);
    ASSERT_EQ(placement.State, FarPlacementState::Formed);
    EXPECT_EQ(placement.Combination, (FarCombination{{kBark, kLeaves, GUID::Null()}}));
}

TEST_F(FarPlacementTest, ASubmeshNoCountedPartDrawsIsNull)
{
    const ECS::EntityHandle root = Place();
    m_World.RemoveComponentImmediate<Components::MeshRenderer>(PartsOf(root, kTop)[0]);

    const FarCombinationResult placement = Form(root);
    ASSERT_EQ(placement.State, FarPlacementState::Formed);
    EXPECT_EQ(placement.Combination, (FarCombination{{kBark, kLeaves, GUID::Null()}}));
}

TEST_F(FarPlacementTest, ADisabledPartAndAShadowsOnlyPartDoNotCount)
{
    const ECS::EntityHandle root = Place();
    ECS::Entity(&m_World, PartsOf(root, kTrunk)[0]).SetEnabled(false);
    Renderer(PartsOf(root, kTop)[0]).shadowCasting = Components::ShadowCasting::ShadowsOnly;
    m_World.ProcessCommands();

    const FarCombinationResult placement = Form(root);
    ASSERT_EQ(placement.State, FarPlacementState::Formed);
    EXPECT_EQ(placement.Combination, (FarCombination{{GUID::Null(), kLeaves, GUID::Null()}}));
}

// The model placement path marks the root of a placement with its model, whatever the model's Impostor switch is:
// the registry holds no switch for this model, so the switch reads Off. The parts carry no mark.
TEST_F(FarPlacementTest, ThePlacementPathMarksTheRootWithItsModel)
{
    const ECS::EntityHandle root = Place();
    const auto* mark = m_World.GetComponent<Components::FarRepresentation>(root);
    ASSERT_NE(mark, nullptr);
    EXPECT_EQ(mark->Model.ToGuid(), m_ModelGuid);
    for (ECS::EntityHandle part : PartsOf(root, kCanopy))
        EXPECT_FALSE(m_World.HasComponent<Components::FarRepresentation>(part));
}

// A model of one part at an identity node has no container root: the part is the root, so it carries the mark
// and is its own placement's part.
TEST_F(FarPlacementTest, ARootThatIsItsOwnPartCarriesTheMark)
{
    const GUID stoneGuid = GUID::Derive(GUID{}, "far-placement-test/stone-model");
    ModelAsset stone{stoneGuid, "stone.glb"};
    Vector<Mesh> meshes;
    meshes.push_back(Triangle("Stone"));
    stone.SetMeshesForTest(std::move(meshes));
    const auto placed = Engine::Renderer::ModelEntityFactory::CreateFromModel(m_Services, m_World, stone, stoneGuid, "Stone");
    ASSERT_EQ(placed.submeshEntities.size(), 1u);
    ASSERT_EQ(placed.rootEntity, placed.submeshEntities[0]);

    const auto* mark = m_World.GetComponent<Components::FarRepresentation>(placed.rootEntity);
    ASSERT_NE(mark, nullptr);
    EXPECT_EQ(mark->Model.ToGuid(), stoneGuid);
    bool found = false;
    for (const FarPlacementParts& placement : Engine::Renderer::GatherFarPlacements(m_World, EveryModel).Placements)
        if (placement.Root == placed.rootEntity)
        {
            found = true;
            EXPECT_EQ(placement.Parts, Vector<ECS::EntityHandle>{placed.rootEntity});
        }
    EXPECT_TRUE(found);
}

// A part of the model with no marked root above it is no placement's part: the gather reports it outside.
TEST_F(FarPlacementTest, APartWithNoMarkedRootIsOutsideEveryPlacement)
{
    const ECS::EntityHandle placed = Place();
    const ECS::EntityHandle loose = Place();
    RemoveFarRepresentation(loose);

    const Engine::Renderer::FarPlacementGather gather = Engine::Renderer::GatherFarPlacements(m_World, EveryModel);
    ASSERT_EQ(gather.Placements.size(), 1u);
    EXPECT_EQ(gather.Placements[0].Root, placed);
    EXPECT_EQ(gather.Unplaced.size(), 4u) << "the trunk, two canopy nodes and the top of the unmarked tree";
    for (const Engine::Renderer::FarUnplacedPart& part : gather.Unplaced)
        EXPECT_EQ(part.Model, m_ModelGuid);
}

// A gather that follows one model reports no root and no part of another: a marked root of the other model, its
// part, and a part of it at no root are all skipped.
TEST_F(FarPlacementTest, TheGatherSkipsTheRootsAndPartsOfAModelItDoesNotFollow)
{
    const ECS::EntityHandle placed = Place();
    const GUID other = GUID::Derive(GUID{}, "far-placement-test/other-model");
    Components::FarRepresentation far;
    far.Model.Set(other);
    Components::MeshRenderer renderer;
    renderer.modelAssetGuid.Set(other);
    ECS::Entity otherRoot = m_World.Create();
    otherRoot.Set(Components::Transform{});
    otherRoot.Set(far);
    ECS::Entity otherPart = m_World.Create();
    otherPart.Set(Components::Transform{});
    otherPart.Set(Components::Parent{otherRoot.GetHandle()});
    otherPart.Set(renderer);
    ECS::Entity loose = m_World.Create();
    loose.Set(Components::Transform{});
    loose.Set(renderer);
    m_World.ProcessCommands();

    const auto followsTree = [this](const GUID& model) { return model == m_ModelGuid; };
    const Engine::Renderer::FarPlacementGather gather = Engine::Renderer::GatherFarPlacements(m_World, followsTree);
    ASSERT_EQ(gather.Placements.size(), 1u);
    EXPECT_EQ(gather.Placements[0].Root, placed);
    EXPECT_TRUE(gather.Unplaced.empty()) << "no part of the other model is reported outside a placement";

    const Engine::Renderer::FarPlacementGather all = Engine::Renderer::GatherFarPlacements(m_World, EveryModel);
    EXPECT_EQ(all.Placements.size(), 2u);
    EXPECT_EQ(all.Unplaced.size(), 1u) << "the other model's part at no root";
}

// The later root gets its component first, so the query visits the roots out of handle order.
TEST_F(FarPlacementTest, EachRootKeepsItsPartsInAnyQueryOrder)
{
    const ECS::EntityHandle first = Place();
    const ECS::EntityHandle second = Place();
    ASSERT_LT(first, second);
    RemoveFarRepresentation(first);
    RemoveFarRepresentation(second);
    AddFarRepresentation(second);
    AddFarRepresentation(first);

    EXPECT_EQ(Form(first).State, FarPlacementState::Formed);
    EXPECT_EQ(Form(second).State, FarPlacementState::Formed);
}

TEST_F(FarPlacementTest, ANodeOfADrawnSubmeshWithNoPartFormsNone)
{
    const ECS::EntityHandle root = Place();
    const Vector<ECS::EntityHandle> canopy = PartsOf(root, kCanopy);
    ASSERT_EQ(canopy.size(), 2u);
    m_World.DestroyEntityImmediate(canopy[1]);

    const FarCombinationResult placement = Form(root);
    EXPECT_EQ(placement.State, FarPlacementState::NodeWithoutPart);
    EXPECT_EQ(placement.Submesh, kCanopy);
    EXPECT_TRUE(placement.Combination.Materials.empty());
}

// Both nodes of the canopy have their part, but one part draws no material: no part was removed, so the
// placement names the part that draws nothing.
TEST_F(FarPlacementTest, ANodeWhosePartDrawsNoMaterialIsNamedAsSuch)
{
    const ECS::EntityHandle root = Place({kBark, GUID::Null(), kCap});
    const Vector<ECS::EntityHandle> canopy = PartsOf(root, kCanopy);
    ASSERT_EQ(canopy.size(), 2u);
    Renderer(canopy[0]).materialAssetGuid.Set(kLeaves);

    const FarCombinationResult placement = Form(root);
    EXPECT_EQ(placement.State, FarPlacementState::PartWithoutMaterial);
    EXPECT_EQ(placement.Submesh, kCanopy);
}

TEST_F(FarPlacementTest, TwoPartsThatDrawOneSubmeshWithTwoMaterialsFormNone)
{
    const ECS::EntityHandle root = Place();
    Renderer(PartsOf(root, kCanopy)[1]).materialAssetGuid.Set(kSparse);

    const FarCombinationResult placement = Form(root);
    EXPECT_EQ(placement.State, FarPlacementState::TwoMaterials);
    EXPECT_EQ(placement.Submesh, kCanopy);
    EXPECT_TRUE(placement.Combination.Materials.empty());
}

TEST_F(FarPlacementTest, APlacementWithAPartStillPendingFormsNone)
{
    const ECS::EntityHandle root = Place();
    Renderer(PartsOf(root, kTop)[0]).meshGpuHandleId = 0u;
    EXPECT_EQ(Form(root).State, FarPlacementState::PartsPending) << "a part whose mesh is not bound";

    const ECS::EntityHandle second = Place();
    for (const FarPlacementParts& placement : Engine::Renderer::GatherFarPlacements(m_World, EveryModel).Placements)
        if (placement.Root == second)
        {
            EXPECT_EQ(Engine::Renderer::FormFarCombination(m_World, placement, m_Services.GetMeshGPURegistry(), {}, m_Scratch)
                          .State,
                      FarPlacementState::PartsPending)
                << "a model that is not loaded";
        }
}

// A root that names a model that none of its parts draws: the model may never load, so the placement reads
// as drawing nothing, not as waiting.
TEST_F(FarPlacementTest, APlacementWhoseModelNoPartDrawsDrawsNothing)
{
    const ECS::EntityHandle root = Place();
    m_World.GetComponentForWrite<Components::FarRepresentation>(root)->Model.Set(
        GUID::Derive(GUID{}, "far-placement-test/another-tree"));

    bool found = false;
    for (const FarPlacementParts& placement : Engine::Renderer::GatherFarPlacements(m_World, EveryModel).Placements)
    {
        if (placement.Root != root)
            continue;
        found = true;
        EXPECT_TRUE(placement.Parts.empty());
        EXPECT_EQ(Engine::Renderer::FormFarCombination(m_World, placement, m_Services.GetMeshGPURegistry(), {}, m_Scratch).State,
                  FarPlacementState::NothingDrawn);
    }
    EXPECT_TRUE(found);
}

// Twelve combinations of one model: five placed by the build's content, seven only by other scenes.
Vector<FarCombinationRank> TwelveCombinations()
{
    return {{40, 3}, {55, 7}, {110, 3}, {165, 1}, {220, 7}, {19, 0},
            {74, 0}, {129, 0}, {184, 0}, {239, 0}, {38, 0}, {93, 0}};
}

TEST(FarFormBound, TheRankingIsTheSameInAnyLoadOrder)
{
    Vector<FarCombinationRank> ranks = TwelveCombinations();
    const Vector<uint64> admitted = Engine::Renderer::AdmitFarCombinations(ranks);
    // The build's placements first, most first, ties by identity; then the rest by identity.
    EXPECT_EQ(admitted, (Vector<uint64>{55, 220, 40, 110, 165, 19, 38, 74}));

    std::mt19937 shuffle(7u);
    for (int order = 0; order < 16; ++order)
    {
        std::shuffle(ranks.begin(), ranks.end(), shuffle);
        EXPECT_EQ(Engine::Renderer::AdmitFarCombinations(ranks), admitted) << "load order " << order;
    }
}

TEST(FarFormBound, TheOneOverTheBoundIsRefused)
{
    Vector<FarCombinationRank> ranks;
    for (uint64 identity = 1; identity <= Engine::Renderer::kMaxFarFormsPerModel + 1; ++identity)
        ranks.push_back({identity, 0u});
    const Vector<uint64> admitted = Engine::Renderer::AdmitFarCombinations(ranks);
    ASSERT_EQ(admitted.size(), Engine::Renderer::kMaxFarFormsPerModel);
    EXPECT_EQ(std::find(admitted.begin(), admitted.end(), Engine::Renderer::kMaxFarFormsPerModel + 1), admitted.end())
        << "the ninth combination of equal rank, by identity, is the one refused";

    ranks.back().BuildPlacements = 1u;
    const Vector<uint64> withBuild = Engine::Renderer::AdmitFarCombinations(ranks);
    EXPECT_EQ(withBuild.front(), Engine::Renderer::kMaxFarFormsPerModel + 1) << "a built placement ranks first";
    EXPECT_EQ(std::find(withBuild.begin(), withBuild.end(), Engine::Renderer::kMaxFarFormsPerModel), withBuild.end())
        << "and the last by identity is refused instead";
}

// Nine placements with nine combinations, one of them still pending: eight combinations reach the bound,
// and all eight are admitted.
TEST_F(FarPlacementTest, APendingPlacementTakesNoSlot)
{
    Vector<ECS::EntityHandle> roots;
    for (uint32 index = 0; index <= Engine::Renderer::kMaxFarFormsPerModel; ++index)
    {
        roots.push_back(Place());
        const GUID trunk = GUID::Derive(kStone, "far-placement-test/" + std::to_string(index));
        Renderer(PartsOf(roots.back(), kTrunk)[0]).materialAssetGuid.Set(trunk);
    }
    Renderer(PartsOf(roots.back(), kTop)[0]).meshGpuHandleId = 0u;

    Vector<FarCombinationRank> ranks;
    uint32 pending = 0;
    for (const FarPlacementParts& placement : Engine::Renderer::GatherFarPlacements(m_World, EveryModel).Placements)
    {
        const FarCombinationResult formed =
            Engine::Renderer::FormFarCombination(m_World, placement, m_Services.GetMeshGPURegistry(), m_Nodes, m_Scratch);
        if (formed.State == FarPlacementState::PartsPending)
            ++pending;
        if (formed.State == FarPlacementState::Formed)
            ranks.push_back({ComputeFarIdentityHash(m_ModelGuid, formed.Combination), 0u});
    }
    EXPECT_EQ(pending, 1u);
    ASSERT_EQ(ranks.size(), Engine::Renderer::kMaxFarFormsPerModel);
    EXPECT_EQ(Engine::Renderer::AdmitFarCombinations(ranks).size(), Engine::Renderer::kMaxFarFormsPerModel)
        << "the pending placement takes none of the eight slots";
}

} // namespace
