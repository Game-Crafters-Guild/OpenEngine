// What a changed mesh costs the extraction: the rows that draw it, and no other row, shadow or world.

#include "ExtractionHarness.h"

#include "Components/Rendering/MeshGPUData.h"
#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Engine/Rendering/Systems/InstanceRowOverrides.h"

#include <cstring>
#include <memory>
#include <vector>

namespace GameEngine::Testing::ExtractionFastPath
{
namespace
{
constexpr uint32 kNoRow = 0xFFFFFFFFu;

// A primed world with many parts of the harness mesh far from the origin, and a second mesh for the test to change.
class ExtractionMeshChangeTest : public ExtractionFastPathTest
{
  protected:
    static constexpr std::size_t kOtherParts = 300;

    void SetUp() override
    {
        ExtractionFastPathTest::SetUp();
        if (IsSkipped())
            return;
        ASSERT_TRUE(m_Harness.Initialize(m_Device, true));
        m_Harness.world->CreateBatchHandle(kOtherParts, MakeTransformAt(500.0f, 0.0f, 0.0f),
                                           HarnessRenderer(m_Harness));
        m_Mesh = Meshes().RegisterSubmesh(m_Key, TriangleMesh(1.0f));
        ASSERT_TRUE(m_Mesh.IsValid());
    }

    MeshGPURegistry& Meshes() { return m_Harness.rs.GetMeshGPURegistry(); }

    MeshRenderer RendererOf(MeshGPUHandle mesh) const
    {
        MeshRenderer renderer = HarnessRenderer(m_Harness);
        renderer.meshGpuHandleId = static_cast<uint64>(mesh);
        return renderer;
    }

    EntityHandle SpawnPart(float x)
    {
        return m_Harness.world->CreateHandle(MakeTransformAt(x, 0.0f, 0.0f), RendererOf(m_Mesh));
    }

    uint32 SlotOf(EntityHandle part) const
    {
        return m_Harness.world->GetComponent<MeshGPUData>(part)->instanceIndex;
    }

    const GPUInstance& RowOf(EntityHandle part) const
    {
        return m_Harness.rs.GetGPUScene()->GetInstances()[SlotOf(part)];
    }

    // True when the row of the part was prepared from the upload that its mesh has now.
    bool DrawsTheLastUpload(EntityHandle part)
    {
        return m_Harness.world->GetComponent<MeshGPUData>(part)->LastMeshUploadSequence ==
               Meshes().Find(m_Mesh)->uploadSeq;
    }

    std::size_t SubmissionsOf(uint32 slot) const
    {
        std::size_t count = 0;
        for (const auto& submission : m_Harness.extraction->GetSubmissionsForTest())
            count += submission.instanceIndex == slot ? 1u : 0u;
        return count;
    }

    // The shadow changes of all steps up to BeginWorldDrawFrame are one set, so each step here is a frame of its own.
    void StepFrame()
    {
        m_Harness.rs.BeginWorldDrawFrame();
        m_Harness.StepFrame();
    }

    // The next frame prepares `records` records on the delta lane, for the mesh change alone.
    void ExpectDeltaFrameOf(uint32 records)
    {
        StepFrame();
        EXPECT_EQ(m_Harness.Stats().EscalationReasonBits, RenderExtractionSystem::kEscalationMeshReload);
        EXPECT_EQ(m_Harness.Stats().DeltaFrame, 1u);
        EXPECT_EQ(RecordsWalked(m_Harness), records);
        EXPECT_EQ(m_Harness.Stats().UnboundedCasterCauseBits, 0u);
    }

