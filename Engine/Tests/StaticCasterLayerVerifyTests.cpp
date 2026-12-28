// The kept static layers' verify mode on the GPU-driven shadow path: in each cascade's Capture and Restore frames, the
// live layer equals the full draw of every caster, texel for texel. A scene of one mesh under two materials reads the
// materials of the shadow draws of the range that the two materials share. A slow sun reads the motion plan's holds.
// A roof over cutout cards reads the record order of the shadow passes. A field of pillars reads the reader outline of
// each cascade's caster cull: after turns, teleports, a wider view and frames that do not draw the view, and with the
// cull on and off.
// A view with an occlusion pyramid declares its camera prepasses, phases A and B, beside the cascades: their kept draw
// plans.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/CascadeCacheLogFormat.h"
#include "Engine/Rendering/CascadeMotionScheduler.h"
#include "Engine/Rendering/DepthDrawPlanCache.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/DrawCommandProducer.h"
#include "Engine/Rendering/DrawStreamLookupKey.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/Geometry.h"
#include "Memory/AllocationCountScope.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/HzbCullingStrategy.h"
#include "Rendering/Core/RendererProfile.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SunGlareConstants.h"
#include "Types/Fnv1a.h"
#include "Types/FunctionRef.h"

#include "CascadeCommandCounts.h"
#include "DepthDrawPlanCacheTestAccess.h"
#include "HeldPipelineBuilds.h"
#include "RGFrameTestAccess.h"
#include "ScopedCompatShaderProfile.h"
#include "ShadowMapRenderFeatureTestAccess.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"
#include "TestEnvVar.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

namespace
{

constexpr uint64_t kWorldId = 17u;
constexpr uint32_t kResolution = 256u;
constexpr uint32_t kCascades = 4u;
// The scenes' sun before any turn, and one TurnSun step about the vertical in radians: it moves the nearest cascade's
// shadows by about 0.07 of its texel.
constexpr Mathematics::Vector3 kSunDirection{0.35f, -0.65f, 0.45f};
constexpr double kSunTurnStepRadians = 2.5e-4;
// One StepSun step, in TurnSun steps: it moves the nearest cascade's shadows by many texels, so every cascade draws.
constexpr uint32_t kSunStepTurns = 256u;
// A vertex modifier that keeps each vertex where it is. It declares an envelope above zero, so its material deforms
// (MaterialDeformsVertices) and reports a sway in each frame.
constexpr const char* kKeepModifierFile = "static_layer_verify_keep.glsl";
constexpr std::string_view kKeepModifier = R"glsl(// Keeps each vertex where it is.
// @deformationEnvelope 0.05
vec3 ModifyVertex(vec3 position, inout InstanceData inst)
{
    return position;
}
)glsl";
// The camera: its eye before any step, its view direction at yaw 0, its lens, and the camera steps.
constexpr Mathematics::Vector3 kCameraEye{0.0f, 30.0f, -40.0f};
constexpr Mathematics::Vector3 kCameraLook{0.0f, -20.0f, 80.0f};
constexpr float kAspect = 16.0f / 9.0f;
constexpr float kFovY = 0.9f;
constexpr float kWideFovY = 1.5f;
constexpr float kSlowTurnRadians = 0.01f;
constexpr float kFastTurnRadians = 0.6f;
constexpr Mathematics::Vector3 kTeleportOffset{180.0f, 0.0f, -120.0f};
constexpr Mathematics::Vector3 kPanOffset{25.0f, 0.0f, 10.0f};
// The camera depth target of a scene that declares camera prepasses, and its sample count after ChangeSampleCount.
constexpr uint32_t kCameraDepthWidth = 128u;
constexpr uint32_t kCameraDepthHeight = 72u;
constexpr uint32_t kMultisampleCount = 4u;

struct FramePools
{
    RenderGraph::RGResourcePool Persistent;
    RenderGraph::RGTransientPool Transient;
    RenderGraph::RGUploadRing Ring;
    explicit FramePools(IDevice* device) : Persistent(device), Transient(device), Ring(device, 2, 65536) {}
};

// An axis-aligned box from `lo` to `hi`, its faces wound outwards.
Mesh MakeBoxMesh(const char* name, const Mathematics::Vector3& lo, const Mathematics::Vector3& hi)
{
    Mesh mesh{};
    mesh.Name = name;
    const float x[2] = {lo.x, hi.x};
    const float y[2] = {lo.y, hi.y};
    const float z[2] = {lo.z, hi.z};
    for (int corner = 0; corner < 8; ++corner)
    {
        Vertex v{};
        v.Position[0] = x[corner & 1];
        v.Position[1] = y[(corner >> 1) & 1];
        v.Position[2] = z[(corner >> 2) & 1];
        v.Normal[1] = 1.0f;
        mesh.Vertices.push_back(v);
    }
    const uint32_t faces[6][4] = {{0, 2, 3, 1}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 6, 7, 3}, {0, 4, 6, 2}, {1, 3, 7, 5}};
    for (const auto& f : faces)
        for (const uint32_t i : {f[0], f[1], f[2], f[0], f[2], f[3]})
            mesh.Indices.push_back(i);
    for (int axis = 0; axis < 3; ++axis)
    {
        mesh.MinBounds[axis] = axis == 0 ? lo.x : axis == 1 ? lo.y : lo.z;
        mesh.MaxBounds[axis] = axis == 0 ? hi.x : axis == 1 ? hi.y : hi.z;
    }
    return mesh;
}

CameraData LookCamera(const Mathematics::Vector3& position, const Mathematics::Vector3& target, float fovY = kFovY)
{
    CameraData cam{};
    cam.view = Mathematics::MakeLookAtLH(position, target, Mathematics::Vector3{0.0f, 1.0f, 0.0f});
    cam.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(fovY, kAspect, 0.5f, 400.0f);
    cam.viewProj = cam.proj * cam.view;
    cam.cameraPos.x = position.x;
    cam.cameraPos.y = position.y;
    cam.cameraPos.z = position.z;
    return cam;
}

// The pillars of the Pillars scene: 2 m wide, 12 m high, every 30 m from -150 to 150 in x and from -90 to 270 in z.
std::vector<Mathematics::AABB> PillarBoxes()
{
    std::vector<Mathematics::AABB> boxes;
    for (int column = 0; column <= 10; ++column)
    {
        for (int row = 0; row <= 12; ++row)
        {
            const float x = -150.0f + 30.0f * static_cast<float>(column);
            const float z = -90.0f + 30.0f * static_cast<float>(row);
            boxes.push_back({{x - 1.0f, 0.0f, z - 1.0f}, {x + 1.0f, 12.0f, z + 1.0f}});
        }
    }
    return boxes;
}

// What a scripted frame does before it declares.
enum class Step : uint8_t
{
    Still,         // nothing changes: every cascade keeps its layer and draws nothing
    Sway,          // the dynamic block moves (a dynamic caster change)
    Deform,        // only material vertex motion, as vegetation sway reports it: no caster moves
    DynamicChange, // a dynamic caster outside the scene changes: every cascade draws, and no caster of the scene moves
    DropCache,     // the view's cache records drop (DropCachedCascades): every cascade draws, and no caster moves
    MoveStatic,    // the wall moves (a static caster change)
    MoveCamera,    // the camera pans: every cascade refits
    UnderDraw,     // the last cascade's last render reports an under-draw: only that cascade drops its layer
    TwoCascades,   // the light asks for two cascades: the view's static layers are made again with two layers
    AllCascades,   // and all cascades again
    LateRefit,     // the cascade count changes after the slices registered their class split
    JoinStatic,    // the block turns static: a class flip, posted as a static change
    LeaveStatic,   // the block turns dynamic again: a class flip, posted as a static change
    TurnSun,       // the sun turns by kSunTurnStepRadians about the vertical: every cascade refits at a still camera
    TurnSlow,      // the camera turns by kSlowTurnRadians about the vertical
    TurnFast,      // the camera turns by kFastTurnRadians about the vertical
    Teleport,      // the camera jumps by kTeleportOffset
    WidenView,     // the vertical field of view opens to kWideFovY
    Hidden,        // the view draws nothing in this frame, and the camera turns by kFastTurnRadians
    CullAside,     // a Sway whose cull runs at the camera moved by kPanOffset; the declaration refits at the frame's camera
    StepSun,       // a Sway, and the sun turns by kSunStepTurns TurnSun steps at once, as a sun stepped by a game does
    StepSunAlone,  // the sun turns as in StepSun, and no caster moves
    DropCaster,    // a Sway, and the first caster of the scene stops casting: it leaves the caster spans of the view
    ChangeMaterial, // a Sway, and the casters' material registers again with the vertex color read or ignored
    EvictVariants, // a Sway, and the variant cache evicts the variants of the casters' material
    RegisterMesh,  // a Sway, and a mesh that no caster draws registers: the mesh content revision moves
    EditCutout,      // a Sway, and the cutout material compiles its unchanged shader again: an equal depth pipeline
    RepublishCutout, // a Sway, and the cutout material changes its surface shader: a new depth pipeline
    LoseCompiles,    // a Sway, and the compiles that the cutout material waits for end with no publish
    ChangeSampleCount, // a Sway, and the camera depth target turns multisampled
    RemoveCaster,      // a Sway, and the last caster of the scene leaves the view: it leaves every key span
};

struct Mover
{
    uint32_t Instance = 0;
    GPUInstance Record{};
};

// The work of the depth plans over some frames: a copy of DepthDrawPlanCache::Counters.
struct PlanWork
{
    uint64_t Builds = 0;
    uint64_t Reuses = 0;
    uint64_t Witnesses = 0;
    uint64_t KeysWalked = 0;
    uint64_t BatchLookups = 0;
    uint64_t PipelineResolves = 0;
    std::array<uint64_t, static_cast<size_t>(DepthPlanBuildReason::Count)> BuildsByReason{};

    static PlanWork Read(DepthDrawPlanCache::Counters& counters)
    {
        PlanWork work{};
        work.Builds = counters.Builds.load();
        work.Reuses = counters.Reuses.load();
        work.Witnesses = counters.Witnesses.load();
        work.KeysWalked = counters.KeysWalked.load();
        work.BatchLookups = counters.BatchLookups.load();
        work.PipelineResolves = counters.PipelineResolves.load();
        for (size_t reason = 0; reason < work.BuildsByReason.size(); ++reason)
            work.BuildsByReason[reason] = counters.BuildsByReason[reason].load();
        return work;
    }

    PlanWork Since(const PlanWork& before) const
    {
        PlanWork work{};
        work.Builds = Builds - before.Builds;
        work.Reuses = Reuses - before.Reuses;
        work.Witnesses = Witnesses - before.Witnesses;
        work.KeysWalked = KeysWalked - before.KeysWalked;
        work.BatchLookups = BatchLookups - before.BatchLookups;
        work.PipelineResolves = PipelineResolves - before.PipelineResolves;
        for (size_t reason = 0; reason < work.BuildsByReason.size(); ++reason)
            work.BuildsByReason[reason] = BuildsByReason[reason] - before.BuildsByReason[reason];
        return work;
    }

    uint64_t BuildsFor(DepthPlanBuildReason reason) const { return BuildsByReason[static_cast<size_t>(reason)]; }
    // The builds of slots that held a complete plan: every build but those of a new slot or an incomplete plan.
    uint64_t RebuildsOfKeptPlans() const
    {
        return Builds - BuildsFor(DepthPlanBuildReason::NewSlot) - BuildsFor(DepthPlanBuildReason::Incomplete);
    }
};

// The cascades a frame declared, and the mode of each: nullopt when the cascade drew no pass (cached or deferred).
// For the nearest cascade: the previous frame's caster count that the recorder read, the under-draw mark of this
// frame's exec, and the frames that the cache skipped since the previous frame.
struct FrameModes
{
    uint32_t Cascades = 0;
    std::array<std::optional<StaticCasterLayerMode>, kCascades> Mode{};
    uint32_t NearestSurvivors = GPUDrawStreamBuilder::kShadowSurvivorsUnknown;
    DepthUnderDrawKind NearestUnderDraw = DepthUnderDrawKind::None;
    uint64_t NearestSkipped = 0;
    // The casters that each cascade's cull passed in the previous frame, both phases (0 when the slice has no row).
    std::array<uint32_t, kCascades> PreviousCasters{};
    // The static casters that the newest class-split scatter of each cascade counted (kShadowSurvivorsUnknown: none).
    std::array<uint32_t, kCascades> StaticCasters{};
    // The same count for a request that opens at this frame's scatter. The reading of this frame has not come back.
    std::array<uint32_t, kCascades> StaticCastersSinceThisFrame{};
    // Whether a cascade of the view imported the view's static layers in the frame, and the bytes that the persistent
    // pool holds for them after the frame.
    bool StaticLayersImported = false;
    uint64_t StaticLayerPoolBytes = 0;
    // The depth draws that the frame issued for the view, and the materials of those draws.
    uint32_t DepthDraws = 0;
    std::set<uint32_t> DepthDrawMaterials;
    // The materials of those draws in record order.
    std::vector<uint32_t> DepthDrawOrder;
    // A hash of the depth of every cascade layer after the frame, when the scene reads it.
    std::optional<uint64_t> CascadeDepthHash;
    // The view's cascade fit of the frame.
    CascadeFrameData Fit{};
    // Head, static and dynamic records of the ground batch in cascade 1, when requested.
    std::optional<Testing::CascadeCommandCounts> GroundCounts;
    // The view's cascade outcome counts after the frame, when the feature counted any.
    std::optional<CascadeShadowCache::ViewOutcomeCounts> Outcomes;
    // The camera of the frame: its eye, its unit view direction and its vertical field of view in radians.
    Mathematics::Vector3 Eye{};
    Mathematics::Vector3 Forward{};
    float FovY = 0.0f;
    // Per cascade, the fit of the depth that the cascade holds after the frame, which the frame samples it through,
    // and the reach of a lookup into that depth in world units.
    std::array<std::optional<ShadowMapRenderFeature::CascadeContentFit>, kCascades> Held{};
    std::array<float, kCascades> HeldReach{};
    // Per cascade, the casters that the culls kept for the slice of the previous frame; 0 when unknown.
    std::array<uint32_t, kCascades> Survivors{};
    // The depth of each cascade layer after the frame, row by row from the top, when the scene reads it.
    std::vector<std::vector<float>> CascadeDepth;
    // The work of the depth plans in the frame (DepthDrawPlanCache::Counters), and the plan slots and bytes that the
    // cache held at the frame's start.
    PlanWork Plans{};
    size_t PlanSlots = 0;
    size_t RetainedPlanBytes = 0;
    // With VerifyScene::CountWorkerPassAllocations, the passes that may record on a worker (the cascade passes among
    // them) and the heap allocations made while they recorded.
    uint64_t WorkerPasses = 0;
    uint64_t WorkerPassAllocations = 0;
    // The variant cache epoch after the frame (PipelineVariantCache::GetCacheEpoch).
    uint64_t VariantCacheEpoch = 0;
    // The packets of the kept plans that hold the pipeline of a mirrored head, or of a crossfade tail, after the frame.
    size_t KeptMirroredPackets = 0;
    size_t KeptTailPackets = 0;
    // A hash of the camera depth after phases A and B of the prepass, when the scene reads it.
    std::optional<uint64_t> CameraDepthHash;
    // With VerifyScene::EndRepublishedBuildsInsideAFrame, the pipeline builds that ended after the declarations of the
    // frame and before its passes recorded.
    size_t BuildsEndedInside = 0;
    // The shader generation of the cutout material, and the one that the frame's depth passes resolved for it.
    uint32_t CutoutGeneration = 0;
    std::optional<uint32_t> CutoutDepthServed;
};

// The number of oldest entries the mesh-draw diagnostics ring drops when it is full (RenderServicesDetail.cpp). One
// frame of these scenes adds fewer.
constexpr size_t kDiagnosticsRingDrop = 128u;

// Adds to `modes` the depth draws issued for `view` among the ring entries added after the ring held `ringBefore`.
void CountDepthDraws(const RenderServices& rs, size_t ringBefore, ViewId view, FrameModes& modes)
{
    const std::vector<RenderServices::MeshDrawDiagnostic> ring = rs.GetRecentMeshDrawDiagnostics();
    const size_t first = ring.size() >= ringBefore ? ringBefore : ringBefore - kDiagnosticsRingDrop;
    for (size_t entryIndex = first; entryIndex < ring.size(); ++entryIndex)
    {
        const RenderServices::MeshDrawDiagnostic& diagnostic = ring[entryIndex];
        if (diagnostic.pass != "depth" || diagnostic.reason != "issued" ||
            diagnostic.viewId != static_cast<uint32_t>(view))
            continue;
        ++modes.DepthDraws;
        modes.DepthDrawMaterials.insert(diagnostic.materialIndex);
        modes.DepthDrawOrder.push_back(diagnostic.materialIndex);
    }
}

// The push-constant block of adapter_vertex.glsl's non-instanced path: a column-major mat4 and four vec4.
struct ContributorPushConstants
{
    Mathematics::Matrix4x4 ModelMatrix = Mathematics::Matrix4x4::Identity();
    Mathematics::Vector4 NormalColumn0{1.0f, 0.0f, 0.0f, 0.0f};
    Mathematics::Vector4 NormalColumn1{0.0f, 1.0f, 0.0f, 0.0f};
    Mathematics::Vector4 NormalColumn2{0.0f, 0.0f, 1.0f, 0.0f};
    Mathematics::Vector4 Extra{}; // x = the material's row index, as uint bits
};
static_assert(sizeof(ContributorPushConstants) == 128, "must match adapter_vertex.glsl's PC block");

// A depth producer's caster that writes depth into the view's cascades: the material's depth variant with no fragment
// stage over the mesh's core stream, drawn at `pushConstants`. False while the variant is not built.
bool EmitContributorCascadeDepth(RenderServices& rs, ViewId viewId, const Material& material, MeshGPUHandle mesh,
                                 const ContributorPushConstants& pushConstants)
{
    const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(mesh);
    MeshGPUEntryBindings bindings{};
    if (!entry || !rs.GetMeshGPURegistry().TryGetDrawableBindings(*entry, bindings))
        return false;
    const MaterialKeyword keywords =
        ChooseDepthHeadPipeline(MaterialKeyword::None, DepthPassType::ShadowCascade, /*alphaTest=*/false,
                                /*runsVertexModifier=*/false, /*sharedDepthOffered=*/false,
                                /*writesReliefDepth=*/false, /*shadesAlongRay=*/false)
            .Keywords;
    const VertexAttributeFlags vertexFlags =
        StrippedDepthVertexFlags(BoundStreamVertexFlags(*entry, bindings, /*ignoreVertexColor=*/true));
    PipelineVariantCache& variants = rs.Materials().Variants();
    const PipelineVariantCache::VariantServeUnit* variant =
        variants.FindOrRequestPrepassVariant(material, vertexFlags, entry->topology, keywords, rs.GetFrontFace());
    PipelineFormatKey cascadeFormats{};
    cascadeFormats.DepthFormat = TextureFormat::D32_FLOAT;
    if (!variant || !variants.EnsureConcreteWarm(material, variant->PipelineId, cascadeFormats))
        return false;

    DrawCommand draw{};
    draw.Material = &material;
    draw.InternedPipeline = variant->PipelineId;
    draw.PipelineMeta = variant->VariantMeta.get();
    draw.PipelineSetCount = static_cast<uint32_t>(variant->SetLayouts.size());
    draw.PassKeywords = keywords;
    draw.VertexFlags = vertexFlags;
    draw.Geometry.AltGeom = {bindings.coreVB, bindings.indexBuffer, static_cast<IndexType>(entry->indexType)};
    draw.IndexCount = entry->indexCount;
    draw.FirstIndex = entry->firstIndex;
    draw.VertexOffset = static_cast<int32_t>(entry->vertexOffset);
    draw.InstanceCount = 1;
    draw.Bindings.PushConstants = std::as_bytes(std::span<const ContributorPushConstants>(&pushConstants, 1));
    rs.EmitDepthCommand(viewId, DepthPassType::ShadowCascade, draw);
    return true;
}

// Runs body(i) for each i in [0, count), each on a thread of its own, and returns when all are done.
void RecordOnThreadsOfTheirOwn(uint32_t count, FunctionRef<void(uint32_t)> body)
{
    std::vector<std::thread> threads;
    threads.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
        threads.emplace_back([body, i]() { body(i); });
    for (std::thread& thread : threads)
        thread.join();
}

