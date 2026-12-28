// The state of each renderer that is not drawn, and which pass a change costs: one that waits for its model, has no
// material, is held by HLOD or was refused a row must not send the changes of the others to the full pass.

#include "ExtractionHarness.h"

#include "Components/Rendering/GIEmitter.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Engine/Rendering/Systems/InstanceRowOverrides.h"

#include <functional>
#include <memory>
#include <vector>

namespace GameEngine::Testing::ExtractionFastPath
{
namespace
{
constexpr std::size_t kDrawn = 64;

// A world with drawn renderers and one renderer in each undrawn state that lasts.
struct MixedWorld
{
    ExtractionHarness Harness;
    std::vector<EntityHandle> Drawn;
    std::vector<EntityHandle> Waiting; // no mesh
    EntityHandle NoMaterial;
    EntityHandle Held;

    ~MixedWorld() { g_ReleaseScene = nullptr; }

    bool Initialize(Rendering::IDevice* device, std::size_t drawn = kDrawn)
    {
        if (!Harness.Initialize(device, true))
            return false;
        g_ReleaseScene = Harness.rs.GetGPUScene();
        Harness.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
        Drawn = Harness.world->CreateBatchHandle(drawn, MakeTransformAt(0.0f, 0.0f, 0.0f), HarnessRenderer(Harness));
        MeshRenderer noMesh = HarnessRenderer(Harness);
        noMesh.meshGpuHandleId = 0u;
        Waiting = Harness.world->CreateBatchHandle(3, MakeTransformAt(1.0f, 0.0f, 0.0f), noMesh);
        MeshRenderer noMaterial = HarnessRenderer(Harness);
        noMaterial.materialAssetGuid.Set(GUID::Null());
        NoMaterial = Harness.world->CreateHandle(MakeTransformAt(2.0f, 0.0f, 0.0f), noMaterial);
        Held = Harness.world->CreateHandle(MakeTransformAt(3.0f, 0.0f, 0.0f), HarnessRenderer(Harness));
        Harness.world->GetComponentForWrite<MeshGPUData>(Held)->hlodEvicted = true;
        return Harness.PrimeToFastPath();
    }

    void Bind(EntityHandle renderer)
    {
        Harness.world->GetComponentForWrite<MeshRenderer>(renderer)->meshGpuHandleId =
            static_cast<uint64>(Harness.meshHandle);
    }

    void SwitchOff(EntityHandle renderer)
    {
        ECS::Entity(Harness.world.get(), renderer).SetEnabled(false);
        Harness.world->ProcessCommands();
    }

    std::size_t Submissions() const { return Harness.extraction->GetSubmissionsForTest().size(); }
    uint64 Digest() { return Harness.rs.GetWorldRenderContentDigest(Harness.worldId); }

    // One frame with its draw lists. Returns how often the lists were derived whole so far.
    uint64 StepDrawnFrame()
    {
        Harness.rs.BeginWorldDrawFrame();
        Harness.StepFrame();
        Harness.rs.BuildWorldBatchKeys();
        return Harness.rs.GetWorldDrawBuilder().GetWorkCounts().FullBuilds;
    }

    // The derivations so far, once the frames only patch.
    uint64 SettleDrawnFrames()
    {
        for (int frame = 0; frame < 4; ++frame)
            StepDrawnFrame();
        EXPECT_EQ(Harness.Stats().FastFrame, 1u);
        return StepDrawnFrame();
    }

