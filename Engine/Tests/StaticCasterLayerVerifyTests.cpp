// The kept static layers' verify mode on the GPU-driven shadow path: in each cascade's Capture and Restore frames, the
// live layer equals the full draw of every caster, texel for texel. A scene of one mesh under two materials reads the
// materials of the shadow draws of the range that the two materials share.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowCasterChanges.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RendererProfile.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialDocument.h"

#include "ScopedCompatShaderProfile.h"
#include "ShadowMapRenderFeatureTestAccess.h"
#include "StagedTestPaths.h"
#include "TestCameraEye.h"
#include "TestDeviceHelper.h"
#include "TestEnvVar.h"

#include <array>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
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

CameraData LookCamera(const Mathematics::Vector3& position, const Mathematics::Vector3& target)
{
    CameraData cam{};
    cam.view = Mathematics::MakeLookAtLH(position, target, Mathematics::Vector3{0.0f, 1.0f, 0.0f});
    cam.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(0.9f, 16.0f / 9.0f, 0.5f, 400.0f);
    cam.viewProj = cam.proj * cam.view;
    cam.cameraPos.x = position.x;
    cam.cameraPos.y = position.y;
    cam.cameraPos.z = position.z;
    return cam;
}

// What a scripted frame does before it declares.
enum class Step : uint8_t
{
    Still,         // nothing changes: every cascade keeps its layer and draws nothing
    Sway,          // the dynamic block moves (a dynamic caster change)
    Deform,        // only material vertex motion, as vegetation sway reports it: no caster moves
    MoveStatic,    // the wall moves (a static caster change)
    MoveCamera,    // the camera pans: every cascade refits
    UnderDraw,     // the last cascade's last render reports an under-draw: only that cascade drops its layer
    TwoCascades,   // the light asks for two cascades: the view's static layers are made again with two layers
    AllCascades,   // and all cascades again
    LateRefit,     // the cascade count changes after the slices registered their class split
    JoinStatic,    // the block turns static: a class flip, posted as a static change
    LeaveStatic,   // the block turns dynamic again: a class flip, posted as a static change
};

struct Mover
{
    uint32_t Instance = 0;
    GPUInstance Record{};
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
    // The depth draws that the frame issued for the view, and the materials of those draws.
    uint32_t DepthDraws = 0;
    std::set<uint32_t> DepthDrawMaterials;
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
    }
}

// The casters of a scene. FarBlock: one static block far to the side of the camera, outside the nearest cascade.
// SharedMesh: one ground mesh drawn twice, under two opaque double-sided materials that share no color class.
enum class SceneCasters : uint8_t
{
    Verify,
    FarBlock,
    SharedMesh,
};

class VerifyScene
{
  public:
    VerifyScene(IDevice* device, SceneCasters casters) : m_Device(device), m_Casters(casters) {}

    // `results` gets each cascade's verify result of each frame.
    void Run(const std::vector<Step>& script, std::vector<ShadowMapRenderFeature::StaticLayerVerifyResult>& results,
             std::vector<FrameModes>& frameModes)
    {
        const std::filesystem::path shaderDir = TestPaths::StagedRenderingShadersDir();
        ASSERT_TRUE(std::filesystem::exists(shaderDir)) << shaderDir.string();
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(m_Device));
        auto& feature = rs.EnsureFeature<ShadowMapRenderFeature>();
        CascadedShadowConfig cfg{};
        cfg.NumCascades = kCascades;
        cfg.Resolution = kResolution;
        ASSERT_TRUE(feature.Initialize(m_Device, cfg));
        ShadowMapRenderFeatureTestAccess::SetVerifyStaticCasterLayers(feature, m_Casters == SceneCasters::Verify);