    ExtractionHarness m_Harness;
    const MeshGPUKey m_Key{FixedGuid(0x38), 0};
    MeshGPUHandle m_Mesh;
};
} // namespace

TEST_F(ExtractionMeshChangeTest, AReplacedMeshCostsTheRowsThatDrawItAlone)
{
    const EntityHandle parts[] = {SpawnPart(0.0f), SpawnPart(5.0f), SpawnPart(10.0f)};
    ASSERT_TRUE(m_Harness.PrimeToFastPath());

    ASSERT_EQ(Meshes().RegisterSubmesh(m_Key, TriangleMesh(3.0f)), m_Mesh);
    ExpectDeltaFrameOf(3u);

    EXPECT_EQ(m_Harness.Stats().RebuildCount, 3u);
    for (const EntityHandle part : parts)
        EXPECT_TRUE(DrawsTheLastUpload(part));
    EXPECT_EQ(m_Harness.rs.ReadShadowCasterChanges(m_Harness.worldId).Spheres.size(), 3u) << "each caster by its name";
    EXPECT_EQ(m_Harness.extraction->GetSubmissionsForTest().size(), kOtherParts + 3u);
    StepFrame();
    EXPECT_EQ(m_Harness.Stats().FastFrame, 1u) << "the change is read once";
}

TEST_F(ExtractionMeshChangeTest, AChangedMeshThatNoPartDrawsKeepsTheFastFrame)
{
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    const uint64 shadows = m_Harness.rs.ReadShadowCasterContentVersion(m_Harness.worldId);

    ASSERT_EQ(Meshes().RegisterSubmesh(m_Key, TriangleMesh(3.0f)), m_Mesh);
    StepFrame();
    EXPECT_EQ(m_Harness.Stats().FastFrame, 1u) << "reason bits " << m_Harness.Stats().EscalationReasonBits;
    ASSERT_TRUE(Meshes().UnregisterSubmesh(m_Key));
    StepFrame();
    EXPECT_EQ(m_Harness.Stats().FastFrame, 1u) << "reason bits " << m_Harness.Stats().EscalationReasonBits;
    EXPECT_EQ(m_Harness.rs.ReadShadowCasterContentVersion(m_Harness.worldId), shadows);
}

// The slot of a part that is gone still names the mesh that it drew. Nothing draws the mesh any more.
TEST_F(ExtractionMeshChangeTest, AChangedMeshWhosePartIsGoneKeepsTheFastFrame)
{
    const EntityHandle part = SpawnPart(0.0f);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    // The scene drops free slots at its end, so a live row follows the slot of the part.
    const EntityHandle last =
        m_Harness.world->CreateHandle(MakeTransformAt(5.0f, 0.0f, 0.0f), HarnessRenderer(m_Harness));
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    const uint32 slot = SlotOf(part);
    ASSERT_GT(SlotOf(last), slot);
    m_Harness.world->DestroyEntityImmediate(part);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    ASSERT_EQ(SubmissionsOf(slot), 0u);

    ASSERT_EQ(Meshes().RegisterSubmesh(m_Key, TriangleMesh(3.0f)), m_Mesh);
    StepFrame();
    EXPECT_EQ(m_Harness.Stats().FastFrame, 1u) << "reason bits " << m_Harness.Stats().EscalationReasonBits;
}

// A model that goes whole takes another path through the registry than one mesh.
TEST_F(ExtractionMeshChangeTest, AnUnregisteredModelTakesTheRowsOfItsPartsWithIt)
{
    const EntityHandle part = SpawnPart(0.0f);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    const uint32 slot = SlotOf(part);

    Meshes().UnregisterModel(m_Key.assetGuid);
    ExpectDeltaFrameOf(1u);

    EXPECT_EQ(SubmissionsOf(slot), 0u);
    EXPECT_EQ(RowOf(part).meshIndex, kNoRow) << "the freed mesh row can go to another mesh";
}

// The part keeps the handle of a mesh that is gone: it stops drawing, and the shadow it had is drawn again without it.
TEST_F(ExtractionMeshChangeTest, AnUnregisteredMeshTakesTheRowsAndTheShadowsOfItsPartsWithIt)
{
    const EntityHandle part = SpawnPart(0.0f);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    const uint32 slot = SlotOf(part);
    ASSERT_EQ(SubmissionsOf(slot), 1u);

    ASSERT_TRUE(Meshes().UnregisterSubmesh(m_Key));
    ExpectDeltaFrameOf(1u);

    EXPECT_EQ(SubmissionsOf(slot), 0u);
    EXPECT_EQ(RowOf(part).meshIndex, kNoRow) << "the freed mesh row can go to another mesh";
    EXPECT_EQ(m_Harness.rs.ReadShadowCasterChanges(m_Harness.worldId).Spheres.size(), 1u);
    const uint64 shadows = m_Harness.rs.ReadShadowCasterContentVersion(m_Harness.worldId);
    StepFrame();
    EXPECT_TRUE(m_Harness.rs.ReadShadowCasterChanges(m_Harness.worldId).Spheres.empty() ||
                m_Harness.rs.ReadShadowCasterContentVersion(m_Harness.worldId) == shadows)
        << "a part that waits for its mesh changes no shadow";
}

// The part waits for a mesh with content. Its old row is gone from the mesh table, and its old shadow with it.
TEST_F(ExtractionMeshChangeTest, AnEmptiedMeshTakesTheRowsAndTheShadowsOfItsPartsWithIt)
{
    const EntityHandle part = SpawnPart(0.0f);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());