    // The pass of the changed records left what a full pass leaves.
    void ExpectAFullPassChangesNothing()
    {
        const std::size_t submissions = Submissions();
        const uint64 digest = Digest();
        const uint32 waiting = Harness.Stats().WaitingCount;
        Harness.extraction->RequestFullExtractionNextFrame();
        Harness.StepFrame();
        ASSERT_EQ(Harness.Stats().DeltaFrame + Harness.Stats().FastFrame, 0u);
        EXPECT_EQ(Submissions(), submissions);
        EXPECT_EQ(Digest(), digest);
        EXPECT_EQ(Harness.Stats().WaitingCount, waiting);
    }
};

using System = RenderExtractionSystem;
enum class Lane
{
    Delta,
    Full
};

// One change of a MixedWorld, the lane that its frame takes, the reason bit that names it, and the renderers drawn
// after it.
struct Cause
{
    const char* Name;
    Lane Expected;
    uint32 Reason;
    std::size_t DrawnAfter;
    std::function<void(MixedWorld&)> Change;
};

InstanceRowOverrides g_Overrides;

const Cause kCauses[] = {
    {"a renderer gets its mesh", Lane::Delta, System::kEscalationProbeMeshRenderer, kDrawn + 1,
     [](MixedWorld& w) { w.Bind(w.Waiting[0]); }},
    {"a drawn renderer comes", Lane::Delta, System::kEscalationStructuralChange, kDrawn + 1,
     [](MixedWorld& w) { w.Harness.SpawnRenderable(4.0f, 0.0f, 0.0f); }},
    {"a drawn renderer is destroyed", Lane::Delta, System::kEscalationStructuralChange, kDrawn - 1,
     [](MixedWorld& w) { w.Harness.world->DestroyEntityImmediate(w.Drawn[5]); }},
    {"a waiting renderer is destroyed", Lane::Delta, System::kEscalationStructuralChange, kDrawn,
     [](MixedWorld& w) { w.Harness.world->DestroyEntityImmediate(w.Waiting[1]); }},
    {"a waiting renderer is switched off", Lane::Delta, System::kEscalationStructuralChange, kDrawn,
     [](MixedWorld& w) { w.SwitchOff(w.Waiting[1]); }},
    {"a held renderer is destroyed", Lane::Delta, System::kEscalationStructuralChange, kDrawn,
     [](MixedWorld& w) { w.Harness.world->DestroyEntityImmediate(w.Held); }},
    {"a renderer loses its material", Lane::Delta, System::kEscalationProbeMeshRenderer, kDrawn - 1,
     [](MixedWorld& w)
     { w.Harness.world->GetComponentForWrite<MeshRenderer>(w.Drawn[7])->materialAssetGuid.Set(GUID::Null()); }},
    {"a renderer that lost its material is destroyed", Lane::Delta, System::kEscalationStructuralChange, kDrawn - 1,
     [](MixedWorld& w)
     {
         w.Harness.world->GetComponentForWrite<MeshRenderer>(w.Drawn[7])->materialAssetGuid.Set(GUID::Null());
         w.Harness.StepFrame();
         ASSERT_EQ(w.Harness.Stats().WaitingCount, 5u);
         w.Harness.world->DestroyEntityImmediate(w.Drawn[7]);
     }},
    {"a drawn renderer is switched off", Lane::Full, System::kEscalationUncounted, kDrawn - 1,
     [](MixedWorld& w) { w.SwitchOff(w.Drawn[5]); }},
    {"an animated renderer comes", Lane::Delta, System::kEscalationStructuralChange, kDrawn + 1,
     [](MixedWorld& w)
     {
         w.Harness.SpawnRenderable(4.0f, 0.0f, 0.0f).Set(AnimatorRef{});
         w.Harness.world->ProcessCommands();
     }},
    {"more meshes change than the registry names", Lane::Full, System::kEscalationMeshLogLost, kDrawn,
     [](MixedWorld& w)
     {
         for (int change = 0; change < 1100; ++change)
             w.Harness.rs.GetMeshGPURegistry().RegisterSubmesh(MeshGPUKey{FixedGuid(0x3C), 0},
                                                              TriangleMesh(1.0f + static_cast<float>(change)));
     }},
    {"an HLOD cluster flips", Lane::Full, System::kEscalationHlodResidency, kDrawn + 1,
     [](MixedWorld& w)
     {
         w.Harness.world->GetComponentForWrite<MeshGPUData>(w.Held)->hlodEvicted = false;
         w.Harness.extraction->RequestFullExtractionNextFrame();
     }},
    {"a view with no layer starts", Lane::Full, System::kEscalationViewSet, kDrawn,
     [](MixedWorld& w)
     {
         ViewRegistry& views = w.Harness.rs.Views();
         const ViewId view = views.AllocateView("SecondView", w.Harness.cameraId);
         views.SetViewWorldId(view, w.Harness.worldId);
         views.SetViewRenderLayerMask(view, Rendering::RenderLayerMask{0x80000000u});
     }},
    {"the far forms change", Lane::Full, System::kEscalationRowOverrides, kDrawn,
     [](MixedWorld& w)
     {
         g_Overrides.Assign({{w.Waiting[2], w.Harness.meshHandle, Mathematics::Vector3{}, 1.0f, 0.0f}});
         w.Harness.world->SetSingleton(InstanceRowOverridesState{&g_Overrides});
     }},
    {"a material that is drawn changes", Lane::Full, System::kEscalationMaterialDrawnState, 0,
     [](MixedWorld& w) { w.Harness.rs.Materials().Registry().Unregister(w.Harness.materialGuid); }},
};

class ExtractionStateTest : public ExtractionFastPathTest
{
};
} // namespace

// The lanes of the model thumbnails share one extraction, and a lane can end before its records are merged.
TEST_F(ExtractionStateTest, WorldsThatShareAnExtractionKeepTheirOwnRecords)
{
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, false));
    h.SpawnRenderable(1.0f, 0.0f, 0.0f);
    World second(nullptr);
    TransformHierarchySystem secondHierarchy;
    ViewRegistry& views = h.rs.Views();
    const ViewId secondView = views.AllocateView("SecondWorldView", h.cameraId);
    views.SetViewWorldId(secondView, second.GetWorldId());
    views.SetViewRenderLayerMask(secondView, Rendering::RenderLayerMask::Default());
    second.CreateBatchHandle(2, MakeTransformAt(2.0f, 0.0f, 0.0f), HarnessRenderer(h));

    h.rs.BeginWorldDrawFrame();
    h.StepFrame();
    secondHierarchy.Update(second, kDt);
    h.extraction->Update(second, kDt);
    WorldDrawBuilder& lists = h.rs.GetWorldDrawBuilder();
    lists.MergeSubmissions();
    EXPECT_EQ(lists.GetSubmissions(h.viewId).size(), 1u);
    EXPECT_EQ(lists.GetSubmissions(secondView).size(), 2u);
}