        const std::filesystem::path cacheRoot =
            std::filesystem::temp_directory_path() / ("ge_static_layer_verify_" + GUID::Generate().ToString());
        MaterialBuildContext context{};
        context.AdapterShaderDir = shaderDir;
        context.CacheRoot = cacheRoot / "Shaders";
        context.IncludeDirs = {shaderDir};
        rs.Materials().SetMaterialBuildContext(context);
        MaterialDocument doc{};
        doc.materialName = "StaticLayerVerifyOpaque";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "Surfaces/standard_pbr.glsl";
        doc.alphaMode = MaterialAlphaMode::Opaque;
        doc.doubleSided = true;
        Material* material = rs.Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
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

        std::vector<WorldSubmissionRecord> submissions;
        Mover wall{};
        Mover block{};
        if (m_Casters == SceneCasters::FarBlock)
        {
            AddCaster(rs, view, submissions, MakeBoxMesh("FarBlock", {-2008.0f, 0.0f, 5.0f}, {-1992.0f, 12.0f, 15.0f}),
                      material, false);
        }
        else if (m_Casters == SceneCasters::SharedMesh)
        {
            const Mesh ground = MakeBoxMesh("Ground", {-300.0f, -1.0f, -300.0f}, {300.0f, 0.0f, 300.0f});
            const MeshGPUHandle handle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, ground);
            AddInstance(rs, view, submissions, ground, handle, material, false);
            AddInstance(rs, view, submissions, ground, handle, secondMaterial, false);
        }
        else
        {
            AddCaster(rs, view, submissions, MakeBoxMesh("Ground", {-300.0f, -1.0f, -300.0f}, {300.0f, 0.0f, 300.0f}),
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

        ExtractedLight sun{};
        sun.type = GameEngine::Components::LightType::Directional;
        sun.castsShadows = 1;
        sun.castsLight = 1;
        sun.directionWS[0] = 0.35f;
        sun.directionWS[1] = -0.65f;
        sun.directionWS[2] = 0.45f;
        sun.cascadeCount = kCascades;
        Mathematics::Vector3 eye{0.0f, 30.0f, -40.0f};

        FramePools pools(m_Device);
        RenderGraph::RGFrame frame(m_Device, &pools.Persistent, &pools.Transient, &pools.Ring);
        uint32_t staticMoves = 0;
        for (uint64_t n = 0; n < script.size(); ++n)
        {
            const Step step = script[n];
            ShadowCasterChangeScope change = ShadowCasterChangeScope::Bounded;
            bool changed = false;
            if (step == Step::Sway)
            {
                MoveInstance(rs, block, {static_cast<float>(n % 5), 0.0f, 0.0f});
                change = ShadowCasterChangeScope::DynamicUnbounded;
                changed = true;
            }
            if (step == Step::Deform)
            {
                change = ShadowCasterChangeScope::VertexDeformation;
                changed = true;
            }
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
            if (step == Step::MoveCamera)
                eye = eye + Mathematics::Vector3{25.0f, 0.0f, 10.0f};
            if (step == Step::TwoCascades)
                sun.cascadeCount = 2;
            if (step == Step::AllCascades)
                sun.cascadeCount = kCascades;
            const CameraData camera = ::GameEngine::Tests::TestCameraWithEye(
                LookCamera(eye, eye + Mathematics::Vector3{0.0f, -20.0f, 80.0f}));
            rs.Views().SetCameraData(cameraId, camera, {0.5f, 400.0f});

            const size_t ringBefore = rs.GetRecentMeshDrawDiagnostics().size();
            frame.BeginFrame(n);
            if (changed)
                rs.NotifyShadowCasterContentChanged(kWorldId, {}, change);
            rs.BeginWorldDrawFrame();
            rs.GetPerFrameWritePool().BeginFrame(static_cast<uint32_t>(n));
            rs.SubmitLight(kWorldId, sun);
            rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(submissions));
            rs.BuildWorldBatchKeys();
            rs.Materials().FinalizeFrameBuffers();
            if (rs.GetGPUScene()->IsDirty())
                rs.GetGPUScene()->FlushGPUBuffers();
            rs.ScheduleGpuSkinningAndRetarget(frame);
            rs.ScheduleViewCullingDispatches(frame, 1.0f / 60.0f);
            rs.ScheduleWorldBucketerDispatches(frame);
            // The ShadowMap node's fit: the cull's fit when no input changed since the cull (the first frame seeds it).
            const CascadeFrameData& fit = feature.FitViewCascades(rs, view, kWorldId, camera, sun,
                                                                  ShadowMapRenderFeature::DirectionalShadowSettings{});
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
            frame.Execute();
            // The spine's hook gives the draw stream builder's statistics slot its token, as the product does. Without
            // it the slot is dropped and every slice's previous caster count reads as unknown.
            rs.Spine().OnFrameSubmittedRG(frame, frame.SubmissionToken());
            feature.OnFrameSubmittedRG(frame, frame.SubmissionToken());
            m_Device->WaitForIdle();
            ASSERT_LE(cascades, kCascades) << "frame " << n;
            FrameModes modes{cascades, {}};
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
                modes.NearestSurvivors = streams->PreviousFrameShadowSurvivors(static_cast<uint32_t>(view), 0u,
                                                                              GPUDrawStreamBuilder::SlicePhase::A);
            modes.NearestUnderDraw =
                rs.DepthUnderDraw().Peek(static_cast<uint32_t>(view), static_cast<uint8_t>(DepthPassType::ShadowCascade), 0u);
            modes.NearestSkipped = ShadowMapRenderFeatureTestAccess::ConsumeCascadeCacheStats(feature, view).Cascades[0].Skipped;
            CountDepthDraws(rs, ringBefore, view, modes);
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

    // Registers `mesh` as a submesh of its own and adds one instance of it.
    static Mover AddCaster(RenderServices& rs, ViewId view, std::vector<WorldSubmissionRecord>& submissions,
                           const Mesh& mesh, Material* material, bool dynamic)
    {
        const MeshGPUHandle handle = rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
        return AddInstance(rs, view, submissions, mesh, handle, material, dynamic);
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

// Still frames, a swaying dynamic caster, a moved static caster, a camera pan, an under-draw mark, a cascade-count
// change and back, and a count that changes after the slices registered: each cascade's Capture and Restore frames
// draw the same depth as one pass over every caster.
TEST(StaticCasterLayerVerify, EveryCaptureAndRestoreFrameMatchesTheFullDraw)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    // A still cascade is cached and draws nothing, so each change is followed by frames in which a dynamic caster
    // moves: the cascade draws every frame, and a kept layer can capture and restore.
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
                                       {"static move, then vegetation sway", Step::MoveStatic, Step::Deform,
                                        12 + kTurns},
                                       {"the block joins the static class", Step::JoinStatic, Step::Deform,
                                        12 + kTurns},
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
            if (p == 0)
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

// One block far to the side leaves the nearest cascade empty. After a camera pan, the recorder reads a known zero count,
// skips the draw walk and marks an EmptySlice. The cascade draws one frame while its cull settles and then
// kQuietFramesForEmptySlice still frames, so the cache skips it from the fourth frame after the mark.
TEST(StaticCasterLayerVerify, AnEmptyCascadeIsMarkedAnEmptySliceAndTheCacheSkipsIt)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No device available";
    std::vector<Step> script(12, Step::Still);
    script[4] = Step::MoveCamera;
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
    ASSERT_LT(walkSkip + 4u, frames.size()) << "the nearest cascade drew no frame with a known zero count\n" << table;
    EXPECT_EQ(frames[walkSkip].NearestUnderDraw, DepthUnderDrawKind::EmptySlice) << table;
    EXPECT_EQ(frames[walkSkip + 4u].NearestSkipped, 1u) << "four still frames after the mark, the cache skips\n"
                                                        << table;
    EXPECT_EQ(frames.back().NearestSkipped, 1u) << "the cache keeps skipping the still empty cascade\n" << table;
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