// The casters of a scene. FarBlock sits inside a far cascade and outside cascade 0.
// BeyondAllCascades sits 2000 m to the side, outside every cascade.
// SharedMesh draws one ground mesh under two opaque double-sided materials with separate color classes.
// CardsUnderARoof draws three Mask cards and, between them and the sun, an opaque roof over the whole scene. The cards'
// materials register first, so their batch keys come before the roof's.
// Pillars stands the PillarBoxes on the ground all around the camera. PillarsAndBlock adds the moving block.
// DynamicOnly puts the moving block on a dynamic ground: no cascade holds a static caster.
enum class SceneCasters : uint8_t
{
    Verify,
    FarBlock,
    BeyondAllCascades,
    SharedMesh,
    CardsUnderARoof,
    Pillars,
    PillarsAndBlock,
    DynamicOnly,
};

// How a scene draws its eight-joint caster: none; skinned, with 0.2 of each point on bone 0 in the first influence set
// and 0.8 on bone 1 in the second, bone 1 moved kEightJointMove in x; or unskinned, at that pose or at its bind pose.
enum class EightJointArm : uint8_t
{
    None,
    Skinned,
    PosedOnCpu,
    BindOnCpu,
};

constexpr float kEightJointMove = 10.0f;
constexpr float kEightJointSecondSetWeight = 0.8f;
// The box stands behind the block (z 5 to 15) and out of its shadow, in both poses. In the block's shadow no texel of a
// cascade shows the box. It moves by its own width, so the pose moves its whole shadow.
const Mathematics::Vector3 kEightJointLo{-4.0f, 0.0f, 28.0f};
const Mathematics::Vector3 kEightJointHi{4.0f, 10.0f, 36.0f};

// The caster of `arm`. All arms share the bounds of the bind and the moved box, so the cascades fit alike.
Mesh MakeEightJointBox(EightJointArm arm)
{
    const Mathematics::Vector3 shift{arm == EightJointArm::PosedOnCpu ? kEightJointSecondSetWeight * kEightJointMove : 0.0f,
                                     0.0f, 0.0f};
    Mesh mesh = MakeBoxMesh("EightJointCaster", kEightJointLo + shift, kEightJointHi + shift);
    mesh.MinBounds[0] = kEightJointLo.x;
    mesh.MaxBounds[0] = kEightJointHi.x + kEightJointSecondSetWeight * kEightJointMove;
    if (arm != EightJointArm::Skinned)
        return mesh;
    mesh.Skinned = true;
    for (size_t vertex = 0; vertex < mesh.Vertices.size(); ++vertex)
    {
        mesh.Joints0.insert(mesh.Joints0.end(), {0, 0, 0, 0});
        mesh.Weights0.insert(mesh.Weights0.end(), {1.0f - kEightJointSecondSetWeight, 0.0f, 0.0f, 0.0f});
        mesh.Joints1.insert(mesh.Joints1.end(), {1, 0, 0, 0});
        mesh.Weights1.insert(mesh.Weights1.end(), {kEightJointSecondSetWeight, 0.0f, 0.0f, 0.0f});
    }
    return mesh;
}

class VerifyScene
{
  public:
    VerifyScene(IDevice* device, SceneCasters casters, float maxShadowDistance = 100.0f)
        : m_Device(device), m_Casters(casters), m_MaxShadowDistance(maxShadowDistance) {}

    // The material index of the roof of the CardsUnderARoof scene, after Run.
    uint32_t RoofMaterial() const { return m_RoofMaterial; }
    // The sun's direction before any TurnSun step.
    void SetSunDirection(const Mathematics::Vector3& direction) { m_SunDirection = direction; }
    // Reads the depth of every cascade layer after each frame into FrameModes::CascadeDepth.
    void ReadCascadeDepth() { m_ReadCascadeDepth = true; }
    // Turns the sun by one TurnSun step in each frame of the script, as a day cycle does.
    void TurnSunEachFrame() { m_TurnSunEachFrame = true; }
    // Adds a depth producer's caster over the block that moves in each frame. Its depth draws with the dynamic casters.
    void MoveAContributorEachFrame() { m_MovingContributor = true; }
    // Adds a static caster whose material runs a vertex modifier, in the far cascades only. The modifier moves no
    // vertex, so each draw of the caster is the same at any frame.
    void AddAFarDeformer() { m_FarDeformer = true; }
    // The frames in which the contributor emitted its depth command, after Run.
    uint32_t ContributorFrames() const { return m_ContributorFrames; }
    // Checks each reused depth plan against a fresh build (DepthDrawPlanCache::SetWitnessEveryFrame).
    void WitnessEveryPlan() { m_WitnessEveryPlan = true; }
    // Records the passes that may record on a worker on threads of their own, as the hosts do on job workers.
    void RecordOnThreads() { m_RecordOnThreads = true; }
    // Records the passes that may record on a worker on this thread, one at a time, and counts the heap allocations
    // that each makes into FrameModes::WorkerPassAllocations.
    void CountWorkerPassAllocations() { m_CountWorkerPassAllocations = true; }
    // Adds a single-sided cutout caster with a mirrored transform: its depth draws compose a fragment stage and draw
    // mirrored segments. The steps EditCutout and RepublishCutout compile its material again.
    void AddAMirroredCutoutCaster() { m_MirroredCutout = true; }
    // Adds the dynamic eight-joint caster as `arm` draws it.
    void AddAnEightJointCaster(EightJointArm arm) { m_EightJointArm = arm; }
    // Keeps the depth plans under `bytes` in place of DepthDrawPlanCache::kRetainedByteCap.
    void CapPlanBytes(size_t bytes) { m_PlanByteCap = bytes; }
    // Declares the camera prepass and, after an occlusion cull that hides nothing, the recover prepass of its phase B.
    // Two instances of one mesh join the casters: the camera slices give their batch a crossfade tail.
    void DeclareCameraPrepasses() { m_CameraPrepasses = true; }
    // Reads the camera depth after each frame into FrameModes::CameraDepthHash. The scene declares camera prepasses.
    void ReadCameraDepth() { m_ReadCameraDepth = true; }
    // From the first RepublishCutout step on, a pipeline build ends between the declarations and the record of the next
    // frame, as a build on a job worker can: no frame start sees it before a pass records.
    void EndRepublishedBuildsInsideAFrame() { m_EndBuildsInsideAFrame = true; }

    // `results` gets each cascade's verify result of each frame.
    void Run(const std::vector<Step>& script, std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult>& results,
             std::vector<FrameModes>& frameModes, BufferHandle groundReadback = {})
    {
        const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(std::filesystem::exists(shaderDir)) << shaderDir.string();
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(m_Device));
        auto& feature = rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = kCascades;
        cfg.Resolution = kResolution;
        cfg.MaxShadowDistance = m_MaxShadowDistance;
        ASSERT_TRUE(feature.Initialize(m_Device, cfg));
        ShadowMapRenderFeatureTestAccess::SetVerifyStaticCasterLayers(feature, m_Casters == SceneCasters::Verify);
        DepthDrawPlanCacheTestAccess::SetWitnessEveryFrame(rs.DepthDrawPlans(), m_WitnessEveryPlan);
        if (m_PlanByteCap)
            DepthDrawPlanCacheTestAccess::SetRetainedByteCap(rs.DepthDrawPlans(), *m_PlanByteCap);