// Each cause that asks for work, beside renderers that wait, have no material or are held: the pass it takes, its reason
// in the statistics, and the renderers drawn.
TEST_F(ExtractionStateTest, EachChangeTakesItsPassAndNamesItsReason)
{
    for (const Cause& cause : kCauses)
    {
        SCOPED_TRACE(cause.Name);
        MixedWorld world;
        ASSERT_TRUE(world.Initialize(m_Device)) << "a renderer that is not drawn holds up the fast frames";
        ASSERT_EQ(world.Submissions(), kDrawn);
        ASSERT_EQ(world.Harness.Stats().WaitingCount, 4u);

        cause.Change(world);
        world.Harness.StepFrame();
        const RenderExtractionStats& stats = world.Harness.Stats();
        EXPECT_EQ(stats.DeltaFrame, cause.Expected == Lane::Delta ? 1u : 0u) << "reasons " << stats.EscalationReasonBits;
        EXPECT_EQ(stats.FastFrame, 0u);
        EXPECT_NE(stats.EscalationReasonBits & cause.Reason, 0u) << "reasons " << stats.EscalationReasonBits;
        EXPECT_EQ(world.Submissions(), cause.DrawnAfter);
        world.ExpectAFullPassChangesNothing();
    }
}

// A scene that loads binds its renderers in slices while the rest wait. A frame walks the chunks that its slice changed,
// however many renderers wait.
TEST_F(ExtractionStateTest, ALoadThatBindsInSlicesWalksOnlyEachSlice)
{
    constexpr std::size_t kSlice = 160;
    constexpr std::size_t kFrames = 8;
    constexpr std::size_t kMostRecordsOfAChunk = 128;
    for (const std::size_t loading : {std::size_t{2000}, std::size_t{20000}})
    {
        SCOPED_TRACE(loading);
        MixedWorld world;
        ASSERT_TRUE(world.Initialize(m_Device));
        MeshRenderer noMesh = HarnessRenderer(world.Harness);
        noMesh.meshGpuHandleId = 0u;
        const std::vector<EntityHandle> arriving =
            world.Harness.world->CreateBatchHandle(loading, MakeTransformAt(5.0f, 0.0f, 0.0f), noMesh);
        world.Harness.StepFrame();
        for (std::size_t frame = 0; frame < kFrames; ++frame)
        {
            for (std::size_t i = 0; i < kSlice; ++i)
                world.Bind(arriving[frame * kSlice + i]);
            world.Harness.StepFrame();
            EXPECT_EQ(world.Harness.Stats().DeltaFrame, 1u) << "frame " << frame;
            EXPECT_LE(RecordsWalked(world.Harness), kSlice + 2u * kMostRecordsOfAChunk) << "frame " << frame;
            EXPECT_EQ(world.Submissions(), kDrawn + (frame + 1u) * kSlice);
        }
        world.ExpectAFullPassChangesNothing();
    }
}

