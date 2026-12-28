#pragma once

// CBTRenderFeature — owns the single C3 CBT GPU instance (compute kernels +
// persistent buffers + material) and the per-frame drive state that CBTUpdateSystem
// pushes from the ECS world. CBTRenderNode records the update and the forward draw from this
// feature each frame; the feature draws the same tree into the ocean's planar mirrors and the
// reflection probe faces through a registered forward emit. Lazily initialized on the render thread.

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <vector>

#include "AssetCore/GUID.h"
#include "CBTTerrain/CBTActivityReadback.h"
#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrain/CBTKernelSet.h"
#include "CBTTerrain/CBTUpdateRestGate.h"
#include "CBTTerrainECS/CBTTreeSeed.h"
#include "CBTTerrainECS/CBTValidationReadback.h"
#include "CBTTerrainECS/CBTWaterPlane.h"
#include "CBTTerrainECS/TerrainShadowBake.h"
#include "CBTTerrainECS/Terrain/TerrainSkyVisibilityBake.h"
#include "Components/Terrain/Terrain.h" // kNoTerrainSeaLevel
#include "ECS/ECS.h"
#include "Engine/Rendering/DrawBindings.h"
#include "Engine/Rendering/IRenderFeature.h"
#include "Engine/Rendering/ViewRegistry.h" // ViewRegistry::DerivedCullView
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/DrawProducerRegistry.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Types/ScopedSubscription.h"