        const std::filesystem::path cacheRoot =
            std::filesystem::temp_directory_path() / ("ge_static_layer_verify_" + GUID::Generate().ToString());
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = cacheRoot / "Shaders";
        context.IncludeDirs = {shaderDir};
        if (m_FarDeformer)
        {
            const std::filesystem::path modifiers = cacheRoot / "Modifiers";
            std::filesystem::create_directories(modifiers);
            std::ofstream(modifiers / kKeepModifierFile, std::ios::binary | std::ios::trunc) << kKeepModifier;
            NotifyShaderSourcesChanged();
            context.ProjectRoots = {modifiers};
        }
        rs.Materials().SetMaterialBuildContext(context);
        MaterialDocument doc{};
        doc.materialName = "StaticLayerVerifyOpaque";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "Surfaces/standard_pbr.glsl";
        doc.alphaMode = MaterialAlphaMode::Opaque;
        doc.doubleSided = true;
        const GUID materialGuid = GUID::Generate();
        Material* material = rs.Materials().RegisterMaterialFromDocument(materialGuid, doc);
        ASSERT_NE(material, nullptr);
        // A second material of the same depth side. It ignores the vertex color, so its color class differs and it
        // keeps a batch key of its own on the shared mesh.
        Material* secondMaterial = nullptr;
        if (m_Casters == SceneCasters::SharedMesh)
        {
            MaterialDocument secondDoc = doc;
            secondDoc.materialName = "StaticLayerVerifyOpaqueNoVertexColor";
            secondDoc.ignoreVertexColor = true;
            secondMaterial = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), secondDoc);
            ASSERT_NE(secondMaterial, nullptr);
        }

        const CameraId cameraId = rs.Views().AllocateCamera("StaticLayerVerify.Camera");
        const ViewId view = rs.Views().AllocateView("StaticLayerVerify.View", cameraId);
        rs.Views().SetViewRenderLayerMask(view, RenderLayerMask::Default());
        rs.Views().SetViewWorldId(view, kWorldId);
        ViewClearConfig clear{};
        clear.clearDepth = true;
        rs.Views().SetViewTargets(view, 0, 0, 0, clear);
        if (m_CameraPrepasses)
            rs.Views().SetViewCullingStrategy(view, std::make_shared<HzbCullingStrategy>());

        std::vector<WorldSubmissionRecord> submissions;
        Mover groundCaster{};
        Mover wall{};
        Mover block{};
        if (m_Casters == SceneCasters::FarBlock)
        {
            AddCaster(rs, view, submissions, MakeBoxMesh("FarBlock", {12.0f, 0.0f, 55.0f}, {28.0f, 12.0f, 65.0f}),
                      material, false);
        }
        else if (m_Casters == SceneCasters::BeyondAllCascades)
        {
            AddCaster(rs, view, submissions, MakeBoxMesh("BeyondAll", {-2008.0f, 0.0f, 5.0f}, {-1992.0f, 12.0f, 15.0f}),
                      material, false);
        }
        else if (m_Casters == SceneCasters::SharedMesh)
        {
            const Mesh ground = MakeBoxMesh("Ground", {-300.0f, -1.0f, -300.0f}, {300.0f, 0.0f, 300.0f});
            const MeshGPUHandle handle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, ground);
            AddInstance(rs, view, submissions, ground, handle, material, false);
            AddInstance(rs, view, submissions, ground, handle, secondMaterial, false);
        }
        else if (m_Casters == SceneCasters::CardsUnderARoof)
        {
            ASSERT_NO_FATAL_FAILURE(AddCardsUnderARoof(rs, view, submissions));
        }
        else if (m_Casters == SceneCasters::Pillars || m_Casters == SceneCasters::PillarsAndBlock)
        {
            AddCaster(rs, view, submissions, MakeBoxMesh("Ground", {-300.0f, -1.0f, -300.0f}, {300.0f, 0.0f, 300.0f}),
                      material, false);
            for (const Mathematics::AABB& pillar : PillarBoxes())
                AddCaster(rs, view, submissions, MakeBoxMesh("Pillar", pillar.min, pillar.max), material, false);
            if (m_Casters == SceneCasters::PillarsAndBlock)
                block = AddCaster(rs, view, submissions,
                                  MakeBoxMesh("Block", {-8.0f, 0.0f, 5.0f}, {8.0f, 12.0f, 15.0f}), material, true);
        }
        else if (m_Casters == SceneCasters::DynamicOnly)
        {
            AddCaster(rs, view, submissions, MakeBoxMesh("Ground", {-300.0f, -1.0f, -300.0f}, {300.0f, 0.0f, 300.0f}),
                      material, true);
            block = AddCaster(rs, view, submissions, MakeBoxMesh("Block", {-8.0f, 0.0f, 5.0f}, {8.0f, 12.0f, 15.0f}),
                              material, true);
        }
        else
        {
            groundCaster = AddCaster(rs, view, submissions,
                                     MakeBoxMesh("Ground", {-300.0f, -1.0f, -300.0f}, {300.0f, 0.0f, 300.0f}),
                                     material, false);
            wall = AddCaster(rs, view, submissions, MakeBoxMesh("Wall", {-30.0f, 0.0f, 30.0f}, {30.0f, 30.0f, 40.0f}),
                             material, false);
            block = AddCaster(rs, view, submissions, MakeBoxMesh("Block", {-8.0f, 0.0f, 5.0f}, {8.0f, 12.0f, 15.0f}),
                              material, true);
            // The nearest cascade's slice is high above the ground, before and after the pan: the canopy puts a
            // caster in it, so that cascade's check compares drawn depth too.
            AddCaster(rs, view, submissions, MakeBoxMesh("Canopy", {-20.0f, 22.0f, -45.0f}, {50.0f, 24.0f, -15.0f}),
                      material, false);
        }
        if (m_FarDeformer)
        {
            MaterialDocument deformerDoc = doc;
            deformerDoc.materialName = "StaticLayerVerifyFarDeformer";
            deformerDoc.vertexModifier = kKeepModifierFile;
            Material* deformer = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), deformerDoc);
            ASSERT_NE(deformer, nullptr);
            ASSERT_TRUE(HasKeyword(deformer->GetVariantKey().materialKeywords, MaterialKeyword::HasVertexMod));
            AddCaster(rs, view, submissions, MakeBoxMesh("FarDeformer", {12.0f, 0.0f, 55.0f}, {28.0f, 12.0f, 65.0f}),
                      deformer, false);
        }

        if (m_CameraPrepasses)
        {
            const Mesh pair = MakeBoxMesh("PlanPair", {14.0f, 0.0f, 20.0f}, {18.0f, 6.0f, 24.0f});
            const MeshGPUHandle handle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, pair);
            AddInstance(rs, view, submissions, pair, handle, material, true);
            Mover second = AddInstance(rs, view, submissions, pair, handle, material, true);
            MoveInstance(rs, second, {-32.0f, 0.0f, 0.0f});
        }

        MaterialDocument cutoutDoc = CasterDocument("PlanMirroredCutout", MaterialAlphaMode::Mask);
        cutoutDoc.doubleSided = false;
        static constexpr const char* kCutoutSurface = "Surfaces/standard_pbr.glsl";
        static constexpr const char* kCutoutSurfaceEdited = "Surfaces/standard_pbr_extended.glsl";
        const GUID cutoutGuid = GUID::Generate();
        Material* cutout = nullptr;
        if (m_MirroredCutout)
        {
            cutout = rs.Materials().RegisterMaterialFromDocument(cutoutGuid, cutoutDoc);
            ASSERT_NE(cutout, nullptr);
            // The box is symmetric about x = 0, so the mirror keeps its place and its bounds.
            Mover mirrored = AddCaster(rs, view, submissions,
                                       MakeBoxMesh("PlanMirroredCutout", {-2.0f, 0.0f, 20.0f}, {2.0f, 6.0f, 24.0f}),
                                       cutout, true);
            mirrored.Record.transform = Mathematics::Matrix4x4::FromBasis(
                Mathematics::Matrix3x3::FromRows({-1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}), {});
            mirrored.Record.prevTransform = mirrored.Record.transform;
            mirrored.Record.flags |= kInstanceFlagMirrored;
            rs.GetGPUScene()->UpdateInstance(mirrored.Instance, mirrored.Record);
        }

        // The contributor sits over the block, nearer the sun than any entity caster below it.
        MeshGPUHandle contributorMesh{};
        ContributorPushConstants contributorPlace{};
        const uint32_t contributorMaterial = material->GetGpuSceneMaterialIndex();
        std::memcpy(&contributorPlace.Extra.x, &contributorMaterial, sizeof(contributorMaterial));
        if (m_MovingContributor)
            contributorMesh = rs.GetMeshGPURegistry().RegisterSubmesh(
                {GUID::Generate(), 0}, MakeBoxMesh("Contributor", {-4.0f, 14.0f, 6.0f}, {4.0f, 15.0f, 12.0f}));
        ScopedSubscription contributor = rs.RegisterDepthEmit(
            [&](DepthEmitContext& emit, DepthPassType passType)
            {
                if (contributorMesh.IsValid() && emit.ViewId == view && passType == DepthPassType::ShadowCascade &&
                    EmitContributorCascadeDepth(*emit.Services, emit.ViewId, *material, contributorMesh,
                                                contributorPlace))
                    ++m_ContributorFrames;
            });

        ExtractedLight sun{};
        sun.type = GameEngine::Components::LightType::Directional;
        sun.castsShadows = 1;
        sun.castsLight = 1;
        sun.directionWS[0] = m_SunDirection.x;
        sun.directionWS[1] = m_SunDirection.y;
        sun.directionWS[2] = m_SunDirection.z;
        sun.cascadeCount = kCascades;
        Mathematics::Vector3 eye = kCameraEye;
        float yaw = 0.0f;
        float fovY = kFovY;
        uint32_t sunTurns = 0;
        uint32_t cameraSamples = 1u;
        std::optional<Testing::HeldPipelineBuilds> heldBuilds;

        FramePools pools(m_Device);
        RenderGraph::RGFrame frame(m_Device, &pools.Persistent, &pools.Transient, &pools.Ring);
        Mover eightJoint{};
        if (m_EightJointArm != EightJointArm::None)
            eightJoint = AddCaster(rs, view, submissions, MakeEightJointBox(m_EightJointArm), material, true);
        if (m_RecordOnThreads)
            frame.SetRecordParallel(&RecordOnThreadsOfTheirOwn);
        if (m_CountWorkerPassAllocations)
            frame.SetRecordParallel([this](uint32_t count, FunctionRef<void(uint32_t)> body)
                                    { RecordCountingAllocations(count, body); });
        RenderGraph::RGFrameTestAccess::RecordEveryAllowedPassOnWorkers(frame); // the scene's passes are small
        // The roof scene reads the depth of its cascades. Without RecordOnThreads or CountWorkerPassAllocations the frame
        // has no parallel record, so the graph records every pass in order on this thread.
        const bool readCascades = m_Casters == SceneCasters::CardsUnderARoof || m_ReadCascadeDepth;
        const std::string staticLayersName = "ShadowStaticLayers.View" + std::to_string(static_cast<uint32_t>(view));
        uint32_t staticMoves = 0;
        for (uint64_t n = 0; n < script.size(); ++n)
        {
            const Step step = script[n];
            // The change that a step posts. With no scope it is a skin pose change, which changes only dynamic casters.
            std::optional<ShadowCasterChangeScope> change;
            bool changed = false;
            contributorPlace.ModelMatrix =
                Mathematics::Matrix4x4::Translation({static_cast<float>(n % 3) * 2.0f, 0.0f, 0.0f});
            if (step == Step::Sway || step == Step::CullAside || step == Step::StepSun || step == Step::DropCaster ||
                step == Step::ChangeMaterial || step == Step::EvictVariants || step == Step::RegisterMesh ||
                step == Step::EditCutout || step == Step::RepublishCutout || step == Step::LoseCompiles ||
                step == Step::ChangeSampleCount || step == Step::RemoveCaster)
            {
                MoveInstance(rs, block, {static_cast<float>(n % 5), 0.0f, 0.0f});
                changed = true;
            }
            if (step == Step::Deform)
            {
                change = ShadowCasterChangeScope::VertexDeformation;
                changed = true;
            }
            if (step == Step::DynamicChange)
                changed = true;
            if (step == Step::DropCache)
                ShadowMapRenderFeatureTestAccess::DropCachedCascades(feature, view);
            if (step == Step::MoveStatic)
            {
                // Each static move puts the wall at a new position.
                ++staticMoves;
                MoveInstance(rs, wall, {12.0f + 3.0f * static_cast<float>(staticMoves), 0.0f, 4.0f});
                change = ShadowCasterChangeScope::Unbounded;
                changed = true;
            }
            if (step == Step::JoinStatic || step == Step::LeaveStatic)
            {
                // A class flip changes what the static layer holds, so it posts a static change.
                if (step == Step::JoinStatic)
                    block.Record.flags &= ~kInstanceFlagShadowDynamic;
                else
                    block.Record.flags |= kInstanceFlagShadowDynamic;
                rs.GetGPUScene()->UpdateInstance(block.Instance, block.Record);
                change = ShadowCasterChangeScope::Unbounded;
                changed = true;
            }
            if (step == Step::DropCaster)
            {
                ASSERT_FALSE(submissions.empty());
                submissions.front().flags &= ~kSubmissionFlagCastShadows;
                change = ShadowCasterChangeScope::Unbounded;
            }
            if (step == Step::RemoveCaster)
            {
                ASSERT_FALSE(submissions.empty());
                rs.GetGPUScene()->RemoveInstance(submissions.back().instanceIndex);
                submissions.pop_back();
                change = ShadowCasterChangeScope::Unbounded;
            }
            if (step == Step::ChangeMaterial)
            {
                doc.ignoreVertexColor = !doc.ignoreVertexColor;
                ASSERT_EQ(rs.Materials().RegisterMaterialFromDocument(materialGuid, doc), material);
                change = ShadowCasterChangeScope::Unbounded;
            }
            if (step == Step::EvictVariants)
            {
                rs.Materials().Variants().EnqueueEviction(material);
                rs.Materials().Variants().DrainPendingEvictions();
            }
            if (step == Step::RegisterMesh)
            {
                const MeshGPUHandle unused = rs.GetMeshGPURegistry().RegisterSubmesh(
                    {GUID::Generate(), 0}, MakeBoxMesh("Unused", {0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}));
                ASSERT_TRUE(unused.IsValid());
            }
            if (step == Step::EditCutout || step == Step::RepublishCutout)
            {
                ASSERT_NE(cutout, nullptr) << "the step needs AddAMirroredCutoutCaster";
                if (m_EndBuildsInsideAFrame && !heldBuilds)
                    heldBuilds.emplace(*m_Device);
                if (step == Step::EditCutout)
                {
                    rs.Materials().RecompileMaterialPipeline(cutoutGuid, cutoutDoc);
                }
                else
                {
                    cutoutDoc.surfaceShader = cutoutDoc.surfaceShader == kCutoutSurface ? kCutoutSurfaceEdited
                                                                                        : kCutoutSurface;
                    ASSERT_EQ(rs.Materials().RegisterMaterialFromDocument(cutoutGuid, cutoutDoc), cutout);
                }
                change = ShadowCasterChangeScope::Unbounded;
            }
            if (step == Step::LoseCompiles)
                rs.Materials().Variants().PurgePendingVariantCompiles(cutout);
            if (step == Step::MoveCamera)
                eye = eye + kPanOffset;
            if (step == Step::TurnSun || m_TurnSunEachFrame)
                TurnSunAboutTheVertical(sun, ++sunTurns);
            if (step == Step::StepSun || step == Step::StepSunAlone)
            {
                sunTurns += kSunStepTurns;
                TurnSunAboutTheVertical(sun, sunTurns);
            }
            if (step == Step::TwoCascades)
                sun.cascadeCount = 2;
            if (step == Step::AllCascades)
                sun.cascadeCount = kCascades;
            if (step == Step::TurnSlow)
                yaw += kSlowTurnRadians;
            if (step == Step::TurnFast || step == Step::Hidden)
                yaw += kFastTurnRadians;
            if (step == Step::Teleport)
                eye = eye + kTeleportOffset;
            if (step == Step::WidenView)
                fovY = kWideFovY;
            if (step == Step::ChangeSampleCount)
                cameraSamples = kMultisampleCount;
            if (step == Step::Hidden)
            {
                frameModes.push_back(FrameModes{});
                continue;
            }
            const Mathematics::Vector3 look{kCameraLook.x * std::cos(yaw) + kCameraLook.z * std::sin(yaw), kCameraLook.y,
                                            kCameraLook.z * std::cos(yaw) - kCameraLook.x * std::sin(yaw)};
            const CameraData camera = ::GameEngine::Tests::TestCameraWithEye(LookCamera(eye, eye + look, fovY));
            const Mathematics::Vector3 cullEye = step == Step::CullAside ? eye + kPanOffset : eye;
            rs.Views().SetCameraData(cameraId, ::GameEngine::Tests::TestCameraWithEye(LookCamera(cullEye, cullEye + look, fovY)),
                                     {0.5f, 400.0f});

            const size_t ringBefore = rs.GetRecentMeshDrawDiagnostics().size();
            const PlanWork plansBefore = PlanWork::Read(rs.DepthDrawPlans().GetCounters());
            frame.BeginFrame(n);
            if (changed && change)
                rs.NotifyShadowCasterContentChanged(kWorldId, {}, *change);
            else if (changed)
                rs.NotifySkinPaletteContentChanged(kWorldId);
            rs.BeginWorldDrawFrame();
            const size_t planSlots = DepthDrawPlanCacheTestAccess::SlotCount(rs.DepthDrawPlans());
            const size_t retainedPlanBytes = DepthDrawPlanCacheTestAccess::RetainedPlanBytes(rs.DepthDrawPlans());
            rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(n));
            if (m_EightJointArm == EightJointArm::Skinned)
                ASSERT_NO_FATAL_FAILURE(PoseTheEightJointCaster(rs, eightJoint));
            rs.SubmitLight(kWorldId, sun);
            rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(submissions));
            rs.BuildWorldBatchKeys();
            rs.Materials().FinalizeFrameBuffers();
            if (rs.GetGPUScene()->IsDirty())
                rs.GetGPUScene()->FlushGPUBuffers();
            rs.ScheduleGpuSkinningAndRetarget(frame);
            rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
            if (step == Step::CullAside)
                rs.Views().SetCameraData(cameraId, camera, {0.5f, 400.0f});
            rs.ScheduleWorldBucketerDispatches(frame);
            // The ShadowMap node's fit: the cull's fit when no input changed since the cull (the first frame seeds it).
            ShadowMapRenderFeature::DirectionalShadowSettings shadowSettings{};
            shadowSettings.MaxShadowDistance = m_MaxShadowDistance;
            const CascadeFrameData& fit = feature.FitViewCascades(rs, view, kWorldId, camera, sun, shadowSettings);
            ASSERT_GT(fit.NumCascades, 1u) << "frame " << n;
            if (step == Step::UnderDraw)
                rs.DepthUnderDraw().Mark(static_cast<uint32_t>(view),
                                         static_cast<uint8_t>(DepthPassType::ShadowCascade), fit.NumCascades - 1,
                                         DepthUnderDrawKind::MissedDraws);
            if (step == Step::LateRefit)
            {
                CascadeFrameData refit = fit;
                refit.NumCascades = fit.NumCascades - 1;
                feature.CacheFrameData(view, refit);
            }
            const uint32_t cascades = feature.GetCachedFrameData(view)->NumCascades;
            FeatureDeclareContext ctx =
                rs.MakeFeatureDeclareContext(frame, view, cascades, kResolution, sun.directionWS, {});
            ctx.ViewNeedsCascades = true;
            // The feature's Declare plans the motion deferral, then declares every cascade.
            feature.Declare(frame, rs, ctx);
            RenderGraph::RGTexture cameraDepth{};
            if (m_CameraPrepasses)
                ASSERT_NO_FATAL_FAILURE(AddCameraPrepasses(rs, frame, view, cameraSamples, cameraDepth));
            const bool readGround = groundReadback.IsValid() && staticMoves > 0u;
            if (readGround)
            {
                const auto* streams = rs.GetDrawStreamBuilder();
                ASSERT_NE(streams, nullptr);
                ASSERT_TRUE(ctx.DrawStreamOrdering.IsValid());
                const auto keys = rs.GetEntityBatchKeys(view);
                const auto ground = std::ranges::find(keys, groundCaster.Record.meshIndex,
                                                      &WorldDrawBuilder::BatchKey::meshIndex);
                ASSERT_NE(ground, keys.end());
                const auto lookup = ResolveDrawStreamLookupKey(*ground, 1u,
                    rs.Materials().GetMaterialDepthClass(ground->materialIndex), rs.MeshPoolGroupSpanForDraws());
                const auto range = streams->FindBatchDrawRange(static_cast<uint32_t>(view), 1u, lookup.classKey,
                                                                lookup.meshKey, GPUDrawStreamBuilder::SlicePhase::A);
                ASSERT_TRUE(range.even.IsPresent() && range.evenStatic.IsPresent() && range.evenDynamic.IsPresent())
                    << "frame " << n;
                Testing::CopyCascadeCommandCounts(frame, ctx.DrawStreamOrdering, range, groundReadback);
            }
            std::vector<std::shared_ptr<RGReadbackTicket>> layerReadbacks;
            // A frame that draws no cascade imports no shadow map; the depth scenes read nothing in it.
            const bool readLayers = readCascades && (!m_ReadCascadeDepth || rs.GetShadowMapArrayRG(frame, view).IsValid());
            if (readLayers)
                ASSERT_NO_FATAL_FAILURE(RequestCascadeLayerReadbacks(rs, frame, view, cascades, layerReadbacks));
            std::shared_ptr<RGReadbackTicket> cameraReadback;
            if (m_ReadCameraDepth)
            {
                cameraReadback = RequestTextureReadbackRG(m_Device, frame, cameraDepth, "CameraPrepass.Depth");
                ASSERT_TRUE(cameraReadback);
            }
            const uint64_t workerPassesBefore = m_WorkerPasses;
            const uint64_t workerPassAllocationsBefore = m_WorkerPassAllocations;
            const size_t buildsEndedInside = heldBuilds ? heldBuilds->RunAll() : 0u;
            frame.Execute();
            // The spine's hook gives the draw stream builder's statistics slot its token, as the product does. Without
            // it the slot is dropped and every slice's previous caster count reads as unknown.
            rs.Spine().OnFrameSubmittedRG(frame, frame.SubmissionToken());
            feature.OnFrameSubmittedRG(frame, frame.SubmissionToken());
            if (readLayers || m_ReadCameraDepth)
                OnFrameSubmittedReadbacksRG(frame, frame.SubmissionToken());
            m_Device->WaitForIdle();
            ASSERT_LE(cascades, kCascades) << "frame " << n;
            FrameModes modes{cascades, {}};
            modes.Plans = PlanWork::Read(rs.DepthDrawPlans().GetCounters()).Since(plansBefore);
            modes.PlanSlots = planSlots;
            modes.RetainedPlanBytes = retainedPlanBytes;
            modes.WorkerPasses = m_WorkerPasses - workerPassesBefore;
            modes.WorkerPassAllocations = m_WorkerPassAllocations - workerPassAllocationsBefore;
            modes.VariantCacheEpoch = rs.Materials().Variants().GetCacheEpoch();
            modes.KeptMirroredPackets = DepthDrawPlanCacheTestAccess::KeptPackets(
                rs.DepthDrawPlans(), DepthDrawPlanCacheTestAccess::kMirroredHeadPipeline);
            modes.KeptTailPackets = DepthDrawPlanCacheTestAccess::KeptPackets(
                rs.DepthDrawPlans(), DepthDrawPlanCacheTestAccess::kTailPipeline);
            modes.BuildsEndedInside = buildsEndedInside;
            if (cutout)
            {
                modes.CutoutGeneration = cutout->GetVersion();
                modes.CutoutDepthServed = rs.Materials().Variants().ServedGeneration(
                    cutout->GetGpuSceneMaterialIndex(), ServedPassClass::Depth);
            }
            if (cameraReadback)
            {
                ViewReadbackResult read{};
                ASSERT_TRUE(cameraReadback->TryGet(read)) << "the camera depth readback did not resolve";
                modes.CameraDepthHash = Hashing::Fnv1a64(read.pixels.data(), read.pixels.size());
            }
            modes.StaticLayersImported =
                ShadowMapRenderFeatureTestAccess::StaticCasterLayer(feature, frame, view).Texture.IsValid();
            pools.Persistent.ForEachEntry(
                [&](const RenderGraph::RGResourcePool::EntryInfo& entry)
                {
                    if (entry.IsTexture && staticLayersName == entry.Name)
                        modes.StaticLayerPoolBytes = entry.Bytes;
                });
            if (readLayers)
                ASSERT_NO_FATAL_FAILURE(HashCascadeLayers(layerReadbacks, modes));
            if (readGround)
            {
                modes.GroundCounts = Testing::CascadeCommandCounts::Read(*m_Device, groundReadback);
                ASSERT_TRUE(modes.GroundCounts);
            }
            for (RenderGraph::RGPassId pass = 0; pass < frame.Graph().PassCount(); ++pass)
            {
                const std::string passName(frame.Graph().PassName(pass));
                for (uint32_t c = 0; c < cascades; ++c)
                {
                    const std::string cascadeName = "Cascade" + std::to_string(c);
                    if (passName == cascadeName && !modes.Mode[c])
                        modes.Mode[c] = StaticCasterLayerMode::Full;
                    if (passName == cascadeName + ".StaticCapture")
                        modes.Mode[c] = StaticCasterLayerMode::Capture;
                    if (passName == cascadeName + ".StaticRestore")
                        modes.Mode[c] = StaticCasterLayerMode::Restore;
                }
            }
            if (const GPUDrawStreamBuilder* streams = rs.GetDrawStreamBuilder())
            {
                modes.NearestSurvivors = streams->PreviousFrameShadowSurvivors(static_cast<uint32_t>(view), 0u,
                                                                              GPUDrawStreamBuilder::SlicePhase::A);
                for (uint32_t c = 0; c < kCascades; ++c)
                {
                    for (const auto phase : {GPUDrawStreamBuilder::SlicePhase::A, GPUDrawStreamBuilder::SlicePhase::B})
                    {
                        const uint32_t passed = streams->PreviousFrameShadowSurvivors(
                            static_cast<uint32_t>(view), static_cast<uint8_t>(c), phase);
                        if (passed != GPUDrawStreamBuilder::kShadowSurvivorsUnknown)
                            modes.PreviousCasters[c] += passed;
                    }
                    modes.StaticCasters[c] =
                        streams->NewestShadowStaticCasters(static_cast<uint32_t>(view), static_cast<uint8_t>(c), 0u);
                    modes.StaticCastersSinceThisFrame[c] = streams->NewestShadowStaticCasters(
                        static_cast<uint32_t>(view), static_cast<uint8_t>(c), streams->FrameStamp());
                }
            }
            modes.NearestUnderDraw =
                rs.DepthUnderDraw().Peek(static_cast<uint32_t>(view), static_cast<uint8_t>(DepthPassType::ShadowCascade), 0u);
            modes.NearestSkipped = ShadowMapRenderFeatureTestAccess::ConsumeCascadeCacheStats(feature, view).Cascades[0].Skipped;
            CountDepthDraws(rs, ringBefore, view, modes);
            modes.Fit = *feature.GetCachedFrameData(view);
            modes.Eye = eye;
            modes.Forward = look.Normalize();
            modes.FovY = fovY;
            for (uint32_t c = 0; c < cascades; ++c)
            {
                modes.Held[c] = ShadowMapRenderFeatureTestAccess::ContentFit(feature, view, c);
                if (modes.Held[c])
                    modes.HeldReach[c] =
                        ShadowMapRenderFeatureTestAccess::ReceiverReachWorld(feature, modes.Held[c]->OrthoHalfExtent);
                if (const GPUDrawStreamBuilder* streams = rs.GetDrawStreamBuilder())
                {
                    const uint32_t survivors = streams->PreviousFrameShadowSurvivors(
                        static_cast<uint32_t>(view), static_cast<uint8_t>(c), GPUDrawStreamBuilder::SlicePhase::A);
                    modes.Survivors[c] = survivors == GPUDrawStreamBuilder::kShadowSurvivorsUnknown ? 0u : survivors;
                }
            }
            if (const CascadeShadowCache::ViewOutcomeCounts* outcomes = feature.FindCascadeOutcomeCounts(view))
                modes.Outcomes = *outcomes;
            frameModes.push_back(modes);
            for (uint32_t c = 0; c < cascades; ++c)
            {
                const auto result = ShadowMapRenderFeatureTestAccess::ResolveVerify(feature, view, c);
                if (result)
                    results.push_back(*result);
            }
        }
        rs.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(cacheRoot, ec);
    }

  private:
    // Records each body on this thread in turn and adds the heap allocations it made.
    void RecordCountingAllocations(uint32_t count, FunctionRef<void(uint32_t)> body)
    {
        for (uint32_t i = 0; i < count; ++i)
        {
            const Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
            body(i);
            m_WorkerPassAllocations += allocations.Count();
            ++m_WorkerPasses;
        }
    }

    // Declares phase A of the camera prepass, the occlusion cull against a pyramid at the far depth, the scatter of the
    // instances that it recovered, and phase B of the prepass.
    void AddCameraPrepasses(RenderServices& rs, RenderGraph::RGFrame& frame, ViewId view, uint32_t samples,
                            RenderGraph::RGTexture& depth) const
    {
        TextureDesc depthDesc{};
        depthDesc.width = kCameraDepthWidth;
        depthDesc.height = kCameraDepthHeight;
        depthDesc.depth = 1;
        depthDesc.mipLevels = 1;
        depthDesc.arrayLayers = 1;
        depthDesc.sampleCount = samples;
        depthDesc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
        depthDesc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil | TextureUsage::ShaderResource);
        depth = frame.ImportPersistentTexture("CameraPrepass.Depth", depthDesc);
        ASSERT_TRUE(rs.AddWorldDepthPrepassForView(frame, view, depth, ReverseZ::kClearFar).IsValid());

        TextureDesc pyramidDesc = depthDesc;
        pyramidDesc.width = 1;
        pyramidDesc.height = 1;
        pyramidDesc.sampleCount = 1;
        pyramidDesc.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
        pyramidDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
        const RenderGraph::RGTexture pyramid = frame.ImportPersistentTexture("CameraPrepass.Pyramid", pyramidDesc);
        // The cleared color is ReverseZ::kClearFar: no instance is behind it.
        frame.AddPass(
            "CameraPrepass.FarPyramid", PassPhase::kWorldRender,
            [&](RenderGraph::RGPassBuilder& p) { p.AttachColor(0, pyramid, {.Load = RenderGraph::RGLoadOp::Clear}); },
            [](RenderGraph::RGContext&) {});
        rs.GetGPUCullingPipeline()->ScheduleOcclusionCullPass(frame, rs.GetGPUScene(), view, pyramid,
                                                              /*hzbMipCount=*/1u);
        ASSERT_TRUE(rs.ScheduleWorldOcclusionRecoverScatterForView(frame, view)) << "the view has no phase B slice";
        ASSERT_TRUE(rs.AddWorldDepthRecoverPassForView(frame, view, depth).IsValid());
        frame.MarkOutput(depth);
    }

    static MaterialDocument CasterDocument(const char* name, MaterialAlphaMode alphaMode)
    {
        MaterialDocument doc{};
        doc.materialName = name;
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "Surfaces/standard_pbr.glsl";
        doc.alphaMode = alphaMode;
        doc.doubleSided = true;
        if (alphaMode == MaterialAlphaMode::Mask)
            doc.properties["alphaCutoff"] = 0.5f;
        return doc;
    }

    // Three Mask cards that stand on the ground in front of the camera, then an opaque roof over the whole scene,
    // between the cards and the sun. Each material registers in that order.
    void AddCardsUnderARoof(RenderServices& rs, ViewId view, std::vector<WorldSubmissionRecord>& submissions)
    {
        constexpr std::array<const char*, 3> kCardNames{"ShadowOrderCardNear", "ShadowOrderCardMiddle",
                                                        "ShadowOrderCardFar"};
        for (size_t card = 0; card < kCardNames.size(); ++card)
        {
            Material* cardMaterial = rs.Materials().RegisterMaterialFromDocument(
                GUID::Generate(), CasterDocument(kCardNames[card], MaterialAlphaMode::Mask));
            ASSERT_NE(cardMaterial, nullptr);
            ASSERT_EQ(cardMaterial->GetAlphaMode(), MaterialAlphaMode::Mask);
            const float z = 10.0f + 10.0f * static_cast<float>(card);
            AddCaster(rs, view, submissions, MakeBoxMesh(kCardNames[card], {-10.0f, 0.0f, z}, {10.0f, 8.0f, z + 0.2f}),
                      cardMaterial, false);
        }
        Material* roofMaterial = rs.Materials().RegisterMaterialFromDocument(
            GUID::Generate(), CasterDocument("ShadowOrderRoof", MaterialAlphaMode::Opaque));
        ASSERT_NE(roofMaterial, nullptr);
        AddCaster(rs, view, submissions, MakeBoxMesh("ShadowOrderRoof", {-300.0f, 40.0f, -300.0f}, {300.0f, 41.0f, 300.0f}),
                  roofMaterial, false);
        m_RoofMaterial = roofMaterial->GetGpuSceneMaterialIndex();
    }

    // Asks for a readback of each cascade layer of the view's shadow map after the frame's passes.
    void RequestCascadeLayerReadbacks(RenderServices& rs, RenderGraph::RGFrame& frame, ViewId view, uint32_t cascades,
                                      std::vector<std::shared_ptr<RGReadbackTicket>>& tickets) const
    {
        const RenderGraph::RGTexture shadowMap = rs.GetShadowMapArrayRG(frame, view);
        ASSERT_TRUE(shadowMap.IsValid()) << "no cascade pass imported the view's shadow map";
        for (uint32_t layer = 0; layer < cascades; ++layer)
        {
            tickets.push_back(RequestTextureSubresourceReadbackRG(m_Device, frame, shadowMap, 0u, layer, 0u, 0u, 0u, 0u,
                                                                  "ShadowOrder.CascadeLayer"));
            ASSERT_TRUE(tickets.back()) << "layer " << layer;
        }
    }

    // Hashes the depth of the cascade layers into `modes`, and keeps each layer's depth.
    static void HashCascadeLayers(std::span<const std::shared_ptr<RGReadbackTicket>> tickets, FrameModes& modes)
    {
        uint64_t hash = Hashing::kFnv1a64OffsetBasis;
        for (const std::shared_ptr<RGReadbackTicket>& ticket : tickets)
        {
            ViewReadbackResult layer{};
            ASSERT_TRUE(ticket->TryGet(layer)) << "a cascade layer readback did not resolve";
            hash = Hashing::Fnv1a64(layer.pixels.data(), layer.pixels.size(), hash);
            ASSERT_EQ(layer.pixels.size(), static_cast<size_t>(kResolution) * kResolution * sizeof(float));
            std::vector<float>& depth = modes.CascadeDepth.emplace_back(static_cast<size_t>(kResolution) * kResolution);
            std::memcpy(depth.data(), layer.pixels.data(), layer.pixels.size());
        }
        modes.CascadeDepthHash = hash;
    }

    // Adds one shadow-casting instance of `mesh` under `material` to the GPU scene and to the view's submissions.
    static Mover AddInstance(RenderServices& rs, ViewId view, std::vector<WorldSubmissionRecord>& submissions,
                             const Mesh& mesh, MeshGPUHandle handle, Material* material, bool dynamic)
    {
        const MeshGPUEntry* entry = rs.GetMeshGPURegistry().Find(handle);
        EXPECT_NE(entry, nullptr);
        Mover mover{};
        GPUInstance& instance = mover.Record;
        instance.transform = Mathematics::Matrix4x4::Identity();
        instance.prevTransform = instance.transform;
        instance.normalMatrixCol0 = Mathematics::Vector3(1.0f, 0.0f, 0.0f);
        instance.normalMatrixCol1 = Mathematics::Vector4(0.0f, 1.0f, 0.0f, 0.0f);
        instance.normalMatrixCol2 = Mathematics::Vector4(0.0f, 0.0f, 1.0f, 0.0f);
        instance.renderLayerMask = 1u;
        instance.meshIndex = entry ? entry->gpuMeshIndex : 0u;
        instance.materialIndex = material->GetGpuSceneMaterialIndex();
        instance.flags = DepthClassInstanceFlagBits(rs.Materials().GetMaterialDepthClass(
                             material->GetGpuSceneMaterialIndex())) |
                         kInstanceFlagCastsShadows | (dynamic ? kInstanceFlagShadowDynamic : 0u) |
                         (PackWorldKey16(kWorldId) << 16);
        const Mathematics::BoundingBox bounds = Mathematics::BoundingBox::FromMinMax(
            Mathematics::Vector3(mesh.MinBounds[0], mesh.MinBounds[1], mesh.MinBounds[2]),
            Mathematics::Vector3(mesh.MaxBounds[0], mesh.MaxBounds[1], mesh.MaxBounds[2]));
        instance.boundingCenter = bounds.center;
        instance.boundingRadius = bounds.Radius();
        mover.Instance = rs.GetGPUScene()->AddInstance(instance);
        submissions.push_back(
            {view, handle, material, mover.Instance, RenderLayerMask::Default(), kSubmissionFlagCastShadows});
        return mover;
    }

    // Uploads this frame's palette of the eight-joint caster: bone 0 at rest, bone 1 moved kEightJointMove in x.
    static void PoseTheEightJointCaster(RenderServices& rs, Mover& caster)
    {
        SkinPaletteAtlas& atlas = rs.GetSkinPaletteAtlas();
        atlas.BeginFrame(rs.GetPerFrameWritePool(), 2u);
        // The atlas reads contiguous column-major floats, one 4x4 per bone.
        const std::array<Mathematics::Matrix4x4, 2> palette = {
            Mathematics::Matrix4x4::Identity(),
            Mathematics::Matrix4x4::Translation(Mathematics::Vector3(kEightJointMove, 0.0f, 0.0f))};
        SkinPalette matrices;
        matrices.Write().assign(palette[0].Data(), palette[0].Data() + 16 * palette.size());
        const PaletteAllocation pose = atlas.Upload(1u, matrices, 2u);
        ASSERT_TRUE(pose.valid);
        caster.Record.skinPaletteOffset = pose.OffsetInBones();
        rs.GetGPUScene()->UpdateInstance(caster.Instance, caster.Record);
    }

    // Registers `mesh` as a submesh of its own and adds one instance of it.
    static Mover AddCaster(RenderServices& rs, ViewId view, std::vector<WorldSubmissionRecord>& submissions,
                           const Mesh& mesh, Material* material, bool dynamic)
    {
        const MeshGPUHandle handle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
        return AddInstance(rs, view, submissions, mesh, handle, material, dynamic);
    }

    // Sets the direction of `sun` to the scene's sun turned by `turns` steps of kSunTurnStepRadians about the vertical.
    void TurnSunAboutTheVertical(ExtractedLight& sun, uint32_t turns) const
    {
        const double angle = kSunTurnStepRadians * static_cast<double>(turns);
        sun.directionWS[0] = static_cast<float>(m_SunDirection.x * std::cos(angle) + m_SunDirection.z * std::sin(angle));
        sun.directionWS[2] = static_cast<float>(m_SunDirection.z * std::cos(angle) - m_SunDirection.x * std::sin(angle));
    }

    // Translates the instance of `mover` by `offset` from its authored place.
    // Its old transform becomes its previous transform.
    static void MoveInstance(RenderServices& rs, Mover& mover, const Mathematics::Vector3& offset)
    {
        mover.Record.prevTransform = mover.Record.transform;
        mover.Record.transform = Mathematics::Matrix4x4::Translation(offset);
        rs.GetGPUScene()->UpdateInstance(mover.Instance, mover.Record);
    }

    IDevice* m_Device = nullptr;
    SceneCasters m_Casters = SceneCasters::Verify;
    float m_MaxShadowDistance = 100.0f;
    uint32_t m_RoofMaterial = 0;
    Mathematics::Vector3 m_SunDirection = kSunDirection;
    bool m_ReadCascadeDepth = false;
    bool m_TurnSunEachFrame = false;
    bool m_MovingContributor = false;
    bool m_FarDeformer = false;
    uint32_t m_ContributorFrames = 0;
    bool m_WitnessEveryPlan = false;
    bool m_RecordOnThreads = false;
    bool m_CountWorkerPassAllocations = false;
    uint64_t m_WorkerPasses = 0;
    uint64_t m_WorkerPassAllocations = 0;
    bool m_MirroredCutout = false;
    EightJointArm m_EightJointArm = EightJointArm::None;
    std::optional<size_t> m_PlanByteCap;
    bool m_CameraPrepasses = false;
    bool m_ReadCameraDepth = false;
    bool m_EndBuildsInsideAFrame = false;
};