    ASSERT_EQ(Meshes().RegisterSubmesh(m_Key, Mesh{}), m_Mesh);
    ExpectDeltaFrameOf(1u);
    EXPECT_EQ(RowOf(part).meshIndex, kNoRow) << "the freed mesh row can go to another mesh";
    EXPECT_EQ(m_Harness.rs.ReadShadowCasterChanges(m_Harness.worldId).Spheres.size(), 1u);

    ASSERT_EQ(Meshes().RegisterSubmesh(m_Key, TriangleMesh(3.0f)), m_Mesh);
    StepFrame();
    EXPECT_EQ(SubmissionsOf(SlotOf(part)), 1u);
    EXPECT_EQ(RowOf(part).meshIndex, Meshes().Find(m_Mesh)->gpuMeshIndex);
}

// The part names the new mesh, so a change of the old mesh does not reach it: it must not keep the row of the old mesh.
TEST_F(ExtractionMeshChangeTest, APartWithANewMeshThatWaitsLeavesTheOldMeshRow)
{
    const EntityHandle part = SpawnPart(0.0f);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    const MeshGPUHandle next = Meshes().RegisterSubmesh({FixedGuid(0x39), 0}, TriangleMesh(2.0f));
    ASSERT_NE(RegisterMaterialWithoutPipeline(m_Harness, FixedGuid(0x7D)), nullptr);

    MeshRenderer* const renderer = m_Harness.world->GetComponentForWrite<MeshRenderer>(part);
    renderer->meshGpuHandleId = static_cast<uint64>(next);
    renderer->materialAssetGuid.Set(FixedGuid(0x7D));
    StepFrame();
    ASSERT_EQ(m_Harness.Stats().PendingPipeline, 1u);
    EXPECT_EQ(m_Harness.rs.ReadShadowCasterChanges(m_Harness.worldId).Spheres.size(), 1u) << "the old shadow stays";

    ASSERT_TRUE(Meshes().UnregisterSubmesh(m_Key));
    StepFrame();
    EXPECT_EQ(RowOf(part).meshIndex, kNoRow) << "the freed mesh row can go to another mesh";
}

TEST_F(ExtractionMeshChangeTest, APartThatLosesItsMaterialLeavesTheSceneWithItsShadow)
{
    const EntityHandle part = SpawnPart(0.0f);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    ASSERT_NE(RowOf(part).meshIndex, kNoRow);

    m_Harness.world->GetComponentForWrite<MeshRenderer>(part)->materialAssetGuid.Set(GUID::Null());
    StepFrame();
    EXPECT_EQ(m_Harness.Stats().DeltaFrame, 1u);
    EXPECT_EQ(SubmissionsOf(SlotOf(part)), 0u);
    EXPECT_EQ(RowOf(part).meshIndex, kNoRow) << "the row stays in the scene";
    EXPECT_EQ(m_Harness.rs.ReadShadowCasterChanges(m_Harness.worldId).Spheres.size(), 1u)
        << "nothing names its old shadow";
}

