#include "CBTTerrainECS/CBTRenderFeature.h"

#include "CBTPlanetPageParams.h"
#include "CBTTerrainECS/CBTTerrainMaterial.h"

#include "CBTTerrain/CBTDemandTuning.h"
#include "CBTTerrain/CBTKernelSet.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTNearBias.h"
#include "CBTTerrain/CBTResources.h"
#include "CBTTerrain/CBTScreenTarget.h"
#include "CBTTerrain/CBTUpdateNode.h"

#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/DrawCommandProducer.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewRegistry.h"

#include "Components/Terrain/Terrain.h" // kNoTerrainSeaLevel
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanSeabedVisibility.h"
#include "Terrain/TerrainMaterialRecord.h"
#include "TerrainECS/PageLevelRule.h"
#include "TerrainECS/PagedHeightSampler.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainPages.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainPageFeature.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "TerrainECS/TerrainSurface/TerrainSurfaceStore.h"

#include "Rendering/Camera/CameraTypes.h" // CameraData
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"

#include "AssetCore/GUID.h"
#include "Core/ApplicationPaths.h"
#include "Core/CpuProfiler.h"
#include "Logger/Logger.h"
#include "Types/Types.h" // HashStringId

#include <algorithm> // std::min/max (sculpt region accumulation, water margin)
#include <cassert>
#include <chrono>
#include <type_traits>
#include <cmath>     // std::sqrt (planet surface-height sampling)
#include <cstdlib>   // getenv (GE_CBT_DESC_DEBUG)
#include <cstring>   // memcpy
#include <filesystem>
#include <utility>
#include <vector>