// Runs the shared-mesh scene for a camera that pans every frame, so every cascade refits and draws. `materials` gets
// the materials of every depth draw, `draws` their number, and `table` one line for each frame.
void RunSharedMeshScene(IDevice* device, std::set<uint32_t>& materials, uint32_t& draws, std::string& table)
{
    constexpr size_t kFrames = 8u;
    const std::vector<Step> script(kFrames, Step::MoveCamera);
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    VerifyScene scene(device, SceneCasters::SharedMesh);
    ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frames));
    ASSERT_EQ(frames.size(), script.size());
    for (size_t frameIndex = 0; frameIndex < frames.size(); ++frameIndex)
    {
        const FrameModes& frame = frames[frameIndex];
        table += "frame " + std::to_string(frameIndex) + ": depth draws " + std::to_string(frame.DepthDraws) +
                 ", materials " + std::to_string(frame.DepthDrawMaterials.size()) + "\n";
        materials.insert(frame.DepthDrawMaterials.begin(), frame.DepthDrawMaterials.end());
        draws += frame.DepthDraws;
    }
    ::testing::Test::RecordProperty("shadowDepthDraws", draws);
    ::testing::Test::RecordProperty("shadowDepthDrawMaterials", materials.size());
}

} // namespace

// Drive the feature, not just the stream builder. The ground stays in view as the dynamic block moves.
TEST(StaticCasterLayerVerify, AFullCascadeWritesOnlyHeadsUntilTheNextCapture)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    const BufferHandle readback = device->CreateReadbackBuffer(sizeof(Testing::CascadeCommandCounts), "GroundCascadeCounts");
    ASSERT_TRUE(readback.IsValid());
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    VerifyScene scene(device.get(), SceneCasters::Verify);
    // Let the cascades capture in turn. Moving the wall invalidates the layer while both class ranges are live.
    std::vector<Step> script(20, Step::Sway);
    script[10] = Step::MoveStatic;
    scene.Run(script, results, frames, readback);
    device->DestroyBuffer(readback);
    if (HasFatalFailure())
        return;

    bool checkedFull = false;
    bool checkedCapture = false;
    for (const auto& frame : frames)
    {
        if (!frame.GroundCounts)
            continue;
        const auto [heads, still, moving] = *frame.GroundCounts;
        if (frame.Mode[1] == StaticCasterLayerMode::Full)
        {
            EXPECT_GT(heads, 0u);
            EXPECT_EQ(still + moving, 0u);
            checkedFull = true;
        }
        else if (checkedFull && frame.Mode[1] == StaticCasterLayerMode::Capture)
        {
            EXPECT_GT(heads, 0u);
            EXPECT_EQ(still + moving, heads);
            checkedCapture = true;
            break;
        }
    }
    EXPECT_TRUE(checkedFull);
    EXPECT_TRUE(checkedCapture);
}

// Still frames, a swaying dynamic caster, a moved static caster, a camera pan, an under-draw mark, a cascade-count
// change and back, and a count that changes after the slices registered: each cascade's Capture and Restore frames
// draw the same depth as one pass over every caster.
TEST(StaticCasterLayerVerify, EveryCaptureAndRestoreFrameMatchesTheFullDraw)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    // A still cascade is cached and draws nothing, so each change is followed by frames in which a dynamic caster
    // changes: the cascade draws every frame, and a kept layer can capture and restore. No caster of the scene deforms,
    // so the frames of a vegetation sway draw nothing.
    struct Phase
    {
        const char* Name;
        Step Event;
        Step Follow;
        uint32_t FollowFrames;
    };
    // A view captures one cascade a frame, so cascades that drop together capture in turn. Each phase after the
    // first has kTurns more frames: the last cascade to capture gets as many frames to restore as the first.
    constexpr uint32_t kTurns = kCascades - 1u;
    const std::array<Phase, 11> phases{{{"still", Step::Still, Step::Still, 2},
                                       {"sway", Step::Sway, Step::Sway, 6 + kTurns},
                                       {"static move", Step::MoveStatic, Step::Sway, 6 + kTurns},
                                       {"camera pan", Step::MoveCamera, Step::Sway, 6 + kTurns},
                                       {"under-draw", Step::UnderDraw, Step::Sway, 6 + kTurns},
                                       {"two cascades", Step::TwoCascades, Step::Sway, 6 + kTurns},
                                       {"all cascades", Step::AllCascades, Step::Sway, 6 + kTurns},
                                       {"late refit", Step::LateRefit, Step::Sway, 6 + kTurns},
                                       {"vegetation sway", Step::Deform, Step::Deform, 3},
                                       {"the block joins the static class", Step::JoinStatic, Step::DynamicChange,
                                        6 + kTurns},
                                       {"the block leaves the static class", Step::LeaveStatic, Step::Sway,
                                        6 + kTurns}}};
    std::vector<Step> script;
    std::vector<size_t> phaseOf;
    for (size_t p = 0; p < phases.size(); ++p)
    {
        script.push_back(phases[p].Event);
        script.insert(script.end(), phases[p].FollowFrames, phases[p].Follow);
        phaseOf.insert(phaseOf.end(), phases[p].FollowFrames + 1u, p);
    }
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frameModes;
    {
        VerifyScene scene(device.get(), SceneCasters::Verify);
        scene.Run(script, results, frameModes);
    }
    device->Shutdown();
    ASSERT_EQ(frameModes.size(), script.size());

    // Each result matches the mode its cascade drew in its frame, and no (frame, cascade) is verified twice.
    std::set<std::pair<uint64_t, uint32_t>> verified;
    for (const auto& r : results)
    {
        EXPECT_EQ(r.DifferingTexels, 0u) << "frame " << r.Frame << " mode " << static_cast<int>(r.Mode)
                                         << " cascade " << r.Cascade << " largest " << r.LargestDifference;
        EXPECT_GT(r.CoveredTexels, 0u) << "frame " << r.Frame << " cascade " << r.Cascade
                                       << ": the reference drew no caster";
        EXPECT_TRUE(verified.insert({r.Frame, r.Cascade}).second) << "frame " << r.Frame << " cascade " << r.Cascade;
        ASSERT_LT(r.Frame, frameModes.size());
        ASSERT_LT(r.Cascade, kCascades);
        EXPECT_TRUE(frameModes[r.Frame].Mode[r.Cascade] == r.Mode) << "frame " << r.Frame << " cascade " << r.Cascade;
    }
    std::vector<std::array<uint32_t, kCascades>> captures(phases.size());
    std::vector<std::array<uint32_t, kCascades>> restores(phases.size());
    for (size_t n = 0; n < script.size(); ++n)
    {
        for (uint32_t c = 0; c < frameModes[n].Cascades; ++c)
        {
            const std::optional<StaticCasterLayerMode> mode = frameModes[n].Mode[c];
            EXPECT_FALSE(script[n] == Step::Deform && mode.has_value())
                << "frame " << n << " cascade " << c << ": a sway that no deforming caster carries draws nothing";
            if (mode != StaticCasterLayerMode::Capture && mode != StaticCasterLayerMode::Restore)
                continue;
            EXPECT_TRUE(verified.contains({n, c})) << "frame " << n << " cascade " << c << " mode "
                                                   << static_cast<int>(*mode) << " has no verify result";
            ++(mode == StaticCasterLayerMode::Capture ? captures : restores)[phaseOf[n]][c];
        }
    }
    for (uint32_t c = 0; c < kCascades; ++c)
    {
        EXPECT_FALSE(frameModes.back().Mode[c] == StaticCasterLayerMode::Full)
            << "cascade " << c << ": the last frame keeps its static casters";
        EXPECT_FALSE(frameModes[phases[0].FollowFrames].Mode[c].has_value())
            << "cascade " << c << ": a still cascade is cached";
    }
    // The bar holds for each cascade the phase declares on its last frame.
    std::array<uint32_t, kCascades> totalCaptures{};
    std::array<uint32_t, kCascades> totalRestores{};
    size_t phaseEnd = 0;
    for (size_t p = 0; p < phases.size(); ++p)
    {
        phaseEnd += phases[p].FollowFrames + 1u;
        const uint32_t cascades = frameModes[phaseEnd - 1u].Cascades;
        for (uint32_t c = 0; c < cascades; ++c)
        {
            totalCaptures[c] += captures[p][c];
            totalRestores[c] += restores[p][c];
            if (p == 0 || phases[p].Follow == Step::Deform)
                continue;
            EXPECT_LE(captures[p][c], 1u) << phases[p].Name << ": cascade " << c
                                          << ": one capture holds until the static key changes";
            EXPECT_GE(restores[p][c], 3u) << phases[p].Name << ": cascade " << c
                                          << " restores on the frames that follow";
        }
    }
    for (uint32_t c = 0; c < kCascades; ++c)
    {
        RecordProperty("staticLayerCapturesCascade" + std::to_string(c), totalCaptures[c]);
        RecordProperty("staticLayerRestoresCascade" + std::to_string(c), totalRestores[c]);
        EXPECT_GE(totalCaptures[c], 5u) << "cascade " << c << ": a capture after each drop";
        EXPECT_GE(totalRestores[c], 20u) << "cascade " << c;
    }
    // One verified cascade frame is one cascade on one frame compared with its full draw.
    RecordProperty("staticLayerVerifiedCascadeFrames", results.size());
    EXPECT_EQ(results.size(), verified.size());
}

// A caster that sways in the far cascades only: the nearest cascade stays cached, and its kept layer equals the layer
// that it draws when its cache record drops. Each Capture and Restore frame of the far cascades matches the full draw.
TEST(StaticCasterLayerVerify, AFarSwayKeepsTheNearestCascadeCachedAndEqualToItsFullDraw)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    // The first frames draw every cascade and settle the cull.
    constexpr size_t kSettleFrames = 4;
    constexpr size_t kSwayFrames = 16;
    std::vector<Step> script(kSwayFrames, Step::Still);
    script.push_back(Step::DropCache);
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frameModes;
    {
        VerifyScene scene(device.get(), SceneCasters::Verify);
        scene.AddAFarDeformer();
        scene.ReadCascadeDepth();
        scene.Run(script, results, frameModes);
    }
    device->Shutdown();
    ASSERT_EQ(frameModes.size(), script.size());

    for (const auto& r : results)
        EXPECT_EQ(r.DifferingTexels, 0u) << "frame " << r.Frame << " mode " << static_cast<int>(r.Mode) << " cascade "
                                         << r.Cascade << " largest " << r.LargestDifference;
    uint32_t farDraws = 0;
    for (size_t n = kSettleFrames; n < kSwayFrames; ++n)
    {
        EXPECT_FALSE(frameModes[n].Mode[0].has_value()) << "frame " << n << ": no deforming caster reaches cascade 0";
        for (uint32_t c = 1; c < frameModes[n].Cascades; ++c)
            farDraws += frameModes[n].Mode[c].has_value() ? 1u : 0u;
    }
    EXPECT_GE(farDraws, kSwayFrames - kSettleFrames) << "the sway draws a far cascade in each frame";
    const FrameModes& cached = frameModes[kSwayFrames - 1u];
    const FrameModes& drawn = frameModes.back();
    ASSERT_TRUE(drawn.Mode[0].has_value()) << "a dropped cache record draws the nearest cascade";
    ASSERT_FALSE(cached.CascadeDepth.empty());
    ASSERT_FALSE(drawn.CascadeDepth.empty());
    EXPECT_TRUE(cached.CascadeDepth[0] == drawn.CascadeDepth[0]) << "the kept layer of cascade 0 equals its full draw";
}

// A sun that steps every kPeriod frames: one cascade captures on the frame of each step, and every capture and restore
// frame draws the same depth as one pass over every caster. The other cascades capture on the next frames. A frame whose
// cull ran at another camera captures nothing: its draw list came from another fit. The frame after it captures.
TEST(StaticCasterLayerVerify, ASteppedSunCapturesOnTheFrameOfTheStepAndEachLayerMatchesTheFullDraw)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    constexpr size_t kPeriod = 8;
    constexpr size_t kSteps = 3;
    std::vector<Step> script(kPeriod, Step::Sway);
    std::vector<size_t> stepFrames;
    for (size_t s = 0; s < kSteps; ++s)
    {
        stepFrames.push_back(script.size());
        script.push_back(Step::StepSun);
        script.insert(script.end(), kPeriod - 1u, Step::Sway);
    }
    const size_t asideFrame = stepFrames.back() + 1u;
    script[asideFrame] = Step::CullAside;
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frameModes;
    {
        VerifyScene scene(device.get(), SceneCasters::Verify);
        scene.Run(script, results, frameModes);
    }
    device->Shutdown();
    ASSERT_EQ(frameModes.size(), script.size());

    // Per frame: each cascade's mode (F, C, R, - for none) and whether the nearest cascade's fit equals the previous
    // frame's (=) or not (!).
    std::string table;
    for (size_t n = 0; n < frameModes.size(); ++n)
    {
        table += std::to_string(n) + ":";
        for (uint32_t c = 0; c < frameModes[n].Cascades; ++c)
            table += frameModes[n].Mode[c] ? "FCR"[static_cast<int>(*frameModes[n].Mode[c])] : '-';
        const bool fitEqual = n > 0 && std::memcmp(&frameModes[n].Fit.LightVPRel[0],
                                                   &frameModes[n - 1].Fit.LightVPRel[0],
                                                   sizeof(Mathematics::Matrix4x4)) == 0;
        table += fitEqual ? "= " : "! ";
    }
    SCOPED_TRACE(table);

    uint32_t restores = 0;
    for (const auto& r : results)
    {
        EXPECT_EQ(r.DifferingTexels, 0u) << "frame " << r.Frame << " mode " << static_cast<int>(r.Mode)
                                         << " cascade " << r.Cascade << " largest " << r.LargestDifference;
        restores += r.Mode == StaticCasterLayerMode::Restore ? 1u : 0u;
    }
    const auto captures = [&frameModes](size_t n)
    { return std::ranges::count(frameModes[n].Mode, std::optional(StaticCasterLayerMode::Capture)); };
    for (const size_t stepFrame : stepFrames)
        EXPECT_EQ(captures(stepFrame), 1) << "the step at frame " << stepFrame;
    EXPECT_EQ(captures(asideFrame), 0) << "the cull ran at another camera";
    EXPECT_EQ(captures(asideFrame + 1u), 1) << "the next frame, whose declaration reused the cull's fit";
    EXPECT_GT(restores, 0u);
    RecordProperty("staticLayerRestores", restores);
    // The keep rule reads the static count of the class-split scatters: the readback counts the static casters of the
    // nearest cascade.
    const uint32_t staticCasters = frameModes.back().StaticCasters[0];
    EXPECT_NE(staticCasters, GPUDrawStreamBuilder::kShadowSurvivorsUnknown);
    EXPECT_GT(staticCasters, 0u);
    RecordProperty("nearestStaticCasters", staticCasters);
}

