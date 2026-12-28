// MorphTargetSystem draws a part that holds a blend shape from a moved copy of its mesh. The copy leads to the material
// of the part's model in the color, depth and shadow passes. A new weight changes only the vertices of the copy, so it
// costs the row of that part and not a read of the scene.

#include <gtest/gtest.h>

#include "ECSModules/Rendering/Systems/MorphTargetSystem.h"
#include "ECSModules/Rendering/Systems/RecentlyChangedCasters.h"
#include "Engine/Rendering/CascadeShadowCache.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/WorldDrawBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshGPUData.h"
#include "Components/Rendering/MorphTargetWeights.h"

#include "ExtractionHarness.h"
#include "Memory/AllocationCountScope.h"

#include <array>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace GameEngine::Testing::ExtractionFastPath
{
namespace
{

using KeySpan = WorldDrawBuilder::KeySpan;

Mesh MakeCubeWithBlendShape()
{
    Mesh mesh = PrimitiveGenerator::GenerateCube();
    MorphTarget raise{};
    raise.Name = "raise";
    raise.VertexIndices = {0u};
    raise.PositionDeltas = {0.0f, 2.0f, 0.0f};
    mesh.MorphTargets.push_back(std::move(raise));

    // Each corner of the cube has three vertices, so the box holds while one of them moves inward.
    MorphTarget dent{};
    dent.Name = "dent";
    dent.VertexIndices = {0u};
    dent.PositionDeltas = {-0.5f * mesh.Vertices[0].Position[0], -0.5f * mesh.Vertices[0].Position[1],
                           -0.5f * mesh.Vertices[0].Position[2]};
    mesh.MorphTargets.push_back(std::move(dent));
    return mesh;
}

constexpr uint32 kRaiseTarget = 0u;
constexpr uint32 kDentTarget = 1u;

// A kept shadow layer and its static layer, whose footprint of 20 m by 20 m has its middle at `center`.
struct KeptCascade
{
    KeptCascade(const Mathematics::Vector2& center, uint64 worldId)
    {
        constexpr float kInverseHalfSize = 0.1f;
        In.LightVP = Mathematics::Matrix4x4::Identity();
        In.LightVP.Data()[0] = In.LightVP.Data()[5] = kInverseHalfSize;
        In.LightVP.Data()[10] = 0.01f;
        In.LightVP.Data()[12] = -center.x * kInverseHalfSize;
        In.LightVP.Data()[13] = -center.y * kInverseHalfSize;
        In.Resolution = 2048u; // the reach test adds a border of two texels
        In.PhysicalId = 1u;
        In.WorldId = worldId;
    }

    void Frame(const ShadowCasterChangeSet& changes)
    {
        constexpr uint32 kView = 1u;
        constexpr uint32 kSlot = CascadeShadowCache::kDepthSlotBase;
        const auto epochs = Cache.TrackCasterChanges(kView, kSlot, In, changes, {});
        StaticChanges += epochs.Static != In.StaticCasterEpoch ? 1u : 0u;
        In.CasterEpoch = epochs.Content;
        In.DeformationEpoch = epochs.Deformation;
        In.StaticCasterEpoch = epochs.Static;
        if (Cache.Evaluate(kView, kSlot, ++Stamp, In, true, false).Skip)
            return;
        Cache.OnRendered(kView, kSlot, In);
        ++Draws;
    }

    CascadeShadowCache Cache;
    CascadeRenderInputs In;
    uint64 Stamp = 0u;
    uint32 Draws = 0u;         // how often the live layer was drawn
    uint32 StaticChanges = 0u; // how often a static layer of this footprint became stale
};

// One part of a model with a blend shape, in the extraction harness. The part has no material of its own.
class MorphFollowMaterialTest : public ExtractionFastPathTest
{
protected:
    void SetUp() override
    {
        ExtractionFastPathTest::SetUp();
        if (IsSkipped())
            return;
        ASSERT_TRUE(m_Harness.Initialize(m_Device, true));
        m_OtherMaterial = RegisterMaterial(FixedGuid(0x33), 1u);
        ASSERT_NE(m_OtherMaterial, nullptr);

        m_Model.SetMeshesForTest({MakeCubeWithBlendShape()});
        RegisterModel(m_Harness.material);
        m_Morph.emplace(&m_Harness.rs);
        m_Morph->SetModelResolverForTest([this](const GUID& guid)
                                         { return guid == m_Model.GetGUID() ? &m_Model : nullptr; });

        ECS::Entity part = m_Harness.world->Create();
        part.Set(MakeTransformAt(0.0f, 0.0f, 0.0f));
        MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(m_Model.GetGUID());
        renderer.RenderLayers = Rendering::RenderLayerMask::Default();
        part.Set(renderer);
        part.Set(MorphTargetWeights{});
        part.Set(LocalBounds{});
        m_Harness.world->ProcessCommands();
        m_Part = part.GetHandle();
    }

    Material* RegisterMaterial(const GUID& guid, uint32 materialIndex)
    {
        MaterialDocument document{};
        document.materialName = "OtherMaterial";
        document.lightingModel = "StandardPBR";
        document.surfaceShader = "surfaces/standard_surface.glsl";
        Material* material = m_Harness.rs.Materials().Registry().Register(guid, document);
        if (!material)
            return nullptr;
        Material::TestFactory::SetGraphicsPipelineId(*material, Rendering::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(*material, materialIndex);
        return material;
    }

    MeshGPURegistry& Meshes() { return m_Harness.rs.GetMeshGPURegistry(); }

    void SetModelMaterial(const Material* material)
    {
        auto state = std::make_shared<ModelMaterialState>();
        state->FollowMaterials = {material->GetGuid()};
        Meshes().KeepModelMaterials(m_Model.GetGUID(), state);
    }

    void RegisterModel(const Material* material)
    {
        ASSERT_EQ(Meshes().RegisterModelMeshes(m_Model.GetGUID(), m_Model).size(), 1u);
        SetModelMaterial(material);
    }

    void HoldShape(float weight, uint32 target = kRaiseTarget)
    {
        m_Harness.world->GetComponentForWrite<MorphTargetWeights>(m_Part)->weights[target] = weight;
    }

    void StepFrame()
    {
        m_Harness.StepFrame([this]
                            { m_Morph->Update(*m_Harness.world, kDt); });
    }

    // A frame of the scene view: the extraction submits its records and the draw builder makes the batch keys.
    void StepDrawnFrame()
    {
        m_Harness.rs.BeginWorldDrawFrame();
        StepFrame();
        m_Harness.rs.BuildWorldBatchKeys();
    }

    // Holds `target` at 0.5 beside `otherParts` parts of another mesh, until frames change nothing.
    void HoldShapeInAScene(uint32 target, uint32 otherParts)
    {
        for (uint32 i = 0; i < otherParts; ++i)
            m_Harness.SpawnRenderable(static_cast<float>(i), 10.0f, 0.0f);
        HoldShape(0.5f, target);
        for (int frame = 0; frame < 6; ++frame)
            StepDrawnFrame();
        ASSERT_EQ(m_Harness.Stats().FastFrame, 1u) << "positive control: a held shape reaches the steady lane";
        ASSERT_NE(DrawnMesh(), SourceMesh()) << "positive control: the part draws its copy";
    }

    // The row of the part holds the vertices that the registry uploaded last, and the frame names the part alone as the
    // caster that changed.
    void ExpectOnlyThePartChanged()
    {
        const RenderExtractionStats& stats = m_Harness.Stats();
        EXPECT_EQ(stats.EscalationReasonBits & RenderExtractionSystem::kEscalationMeshReload, 0u);
        EXPECT_EQ(stats.DeltaFrame, 1u) << "reason bits " << stats.EscalationReasonBits;
        EXPECT_EQ(stats.RebuildCount, 1u);
        EXPECT_EQ(stats.SkippedCount, 0u) << "records read that did not change";
        EXPECT_EQ(stats.UnboundedCasterCauseBits, 0u) << "every shadow layer redraws";
        EXPECT_EQ(stats.MovedStaticCasterCount + stats.MovedDynamicCasterCount, 1u);
        const MeshGPUEntry& copy = *Meshes().Find(DrawnMesh());
        EXPECT_EQ(m_Harness.world->GetComponent<MeshGPUData>(m_Part)->LastMeshUploadSequence, copy.uploadSeq);
        const Rendering::GPUMesh& meshRow = m_Harness.rs.GetGPUScene()->GetMeshes()[copy.gpuMeshIndex];
        EXPECT_EQ(meshRow.vertexOffset, copy.vertexOffset) << "the draw reads the old vertices";
        EXPECT_EQ(meshRow.lodIndexOffset[0], copy.firstIndex) << "the draw reads the old indices";
    }

    // The stamp tells the light probes that the row shows another shape.
    uint32 PartContinuityStamp()
    {
        return m_Harness.rs.GetGPUScene()->GetInstanceContinuityStamp(
            m_Harness.world->GetComponent<MeshGPUData>(m_Part)->instanceIndex);
    }

    MeshGPUHandle SourceMesh() { return Meshes().FindHandle({m_Model.GetGUID(), 0}); }

    // Registers `mesh` as a copy of the model's mesh with other vertices.
    MeshGPUHandle RegisterCopy(const Rendering::MeshGPUKey& key, const Mesh& mesh)
    {
        return Meshes().RegisterMorphedSubmesh(key, mesh, SourceMesh(), ComputeMeshContentHash(m_Model.GetMesh(0)));
    }

    MeshGPUHandle DrawnMesh() const { return DrawnMesh(m_Part); }

    MeshGPUHandle DrawnMesh(ECS::EntityHandle part) const
    {
        return MeshGPUHandle(m_Harness.world->GetComponent<MeshRenderer>(part)->meshGpuHandleId);
    }

    // The culls read the box of the part.
    bool TheBoxIsThatOfTheDrawnMesh()
    {
        const auto& box = m_Harness.world->GetComponent<LocalBounds>(m_Part)->Box;
        return std::memcmp(&box, &Meshes().Find(DrawnMesh())->bounds, sizeof(box)) == 0;
    }

    // Another part of the same mesh, with the renderer and the weights that the first part has now.
    ECS::EntityHandle SpawnCopyOfThePart()
    {
        ECS::Entity copied = m_Harness.world->Create();
        copied.Set(MakeTransformAt(5.0f, 0.0f, 0.0f));
        copied.Set(*m_Harness.world->GetComponent<MeshRenderer>(m_Part));
        copied.Set(*m_Harness.world->GetComponent<MorphTargetWeights>(m_Part));
        copied.Set(LocalBounds{});
        m_Harness.world->ProcessCommands();
        return copied.GetHandle();
    }

    // The part is the one draw of the color pass, the depth prepass and the shadow passes, and its scene row, which the
    // shadow culls and the ray scene read, names the same mesh and material.
    void ExpectDrawnInEveryPass(const Material* material)
    {
        m_Harness.rs.BeginWorldDrawFrame();
        m_Harness.rs.SubmitWorldSubmissions(m_Harness.extraction->GetSubmissionsForTest());
        m_Harness.rs.BuildWorldBatchKeys();
        for (const auto& [span, pass] : {std::pair{KeySpan::OpaqueColor, "color"},
                                         std::pair{KeySpan::OccluderDepth, "depth prepass"},
                                         std::pair{KeySpan::CasterDepth, "shadow"}})
        {
            SCOPED_TRACE(pass);
            const auto keys = m_Harness.rs.GetWorldDrawBuilder().GetBatchKeys(m_Harness.viewId, span);
            ASSERT_EQ(keys.size(), 1u);
            EXPECT_EQ(keys[0].mesh, DrawnMesh());
            EXPECT_EQ(keys[0].material, material);
        }

        const uint32 row = m_Harness.world->GetComponent<MeshGPUData>(m_Part)->instanceIndex;
        const auto& rows = m_Harness.rs.GetGPUScene()->GetInstances();
        ASSERT_LT(row, rows.size());
        EXPECT_EQ(rows[row].meshIndex, Meshes().Find(DrawnMesh())->gpuMeshIndex);
        EXPECT_EQ(rows[row].materialIndex, material->GetGpuSceneMaterialIndex());
        EXPECT_NE(rows[row].flags & Rendering::kInstanceFlagCastsShadows, 0u);
    }

    ExtractionHarness m_Harness;
    ModelAsset m_Model{FixedGuid(0x44), std::filesystem::path("Synthetic://ShapedPart")};
    std::optional<MorphTargetSystem> m_Morph;
    Material* m_OtherMaterial = nullptr;
    ECS::EntityHandle m_Part;
};

} // namespace

TEST_F(MorphFollowMaterialTest, APartThatHoldsABlendShapeDrawsTheMaterialOfItsModel)
{
    StepFrame();
    ASSERT_EQ(DrawnMesh(), SourceMesh());
    ExpectDrawnInEveryPass(m_Harness.material);

    HoldShape(0.5f);
    StepFrame();
    const MeshGPUHandle copy = DrawnMesh();
    ASSERT_NE(copy, SourceMesh()) << "the part draws the mesh without the shape";
    ExpectDrawnInEveryPass(m_Harness.material);

    HoldShape(0.0f);
    StepFrame();
    ASSERT_EQ(DrawnMesh(), SourceMesh());
    EXPECT_EQ(Meshes().Find(copy), nullptr) << "a part at rest keeps the memory of its copy";
    ExpectDrawnInEveryPass(m_Harness.material);
}

TEST_F(MorphFollowMaterialTest, ADestroyedPartLeavesNoCopy)
{
    HoldShape(0.5f);
    StepFrame();
    const MeshGPUHandle copy = DrawnMesh();
    ASSERT_NE(Meshes().Find(copy), nullptr);

    ECS::Entity(m_Harness.world.get(), m_Part).Destroy();
    m_Harness.world->ProcessCommands();
    m_Morph->Update(*m_Harness.world, kDt);
    EXPECT_EQ(Meshes().Find(copy), nullptr);
}

// A reload or an edit of the model's material slots gives the model another material while the shape stays held.
TEST_F(MorphFollowMaterialTest, AHeldBlendShapeFollowsAChangeOfItsModelsMaterial)
{
    HoldShape(0.5f);
    StepFrame();
    const MeshGPUHandle copy = DrawnMesh();
    ASSERT_NE(copy, SourceMesh());

    SetModelMaterial(m_OtherMaterial);
    StepFrame();
    EXPECT_EQ(DrawnMesh(), copy) << "a change of the material made the copy again";
    ExpectDrawnInEveryPass(m_OtherMaterial);

    HoldShape(0.0f);
    StepFrame();
    ExpectDrawnInEveryPass(m_OtherMaterial);
}

TEST_F(MorphFollowMaterialTest, AHeldBlendShapeReturnsToItsModelsMaterialWhenItsOwnIsCleared)
{
    HoldShape(0.5f);
    m_Harness.world->GetComponentForWrite<MeshRenderer>(m_Part)->materialAssetGuid.Set(m_OtherMaterial->GetGuid());
    StepFrame();
    ExpectDrawnInEveryPass(m_OtherMaterial);

    m_Harness.world->GetComponentForWrite<MeshRenderer>(m_Part)->materialAssetGuid.Clear();
    StepFrame();
    ExpectDrawnInEveryPass(m_Harness.material);
}

// A steady frame reads the part again in the always-refresh subset, not in the full lane that drew it first.
TEST_F(MorphFollowMaterialTest, APartThatHoldsABlendShapeMovesOnASteadyFrame)
{
    HoldShape(0.5f);
    StepFrame();
    ASSERT_TRUE(m_Harness.PrimeToFastPath());

    *m_Harness.world->GetComponentForWrite<Transform>(m_Part) = MakeTransformAt(0.0f, 5.0f, 0.0f);
    StepFrame();
    ASSERT_EQ(m_Harness.Stats().FastFrame, 1u) << "positive control: a move alone stays on the fast lane";
    const uint32 row = m_Harness.world->GetComponent<MeshGPUData>(m_Part)->instanceIndex;
    const auto& rows = m_Harness.rs.GetGPUScene()->GetInstances();
    ASSERT_LT(row, rows.size());
    EXPECT_FLOAT_EQ(rows[row].transform.Data()[13], 5.0f);
    ExpectDrawnInEveryPass(m_Harness.material);
}

// The model leaves the registry and comes back while the shape stays held: its mesh has another handle.
TEST_F(MorphFollowMaterialTest, AHeldBlendShapeFollowsItsModelWhenTheModelIsRegisteredAgain)
{
    HoldShape(0.5f);
    StepFrame();
    const MeshGPUHandle firstSource = SourceMesh();

    Meshes().UnregisterModel(m_Model.GetGUID());
    RegisterModel(m_OtherMaterial);
    ASSERT_NE(SourceMesh(), firstSource);
    StepFrame();
    ASSERT_NE(DrawnMesh(), SourceMesh());
    ExpectDrawnInEveryPass(m_OtherMaterial);
}

TEST_F(MorphFollowMaterialTest, AWeightChangeCostsTheRowOfItsPartInALargeScene)
{
    ASSERT_NO_FATAL_FAILURE(HoldShapeInAScene(kRaiseTarget, 500u));
    const MeshGPUHandle copy = DrawnMesh();
    const uint64 uploadBefore = Meshes().Find(copy)->uploadSeq;
    const auto workBefore = m_Harness.rs.GetWorldDrawBuilder().GetWorkCounts();

    HoldShape(0.6f);
    StepDrawnFrame();

    EXPECT_EQ(DrawnMesh(), copy) << "the weight change gave the part another mesh";
    ASSERT_NE(Meshes().Find(DrawnMesh())->uploadSeq, uploadBefore) << "positive control: the vertices changed";
    ExpectOnlyThePartChanged();
    const auto workAfter = m_Harness.rs.GetWorldDrawBuilder().GetWorkCounts();
    EXPECT_EQ(workAfter.FullBuilds, workBefore.FullBuilds);
    EXPECT_LE(workAfter.RecordsVisited - workBefore.RecordsVisited, 2u) << "the erased and the added record";
}

// The box does not change, so no write of the bounds leads the extraction to the row.
TEST_F(MorphFollowMaterialTest, AWeightChangeInsideTheBoxOfItsPartStillReachesTheRow)
{
    ASSERT_NO_FATAL_FAILURE(HoldShapeInAScene(kDentTarget, 0u));
    const auto boxBefore = m_Harness.world->GetComponent<LocalBounds>(m_Part)->Box;
    const uint64 uploadBefore = Meshes().Find(DrawnMesh())->uploadSeq;
    const uint32 continuityBefore = PartContinuityStamp();

    HoldShape(0.6f, kDentTarget);
    StepDrawnFrame();

    const auto boxAfter = m_Harness.world->GetComponent<LocalBounds>(m_Part)->Box;
    ASSERT_EQ(std::memcmp(&boxAfter, &boxBefore, sizeof(boxAfter)), 0) << "positive control: the box holds";
    ASSERT_NE(Meshes().Find(DrawnMesh())->uploadSeq, uploadBefore) << "positive control: the vertices changed";
    ExpectOnlyThePartChanged();
    EXPECT_EQ(PartContinuityStamp(), continuityBefore + 1u);
}

// A part that was still for long draws in the static layers. A new shape in the same box makes the layers that hold the
// part stale once. A layer that the part does not reach keeps its image.
TEST_F(MorphFollowMaterialTest, AWeightChangeRedrawsTheShadowLayersOfItsPartAlone)
{
    constexpr float kFarFromThePart = 1000.0f;
    ASSERT_NO_FATAL_FAILURE(HoldShapeInAScene(kDentTarget, 0u));
    KeptCascade partLayer({0.0f, 0.0f}, m_Harness.worldId);
    KeptCascade otherLayer({kFarFromThePart, 0.0f}, m_Harness.worldId);
    const auto drawLayers = [&](uint32 frames)
    {
        for (uint32 frame = 0u; frame < frames; ++frame)
        {
            StepDrawnFrame();
            const ShadowCasterChangeSet changes = m_Harness.rs.ReadShadowCasterChanges(m_Harness.worldId);
            partLayer.Frame(changes);
            otherLayer.Frame(changes);
        }
    };
    drawLayers(2u * RecentlyChangedCasters::kJoinIntervalFrames);
    const uint32 slot = m_Harness.world->GetComponent<MeshGPUData>(m_Part)->instanceIndex;
    const auto partFlags = [&] { return m_Harness.rs.GetGPUScene()->GetInstances()[slot].flags; };
    ASSERT_EQ(partFlags() & Rendering::kInstanceFlagShadowDynamic, 0u) << "positive control: the static layers hold it";
    const KeptCascade partBefore = partLayer;
    const KeptCascade otherBefore = otherLayer;
    drawLayers(4u);
    ASSERT_EQ(partLayer.Draws, partBefore.Draws) << "positive control: the layer is kept while the shape holds";

    HoldShape(0.6f, kDentTarget);
    drawLayers(4u);

    EXPECT_NE(partFlags() & Rendering::kInstanceFlagShadowDynamic, 0u);
    EXPECT_EQ(partLayer.Draws, partBefore.Draws + 1u);
    EXPECT_EQ(partLayer.StaticChanges, partBefore.StaticChanges + 1u);
    EXPECT_EQ(otherLayer.Draws, otherBefore.Draws);
    EXPECT_EQ(otherLayer.StaticChanges, otherBefore.StaticChanges);
}

// A shape that makes the box of its part larger or smaller can take the part into a shadow layer and out of it. The
// culls read the box of the part, so it follows the mesh that the part draws.
TEST_F(MorphFollowMaterialTest, AShapeThatEntersOrLeavesAShadowLayerDrawsThatLayerOnce)
{
    ASSERT_NO_FATAL_FAILURE(HoldShapeInAScene(kRaiseTarget, 0u));
    KeptCascade layerAbove({0.0f, 17.0f}, m_Harness.worldId); // from 7 m to 27 m above the part
    const auto drawsAfter = [&](float weight)
    {
        const uint32 drawsBefore = layerAbove.Draws;
        HoldShape(weight);
        for (uint32 frame = 0u; frame < 4u; ++frame)
        {
            StepDrawnFrame();
            layerAbove.Frame(m_Harness.rs.ReadShadowCasterChanges(m_Harness.worldId));
        }
        const auto& box = m_Harness.world->GetComponent<LocalBounds>(m_Part)->Box;
        EXPECT_EQ(std::memcmp(&box, &Meshes().Find(DrawnMesh())->bounds, sizeof(box)), 0) << "weight " << weight;
        return layerAbove.Draws - drawsBefore;
    };
    drawsAfter(0.5f);
    EXPECT_EQ(drawsAfter(0.6f), 0u) << "positive control: the layer does not hold a low shape";
    EXPECT_EQ(drawsAfter(8.0f), 1u) << "the shape rises 16 m into the layer";
    EXPECT_EQ(drawsAfter(0.6f), 1u) << "the shape leaves the layer";
    EXPECT_EQ(drawsAfter(0.5f), 0u);
}

// The GPU can still read the vertices of the frames before. Each new shape writes them to a range that none of those
// frames draws. No shape writes the indices: each one draws the range of the model.
TEST_F(MorphFollowMaterialTest, ANewShapeTakesNoRangeThatAFrameInFlightDraws)
{
    constexpr uint32 kFrames = 24u;
    constexpr uint32 kReadableFrames = Rendering::IDevice::kMaxSupportedFramesInFlight;
    using Range = std::array<uint64, 2>;
    std::vector<Range> drawnVertices;
    for (uint32 frame = 1u; frame <= kFrames; ++frame)
    {
        Meshes().BeginFrame(frame);
        HoldShape(0.1f + 0.01f * static_cast<float>(frame));
        StepFrame();
        const MeshGPUEntry& copy = *Meshes().Find(DrawnMesh());
        const MeshGPUEntry& model = *Meshes().Find(SourceMesh());
        EXPECT_EQ((Range{copy.indexPoolIndex, copy.indexSubAlloc.Offset}),
                  (Range{model.indexPoolIndex, model.indexSubAlloc.Offset}))
            << "frame " << frame;
        drawnVertices.push_back(Range{copy.corePoolIndex, copy.coreSubAlloc.Offset});
        for (uint32 back = 1u; back <= kReadableFrames && back < frame; ++back)
            EXPECT_NE(drawnVertices.back(), drawnVertices[frame - 1u - back])
                << "frame " << frame << ", " << back << " back";
    }
    const std::set<Range> vertexRanges(drawnVertices.begin(), drawnVertices.end());
    EXPECT_LT(vertexRanges.size(), kFrames) << "positive control: a range is used again when no frame reads it";
}

// A track that holds a shape writes the same weight in each frame and changes no vertex.
TEST_F(MorphFollowMaterialTest, AnEqualWeightWrittenAgainUploadsNothing)
{
    ASSERT_NO_FATAL_FAILURE(HoldShapeInAScene(kRaiseTarget, 0u));
    const uint64 contentBefore = Meshes().GetContentRevision();

    HoldShape(0.5f);
    StepDrawnFrame();

    EXPECT_EQ(Meshes().GetContentRevision(), contentBefore);
    EXPECT_EQ(m_Harness.Stats().FastFrame, 1u) << "reason bits " << m_Harness.Stats().EscalationReasonBits;
}

// An import in place keeps the handle of the mesh, and no weight changes. The held copy takes the new vertices, and it
// takes new deltas of the shape alone.
TEST_F(MorphFollowMaterialTest, AHeldBlendShapeFollowsAnImportOfItsModelInPlace)
{
    ASSERT_NO_FATAL_FAILURE(HoldShapeInAScene(kRaiseTarget, 0u));
    const MeshGPUHandle copy = DrawnMesh();
    const MeshGPUHandle source = SourceMesh();
    Mesh mesh = MakeCubeWithBlendShape();
    const auto importAgain = [&]
    {
        m_Model.SetMeshesForTest({mesh});
        Meshes().ReloadModelMeshes(m_Model.GetGUID(), m_Model);
        ASSERT_EQ(SourceMesh(), source) << "premise: the import keeps the handle of the mesh";
        StepDrawnFrame();
        EXPECT_EQ(DrawnMesh(), copy);
        const float weights[] = {0.5f, 0.0f};
        const MeshGPUHandle expected = RegisterCopy({FixedGuid(0x56), 0}, CreateMorphedMesh(mesh, weights, 2u));
        EXPECT_EQ(Meshes().Find(copy)->contentHash, Meshes().Find(expected)->contentHash);
        const uint64 contentAfter = Meshes().GetContentRevision();
        StepDrawnFrame();
        EXPECT_EQ(Meshes().GetContentRevision(), contentAfter) << "the copy is made once";
    };
    {
        SCOPED_TRACE("other vertices");
        mesh.Vertices[1].Position[0] += 0.25f;
        importAgain();
    }
    {
        SCOPED_TRACE("other deltas");
        mesh.MorphTargets[kRaiseTarget].PositionDeltas[1] = 3.0f;
        importAgain();
    }
}

// A failed upload gives a valid handle with an empty entry. The part must not stay invisible until a weight changes.
TEST_F(MorphFollowMaterialTest, ACopyWithoutAnUploadIsMadeAgainInTheNextFrame)
{
    ASSERT_NO_FATAL_FAILURE(HoldShapeInAScene(kRaiseTarget, 0u));
    const uint64 content = Meshes().Find(DrawnMesh())->contentHash;
    const GUID copy = GUID::FromBytes(m_Harness.world->GetComponent<MorphTargetWeights>(m_Part)->runtimeModelGuid);
    RegisterCopy({copy, 0}, Mesh{});
    ASSERT_EQ(Meshes().Find(DrawnMesh())->contentHash, 0u) << "premise: the copy is empty under its handle";

    StepDrawnFrame();
    EXPECT_EQ(Meshes().Find(DrawnMesh())->contentHash, content);
    EXPECT_EQ(m_Harness.extraction->GetSubmissionsForTest().size(), 1u);
}

TEST_F(MorphFollowMaterialTest, APartThatHoldsABlendShapeAtRestAllocatesNothing)
{
    ASSERT_NO_FATAL_FAILURE(HoldShapeInAScene(kRaiseTarget, 0u));
    const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    m_Morph->Update(*m_Harness.world, kDt);
    EXPECT_EQ(allocations.Count(), 0u);
}

// A part that is copied with its components names the mesh of the first part. It must not draw that mesh, which follows
// the weights of the first part.
TEST_F(MorphFollowMaterialTest, ACopiedPartThatHoldsABlendShapeGetsAMeshOfItsOwn)
{
    ASSERT_NO_FATAL_FAILURE(HoldShapeInAScene(kRaiseTarget, 0u));
    const MeshGPUHandle firstMesh = DrawnMesh();
    const ECS::EntityHandle copied = SpawnCopyOfThePart();
    HoldShape(0.6f);
    for (int frame = 0; frame < 2; ++frame)
        StepDrawnFrame();

    const MeshGPUHandle mesh = DrawnMesh(copied);
    EXPECT_EQ(DrawnMesh(), firstMesh) << "the copied part removed the mesh of the first part";
    EXPECT_NE(mesh, DrawnMesh());
    ASSERT_NE(Meshes().Find(mesh), nullptr);
    ASSERT_NE(Meshes().Find(DrawnMesh()), nullptr);
    EXPECT_NE(Meshes().Find(mesh)->contentHash, Meshes().Find(DrawnMesh())->contentHash);
}

// A component that is pasted on a part names the copy of another part. With equal weights nothing else tells the two
// copies apart, and a part that takes the other copy follows the weights of the other part.
TEST_F(MorphFollowMaterialTest, APastedComponentLeavesEachPartItsOwnMesh)
{
    const ECS::EntityHandle second = SpawnCopyOfThePart();
    HoldShape(0.5f);
    m_Harness.world->GetComponentForWrite<MorphTargetWeights>(second)->weights[kRaiseTarget] = 0.5f;
    StepFrame();
    const MeshGPUHandle firstMesh = DrawnMesh();
    const MeshGPUHandle secondMesh = DrawnMesh(second);
    ASSERT_NE(firstMesh, secondMesh);

    const MorphTargetWeights pasted = *m_Harness.world->GetComponent<MorphTargetWeights>(m_Part);
    m_Harness.world->AddComponentImmediate(second, pasted);
    HoldShape(0.6f);
    StepFrame();
    EXPECT_EQ(DrawnMesh(), firstMesh);
    EXPECT_EQ(DrawnMesh(second), secondMesh);
    ASSERT_NE(Meshes().Find(firstMesh), nullptr);
    ASSERT_NE(Meshes().Find(secondMesh), nullptr);
    EXPECT_NE(Meshes().Find(firstMesh)->contentHash, Meshes().Find(secondMesh)->contentHash);
}

// The registry announces a copy only when its mesh row is free for another mesh.
TEST_F(MorphFollowMaterialTest, ACopyAnnouncesALostRowAndNotNewVertices)
{
    const Rendering::MeshGPUKey key{FixedGuid(0x55), 0};
    Mesh copy = MakeCubeWithBlendShape();
    RegisterCopy(key, copy);
    uint32 events = 0u;
    const auto subscription = Meshes().SubscribeReload([&events](const GUID&) { ++events; });

    const uint64 rowsBefore = Meshes().GetMeshRowRevision();
    copy.Vertices[0].Position[1] += 1.0f;
    RegisterCopy(key, copy);
    EXPECT_EQ(events, 0u);
    EXPECT_EQ(Meshes().GetMeshRowRevision(), rowsBefore);

    RegisterCopy(key, Mesh{});
    EXPECT_EQ(events, 1u) << "another mesh can take the row that the empty copy gave back";
    EXPECT_NE(Meshes().GetMeshRowRevision(), rowsBefore);
}

// An undo and a script put back a component that names the copy it had. The part draws the shape of its weights.
TEST_F(MorphFollowMaterialTest, AComponentThatIsPutBackDrawsItsOwnShape)
{
    HoldShape(0.5f);
    StepFrame();
    const uint64 shape = Meshes().Find(DrawnMesh())->contentHash;
    const MorphTargetWeights stored = *m_Harness.world->GetComponent<MorphTargetWeights>(m_Part);
    HoldShape(1.0f);
    StepFrame();
    ASSERT_NE(Meshes().Find(DrawnMesh())->contentHash, shape) << "premise: another shape is drawn";

    m_Harness.world->AddComponentImmediate(m_Part, stored);
    StepFrame();
    EXPECT_EQ(Meshes().Find(DrawnMesh())->contentHash, shape);
}

// Stop puts back the world of the start of Play.
TEST_F(MorphFollowMaterialTest, AWorldThatIsPutBackDrawsTheShapesThatItHolds)
{
    HoldShape(0.5f);
    StepFrame();
    const uint64 shape = Meshes().Find(DrawnMesh())->contentHash;
    const std::vector<uint8_t> stored = m_Harness.world->SerializeWorld();
    HoldShape(1.0f);
    StepFrame();
    ASSERT_NE(Meshes().Find(DrawnMesh())->contentHash, shape) << "premise: another shape is drawn";

    ASSERT_TRUE(m_Harness.world->DeserializeWorld(stored));
    m_Morph->Update(*m_Harness.world, kDt);
    EXPECT_EQ(Meshes().Find(DrawnMesh())->contentHash, shape);
    EXPECT_TRUE(TheBoxIsThatOfTheDrawnMesh());
}

// The world is stored after the write of a weight and before the system runs, so its box is older than its weight. When
// it is put back, the copy already has the shape of that weight.
TEST_F(MorphFollowMaterialTest, AWorldThatIsPutBackWithAnOldBoxGetsTheBoxOfItsShape)
{
    HoldShape(0.5f);
    StepFrame();
    HoldShape(1.0f);
    const std::vector<uint8_t> stored = m_Harness.world->SerializeWorld();
    StepFrame();
    ASSERT_TRUE(TheBoxIsThatOfTheDrawnMesh());

    ASSERT_TRUE(m_Harness.world->DeserializeWorld(stored));
    ASSERT_FALSE(TheBoxIsThatOfTheDrawnMesh()) << "premise: the stored box is that of the first weight";
    m_Morph->Update(*m_Harness.world, kDt);
    EXPECT_TRUE(TheBoxIsThatOfTheDrawnMesh());
}

// A part that is put back to the mesh it had names the copy of that mesh. The copy that it drew last must go.
TEST_F(MorphFollowMaterialTest, APartThatIsPutBackToItsFirstMeshLeavesNoCopyOfTheOther)
{
    m_Model.SetMeshesForTest({MakeCubeWithBlendShape(), MakeCubeWithBlendShape()});
    HoldShape(0.5f);
    m_Morph->Update(*m_Harness.world, kDt);
    const MeshRenderer storedRenderer = *m_Harness.world->GetComponent<MeshRenderer>(m_Part);
    const MorphTargetWeights storedWeights = *m_Harness.world->GetComponent<MorphTargetWeights>(m_Part);
    m_Harness.world->GetComponentForWrite<MeshRenderer>(m_Part)->meshId = 1u;
    m_Morph->Update(*m_Harness.world, kDt);
    const MeshGPUHandle otherCopy = DrawnMesh();
    ASSERT_NE(Meshes().Find(otherCopy), nullptr);

    m_Harness.world->AddComponentImmediate(m_Part, storedRenderer);
    m_Harness.world->AddComponentImmediate(m_Part, storedWeights);
    m_Morph->Update(*m_Harness.world, kDt);
    EXPECT_EQ(Meshes().Find(otherCopy), nullptr) << "nothing removes this copy later";
    ASSERT_NE(Meshes().Find(DrawnMesh()), nullptr);
    EXPECT_EQ(Meshes().Find(DrawnMesh())->MorphSource, SourceMesh());
}

} // namespace GameEngine::Testing::ExtractionFastPath