// The cost of an arrival is the chunk that it changed: the same number of records in a world ten times larger.
TEST_F(ExtractionStateTest, AnArrivalPreparesTheSameRecordsInALargerWorld)
{
    constexpr uint32 kMostRecordsOfAChunk = 128;
    for (const std::size_t drawn : {std::size_t{1000}, std::size_t{10000}})
    {
        SCOPED_TRACE(drawn);
        MixedWorld world;
        ASSERT_TRUE(world.Initialize(m_Device, drawn));
        for (const EntityHandle arriving : world.Waiting)
        {
            world.Bind(arriving);
            world.Harness.StepFrame();
            EXPECT_EQ(world.Harness.Stats().DeltaFrame, 1u);
            EXPECT_LE(RecordsWalked(world.Harness), kMostRecordsOfAChunk);
            EXPECT_NE(world.Harness.world->GetComponent<MeshGPUData>(arriving)->instanceIndex, 0xFFFFFFFFu);
        }
        EXPECT_EQ(world.Submissions(), drawn + world.Waiting.size());
        EXPECT_EQ(world.Harness.Stats().WaitingCount, 1u) << "the renderer without a material";
        world.Harness.StepFrame();
        EXPECT_EQ(world.Harness.Stats().FastFrame, 1u);
    }
}

// Nothing changes on a refused renderer when another one frees a row, and the same pass draws it there. The refused ones
// have a chunk of their own, so the destroy does not name them. While no row is free, no pass tries
// them, also when another renderer waits.
TEST_F(ExtractionStateTest, ADestroyedRendererGivesItsRowToARefusedOne)
{
    constexpr uint32 kLimit = 4u;
    ExtractionHarness h;
    ASSERT_TRUE(h.Initialize(m_Device, true, nullptr, kLimit));
    g_ReleaseScene = h.rs.GetGPUScene();
    h.world->RegisterOnRemove<MeshGPUData>(&ReleaseHarnessSlot);
    std::vector<EntityHandle> spawned;
    for (uint32 i = 0; i < kLimit; ++i)
        spawned.push_back(h.SpawnRenderable(static_cast<float>(i), 0.0f, 0.0f).GetHandle());
    ASSERT_TRUE(h.PrimeToFastPath());
    for (uint32 i = 0; i < 2u; ++i)
        h.SpawnRenderable(static_cast<float>(i), 1.0f, 0.0f).Set(GIEmitter{.Active = false});
    MeshRenderer waiting = HarnessRenderer(h);
    waiting.materialAssetGuid.Set(FixedGuid(0x3C));
    h.world->CreateHandle(MakeTransformAt(5.0f, 0.0f, 0.0f), waiting);
    ASSERT_TRUE(h.PrimeToFastPath()) << "a refused renderer is tried while no row is free";
    ASSERT_EQ(h.Stats().RefusedRowCount, 2u);
    ASSERT_EQ(h.Stats().PendingMaterialLoad, 1u);

    for (uint32 freed = 0; freed < 2u; ++freed)
    {
        h.world->DestroyEntityImmediate(spawned[freed]);
        h.StepFrame();
        EXPECT_EQ(h.extraction->GetSubmissionsForTest().size(), kLimit) << "the freed row stays empty";
        EXPECT_EQ(h.Stats().RefusedRowCount, 1u - freed);
        EXPECT_EQ(h.Stats().DeltaFrame, 1u);
        ASSERT_TRUE(h.PrimeToFastPath());
    }
    g_ReleaseScene = nullptr;
}