// A sun that steps every kPeriod frames refits each cascade once per step. While a dynamic caster changes in every
// frame, a cascade draws its static casters from the step's frame to its capture, and the view captures one cascade a
// frame, the first one on the step's frame. While only the sun moves, a cascade draws once per step, and the depth that
// it then keeps equals the depth that it draws again.
TEST(StaticCasterLayerVerify, AStepOfTheSunDrawsTheStaticCastersOfACascadeOnceUntilItsCapture)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    constexpr size_t kSettleFrames = 12;
    constexpr size_t kPeriod = 6;
    constexpr size_t kSteps = 10;
    constexpr size_t kEnd = kSettleFrames + kSteps * kPeriod;
    struct Arm
    {
        const char* Name;
        SceneCasters Casters;
        Step Between;
        Step SunStep;
    };
    const Arm living{"living", SceneCasters::Verify, Step::Sway, Step::StepSun};
    const Arm quiet{"quiet", SceneCasters::Pillars, Step::Still, Step::StepSunAlone};
    for (const Arm& arm : {living, quiet})
    {
        SCOPED_TRACE(arm.Name);
        const bool sunAlone = arm.SunStep == Step::StepSunAlone;
        std::vector<Step> script(kEnd, arm.Between);
        for (size_t s = 0; s < kSteps; ++s)
            script[kSettleFrames + s * kPeriod] = arm.SunStep;
        if (sunAlone)
            script.push_back(Step::DropCache);
        std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
        std::vector<FrameModes> frames;
        {
            VerifyScene scene(device.get(), arm.Casters);
            if (sunAlone)
                scene.ReadCascadeDepth();
            ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frames));
        }
        ASSERT_EQ(frames.size(), script.size());
        for (const auto& r : results)
            EXPECT_EQ(r.DifferingTexels, 0u) << "frame " << r.Frame << " cascade " << r.Cascade;

        std::array<uint32_t, kCascades> staticDraws{};
        for (size_t n = kSettleFrames; n < kEnd; ++n)
            for (uint32_t c = 0; c < frames[n].Cascades; ++c)
                staticDraws[c] +=
                    frames[n].Mode[c] && *frames[n].Mode[c] != StaticCasterLayerMode::Restore ? 1u : 0u;
        for (uint32_t c = 0; c < kCascades; ++c)
            RecordProperty(std::string(arm.Name) + "StaticDrawsCascade" + std::to_string(c), staticDraws[c]);
        // The static casters of the cascades set the order of their captures, so the test sorts the counts.
        std::ranges::sort(staticDraws);
        for (uint32_t turn = 0; turn < kCascades; ++turn)
            EXPECT_EQ(staticDraws[turn], kSteps * (sunAlone ? 1u : turn + 1u)) << "capture turn " << turn;
        if (!sunAlone)
            continue;
        const FrameModes& kept = frames[kEnd - 1u];
        const FrameModes& drawn = frames[kEnd];
        ASSERT_EQ(kept.CascadeDepth.size(), kCascades);
        ASSERT_EQ(drawn.CascadeDepth.size(), kCascades);
        for (uint32_t c = 0; c < kCascades; ++c)
        {
            EXPECT_FALSE(kept.Mode[c].has_value()) << "cascade " << c;
            EXPECT_TRUE(drawn.Mode[c].has_value()) << "cascade " << c;
            EXPECT_TRUE(kept.CascadeDepth[c] == drawn.CascadeDepth[c]) << "cascade " << c;
        }
    }
    device->Shutdown();
}

// Among the pillars a farther cascade has more static casters. After a step of the sun each capture goes to the cascade
// with the most static casters of those that draw them in that frame, so the nearest cascade captures last.
TEST(StaticCasterLayerVerify, AfterAStepOfTheSunTheCascadeWithTheMostStaticCastersCapturesFirst)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    constexpr size_t kStepFrame = 12;
    std::vector<Step> script(kStepFrame + kCascades + 1u, Step::Sway);
    script[kStepFrame] = Step::StepSun;
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    {
        VerifyScene scene(device.get(), SceneCasters::PillarsAndBlock);
        ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frames));
    }
    device->Shutdown();
    ASSERT_EQ(frames.size(), script.size());

    std::vector<uint32_t> captureOrder;
    std::string table;
    for (size_t n = kStepFrame; n < frames.size(); ++n)
    {
        table += std::to_string(n) + ":";
        for (uint32_t c = 0; c < frames[n].Cascades; ++c)
        {
            table += frames[n].Mode[c] ? "FCR"[static_cast<int>(*frames[n].Mode[c])] : '-';
            if (frames[n].Mode[c] == StaticCasterLayerMode::Capture)
                captureOrder.push_back(c);
        }
        table += " ";
    }
    SCOPED_TRACE(table);
    const std::array<uint32_t, kCascades>& staticCasters = frames.back().StaticCasters;
    for (uint32_t c = 1; c < kCascades; ++c)
        ASSERT_GT(staticCasters[c], staticCasters[c - 1u]) << "cascade " << c;
    EXPECT_EQ(captureOrder, (std::vector<uint32_t>{3u, 2u, 1u, 0u}));
}

// (f) A scene with no static caster: each cascade's capture counts 0 static records, so every cascade turns its layer
// off. Then the view imports its static layers no more, and the pool frees them after its idle limit.
TEST(StaticCasterLayerVerify, AViewWhoseCascadesAllKeepNoLayerStopsImportingItAndThePoolFreesIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    // Enough frames for each cascade's capture and the count's readback, then the pool's idle limit.
    constexpr size_t kDecideFrames = 32u;
    constexpr size_t kFrames = kDecideFrames + RenderGraph::RGFrame::kPersistentMaxIdleFrames + 8u;
    const std::vector<Step> script(kFrames, Step::Sway);
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frameModes;
    VerifyScene scene(device.get(), SceneCasters::DynamicOnly);
    ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frameModes));
    ASSERT_EQ(frameModes.size(), kFrames);

    size_t lastImport = kFrames;
    std::array<uint32_t, kCascades> captures{};
    std::array<uint32_t, kCascades> emptyCounts{};
    for (size_t n = 0; n < kFrames; ++n)
    {
        if (frameModes[n].StaticLayersImported)
            lastImport = n;
        for (uint32_t c = 0; c < frameModes[n].Cascades; ++c)
        {
            captures[c] += frameModes[n].Mode[c] == StaticCasterLayerMode::Capture ? 1u : 0u;
            emptyCounts[c] += frameModes[n].StaticCasters[c] == 0u ? 1u : 0u;
        }
    }
    for (uint32_t c = 0; c < kCascades; ++c)
    {
        EXPECT_EQ(captures[c], 1u) << "cascade " << c << " captures once, and its count turns its layer off";
        EXPECT_GT(emptyCounts[c], 0u) << "cascade " << c << ": the readback counts 0 static records";
    }
    ASSERT_LT(lastImport, kDecideFrames) << "a cascade still imports the view's static layers";
    EXPECT_EQ(frameModes[lastImport].StaticLayerPoolBytes,
              uint64_t{kCascades} * kResolution * kResolution * sizeof(float))
        << "precondition: the pool held one D32 layer per cascade";
    for (uint32_t c = 0; c < kCascades; ++c)
        EXPECT_EQ(frameModes.back().Mode[c], StaticCasterLayerMode::Full) << "cascade " << c;
    EXPECT_EQ(frameModes.back().StaticLayerPoolBytes, 0u) << "the pool freed the view's static layers";
    RecordProperty("lastStaticLayerImportFrame", static_cast<int>(lastImport));
}

// A static count request opens at a scatter frame, and the reading lags it by the frames in flight. A reading of an
// earlier frame does not answer the request: in each frame whose newest reading counts a cascade, a request that opens
// at that frame still reads no count.
TEST(StaticCasterLayerVerify, AStaticCountFromBeforeTheRequestFrameDoesNotAnswerTheRequest)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    // Enough frames for each cascade's capture and the count's readback.
    const std::vector<Step> script(32, Step::Sway);
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frameModes;
    VerifyScene scene(device.get(), SceneCasters::Verify);
    ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frameModes));
    ASSERT_EQ(frameModes.size(), script.size());

    uint32_t countedFrames = 0;
    for (size_t n = 0; n < frameModes.size(); ++n)
    {
        for (uint32_t c = 0; c < frameModes[n].Cascades; ++c)
        {
            if (frameModes[n].StaticCasters[c] == GPUDrawStreamBuilder::kShadowSurvivorsUnknown)
                continue;
            ++countedFrames;
            EXPECT_EQ(frameModes[n].StaticCastersSinceThisFrame[c], GPUDrawStreamBuilder::kShadowSurvivorsUnknown)
                << "frame " << n << " cascade " << c << ": an older reading answered the request";
        }
    }
    EXPECT_GT(countedFrames, 0u) << "precondition: a reading counts the static casters of a cascade";
    RecordProperty("countedCascadeFrames", static_cast<int>(countedFrames));
}

// A depth producer's caster that writes depth and moves in each frame draws with the dynamic casters: no static layer
// holds it, so each restore frame draws the same depth as one pass over every caster and the contributor.
TEST(StaticCasterLayerVerify, AContributorThatWritesDepthNeverEntersTheStaticLayer)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    const std::vector<Step> script(16, Step::Sway);
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frameModes;
    uint32_t contributorFrames = 0;
    {
        VerifyScene scene(device.get(), SceneCasters::Verify);
        scene.MoveAContributorEachFrame();
        scene.Run(script, results, frameModes);
        contributorFrames = scene.ContributorFrames();
    }
    device->Shutdown();
    ASSERT_EQ(frameModes.size(), script.size());
    EXPECT_GE(contributorFrames, script.size() - 2u) << "the contributor's depth variant builds in the first frames";

    std::array<uint32_t, kCascades> restores{};
    for (const auto& r : results)
    {
        EXPECT_EQ(r.DifferingTexels, 0u) << "frame " << r.Frame << " mode " << static_cast<int>(r.Mode)
                                         << " cascade " << r.Cascade << " largest " << r.LargestDifference;
        if (r.Mode == StaticCasterLayerMode::Restore && r.Cascade < kCascades)
            ++restores[r.Cascade];
    }
    EXPECT_GE(restores[0], 3u) << "the nearest cascade, which holds the contributor, restores";
}

// One block in a far cascade leaves the nearest cascade empty while keeping the group live. The camera pans in two
// frames in a row: in the second, the recorder reads the first one's zero count, skips the draw walk, and marks
// EmptySlice. The cascade draws kQuietFramesForEmptySlice still frames, so the cache skips it from the third frame
// after the mark.
TEST(StaticCasterLayerVerify, AnEmptyCascadeIsMarkedAnEmptySliceAndTheCacheSkipsIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    std::vector<Step> script(12, Step::Still);
    script[4] = Step::MoveCamera;
    script[5] = Step::MoveCamera;
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    {
        VerifyScene scene(device.get(), SceneCasters::FarBlock);
        scene.Run(script, results, frames);
    }
    device->Shutdown();
    ASSERT_EQ(frames.size(), script.size());
    std::string table;
    size_t walkSkip = frames.size();
    for (size_t n = 0; n < frames.size(); ++n)
    {
        table += "frame " + std::to_string(n) + ": drawn " + std::to_string(frames[n].Mode[0].has_value()) +
                 ", count " + std::to_string(frames[n].NearestSurvivors) + ", mark " +
                 std::to_string(static_cast<int>(frames[n].NearestUnderDraw)) + ", skipped " +
                 std::to_string(frames[n].NearestSkipped) + "\n";
        if (walkSkip == frames.size() && frames[n].Mode[0] && frames[n].NearestSurvivors == 0u)
            walkSkip = n;
    }
    ASSERT_LT(walkSkip + 3u, frames.size()) << "the nearest cascade drew no frame with a known zero count\n" << table;
    EXPECT_EQ(frames[walkSkip].NearestUnderDraw, DepthUnderDrawKind::EmptySlice) << table;
    EXPECT_EQ(frames[walkSkip + 3u].NearestSkipped, 1u) << "three still frames after the mark, the cache skips\n"
                                                        << table;
    EXPECT_EQ(frames.back().NearestSkipped, 1u) << "the cache keeps skipping the still empty cascade\n" << table;
}

// A slow sun at a still camera: the nearest cascade keeps its layer while the sun's turn since that layer was drawn moves
// its shadows less than kLightTurnNeedTexels of its texel, and draws in the frame where the summed turn passes it.
TEST(StaticCasterLayerVerify, ASlowSunAddsUpItsTurnUntilTheNearestCascadeDraws)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    constexpr size_t kSettleFrames = 4u;
    constexpr size_t kTurnFrames = 24u;
    // The hold limit would draw the cascade by age alone after kLightTurnHoldMaxFrames.
    static_assert(kSettleFrames + kTurnFrames < CascadeMotionScheduler::kLightTurnHoldMaxFrames);
    std::vector<Step> script(kSettleFrames, Step::Still);
    script.insert(script.end(), kTurnFrames, Step::TurnSun);
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    {
        VerifyScene scene(device.get(), SceneCasters::Verify);
        scene.Run(script, results, frames);
    }
    device->Shutdown();
    ASSERT_EQ(frames.size(), script.size());
    // The still frames keep the layer drawn under the sun before any turn.
    ShadowMapRenderFeature::CascadeContentFit drawnWith{};
    drawnWith.LightDirection = frames[kSettleFrames - 1u].Fit.LightDirection;
    std::string table;
    uint32_t draws = 0;
    uint32_t holds = 0;
    for (size_t n = kSettleFrames; n < frames.size(); ++n)
    {
        const float need = ShadowMapRenderFeature::LightTurnNeedTexels(drawnWith, frames[n].Fit, 0u, kResolution);
        const bool drawn = frames[n].Mode[0].has_value();
        table += "frame " + std::to_string(n) + ": need " + std::to_string(need) + ", drawn " +
                 std::to_string(drawn) + "\n";
        EXPECT_EQ(drawn, need > CascadeMotionScheduler::kLightTurnNeedTexels) << "frame " << n;
        if (!drawn)
        {
            ++holds;
            continue;
        }
        ++draws;
        drawnWith.LightDirection = frames[n].Fit.LightDirection;
    }
    EXPECT_GE(draws, 2u) << table;
    EXPECT_GT(holds, draws) << table;
}

namespace
{
// What `cascade` did in frame `n` by the change of its outcome counts since frame n - 1: the outcome's name, and for a
// drawn frame its cause's log name after a colon. "none" when no count changed, or when the frame has no counts.
std::string CascadeOutcomeOfFrame(const std::vector<FrameModes>& frames, size_t n, uint32_t cascade)
{
    static constexpr const char* kOutcomeNames[] = {"drawn", "cached", "deferred", "held"};
    static_assert(std::size(kOutcomeNames) == static_cast<size_t>(CascadeFrameOutcome::OutcomeCount));
    if (!frames[n].Outcomes)
        return "none";
    const CascadeShadowCache::OutcomeCounts& now = (*frames[n].Outcomes)[cascade];
    const CascadeShadowCache::OutcomeCounts before =
        n > 0u && frames[n - 1u].Outcomes ? (*frames[n - 1u].Outcomes)[cascade] : CascadeShadowCache::OutcomeCounts{};
    std::string outcome = "none";
    for (size_t o = 0; o < now.Frames.size(); ++o)
        if (now.Frames[o] != before.Frames[o])
            outcome = now.Frames[o] == before.Frames[o] + 1u && outcome == "none" ? kOutcomeNames[o] : "several";
    for (size_t cause = 0; cause < now.DrawnCauses.size(); ++cause)
        if (now.DrawnCauses[cause] != before.DrawnCauses[cause])
            outcome += std::string(":") + CascadeCacheDirtyCauseName(static_cast<CascadeCacheDirtyCause>(cause));
    return outcome;
}
} // namespace

// With the scatter stats on, each cascade counts what it did in each frame. At rest every cascade stays cached; a
// moved static caster redraws every cascade once, and the redraw names the caster change; then each stays cached.
TEST(StaticCasterLayerVerify, EachCascadeCountsOneRedrawForACasterChangeAndStaysCachedAtRest)
{
    const Testing::ScopedEnvVar stats("GE_SCATTER_STATS", "1");
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    constexpr size_t kMoveFrame = 6u;
    std::vector<Step> script(kMoveFrame + 4u, Step::Still);
    script[kMoveFrame] = Step::MoveStatic;
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    {
        VerifyScene scene(device.get(), SceneCasters::Verify);
        scene.Run(script, results, frames);
    }
    device->Shutdown();
    ASSERT_EQ(frames.size(), script.size());
    std::string table;
    for (size_t n = 0; n < frames.size(); ++n)
    {
        table += "frame " + std::to_string(n) + ":";
        for (uint32_t c = 0; c < frames[n].Cascades; ++c)
            table += " " + CascadeOutcomeOfFrame(frames, n, c);
        table += "\n";
    }
    ASSERT_TRUE(frames.back().Outcomes) << "the feature counted no outcome with the stats on";
    const uint32_t cascades = frames[kMoveFrame].Cascades;
    for (uint32_t c = 0; c < cascades; ++c)
    {
        for (const size_t n : {kMoveFrame - 2u, kMoveFrame - 1u})
            EXPECT_EQ(CascadeOutcomeOfFrame(frames, n, c), "cached") << "cascade " << c << ", frame " << n << "\n"
                                                                     << table;
        EXPECT_EQ(CascadeOutcomeOfFrame(frames, kMoveFrame, c), "drawn:casters") << "cascade " << c << "\n" << table;
        for (size_t n = kMoveFrame + 1u; n < frames.size(); ++n)
            EXPECT_EQ(CascadeOutcomeOfFrame(frames, n, c), "cached") << "cascade " << c << ", frame " << n << "\n"
                                                                     << table;
    }
}

// With the scatter stats off the feature counts no cascade outcome, so the counts take no memory.
TEST(StaticCasterLayerVerify, WithTheScatterStatsOffNoCascadeOutcomeIsCounted)
{
    const Testing::ScopedEnvVar stats("GE_SCATTER_STATS", "");
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    const std::vector<Step> script = {Step::Still, Step::Still, Step::MoveStatic, Step::Still};
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    {
        VerifyScene scene(device.get(), SceneCasters::Verify);
        scene.Run(script, results, frames);
    }
    device->Shutdown();
    ASSERT_EQ(frames.size(), script.size());
    for (size_t n = 0; n < frames.size(); ++n)
    {
        EXPECT_GT(frames[n].Cascades, 0u) << "frame " << n;
        EXPECT_FALSE(frames[n].Outcomes) << "frame " << n;
    }
}

// Two opaque double-sided materials on one mesh put their casters in one shadow range of that mesh and side. The
// GPU-driven shadow pass draws that range once, under one of the materials: a second draw of the range draws every
// caster in it again.
TEST(StaticCasterLayerVerify, AShadowPassDrawsTheRangeThatTwoMaterialsOnOneMeshShareOnce)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    ASSERT_FALSE(RendererProfile::FromCapabilities(device->GetCapabilities()).IsCompat())
        << "the shared shadow range exists only on the GPU-driven path";
    std::set<uint32_t> materials;
    uint32_t draws = 0;
    std::string table;
    ASSERT_NO_FATAL_FAILURE(RunSharedMeshScene(device.get(), materials, draws, table));
    device->Shutdown();
    ASSERT_GT(draws, 0u) << "no shadow pass drew the mesh\n" << table;
    EXPECT_EQ(materials.size(), 1u) << "a shadow pass drew the shared range under each material\n" << table;
}

namespace
{
// The cascade layers of the last frame of the DynamicOnly scene with the eight-joint caster drawn as `arm`.
void EightJointCascades(IDevice* device, EightJointArm arm, std::vector<std::vector<float>>& layers)
{
    constexpr size_t kFrames = 6u;
    const std::vector<Step> script(kFrames, Step::MoveCamera);
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    VerifyScene scene(device, SceneCasters::DynamicOnly);
    scene.ReadCascadeDepth();
    scene.AddAnEightJointCaster(arm);
    ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frames));
    ASSERT_EQ(frames.size(), kFrames);
    ASSERT_FALSE(frames.back().CascadeDepth.empty()) << "the last frame read no cascade layer";
    layers = frames.back().CascadeDepth;
}