namespace GameEngine::Rendering
{
class IDevice;
struct CameraData;
using ViewId = uint32_t;
namespace RenderGraph
{
class RGFrame;
} // namespace RenderGraph
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{
class RenderServices;
struct ForwardEmitContext;
class Material;
struct DrawCommand;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::TerrainECS
{
class TerrainRenderFeature;
struct TerrainInstanceInfo;
} // namespace GameEngine::TerrainECS

namespace GameEngine::CBTTerrainECS
{

class CBTRenderFeature final : public Engine::Renderer::IRenderFeature
{
  public:
    CBTRenderFeature() = default;
    ~CBTRenderFeature() override;

    // Lazy one-time GPU bring-up: load kernels from the staged CBT shader dir and
    // request their pipelines, then, on the first call that finds them all built,
    // allocate the persistent buffers and upload the roots + draw resources. Safe to
    // call every frame; a no-op once ready. Returns false while the kernel pipelines
    // are still building (the feature declares nothing meanwhile), and false for good
    // if the compiled kernels are missing or a kernel pipeline fails.
    bool EnsureInitialized(Rendering::IDevice& device, Engine::Renderer::RenderServices& rs);
    bool IsInitialized() const { return m_Initialized; }

    // Device-lost recovery. An in-place device rebuild destroys the 20 kernel pipelines
    // and every persistent buffer/texture/sampler the instance owns, while the cached
    // handles keep reading IsValid() — the next DispatchDirect would then SetPipeline a
    // dead handle (a silently skipped bind) and dispatch with nothing bound. Forget the
    // dead state and re-arm the lazy bring-up so the next EnsureInitialized re-creates it.
    void OnDeviceRebuilt(Rendering::IDevice* device) override;

    // The rendering domain + planet tuning CBTUpdateSystem pushes from the Terrain
    // component. DomainMode is kDomainPlanar / kDomainSpherical (CBTLayout.h).
    struct DomainConfig
    {
        uint32_t DomainMode = CBTTerrain::kDomainPlanar;
        float PlanetRadius = 2000.0f;
        float ReliefAmplitude = 60.0f;
        float ReliefFrequency = 6.0f;
        uint32_t ReliefOctaves = 4u; // fBM octaves for the sphere relief (matches TerrainPlanetRelief default)
        ECS::EntityHandle PlanetEntity; // the active planet's entity: the key of its height page layer
        // The active planet's center: its entity's exact world position (WorldTransform). 0 on a planar terrain.
        Mathematics::WorldPosition PlanetCenter{};
        // Domain SHAPE only. A terrain's materials do not travel this path: both domains read the
        // terrain material table (TerrainRenderFeature), which TerrainExtractionSystem authors from
        // the same component this config is built from.

        // SetActive compares by field: the 64-bit handle and the double center leave padding between them.
        bool operator==(const DomainConfig&) const = default;
    };

    // Pushed by CBTUpdateSystem from the ECS world each frame. `classify` selects the
    // metric (screen-space in production; TargetDepth carries the max-depth cap);
    // `targetPixelError` is the authored split target (px at 1080 rows; BuildFrameParams scales it
    // to the view's render height through CBTTerrain::SplitThresholdPixels); `terrainSeaLevel` is the
    // Terrain component's authored water surface height (Components::kNoTerrainSeaLevel =
    // none; an Ocean module surface overrides it — see BuildFrameParams); `domain` picks
    // planar vs the spherical cube-sphere planet (plan §8 C7).
    void SetActive(bool active, const CBTTerrain::CBTClassifyDesc& classify, float targetPixelError,
                   float terrainSeaLevel, const DomainConfig& domain, uint32_t debugView)
    {
        // A drive change or an edited region makes this frame's update run, which the depth-derived
        // elision readers learn from WritesDynamicDepth before the update is declared.
        const bool edited = classify.HasDirtyRegion();
        if (edited || active != m_Active ||
            std::memcmp(&classify, &m_Classify, sizeof(classify)) != 0 ||
            targetPixelError != m_TargetPixelError || terrainSeaLevel != m_TerrainSeaLevel ||
            domain != m_DomainConfig)
            m_UpdateAtRest.store(false, std::memory_order_relaxed);
        m_Active = active;
        m_Classify = classify;
        m_TargetPixelError = targetPixelError;
        m_TerrainSeaLevel = terrainSeaLevel;
        m_DebugView = debugView;
        // A changed shape (radius, relief, octaves, domain or center) moves every corner without a MODIFIED flag, so
        // the next recorded update re-evaluates the whole pool (plan §planet-shading perf).
        if (domain.DomainMode != m_DomainConfig.DomainMode ||
            domain.PlanetRadius != m_DomainConfig.PlanetRadius ||
            domain.ReliefAmplitude != m_DomainConfig.ReliefAmplitude ||
            domain.ReliefFrequency != m_DomainConfig.ReliefFrequency ||
            domain.ReliefOctaves != m_DomainConfig.ReliefOctaves || domain.PlanetCenter != m_DomainConfig.PlanetCenter)
            m_ForceVertexEval.store(true, std::memory_order_relaxed);
        m_DomainConfig = domain;
    }

    // True once (clearing the flag) when a full-pool VertexEval is due — after init, a tree
    // re-seed, or a planet-param change. CBTRenderNode reads it to set GateVertexEval on the
    // update it records: 0 (force full) when pending, 1 (quiescence gate) otherwise. Consumed
    // only at record time so a change that lands on a non-recording frame is not lost.
    bool ConsumeForceVertexEval() { return m_ForceVertexEval.exchange(false, std::memory_order_relaxed); }

    // Debug discriminator (cbt_force_vertex_eval IPC): force ONE full-pool VertexEval on
    // the next recorded update, re-sampling every live bisector against the current height
    // texture. On a corrupted parked scene this heals iff the corruption is stale cached
    // corners (the streaming re-eval bug) rather than texture corruption. Un-serialized,
    // zero-cost until fired (just sets the flag ConsumeForceVertexEval already reads).
    void RequestForceVertexEval()
    {
        m_ForceVertexEval.store(true, std::memory_order_relaxed);
        m_UpdateAtRest.store(false, std::memory_order_relaxed);
    }
    // Debug (get_terrain_stats `census`): the next recorded update counts the pool census
    // (CBTTerrain::CBTPoolCensus), at rest too. At rest that update serves no split and no merge, so the
    // census counts the rest tree and leaves it as it is.
    void RequestPoolCensus()
    {
        m_PoolCensusRequested.store(true, std::memory_order_relaxed);
        m_UpdateAtRest.store(false, std::memory_order_relaxed);
    }
    // CBTRenderNode, at the point an update records: true once per RequestPoolCensus, and the census then
    // belongs to this update (GetPoolCensusRecord).
    bool ConsumePoolCensusRequest();
    // The GetUpdateRecordCount value of the newest update that counted the census; 0 = none yet.
    uint64_t GetPoolCensusRecord() const { return m_PoolCensusRecord.load(std::memory_order_relaxed); }
    bool IsActive() const { return m_Active; }
    // The terrain's depth can change unless its update is at rest (IsUpdateAtRest): a tree that
    // splits or merges, and a sculpt or streamed height edit, change depth with a static camera
    // and no other elision key moving. Read by the frame spine before this frame's update is
    // decided, so besides the last decision it reports every change that will make this frame's
    // update run: one SetActive, RequestForceVertexEval or RequestPoolCensus announced, a pending full re-evaluation,
    // a held tree restart, and a terrain retire or a new height source the node has not consumed
    // yet (read live from TerrainRenderFeature). A camera or render-extent change is not reported:
    // every depth-derived reader keys on those itself.
    bool WritesDynamicDepth() const override;

    // Folds the newest landed update reading (CBTActivityReadback) into the rest gate. Called by
    // CBTRenderNode once per frame, before it decides on the update.
    void ConsumeUpdateActivity();
    // True when this frame's CBT update can be skipped: its inputs (`params` from BuildFrameParams,
    // the classify, the bound heightmap) equal the previous update's, the updates since they last
    // changed left the tree at rest (CBTUpdateRestGate), and neither an edited region nor a full
    // vertex re-evaluation is pending. The draw then reads the buffers the last update wrote.
    bool IsUpdateAtRest(const CBTTerrain::CBTFrameParams& params);
    // CBTTerrain::CBTClassifyDesc::Settle for the update about to be recorded, from the inputs IsUpdateAtRest
    // last compared: above 0 while the camera holds still, so the tree settles to the one tree the pose asks
    // for; kSettleLasted once the rest has lasted CBTUpdateRestGate::kKeepProbeSettle.
    uint32_t RestSettle() const { return m_RestGate.Settle(); }
    // For the update about to be declared into `frame`: its readback slot (invalid = unread).
    // `forced` = the update re-evaluates every vertex (GateVertexEval 0).
    CBTTerrain::CBTActivitySlot BeginUpdateActivityReadback(const Rendering::RenderGraph::RGFrame& frame,
                                                            bool forced);

    void OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                            const Rendering::IDevice::GpuSyncToken& token) override
    {
        m_ActivityReadback.OnFrameSubmitted(frame, token);
    }
    void OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame) override
    {
        m_ActivityReadback.OnFrameStreamRetired(frame);
    }
    const CBTTerrain::CBTClassifyDesc& GetClassify() const { return m_Classify; }
    /// Height changes of source this frame. A paged source also changes where a page is assigned, released or fades.
    CBTTerrain::HeightChangeCells ChangedHeightCells(const TerrainShadowSource& source) const
    {
        CBTTerrain::HeightChangeCells changed = m_Classify.TexelCells;
        if (source.IsPaged())
            changed.Unite(m_Classify.PageCells);
        return changed;
    }
    // True when the kernels run the planar off-frustum keep step: a planar domain, the screen-space metric and
    // demand tuning on. The keep step, its floor and the rest phase mean nothing otherwise.
    bool RunsOffFrustumKeepStep() const;
    // True when the kernels run the planar pool-pressure controller (Kernel_Reset): a planar domain, the
    // screen-space metric and CBTClassifyDesc::PoolPressure on. The pressure step stays 0 otherwise. It reads the
    // requested domain, which the instance takes at its next seed. A CBTLayoutTests case locks the kernel's gate.
    bool ArmsPoolPressure() const;
    const DomainConfig& GetDomainConfig() const { return m_DomainConfig; }
    // The water plane that the last BuildFrameParams gave Kernel_Classify. Main thread.
    const CBTWaterPlane& GetWaterPlane() const { return m_WaterPlane; }
    float GetTargetPixelError() const { return m_TargetPixelError; }
    // The split threshold (render pixels) and the render height BuildFrameParams applied on its last
    // frame: the authored target scaled to that height. Both 0 before the first frame. Main thread.
    float GetAppliedSplitThresholdPx() const { return m_AppliedSplitThresholdPx; }
    uint32_t GetAppliedRenderHeightPx() const { return m_AppliedRenderHeightPx; }

    CBTTerrain::CBTInstance& GetInstance() { return m_Instance; }
    CBTValidationReadback& GetValidationReadback() { return m_ValidationReadback; }

    /// The drawn planet's height in meters above PlanetRadius in direction `direction` from its center (need not
    /// be unit): its CPU pages and layers as they are drawn (SurfaceHeightQuery's spherical arm), from a
    /// coarser page where the finest is not on the CPU. False when no page there is on the CPU. Main thread.
    bool SampleSphereSurfaceHeight(const Mathematics::Vector3& direction, float32& outHeight) const;

    // Restarts the tree from its roots when CBTTreeSeed names a reason: a domain change, a retire
    // (ConsumeTerrainRetire), a drawn-terrain switch (the last BuildFrameParams) or a lowered cap.
    // `frameCounter` is this frame's CBTInstance::AdvanceFrameCounter value. Logs one GE_CBT.Planet line per seed.
    void EnsureSeeded(uint32_t frameCounter);

    // Refines a tree EnsureSeeded restarted in this frame to the shape this frame's camera settles
    // it to, before its first draw (CBTInstance::RefineToView). Call after BuildFrameParams with its
    // params. No-op on a frame without a restart.
    void RefineRestartedTree(const CBTTerrain::CBTFrameParams& params, uint32_t frameCounter);

    // In-place re-provision safety. A SamplesPerMeter/size edit that preserves the runtime tiled
    // handle takes the DEBOUNCED re-provision path: ReleaseTerrainResources retires the old unified
    // heightmap (deferred-destroy quarantine) and recreates it at the new resolution. CBT samples
    // that heightmap through its own descriptor ring (bindings 15/18/19), which the per-slot lazy
    // SetHeightSource only refreshes one element per frame — so a retired image can be freed while a
    // ring element still references it (device-lost in VertexEval a few frames later). This polls the
    // terrain feature's retire generation and, on a bump of any terrain's, retires the submitted
    // graphics work and rebinds every ring element to its default in the SAME update the
    // re-provision commits (RefreshTerrainSources: a ring element may still hold a terrain drawn in
    // an earlier frame), then forces a full VertexEval since the new heightmap staled every cached
    // bisector corner. Only a retire of the terrain the tree grew on (the one BuildFrameParams last
    // bound) marks the tree for a restart (EnsureSeeded); another terrain's retire leaves the tree
    // as it is. Called render-side before EnsureSeeded and BuildFrameParams. No-op when nothing
    // retired.
    void ConsumeTerrainRetire(const TerrainECS::TerrainRenderFeature& terrainFeature);

    // Gathers this frame's camera (from the view) + terrain params (the first active
    // terrain from TerrainRenderFeature — the SAME heightmap/world-size CDLOD uses)
    // into `out` and binds that heightmap into this frame's height-source ring element
    // (CBTFrameRingSlot(frameIndex) — matches what VertexEval samples this frame; the
    // caller passes the unwrapped counter from CBTInstance::AdvanceFrameCounter, never the
    // device's wrapped frame slot). Returns false
    // when there is no active terrain, in which case the ring slot is reset to the
    // flat default (so no dangling descriptor) and CBT renders nothing this frame; a
    // terrain WITHOUT an uploaded heightmap yet still returns true (the flat-default
    // fallback is intended — CBT draws flat until the upload completes). Called
    // render-side (camera + TerrainRenderFeature are render-thread state).
    bool BuildFrameParams(Engine::Renderer::RenderServices& rs, Rendering::ViewId viewId,
                          uint32_t renderWidth, uint32_t renderHeight, uint32_t frameIndex,
                          CBTTerrain::CBTFrameParams& out);

    // The terrain's authored size in terrain uv (CBTFrameParams::SurfaceExtent, the classify cull's and
    // the draw clip's extent): x, z per axis, kCBTSurfaceUnclipped where the lattice does not reach past
    // it and on a spherical domain; zw = 0.
    static Mathematics::Vector4 SurfaceExtentOf(const TerrainECS::TerrainInstanceInfo& terrain, uint32_t domainMode);

    // The real terrain heightmap bound by the most recent BuildFrameParams, or an
    // invalid handle when the flat 1x1 default is in use (no terrain / heightmap not
    // uploaded yet). CBTRenderNode forwards this to CBTUpdateNode so the update pass
    // can declare its read edge on the texture VertexEval samples (plan §8 C5).
    Rendering::TextureHandle GetBoundHeightmap() const { return m_BoundHeightmap; }
    // The page cache the full-profile draw binds as gPageCache this frame, or an invalid handle (the flat default).
    Rendering::TextureHandle GetDrawPageCache() const { return m_DrawPageCache; }
    // True when the active spherical planet reads committed GPU height pages that carry edits (sculpt overlay
    // or modifiers) on top of the closed-form planet relief. Safe before or after BuildFrameParams; zero allocations.
    bool DrawnSphericalPlanetReadsEditedPages(const Engine::Renderer::RenderServices& rs) const;
    // The surface plane caches the surface reads this frame (invalid: a plane it does not read).
    const std::array<Rendering::TextureHandle, 4>& GetDrawSurfacePlanes() const { return m_DrawSurfacePlanes; }
    // The terrain's shadow source set by the most recent BuildFrameParams (no height texture when
    // none is bound or the terrain is atlas-backed), and the bake that turns it into the map.
    const TerrainShadowSource& GetTerrainShadowSource() const { return m_TerrainShadowSource; }
    TerrainShadowBake& GetTerrainShadowBake() { return m_TerrainShadowBake; }
    // The level scale of the most recent BuildFrameParams' draw (CBTDrawLevelParams::Eye.w): a fragment d
    // meters from the eye draws at level log2(d x scale); 0 when the draw has no level rule.
    float GetDrawLevelScale() const { return m_DrawLevel.Eye[3]; }
    /// Consumer pull entry point for the active planar terrain's horizon clipmap; returns an invalid frame
    /// when CBT is inactive, non-planar, or not declared in `frame`.
    TerrainSkyVisibilityFrame DeclareTerrainSkyVisibilityForConsumer(Engine::Renderer::RenderServices& rs,
                                                                     Rendering::RenderGraph::RGFrame& frame,
                                                                     Rendering::ViewId viewId, uint64_t worldId);

    // Draw/producer inseparability (the fix for the entity-deletion device-lost):
    // the CBT forward draw consumes the CBT.Update compute pass's output, so it may
    // ONLY be emitted into the SAME render graph where that update ran this frame.
    // Keyed on the (graph, RGFrame::FrameIndex()) pair — monotonic + stale-safe, so
    // a second graph in the same engine frame (an extra extraction/preview execute
    // that a deletion can spin up) does NOT re-run the global sim and, crucially,
    // must NOT emit an orphaned draw reading buffers no pass produced in its graph.
    //
    // ClaimUpdate: true iff THIS graph is the first to claim the once-per-frame
    // update (then the caller declares it here, or, at rest, declares nothing and
    // draws the buffers the last update wrote); false iff another graph already
    // claimed it this frame (then the caller must refuse the draw).
    bool ClaimUpdate(const void* graph, uint64_t rgFrameIndex);
    bool UpdateDeclaredInGraph(const void* graph, uint64_t rgFrameIndex) const
    {
        return m_UpdateGraph == graph && m_UpdateRgFrame == rgFrameIndex;
    }

    // Monotonic count of update passes actually declared into a graph (bumped by
    // CBTRenderNode on each ClaimUpdate that records the CBT.Update pass). The
    // render-side confirmation signal the extraction-side dirty-region cursor reads:
    // CBTUpdateSystem only commits its log cursor once this count advances past the
    // value it saw when it pushed a dirty rect, so an edit pushed on a frame whose
    // update never recorded (no scene view, instance not ready) is re-armed next
    // frame instead of silently dropped (plan §8 C5). Cross-thread (render writes,
    // extraction reads); relaxed atomics — only inequality across frames matters, and
    // a stale read self-corrects by re-arming one more frame.
    void NotifyUpdateRecorded() { m_UpdateRecordCount.fetch_add(1u, std::memory_order_relaxed); }
    uint64_t GetUpdateRecordCount() const { return m_UpdateRecordCount.load(std::memory_order_relaxed); }
    /// The page samples of the newest read update that no resident page answered. A drawn planet's
    /// pinned levels are resident, so a value above 0 is a pinning defect.
    uint32_t GetUnresolvedPageSamples() const { return m_UnresolvedPageSamples.load(std::memory_order_relaxed); }
    /// The read updates with an unresolved page sample since the feature started.
    uint64_t GetUnresolvedPageUpdates() const { return m_UnresolvedPageUpdates.load(std::memory_order_relaxed); }

    /// At the claim of the update: cull view 0 is `viewId`, then view-major its derived views and each other drawing
    /// view of `graphViews` with its derived views, up to kCBTMaxCullViews, each with its ocean seabed cover. A listed
    /// view draws its own stream, an unlisted one every leaf; a changed table in `params` makes the update run.
    void BuildCullViewTable(Engine::Renderer::RenderServices& rs, Rendering::ViewId viewId,
                            std::span<const Rendering::ViewId> graphViews, CBTTerrain::CBTFrameParams& params);
    /// The views of this frame's cull-view table, cull view 0 (the view that claimed the update) first.
    /// Empty before the first claim.
    std::span<const Rendering::ViewId> GetCullViews() const { return m_CullViews; }

    // Builds the indexed-indirect CBT DrawCommand for `viewId`. Returns false without
    // logging while the material's base compile is in flight (the terrain draws once
    // its pipeline publishes), and false loudly (log + no draw) if the material's
    // graphics variant failed to compile (DescriptorSetLayouts empty), the POC's
    // silent-null-variant trap (plan §9). The draw reads the record and the stream of the view's
    // cull view, or the ALL record and stream for a view the table does not list.
    // The DrawBindings span points into feature-owned storage stable for the frame. `material` is m_Material or
    // m_ProbeFaceMaterial.
    bool BuildDrawCommand(Engine::Renderer::RenderServices& rs, Rendering::ViewId viewId,
                          Rendering::MaterialKeyword passKeywords, Engine::Renderer::Material& material,
                          Engine::Renderer::DrawCommand& outCmd);

    // Builds the camera-prepass head of `colorDraw`: the same draw with the material's depth-only variant (the
    // vertex modifier, no fragment stage). Returns false until the device has built that variant's pipeline for
    // the view's prepass (never, if the build failed); the color draw then writes its own depth.
    bool BuildPrepassHead(Engine::Renderer::RenderServices& rs, Rendering::ViewId viewId,
                          const Engine::Renderer::DrawCommand& colorDraw,
                          Engine::Renderer::DrawCommand& outHead) const;

    // Emits this frame's terrain draw and its reads of the update into the world pass of `viewId`; call only in the
    // graph that claimed the update. `withPrepassHead`: the head goes into the camera prepass, else the draw writes
    // its own depth. `probeFace`: a reflection probe face, which no cull-view table lists (it logs no note) and which
    // draws with the probe face material.
    void EmitForwardDraw(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                         Rendering::ViewId viewId, Rendering::MaterialKeyword passKeywords, bool withPrepassHead,
                         bool probeFace);
    // Emits the far terrain draw of a reflection probe face: `faceDraw` again with no far plane (FarDraw), behind the
    // face's other draws, less the ground under the water's surface. Not under the compat profile (its vertex stage
    // reads no draw-level block), nor where there is water on a device without clip distances.
    void EmitProbeFaceFarDraw(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                              Rendering::ViewId viewId, const Engine::Renderer::DrawCommand& faceDraw);

    // Composes the mesh-free contributor color keywords for a CBT draw from world-pass keywords
    // and optional per-frame reflections and height-fog overrides. Shared by live declare and prewarm.
    static Rendering::MaterialKeyword ComposeColorKeywords(
        Rendering::MaterialKeyword worldPassKeywords,
        Rendering::MaterialKeyword reflectionsKeyword,
        std::optional<Rendering::MaterialKeyword> heightFogOverride);

    // Registers the CBT terrain material (async base compile) and, once its base pipeline has published,
    // warms the contributor color variant and concrete graphics pipeline for the paused view's world-pass
    // keywords and target formats. Main thread.
    void RequestColorPipelines(Engine::Renderer::RenderServices& rs,
                               std::optional<Rendering::MaterialKeyword> worldPassKeywords,
                               const std::optional<Rendering::PipelineFormatKey>& worldColorFormats);
    // Requests the camera-prepass head of the view's terrain draw (BuildPrepassHead) and its device pipeline for the
    // view's prepass formats. A paused view asks for it, so its first live frame draws the head, and the world pass
    // reads the prepass depth as the paused warm keyed it. Main thread.
    void RequestPrepassHead(Engine::Renderer::RenderServices& rs, Rendering::ViewId viewId);

    // Whether the loaded kernels carry the narrow (u32) heap, which caps the decode depth
    // at the heap's own range (TerrainProvisioning). False until the kernels are loaded.
    bool UsesNarrowHeap() const { return m_KernelSet.IsNarrowHeap(); }

  private:
    friend struct TerrainSkyVisibilityBakeTestAccess;

    // Loads the kernel programs and requests their pipelines (EnsureInitialized's
    // first step). False when the programs are missing.
    bool RequestKernels(Rendering::IDevice& device);
    bool EnsureMaterial(Engine::Renderer::RenderServices& rs);
    // The registered forward emit: the terrain into an ocean planar mirror and into a reflection probe face, in the
    // graph that claimed this frame's update. A mirror draws its cull view's stream; a probe face draws every leaf,
    // then every leaf again with no far plane (EmitProbeFaceFarDraw).
    void EmitFollowerDraw(Engine::Renderer::ForwardEmitContext& ctx);
    // The candidates of this frame's cull-view table, in table order (BuildCullViewTable), into
    // m_CullViewCandidates.
    void CollectCullViewCandidates(Engine::Renderer::RenderServices& rs, Rendering::ViewId claimingView,
                                   std::span<const Rendering::ViewId> graphViews);
    // The cull view of `viewId` in this frame's table, or kCBTMaxCullViews when the table does not list it.
    uint32_t FindCullView(Rendering::ViewId viewId) const;
    // Logs, once per view, that `viewId` draws every leaf because a full table does not list it.
    void NoteUnlistedCullView(const Engine::Renderer::RenderServices& rs, Rendering::ViewId viewId);
    // True when TerrainRenderFeature has retired a texture set since ConsumeTerrainRetire last ran,
    // or the height source BuildFrameParams would bind differs from the one it last bound.
    bool TerrainSourceChanged() const;
    // The height texture the update samples for a terrain: its atlas when atlas-backed, else its
    // unified heightmap (invalid until uploaded).
    static Rendering::TextureHandle BoundHeightSource(bool atlasBacked, Rendering::TextureHandle atlas,
                                                      Rendering::TextureHandle heightmap);
    // Writes the draw's level rule (TerrainECS PageLevelRule) into this frame's draw-level slot for a paged draw (the
    // lattice in `heightPageWords`, empty when not paged) or a chained draw: a unified draw whose lattice has a
    // height-range pyramid and a height chain, which this also turns on (`out.HeightChain`). Other draws get none.
    void ApplyHeightChain(const TerrainECS::TerrainInstanceInfo& terrain, const Rendering::CameraData& camera,
                          std::span<const uint32_t> heightPageWords, uint32_t frameIndex,
                          CBTTerrain::CBTFrameParams& out);
    // The height page cache the update samples for terrain `terrainIndex` when its height is paged
    // (TerrainPageFeature latched its page table and created the cache) and these kernels
    // read pages (the wide arm); invalid otherwise. Its page-table words go to `words`.
    Rendering::TextureHandle PagedHeightSource(const Engine::Renderer::RenderServices& rs, uint32_t terrainIndex,
                                               std::span<const uint32_t>& words, uint64_t& version) const;
    Rendering::TextureHandle PagedHeightSource(uint32_t terrainIndex, std::span<const uint32_t>& words,
                                               uint64_t& version) const;
    // The CBTTerrain::kCBTSurfacePlane* bits of terrain `terrainIndex`'s paged surface, its committed
    // surface words in `words`, and each plane's cache texture in m_DrawSurfacePlanes; 0 when its surface
    // is not paged or has no splat or no normal plane.
    uint32_t PagedSurfacePlanes(uint32_t terrainIndex, std::span<const uint32_t>& words, uint64_t& version);
    // Logs "Terrain pages: the CBT draws terrain <index> (generation <g>) from its pages|texture
    // from frame <frameIndex>" when the terrain differs from the last one logged or `sourceChanged`
    // (CBTTreeSeed::NoteHeightSource).
    void LogCommittedHeightSource(uint32_t terrainIndex, uint32_t generation, bool paged, bool sourceChanged,
                                  uint32_t frameIndex);

    CBTTerrain::CBTKernelSet m_KernelSet;
    CBTTerrain::CBTInstance m_Instance;
    // The update skip at rest (IsUpdateAtRest): the gate, the readback that feeds it, the input
    // bytes compared each frame (a member so the comparison allocates nothing), and the last answer.
    CBTTerrain::CBTUpdateRestGate m_RestGate;
    CBTTerrain::CBTActivityReadback m_ActivityReadback;
    // The unresolved page counter of the read updates (render thread writes, the stats reply reads).
    std::atomic<uint32_t> m_UnresolvedPageSamples{0};
    std::atomic<uint64_t> m_UnresolvedPageUpdates{0};
    std::vector<uint8_t> m_UpdateInputs;
    std::atomic<bool> m_UpdateAtRest{false};
    // GE_CBT_VALIDATE's counter readback; destroyed with the feature, before the device.
    CBTValidationReadback m_ValidationReadback;
    Engine::Renderer::Material* m_Material = nullptr;
    // The same document with no lighting keyword of its own, for reflection probe faces (CBTTerrainMaterial.h).
    Engine::Renderer::Material* m_ProbeFaceMaterial = nullptr;
    // Set-2 SSBO bindings by reflected name, one set per draw arm: cull views 0 to kCBTMaxCullViews - 1, then
    // ALL. A draw command holds a span into its arm; the arm keeps its size and values within a frame, so the
    // span stays valid until the world pass records.
    std::array<std::vector<Engine::Renderer::DrawBindings::BufferEntry>, CBTTerrain::kCBTMaxCullViews + 1u> m_DrawBuffers;
    // This frame's draw-level block as uploaded (ApplyHeightChain), and the probe faces' far terrain draw: the ALL
    // arm's bindings with its own draw-level block, filled once in frame m_ProbeFarDrawFrame for every face.
    CBTTerrain::CBTDrawLevelParams m_DrawLevel{};
    std::vector<Engine::Renderer::DrawBindings::BufferEntry> m_ProbeFarDrawBuffers;
    uint64_t m_ProbeFarDrawFrame = ~0ull;
    // This frame's cull-view table (BuildCullViewTable), its candidates, and the views logged as unlisted.
    std::vector<Rendering::ViewId> m_CullViews;
    std::vector<Engine::Renderer::ViewRegistry::DerivedCullView> m_CullViewCandidates;
    std::vector<Rendering::ViewId> m_LoggedUnlistedCullViews;
    // The named set-2 textures cbt_surface declares: the compat terrain maps (WebGPU has no binding array
    // to index), or the full profile's normal chain and page cache.
    std::vector<Engine::Renderer::DrawBindings::TextureEntry> m_DrawTextures;
    Rendering::TextureHandle m_DrawPageCache; // the page cache the update samples this frame, if any
    // The paged surface the fragment reads this frame: the first word of its table in the page-table slot,
    // its plane bits (0: the surface textures) and each plane's cache texture, in kSurfacePlanes order.
    uint32_t m_DrawSurfacePageBase = 0u;
    uint32_t m_DrawSurfacePlaneBits = 0u;
    std::array<Rendering::TextureHandle, 4> m_DrawSurfacePlanes{};
    CBTTerrain::CBTClassifyDesc m_Classify{};
    float m_TargetPixelError = Components::kDefaultTerrainTargetPixelError;
    // BuildFrameParams writes these and the stats reply reads them, both on the main thread.
    float m_AppliedSplitThresholdPx = 0.0f;
    uint32_t m_AppliedRenderHeightPx = 0u;
    // The Terrain component's authored water surface height (Components::kNoTerrainSeaLevel =
    // none). BuildFrameParams resolves it against the Ocean module's surface.
    float m_TerrainSeaLevel = Components::kNoTerrainSeaLevel;
    // BuildFrameParams writes it and the stats reply reads it, both on the main thread.
    CBTWaterPlane m_WaterPlane{};
    uint32_t m_DebugView = 0u;            // TerrainDebugView (from Terrain) -> surface DebugMode
    uint32_t m_LoggedDebugView = 0u;      // last-logged value for the one-shot toggle signal
    DomainConfig m_DomainConfig{};       // desired domain + planet tuning (from Terrain)
    CBTTreeSeed m_TreeSeed; // what the instance's tree was seeded for (domain, cap, retire)
    bool m_RestartedTreeUnrefined = false; // EnsureSeeded restarted the tree; RefineRestartedTree is due
    // Last terrain-texture retire generation consumed (see ConsumeTerrainRetire). Synced to the
    // terrain feature's live value on first sight so a re-provision that happened before CBT went
    // active does not trigger a spurious full-ring rebind; thereafter a bump drives one refresh.
    uint64_t m_LastTerrainRetireGeneration = 0;
    bool m_TerrainRetireGenerationSynced = false;
    // This frame's ring element (CBTFrameRingSlot of the unwrapped frame counter), stashed
    // by BuildFrameParams so BuildDrawCommand can offset-bind the per-slot graphics buffers
    // (surface params).
    uint32_t m_FrameSlot = 0u;
    // Phase E: last-uploaded indirection-table version per ring slot. The atlas rows are
    // re-uploaded to a ring slot only when the residency table changed since that slot was last
    // written (quiescence — a parked camera uploads nothing). Value-initialized (all 0) rather than
    // a hardcoded four ~0ull, which would silently under-seed the array if the ring depth changed;
    // the first upload is forced by the m_AtlasBoundTexture change below (invalid -> the real atlas).
    uint64_t m_AtlasUploadedTableVersion[CBTTerrain::kCBTFrameParamsRing] = {};
    // The atlas height texture whose rows were last uploaded into each ring slot. A bound-terrain
    // change brings a different texture whose TableVersion may numerically equal the previous
    // terrain's; the version gate alone would then skip the row upload and the new terrain would
    // resolve through the old terrain's rows. A texture change resets the slot's uploaded version.
    Rendering::TextureHandle m_AtlasBoundTexture[CBTTerrain::kCBTFrameParamsRing] = {};
    // Where each frame's page tables sit in TerrainPageFeature's ring (bytes), for the fragment's binding.
    uint64_t m_PageRingOffset[CBTTerrain::kCBTFrameParamsRing] = {};
    uint64_t m_PageRingBytes[CBTTerrain::kCBTFrameParamsRing] = {};
    // The terrain BuildFrameParams last bound (its render handle index), for TerrainSourceChanged
    // and for ConsumeTerrainRetire's restart decision; m_HasBoundTerrain is false while no terrain
    // is bound (index 0 is a valid handle index).
    uint32_t m_BoundTerrainIndex = 0u;
    bool m_HasBoundTerrain = false;
    // The terrain whose height source the frame parameters last logged; m_TreeSeed records whether that
    // source is the pages. The log shows the source that draws, not the page predicate's intent.
    uint32_t m_CommittedSourceTerrain = ~0u;
    uint32_t m_CommittedSourceGeneration = ~0u;
    // Set on init / tree re-seed / planet-param change; consumed once at update-record time
    // to force a full-pool VertexEval (the quiescence gate skips unchanged bisectors).
    std::atomic<bool> m_ForceVertexEval{true};
    std::atomic<bool> m_PoolCensusRequested{false};
    std::atomic<uint64_t> m_PoolCensusRecord{0};
    bool m_SphereShadingSignalLogged = false; // one-shot GE_CBT.SphereShading signal
    // The real terrain heightmap bound this frame (invalid = flat default). Set by
    // BuildFrameParams, read by CBTRenderNode for the CBT.Update read edge.
    Rendering::TextureHandle m_BoundHeightmap{};
    TerrainShadowSource m_TerrainShadowSource{};
    CBTTerrain::PlanarTerrainBounds m_PlanarHorizonBounds{};
    TerrainShadowBake m_TerrainShadowBake;
    TerrainSkyVisibilityBake m_TerrainSkyVisibilityBake;
    Rendering::IDevice* m_Device = nullptr;
    // The owning RenderServices (set by EnsureInitialized), for TerrainSourceChanged.
    Engine::Renderer::RenderServices* m_Services = nullptr;
    // (graph, RGFrame index) the CBT.Update was declared into this frame — the
    // draw/producer inseparability key (see ClaimUpdate).
    const void* m_UpdateGraph = nullptr;
    uint64_t m_UpdateRgFrame = ~0ull;
    // Render->extraction confirmation counter (see NotifyUpdateRecorded).
    std::atomic<uint64_t> m_UpdateRecordCount{0};
    Rendering::DrawProducerId m_DrawProducer = Rendering::DrawProducerRegistry::Register("Terrain");
    // EmitFollowerDraw's registration with RenderServices, made at the first bring-up.
    ScopedSubscription m_FollowerEmit;
    bool m_Initialized = false;
    bool m_InitAttempted = false; // one bring-up attempt; failures don't retry-spam
    bool m_Active = false;
    bool m_MaterialAttempted = false;
};

} // namespace GameEngine::CBTTerrainECS