// A row that was cleared holds no pose: the part comes back with no motion, and names its shadow where it stands.
TEST_F(ExtractionMeshChangeTest, APartThatDrawsAgainStartsAsANewRow)
{
    const EntityHandle part = SpawnPart(7.0f);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    const GUID material = m_Harness.materialGuid;
    m_Harness.world->GetComponentForWrite<MeshRenderer>(part)->materialAssetGuid.Set(GUID::Null());
    StepFrame();
    m_Harness.world->GetComponentForWrite<MeshRenderer>(part)->materialAssetGuid.Set(material);
    StepFrame();

    const GPUInstance& row = RowOf(part);
    ASSERT_NE(row.meshIndex, kNoRow);
    EXPECT_FLOAT_EQ(row.transform.Data()[12], 7.0f);
    EXPECT_EQ(std::memcmp(row.prevTransform.Data(), row.transform.Data(), sizeof(float) * 16u), 0);
    const ShadowCasterChangeSet changes = m_Harness.rs.ReadShadowCasterChanges(m_Harness.worldId);
    ASSERT_EQ(changes.Spheres.size(), 1u);
    EXPECT_DOUBLE_EQ(changes.Spheres[0].Center.X, 7.0) << "the sphere reaches from the origin to the part";
}

// A part with no material of its own draws the material that its model gives the mesh.
TEST_F(ExtractionMeshChangeTest, AChangedFollowMaterialReachesTheRowsOfItsMeshAlone)
{
    const auto keepMaterial = [this](const GUID& material)
    {
        auto state = std::make_shared<ModelMaterialState>();
        state->FollowMaterials = {material};
        Meshes().KeepModelMaterials(m_Key.assetGuid, state);
    };
    keepMaterial(m_Harness.materialGuid);
    MeshRenderer renderer = RendererOf(m_Mesh);
    renderer.materialAssetGuid.Set(GUID::Null());
    const EntityHandle part = m_Harness.world->CreateHandle(MakeTransformAt(0.0f, 0.0f, 0.0f), renderer);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    ASSERT_EQ(SubmissionsOf(SlotOf(part)), 1u);

    keepMaterial(GUID::Null());
    ExpectDeltaFrameOf(1u);
    EXPECT_EQ(SubmissionsOf(SlotOf(part)), 0u);

    keepMaterial(m_Harness.materialGuid);
    ExpectDeltaFrameOf(1u);
    EXPECT_EQ(SubmissionsOf(SlotOf(part)), 1u);
}

// The row of a part under an override draws a derived row, and the change names the part's own mesh.
TEST_F(ExtractionMeshChangeTest, AReplacedMeshReachesAPartWhoseRowDrawsADerivedRow)
{
    const EntityHandle part = SpawnPart(0.0f);
    MeshGPURowOverride far;
    far.FarTerms = 0x4E003C00u;
    const MeshGPUHandle derived = Meshes().AcquireDerivedRow(m_Mesh, far);
    ASSERT_TRUE(derived.IsValid());
    InstanceRowOverrides overrides;
    overrides.Assign({{part, derived, Mathematics::Vector3(0.0f, 3.0f, 0.0f), 6.0f, -1.5f}});
    m_Harness.world->SetSingleton(InstanceRowOverridesState{&overrides});
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
    ASSERT_EQ(RowOf(part).meshIndex, Meshes().Find(derived)->gpuMeshIndex);

    ASSERT_EQ(Meshes().RegisterSubmesh(m_Key, TriangleMesh(3.0f)), m_Mesh);
    ExpectDeltaFrameOf(1u);
    EXPECT_TRUE(DrawsTheLastUpload(part));
    EXPECT_EQ(RowOf(part).meshIndex, Meshes().Find(derived)->gpuMeshIndex);
    Meshes().ReleaseDerivedRow(derived);
}

// Each world reads the changes for itself: the first reader does not take them from the second.
TEST_F(ExtractionMeshChangeTest, AReplacedMeshReachesEveryWorldThatDrawsIt)
{
    const EntityHandle part = SpawnPart(0.0f);
    World second;
    second.EnableComponentDirtyFeed(GetComponentTypeId<WorldTransform>());
    ViewRegistry& views = m_Harness.rs.Views();
    const ViewId view = views.AllocateView("SecondWorldView", m_Harness.cameraId);
    views.SetViewWorldId(view, second.GetWorldId());
    views.SetViewRenderLayerMask(view, Rendering::RenderLayerMask::Default());
    TransformHierarchySystem hierarchy;
    RenderExtractionSystem extraction(&m_Harness.rs);
    const EntityHandle other = second.CreateHandle(MakeTransformAt(1.0f, 0.0f, 0.0f), RendererOf(m_Mesh));
    const auto stepBoth = [&]
    {
        m_Harness.StepFrame();
        second.ProcessCommands();
        hierarchy.Update(second, kDt);
        extraction.Update(second, kDt);
        second.SwapComponentDirtyFeed();
    };
    for (int frame = 0; frame < 6; ++frame)
        stepBoth();
    ASSERT_EQ(m_Harness.Stats().FastFrame, 1u);
    ASSERT_EQ(extraction.GetStats().FastFrame, 1u);

    ASSERT_EQ(Meshes().RegisterSubmesh(m_Key, TriangleMesh(3.0f)), m_Mesh);
    stepBoth();
    EXPECT_TRUE(DrawsTheLastUpload(part));
    EXPECT_EQ(second.GetComponent<MeshGPUData>(other)->LastMeshUploadSequence, Meshes().Find(m_Mesh)->uploadSeq);
    EXPECT_EQ(extraction.GetStats().DeltaPreparedCount, 1u);
}