// The texels of all cascade layers whose depth differs by more than the rounding of one skinned position.
size_t TexelsThatDiffer(const std::vector<std::vector<float>>& a, const std::vector<std::vector<float>>& b)
{
    constexpr float kDepthTolerance = 1e-4f;
    size_t count = 0;
    for (size_t layer = 0; layer < std::min(a.size(), b.size()); ++layer)
        for (size_t texel = 0; texel < std::min(a[layer].size(), b[layer].size()); ++texel)
            count += std::abs(a[layer][texel] - b[layer][texel]) > kDepthTolerance ? 1u : 0u;
    return count;
}
} // namespace

// A caster whose points take 0.8 of their weight from a moved bone in the second influence set shadows where the same
// box posed on the processor shadows. The pose moves the shadow by many texels; the skinned draw differs from the posed
// one only at rounding. A shared program that blends the first set alone shrinks the box to 0.2 toward its origin.
TEST(StaticCasterLayerVerify, AnEightJointCasterShadowsWhereItsPoseOnTheProcessorShadows)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    ASSERT_FALSE(RendererProfile::FromCapabilities(device->GetCapabilities()).IsCompat())
        << "the shared depth program draws only on the GPU-driven path";
    std::vector<std::vector<float>> skinned;
    std::vector<std::vector<float>> posed;
    std::vector<std::vector<float>> bind;
    ASSERT_NO_FATAL_FAILURE(EightJointCascades(device.get(), EightJointArm::Skinned, skinned));
    ASSERT_NO_FATAL_FAILURE(EightJointCascades(device.get(), EightJointArm::PosedOnCpu, posed));
    ASSERT_NO_FATAL_FAILURE(EightJointCascades(device.get(), EightJointArm::BindOnCpu, bind));
    device->Shutdown();
    const size_t moved = TexelsThatDiffer(posed, bind);
    const size_t mismatched = TexelsThatDiffer(skinned, posed);
    ::testing::Test::RecordProperty("poseMovedTexels", static_cast<int>(moved));
    ::testing::Test::RecordProperty("skinnedMismatchedTexels", static_cast<int>(mismatched));
    ASSERT_GE(moved, 64u) << "the pose does not move the box's shadow: the row cannot tell the blends apart";
    EXPECT_LE(mismatched * 20u, moved) << mismatched << " texels of the skinned shadow differ from the posed one, "
                                       << moved << " move with the pose";
}

// The compatibility profile draws each batch from its own CPU instance list, so its shadow pass shares no range: each
// material on a mesh draws its own casters.
TEST(StaticCasterLayerVerify, ACompatibilityShadowPassDrawsEachMaterialOnOneMesh)
{
    std::unique_ptr<IDevice> device;
    {
        const Testing::ScopedEnvVar forceCompat("GE_FORCE_COMPAT", "1");
        device = CreateVulkanDeviceFast();
    }
    if (!device)
        GTEST_SKIP() << "No device available";
    ASSERT_TRUE(RendererProfile::FromCapabilities(device->GetCapabilities()).IsCompat());
    std::set<uint32_t> materials;
    uint32_t draws = 0;
    std::string table;
    {
        // RenderServices sets the process's shader compile profile from its device; the scope sets it back.
        TestSupport::ScopedCompatShaderProfile compatShaders;
        ASSERT_NO_FATAL_FAILURE(RunSharedMeshScene(device.get(), materials, draws, table));
    }
    device->Shutdown();
    ASSERT_GT(draws, 0u) << "no shadow pass drew the mesh\n" << table;
    EXPECT_EQ(materials.size(), 2u) << "a shadow pass left out the casters of one material\n" << table;
}

// At a 200 m shadow range, FarBlock overlaps cascade 0 in X and Y while staying disjoint downrange in Z.
// After two pans in a row, cascade 0 reports zero survivors, receives an EmptySlice mark, and is skipped by the cache.
TEST(StaticCasterLayerVerify, AnEmptyCascadeAt200mRangeIsMarkedAnEmptySliceAndTheCacheSkipsIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    constexpr float kWideShadowRangeMeters = 200.0f;
    std::vector<Step> script(12, Step::Still);
    script[4] = Step::MoveCamera;
    script[5] = Step::MoveCamera;
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    {
        VerifyScene scene(device.get(), SceneCasters::FarBlock, kWideShadowRangeMeters);
        scene.Run(script, results, frames);
    }
    device->Shutdown();
    ASSERT_EQ(frames.size(), script.size());
    std::string table;
    size_t walkSkip = frames.size();
    for (size_t frameIndex = 0; frameIndex < frames.size(); ++frameIndex)
    {
        table += "frame " + std::to_string(frameIndex) + ": drawn " +
                 std::to_string(frames[frameIndex].Mode[0].has_value()) + ", count " +
                 std::to_string(frames[frameIndex].NearestSurvivors) + ", mark " +
                 std::to_string(static_cast<int>(frames[frameIndex].NearestUnderDraw)) + ", skipped " +
                 std::to_string(frames[frameIndex].NearestSkipped) + "\n";
        if (walkSkip == frames.size() && frames[frameIndex].Mode[0] && frames[frameIndex].NearestSurvivors == 0u)
            walkSkip = frameIndex;
    }
    ASSERT_LT(walkSkip + 3u, frames.size()) << "the nearest cascade drew no frame with a known zero count\n" << table;
    EXPECT_EQ(frames[walkSkip].NearestUnderDraw, DepthUnderDrawKind::EmptySlice) << table;
    EXPECT_EQ(frames[walkSkip + 3u].NearestSkipped, 1u) << table;
    EXPECT_EQ(frames.back().NearestSkipped, 1u) << table;
}

// A caster 2000 m to the side stays outside all four cascades at a 200 m shadow range. No cull passes it. A cascade
// draws an empty command until it knows that count, and then the cache skips still frames.
TEST(StaticCasterLayerVerify, ACasterBeyondAllCascadesAt200mReachesNoCascade)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    constexpr float kWideShadowRangeMeters = 200.0f;
    std::vector<Step> script(10, Step::Still);
    script[4] = Step::MoveCamera;
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    {
        VerifyScene scene(device.get(), SceneCasters::BeyondAllCascades, kWideShadowRangeMeters);
        scene.Run(script, results, frames);
    }
    device->Shutdown();
    ASSERT_EQ(frames.size(), script.size());
    size_t countedFrames = 0;
    for (size_t frameIndex = 0; frameIndex < frames.size(); ++frameIndex)
    {
        const FrameModes& frame = frames[frameIndex];
        for (uint32_t cascade = 0; cascade < kCascades; ++cascade)
            EXPECT_EQ(frame.PreviousCasters[cascade], 0u) << "frame " << frameIndex << ", cascade " << cascade;
        if (frame.NearestSurvivors != GPUDrawStreamBuilder::kShadowSurvivorsUnknown)
            ++countedFrames;
    }
    EXPECT_GT(countedFrames, 0u) << "no cull of the nearest cascade reported its count";
    EXPECT_EQ(frames.back().DepthDraws, 0u);
    EXPECT_EQ(frames.back().NearestSkipped, 1u);
}

// The cutout cards' batch keys come before the roof's, and the roof covers every cascade. Each shadow pass draws the
// roof before the cards, so the early depth test can reject a card fragment behind the roof before its alpha test
// runs. The cascades hold the same depth in either order: the property records their hash.
TEST(StaticCasterLayerVerify, AShadowPassDrawsTheRoofBeforeTheCutoutCardsUnderIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    ASSERT_FALSE(RendererProfile::FromCapabilities(device->GetCapabilities()).IsCompat())
        << "the scene reads the GPU-driven shadow path";
    // The camera pans every frame, so every cascade refits and draws.
    const std::vector<Step> script(6, Step::MoveCamera);
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    uint32_t roof = 0;
    {
        VerifyScene scene(device.get(), SceneCasters::CardsUnderARoof);
        scene.Run(script, results, frames);
        roof = scene.RoofMaterial();
    }
    device->Shutdown();
    if (HasFatalFailure())
        return;
    ASSERT_EQ(frames.size(), script.size());

    std::string table;
    uint64_t depthHash = Hashing::kFnv1a64OffsetBasis;
    for (size_t frameIndex = 0; frameIndex < frames.size(); ++frameIndex)
    {
        const FrameModes& frame = frames[frameIndex];
        table += "frame " + std::to_string(frameIndex) + ": order";
        for (const uint32_t material : frame.DepthDrawOrder)
            table += material == roof ? " roof" : " card";
        table += "\n";
        if (frame.CascadeDepthHash)
            depthHash = Hashing::Fnv1a64Value(depthHash, *frame.CascadeDepthHash);
    }
    ::testing::Test::RecordProperty("cascadeDepthFnv1a", std::to_string(depthHash));

    // Every pass draws the roof. A pass that draws it first puts it at the start of the frame's order.
    bool drewCards = false;
    for (size_t frameIndex = 0; frameIndex < frames.size(); ++frameIndex)
    {
        const std::vector<uint32_t>& order = frames[frameIndex].DepthDrawOrder;
        if (std::ranges::all_of(order, [roof](uint32_t material) { return material == roof; }))
            continue;
        drewCards = true;
        EXPECT_EQ(order.front(), roof) << "frame " << frameIndex
                                       << ": a shadow pass drew a cutout card before the roof over it\n"
                                       << table;
    }
    EXPECT_TRUE(drewCards) << "no shadow pass drew a card: the scene cannot be judged\n" << table;
}

namespace
{

// How far to the side of the eye's column the sun glare reads each cascade (SunGlareConstants.h).
constexpr float kGlareColumnWorld = Rendering::SunGlareColumnReachWorld(Rendering::kSunAngularRadiusRad);
// How far inside a reader edge of an outline a point must be, in light NDC: float rounding.
constexpr float kOutlineTolerance = 1.0e-4f;

// A visible receiver of a frame of the Pillars scene, and its view depth.
struct ReceiverSample
{
    Mathematics::Vector3 Position;
    float ViewDepth = 0.0f;
};

// The first hit on the ground or a pillar along each ray of a 32 by 18 grid through the frame's camera, out to the
// shadow distance.
std::vector<ReceiverSample> CastPillarReceivers(const FrameModes& frame)
{
    constexpr uint32_t kColumns = 32u;
    constexpr uint32_t kRows = 18u;
    const std::vector<Mathematics::AABB> pillars = PillarBoxes();
    const Mathematics::Vector3 right = Mathematics::Vector3::Cross({0.0f, 1.0f, 0.0f}, frame.Forward).Normalize();
    const Mathematics::Vector3 up = Mathematics::Vector3::Cross(frame.Forward, right).Normalize();
    const float tanHalfY = std::tan(frame.FovY * 0.5f);
    std::vector<ReceiverSample> receivers;
    for (uint32_t row = 0; row < kRows; ++row)
    {
        for (uint32_t column = 0; column < kColumns; ++column)
        {
            const float x = (static_cast<float>(column) + 0.5f) / kColumns * 2.0f - 1.0f;
            const float y = 1.0f - (static_cast<float>(row) + 0.5f) / kRows * 2.0f;
            Mathematics::Ray3D ray;
            ray.origin = frame.Eye;
            ray.direction = (frame.Forward + right * (x * tanHalfY * kAspect) + up * (y * tanHalfY)).Normalize();
            float nearest = ray.direction.y < 0.0f ? -frame.Eye.y / ray.direction.y : std::numeric_limits<float>::max();
            for (const Mathematics::AABB& pillar : pillars)
            {
                float tMin = 0.0f;
                float tMax = 0.0f;
                if (Mathematics::IntersectRayAABB(ray, pillar, tMin, tMax) && tMin > 0.0f)
                    nearest = std::min(nearest, tMin);
            }
            if (nearest == std::numeric_limits<float>::max())
                continue;
            const Mathematics::Vector3 position = frame.Eye + ray.direction * nearest;
            const float depth = Mathematics::Vector3::Dot(position - frame.Eye, frame.Forward);
            if (depth <= frame.Fit.MaxShadowDistance)
                receivers.push_back({position, depth});
        }
    }
    return receivers;
}

// The view depths over which the frame selects cascade c: its own range and the blend band before it
// (shadow_sampling.glsl).
void SelectionWindow(const CascadeFrameData& fit, uint32_t c, float& lo, float& hi)
{
    lo = c > 0 ? fit.SplitDistances[c - 1] - ShadowMapRenderFeature::CascadeBlendBand(fit, c - 1) : 0.0f;
    hi = c + 1 == fit.NumCascades ? fit.MaxShadowDistance : fit.SplitDistances[c];
}

// The light NDC of `position` in the depth that `held` describes.
Mathematics::Vector3 HeldNdc(const ShadowMapRenderFeature::CascadeContentFit& held, const Mathematics::Vector3& position)
{
    const Mathematics::Vector4 clip = held.LightVP.Transform(Mathematics::Vector4{position.x, position.y, position.z, 1.0f});
    return {clip.x / clip.w, clip.y / clip.w, clip.z / clip.w};
}

// True when the map of the light view-projection `lightVP` holds `position`.
bool MapHolds(const Mathematics::Matrix4x4& lightVP, const Mathematics::Vector3& position)
{
    const Mathematics::Vector4 clip = lightVP.Transform(Mathematics::Vector4{position.x, position.y, position.z, 1.0f});
    return std::abs(clip.x / clip.w) <= 1.0f && std::abs(clip.y / clip.w) <= 1.0f;
}

// Counts the places at `reachNdc` around `position`, in eight directions, that a reader edge of the held outline culls.
// `outsideHeldMap` counts the places outside the held map, which read lit (the side planes miss them too). `checked`
// counts the places that the frame's own fit holds; a place that it does not hold counts in none.
uint32_t CountCulledPlacesAround(const ShadowMapRenderFeature::CascadeContentFit& held,
                                 const Mathematics::Matrix4x4& frameLightVP, const Mathematics::Vector3& position,
                                 float reachNdc, uint32_t& checked, uint32_t& outsideHeldMap)
{
    const Mathematics::Vector3 ndc = HeldNdc(held, position);
    const Mathematics::Matrix4x4 heldToWorld = Mathematics::Inverse(held.LightVP);
    const CascadeCasterOutline& outline = held.CasterOutline;
    uint32_t culled = 0;
    for (int direction = 0; direction < 8; ++direction)
    {
        const float angle = static_cast<float>(direction) * 0.25f * 3.14159265f;
        const float x = ndc.x + std::cos(angle) * reachNdc;
        const float y = ndc.y + std::sin(angle) * reachNdc;
        const Mathematics::Vector4 place = heldToWorld.Transform(Mathematics::Vector4{x, y, ndc.z, 1.0f});
        if (!MapHolds(frameLightVP, Mathematics::Vector3{place.x / place.w, place.y / place.w, place.z / place.w}))
            continue;
        ++checked;
        if (std::abs(x) > 1.0f || std::abs(y) > 1.0f)
        {
            ++outsideHeldMap;
            continue;
        }
        for (uint32_t edge = 0; edge < outline.EdgeCount; ++edge)
        {
            const Mathematics::Vector3& line = outline.Edges[edge];
            if ((outline.ReaderEdgeMask >> edge & 1u) != 0u && line.x * x + line.y * y + line.z < -kOutlineTolerance)
            {
                ++culled;
                break;
            }
        }
    }
    return culled;
}

// The places that a lookup of the frame reads and the outline of the depth that its cascade holds culled: around each
// receiver in a cascade's selection window at the reach of a lookup, and around the eye at the sun glare's reach.
// `checked` counts the places, `outsideHeldMap` those outside the map of the depth held.
uint32_t CountReadPlacesCulled(const FrameModes& frame, const std::vector<ReceiverSample>& receivers, uint32_t& checked,
                               uint32_t& outsideHeldMap)
{
    uint32_t culled = 0;
    for (uint32_t c = 0; c < frame.Cascades; ++c)
    {
        if (!frame.Held[c])
            continue;
        const ShadowMapRenderFeature::CascadeContentFit& held = *frame.Held[c];
        float lo = 0.0f;
        float hi = 0.0f;
        SelectionWindow(frame.Fit, c, lo, hi);
        const float reachNdc = frame.HeldReach[c] / held.OrthoHalfExtent;
        for (const ReceiverSample& receiver : receivers)
        {
            if (receiver.ViewDepth >= lo && receiver.ViewDepth <= hi)
                culled += CountCulledPlacesAround(held, frame.Fit.LightVP[c], receiver.Position, reachNdc, checked,
                                                  outsideHeldMap);
        }
        culled += CountCulledPlacesAround(held, frame.Fit.LightVP[c], frame.Eye, kGlareColumnWorld / held.OrthoHalfExtent,
                                          checked, outsideHeldMap);
    }
    return culled;
}

// What one run of a script draws and reads: per cascade the passes and the casters drawn (a pass's casters are those
// that its cull passed, which the next drawn frame reads back), the cascades sampled through an older fit, and the
// places that the lookups read, with those that the held outline lost and those outside the held map.
struct ScriptCounts
{
    std::array<uint32_t, kCascades> Passes{};
    std::array<uint32_t, kCascades> Casters{};
    uint32_t OlderFitSamples = 0;
    uint32_t PlacesChecked = 0;
    uint32_t PlacesLost = 0;
    uint32_t PlacesOutsideHeldMap = 0;
};

// Runs the Pillars scene through `script`, with the sun turning in each frame when `sunTurnsEachFrame`, and counts it.
// With `expectKept`, expects that after each drawn frame the depth that each cascade holds keeps every place that a
// lookup of the frame reads.
void CountScript(IDevice* device, const std::vector<Step>& script, bool sunTurnsEachFrame, bool expectKept,
                 ScriptCounts& counts)
{
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    std::vector<FrameModes> frames;
    VerifyScene scene(device, SceneCasters::Pillars);
    if (sunTurnsEachFrame)
        scene.TurnSunEachFrame();
    ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frames));
    ASSERT_EQ(frames.size(), script.size());
    counts = {};
    for (size_t n = 0; n < frames.size(); ++n)
    {
        const FrameModes& frame = frames[n];
        if (frame.Cascades == 0)
            continue;
        for (uint32_t c = 0; c < frame.Cascades; ++c)
        {
            counts.Passes[c] += frame.Mode[c].has_value() ? 1u : 0u;
            if (frame.Mode[c] && n + 1 < frames.size() && frames[n + 1].Cascades != 0)
                counts.Casters[c] += frames[n + 1].PreviousCasters[c];
            if (frame.Held[c] && std::memcmp(frame.Held[c]->LightVP.Data(), frame.Fit.LightVP[c].Data(),
                                             16 * sizeof(float)) != 0)
                ++counts.OlderFitSamples;
        }
        uint32_t checked = 0;
        const uint32_t lost =
            CountReadPlacesCulled(frame, CastPillarReceivers(frame), checked, counts.PlacesOutsideHeldMap);
        if (expectKept)
            EXPECT_EQ(lost, 0u) << "frame " << n << ": " << lost << " of " << checked
                                << " places that a lookup reads lie outside the outline of the depth it reads";
        counts.PlacesChecked += checked;
        counts.PlacesLost += lost;
    }
    EXPECT_GT(counts.PlacesChecked, 0u);
}

// Records `counts` as test properties named after `arm`.
void RecordScriptCounts(const std::string& arm, const ScriptCounts& counts)
{
    ::testing::Test::RecordProperty(arm + "PlacesChecked", counts.PlacesChecked);
    ::testing::Test::RecordProperty(arm + "PlacesLost", counts.PlacesLost);
    ::testing::Test::RecordProperty(arm + "PlacesOutsideHeldMap", counts.PlacesOutsideHeldMap);
    ::testing::Test::RecordProperty(arm + "OlderFitSamples", counts.OlderFitSamples);
    for (uint32_t c = 0; c < kCascades; ++c)
    {
        ::testing::Test::RecordProperty(arm + "Passes" + std::to_string(c), counts.Passes[c]);
        ::testing::Test::RecordProperty(arm + "Casters" + std::to_string(c), counts.Casters[c]);
    }
}

// Expects that after each drawn frame of `script`, under a sun that turns in each frame, the outline of the depth that
// each cascade holds keeps every place that a lookup of the frame reads. Under a still sun a held depth has no outline.
void ExpectHeldOutlinesKeepEveryLookup(IDevice* device, const std::vector<Step>& script)
{
    ScriptCounts counts;
    ASSERT_NO_FATAL_FAILURE(CountScript(device, script, /*sunTurnsEachFrame=*/true, /*expectKept=*/true, counts));
    RecordScriptCounts("", counts);
}