// A model can give its meshes their materials after a part drew one of them. The part is not written then, and its mesh
// has no change that a row could see.
TEST_F(ExtractionStateTest, ThePartThatWaitsForAMaterialIsDrawnWhenItsModelGivesOne)
{
    MixedWorld world;
    ASSERT_TRUE(world.Initialize(m_Device));
    ExtractionHarness& h = world.Harness;
    MeshGPURegistry& meshes = h.rs.GetMeshGPURegistry();
    const MeshGPUKey key{FixedGuid(0x3D), 0};
    MeshRenderer part = HarnessRenderer(h);
    part.meshGpuHandleId = static_cast<uint64>(meshes.RegisterSubmesh(key, TriangleMesh(1.0f)));
    part.materialAssetGuid.Set(GUID::Null());
    h.world->CreateHandle(MakeTransformAt(5.0f, 0.0f, 0.0f), part);
    ASSERT_TRUE(h.PrimeToFastPath());
    ASSERT_EQ(world.Submissions(), kDrawn);

    auto state = std::make_shared<ModelMaterialState>();
    state->FollowMaterials = {h.materialGuid};
    meshes.KeepModelMaterials(key.assetGuid, state);
    h.StepFrame();
    EXPECT_EQ(world.Submissions(), kDrawn + 1u) << "nothing told the part that its material is known";
    EXPECT_EQ(h.Stats().DeltaFrame, 1u);
    EXPECT_EQ(RecordsWalked(h), 1u);
    h.StepFrame();
    EXPECT_EQ(h.Stats().FastFrame, 1u);
}

// The draw lists follow the set that a full pass submits, so the frame after it patches them.
TEST_F(ExtractionStateTest, TheFrameAfterAFullPassPatchesTheDrawLists)
{
    MixedWorld world;
    ASSERT_TRUE(world.Initialize(m_Device));
    const uint64 settled = world.SettleDrawnFrames();
    world.Harness.extraction->RequestFullExtractionNextFrame();
    EXPECT_EQ(world.StepDrawnFrame(), settled + 1u) << "premise: a full pass derives the lists";
    world.Bind(world.Waiting[0]);
    EXPECT_EQ(world.StepDrawnFrame(), settled + 1u) << "the arrival after it derived them again";
    EXPECT_EQ(world.Harness.Stats().DeltaFrame, 1u);
}