// The draw builder keeps the batch keys of the other parts while meshes come and are replaced.
TEST_F(ExtractionMeshChangeTest, NewAndReplacedMeshesKeepTheBatchKeysOfTheOtherParts)
{
    SpawnPart(0.0f);
    const auto stepDrawnFrame = [this]
    {
        m_Harness.rs.BeginWorldDrawFrame();
        m_Harness.StepFrame();
        m_Harness.rs.BuildWorldBatchKeys();
        return m_Harness.rs.GetWorldDrawBuilder().GetWorkCounts();
    };
    for (int frame = 0; frame < 6; ++frame)
        stepDrawnFrame();
    ASSERT_EQ(m_Harness.Stats().FastFrame, 1u);
    const auto settled = stepDrawnFrame();

    ASSERT_TRUE(Meshes().RegisterSubmesh({FixedGuid(0x3B), 0}, TriangleMesh(2.0f)).IsValid());
    EXPECT_EQ(stepDrawnFrame().FullBuilds, settled.FullBuilds) << "a new mesh";
    MeshGPURowOverride far;
    far.FarTerms = 0x4E003C00u;
    const MeshGPUHandle derived = Meshes().AcquireDerivedRow(m_Mesh, far);
    ASSERT_TRUE(derived.IsValid());
    EXPECT_EQ(stepDrawnFrame().FullBuilds, settled.FullBuilds) << "a new derived row";
    ASSERT_EQ(Meshes().RegisterSubmesh(m_Key, TriangleMesh(3.0f)), m_Mesh);
    const auto replaced = stepDrawnFrame();
    EXPECT_EQ(replaced.FullBuilds, settled.FullBuilds) << "a replaced mesh with a derived row";
    EXPECT_LE(replaced.RecordsVisited - settled.RecordsVisited, 2u) << "the erased and the added record of its part";
    Meshes().ReleaseDerivedRow(derived);
    EXPECT_EQ(stepDrawnFrame().FullBuilds, settled.FullBuilds + 1u) << "positive control: a mesh row that went";
}

// More changes than the registry keeps: any mesh can have changed, so every record is read and every shadow drawn.
TEST_F(ExtractionMeshChangeTest, MoreMeshChangesThanTheRegistryKeepsReadEveryRecord)
{
    const EntityHandle part = SpawnPart(0.0f);
    ASSERT_TRUE(m_Harness.PrimeToFastPath());

    ASSERT_EQ(Meshes().RegisterSubmesh(m_Key, TriangleMesh(3.0f)), m_Mesh);
    const MeshGPUKey unrelated{FixedGuid(0x39), 0};
    for (uint64 change = 0; change <= MeshGPURegistry::kRetainedChanges; ++change)
        Meshes().RegisterSubmesh(unrelated, TriangleMesh(1.0f + 0.01f * static_cast<float>(change)));
    StepFrame();

    EXPECT_NE(m_Harness.Stats().EscalationReasonBits & RenderExtractionSystem::kEscalationMeshReload, 0u);
    EXPECT_EQ(m_Harness.Stats().DeltaFrame, 0u);
    EXPECT_EQ(m_Harness.Stats().UnboundedCasterCauseBits, RenderExtractionSystem::kUnboundedMeshReload);
    EXPECT_TRUE(DrawsTheLastUpload(part));
    ASSERT_TRUE(m_Harness.PrimeToFastPath());
}
} // namespace GameEngine::Testing::ExtractionFastPath