// Runs `script` without the outline cull (GE_SHADOW_OUTLINE_CULL=0: the cull and the motion plan of the side planes
// only) and with it. With the cull, every lookup keeps its casters, and each cascade draws no more passes and no more
// casters, and is sampled through an older fit as often. A place outside the held map reads lit in both.
void ExpectTheOutlineCullDrawsNoMore(IDevice* device, const std::vector<Step>& script, bool sunTurnsEachFrame)
{
    ScriptCounts sidePlanes;
    {
        const Testing::ScopedEnvVar off("GE_SHADOW_OUTLINE_CULL", "0");
        ASSERT_NO_FATAL_FAILURE(CountScript(device, script, sunTurnsEachFrame, /*expectKept=*/false, sidePlanes));
    }
    ScriptCounts outline;
    ASSERT_NO_FATAL_FAILURE(CountScript(device, script, sunTurnsEachFrame, /*expectKept=*/true, outline));
    RecordScriptCounts("sidePlanes", sidePlanes);
    RecordScriptCounts("outline", outline);
    for (uint32_t c = 0; c < kCascades; ++c)
    {
        EXPECT_LE(outline.Passes[c], sidePlanes.Passes[c]) << "cascade " << c;
        EXPECT_LE(outline.Casters[c], sidePlanes.Casters[c]) << "cascade " << c;
    }
    EXPECT_EQ(outline.OlderFitSamples, sidePlanes.OlderFitSamples);
    EXPECT_LE(outline.PlacesOutsideHeldMap, sidePlanes.PlacesOutsideHeldMap);
}

} // namespace

TEST(StaticCasterLayerVerify, AfterATurnOfAnySpeedEveryCascadeKeepsItsLookupsAndDrawsNoMoreThanWithoutTheOutline)
{
    // A cascade that the motion plan defers keeps the depth that its older cull drew. Its outline holds the camera of
    // each frame that it may serve at the camera's last step, so slow turns keep it; a fast turn moves the lookups out
    // of it, and the cascade draws in that frame.
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    std::vector<Step> script(3, Step::Still);
    script.insert(script.end(), 12, Step::TurnSlow);
    script.insert(script.end(), 4, Step::TurnFast);
    script.insert(script.end(), 6, Step::TurnSlow);
    script.insert(script.end(), 2, Step::TurnFast);
    ExpectTheOutlineCullDrawsNoMore(device.get(), script, /*sunTurnsEachFrame=*/false);
}

TEST(StaticCasterLayerVerify, UnderASunThatTurnsEachFrameASteadyTurnKeepsItsLookupsAndDrawsNoMoreThanWithoutTheOutline)
{
    // Each cascade refits in each frame, and a deferred one is sampled through its own older light direction. The
    // camera turns at one rate, which the outlines of the held depths hold: a change of rate draws a cascade whose
    // deferral would sample a held depth without the casters of a place that the frame reads.
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    std::vector<Step> script(3, Step::Still);
    script.insert(script.end(), 20, Step::TurnSlow);
    ExpectTheOutlineCullDrawsNoMore(device.get(), script, /*sunTurnsEachFrame=*/true);
}

TEST(StaticCasterLayerVerify, AfterATeleportEveryCascadeKeepsTheCastersOfTheLookupsThatReadIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    const std::vector<Step> script{Step::Still, Step::Still, Step::Still, Step::Teleport, Step::Still,
                                   Step::TurnSlow, Step::Teleport, Step::TurnSlow, Step::Still};
    ExpectHeldOutlinesKeepEveryLookup(device.get(), script);
}

TEST(StaticCasterLayerVerify, AfterTheViewWidensEveryCascadeKeepsTheCastersOfTheLookupsThatReadIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    const std::vector<Step> script{Step::Still, Step::Still, Step::Still, Step::TurnSlow,
                                   Step::WidenView, Step::Still, Step::TurnSlow, Step::Still};
    ExpectHeldOutlinesKeepEveryLookup(device.get(), script);
}

TEST(StaticCasterLayerVerify, AfterFramesThatDoNotDrawTheViewEveryCascadeKeepsTheCastersOfTheLookupsThatReadIt)
{
    // The camera turns fast in each frame that does not draw the view; the view draws again with the depth of before.
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    const std::vector<Step> script{Step::Still,  Step::Still,  Step::Still,    Step::Hidden, Step::TurnSlow,
                                   Step::Hidden, Step::Hidden, Step::Hidden,   Step::Still,  Step::TurnSlow,
                                   Step::Still};
    ExpectHeldOutlinesKeepEveryLookup(device.get(), script);
}

namespace
{

// The shadow term at each receiver of a frame in each cascade that selects it: the fraction of the texels within a
// lookup's reach of the receiver's texel whose depth lies nearer the light than the receiver (reverse-Z: greater).
// `terms` gets one value per (cascade, receiver) pair in a fixed order.
void ShadowTerms(const FrameModes& frame, const std::vector<ReceiverSample>& receivers, std::vector<float>& terms)
{
    terms.clear();
    for (uint32_t c = 0; c < frame.Cascades && c < frame.CascadeDepth.size(); ++c)
    {
        if (!frame.Held[c])
            continue;
        const ShadowMapRenderFeature::CascadeContentFit& held = *frame.Held[c];
        const float* depth = frame.CascadeDepth[c].data();
        float lo = 0.0f;
        float hi = 0.0f;
        SelectionWindow(frame.Fit, c, lo, hi);
        const float texel = 2.0f * held.OrthoHalfExtent / static_cast<float>(kResolution);
        const int reach = static_cast<int>(std::ceil(frame.HeldReach[c] / texel));
        for (const ReceiverSample& receiver : receivers)
        {
            if (receiver.ViewDepth < lo || receiver.ViewDepth > hi)
                continue;
            const Mathematics::Vector3 ndc = HeldNdc(held, receiver.Position);
            if (std::abs(ndc.x) > 1.0f || std::abs(ndc.y) > 1.0f)
                continue;
            // shadow_sampling.glsl: uv = ndc * 0.5 + 0.5 with v flipped.
            const int u = static_cast<int>((ndc.x * 0.5f + 0.5f) * kResolution);
            const int v = static_cast<int>((0.5f - ndc.y * 0.5f) * kResolution);
            uint32_t nearer = 0;
            uint32_t read = 0;
            for (int y = std::max(v - reach, 0); y <= std::min(v + reach, static_cast<int>(kResolution) - 1); ++y)
            {
                for (int x = std::max(u - reach, 0); x <= std::min(u + reach, static_cast<int>(kResolution) - 1); ++x)
                {
                    ++read;
                    nearer += depth[static_cast<size_t>(y) * kResolution + static_cast<size_t>(x)] > ndc.z ? 1u : 0u;
                }
            }
            terms.push_back(static_cast<float>(nearer) / static_cast<float>(read));
        }
    }
}

// Runs the Pillars scene through `script` from `sun`, turning the sun in each frame, with the outline cull on or off
// and no motion deferral, and reads its cascade depth.
void RunPillarsForTerms(IDevice* device, const Mathematics::Vector3& sun, const std::vector<Step>& script,
                        bool outlineCull, std::vector<FrameModes>& frames)
{
    std::optional<Testing::ScopedEnvVar> off;
    if (!outlineCull)
        off.emplace("GE_SHADOW_OUTLINE_CULL", "0");
    const Testing::ScopedEnvVar noDeferral("GE_SHADOW_MOTION_CAP", "0");
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    VerifyScene scene(device, SceneCasters::Pillars);
    scene.SetSunDirection(sun);
    scene.TurnSunEachFrame();
    scene.ReadCascadeDepth();
    ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frames));
    ASSERT_EQ(frames.size(), script.size());
}

} // namespace

TEST(StaticCasterLayerVerify, TheOutlineCullKeepsTheShadowOfEveryVisibleReceiverAndDrawsFewerCasters)
{
    // A sun that turns each frame refits each cascade with an outline; a still sun keeps every caster. With no motion
    // deferral, the cull on and off draw the same cascades and give the same shadow term at each visible receiver under
    // four suns; the cull never draws more casters and, over the four suns, draws fewer. The reuse tests check held depth.
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    const std::vector<Step> script{Step::Still,    Step::Still,    Step::TurnSlow, Step::TurnFast,
                                   Step::TurnSlow, Step::Teleport, Step::WidenView, Step::TurnSlow};
    uint64_t culledTotal = 0;
    uint64_t keptTotal = 0;
    struct Sun
    {
        const char* Name;
        std::string Key;
        Mathematics::Vector3 Direction;
    };
    for (const Sun& sun : {Sun{"high", "High", Mathematics::Vector3{0.1f, -0.97f, 0.2f}.Normalize()},
                           Sun{"the scene's", "Scene", kSunDirection},
                           Sun{"10 degrees, behind", "LowBehind", Mathematics::Vector3{0.1f, -0.18f, 0.98f}.Normalize()},
                           Sun{"11 degrees, to the side", "LowSide",
                               Mathematics::Vector3{0.97f, -0.2f, 0.1f}.Normalize()}})
    {
        SCOPED_TRACE(sun.Name);
        std::vector<FrameModes> culled;
        std::vector<FrameModes> kept;
        ASSERT_NO_FATAL_FAILURE(RunPillarsForTerms(device.get(), sun.Direction, script, true, culled));
        ASSERT_NO_FATAL_FAILURE(RunPillarsForTerms(device.get(), sun.Direction, script, false, kept));
        uint32_t compared = 0;
        uint32_t changed = 0;
        uint64_t survivorsCulled = 0;
        uint64_t survivorsKept = 0;
        std::vector<float> termsCulled;
        std::vector<float> termsKept;
        for (size_t n = 0; n < script.size(); ++n)
        {
            for (uint32_t c = 0; c < kCascades; ++c)
            {
                survivorsCulled += culled[n].Survivors[c];
                survivorsKept += kept[n].Survivors[c];
            }
            if (culled[n].CascadeDepth.empty() || kept[n].CascadeDepth.empty())
                continue;
            ASSERT_EQ(culled[n].Cascades, kept[n].Cascades) << "frame " << n;
            for (uint32_t c = 0; c < culled[n].Cascades; ++c)
            {
                ASSERT_EQ(culled[n].Held[c].has_value(), kept[n].Held[c].has_value()) << "frame " << n;
                if (culled[n].Held[c])
                    ASSERT_EQ(std::memcmp(culled[n].Held[c]->LightVP.Data(), kept[n].Held[c]->LightVP.Data(),
                                          16 * sizeof(float)),
                              0)
                        << "frame " << n << ", cascade " << c << ": the two arms hold depth of different fits";
            }
            const std::vector<ReceiverSample> receivers = CastPillarReceivers(culled[n]);
            ShadowTerms(culled[n], receivers, termsCulled);
            ShadowTerms(kept[n], receivers, termsKept);
            ASSERT_EQ(termsCulled.size(), termsKept.size());
            for (size_t i = 0; i < termsCulled.size(); ++i)
                changed += termsCulled[i] != termsKept[i] ? 1u : 0u;
            compared += static_cast<uint32_t>(termsCulled.size());
        }
        EXPECT_GT(compared, 0u);
        EXPECT_EQ(changed, 0u) << "of " << compared << " shadow terms at visible receivers";
        EXPECT_LE(survivorsCulled, survivorsKept);
        culledTotal += survivorsCulled;
        keptTotal += survivorsKept;
        ::testing::Test::RecordProperty("survivorsCulled" + sun.Key, std::to_string(survivorsCulled));
        ::testing::Test::RecordProperty("survivorsKept" + sun.Key, std::to_string(survivorsKept));
        ::testing::Test::RecordProperty("termsCompared" + sun.Key, std::to_string(compared));
    }
    EXPECT_LT(culledTotal, keptTotal) << "the outline culled no caster under any sun";
}

// The kept depth draw plans (DepthDrawPlanCache) of the cascade passes and of the camera prepass.
namespace
{
// The frames that the plan tests let warm up: the depth variants compile, every cascade draws in each mode it takes and
// each plan slot builds a complete plan.
constexpr size_t kPlanWarmFrames = 10u;

// The sum of the plan work of frames [first, end).
PlanWork PlanWorkOf(const std::vector<FrameModes>& frames, size_t first, size_t end)
{
    PlanWork sum{};
    for (size_t n = first; n < end && n < frames.size(); ++n)
    {
        const PlanWork& work = frames[n].Plans;
        sum.Builds += work.Builds;
        sum.Reuses += work.Reuses;
        sum.Witnesses += work.Witnesses;
        sum.KeysWalked += work.KeysWalked;
        sum.BatchLookups += work.BatchLookups;
        sum.PipelineResolves += work.PipelineResolves;
        for (size_t reason = 0; reason < sum.BuildsByReason.size(); ++reason)
            sum.BuildsByReason[reason] += work.BuildsByReason[reason];
    }
    return sum;
}

// One line for each frame: its builds, reuses, depth draws and the heap allocations of its worker-recordable passes.
std::string PlanWorkTable(const std::vector<FrameModes>& frames)
{
    std::string table;
    for (size_t n = 0; n < frames.size(); ++n)
        table += "frame " + std::to_string(n) + ": builds " + std::to_string(frames[n].Plans.Builds) + ", reuses " +
                 std::to_string(frames[n].Plans.Reuses) + ", draws " + std::to_string(frames[n].DepthDraws) +
                 ", worker-pass allocations " + std::to_string(frames[n].WorkerPassAllocations) + "\n";
    return table;
}

// The scene of a plan script: its casters, whether it adds the mirrored cutout caster, whether the view declares its
// camera prepasses, whether the pipeline builds of a RepublishCutout end inside a frame, and whether each reused plan
// is checked against a fresh build.
struct PlanScene
{
    SceneCasters Casters = SceneCasters::DynamicOnly;
    bool MirroredCutout = false;
    bool CameraPrepasses = false;
    bool EndBuildsInsideAFrame = false;
    bool WitnessEveryPlan = true;
};

// Runs `script` over `planScene`.
void RunPlanScript(const std::vector<Step>& script, std::vector<FrameModes>& frames, PlanScene planScene = {})
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    VerifyScene scene(device.get(), planScene.Casters);
    if (planScene.WitnessEveryPlan)
        scene.WitnessEveryPlan();
    if (planScene.MirroredCutout)
        scene.AddAMirroredCutoutCaster();
    if (planScene.CameraPrepasses)
        scene.DeclareCameraPrepasses();
    if (planScene.EndBuildsInsideAFrame)
        scene.EndRepublishedBuildsInsideAFrame();
    ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frames));
    ASSERT_EQ(frames.size(), script.size());
}

// Runs the scene of dynamic casters: the block sways in every frame but `changeFrame`, which takes `change`.
void RunPlanScript(Step change, size_t changeFrame, size_t frameCount, std::vector<FrameModes>& frames,
                   PlanScene planScene = {})
{
    std::vector<Step> script(frameCount, Step::Sway);
    script[changeFrame] = change;
    RunPlanScript(script, frames, planScene);
}

// Checks that the plans settled at the end: the last frames build nothing, resolve no pipeline and reuse plans.
void ExpectThePlansSettle(const std::vector<FrameModes>& frames)
{
    const PlanWork settled = PlanWorkOf(frames, frames.size() - 3u, frames.size());
    EXPECT_EQ(settled.Builds, 0u) << "the plans did not settle after the change\n" << PlanWorkTable(frames);
    EXPECT_EQ(settled.PipelineResolves, 0u) << "a settled plan keeps each pipeline that it draws";
    EXPECT_GT(settled.Reuses, 0u) << PlanWorkTable(frames);
}

// Checks that the change of `changeFrame` built again only plans of `reason`, at least one, and that the frames at the
// end reuse every plan.
void ExpectTheChangeRebuildsItsPlans(const std::vector<FrameModes>& frames, size_t changeFrame,
                                     DepthPlanBuildReason reason)
{
    const PlanWork change = frames[changeFrame].Plans;
    EXPECT_GT(change.BuildsFor(reason), 0u) << "the change built no plan again";
    EXPECT_EQ(change.RebuildsOfKeptPlans(), change.BuildsFor(reason)) << "a kept plan built again for another input";
    ExpectThePlansSettle(frames);
}

// Checks that the change of `changeFrame` and the frame after it built no kept plan again.
void ExpectTheChangeKeepsEveryPlan(const std::vector<FrameModes>& frames, size_t changeFrame)
{
    const PlanWork change = PlanWorkOf(frames, changeFrame, changeFrame + 2u);
    EXPECT_EQ(change.RebuildsOfKeptPlans(), 0u);
    EXPECT_GT(change.Reuses, 0u);
}
} // namespace

// A cascade pass whose inputs repeat emits its kept plan: it walks no key, looks up no batch and resolves no pipeline.
// The witness checks each reused plan against a fresh build of the frame and finds it equal.
TEST(DepthDrawPlans, ARepeatedCascadePassWalksNoKeyLooksUpNoBatchAndResolvesNoPipeline)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(Step::Sway, 0u, 18u, frames));
    if (frames.empty())
        return;
    const PlanWork first = PlanWorkOf(frames, 0u, 1u);
    const PlanWork repeated = PlanWorkOf(frames, kPlanWarmFrames, frames.size());
    EXPECT_GT(first.KeysWalked, 0u);
    EXPECT_GT(repeated.Reuses, 0u);
    EXPECT_EQ(repeated.Builds, 0u);
    EXPECT_EQ(repeated.KeysWalked, 0u);
    EXPECT_EQ(repeated.BatchLookups, 0u);
    EXPECT_EQ(repeated.PipelineResolves, 0u);
#ifndef NDEBUG
    EXPECT_EQ(repeated.Witnesses, repeated.Reuses) << "the witness checked each reused plan";
#endif
    uint32_t draws = 0;
    for (size_t n = kPlanWarmFrames; n < frames.size(); ++n)
        draws += frames[n].DepthDraws;
    EXPECT_GT(draws, 0u) << "the reused plans drew";
    ::testing::Test::RecordProperty("firstFrameKeysWalked", std::to_string(first.KeysWalked));
    ::testing::Test::RecordProperty("firstFrameBatchLookups", std::to_string(first.BatchLookups));
    ::testing::Test::RecordProperty("firstFramePipelineResolves", std::to_string(first.PipelineResolves));
    ::testing::Test::RecordProperty("repeatedReuses", std::to_string(repeated.Reuses));
    ::testing::Test::RecordProperty("repeatedKeysWalked", std::to_string(repeated.KeysWalked));
    ::testing::Test::RecordProperty("repeatedBatchLookups", std::to_string(repeated.BatchLookups));
    ::testing::Test::RecordProperty("repeatedPipelineResolves", std::to_string(repeated.PipelineResolves));
}

// Warm frames that reuse the kept plans make no heap allocation while their worker-recordable passes, the cascade
// passes among them, record. A still run longer than kIdleSlotFrames, in which the cached cascades declare no pass,
// keeps the plans and their storage: the passes that come back reuse them.
TEST(DepthDrawPlans, WarmCascadePassesThatReuseThePlansAllocateNothing)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    constexpr size_t kStillFrames = DepthDrawPlanCache::kIdleSlotFrames + 4u;
    constexpr size_t kResumeFrame = kPlanWarmFrames + kStillFrames;
    std::vector<Step> script(kPlanWarmFrames, Step::Sway);
    script.insert(script.end(), kStillFrames, Step::Still);
    script.insert(script.end(), 8u, Step::Sway);
    std::vector<FrameModes> frames;
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    VerifyScene scene(device.get(), SceneCasters::DynamicOnly);
    scene.CountWorkerPassAllocations();
    ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, frames));
    const PlanWork still = PlanWorkOf(frames, kPlanWarmFrames, kResumeFrame);
    EXPECT_EQ(still.Builds + still.Reuses, 0u) << "a cascade pass recorded in the still run\n" << PlanWorkTable(frames);
    const PlanWork resumed = PlanWorkOf(frames, kResumeFrame, frames.size());
    EXPECT_GT(resumed.Reuses, 0u) << PlanWorkTable(frames);
    EXPECT_EQ(resumed.BuildsFor(DepthPlanBuildReason::NewSlot), 0u) << "a slot lost its plan in the still run";
    uint64_t allocations = 0;
    uint64_t passes = 0;
    uint64_t reuses = 0;
    for (size_t n = kPlanWarmFrames; n < frames.size(); ++n)
    {
        allocations += frames[n].WorkerPassAllocations;
        passes += frames[n].WorkerPasses;
        reuses += frames[n].Plans.Reuses;
    }
    EXPECT_GT(reuses, 0u);
    EXPECT_GE(passes, reuses) << "every cascade pass recorded through the counting record";
    EXPECT_EQ(allocations, 0u) << "over " << frames.size() - kPlanWarmFrames << " warm frames\n" << PlanWorkTable(frames);
    ::testing::Test::RecordProperty("warmWorkerPasses", std::to_string(passes));
    ::testing::Test::RecordProperty("warmWorkerPassAllocations", std::to_string(allocations));
}