// A character that comes is prepared like any other arrival, among many that play and also when it is the first one.
TEST_F(ExtractionStateTest, ACharacterThatComesPreparesTheRecordsOfItsChunk)
{
    constexpr uint32 kMostRecordsOfAChunk = 128;
    for (const int playing : {0, 300})
    {
        SCOPED_TRACE(playing);
        MixedWorld world;
        ASSERT_TRUE(world.Initialize(m_Device, 1000));
        ExtractionHarness& h = world.Harness;
        const PosedRuntime posed = MakePosedRuntime(64u);
        for (int i = 0; i < playing; ++i)
            SpawnAnimatedPart(h, 5.0f, posed.SkeletonId, posed.RuntimeId);
        ASSERT_TRUE(h.PrimeToFastPath());

        const EntityHandle character = SpawnAnimatedPart(h, 6.0f, posed.SkeletonId, posed.RuntimeId).GetHandle();
        const EntityHandle face = h.SpawnRenderable(7.0f, 0.0f, 0.0f).Set(MorphTargetWeights{}).GetHandle();
        h.world->ProcessCommands();
        h.StepFrame();
        EXPECT_EQ(h.Stats().DeltaFrame, 1u) << "reasons " << h.Stats().EscalationReasonBits;
        EXPECT_LE(RecordsWalked(h), kMostRecordsOfAChunk);
        const auto row = [&h](EntityHandle e) -> const GPUInstance&
        { return h.rs.GetGPUScene()->GetInstances()[h.world->GetComponent<MeshGPUData>(e)->instanceIndex]; };
        EXPECT_EQ(row(character).skinPaletteOffset, 64u);

        // The next frame is fast, and it poses and moves the new ones.
        SkeletonStore::Instance().GetRuntime(posed.RuntimeId)->SetAtlasPaletteOffset(128u);
        *h.world->GetComponentForWrite<Transform>(face) = MakeTransformAt(9.0f, 0.0f, 0.0f);
        h.StepFrame();
        EXPECT_EQ(h.Stats().FastFrame, 1u);
        EXPECT_EQ(row(character).skinPaletteOffset, 128u);
        EXPECT_FLOAT_EQ(row(face).transform.Data()[12], 9.0f);
    }
}

// The subset holds a destroyed member until a new one takes its entity index, so characters that come and go do not
// fill it up to the size that takes every frame to the full pass.
TEST_F(ExtractionStateTest, CharactersThatComeAndGoLeaveNoMembersBehind)
{
    MixedWorld world;
    ASSERT_TRUE(world.Initialize(m_Device));
    ExtractionHarness& h = world.Harness;
    const PosedRuntime posed = MakePosedRuntime(64u);
    for (int spawn = 0; spawn < 50; ++spawn)
    {
        const EntityHandle character = SpawnAnimatedPart(h, 6.0f, posed.SkeletonId, posed.RuntimeId).GetHandle();
        h.StepFrame();
        ASSERT_EQ(h.Stats().DeltaFrame, 1u) << "spawn " << spawn;
        h.StepFrame();
        ASSERT_EQ(h.Stats().FastFrame, 1u);
        h.world->DestroyEntityImmediate(character);
        h.StepFrame();
        ASSERT_EQ(h.Stats().DeltaFrame, 1u) << "spawn " << spawn;
    }
    EXPECT_LE(h.Stats().SubsetMemberCount, 2u);
}

// The first model that draws a material: the lists of the others keep their keys.
TEST_F(ExtractionStateTest, AnArrivalWithANewMaterialPatchesTheDrawLists)
{
    MixedWorld world;
    ASSERT_TRUE(world.Initialize(m_Device));
    MaterialSystem& materials = world.Harness.rs.Materials();
    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    // The material of the harness has index 0 and is not in the table, so the first one here is not drawn.
    ASSERT_NE(materials.RegisterMaterialFromDocument(FixedGuid(0x3E), doc), nullptr);
    const uint64 settled = world.SettleDrawnFrames();

    Material* const arriving = materials.RegisterMaterialFromDocument(FixedGuid(0x3F), doc);
    ASSERT_NE(arriving, nullptr);
    ASSERT_EQ(arriving->GetGpuSceneMaterialIndex(), 1u);
    Material::TestFactory::SetGraphicsPipelineId(*arriving, Rendering::GraphicsPipelineId{1u});
    world.Harness.world->GetComponentForWrite<MeshRenderer>(world.Waiting[0])->materialAssetGuid.Set(FixedGuid(0x3F));
    world.Bind(world.Waiting[0]);
    EXPECT_EQ(world.StepDrawnFrame(), settled) << "a new material derived the lists again";
    EXPECT_EQ(world.Harness.Stats().DeltaFrame, 1u);
    EXPECT_EQ(world.Submissions(), kDrawn + 1u);
}
} // namespace GameEngine::Testing::ExtractionFastPath