namespace GameEngine::CBTTerrainECS
{

using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::CBTTerrain;

namespace
{
// Stable derived GUID of the terrain material a reflection probe face draws with: the same document, registered a
// second time with CBTTerrainProbeFaceMaterialKeywords. Only EnsureMaterial names it.
const GUID& CBTTerrainProbeFaceMaterialGuid()
{
    static const GUID kGuid = GUID::Derive(GUID{}, "cbt_terrain/probe_face_material");
    return kGuid;
}

// A probe face's far terrain draw writes NDC depth (near x this) / view depth: under every draw of the face nearer
// than (1 - this) x the reach R (0.3 mm short of 320 m), in the order of view depth. Float32 keeps that order: its
// relative step does not depend on this scale, and the depth at 100 km (5e-14) is a normal float.
constexpr float kProbeFaceFarDrawNearScale = 1.0e-6f;

// Content-aware split (the WaterPlane UBO field's w; the term itself is in Kernel_Classify). A planar
// facet splits only while its height range projects above this many pixels: flat ground stops
// refining where the screen metric alone would carry it to the depth cap, and relief keeps its
// detail. GE_CBT_FLAT_PX overrides it for a measurement arm on the same build (0 = off); not a
// setting.
constexpr float kContentAwareSplitPx = 1.0f;

float ContentAwareSplitPx()
{
    static const float px = [] {
        if (const char* v = std::getenv("GE_CBT_FLAT_PX"))
            return std::max(0.0f, static_cast<float>(std::atof(v)));
        return kContentAwareSplitPx;
    }();
    return px;
}

// The calm water surface the terrain sits under: the Ocean module's sea level when an ocean is drawn (the
// level the surface shades at), else the Terrain component's authored SeaLevel (a water mesh the engine
// cannot otherwise see, under which nothing shows through). Source and SurfaceY only.
CBTWaterPlane ResolveWaterSurface(RenderServices& rs, float terrainSeaLevel)
{
    if (const auto* ocean = rs.GetFeature<Ocean::OceanRenderFeature>(); ocean && ocean->HasOcean())
        return {CBTWaterPlaneSource::Ocean, ocean->GetParams().SeaLevel};
    if (terrainSeaLevel > Components::kNoTerrainSeaLevel)
        return {CBTWaterPlaneSource::TerrainSeaLevel, terrainSeaLevel};
    return {CBTWaterPlaneSource::NoWater};
}

// The water that hides the seabed from the view `viewId` (Ocean::OceanRenderFeature::GetSeabedCover). Only the views
// that someone looks through the ocean's surface with: a capture or a preview view gets no cover.
Ocean::OceanSeabedCover SeabedCoverOfView(RenderServices& rs, ViewId viewId)
{
    const auto* ocean = rs.GetFeature<Ocean::OceanRenderFeature>();
    const ViewDesc* view = rs.Views().FindViewDesc(viewId);
    if (ocean == nullptr || view == nullptr ||
        (view->purpose != ViewPurpose::Game && view->purpose != ViewPurpose::EditorScene))
        return {};
    return ocean->GetSeabedCover(rs.Views().ResolveCameraData(viewId), rs.Views().ResolveCameraRanges(viewId).Near);
}

// The unit world axis that `camera` looks along: the eye-depth row of its view matrix (+Z forward).
Mathematics::Vector3 ViewAxis(const Rendering::CameraData& camera)
{
    return {camera.view[0][2], camera.view[1][2], camera.view[2][2]};
}

// The water plane of the classify for the view `viewId` (the term is in Kernel_Classify): the ocean's
// (ResolveOceanWaterPlane), or an authored opaque sea level that hides the seabed kCBTWaterShoreSlackM under it.
CBTWaterPlane ResolveWaterPlane(RenderServices& rs, ViewId viewId, float terrainSeaLevel)
{
    const CBTWaterPlane surface = ResolveWaterSurface(rs, terrainSeaLevel);
    if (surface.Source == CBTWaterPlaneSource::TerrainSeaLevel)
        return {surface.Source,
                surface.SurfaceY,
                0.0f,
                kCBTSubmergedCoarsen,
                CBTTerrain::kCBTWaterShoreSlackM,
                0.0f,
                0.0f,
                CBTTerrain::kCBTWaterShoreSlackM};
    if (surface.Source != CBTWaterPlaneSource::Ocean)
        return surface;
    const Ocean::OceanParamsGPU params = rs.GetFeature<Ocean::OceanRenderFeature>()->GetParams();
    return ResolveOceanWaterPlane(surface.SurfaceY, Ocean::OceanSeabedVisibleDepthM(params),
                                  SeabedCoverOfView(rs, viewId));
}

// The installed CBT shader dir (kernel programs, graphics shaders, cbt_layout.glsl), in the packed file or on
// disk; empty when it does not hold @p probeName. The probe is the file that CBTKernelSet's own loader opens.
std::filesystem::path FindCBTShaderDir(const std::string& probeName)
{
    return ApplicationPaths::FindInstalledShaderFolder("CBT", probeName);
}
// Appends the raw bytes of a padding-free trivially copyable value to the update-input key.
template <class T>
void AppendInputBytes(std::vector<uint8_t>& out, const T& value)
{
    static_assert(std::is_trivially_copyable_v<T>);
    const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
    out.insert(out.end(), bytes, bytes + sizeof(T));
}

// One axis of the authored size in terrain uv: kCBTSurfaceUnclipped where the lattice does not reach
// past the authored size (or no authored size is set), so no triangle at the lattice's edge is clipped.
float SurfaceExtentAxis(float authoredSize, float latticeSize)
{
    return authoredSize > 0.0f && authoredSize < latticeSize ? authoredSize / latticeSize
                                                             : CBTTerrain::kCBTSurfaceUnclipped;
}

// The view-projection of `camera` for points relative to the origin of sector `originSector` (the CBT
// frame's render origin), from its viewProjRel in double: one fp32 rounding per element. The matrix is the
// unjittered logic-domain one; a flipped viewport (negative height, WorldPassFlipY) acts after clip space.
Mathematics::Matrix4x4 CullViewProjection(const Rendering::CameraData& camera,
                                          const Mathematics::Vector3Int& originSector)
{
    return PostmultiplyTranslationBySectorDelta(camera.viewProjRel, CameraRenderOriginSector(camera), originSector);
}

// Whether a pipeline view draws the CBT terrain this frame (CBTRenderNode::DeclareForView's gates).
bool PipelineViewDrawsCbtTerrain(const Rendering::ViewDesc& view, const TerrainECS::TerrainRenderFeature* terrainRender)
{
    return TerrainECS::TerrainRenderFeature::PurposeDrawsTerrain(view.purpose) && terrainRender != nullptr &&
           terrainRender->ViewDrawsActiveTerrain(view.ActiveRenderLayerMask());
}

// The level scale t / (f x s0) of the draw's level rule lambda = log2(distance x scale) for `camera` over a
// terrain `sizeX` x `sizeZ` meters with `samplesX` x `samplesZ` level-0 samples: the page rule's view
// (TerrainHeightPageDriver states its view the same way) and the coarser axis's texel. 0 when it has none.
float DrawLevelScale(const Rendering::CameraData& camera, float targetPixelError, float sizeX, float sizeZ,
                     uint32_t samplesX, uint32_t samplesZ)
{
    if (samplesX < 2u || samplesZ < 2u || !(std::abs(camera.proj[1][1]) > 0.0f))
        return 0.0f;
    const TerrainECS::PageLevelView view = TerrainECS::MakePageLevelView(
        TerrainECS::kPageLevelReferenceRows, 2.0f * std::atan(1.0f / std::abs(camera.proj[1][1])), targetPixelError);
    const float level0Texel =
        std::max(sizeX / static_cast<float>(samplesX - 1u), sizeZ / static_cast<float>(samplesZ - 1u));
    const float scale = view.TargetPixels / (view.FocalPixels * level0Texel);
    return std::isfinite(scale) && scale > 0.0f ? scale : 0.0f;
}

// The terrain draws have no vertex stream: the vertex stage fetches the geometry from set 2.
constexpr VertexAttributeFlags kTerrainDrawVertexFlags = VertexAttributeFlags::None;

// The camera-prepass head variant of the terrain's draws in `viewId`, requested when the cache lacks it.
struct PrepassHeadVariant
{
    const PipelineVariantCache::VariantServeUnit* Unit = nullptr;
    MaterialKeyword Keywords = MaterialKeyword::None;
};

PrepassHeadVariant FindOrRequestPrepassHeadVariant(RenderServices& rs, const Engine::Renderer::Material& material,
                                                   ViewId viewId)
{
    const MaterialKeyword keywords = CBTTerrainPrepassHeadKeywords(rs.GetWorldPassKeywords(viewId));
    return {FindOrRequestCBTPrepassHead(rs, material, kTerrainDrawVertexFlags, keywords), keywords};
}
} // namespace

CBTRenderFeature::~CBTRenderFeature()
{
    // RenderServices destroys its features before the device and the texture service.
    if (m_Services)
        m_TerrainShadowBake.Release(*m_Services);
    m_TerrainSkyVisibilityBake.Shutdown(m_Device);
    m_ActivityReadback.Shutdown();
    m_Instance.Shutdown();
    m_KernelSet.Shutdown();
}

bool CBTRenderFeature::EnsureInitialized(IDevice& device, RenderServices& rs)
{
    if (m_Initialized)
        return true;
    if (m_InitAttempted)
        return false; // one attempt; don't re-run failing GPU bring-up every frame
    m_Device = &device;
    m_Services = &rs;

    // The kernel pipelines build off this thread (CBTKernelSet::Poll); until all of
    // them have landed the feature declares nothing and the rest of the bring-up waits.
    if (!m_KernelSet.IsRequested() && !RequestKernels(device))
    {
        m_InitAttempted = true;
        return false;
    }
    const CBTTerrain::CBTKernelSetState kernels = m_KernelSet.Poll();
    if (kernels == CBTTerrain::CBTKernelSetState::Pending)
        return false;
    m_InitAttempted = true;
    if (kernels == CBTTerrain::CBTKernelSetState::Failed)
    {
        Logger::Log::Error("CBTRenderFeature: the CBT compute kernels failed to build");
        return false;
    }
    if (!m_Instance.Initialize(device, m_KernelSet))
    {
        Logger::Log::Error("CBTRenderFeature: CBTInstance initialize failed");
        return false;
    }
    // Without its readback the gate never sees a quiet update, so the update simply always runs.
    if (!m_ActivityReadback.Initialize(device))
        Logger::Log::Warning("CBTRenderFeature: activity readback allocation failed; the CBT "
                             "update runs every frame");
    // Drop the whole-pool debug Validate kernel from the shipping update: it produces nothing the
    // draw consumes and is the one per-frame pool-linear cost the S3 indirect conversion cannot
    // fold into the live compact stream (its zombie check must scan the free slots). Tests keep it.
    // GE_CBT_VALIDATE=1 re-arms it; CBTRenderNode reads the Validation counters back per frame.
    m_Instance.SetValidateEachUpdate(std::getenv("GE_CBT_VALIDATE") != nullptr);
    if (!m_Instance.InitializeRoots(m_DomainConfig.DomainMode))
    {
        Logger::Log::Error("CBTRenderFeature: CBTInstance root init failed");
        return false;
    }
    m_TreeSeed.Seeded(m_DomainConfig.DomainMode, m_Classify.TargetDepth);
    // maxSubdiv is the effective decode cap (numSubdiv = depth - baseDepth), and it follows the
    // kernel arm: a device without shaderInt64 runs the narrow-heap kernels, whose u32 heap ID
    // caps subdivision below the int64 arm's exact-N cap.
    Logger::Log::Info("GE_CBT.Planet domain={} roots={} baseDepth={} maxSubdiv={} (seeded)",
                      m_TreeSeed.Domain() == CBTTerrain::kDomainSpherical ? "spherical" : "planar",
                      m_Instance.GetRootCount(), m_Instance.GetBaseDepth(),
                      m_KernelSet.IsNarrowHeap() ? CBTTerrain::kHeap32DecodeSubdiv
                                                 : CBTTerrain::kMaxDecodeSubdiv);

    // Register the materials now (their compiles run on workers). A failed registration is not retried
    // (m_MaterialAttempted): EmitForwardDraw then draws nothing.
    EnsureMaterial(rs);

    // A device rebuild runs the bring-up again; the registration stays. writesDepth is false: the
    // terrain reports its depth changes through WritesDynamicDepth, so a terrain at rest keeps the
    // depth-derived idle skips.
    if (!m_FollowerEmit)
        m_FollowerEmit = rs.RegisterForwardEmit([this](ForwardEmitContext& ctx) { EmitFollowerDraw(ctx); },
                                                /*writesDepth=*/false);

    m_Initialized = true;
    Logger::Log::Info("CBTRenderFeature: initialized (kernels + {} MiB instance)",
                      m_Instance.GetResources().GetPersistentByteSize() / (1024u * 1024u));
    return true;
}

bool CBTRenderFeature::RequestKernels(IDevice& device)
{
    // A device without 64-bit integers runs the narrow-heap (GE_CBT_HEAP32) kernels;
    // CBTKernelSet picks the arm, and this probe asks it for the file it will open.
    const std::string kernelProgram = CBTTerrain::CBTKernelSet::KernelProgramFileName(
        device.PreferredShaderSource(), !device.GetCapabilities().supportsShaderInt64, 0);
    const std::filesystem::path shaderDir = FindCBTShaderDir(kernelProgram);
    if (shaderDir.empty())
    {
        Logger::Log::Error("CBTRenderFeature: {} not found under Assets/Shaders/CBT",
                           kernelProgram);
        return false;
    }
    if (!m_KernelSet.Initialize(device, shaderDir))
    {
        Logger::Log::Error("CBTRenderFeature: failed to load CBT compute kernels from {}",
                           shaderDir.string());
        return false;
    }
    return true;
}

void CBTRenderFeature::OnDeviceRebuilt(IDevice* device)
{
    if (!m_InitAttempted)
        return; // never brought up on the old device — nothing of ours is dead

    // Forget the dead GPU state. The rebuild teardown already destroyed the kernel
    // pipelines and every instance buffer/texture/sampler, so this must NOT destroy
    // anything itself; it only drops handles that still read IsValid(). KernelSet's
    // Shutdown is already a pure reference-drop (its pipelines are owned by the device
    // pipeline cache), so it is the right call here — CBTResources needs the dedicated
    // forget path because its Shutdown destroys.
    m_Instance.ReprovisionAfterDeviceRebuild();
    m_KernelSet.Shutdown();
    m_ActivityReadback.ForgetAfterDeviceRebuild();
    m_RestGate.Reset();
    m_UpdateAtRest.store(false, std::memory_order_relaxed);

    // Re-arm the lazy bring-up rather than re-creating inline: EnsureInitialized needs a
    // RenderServices (for the material) that this hook is not handed, and it allocates + submits
    // its GPU state, which does not belong inside the re-provision window. The next
    // CBTRenderNode declare re-creates the pipelines and buffers on the render thread by
    // the ordinary path. Clearing m_InitAttempted is deliberate: the "one attempt" memo
    // was about the OLD device, and the rebuilt one deserves a fresh try.
    m_Device = device;
    m_Initialized = false;
    m_InitAttempted = false;

    // Derived caches keyed on the dead resources.
    for (auto& arm : m_DrawBuffers)
        arm.clear(); // rebuilt from live handles by BuildDrawCommand
    m_CullViews.clear();
    m_BoundHeightmap = {};
    m_TerrainShadowSource = {};
    m_PlanarHorizonBounds = {};
    m_TerrainShadowBake.OnDeviceRebuilt();
    m_TerrainSkyVisibilityBake.OnDeviceRebuilt();
    for (uint32_t i = 0; i < CBTTerrain::kCBTFrameParamsRing; ++i)
    {
        m_AtlasUploadedTableVersion[i] = 0u;
        m_AtlasBoundTexture[i] = {};
    }
    // Re-sync (not act) on the terrain retire generation: the terrain feature is being
    // re-provisioned in this same sweep, and a stale compare here would fire a spurious
    // whole-ring rebind on a ring that is about to be rebuilt anyway.
    m_LastTerrainRetireGeneration = 0;
    m_TerrainRetireGenerationSynced = false;
    // The claim key holds a raw graph pointer from the dead frame; a new graph allocated
    // at the same address would otherwise look like it had already claimed this frame.
    m_UpdateGraph = nullptr;
    m_UpdateRgFrame = ~0ull;
    // The bring-up seeds a new tree from its roots; no restart is left to refine.
    m_RestartedTreeUnrefined = false;
    // Every cached bisector corner was evaluated against textures that no longer exist.
    m_ForceVertexEval.store(true, std::memory_order_relaxed);

    // m_Material is a non-owning pointer into the RenderServices material registry, which
    // survives the rebuild and re-provisions its own GPU state; leaving it (and
    // m_MaterialAttempted) alone avoids a redundant variant recompile.
    Logger::Log::Info("CBTRenderFeature: device rebuild — dropped kernel pipelines + instance "
                      "resources; bring-up re-armed for the next declare");
}

void CBTRenderFeature::EnsureSeeded(uint32_t frameCounter)
{
    // InitializeRoots retires prior graphics users before a live re-seed and descriptor
    // rebind. The domain-independent identity index and draw-count buffers stay settled.
    if (!m_Initialized)
        return;
    const CBTTreeRestart reason =
        m_TreeSeed.RestartReason(m_DomainConfig.DomainMode, m_Classify.TargetDepth, frameCounter);
    if (reason == CBTTreeRestart::None)
        return;
    if (!m_Instance.InitializeRoots(m_DomainConfig.DomainMode))
    {
        Logger::Log::Error("CBTRenderFeature: tree re-seed failed ({})", ToString(reason));
        return;
    }
    m_Instance.RefineUniform(std::min(m_Classify.TargetDepth, CBTTreeSeed::kRestartSeedDepth),
                             frameCounter);
    m_TreeSeed.Seeded(m_DomainConfig.DomainMode, m_Classify.TargetDepth);
    m_RestartedTreeUnrefined = true;
    m_ForceVertexEval.store(true, std::memory_order_relaxed); // re-seed staled every corner
    Logger::Log::Info("GE_CBT.Planet domain={} roots={} baseDepth={} maxSubdiv={} (re-seeded: {})",
                      m_TreeSeed.Domain() == CBTTerrain::kDomainSpherical ? "spherical" : "planar",
                      m_Instance.GetRootCount(), m_Instance.GetBaseDepth(),
                      m_KernelSet.IsNarrowHeap() ? CBTTerrain::kHeap32DecodeSubdiv
                                                 : CBTTerrain::kMaxDecodeSubdiv,
                      ToString(reason));
}

void CBTRenderFeature::RefineRestartedTree(const CBTTerrain::CBTFrameParams& params, uint32_t frameCounter)
{
    if (!m_RestartedTreeUnrefined)
        return;
    m_RestartedTreeUnrefined = false;
    CBTTerrain::CBTClassifyDesc classify = m_Classify;
    classify.GateVertexEval = 1u;
    classify.Settle = RestSettle();
    const auto start = std::chrono::steady_clock::now();
    const uint32_t passes = m_Instance.RefineToView(
        classify, params, std::min(m_Classify.TargetDepth, CBTTreeSeed::kRestartSeedDepth), frameCounter);
    const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
    Logger::Log::Info("CBT: the restarted tree refined to the camera in {} updates ({:.2f} ms)", passes,
                      elapsed.count());
}

void CBTRenderFeature::ConsumeTerrainRetire(const TerrainECS::TerrainRenderFeature& terrainFeature)
{
    const uint64_t retireGeneration = terrainFeature.GetTerrainTextureRetireGeneration();
    // Before the bring-up and at first sight, the rings name no retired texture: adopt the current
    // generation without acting, so an earlier retire does not rebind an already-clean ring.
    if (!m_Initialized || !m_TerrainRetireGenerationSynced)
    {
        m_LastTerrainRetireGeneration = retireGeneration;
        m_TerrainRetireGenerationSynced = true;
        return;
    }
    if (retireGeneration == m_LastTerrainRetireGeneration)
        return;
    const uint64_t previousGeneration = m_LastTerrainRetireGeneration;
    m_LastTerrainRetireGeneration = retireGeneration;

    // A terrain texture set was retired this frame. Drop the retired heightmap from EVERY ring
    // element now (RefreshTerrainSources retires the submitted graphics work first), so no
    // descriptor outlives the image once the terrain feature's quarantine frees it. BuildFrameParams
    // re-binds this frame's slot to the live source (the flat default during the re-provision
    // withhold, then the new heightmap) immediately after.
    if (m_Instance.RefreshTerrainSources())
    {
        // The recreated heightmap staled every cached bisector corner (gVertex was evaluated from
        // the old texture at the old resolution); force a full-pool VertexEval on the next update.
        m_ForceVertexEval.store(true, std::memory_order_relaxed);
        Logger::Log::Info("CBT.HeightSource re-provision refresh: dropped retired terrain views from "
                          "the height/atlas/coarse rings (gen={})",
                          m_Instance.GetTerrainSourceGeneration());
    }
    // The tree grew on the terrain BuildFrameParams last bound. When that terrain was retired in this
    // step of the generation, EnsureSeeded restarts the tree from its roots (CBTTreeSeed decides
    // when); another terrain's retire leaves it alone. The upper bound keeps a retire that lands
    // between the two reads for the next step, so it is noted exactly once.
    const uint64_t drawnRetire =
        m_HasBoundTerrain ? terrainFeature.GetTerrainRetireGeneration(m_BoundTerrainIndex) : 0u;
    if (drawnRetire > previousGeneration && drawnRetire <= retireGeneration)
        m_TreeSeed.NoteTerrainRetired();
}

bool CBTRenderFeature::EnsureMaterial(RenderServices& rs)
{
    if (m_Material && m_ProbeFaceMaterial)
        return true;
    if (m_MaterialAttempted)
        return false;
    m_MaterialAttempted = true;

    auto& registry = rs.Materials().Registry();
    m_Material = registry.Find(CBTTerrainMaterialGuid());
    m_ProbeFaceMaterial = registry.Find(CBTTerrainProbeFaceMaterialGuid());
    if (m_Material && m_ProbeFaceMaterial)
        return true;

    // Document and keywords come from the shared builder so this registration and
    // MaterialVariantCook's row cannot drift: the variant cache is keyed on the
    // composed source, so a divergence is a cooked program the runtime never asks for.
    //
    // The base compile runs on a worker: on a cold shader cache it takes seconds, and
    // this is reached from the render-graph declaration on the main thread. The terrain
    // is not drawn until the pipeline publishes (BuildDrawCommand).
    if (!m_Material)
        m_Material = rs.Materials().RegisterMaterialFromDocument(
            CBTTerrainMaterialGuid(), BuildCBTTerrainMaterialDocument(),
            CBTTerrainMaterialKeywords(), MaterialSystem::BaseCompileMode::Async);
    if (!m_ProbeFaceMaterial)
        m_ProbeFaceMaterial = rs.Materials().RegisterMaterialFromDocument(
            CBTTerrainProbeFaceMaterialGuid(), BuildCBTTerrainMaterialDocument(),
            CBTTerrainProbeFaceMaterialKeywords(), MaterialSystem::BaseCompileMode::Async);
    if (!m_Material || !m_ProbeFaceMaterial)
    {
        Logger::Log::Error("CBTRenderFeature: failed to register the CBT material");
        return false;
    }
    Logger::Log::Info("CBTRenderFeature: CBT material registered");
    return true;
}

MaterialKeyword CBTRenderFeature::ComposeColorKeywords(
    MaterialKeyword worldPassKeywords,
    MaterialKeyword reflectionsKeyword,
    std::optional<MaterialKeyword> heightFogOverride)
{
    MaterialKeyword keywords = worldPassKeywords | reflectionsKeyword;
    if (heightFogOverride)
        keywords = (keywords & ~MaterialKeyword::HeightFog) | *heightFogOverride;
    return Rendering::ContributorColorKeywords(keywords, MaterialKeyword::None, /*meshBacked=*/false);
}

void CBTRenderFeature::RequestColorPipelines(RenderServices& rs,
                                             std::optional<MaterialKeyword> worldPassKeywords,
                                             const std::optional<PipelineFormatKey>& worldColorFormats)
{
    if (!EnsureMaterial(rs) || !m_Material)
        return;
    // Base compile runs on a worker (EnsureMaterial); a subsequent paused frame warms the color
    // variant once the base pipeline publishes.
    if (!m_Material->GetGraphicsPipelineId().IsValid())
        return;
    if (!worldPassKeywords || !worldColorFormats || worldColorFormats->ColorCount == 0u)
        return;
    // RecordPausedViewWarmKeys already folds the blueprint's height-fog state (via
    // ReadWorldPassViewState) into DeclaredWorldPassKeywords; ComposeColorKeywords applies the
    // same mesh-free contributor narrowing as the live draw.
    const MaterialKeyword contributorKeywords =
        ComposeColorKeywords(*worldPassKeywords, MaterialKeyword::None, std::nullopt);
    rs.Materials().Variants().WarmColorVariant(*m_Material, kTerrainDrawVertexFlags,
                                               PrimitiveTopology::TriangleList, contributorKeywords,
                                               rs.GetFrontFace(), ColorDepthTest::Material, *worldColorFormats);
}

void CBTRenderFeature::RequestPrepassHead(RenderServices& rs, ViewId viewId)
{
    // The live draw asks for its head only once its base pipeline exists (BuildDrawCommand).
    if (!EnsureMaterial(rs) || !m_Material || !m_Material->GetGraphicsPipelineId().IsValid())
        return;
    const PrepassHeadVariant head = FindOrRequestPrepassHeadVariant(rs, *m_Material, viewId);
    if (head.Unit)
        (void)rs.Materials().Variants().EnsureConcreteWarm(*m_Material, head.Unit->PipelineId,
                                                           rs.Views().GetViewPrepassFormatKey(viewId));
}

bool CBTRenderFeature::ClaimUpdate(const void* graph, uint64_t rgFrameIndex)
{
    // Single-frame-graph assumption (documented C3 limitation): the CBT sim runs
    // its ping-pong update EXACTLY once per engine frame, in the first render graph
    // that claims it. A second window (its own graph, same rgFrameIndex) loses the
    // claim and CBTRenderNode refuses its draw — so CBT renders in one window only.
    // Deliberately NOT fixed by updating per graph: two updates per engine frame
    // would double-step the ping-pong and corrupt the sim (worse than a missing
    // draw). Multi-window CBT needs a shared-update-once + per-graph-read-edge
    // design (import the same outputs into each window's graph). C4+ ledger item.
    if (m_UpdateRgFrame == rgFrameIndex)
        return false; // the once-per-frame update is already claimed (this or another graph)
    m_UpdateGraph = graph;
    m_UpdateRgFrame = rgFrameIndex;
    return true;
}

bool CBTRenderFeature::WritesDynamicDepth() const
{
    if (!m_Initialized || !m_Active)
        return false;
    return !m_UpdateAtRest.load(std::memory_order_relaxed) ||
           m_ForceVertexEval.load(std::memory_order_relaxed) ||
           m_PoolCensusRequested.load(std::memory_order_relaxed) || m_TreeSeed.IsRestartHeld() ||
           TerrainSourceChanged();
}

bool CBTRenderFeature::RunsOffFrustumKeepStep() const
{
    return m_DomainConfig.DomainMode != CBTTerrain::kDomainSpherical &&
           m_Classify.Mode == CBTTerrain::kClassifyScreenSpace;
}

bool CBTRenderFeature::ArmsPoolPressure() const
{
    return m_DomainConfig.DomainMode != CBTTerrain::kDomainSpherical &&
           m_Classify.Mode == CBTTerrain::kClassifyScreenSpace && m_Classify.PoolPressure != 0u;
}

bool CBTRenderFeature::TerrainSourceChanged() const
{
    const auto* terrainFeature =
        m_Services ? m_Services->GetFeature<TerrainECS::TerrainRenderFeature>() : nullptr;
    if (!terrainFeature)
        return m_BoundHeightmap.IsValid();
    if (m_TerrainRetireGenerationSynced &&
        terrainFeature->GetTerrainTextureRetireGeneration() != m_LastTerrainRetireGeneration)
        return true;
    const TerrainECS::TerrainRenderFeature::ActiveHeightSource active =
        terrainFeature->GetActiveHeightSource();
    std::span<const uint32_t> pageWords;
    uint64_t pageVersion = 0;
    const Rendering::TextureHandle paged = PagedHeightSource(m_BoundTerrainIndex, pageWords, pageVersion);
    const Rendering::TextureHandle source =
        !active.Present ? Rendering::TextureHandle{}
        : paged.IsValid()
            ? paged
            : BoundHeightSource(active.AtlasBacked, active.AtlasHeightTexture, active.HeightmapTexture);
    return source != m_BoundHeightmap;
}

Rendering::TextureHandle CBTRenderFeature::PagedHeightSource(const RenderServices& rs, uint32_t terrainIndex,
                                                             std::span<const uint32_t>& words, uint64_t& version) const
{
    const auto* pages = rs.GetFeature<TerrainECS::TerrainPageFeature>();
    if (pages == nullptr || m_KernelSet.IsNarrowHeap() || !pages->CacheTexture().IsValid() ||
        !pages->LatchedTable(terrainIndex, words, version))
        return {};
    return pages->CacheTexture();
}

Rendering::TextureHandle CBTRenderFeature::PagedHeightSource(uint32_t terrainIndex, std::span<const uint32_t>& words,
                                                             uint64_t& version) const
{
    return m_Services ? PagedHeightSource(*m_Services, terrainIndex, words, version) : Rendering::TextureHandle{};
}

bool CBTRenderFeature::DrawnSphericalPlanetReadsEditedPages(const RenderServices& rs) const
{
    if (!m_Active || m_DomainConfig.DomainMode != CBTTerrain::kDomainSpherical)
        return false;
    const auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    const auto* pages = rs.GetFeature<TerrainECS::TerrainPageFeature>();
    if (terrainFeature == nullptr || pages == nullptr)
        return false;
    const TerrainECS::TerrainRenderFeature::ActiveHeightSource active = terrainFeature->GetActiveHeightSource();
    if (!active.Present)
        return false;
    std::span<const uint32_t> words;
    uint64_t version = 0u;
    if (!PagedHeightSource(rs, active.TerrainIndex, words, version).IsValid())
        return false;
    return pages->HasCommittedHeightEdits(active.TerrainIndex);
}

uint32_t CBTRenderFeature::PagedSurfacePlanes(uint32_t terrainIndex, std::span<const uint32_t>& words,
                                              uint64_t& version)
{
    // The plane bits in TerrainECS::kSurfacePlanes order.
    constexpr std::array<uint32_t, 4> kPlaneBits = {
        CBTTerrain::kCBTSurfacePlaneSplat, CBTTerrain::kCBTSurfacePlaneNormal, CBTTerrain::kCBTSurfacePlaneGrass,
        CBTTerrain::kCBTSurfacePlaneColor};
    constexpr uint32_t kRequired = CBTTerrain::kCBTSurfacePlaneSplat | CBTTerrain::kCBTSurfacePlaneNormal;
    static_assert(kPlaneBits.size() == TerrainECS::kSurfacePlanes.size() &&
                  kPlaneBits.size() == std::tuple_size_v<decltype(m_DrawSurfacePlanes)>);
    m_DrawSurfacePlanes.fill({});
    const auto* pages = m_Services ? m_Services->GetFeature<TerrainECS::TerrainPageFeature>() : nullptr;
    if (pages == nullptr || !pages->LatchedSurfaceTable(terrainIndex, words, version))
        return 0u;
    uint32_t planes = 0u;
    for (std::size_t plane = 0; plane < kPlaneBits.size(); ++plane)
    {
        m_DrawSurfacePlanes[plane] = pages->SurfacePlaneTexture(terrainIndex, TerrainECS::kSurfacePlanes[plane]);
        if (m_DrawSurfacePlanes[plane].IsValid())
            planes |= kPlaneBits[plane];
    }
    return (planes & kRequired) == kRequired ? planes : 0u;
}

void CBTRenderFeature::LogCommittedHeightSource(uint32_t terrainIndex, uint32_t generation, bool paged,
                                                bool sourceChanged, uint32_t frameIndex)
{
    if (terrainIndex == m_CommittedSourceTerrain && generation == m_CommittedSourceGeneration && !sourceChanged)
        return;
    m_CommittedSourceTerrain = terrainIndex;
    m_CommittedSourceGeneration = generation;
    Logger::Log::Info("Terrain pages: the CBT draws terrain {} (generation {}) from its {} from frame {}", terrainIndex,
                      generation, paged ? "pages" : "texture", frameIndex);
}

Rendering::TextureHandle CBTRenderFeature::BoundHeightSource(bool atlasBacked, Rendering::TextureHandle atlas,
                                                             Rendering::TextureHandle heightmap)
{
    return atlasBacked && atlas.IsValid() ? atlas : heightmap;
}

void CBTRenderFeature::ConsumeUpdateActivity()
{
    uint64_t sequence = 0;
    CBTTerrain::CBTUpdateActivity activity{};
    if (!m_ActivityReadback.TryRead(sequence, activity))
        return;
    m_RestGate.OnActivityRead(sequence, activity);
    // GE_CBT_VALIDATE: the re-evaluation load of each read update (0 on a full-pool forced pass,
    // which does not count).
    static const bool kLogActivity = std::getenv("GE_CBT_VALIDATE") != nullptr;
    if (kLogActivity)
        Logger::Log::Info("CBT activity: update {} re-evaluated {} bisectors (split {}, merge {})", sequence,
                          activity.VertexEvalCount, activity.SplitServed, activity.MergeServed);
    const uint32_t unresolved = static_cast<uint32_t>(std::max(activity.UnresolvedPageSamples, 0));
    const uint32_t previous = m_UnresolvedPageSamples.exchange(unresolved, std::memory_order_relaxed);
    if (unresolved == 0u)
        return;
    m_UnresolvedPageUpdates.fetch_add(1u, std::memory_order_relaxed);
    // One line when a run of such updates starts, not one a frame.
    if (previous == 0u)
        Logger::Log::Warning("CBT: update {} took {} page samples that no resident page answered (a pinning defect)",
                             sequence, unresolved);
}

bool CBTRenderFeature::IsUpdateAtRest(const CBTTerrain::CBTFrameParams& params)
{
    CBTTerrain::CBTClassifyDesc classify = m_Classify;
    classify.GateVertexEval = 0u; // chosen per recorded update, not an input
    classify.Settle = 0u;         // derived from these inputs, not one of them
    m_UpdateInputs.clear();
    AppendInputBytes(m_UpdateInputs, params);
    AppendInputBytes(m_UpdateInputs, classify);
    AppendInputBytes(m_UpdateInputs, m_BoundHeightmap.id);
    const bool canSkip = m_RestGate.CanSkip(m_UpdateInputs, std::chrono::steady_clock::now());
    const bool edited = classify.HasDirtyRegion();
    const bool atRest = canSkip && !edited && !m_ForceVertexEval.load(std::memory_order_relaxed) &&
                        !m_PoolCensusRequested.load(std::memory_order_relaxed);
    m_UpdateAtRest.store(atRest, std::memory_order_relaxed);
    return atRest;
}

bool CBTRenderFeature::ConsumePoolCensusRequest()
{
    if (!m_PoolCensusRequested.exchange(false, std::memory_order_relaxed))
        return false;
    m_PoolCensusRecord.store(GetUpdateRecordCount() + 1u, std::memory_order_relaxed);
    return true;
}

CBTTerrain::CBTActivitySlot CBTRenderFeature::BeginUpdateActivityReadback(
    const Rendering::RenderGraph::RGFrame& frame, bool forced)
{
    return m_ActivityReadback.Begin(frame, m_RestGate.OnUpdateRecorded(forced));
}

bool CBTRenderFeature::BuildPrepassHead(RenderServices& rs, ViewId viewId, const DrawCommand& colorDraw,
                                        DrawCommand& outHead) const
{
    if (!m_Material)
        return false;
    // The head has no vertex stream and binds the sets its pipeline declares (PipelineSetCount below).
    const PrepassHeadVariant variant = FindOrRequestPrepassHeadVariant(rs, *m_Material, viewId);
    const PipelineVariantCache::VariantServeUnit* head = variant.Unit;
    // A head whose pipeline the device has not built (still building, or failed) is not drawn: the color
    // draw writes its own depth instead.
    if (!head || !rs.Materials().Variants().EnsureConcreteWarm(*m_Material, head->PipelineId,
                                                               rs.Views().GetViewPrepassFormatKey(viewId)))
        return false;
    outHead = colorDraw;
    outHead.VertexFlags = kTerrainDrawVertexFlags;
    outHead.InternedPipeline = head->PipelineId;
    outHead.PipelineMeta = head->VariantMeta.get();
    // The modifier reads gIdxVis, gVertex and TerrainParamsBuffer from set 2: the binder walks the sets the head's pipeline declares.
    outHead.PipelineSetCount = static_cast<uint32_t>(head->SetLayouts.size());
    outHead.PassKeywords = variant.Keywords;
    return true;
}

bool CBTRenderFeature::BuildDrawCommand(RenderServices& rs, ViewId viewId, MaterialKeyword passKeywords,
                                        Engine::Renderer::Material& material, DrawCommand& outCmd)
{
    // Null-variant guard (plan §9): the POC's silent failure was a vertex-stage
    // compile error that produced a pipeline with setLayouts == 0, so
    // ExecuteIndirectDraws early-outed every frame with nothing on screen. Assert
    // loudly here instead — an empty draw is better than a black frame with no clue.
    const GraphicsPipelineId pipeId = material.GetGraphicsPipelineId();
    // Still compiling on a worker (EnsureMaterial): nothing to draw yet, and not a failure.
    if (!pipeId.IsValid() && rs.Materials().IsBaseCompileInFlight(material.GetGuid()))
        return false;
    // Read under the cache mutex: workers can intern pipelines and move the cache's storage at any time.
    const uint32_t setLayoutCount = m_Device ? m_Device->GetGraphicsPipelineSetLayoutCount(pipeId) : 0u;
    if (setLayoutCount == 0)
    {
        Logger::Log::Error("CBTRenderFeature: CBT graphics variant has no descriptor set layouts "
                           "(setLayouts=0) — the composed vertex/fragment shader failed to compile. "
                           "Skipping the draw (plan §9 null-variant trap).");
        return false;
    }

    CBTResources& res = m_Instance.GetResources();

    // The surface samples the shared terrain splatmap + per-layer albedo/roughness from
    // the TerrainParams SSBO (set 2, binding 1) — the SAME buffer the CDLOD surface
    // reads, filled by the extraction system (renderer-blind), so a painted terrain is
    // A/B identical. CBT is single-terrain, so the surface reads terrains[0] (the terrain
    // BuildFrameParams selected). Without this binding the composed surface resolves a
    // null set-2 descriptor -> device fault, so refuse the draw if it is not ready
    // (BuildFrameParams already gates on an active terrain; this only trips in teardown).
    auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    const uint32_t paramsSlot = terrainFeature ? terrainFeature->GetLastTerrainParamsSlot() : 0u;
    const uint32_t terrainParamsCount =
        terrainFeature ? terrainFeature->GetTerrainParamsCount(paramsSlot) : 0u;
    const BufferHandle paramsSSBO =
        terrainFeature ? terrainFeature->GetTerrainParamsSSBO(paramsSlot) : BufferHandle{};
    // The material table, taken from the SAME published slot as the params above: a params entry
    // names its materials by absolute table index, so mixing slots would resolve a real but wrong
    // material rather than fail.
    const uint32_t terrainMaterialCount =
        terrainFeature ? terrainFeature->GetTerrainMaterialCount(paramsSlot) : 0u;
    const BufferHandle materialsSSBO =
        terrainFeature ? terrainFeature->GetTerrainMaterialTableSSBO(paramsSlot) : BufferHandle{};
    if (!paramsSSBO.IsValid() || terrainParamsCount == 0u || !materialsSSBO.IsValid() ||
        terrainMaterialCount == 0u)
    {
        Logger::Log::Warning("CBTRenderFeature: terrain params/material SSBO not ready — skipping "
                             "the CBT draw");
        return false;
    }

    // The view's draw arm: its cull view, or the ALL arm for a view the table does not list.
    const uint32_t cullView = FindCullView(viewId);
    const bool listed = cullView < kCBTMaxCullViews;
    std::vector<Engine::Renderer::DrawBindings::BufferEntry>& buffers = m_DrawBuffers[cullView];

    // Set-2 SSBOs by reflected instance name: the vertex modifier's gIdxVis/gVertex, the shared
    // TerrainParamsBuffer + TerrainMaterialTableBuffer (both nameless blocks, so the block name IS
    // the reflected name), and the planet-shading fragment buffer (gCbtSurf = per-pixel normal
    // params), plus the atlas rows. The surface buffer is offset-bound to THIS frame's ring slot so
    // the fragment reads element [0]. Refresh the handles from the live resources every frame: a stale
    // cached handle binds silently.
    if (buffers.size() != 9)
    {
        buffers.assign(9u, Engine::Renderer::DrawBindings::BufferEntry{});
        buffers[0].Name = HashStringId("gIdxVis");
        buffers[1].Name = HashStringId("gVertex");
        buffers[2].Name = HashStringId("TerrainParamsBuffer");
        buffers[3].Name = HashStringId("gCbtSurf");
        buffers[4].Name = HashStringId("gAtlasRows");
        buffers[5].Name = HashStringId("TerrainMaterialTableBuffer");
        buffers[6].Name = HashStringId("gCbtChain");
        buffers[7].Name = HashStringId("gCbtDrawLevel");
        buffers[8].Name = HashStringId("gPageTable");
    }
    // gIdxVis: cull view k's stream at word k * pool size of the visible streams, or the ALL stream.
    const uint64_t streamBytes = static_cast<uint64_t>(res.GetPoolSize()) * sizeof(uint32_t);
    buffers[0].Buffer = res.GetBuffer(listed ? CBTBinding::IndicesVisible : CBTBinding::IndicesAll);
    buffers[0].Offset = listed ? cullView * streamBytes : 0u;
    buffers[0].Range = streamBytes;
    buffers[1].Buffer = res.GetBuffer(CBTBinding::CurrentVertex);
    buffers[2].Buffer = paramsSSBO;
    buffers[2].Offset = 0u;
    buffers[2].Range = static_cast<uint64_t>(terrainParamsCount) * sizeof(Terrain::TerrainGPUParams);
    buffers[3].Buffer = res.GetSurfaceParamsBuffer();
    buffers[3].Offset = static_cast<uint64_t>(m_FrameSlot) * CBTTerrain::kCBTSurfaceParamsSlotStride;
    buffers[3].Range = sizeof(CBTTerrain::CBTSurfaceParams);
    // The atlas indirection rows (quality-sweep slice 1): the SAME binding-17 ring the compute samples,
    // offset-bound to this frame's ring slot so the surface reads Rows[windowRow] directly. Bound
    // unconditionally (the shader declares it always); a non-atlas terrain's surface never reads it.
    const uint64_t atlasRowsSlotBytes =
        static_cast<uint64_t>(CBTTerrain::kAtlasWindowRows) * CBTTerrain::kAtlasRowBytes;
    buffers[4].Buffer = res.GetAtlasRowsBuffer();
    buffers[4].Offset = static_cast<uint64_t>(m_FrameSlot) * atlasRowsSlotBytes;
    buffers[4].Range = atlasRowsSlotBytes;
    buffers[5].Buffer = materialsSSBO;
    buffers[5].Offset = 0u;
    buffers[5].Range = static_cast<uint64_t>(terrainMaterialCount) * sizeof(Terrain::TerrainMaterialRecord);
    // The draw's prefiltered height chain and this frame's level rule (the vertex modifier moves far
    // vertices to the chain level of their distance). The compat surface declares neither, and the
    // binder leaves an entry the pipeline does not reflect unbound.
    buffers[6].Buffer = res.GetHeightChainBuffer();
    buffers[7].Buffer = res.GetDrawLevelParamsBuffer();
    buffers[7].Offset = static_cast<uint64_t>(m_FrameSlot) * CBTTerrain::kCBTDrawLevelParamsSlotStride;
    buffers[7].Range = sizeof(CBTTerrain::CBTDrawLevelParams);
    // The planet fragment's page table: this frame's ring slot of the compute's binding 22. The narrow arm
    // has no ring and draws no planet from pages: gVertex stands in there, and the fragment never reads it.
    if (res.GetPageTableBuffer().IsValid())
    {
        buffers[8].Buffer = res.GetPageTableBuffer();
        buffers[8].Offset = m_PageRingOffset[m_FrameSlot];
        buffers[8].Range = m_PageRingBytes[m_FrameSlot] != 0u ? m_PageRingBytes[m_FrameSlot]
                                                              : CBTTerrain::kCBTPageHeaderWords * sizeof(uint32_t);
    }
    else
    {
        buffers[8].Buffer = buffers[1].Buffer;
        buffers[8].Offset = 0u;
        buffers[8].Range = 0u;
    }
    // The record the view draws: its cull view's record, or the ALL record. Each indexCount is bounded by
    // PrepareBisectorIndirect's clamp (3*POOL), so the offset-selected draw never walks past the identity
    // index buffer.
    const uint32_t drawStream = listed ? CBTCullViewDrawStream(cullView) : kDrawStreamAll;

    // Env-gated (GE_CBT_DESC_DEBUG) diagnostic: dump every set-2 handle the binder
    // resolves for this draw (by reflected name), plus the indirect buffer + the
    // record byte offset the DrawIndexedIndirectCount reads. A device-lost
    // repro then shows whether a set-2 handle went 0/stale (unresolved -> the binder's
    // own "set=2 binding=N not resolvable" warning fires; grep for it), whether the
    // per-frame params handle churns (a cycling handle on the fragile per-draw-SSBO
    // path — the 4dec2485c C3 concern), or whether all handles stay valid (=> the fault
    // is downstream in the descriptor-buffer write / the offset indirect read). The
    // record CONTENTS are proven well-formed offline by VisibleRecordDrawInputWellFormed.
    static const bool kCbtDescDebug = std::getenv("GE_CBT_DESC_DEBUG") != nullptr;
    if (kCbtDescDebug)
    {
        Logger::Log::Info("CBT.DrawBindings view={} cullView={} basePipe=0x{:x} set2[gIdxVis]=0x{:x}+{} "
                          "set2[gVertex]=0x{:x} set2[TerrainParamsBuffer]=0x{:x} paramsRange={} identityIB=0x{:x} "
                          "countBuf=0x{:x} indirectBuf=0x{:x} recordOffset={} meta={}",
                          static_cast<uint32_t>(viewId), cullView, pipeId.Value, buffers[0].Buffer.id,
                          buffers[0].Offset, buffers[1].Buffer.id, buffers[2].Buffer.id, buffers[2].Range,
                          res.GetIdentityIndexBuffer().id, res.GetDrawCountBuffer().id,
                          res.GetBuffer(CBTBinding::IndirectDraw).id, drawStream * kIndirectDrawStrideBytes,
                          static_cast<const void*>(material.GetShaderMeta().get()));
    }

    outCmd = DrawCommand{};
    // No pinned pipeline: the base one above is compiled from the material's own
    // keywords and knows nothing about what the pass adds. Leaving it unset lets
    // the world pass resolve the variant for `PassKeywords` — which is what makes
    // the SSSR normal-roughness + albedo outputs exist on the terrain at all, and
    // matches the rows MaterialVariantCook emits for this material.
    outCmd.Material = &material;
    outCmd.VertexFlags = kTerrainDrawVertexFlags;
    outCmd.PassKeywords = passKeywords;
    // No vertex buffer (customVertexShader); an identity index buffer so the
    // DrawIndexedIndirectCount path walks gl_VertexIndex 0..indexCount-1.
    outCmd.Geometry.AltGeom = {BufferHandle{}, res.GetIdentityIndexBuffer(), IndexType::Uint32};
    outCmd.UseIndirect = true;
    outCmd.IndirectCommandBuffer = res.GetBuffer(CBTBinding::IndirectDraw);
    outCmd.IndirectCountBuffer = res.GetDrawCountBuffer();
    outCmd.IndirectMaxDrawCount = kDrawCountValue; // 1
    outCmd.IndirectStride = kIndirectDrawStrideBytes; // 20 = VkDrawIndexedIndirectCommand
    outCmd.IndirectCommandOffset = static_cast<size_t>(drawStream) * kIndirectDrawStrideBytes;
    outCmd.Bindings.Buffers = buffers;

    // The twelve maps cbt_surface declares by name under the compat profile (set 2, b20-31). The
    // bindless profile reaches the same images through the indices already in the params/material
    // records, so this whole set exists only there. An invalid handle binds nothing and the shader's
    // own unbound-sentinel tests (AlbedoTex == 0 and friends) still decide what gets sampled.
    //
    // Two layers, not four: the compat arm clamps the layer ordinal and wraps 2-3 onto the last
    // bound layer. The ordinal is the ROLE SLOT (a fixed per-terrain mapping), not a per-pixel
    // choice, which is what makes a fixed binding correct rather than approximate.
    const std::optional<TerrainECS::TerrainInstanceInfo> drawnTerrain =
        rs.GetProfile().IsCompat() && terrainFeature != nullptr ? terrainFeature->GetDrawnTerrain() : std::nullopt;
    if (drawnTerrain)
    {
        const TerrainECS::TerrainHandle primary = drawnTerrain->Handle;
        const auto layers = terrainFeature->GetCompatLayerTextures();
        // One sampler for all twelve: the compat surface declares separate texture + sampler
        // because a sampler2D apiece would blow WebGPU's 16-per-stage sampler limit and fail
        // pipeline creation outright. It REPEATS — the layer maps tile from a world-space UV, so
        // the heightmap's clamp sampler would collapse every tap onto one edge texel.
        const auto sampler = terrainFeature->GetLayerSampler();
        m_DrawTextures.clear();
        m_DrawTextures.reserve(14u);
        const auto bind = [&](const char* name, Rendering::TextureHandle tex) {
            Engine::Renderer::DrawBindings::TextureEntry e{};
            e.Name = HashStringId(name);
            e.Texture = tex;
            e.Sampler = sampler;
            m_DrawTextures.push_back(e);
        };
        bind("cbt_Normalmap", terrainFeature->GetNormalmapTexture(primary));
        bind("cbt_Splatmap", terrainFeature->GetSplatmapTexture(primary));
        bind("cbt_AtlasNormal", terrainFeature->GetAtlasNormalTexture(primary));
        bind("cbt_AtlasNormalCoarse", terrainFeature->GetAtlasNormalCoarseTexture(primary));
        bind("cbt_AtlasSplat", terrainFeature->GetAtlasSplatTexture(primary));
        bind("cbt_AtlasSplatCoarse", terrainFeature->GetAtlasSplatCoarseTexture(primary));
        bind("cbt_Layer0Albedo", layers.Albedo[0]);
        bind("cbt_Layer0Normal", layers.Normal[0]);
        bind("cbt_Layer0Orm", layers.Orm[0]);
        bind("cbt_Layer1Albedo", layers.Albedo[1]);
        bind("cbt_Layer1Normal", layers.Normal[1]);
        bind("cbt_Layer1Orm", layers.Orm[1]);
        // The unified color map; the params row's kTerrainFlagHasColorMap says whether to read it.
        bind("cbt_Colormap", terrainFeature->GetFieldTexture(TerrainECS::TerrainField::Color, primary,
                                                             TerrainECS::TerrainFieldMap::Unified));
        {
            // The shared sampler is its own binding (32), so it needs its own entry; a texture
            // entry's Sampler only pairs with that texture.
            Engine::Renderer::DrawBindings::TextureEntry e{};
            e.Name = HashStringId("cbt_MapSampler");
            e.Sampler = sampler;
            m_DrawTextures.push_back(e);
        }
        outCmd.Bindings.Textures = m_DrawTextures;
    }
    else if (!rs.GetProfile().IsCompat())
    {
        // The far-field normal chain the full-profile surface samples (cbt_NormalChain); the compat
        // surface declares none.
        m_DrawTextures.resize(2u + m_DrawSurfacePlanes.size());
        m_DrawTextures[0] = Engine::Renderer::DrawBindings::TextureEntry{};
        m_DrawTextures[0].Name = HashStringId("cbt_NormalChain");
        m_DrawTextures[0].Texture = res.GetNormalChainTexture();
        m_DrawTextures[0].Sampler = res.GetHeightSampler();
        // The planet fragment's page cache, the texture the update samples this frame; the flat default
        // while no terrain draws from pages (the fragment then reads none).
        m_DrawTextures[1] = Engine::Renderer::DrawBindings::TextureEntry{};
        m_DrawTextures[1].Name = HashStringId("gPageCache");
        m_DrawTextures[1].Texture =
            m_DrawPageCache.IsValid() ? m_DrawPageCache : res.GetDefaultAtlasHeightTexture();
        m_DrawTextures[1].Sampler = res.GetHeightSampler();
        // The surface plane caches of a paged planar terrain (bindings 34 to 37); the flat default for a
        // plane it does not have (the fragment reads only the planes in SurfacePagedPlanes).
        constexpr std::array<const char*, 4> kPlaneNames = {"cbt_SurfaceSplat", "cbt_SurfaceNormal",
                                                            "cbt_SurfaceGrass", "cbt_SurfaceColor"};
        for (std::size_t plane = 0; plane < kPlaneNames.size(); ++plane)
        {
            Engine::Renderer::DrawBindings::TextureEntry& entry = m_DrawTextures[2u + plane];
            entry = Engine::Renderer::DrawBindings::TextureEntry{};
            entry.Name = HashStringId(kPlaneNames[plane]);
            entry.Texture = m_DrawSurfacePlanes[plane].IsValid() ? m_DrawSurfacePlanes[plane]
                                                                 : res.GetDefaultAtlasHeightTexture();
            entry.Sampler = res.GetHeightSampler();
        }
        outCmd.Bindings.Textures = m_DrawTextures;
    }

    return true;
}

void CBTRenderFeature::EmitForwardDraw(RenderServices& rs, RenderGraph::RGFrame& frame, ViewId viewId,
                                       MaterialKeyword passKeywords, bool withPrepassHead, bool probeFace)
{
    // Bisect toggle (GE_CBT_NO_DRAW=1): the CBT.Update compute keeps running, and no view draws the terrain.
    static const bool kCbtNoDraw = std::getenv("GE_CBT_NO_DRAW") != nullptr;
    if (kCbtNoDraw)
        return;
    // The terrain draws into this view, so an update that is not at rest can change the view's depth.
    if (WritesDynamicDepth())
        rs.NotifyUnversionedMotion(viewId);

    // The update outputs, imported into this frame once: every view's reads resolve to the same buffers,
    // so each draw gets its compute-to-graphics edge.
    const CBTTerrain::CBTUpdateOutputs outputs = CBTTerrain::CBTUpdateNode::ImportOutputs(frame, m_Instance);
    if (!outputs.IndirectDraw.IsValid())
        return;

    if (!EnsureMaterial(rs))
        return;
    DrawCommand cmd{};
    if (!BuildDrawCommand(rs, viewId, passKeywords, probeFace ? *m_ProbeFaceMaterial : *m_Material, cmd))
        return;
    cmd.Producer = m_DrawProducer;
    const bool listed = FindCullView(viewId) < kCBTMaxCullViews;
    if (!listed && !probeFace)
        NoteUnlistedCullView(rs, viewId);

    // The head is the color draw drawn again by the material's depth-only variant into the camera
    // prepass: the same record through the same vertex modifier, so both rasterize the same depth.
    DrawCommand head{};
    const bool hasHead = withPrepassHead && BuildPrepassHead(rs, viewId, cmd, head);
    head.Producer = cmd.Producer;

    // A contributor of the view's world pass, not a pass of its own: it reuses the pass's set 0 and adds
    // only its set 2.
    rs.EmitForwardCommand(viewId, cmd, hasHead ? ForwardDrawDepth::Prepass : ForwardDrawDepth::ColourPass,
                          hasHead ? &head : nullptr);
    if (probeFace)
        EmitProbeFaceFarDraw(rs, frame, viewId, cmd);
    // The draws read the indirect args, the view's index stream, the vertex cache and the height chain
    // (vertex stage). The identity index and count buffers are static and not declared.
    const std::pair<RenderGraph::RGBuffer, RenderGraph::RGBufferRead> drawReads[] = {
        {outputs.IndirectDraw, RenderGraph::RGBufferRead::Indirect},
        {listed ? outputs.IndicesVisible : outputs.IndicesAll, RenderGraph::RGBufferRead::Storage},
        {outputs.CurrentVertex, RenderGraph::RGBufferRead::Storage},
        {outputs.HeightChain, RenderGraph::RGBufferRead::Storage},
    };
    const ForwardBufferReaders readers =
        hasHead ? ForwardBufferReaders::WorldPassAndPrepass : ForwardBufferReaders::WorldPass;
    for (const auto& [buffer, access] : drawReads)
        rs.EmitForwardSampledBufferRead(frame, viewId, buffer, access, readers);
    // The surface samples the far-field normal chain the update writes (fragment stage, world pass).
    if (outputs.NormalChain.IsValid())
        rs.EmitForwardSampledRead(frame, viewId, outputs.NormalChain);
    // The planet surface samples the page cache the update samples (gPageCache, full profile only). The import
    // dedups by handle, so the world pass reads the update's "CBT.HeightSource".
    if (m_DrawPageCache.IsValid() && !rs.GetProfile().IsCompat())
        rs.EmitForwardSampledRead(
            frame, viewId, frame.ImportExternalTexture("CBT.HeightSource", m_DrawPageCache, ResourceState::ShaderResource));
    // A paged planar surface samples its plane caches, which the terrain upload pass leaves in ShaderResource.
    for (const TextureHandle plane : m_DrawSurfacePlanes)
        if (plane.IsValid())
            rs.EmitForwardSampledRead(
                frame, viewId,
                frame.ImportExternalTexture("Terrain.SurfacePageCache", plane, ResourceState::ShaderResource));
}

void CBTRenderFeature::EmitProbeFaceFarDraw(RenderServices& rs, RenderGraph::RGFrame& frame, ViewId viewId,
                                            const DrawCommand& faceDraw)
{
    if (rs.GetProfile().IsCompat())
        return;
    const float nearPlane = rs.Views().ResolveCameraRanges(viewId).Near;
    assert(nearPlane > 0.0f && "a probe face camera has a near plane");
    if (!(nearPlane > 0.0f))
        return;
    // A face draws no ocean and cuts a water mesh at its far plane, so the far draw clips the ground under the water's
    // surface: the cube keeps the sky's floor there, not a dry seabed. The clip is a clip distance: on a device
    // without it, a scene with water gets no far draw.
    const CBTWaterPlane water = ResolveWaterSurface(rs, m_TerrainSeaLevel);
    if (water.HasPlane() && !rs.GetProfile().UseClipDistance)
        return;
    // One block a frame serves every face: the faces share the near plane and this frame's level rule. The far
    // draw's span reads the bindings when the world pass records, so they stay as filled for the whole frame.
    if (m_ProbeFarDrawFrame != frame.FrameIndex())
    {
        const auto level = frame.AllocUpload<CBTTerrain::CBTDrawLevelParams>();
        if (!level.Valid())
            return;
        *level.Ptr = m_DrawLevel;
        const float clipsWater = water.HasPlane() ? 1.0f : 0.0f;
        level.Ptr->FarDraw = Mathematics::Vector4(nearPlane * kProbeFaceFarDrawNearScale, clipsWater,
                                                  water.HasPlane() ? water.SurfaceY : 0.0f, 0.0f);
        m_ProbeFarDrawBuffers.assign(faceDraw.Bindings.Buffers.begin(), faceDraw.Bindings.Buffers.end());
        static const auto kDrawLevelName = HashStringId("gCbtDrawLevel");
        for (DrawBindings::BufferEntry& entry : m_ProbeFarDrawBuffers)
        {
            if (entry.Name != kDrawLevelName)
                continue;
            entry.Buffer = level.Buffer;
            entry.Offset = level.Offset;
            entry.Range = sizeof(CBTTerrain::CBTDrawLevelParams);
        }
        m_ProbeFarDrawFrame = frame.FrameIndex();
    }
    DrawCommand farDraw = faceDraw;
    farDraw.Bindings.Buffers = m_ProbeFarDrawBuffers;
    rs.EmitForwardCommand(viewId, farDraw, ForwardDrawDepth::ColourPass, nullptr);
}

void CBTRenderFeature::EmitFollowerDraw(ForwardEmitContext& ctx)
{
    const bool follower = ctx.Purpose == ForwardEmitPurpose::PlanarReflection ||
                          ctx.Purpose == ForwardEmitPurpose::ReflectionProbeCapture;
    if (!follower || ctx.Services == nullptr || ctx.Frame == nullptr)
        return;
    if (!m_Active || !m_Initialized)
        return;
    // The draw reads the buffers of this frame's update, so it goes only into the graph that claimed it.
    if (!UpdateDeclaredInGraph(ctx.Frame, ctx.Frame->FrameIndex()))
        return;
    RenderServices& rs = *ctx.Services;
    const auto* terrainRender = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    const ViewDesc* view = rs.Views().FindViewDesc(ctx.ViewId);
    if (terrainRender == nullptr || view == nullptr ||
        !terrainRender->ViewDrawsActiveTerrain(view->ActiveRenderLayerMask()))
        return;
    // A mirror or a probe face has no camera prepass. A probe face draws with the probe face material (no shadows,
    // fog or image-based light; flat ambient), every leaf (it is in no cull-view table), and every leaf again with
    // no far plane (EmitProbeFaceFarDraw).
    const bool probeFace = ctx.Purpose == ForwardEmitPurpose::ReflectionProbeCapture;
    EmitForwardDraw(rs, *ctx.Frame, ctx.ViewId, MaterialKeyword::None, /*withPrepassHead=*/false, probeFace);
}

void CBTRenderFeature::CollectCullViewCandidates(RenderServices& rs, ViewId claimingView,
                                                 std::span<const ViewId> graphViews)
{
    m_CullViewCandidates.clear();
    const ViewRegistry& views = rs.Views();
    const auto* terrainRender = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    if (const ViewDesc* claiming = views.FindViewDesc(claimingView))
        views.CollectDerivedCullViews(*claiming, views.ResolveCameraData(claimingView), m_CullViewCandidates);
    for (const ViewId id : graphViews)
    {
        const ViewDesc* view = views.FindViewDesc(id);
        if (id == claimingView || view == nullptr || !PipelineViewDrawsCbtTerrain(*view, terrainRender))
            continue;
        const CameraData camera = views.ResolveCameraData(id);
        m_CullViewCandidates.push_back({id, camera});
        views.CollectDerivedCullViews(*view, camera, m_CullViewCandidates);
    }
}

void CBTRenderFeature::BuildCullViewTable(RenderServices& rs, ViewId viewId, std::span<const ViewId> graphViews,
                                          CBTTerrain::CBTFrameParams& params)
{
    m_CullViews.clear();
    m_CullViews.push_back(viewId);
    if (!m_Initialized)
        return;
    CollectCullViewCandidates(rs, viewId, graphViews);
    // The matrices take points relative to the claiming view's render origin, the frame Classify fetches
    // the corners in (params.RenderOriginSector). They are unjittered; a flipped viewport acts after clip space.
    const Mathematics::Vector3Int claimingSector = CameraRenderOriginSector(rs.Views().ResolveCameraData(viewId));
    for (const ViewRegistry::DerivedCullView& candidate : m_CullViewCandidates)
    {
        if (m_CullViews.size() == kCBTMaxCullViews)
            break;
        if (std::find(m_CullViews.begin(), m_CullViews.end(), candidate.View) != m_CullViews.end())
            continue;
        const size_t extra = m_CullViews.size() - 1u;
        params.CullViewProjRel[extra] = CullViewProjection(candidate.Camera, claimingSector);
        // The horizon cull's eye is full world, the stored eye rounded once to fp32, as CameraPos is.
        const Mathematics::Vector3 eye = CameraEye(candidate.Camera) - Mathematics::WorldPosition{};
        params.CullViewEye[extra] = Mathematics::Vector4(eye.x, eye.y, eye.z, 1.0f);
        m_CullViews.push_back(candidate.View);
    }
    // A refused allocation keeps the views whose streams fit; the others draw every leaf.
    CBTResources& resources = m_Instance.GetResources();
    if (!resources.ProvisionCullViewStreams(static_cast<uint32_t>(m_CullViews.size())))
        m_CullViews.resize(resources.GetCullViewStreams());
    params.CullViewInfo[0] = static_cast<uint32_t>(m_CullViews.size()) - 1u;
    // The seabed that the ocean hides from a listed view leaves that view's stream (Kernel_Classify). The kernel
    // measures every path under the water plane's floor, so a view whose cover has another floor hides nothing.
    if (m_WaterPlane.Source != CBTWaterPlaneSource::Ocean)
        return;
    for (size_t view = 0; view < m_CullViews.size(); ++view)
    {
        const Ocean::OceanSeabedCover cover = SeabedCoverOfView(rs, m_CullViews[view]);
        if (cover.HiddenPathM > 0.0f && cover.SurfaceFloorY == params.WaterPlane[0])
        {
            const Mathematics::Vector3 axis = ViewAxis(rs.Views().ResolveCameraData(m_CullViews[view]));
            params.SeabedCover[view] = Mathematics::Vector4(axis.x, axis.y, axis.z, cover.HiddenPathM);
            params.SeabedRefractionReach[view] = cover.RefractionReach;
            params.SeabedRayDrop[view] = cover.SteepestRayDrop;
        }
    }
}

uint32_t CBTRenderFeature::FindCullView(ViewId viewId) const
{
    const auto it = std::find(m_CullViews.begin(), m_CullViews.end(), viewId);
    return it == m_CullViews.end() ? kCBTMaxCullViews : static_cast<uint32_t>(it - m_CullViews.begin());
}

void CBTRenderFeature::NoteUnlistedCullView(const RenderServices& rs, ViewId viewId)
{
    // A view left out of a table with room (a mirror that the claim of this frame did not see yet, or a
    // view past a refused grow) also draws the whole terrain; only a full table is the user's to change.
    if (m_CullViews.size() < kCBTMaxCullViews)
        return;
    if (std::find(m_LoggedUnlistedCullViews.begin(), m_LoggedUnlistedCullViews.end(), viewId) !=
        m_LoggedUnlistedCullViews.end())
        return;
    m_LoggedUnlistedCullViews.push_back(viewId);
    const ViewDesc* view = rs.Views().FindViewDesc(viewId);
    Logger::Log::Warning("CBT terrain: the view '{}' draws the whole terrain without culling (correct, and slower): "
                         "the terrain culls for at most {} views at once, and other views use all of them. Close "
                         "a view that shows the terrain (a second Game view, a split-screen camera, a planar "
                         "reflection) to give this view its culling back.",
                         view != nullptr && view->debugName != nullptr ? view->debugName : "unnamed",
                         kCBTMaxCullViews);
}

void CBTRenderFeature::ApplyHeightChain(const TerrainECS::TerrainInstanceInfo& terrain,
                                        const Rendering::CameraData& camera, std::span<const uint32_t> heightPageWords,
                                        uint32_t frameIndex, CBTTerrain::CBTFrameParams& out)
{
    CBTTerrain::CBTDrawLevelParams level{};
    uint32_t samplesX = 0;
    uint32_t samplesZ = 0;
    if (m_Device && terrain.HeightmapTexture.IsValid())
        m_Device->GetTextureSize(terrain.HeightmapTexture, samplesX, samplesZ);
    const bool planar = m_DomainConfig.DomainMode == CBTTerrain::kDomainPlanar && !m_KernelSet.IsNarrowHeap();
    const bool paged = planar && heightPageWords.size() >= 2u;
    const bool unified = planar && out.AtlasParams1[2] == 0.0f && samplesX >= 2u && samplesZ >= 2u &&
                         samplesX <= 0xFFFFu && samplesZ <= 0xFFFFu;
    // A paged draw measures its level on the height pages' lattice: words 0 and 1 of its table.
    const float scale = paged     ? DrawLevelScale(camera, m_TargetPixelError, terrain.SizeX, terrain.SizeZ,
                                                   heightPageWords[0], heightPageWords[1])
                        : unified ? DrawLevelScale(camera, m_TargetPixelError, terrain.SizeX, terrain.SizeZ, samplesX,
                                                   samplesZ)
                                  : 0.0f;
    const bool chained = unified && scale > 0.0f && CBTTerrain::CBTHeightChainTopLevel(samplesX, samplesZ) > 0u &&
                         CBTTerrain::CBTHeightRangeFirstLevel(samplesX - 1u, samplesZ - 1u) != 0u &&
                         m_Instance.ProvisionHeightChainWords(CBTTerrain::CBTHeightChainWords(samplesX, samplesZ));
    // Only the surface of a paged or chained draw can set the terrain shadow's receiver, so only those draws publish
    // the rule: the ray-traced mask (TerrainShadowMap::DrawLevelScale) then reads the receiver the surface reads.
    if (scale > 0.0f && (paged || chained))
    {
        level.Eye[0] = out.CameraPos[0];
        level.Eye[1] = out.CameraPos[1];
        level.Eye[2] = out.CameraPos[2];
        level.Eye[3] = scale;
    }
    out.HeightChain[0] = 0.0f;
    out.HeightChain[1] = 0.0f;
    if (chained)
    {
        out.HeightChain[0] = scale;
        out.HeightChain[1] = static_cast<float>(CBTTerrain::CBTHeightChainTopLevel(samplesX, samplesZ));
        level.Height[0] = out.TerrainSize[2];
        level.Height[1] = out.TerrainSize[3];
        level.Lattice[0] = samplesX | (samplesZ << 16u);
        // The far-field normal chain the surface samples, or 0 mips (the level-0 map everywhere).
        if (m_Instance.ProvisionNormalChain(samplesX, samplesZ))
            level.Lattice[1] = CBTTerrain::CBTNormalChainMips(samplesX, samplesZ);
    }
    // The draw clips where Classify culls, chained or not (GE_CLIP_DISTANCE in the vertex modifier).
    level.SurfaceExtent = out.SurfaceExtent;
    m_DrawLevel = level;
    m_Instance.UploadDrawLevelParams(frameIndex, level);
}

bool CBTRenderFeature::SampleSphereSurfaceHeight(const Mathematics::Vector3& direction, float32& outHeight) const
{
    const TerrainECS::TerrainService* service = TerrainECS::TerrainService::TryGet();
    const TerrainECS::TerrainPages* pages = service ? service->FindTerrainPages() : nullptr;
    if (!pages)
        return false;
    const TerrainECS::SurfaceHeightQuery query = pages->PlanetSurfaceQuery(m_DomainConfig.PlanetEntity);
    TerrainECS::SurfaceHeightSample sample;
    if (!query.IsSpherical() ||
        !query.SampleHeight(query.Sphere().Center + direction, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, sample))
        return false;
    // The pages hold heights above their reference radius; the caller measures from PlanetRadius.
    outHeight = static_cast<float32>(sample.Height + query.Sphere().ReferenceRadius - m_DomainConfig.PlanetRadius);
    return true;
}

Mathematics::Vector4 CBTRenderFeature::SurfaceExtentOf(const TerrainECS::TerrainInstanceInfo& terrain,
                                                       uint32_t domainMode)
{
    // A tiled terrain's lattice covers whole tiles; the draw ends at the authored size. Planar only.
    if (domainMode != CBTTerrain::kDomainPlanar)
        return Mathematics::Vector4(CBTTerrain::kCBTSurfaceUnclipped, CBTTerrain::kCBTSurfaceUnclipped, 0.0f, 0.0f);
    return Mathematics::Vector4(SurfaceExtentAxis(terrain.AuthoredSizeX, terrain.SizeX),
                                SurfaceExtentAxis(terrain.AuthoredSizeZ, terrain.SizeZ), 0.0f, 0.0f);
}

bool CBTRenderFeature::BuildFrameParams(RenderServices& rs, Rendering::ViewId viewId,
                                        uint32_t renderWidth, uint32_t renderHeight,
                                        uint32_t frameIndex, CBTTerrain::CBTFrameParams& out)
{
    // The first active terrain from TerrainRenderFeature — the SAME heightmap +
    // world size CDLOD renders, so the A/B compares identical data. C4 is
    // single-terrain (plan §8 C4); multi-terrain selection is a later slice.
    auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    if (!terrainFeature)
    {
        m_Instance.SetHeightSource(frameIndex, Rendering::TextureHandle{}); // reset slot to default
        m_Instance.SetAtlasSource(frameIndex, Rendering::TextureHandle{});
        m_Instance.SetCoarseSource(frameIndex, Rendering::TextureHandle{});
        m_BoundHeightmap = {};
        m_HasBoundTerrain = false;
        m_TerrainShadowSource = {};
        m_PlanarHorizonBounds = {};
        return false;
    }
    const std::optional<TerrainECS::TerrainInstanceInfo> drawnTerrain = terrainFeature->GetDrawnTerrain();
    if (!drawnTerrain)
    {
        m_Instance.SetHeightSource(frameIndex, Rendering::TextureHandle{}); // no dangling descriptor
        m_Instance.SetAtlasSource(frameIndex, Rendering::TextureHandle{});
        m_Instance.SetCoarseSource(frameIndex, Rendering::TextureHandle{});
        m_BoundHeightmap = {};
        m_HasBoundTerrain = false;
        m_TerrainShadowSource = {};
        m_PlanarHorizonBounds = {};
        return false;
    }
    const TerrainECS::TerrainInstanceInfo& t = *drawnTerrain;

    // Bind the terrain heightmap into THIS frame's height-source ring slot (or the
    // flat default until it is uploaded). Only the current frame slot is rewritten, so
    // a mid-session heightmap handle change never touches an in-flight ring element.
    m_Instance.SetHeightSource(frameIndex, t.HeightmapTexture);
    // The paged height resolve (TerrainPageFeature): when the terrain's height is paged, the
    // update samples the page cache through its page table (bindings 23 and 22) instead of the
    // unified or atlas texture, which stay bound for the readers that still use them.
    std::span<const uint32_t> pageWords;
    uint64_t pageVersion = 0;
    const Rendering::TextureHandle pageCache = PagedHeightSource(t.Handle.Index, pageWords, pageVersion);
    // A paged terrain's surface words, planar or planet, follow its height words in the ring slot. A
    // terrain whose tables the ring does not hold is not paged (LatchedTable), so the grass agrees.
    std::span<const uint32_t> surfaceWords;
    uint64_t surfaceVersion = 0;
    const uint32_t surfacePlanes =
        pageCache.IsValid() ? PagedSurfacePlanes(t.Handle.Index, surfaceWords, surfaceVersion) : 0u;
    const uint32_t pageSlot = CBTTerrain::CBTFrameRingSlot(frameIndex);
    TerrainECS::TerrainPageTableRing::Slot ring{};
    if (pageCache.IsValid())
    {
        ring = m_Services->GetFeature<TerrainECS::TerrainPageFeature>()->BindTableRing(t.Handle.Index,
                                                                                      t.Handle.Generation);
        assert(ring.Buffer.IsValid() && "LatchedTable answers true only for tables that the ring holds");
    }
    if (surfacePlanes == 0u)
        m_DrawSurfacePlanes.fill({});
    m_Instance.SetPageTable(ring.Buffer, ring.FirstWord);
    m_PageRingOffset[pageSlot] = ring.Offset;
    m_PageRingBytes[pageSlot] = ring.Bytes;
    m_DrawSurfacePageBase = static_cast<uint32_t>(pageWords.size());
    m_DrawSurfacePlaneBits = surfacePlanes;
    m_BoundTerrainIndex = t.Handle.Index;
    m_HasBoundTerrain = true;
    // A switch re-evaluates every corner in this frame. The tree restarts in the next EnsureSeeded.
    if (m_TreeSeed.NoteDrawnTerrain(t.Handle.Index, t.Handle.Generation))
        m_ForceVertexEval.store(true, std::memory_order_relaxed);
    // The corners switch between the texture (a planet's closed-form relief) and the pages: every corner
    // re-evaluates on every domain.
    const bool sourceChanged = m_TreeSeed.NoteHeightSource(pageCache.IsValid());
    if (sourceChanged)
        m_ForceVertexEval.store(true, std::memory_order_relaxed);
    LogCommittedHeightSource(t.Handle.Index, t.Handle.Generation, pageCache.IsValid(), sourceChanged, frameIndex);
    // Invalid until the heightmap uploads; feeds the C5 read edge (the page cache when paged, the
    // atlas when atlas-backed).
    m_BoundHeightmap =
        pageCache.IsValid() ? pageCache : BoundHeightSource(t.AtlasBacked, t.AtlasHeightTexture, t.HeightmapTexture);
    // The clearance map reads the ground this draw reads: the height pages through this frame's ring
    // slot when paged, else the unified height texture, whose size is the lattice either way. An
    // atlas-backed terrain has no unified texture and casts no map.
    m_TerrainShadowSource = {};
    m_TerrainShadowSource.HeightTexture = t.AtlasBacked ? Rendering::TextureHandle{} : t.HeightmapTexture;
    if (pageCache.IsValid())
    {
        m_TerrainShadowSource.PageCache = pageCache;
        m_TerrainShadowSource.PageSlotBuffer = ring.Buffer;
        m_TerrainShadowSource.PageSlotOffset = ring.Offset;
        m_TerrainShadowSource.PageSlotBytes = ring.Bytes;
    }
    m_TerrainShadowSource.CastShadows = t.CastShadows;

    // Phase E resident-window atlas (design §3). An atlas-backed terrain drives the CBT
    // height sample through the indirection SSBO (binding 17) + atlas texture (binding 18)
    // instead of the unified heightmap: bind the atlas texture for this ring slot, upload the
    // indirection rows ONLY when the residency table changed since this slot was last written
    // (quiescence — a parked camera uploads nothing), and set the atlas geometry in the frame
    // params so VertexEval's CBT_SampleHeight resolves UV -> tile -> slot. The C5 read edge
    // then tracks the atlas texture (patched by TerrainUploadNode) instead of a heightmap.
    const uint32_t atlasSlot = CBTTerrain::CBTFrameRingSlot(frameIndex);
    if (t.AtlasBacked && t.AtlasHeightTexture.IsValid())
    {
        m_Instance.SetAtlasSource(frameIndex, t.AtlasHeightTexture);
        // Bind the out-of-window coarse height field (binding 19): an out-of-window tile resolves
        // through it, height-continuous with the resident relief at the window edge (design Risk 3).
        m_Instance.SetCoarseSource(frameIndex, t.AtlasCoarseTexture);
        // F1: a bound-terrain change brings a different atlas texture whose TableVersion may
        // numerically equal the previous terrain's; the version gate alone would then skip the row
        // upload and terrain B would resolve through terrain A's rows. A texture change resets the
        // slot's uploaded version so the new rows re-upload (this also forces the first upload).
        if (m_AtlasBoundTexture[atlasSlot] != t.AtlasHeightTexture)
        {
            m_AtlasBoundTexture[atlasSlot] = t.AtlasHeightTexture;
            m_AtlasUploadedTableVersion[atlasSlot] = ~0ull;
        }
        // Upload the indirection rows only when this slot has not seen the current table version
        // (a parked camera re-uploads nothing — GPU quiescence). Extraction publishes the rows every
        // frame, so a slot flagged dirty by a version bump or F1's texture-change reset always finds
        // them — no stale-row hole (see the binding-17 proof).
        if (m_AtlasUploadedTableVersion[atlasSlot] != t.AtlasTableVersion)
        {
            m_Instance.UploadAtlasRows(frameIndex, t.AtlasRowBytes.data(), t.AtlasRowCount);
            m_AtlasUploadedTableVersion[atlasSlot] = t.AtlasTableVersion;
        }
        out.AtlasParams0[0] = static_cast<float>(t.AtlasDim);
        out.AtlasParams0[1] = static_cast<float>(t.AtlasSlotStride);
        out.AtlasParams0[2] = static_cast<float>(t.AtlasSlotsPerRow);
        out.AtlasParams0[3] = static_cast<float>(t.AtlasTileRes);
        out.AtlasParams1[0] = static_cast<float>(t.AtlasTilesPerAxisX);
        out.AtlasParams1[1] = static_cast<float>(t.AtlasTilesPerAxisZ);
        out.AtlasParams1[2] = 1.0f;                                 // enabled
        out.AtlasParams1[3] = static_cast<float>(t.AtlasCoarseDim); // coarse field texels/axis (binding 19)
    }
    else
    {
        m_Instance.SetAtlasSource(frameIndex, Rendering::TextureHandle{});  // reset slot to default
        m_Instance.SetCoarseSource(frameIndex, Rendering::TextureHandle{}); // no dangling coarse descriptor
        m_AtlasBoundTexture[atlasSlot] = {};              // a later re-enable re-uploads the rows
        m_AtlasUploadedTableVersion[atlasSlot] = ~0ull;
        out.AtlasParams1[2] = 0.0f; // disabled -> the unified height sample path
    }
    m_Instance.SetPageCacheSource(frameIndex, pageCache);
    if (pageCache.IsValid())
        out.AtlasParams1[2] = 2.0f; // the paged resolve (cbt_layout.glsl CBT_SampleHeight)

    const Rendering::CameraData cam = rs.Views().ResolveCameraData(viewId);
    // Classify takes the rebased view-proj and the render origin sector of the same CameraData
    // the CameraUBO draw path reads (ViewRegistry::ResolveCameraData), so terrain and meshes
    // agree on the camera. At sector (0,0,0) viewProjRel equals the world viewProj.
    std::memcpy(out.ViewProjRel, cam.viewProjRel.Data(), sizeof(out.ViewProjRel));
    // The eye stays FULL world, the stored eye rounded once to fp32: the horizon cull takes it and the corners from
    // the planet's center (PlanetCenter) and needs true radii, not the rebased frame.
    const Mathematics::Vector3 eye = CameraEye(cam) - Mathematics::WorldPosition{};
    out.CameraPos[0] = eye.x;
    out.CameraPos[1] = eye.y;
    out.CameraPos[2] = eye.z;
    out.CameraPos[3] = 1.0f;
    // Sector as float(int) — exact for |sector| < 2^23; the shader reconstructs
    // originWorld = xyz * CBT_SECTOR_SIZE, matching GE_RenderOriginWorld bit-for-bit.
    out.RenderOriginSector[0] = static_cast<float>(cam.renderOriginSector[0]);
    out.RenderOriginSector[1] = static_cast<float>(cam.renderOriginSector[1]);
    out.RenderOriginSector[2] = static_cast<float>(cam.renderOriginSector[2]);
    out.RenderOriginSector[3] = static_cast<float>(cam.renderOriginSector[3]); // sector size (informational)

    const float splitPx = CBTTerrain::SplitThresholdPixels(m_TargetPixelError, renderHeight);
    m_AppliedSplitThresholdPx = splitPx;
    m_AppliedRenderHeightPx = renderHeight;
    out.Screen[0] = static_cast<float>(renderWidth);
    out.Screen[1] = static_cast<float>(renderHeight);
    out.Screen[2] = splitPx;         // split threshold
    out.Screen[3] = splitPx * 0.5f;  // merge threshold — the hysteresis band

    // World XZ = origin + uv * size; height = texel * heightScale + originY. Matches
    // the CDLOD vertex path (terrain_vertex_modifier.glsl) exactly.
    out.TerrainSize[0] = t.SizeX;
    out.TerrainSize[1] = t.SizeZ;
    out.TerrainSize[2] = t.HeightScale;
    out.TerrainSize[3] = t.WorldOriginY;
    out.SurfaceExtent = SurfaceExtentOf(t, m_DomainConfig.DomainMode);

    // The 32-bit corner, which the near-band store adds to; the exact corner rides as its residual, which the
    // (sector, local) store and the classify box of a terrain outside the near band add on.
    CBTTerrain::SetPlanarTerrainCorner(out, t.Corner.ExactX(), t.Corner.ExactZ(), t.Corner.Float32X(),
                                       t.Corner.Float32Z());
    m_PlanarHorizonBounds = (m_DomainConfig.DomainMode == CBTTerrain::kDomainPlanar)
                                ? TerrainSkyVisibilityBake::GeometryOf(out)
                                : CBTTerrain::PlanarTerrainBounds{};
    out.TerrainOrigin[2] = static_cast<float>(m_Classify.TargetDepth); // max-depth cap
    // The terrain normalmap bindless index (refreshed per frame — bindless indices
    // are per-frame). The graphics surface samples GE_BTEX(index) per-pixel for the
    // smooth normal, matching CDLOD. Index < 2^23 -> exact as float.
    out.TerrainOrigin[3] = static_cast<float>(t.NormalmapBindlessIndex);

    // C7 spherical: the planet radius + procedural relief the cube-sphere decode uses
    // (VertexEval reads these instead of the heightmap). Harmless in planar mode
    // (VertexEval only reads them when pc.domainMode == spherical). PlanetParams.w carries
    // the fBM octave count (plan §planet-shading) — VertexEval and the fragment shade with
    // the SAME multi-octave relief so geometry + normals agree.
    out.PlanetParams[0] = m_DomainConfig.PlanetRadius;
    out.PlanetParams[1] = m_DomainConfig.ReliefAmplitude;
    out.PlanetParams[2] = m_DomainConfig.ReliefFrequency;
    out.PlanetParams[3] = static_cast<float>(m_DomainConfig.ReliefOctaves);
    CBTTerrain::SetPlanetCenter(out, m_DomainConfig.PlanetCenter);

    // View-prioritised split metric (arc slice S2, Option C). Aims the fixed pool at the camera
    // when it is contended; a no-op on an unsaturated pool (the in-shader gate).
    // The near/far radii scale with camera altitude so the redistribution is planet-radius
    // invariant. Spherical altitude = distance-to-centre − radius; planar = height above the
    // terrain base. Clamped to a floor so a camera on the deck keeps a usable near disc.
    float altitude;
    if (m_DomainConfig.DomainMode == CBTTerrain::kDomainSpherical)
    {
        altitude = PlanetCameraAltitude(cam, m_DomainConfig.PlanetCenter, m_DomainConfig.PlanetRadius);
    }
    else
    {
        altitude = out.CameraPos[1] - out.TerrainSize[3]; // camera Y above the terrain base (originY)
    }
    const CBTTerrain::CBTNearBiasRadii nearBias = CBTTerrain::ComputeNearBiasRadii(altitude);
    out.NearBias[0] = 1.0f;
    out.NearBias[1] = nearBias.NearRadius;
    out.NearBias[2] = nearBias.FarRadius;
    out.NearBias[3] = CBTTerrain::kNearBiasMaxCoarsen;

    // Walking-headroom demand shaping (walking-headroom slice). Bounds the behind-eye/straddle
    // force-split at a world facet target (reclaims the near-plane over-refinement that saturates
    // the walking pose), keeps off-frustum depth while the pool has headroom (kills the yaw
    // re-refine churn) and coarsens under pressure, and rescues flat-disc grazing facets the area
    // metric starves. Spherical-domain gates in the shader.
    out.DemandTuning[0] = kNearFieldFacetTargetM;
    out.DemandTuning[1] = kOffFrustumKeepOcc;
    // Screen.z = split threshold px (the target scaled to the render height).
    out.DemandTuning[2] = kEdgeRescueTpeMul * out.Screen[2];
    out.DemandTuning[3] = kEdgeRescueOcc;

    // Screen-area priority ordering (round-8c look-back). Under pool saturation, refine the largest-
    // on-screen facets first and hold a large just-off-frustum facet (the plateau you glanced away
    // from) at depth. The in-shader occupancy ramp turns the ordering off on an unsaturated pool;
    // spherical-domain gates in the shader.
    out.PriorityParams[0] = 1.0f;
    out.PriorityParams[1] = kPriorityRampStartOcc;
    out.PriorityParams[2] = kPriorityMaxAreaFloorPx2;
    out.PriorityParams[3] = kPriorityKeepLargeNdc;

    // Water plane: the seabed below it stays coarse (Kernel_Classify). No water => zeros => the
    // term is off and the metric is byte-identical to one without it. Planar gates in the shader.
    m_WaterPlane = ResolveWaterPlane(rs, viewId, m_TerrainSeaLevel);
    if (m_WaterPlane.HasPlane())
    {
        out.WaterPlane[0] = m_WaterPlane.SurfaceY;
        out.WaterPlane[1] = m_WaterPlane.MarginM;
        out.WaterPlane[2] = m_WaterPlane.SubmergedCoarsen;
        out.WaterShore = Mathematics::Vector4(m_WaterPlane.ShoreDepthM, m_WaterPlane.RefractionReach,
                                              m_WaterPlane.SteepestRayDrop, m_WaterPlane.OpaqueDepthM);
        const Mathematics::Vector3 axis = ViewAxis(cam);
        out.SeabedCover[0] = Mathematics::Vector4(axis.x, axis.y, axis.z, 0.0f);
    }
    out.WaterPlane[3] = ContentAwareSplitPx();
    ApplyHeightChain(t, cam, pageCache.IsValid() ? pageWords : std::span<const uint32_t>{}, frameIndex, out);

    // Planet-shading surface params (plan §planet-shading): the small graphics-only buffer the
    // fragment reads for the per-pixel analytic sphere normal + slope/altitude splat. Written
    // once per frame into this frame's ring slot; the fragment offset-binds this slot in
    // BuildDrawCommand. O(1) per frame (quiescence neutral).
    m_FrameSlot = CBTTerrain::CBTFrameRingSlot(frameIndex);
    const bool spherical = m_DomainConfig.DomainMode == CBTTerrain::kDomainSpherical;
    CBTTerrain::CBTSurfaceParams surfaceParams{};
    surfaceParams.Radius = m_DomainConfig.PlanetRadius;
    surfaceParams.ReliefAmplitude = m_DomainConfig.ReliefAmplitude;
    surfaceParams.ReliefFrequency = m_DomainConfig.ReliefFrequency;
    surfaceParams.ReliefOctaves = m_DomainConfig.ReliefOctaves;
    surfaceParams.PlanetCenter = out.PlanetCenter;
    surfaceParams.DebugMode = m_DebugView;
    // The surface's material inputs are NOT here: both terrain domains resolve them from the
    // terrain material table (TerrainRenderFeature), authored once by TerrainExtractionSystem.
    // This buffer carries only what is genuinely per-view/per-frame CBT state.
    // Phase E: an atlas-backed planar terrain resolves splat + normal per-pixel through the atlas
    // (quality-sweep slice 1). Hand the surface the atlas geometry + the four bindless texture indices
    // so cbt_surface.glsl runs the SAME UV -> slot resolve VertexEval runs and taps splat/normal there.
    surfaceParams.AtlasBacked = t.AtlasBacked ? 1u : 0u;
    if (t.AtlasBacked)
    {
        surfaceParams.AtlasDim = t.AtlasDim;
        surfaceParams.AtlasSlotStride = t.AtlasSlotStride;
        surfaceParams.AtlasSlotsPerRow = t.AtlasSlotsPerRow;
        surfaceParams.AtlasTileRes = t.AtlasTileRes;
        surfaceParams.AtlasTilesPerAxisX = t.AtlasTilesPerAxisX;
        surfaceParams.AtlasTilesPerAxisZ = t.AtlasTilesPerAxisZ;
        surfaceParams.AtlasCoarseDim = t.AtlasCoarseDim;
        surfaceParams.AtlasSplatBindless = t.AtlasSplatBindlessIndex;
        surfaceParams.AtlasNormalBindless = t.AtlasNormalBindlessIndex;
        surfaceParams.AtlasSplatCoarseBindless = t.AtlasSplatCoarseBindlessIndex;
        surfaceParams.AtlasNormalCoarseBindless = t.AtlasNormalCoarseBindlessIndex;
        surfaceParams.AtlasGrassBindless = t.GrassRegionsActive ? t.AtlasGrassBindlessIndex : 0u;
        surfaceParams.AtlasGrassCoarseBindless =
            t.GrassRegionsActive ? t.AtlasGrassCoarseBindlessIndex : 0u;
        surfaceParams.AtlasColorBindless = t.AtlasColorBindlessIndex;
        surfaceParams.AtlasColorCoarseBindless = t.AtlasColorCoarseBindlessIndex;
    }
    // A planet drawn from its pages shades from them too (cbt_planet_page.glsl): word 0 of its table is the
    // face's samples a side.
    m_DrawPageCache = pageCache;
    if (spherical && pageCache.IsValid() && !pageWords.empty())
        FillPlanetPageParams(cam, m_DomainConfig.PlanetCenter, pageWords[0], surfaceParams);
    surfaceParams.SurfacePageBase = m_DrawSurfacePageBase;
    surfaceParams.SurfacePagedPlanes = m_DrawSurfacePlaneBits;
    // Uploaded for BOTH domains: the sphere fragment reads the relief and page fields, and the
    // debug-view fragment (planar or sphere) reads DebugMode — so a stale slot must never be
    // read. It is one small host-visible ring write, so this is quiescence-neutral. With DebugMode == 0 the planar surface output is unchanged.
    m_Instance.UploadSurfaceParams(frameIndex, surfaceParams);

    // One-shot signal naming the CBT debug view on toggle (ledger cleanup).
    if (m_DebugView != m_LoggedDebugView)
    {
        m_LoggedDebugView = m_DebugView;
        Logger::Log::Info("CBT.DebugView mode={}",
                          m_DebugView == 1u   ? "facets"
                          : m_DebugView == 2u ? "atlas-slots"
                                              : "off");
    }

    if (spherical && !m_SphereShadingSignalLogged)
    {
        m_SphereShadingSignalLogged = true;
        Logger::Log::Info("CBT.SphereShading normals=analytic splat=slope-altitude octaves={}",
                          m_DomainConfig.ReliefOctaves);
    }
    return true;
}

TerrainSkyVisibilityFrame CBTRenderFeature::DeclareTerrainSkyVisibilityForConsumer(
    RenderServices& rs, Rendering::RenderGraph::RGFrame& frame, Rendering::ViewId viewId, uint64_t worldId)
{
    if (!m_Active || m_DomainConfig.DomainMode != CBTTerrain::kDomainPlanar ||
        !UpdateDeclaredInGraph(&frame, frame.FrameIndex()) || !m_PlanarHorizonBounds.IsValid())
        return {};

    TerrainSkyVisibilityBakeInputs inputs{};
    inputs.WorldId = worldId;
    inputs.Source = m_TerrainShadowSource;
    inputs.Bounds = m_PlanarHorizonBounds;
    const Rendering::CameraData cam = rs.Views().ResolveCameraData(viewId);
    inputs.FallbackAnchorWS = CameraEye(cam);
    inputs.RenderOriginWS = Mathematics::WorldPosition{
        static_cast<double>(cam.renderOriginSector[0]) * Mathematics::kWorldSectorSize,
        static_cast<double>(cam.renderOriginSector[1]) * Mathematics::kWorldSectorSize,
        static_cast<double>(cam.renderOriginSector[2]) * Mathematics::kWorldSectorSize};
    inputs.DirtyUV = ChangedHeightCells(inputs.Source).Bounds();
    if (auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>())
        inputs.HeightUploadPass = terrainFeature->GetHeightmapUploadPassRG(frame.FrameIndex(), &frame);
    return m_TerrainSkyVisibilityBake.DeclareForConsumer(rs, frame, inputs);
}

} // namespace GameEngine::CBTTerrainECS