// Cascade passes whose plans do not fit under the byte cap build on the scratch arena in each frame: warm frames make
// no heap allocation while the passes record.
TEST(DepthDrawPlans, CascadePassesOverThePlanByteCapAllocateNothing)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    std::vector<FrameModes> frames;
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    VerifyScene scene(device.get(), SceneCasters::DynamicOnly);
    scene.CountWorkerPassAllocations();
    // No plan fits: every slot is evicted after the first frame.
    scene.CapPlanBytes(1u);
    ASSERT_NO_FATAL_FAILURE(scene.Run(std::vector<Step>(18u, Step::Sway), results, frames));
    uint64_t allocations = 0;
    for (size_t n = kPlanWarmFrames; n < frames.size(); ++n)
        allocations += frames[n].WorkerPassAllocations;
    const PlanWork warm = PlanWorkOf(frames, kPlanWarmFrames, frames.size());
    EXPECT_GT(warm.Builds, 0u) << "the passes built their plans\n" << PlanWorkTable(frames);
    EXPECT_EQ(warm.Reuses, 0u) << "a plan was kept over the cap";
    EXPECT_EQ(allocations, 0u) << "over " << frames.size() - kPlanWarmFrames << " warm frames\n" << PlanWorkTable(frames);
    ::testing::Test::RecordProperty("overCapWarmBuilds", std::to_string(warm.Builds));
    ::testing::Test::RecordProperty("overCapWarmWorkerPassAllocations", std::to_string(allocations));
}

// A caster that leaves the view's caster spans builds the view's cascade plans again, for their spans alone.
TEST(DepthDrawPlans, ACasterThatLeavesTheCasterSpansBuildsThePlansAgain)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(Step::DropCaster, kPlanWarmFrames, kPlanWarmFrames + 6u, frames));
    if (!frames.empty())
        ExpectTheChangeRebuildsItsPlans(frames, kPlanWarmFrames, DepthPlanBuildReason::Spans);
}

// A material that registers again with another vertex color rule builds the plans again, for their materials alone.
TEST(DepthDrawPlans, AChangedMaterialBuildsThePlansAgain)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(Step::ChangeMaterial, kPlanWarmFrames, kPlanWarmFrames + 12u, frames));
    if (!frames.empty())
        ExpectTheChangeRebuildsItsPlans(frames, kPlanWarmFrames, DepthPlanBuildReason::Materials);
}

// Variants that the variant cache evicts build the plans again, for their pipeline caches alone.
TEST(DepthDrawPlans, EvictedPipelineVariantsBuildThePlansAgain)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(Step::EvictVariants, kPlanWarmFrames, kPlanWarmFrames + 12u, frames));
    if (!frames.empty())
        ExpectTheChangeRebuildsItsPlans(frames, kPlanWarmFrames, DepthPlanBuildReason::PipelineCaches);
}

// A mesh that registers moves the mesh content revision and builds the plans again, for their meshes alone.
TEST(DepthDrawPlans, ARegisteredMeshBuildsThePlansAgain)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(Step::RegisterMesh, kPlanWarmFrames, kPlanWarmFrames + 12u, frames));
    if (!frames.empty())
        ExpectTheChangeRebuildsItsPlans(frames, kPlanWarmFrames, DepthPlanBuildReason::Meshes);
}

// The cutout material compiles its unchanged shader again: its depth variant publishes again with an equal pipeline
// id and new set layouts. The publish moves the variant cache epoch, and the kept plans build again.
TEST(DepthDrawPlans, AnEqualIdPublishOfADepthVariantBuildsThePlansAgain)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(
        RunPlanScript(Step::EditCutout, kPlanWarmFrames, kPlanWarmFrames + 12u, frames, {.MirroredCutout = true}));
    if (frames.empty())
        return;
    const uint64_t epochAtTheChange = frames[kPlanWarmFrames].VariantCacheEpoch;
    bool epochMoved = false;
    for (size_t n = kPlanWarmFrames + 1u; n < frames.size(); ++n)
        epochMoved = epochMoved || frames[n].VariantCacheEpoch != epochAtTheChange;
    EXPECT_TRUE(epochMoved) << "the publish replaced the set layouts that the kept plans point at";
    EXPECT_GT(PlanWorkOf(frames, kPlanWarmFrames + 1u, frames.size()).RebuildsOfKeptPlans(), 0u)
        << PlanWorkTable(frames);
    ExpectThePlansSettle(frames);
}

// The cutout material changes its surface shader: its depth variant publishes a new pipeline that is cold for the
// cascade passes, which draw the previous unit meanwhile. The new pipeline then turns warm, which moves the pipeline
// readiness alone, and the plans build again for it.
TEST(DepthDrawPlans, APipelineThatTurnsReadyBuildsThePlansAgain)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(Step::RepublishCutout, kPlanWarmFrames, kPlanWarmFrames + 12u, frames,
                                          {.MirroredCutout = true}));
    if (frames.empty())
        return;
    uint64_t readinessAlone = 0;
    for (size_t n = kPlanWarmFrames + 1u; n < frames.size(); ++n)
    {
        if (frames[n].VariantCacheEpoch == frames[n - 1u].VariantCacheEpoch)
            readinessAlone += frames[n].Plans.BuildsFor(DepthPlanBuildReason::PipelineReadiness);
    }
    EXPECT_GT(readinessAlone, 0u) << "no plan built again in a frame that moved only the readiness\n"
                                  << PlanWorkTable(frames);
    ExpectThePlansSettle(frames);
}

// A sun that steps by many texels moves every cascade's fit and keeps every plan.
// A mirrored single-sided cutout caster draws through the kept plans with the mirrored pipeline; the witness checks it.
TEST(DepthDrawPlans, ASteppedSunKeepsEveryPlan)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(
        RunPlanScript(Step::StepSun, kPlanWarmFrames, kPlanWarmFrames + 4u, frames, {.MirroredCutout = true}));
    if (frames.empty())
        return;
    ExpectTheChangeKeepsEveryPlan(frames, kPlanWarmFrames);
    EXPECT_GT(frames.back().KeptMirroredPackets, 0u) << "no kept plan draws the mirrored cutout caster";
}

// A camera that pans refits every cascade and keeps every plan.
TEST(DepthDrawPlans, ARefitOfEveryCascadeKeepsEveryPlan)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(Step::MoveCamera, kPlanWarmFrames, kPlanWarmFrames + 4u, frames));
    if (!frames.empty())
        ExpectTheChangeKeepsEveryPlan(frames, kPlanWarmFrames);
}

// A block that joins the static casters changes the static-layer mode of its cascades: a pass of another mode takes
// a plan slot of its own, and no kept plan builds again.
TEST(DepthDrawPlans, AChangedStaticLayerModeKeepsEveryPlan)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(Step::JoinStatic, 2u * kPlanWarmFrames, 2u * kPlanWarmFrames + 6u, frames,
                                          {SceneCasters::Verify}));
    if (frames.empty())
        return;
    const size_t changeFrame = 2u * kPlanWarmFrames;
    EXPECT_EQ(PlanWorkOf(frames, changeFrame, frames.size()).RebuildsOfKeptPlans(), 0u);
    bool modeChanged = false;
    for (size_t n = changeFrame; n < frames.size(); ++n)
        modeChanged = modeChanged || frames[n].Mode != frames[changeFrame - 1u].Mode;
    EXPECT_TRUE(modeChanged) << "no cascade changed its static-layer mode";
}

// The plans of a scene of many casters: one slot for each cascade pass of the view, far under the byte cap.
TEST(DepthDrawPlans, ThePlansOfAFieldOfPillarsStayFarUnderTheByteCap)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    std::vector<FrameModes> frames;
    std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
    VerifyScene scene(device.get(), SceneCasters::Pillars);
    ASSERT_NO_FATAL_FAILURE(scene.Run(std::vector<Step>(8u, Step::MoveCamera), results, frames));
    const FrameModes& last = frames.back();
    EXPECT_GT(last.PlanSlots, 0u);
    EXPECT_LE(last.PlanSlots, 3u * kCascades) << "a Full, a static and a dynamic pass of each cascade at most";
    EXPECT_LT(last.RetainedPlanBytes, DepthDrawPlanCache::kRetainedByteCap / 16u);
    ::testing::Test::RecordProperty("planSlots", std::to_string(last.PlanSlots));
    ::testing::Test::RecordProperty("retainedPlanBytes", std::to_string(last.RetainedPlanBytes));
    ::testing::Test::RecordProperty("slotBytes", std::to_string(sizeof(DepthDrawPlanSlot)));
    ::testing::Test::RecordProperty("packetBytes", std::to_string(sizeof(DepthDrawPacket)));
}

// Passes that record on threads of their own reuse their plans as inline passes do, and draw the same cascade depth.
TEST(DepthDrawPlans, PassesThatRecordOnOtherThreadsReuseThePlansAndDrawTheSameDepth)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    const std::vector<Step> script(14u, Step::Sway);
    std::array<std::vector<FrameModes>, 2> arms;
    for (size_t arm = 0; arm < arms.size(); ++arm)
    {
        std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
        VerifyScene scene(device.get(), SceneCasters::DynamicOnly);
        scene.WitnessEveryPlan();
        scene.ReadCascadeDepth();
        if (arm == 1u)
            scene.RecordOnThreads();
        ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, arms[arm]));
        ASSERT_EQ(arms[arm].size(), script.size());
    }
    for (size_t n = 0; n < script.size(); ++n)
    {
        ASSERT_EQ(arms[0][n].DepthDraws, arms[1][n].DepthDraws) << "frame " << n;
        ASSERT_EQ(arms[0][n].CascadeDepthHash, arms[1][n].CascadeDepthHash) << "frame " << n;
    }
    const PlanWork inlineWork = PlanWorkOf(arms[0], kPlanWarmFrames, script.size());
    const PlanWork threadWork = PlanWorkOf(arms[1], kPlanWarmFrames, script.size());
    EXPECT_GT(threadWork.Reuses, 0u);
    EXPECT_EQ(threadWork.Reuses, inlineWork.Reuses);
    EXPECT_EQ(threadWork.Builds, 0u);
}

// The camera prepass keeps one plan for phase A and one for phase B. Still frames, whose cascades draw nothing, and
// frames whose camera pans both walk no key, look up no batch and resolve no pipeline. The witness checks each reused
// plan, heads, mirrored heads and crossfade tails, against a fresh build of the frame and finds it equal.
TEST(DepthDrawPlans, ARepeatedCameraPrepassWalksNoKeyLooksUpNoBatchAndResolvesNoPipeline)
{
    constexpr size_t kStillEnd = kPlanWarmFrames + 3u;
    std::vector<Step> script(kPlanWarmFrames, Step::Sway);
    script.insert(script.end(), kStillEnd - kPlanWarmFrames, Step::Still);
    script.insert(script.end(), 5u, Step::MoveCamera);
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(script, frames, {.MirroredCutout = true, .CameraPrepasses = true}));
    if (frames.empty())
        return;
    for (size_t n = kPlanWarmFrames; n < kStillEnd; ++n)
    {
        EXPECT_EQ(frames[n].Plans.Reuses, 2u) << "phases A and B of the prepass, frame " << n << "\n"
                                              << PlanWorkTable(frames);
        EXPECT_GT(frames[n].DepthDraws, 0u) << "the reused plans drew nothing in frame " << n;
    }
    const PlanWork moving = PlanWorkOf(frames, kStillEnd, frames.size());
    EXPECT_GT(moving.Reuses, 2u * (frames.size() - kStillEnd)) << "the prepasses and the cascades of the moving camera";
    const PlanWork warm = PlanWorkOf(frames, kPlanWarmFrames, frames.size());
    EXPECT_EQ(warm.Builds, 0u) << PlanWorkTable(frames);
    EXPECT_EQ(warm.KeysWalked, 0u);
    EXPECT_EQ(warm.BatchLookups, 0u);
    EXPECT_EQ(warm.PipelineResolves, 0u);
#ifndef NDEBUG
    EXPECT_EQ(warm.Witnesses, warm.Reuses) << "the witness checked each reused plan";
#endif
    EXPECT_GT(frames.back().KeptMirroredPackets, 0u) << "no kept plan draws the mirrored cutout caster";
    EXPECT_GT(frames.back().KeptTailPackets, 0u) << "no kept plan draws a crossfade tail";
    ::testing::Test::RecordProperty("warmReuses", std::to_string(warm.Reuses));
    ::testing::Test::RecordProperty("warmBuilds", std::to_string(warm.Builds));
    ::testing::Test::RecordProperty("warmKeysWalked", std::to_string(warm.KeysWalked));
    ::testing::Test::RecordProperty("warmBatchLookups", std::to_string(warm.BatchLookups));
    ::testing::Test::RecordProperty("warmPipelineResolves", std::to_string(warm.PipelineResolves));
}

// Over a caster that sways and then under a camera that pans, the prepasses that reuse their plans write the same depth
// as prepasses that build their plan in each frame. Frames that record the same passes allocate nothing.
TEST(DepthDrawPlans, CameraPrepassesThatReuseThePlansDrawTheSameDepthAndAllocateNothing)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    // The device makes a command list for each worker pass until its lists cycle, about 13 frames.
    constexpr size_t kWarmFrames = kPlanWarmFrames + 6u;
    constexpr size_t kPanFrame = kWarmFrames + 5u;
    std::vector<Step> script(kPanFrame, Step::Sway);
    script.insert(script.end(), 4u, Step::MoveCamera);
    std::array<std::vector<FrameModes>, 2> arms;
    for (size_t arm = 0; arm < arms.size(); ++arm)
    {
        std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult> results;
        VerifyScene scene(device.get(), SceneCasters::DynamicOnly);
        scene.AddAMirroredCutoutCaster();
        scene.DeclareCameraPrepasses();
        scene.ReadCameraDepth();
        scene.CountWorkerPassAllocations();
        // The second arm keeps no plan: every slot is evicted after the first frame.
        if (arm == 1u)
            scene.CapPlanBytes(1u);
        ASSERT_NO_FATAL_FAILURE(scene.Run(script, results, arms[arm]));
        ASSERT_EQ(arms[arm].size(), script.size());
    }
    uint64_t allocations = 0;
    std::set<uint64_t> depths;
    for (size_t n = kWarmFrames; n < script.size(); ++n)
    {
        ASSERT_TRUE(arms[0][n].CameraDepthHash && arms[1][n].CameraDepthHash) << "frame " << n;
        EXPECT_EQ(*arms[0][n].CameraDepthHash, *arms[1][n].CameraDepthHash) << "frame " << n;
        depths.insert(*arms[0][n].CameraDepthHash);
        if (n < kPanFrame)
            allocations += arms[0][n].WorkerPassAllocations;
    }
    EXPECT_EQ(depths.size(), script.size() - kWarmFrames) << "the camera depth changes in each frame";
    EXPECT_EQ(allocations, 0u) << PlanWorkTable(arms[0]);
    const PlanWork kept = PlanWorkOf(arms[0], kWarmFrames, script.size());
    const PlanWork built = PlanWorkOf(arms[1], kWarmFrames, script.size());
    EXPECT_EQ(kept.Builds, 0u) << PlanWorkTable(arms[0]);
    EXPECT_GE(kept.Reuses, 2u * (script.size() - kWarmFrames)) << PlanWorkTable(arms[0]);
    EXPECT_EQ(built.Reuses, 0u) << PlanWorkTable(arms[1]);
    EXPECT_GE(built.Builds, 2u * (script.size() - kWarmFrames)) << PlanWorkTable(arms[1]);
    ::testing::Test::RecordProperty("cameraDepthsCompared", std::to_string(script.size() - kWarmFrames));
    ::testing::Test::RecordProperty("keptArmAllocations", std::to_string(allocations));
}

// A caster that leaves the view leaves the camera's key spans: both prepasses build their plans again, for their spans
// alone, and draw it no more. In the still frames before and after the change, only the prepasses draw.
TEST(DepthDrawPlans, ACasterThatLeavesTheViewBuildsTheCameraPrepassPlansAgain)
{
    constexpr size_t kChangeFrame = kPlanWarmFrames + 1u;
    std::vector<Step> script(kPlanWarmFrames, Step::Sway);
    script.push_back(Step::Still);
    script.push_back(Step::RemoveCaster);
    script.insert(script.end(), 5u, Step::Still);
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(script, frames, {.MirroredCutout = true, .CameraPrepasses = true}));
    if (frames.empty())
        return;
    EXPECT_EQ(frames[kChangeFrame].Plans.Reuses, 0u) << "a pass kept the plan that draws the caster";
    EXPECT_LT(frames.back().DepthDraws, frames[kChangeFrame - 1u].DepthDraws) << "the prepasses still draw the caster";
    ExpectTheChangeRebuildsItsPlans(frames, kChangeFrame, DepthPlanBuildReason::Spans);
}

// A camera depth target that turns multisampled needs other pipelines: both prepasses build their plans again, and the
// cascades that draw in the frame keep theirs.
TEST(DepthDrawPlans, AChangedSampleCountBuildsTheCameraPrepassPlansAgain)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(Step::ChangeSampleCount, kPlanWarmFrames, kPlanWarmFrames + 12u, frames,
                                          {.CameraPrepasses = true}));
    if (frames.empty())
        return;
    // Phase A's new pipeline turns ready in the frame, so phase B can name the pipeline readiness as its reason.
    const PlanWork change = frames[kPlanWarmFrames].Plans;
    EXPECT_GT(change.BuildsFor(DepthPlanBuildReason::PassState), 0u) << PlanWorkTable(frames);
    EXPECT_EQ(change.RebuildsOfKeptPlans(), 2u) << "phases A and B\n" << PlanWorkTable(frames);
    EXPECT_GT(change.Reuses, 0u) << "the cascades built their plans again\n" << PlanWorkTable(frames);
    ExpectThePlansSettle(frames);
}

// The new depth pipeline of an edited cutout material builds on a worker and ends inside a frame, where no stamp input
// moves. The passes that drew the previous pipeline meanwhile keep their plans in that frame and draw the new one.
TEST(DepthDrawPlans, APipelineThatTurnsReadyInsideAFrameDrawsInThatFrame)
{
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(
        RunPlanScript(Step::RepublishCutout, kPlanWarmFrames, kPlanWarmFrames + 12u, frames,
                      {.MirroredCutout = true, .CameraPrepasses = true, .EndBuildsInsideAFrame = true}));
    if (frames.empty())
        return;
    size_t readyInside = 0;
    for (size_t n = kPlanWarmFrames + 1u; n < frames.size(); ++n)
    {
        if (frames[n].BuildsEndedInside == 0u)
            continue;
        ++readyInside;
        SCOPED_TRACE("frame " + std::to_string(n));
        EXPECT_NE(frames[n - 1u].CutoutDepthServed, frames[n].CutoutGeneration) << "no previous pipeline drew before";
        EXPECT_EQ(frames[n].Plans.Builds, 0u) << PlanWorkTable(frames);
        EXPECT_GT(frames[n].Plans.Reuses, 0u) << PlanWorkTable(frames);
        EXPECT_EQ(frames[n].CutoutDepthServed, frames[n].CutoutGeneration) << "a pass drew the previous pipeline";
    }
    EXPECT_GT(readyInside, 0u) << "no pipeline build ended inside a frame";
    ExpectThePlansSettle(frames);
}

// The depth compiles of an edited cutout material end with no publish, as a failed compile does. The passes keep their
// plans, ask for the compiles again and draw the new pipeline two frames later. The witness is off: it asks too.
TEST(DepthDrawPlans, AReusedPlanAsksAgainForALostDepthCompile)
{
    constexpr size_t kLostFrame = kPlanWarmFrames + 1u;
    std::vector<Step> script(kPlanWarmFrames + 12u, Step::Sway);
    script[kPlanWarmFrames] = Step::RepublishCutout;
    script[kLostFrame] = Step::LoseCompiles;
    std::vector<FrameModes> frames;
    ASSERT_NO_FATAL_FAILURE(RunPlanScript(
        script, frames, {.MirroredCutout = true, .CameraPrepasses = true, .WitnessEveryPlan = false}));
    if (frames.empty())
        return;
    EXPECT_EQ(frames[kLostFrame].Plans.Builds, 0u) << PlanWorkTable(frames);
    EXPECT_NE(frames[kLostFrame].CutoutDepthServed, frames[kLostFrame].CutoutGeneration) << "no compile was lost";
    EXPECT_EQ(frames[kLostFrame + 2u].CutoutDepthServed, frames[kLostFrame + 2u].CutoutGeneration)
        << "no pass asked for the lost compile";
    ExpectThePlansSettle(frames);
}
