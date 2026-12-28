// Pipeline-variant compilation cache, owned by RenderServices and reached via
// RenderServices::PipelineVariants(). Owns the instanced color and depth-only
// pipeline variant caches (keyed on material x vertex flags x pass keywords x
// samples x topology x cull mode), the shared depth-only pipeline (Shape B:
// one pipeline per vertex-flags/bias combo regardless of material), and the
// cross-thread material-eviction queue the render thread drains each frame.

#pragma once

#include "Events/Event.h"
#include "AssetCore/GUID.h"
#include "Engine/Rendering/MaterialCompileSpec.h"
#include "Engine/Rendering/ParallaxReliefDepth.h"
#include "Engine/Rendering/ServedGenerationTable.h"
#include "Engine/Rendering/ShaderCompilationCache.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/Types.h"

#include <array>
#include <functional>
#include <atomic>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace GameEngine::Rendering::RenderGraph
{
class RGContext;
}

namespace GameEngine
{
class SceneLoadTracker;
}

namespace GameEngine::Engine::Renderer
{
namespace CullModeFlagBits = ::GameEngine::Rendering::CullModeFlagBits;
using ::GameEngine::Rendering::CullModeFlags;
using ::GameEngine::Rendering::DescriptorSetLayoutId;
using ::GameEngine::Rendering::FrontFace;
using ::GameEngine::Rendering::GraphicsPipelineId;
using ::GameEngine::Rendering::MaterialKeyword;
using ::GameEngine::Rendering::PipelineHandle;
using ::GameEngine::Rendering::PrimitiveTopology;
using ::GameEngine::Rendering::ShaderMeta;
using ::GameEngine::Rendering::VertexAttributeFlags;
namespace RenderGraph = ::GameEngine::Rendering::RenderGraph;

class Material;
class MaterialSystem;
enum class DepthPassType : uint8_t;

// The forms of the shared depth-only vertex stage, one precompiled program each.
enum class SharedDepthForm : uint8_t
{
    Static,   // shadow_depth_shared.vert.spv
    Skinned,  // shadow_depth_shared_skinned.vert.spv: four influences
    Skinned8, // shadow_depth_shared_skinned8.vert.spv: both influence sets
    Count
};

// The form that blends a depth layout as its colour pass does. Eight influences need both the second joint and
// the second weight set, as the colour pass's SKINNED_8 define does (ShaderVariantKey.h); a layout with only one
// of them blends its first four, in both passes.
inline constexpr SharedDepthForm SharedDepthFormOf(VertexAttributeFlags vertexFlags)
{
    if (!::GameEngine::Rendering::HasFlag(vertexFlags, VertexAttributeFlags::Skinned))
        return SharedDepthForm::Static;
    return ::GameEngine::Rendering::HasFlag(vertexFlags, VertexAttributeFlags::Skinned8) ? SharedDepthForm::Skinned8
                                                                                          : SharedDepthForm::Skinned;
}

class PipelineVariantCache
{
  public:
    // The cache reaches the material facade for the shader-compilation cache,
    // the material build context, EnsureMaterialBuildContextReady, the device,
    // and the two debug rasterizer overrides (A1.3 §0a-A1).
    explicit PipelineVariantCache(MaterialSystem& materials);

    // Fired after the serial publish drain (ApplyPendingVariantPublishes)
    // lands a compiled pass variant in the cache, with the owning material's
    // GUID — so when a subscriber reacts, the variant is already servable.
    // Consumers that render a material once and cache the pixels (thumbnails)
    // use this to re-render when a variant that was missing at draw time
    // lands: the publish-gate skips such draws, which self-heals for per-frame
    // scene meshes but leaves a render-once consumer holding a blank.
    // Subscribe() rather than a single setter: a second consumer would
    // otherwise silently replace the first, and the returned handle detaches on
    // destruction so a subscriber outliving the cache cannot dangle.
    Event<const GUID&> VariantPublished;

    // Instanced pipeline variant cache entry: the interned pipeline id plus the
    // reflection/descriptor metadata MaterialBinder needs per draw.
    struct InstancedVariantKey
    {
        const Material* material;
        VertexAttributeFlags VertexFlags;
        uint32_t SampleCount;
        MaterialKeyword PassKeywords;
        PrimitiveTopology Topology = PrimitiveTopology::TriangleList;
        CullModeFlags CullMode = CullModeFlagBits::Back;
        // Front face is a PSO-key dimension (rasterizer state is baked, not
        // dynamic, on all backends). Mirrored (negative-determinant) instances
        // draw with the flipped winding, so the two windings of one material
        // must NOT alias to one pipeline. Defaults to the view's base winding.
        FrontFace Winding = FrontFace::CounterClockwise;
        // Depth-only raster state baked into the interned pipeline. Both are key
        // dimensions because the same material is drawn into passes that disagree
        // about them: the camera prepass (no bias, no clamp), the directional
        // cascades (both), and the punctual shadow maps (bias only). Without them
        // the first compile wins and later passes silently inherit its raster
        // state. Always false on the colour path.
        bool DepthBiasEnable = false;
        bool DepthClampEnable = false;
        // The colour path's depth test (ColorDepthTest). Material on the depth path.
        ColorDepthTest DepthTest = ColorDepthTest::Material;

        bool operator==(const InstancedVariantKey&) const noexcept = default;
        std::strong_ordering operator<=>(const InstancedVariantKey& other) const noexcept;
    };
    // SampleCount shares the 8-byte slot after VertexFlags so the 64-bit
    // PassKeywords adds no padding hole. The size holds wherever pointers are
    // 8 bytes; the wasm32 build differs.
    static_assert(sizeof(void*) != 8 || sizeof(InstancedVariantKey) == 40,
                  "InstancedVariantKey changed size: order its fields so none leaves a padding hole, then update this size");
    struct InstancedVariantKeyHash
    {
        size_t operator()(const InstancedVariantKey& key) const noexcept;
    };
    // One published variant, served as an indivisible unit: the pipeline the
    // draw binds and the metadata the binder walks for it always describe the
    // same layout. Serving one unit's pipeline with another's meta would break
    // the binder invariant on VariantMeta below whenever an edit changes
    // reflected bindings.
    struct VariantServeUnit
    {
        // Interned id of the compiled variant pipeline. The record path
        // resolves the concrete PipelineHandle per draw with the device's
        // non-building TryGetWarmGraphicsPipeline probe (ResolveWarmPipeline);
        // a (id, formatKey) pair that is cold for the active pass is handed to
        // a prewarm worker instead of being built on the record thread.
        GraphicsPipelineId PipelineId{};
        // Cached descriptor-set-layout ids for this unit's pipeline —
        // MaterialBinder's sticky-bind invalidation reads these on SetPipeline
        // without a mutex-guarded device lookup.
        std::vector<DescriptorSetLayoutId> SetLayouts;
        // Reflected meta of the compiled VARIANT (base meta + per-pass keywords
        // like Instanced/ForwardPlus/Shadows, which add set-0 bindings).
        // MaterialBinder must walk this — not the base material's meta — so the
        // descriptor set it builds matches the pipeline layout it binds.
        std::shared_ptr<ShaderMeta> VariantMeta;
        // Material::GetVersion() this unit was compiled against — the shader
        // generation a draw that binds this unit actually renders. Travels
        // with the unit so a Previous unit served through a recompile window
        // still names its own generation, not the replacement's.
        uint32_t MaterialVersion = 0;
    };
    struct InstancedVariantEntry
    {
        // The freshness check compares Current.MaterialVersion against the
        // material's live version; an entry whose Current is behind it serves
        // stale (see the stale-serve path) while the replacement compiles.
        VariantServeUnit Current;
        // The unit this entry served before the latest republish (hot reload).
        // Its concrete pipelines are already built for the passes that drew it,
        // so a record worker keeps drawing the previous shader — pipeline, meta
        // and set layouts as one coherent snapshot — for the frames it takes a
        // worker to build the new pipeline's backend state; a hot-reloaded
        // object stays on screen instead of leaving a hole. Empty until the
        // entry has been republished at least once.
        VariantServeUnit Previous;
    };

    // Which fragment the depth-pass pipeline composes. Mutually exclusive:
    // None = pure depth (no fragment, keeps early-Z); CoverageDiscard = composed
    // fragment whose only job is to discard — cutout alpha, the LOD-crossfade
    // dither, or both, with no colour attachment; GlassTintColor = composed
    // fragment writing the glass tint to a multiplicatively-blended colour
    // target with depth-write off.
    // Which fragment shape a depth-family pipeline takes. None keeps early-Z
    // and no fragment stage at all; the other three compose one.
    // GlassTintColor and MotionColor each attach exactly one colour target and
    // leave depth write off — the tint blends into the cascade's transmittance
    // array, the motion payload is an unblended value written under the
    // camera's own read-only depth.
    enum class DepthFragmentMode : uint8_t { None, CoverageDiscard, GlassTintColor, MotionColor };

    // Compile (or fetch) a color-pass variant for material x vertex flags x
    // pass keywords against the active pass formats. The returned unit is the
    // one the handle was resolved from (current, or previous during a rebuild
    // window), so its meta/set layouts always match the bound pipeline.
    // While the key's own pipeline cannot draw, serves a variant from before the
    // view's shading terms switched (ServeAcrossSwitchedShadingTerms).
    // {invalid, nullptr} on failure.
    std::pair<PipelineHandle, const VariantServeUnit*> GetOrCompileColorVariant(
        const Material& material,
        VertexAttributeFlags vertexFlags,
        PrimitiveTopology topology,
        MaterialKeyword passKeywords,
        FrontFace frontFace,
        ColorDepthTest depthTest,
        const RenderGraph::RGContext& ctx);

    // Depth-pass mirror of GetOrCompileColorVariant: compiles with passKeywords
    // only (fragment-stage keywords are irrelevant depth-only). passKeywords carry
    // Instanced, since the entity recorder draws every head through the instanced fetch.
    std::pair<PipelineHandle, const VariantServeUnit*> GetOrCompileDepthInstancedVariant(
        const Material& material,
        VertexAttributeFlags vertexFlags,
        PrimitiveTopology topology,
        MaterialKeyword passKeywords,
        uint32_t samples,
        bool depthBiasEnable,
        bool depthClampEnable,
        FrontFace frontFace,
        const RenderGraph::RGContext& ctx);

    // The published camera-prepass variant a draw producer pins on a head it
    // emits while the frame is declared (DrawCommand::InternedPipeline and
    // PipelineMeta): the prepass raster state (no bias, no clamp, the pass's
    // own sample count) and `passKeywords` as ChooseDepthHeadPipeline picked
    // them. Requests the compile on a miss and returns nullptr until the
    // variant compiled from the material's current version publishes, so the
    // producer knows at emit whether the prepass will draw its head; a stale
    // shader could place the head's vertices away from the colour draw's.
    // Declaration thread only, outside the record window (the nodes it reads
    // are written by the serial frame-begin publish).
    const VariantServeUnit* FindOrRequestPrepassVariant(const Material& material,
                                                        VertexAttributeFlags vertexFlags,
                                                        PrimitiveTopology topology,
                                                        MaterialKeyword passKeywords,
                                                        FrontFace frontFace);

    // The published surface capture variant (MaterialKeyword::SurfaceCapture) the far
    // representation's bake draws `material` with: single-sample, the material's own depth test.
    // Requests the compile on a miss and returns nullptr until the variant compiled from the
    // material's current version publishes, so a bake never records from a stale or a cold shader.
    // Declaration thread only, outside the record window, as FindOrRequestPrepassVariant.
    const VariantServeUnit* FindOrRequestCaptureVariant(const Material& material,
                                                        VertexAttributeFlags vertexFlags,
                                                        PrimitiveTopology topology,
                                                        FrontFace frontFace);

    // The content key of the surface capture program the bake draws `material` with
    // (FindOrRequestCaptureVariant's variant), computed as a compile computes its cache folder name
    // (ShaderCompileService::ComputeProgramKey) with the process-wide profile defines left out, so the
    // editor and the build compute one key for it. Composes the program; compiles nothing. Main thread.
    bool ComputeCaptureProgramKey(const Material& material, VertexAttributeFlags vertexFlags, std::string& outKey,
                                  std::vector<std::string>& errors) const;

    // Whether the device has built pipeline `id` for the pass formats `fk`.
    // When it has not, requests the build on a prewarm worker, once: a build
    // that failed is not requested again, so a pipeline the device cannot
    // build stays cold. A draw producer that pins `id` on a command it emits
    // at declare time (a forward producer's prepass head) emits that command
    // only once this holds, so a pass never relies on a draw it cannot record.
    // Declaration thread.
    bool EnsureConcreteWarm(const Material& material, GraphicsPipelineId id,
                            const Rendering::PipelineFormatKey& fk);

    // Scene warm (SceneDrawWarm): the colour variant a world-pass draw of `material` with these
    // inputs asks for (GetOrCompileColorVariant's key, the sample count taken from `fk`) is
    // compiled on the compile workers if it is not cached, and once it is published the device
    // builds its pipeline for `fk` on a worker, with its twins (WarmTwinsOfColorKey). Nothing builds
    // on the calling thread and no draw waits on it. Serial frame-begin thread.
    void WarmColorVariant(const Material& material,
                          VertexAttributeFlags vertexFlags,
                          PrimitiveTopology topology,
                          MaterialKeyword passKeywords,
                          FrontFace frontFace,
                          ColorDepthTest depthTest,
                          const Rendering::PipelineFormatKey& fk);

    // Scene warm (SceneDrawWarm): the shared pure-depth pipeline that `passType`, the camera prepass or a sun
    // cascade, binds for a mesh with `depthVertexFlags` (GetSharedDepthPipelineId) builds for `formatKey` on a
    // worker. Serial frame-begin thread.
    void WarmSharedDepth(DepthPassType passType, VertexAttributeFlags depthVertexFlags, PrimitiveTopology topology,
                         bool doubleSided, FrontFace frontFace, const Rendering::PipelineFormatKey& formatKey);

    // Scene warm (SceneDrawWarm): the camera-prepass variant of `material` (FindOrRequestPrepassVariant's
    // key) compiles on the compile workers if uncached, then builds its concrete pipeline for `formatKey`
    // on a worker. Serial frame-begin thread.
    void WarmPrepassVariant(const Material& material,
                            VertexAttributeFlags vertexFlags,
                            PrimitiveTopology topology,
                            MaterialKeyword passKeywords,
                            FrontFace frontFace,
                            const Rendering::PipelineFormatKey& formatKey);

    /// A pass keyword that a view's colour passes take or drop from one frame to the next. A colour key that holds
    /// every keyword of Required and none of Excluded has a twin: the same key with Toggled flipped.
    struct TwinRule
    {
        MaterialKeyword Toggled = MaterialKeyword::None;
        MaterialKeyword Required = MaterialKeyword::None;
        MaterialKeyword Excluded = MaterialKeyword::None;
        bool operator==(const TwinRule&) const = default;
    };
    /// While a rule is set, the serial frame begin warms the twin of each colour variant for the pass formats the
    /// variant was built for, so a view that switches finds the other variant built. Main thread; no record path
    /// reads the rule. Toggled None turns twins off.
    void SetTwinRule(const TwinRule& rule) { m_TwinRule = rule; }

    // Build + intern a depth-only graphics pipeline for the given shader
    // variant and vertex flags. `variant` is shared by ptr so the pipeline desc
    // can alias the SPIR-V storage owned by the shader cache without a copy.
    // `declaredMeta`, when set, is the meta the pipeline's set layouts are built
    // from instead of the variant's own (CompatVertexStageDepthMeta); it must be
    // the meta the binder walks for this pipeline. `debugName` names the pipeline
    // in captures and logs only.
    GraphicsPipelineId InternDepthPipelineId(
        const std::shared_ptr<const SharedShaderVariant>& variant,
        VertexAttributeFlags vertexFlags,
        PrimitiveTopology topology,
        CullModeFlags cullMode,
        bool depthBiasEnable,
        bool depthClampEnable,
        FrontFace frontFace,
        DepthFragmentMode fragmentMode,
        bool patchBindlessTextureSet,
        std::string debugName,
        const Rendering::ShaderMeta* declaredMeta = nullptr);

    // Shared depth-only pipeline (Shape B): one pipeline id per
    // (vertexFlags, topology, cullMode, depthBiasEnable, depthClampEnable) combo
    // regardless of material, so MaterialBinder's sticky-bind collapses N
    // pipeline binds per pass to 1 for any opaque draw. INVALID id if the shared
    // .spv isn't available — caller falls back to
    // GetOrCompileDepthInstancedVariant.
    // `vertexFlags` MUST match the bucket flags the bound vertex buffer was
    // filled with (the binding stride feeds position fetches).
    GraphicsPipelineId GetSharedDepthPipelineId(
        VertexAttributeFlags vertexFlags,
        PrimitiveTopology topology,
        CullModeFlags cullMode,
        bool depthBiasEnable,
        bool depthClampEnable,
        FrontFace frontFace);

    // Reflected meta + cached set-layout ids for the shared depth shader —
    // drives MaterialBinder's descriptor walk like a per-material variant's.
    const ShaderMeta* GetSharedDepthShaderMeta(SharedDepthForm form) const;
    std::span<const DescriptorSetLayoutId> GetSharedDepthSetLayouts(SharedDepthForm form) const;

    // Moves when an eviction erases served variants or a publish replaces one (also with an equal pipeline id), and
    // never comes back to an earlier value. A pipeline, meta or set-layout span kept from a GetOrCompile call stays
    // valid while it is equal.
    uint64_t GetCacheEpoch() const { return m_CacheEpoch.load(std::memory_order_acquire); }

    // Force every shared-depth form (static, skinned, eight influences) fully warm —
    // shader load (file I/O + reflection) AND the interned set-layout ids — so
    // no worker triggers a lazy load or mutates m_SharedDepthVariants mid-record
    // once parallel recording (A2.4) opens its window. A2.4-D6 prerequisite:
    // call serially before the record window (RenderServices drives it each
    // frame via MaterialSystem::BeginFrame). Idempotent after the first call.
    void PreloadSharedDepthShaders();

    // Cross-thread variant eviction. Any thread may enqueue (the Material* is
    // an opaque address, never dereferenced after enqueue); the render thread
    // drains at BeginWorldDrawFrame and erases matching cache entries.
    void EnqueueEviction(const Material* mat);
    size_t PendingEvictionCount() const;
    void DrainPendingEvictions();

    // Queues a matching published color variant for serial apply, or submits the miss to the compile
    // gate (inline without a job system). MaterialSystem::BeginFrame calls this on the main thread
    // before recording. FlushAsyncMaterialCompiles waits for the work and applies it.
    void SubmitPendingVariantCompiles();
    size_t PendingVariantCompileCount() const;

    // True while a draw of `material` is skipped because a pipeline it needs is
    // still being built: from a variant miss until the serial apply publishes
    // that variant (queued, compiling, or compiled and awaiting
    // ApplyPendingVariantPublishes), and from a cold backend pipeline for the
    // current pass format until the worker's build finishes. A render-once
    // consumer of the material that renders inside this window caches a frame
    // without those draws.
    bool HasPipelineBuildsInFlight(const Material& material) const;

    /// Keep only registered materials whose variants or backend pipelines are still building.
    /// The scene polls once on the main thread before draw recording. Retries dropped builds.
    void RetainMaterialsWithBuildsInFlight(FastHashSet<GUID>& awaiting);

    // True while any material's pipeline is being built: a variant queued,
    // compiling or awaiting its publish, or a backend build a draw waits on.
    // A consumer that keeps a rendered frame (a Once reflection probe) waits for
    // this to clear before it recaptures, so a level's compile burst costs it
    // one recapture rather than one per landing.
    bool HasAnyPipelineBuildsInFlight() const;

    // Report the draw variant compiles in shader.variant: a submitted compile as a ticket
    // named by its material, a request not yet submitted and a compile not yet published as a gate.
    void ReportLoadingWork(SceneLoadTracker& tracker);
    // Revoke the shader.variant category and gate. The material system's shutdown calls it
    // before it cancels the queued compiles, so the tracker does not count them as failed.
    void StopReportingLoadingWork();

    /// Apply reused and compiled units before recording starts. Only this serial step updates
    /// existing nodes. It inserts the unit before it clears the in-flight marker and sends
    /// VariantPublished, so a draw cannot see a miss without a pending request.
    void ApplyPendingVariantPublishes();

    // Drop the backend-build waits that are over: the build settled (Warm or
    // Failed) or no material waits on it any more. Without it a settled wait
    // nobody polls would outlive its build, and a later cache invalidation
    // would have HasPipelineBuildsInFlight request a pipeline no draw uses.
    // Serial frame-begin thread (MaterialSystem::BeginFrame).
    void PruneSettledConcreteWarmWaits();

    // Drop every queued/in-flight variant compile — every queued, not-yet-
    // applied publish, and the material's wait on a backend build — for a
    // material about to be freed (called from the MaterialRegistry
    // pre-unregister callback, like EnqueueEviction). Defends
    // the serial drain's Material deref against a future off-main Unregister;
    // purging a still-running compile is safe — the worker holds a value
    // snapshot and its guard's marker erase becomes a no-op.
    void PurgePendingVariantCompiles(const Material* mat);

    // Test seam: miss a color variant exactly as the record-worker miss path
    // would (adopt a published variant with equal inputs, else enqueue a compile),
    // and return the key it built so a test can assert warmth
    // via HasColorVariantForTesting after SubmitPendingVariantCompiles. Test-only
    // (the production entry is the private miss path, which needs a live RGContext).
    InstancedVariantKey EnqueueColorVariantCompileForTesting(
        const Material& material,
        VertexAttributeFlags vertexFlags,
        PrimitiveTopology topology,
        MaterialKeyword passKeywords,
        uint32_t sampleCount,
        FrontFace frontFace,
        ColorDepthTest depthTest);
    bool HasColorVariantForTesting(const InstancedVariantKey& key) const;
    // Test seam: ask the device to build the published pipeline of colour key `key` for `fk`, as a draw that finds
    // it cold does (ResolveWarmPipeline needs a live RGContext). The next prune hands the key to the twin rule.
    void RequestColorBuildForTesting(const InstancedVariantKey& key, const Rendering::PipelineFormatKey& fk);
    // Depth mirror of the color test seams (drives the RunDepthVariantCompile body,
    // which — unlike color — has no base-invalid short-circuit, so it also exercises
    // the failure-path marker clear when the surface can't compile).
    InstancedVariantKey EnqueueDepthVariantCompileForTesting(
        const Material& material,
        VertexAttributeFlags vertexFlags,
        PrimitiveTopology topology,
        MaterialKeyword passKeywords,
        uint32_t sampleCount,
        bool depthBiasEnable,
        bool depthClampEnable,
        FrontFace frontFace);
    bool HasDepthVariantForTesting(const InstancedVariantKey& key) const;
    // Test seam: value snapshot of a color entry's published state so a test can
    // pin WHEN a republish rewrites the live node (only in the serial apply,
    // never from the compile worker). Zero-initialized when the key has no entry.
    struct VariantEntrySnapshotForTesting
    {
        GraphicsPipelineId CurrentPipelineId{};
        GraphicsPipelineId PreviousPipelineId{};
        uint32_t MaterialVersion = 0;         // Current unit's generation
        uint32_t PreviousMaterialVersion = 0; // Previous unit's generation (0 when none)
    };
    VariantEntrySnapshotForTesting SnapshotColorVariantForTesting(
        const InstancedVariantKey& key) const;
    // Test seam: seed a queued color-variant publish exactly as a compile worker
    // would, without running a compile — the late-publish shape (a worker that
    // outlives its material's unregister queues after the purge). Drive
    // ApplyPendingVariantPublishes to exercise the drop-vs-insert decision.
    void EnqueueColorVariantPublishForTesting(const InstancedVariantKey& key,
                                              GraphicsPipelineId pipelineId,
                                              uint32_t materialVersion,
                                              const GUID& materialGuid,
                                              uint64_t registrationGeneration);

    // Device-rebuilt hook (RenderServices::OnDeviceRebuilt, alongside the device
    // cache's ClearConcreteOnly): the waits describe builds against the
    // torn-down device, which cancelled them, so they are dropped; the next cold
    // draw requests again.
    void OnDeviceRebuilt();

    // Cache sizes, surfaced for diagnostics (each depth pipeline is a distinct
    // vkCmdBindPipeline per pass — meaningful for cascade cost).
    size_t InstancedCount() const { return m_InstancedVariantCache.size(); }
    size_t DepthInstancedCount() const { return m_DepthInstancedVariantCache.size(); }
    size_t SharedDepthCount() const
    {
        size_t count = 0;
        for (const SharedDepthVariantEntry& entry : m_SharedDepthVariants)
            count += entry.Variant ? 1u : 0u;
        return count;
    }
    // Total variant compiles the async publish-gate path has run — the compiles
    // that no longer block the record thread. Surfaced for cold-load diagnostics.
    uint64_t AsyncVariantCompileCount() const
    {
        return m_AsyncVariantCompilesTotal.load(std::memory_order_relaxed);
    }
    // The draws of the last finished frame that showed their view's shading as it was before a live switch of a view
    // shading term (the ray-traced shadow mask, screen-space shadows, fog, clouds, ambient occlusion), because the
    // variant with the new terms still compiled. 0 when every draw shows its view's current terms.
    uint32_t DrawsOnEarlierShadingVariant() const { return m_DrawsOnEarlierShadingVariantLastFrame; }
    // Counts the GetOrCompileColorVariant calls that served no pipeline: the caller skips that colour draw,
    // or tries another depth test. The variant compile or the device build that it waits for is still
    // running, or failed. It only grows. Thread-safe.
    uint64_t GetUnservedColorServeCount() const
    {
        return m_UnservedColorServes.load(std::memory_order_relaxed);
    }

    // Served-generation table. Every unit ResolveWarmPipeline hands to a draw
    // records the generation it was compiled against under (material index,
    // pass class) for the current frame, so a later pass can ask whether the
    // colour and depth draws of a material this frame rendered the generation
    // it is about to serve — during a recompile window the stale-serve path
    // makes them disagree. A depth draw from a kept plan (DepthDrawPlanCache)
    // resolves no unit, so it records no serve. BeginServeFrame runs once per
    // frame on the serial frame-begin thread (MaterialSystem::BeginFrame), sized
    // to the material index domain; the recording itself is wait-free from the
    // record workers.
    void BeginServeFrame(uint32_t materialIndexCount) { m_ServedGenerations.BeginFrame(materialIndexCount); }
    std::optional<uint32_t> ServedGeneration(uint32_t materialIndex, ServedPassClass passClass) const
    {
        return m_ServedGenerations.Get(materialIndex, passClass);
    }

  private:
    friend struct PipelineVariantCacheTestAccess;

    // Not a FlatMap: InstancedL1Slot::Entry holds the address of an entry, and a FlatMap insert moves its entries.
    using VariantCacheMap =
        std::unordered_map<InstancedVariantKey, InstancedVariantEntry, InstancedVariantKeyHash>;

    // The global compile cache's key of a variant: the material's keywords with the pass keywords ORed in,
    // the variant's vertex flags, and the material's source identity.
    ShaderCacheKey MakeShaderCacheKey(const Material& material, const InstancedVariantKey& key) const;
    // The cache keys the draw paths look variants up by; the scene warm builds the same ones.
    InstancedVariantKey MakeColorVariantKey(const Material& material, VertexAttributeFlags vertexFlags,
                                            uint32_t sampleCount, MaterialKeyword passKeywords,
                                            PrimitiveTopology topology, FrontFace frontFace,
                                            ColorDepthTest depthTest) const;
    InstancedVariantKey MakeDepthVariantKey(const Material& material, VertexAttributeFlags vertexFlags,
                                            uint32_t sampleCount, MaterialKeyword passKeywords,
                                            PrimitiveTopology topology, FrontFace frontFace,
                                            bool depthBiasEnable, bool depthClampEnable) const;

    // Shared bodies: both ctx types expose GetCurrentSampleCount() +
    // GetOrCreatePipelineVariant() name-identically; the caches they mutate are
    // shared state, so the logic is templated. Instantiated in the .cpp only.
    template <class Ctx>
    std::pair<PipelineHandle, const VariantServeUnit*> GetOrCompileColorVariantImpl(
        const Material& material,
        const InstancedVariantKey& key,
        const Ctx& ctx,
        VariantCacheMap& cache);
    template <class Ctx>
    std::pair<PipelineHandle, const VariantServeUnit*> GetOrCompileDepthInstancedVariantImpl(
        const Material& material,
        VertexAttributeFlags vertexFlags,
        PrimitiveTopology topology,
        MaterialKeyword passKeywords,
        uint32_t samples,
        bool depthBiasEnable,
        bool depthClampEnable,
        FrontFace frontFace,
        const Ctx& ctx);

    bool EnsureSharedDepthShaderLoaded(SharedDepthForm form);

    // Resolve the concrete pipeline for an entry WITHOUT building it here. A
    // record worker must never run a backend pipeline build: on Metal that is
    // ~500 ms of MSL compilation per stage, which freezes the editor for the
    // length of the build. Cold newest id -> hand the build to a worker and
    // serve the entry's PREVIOUS unit for this frame; invalid handle only when
    // there is no previous one either (first-ever use, which the publish gate
    // already handles by skipping the draw). The returned unit is the one the
    // handle came from, so the binder's meta always matches the bound pipeline.
    // The served unit's generation is recorded per (material, pass class) for
    // this frame (see ServedGeneration). `key` is the entry's cache key.
    template <class Ctx>
    std::pair<PipelineHandle, const VariantServeUnit*> ResolveWarmPipeline(
        const Material& material, const InstancedVariantKey& key, const InstancedVariantEntry& entry,
        uint32_t materialIndex, ServedPassClass passClass, const Ctx& ctx);

    // A colour variant of `key` built for the pass formats `fk` that differs only in the view's shading terms: without
    // terms the key has, or with the terms whose off-state inputs make them add nothing. Requests no build.
    // {invalid, nullptr} when none.
    std::pair<PipelineHandle, const VariantServeUnit*> ServeAcrossSwitchedShadingTerms(
        const Material& material, const InstancedVariantKey& key, const Rendering::PipelineFormatKey& fk);

    // WarmColorVariant for one cache key, without its twins. Records that `key` is built for `fk`. Serial
    // frame-begin thread.
    void WarmColorVariantKey(const InstancedVariantKey& key, const Rendering::PipelineFormatKey& fk);
    // The pipeline of `key` in `cache` published for its material's current version; invalid when absent.
    GraphicsPipelineId FindPublishedPipeline(const VariantCacheMap& cache, const InstancedVariantKey& key) const;
    // The twin of colour key `key` under the applied twin rule, narrowed as the draw paths narrow it; nullopt when
    // there is none.
    std::optional<InstancedVariantKey> MakeTwinKey(const InstancedVariantKey& key) const;
    // Warms the twin of `key` under the applied rule and `key` without the terms whose variant cannot draw when the
    // view has them off: each term, and each pair that one action turns off (at most k + 2 variants for k terms), for
    // `fk`. Serial frame-begin thread.
    void WarmTwinsOfColorKey(const InstancedVariantKey& key, const Rendering::PipelineFormatKey& fk);
    // Warms the twin of every live colour variant, for each pass format the variant was built for, and compiles
    // the twins of variants no draw has built yet. Serial frame-begin thread, when the twin rule changes.
    void WarmTwinsOfLiveVariants();
    // Queues the compile of the twin of each queued colour compile whose twin is not published. Serial
    // frame-begin thread.
    void EnqueueTwinsOfQueuedCompiles();

    // Fire-and-forget backend build of one (pipeline id, pass format) pair,
    // requested from the device (IDevice::RequestGraphicsPipeline), which builds
    // each pair once and does not retry a failed one. `material` is recorded as
    // waiting on the build (HasPipelineBuildsInFlight). A draw passes its colour key,
    // which the prune hands to WarmTwinsOfColorKey (m_ColorBuildsAsked).
    void RequestConcreteWarm(const Material& material, GraphicsPipelineId id,
                             const Rendering::PipelineFormatKey& fk, const InstancedVariantKey* colorKey);

    // Rate-limited (power-of-two) info line for a dual-cold serve: the draw is
    // skipped while its pipeline builds, or until the next invalidation when the build failed. It
    // fires per draw per frame, so the raw line would flood.
    void LogColdServe(const Material& material, GraphicsPipelineId pipelineId,
                      const Rendering::PipelineFormatKey& fk);

    // Publish-gate: a queued variant miss (enqueued by the record path, drained
    // by SubmitPendingVariantCompiles). Carries only the cache key — which now
    // includes the depth-only raster bits — the rest of the compile inputs are
    // snapshotted from the (process-lifetime) Material on the serial drain thread.
    struct PendingVariantCompile
    {
        InstancedVariantKey Key;
        bool IsDepth = false;
    };
    // A fully value-snapshotted compile request handed to a prewarm worker (or
    // run inline). Holds NO Material reference — the worker must not deref the
    // Material (hot-reload mutates it on the main thread); everything it needs is
    // captured here on the serial drain.
    struct VariantCompileRequest
    {
        InstancedVariantKey Key;
        ShaderCacheKey CacheKey;
        MaterialCompileSpec Spec;
        // The material system's published build context at the drain. It is immutable:
        // a later change of the live context does not reach an off-thread GetOrCompile.
        std::shared_ptr<const MaterialBuildContext> BuildContext;
        std::string Name;
        std::filesystem::path MaterialAssetPath;
        uint32_t MaterialVersion = 0;
        // The registry binding the compile was submitted for: the material's
        // GUID and its MaterialRegistry registration generation at the drain.
        GUID MaterialGuid;
        uint64_t RegistrationGeneration = 0;
        GraphicsPipelineId BaseGraphicsPipelineId{}; // color only (base template copy)
        bool IsDepth = false;
    };
    // Record-worker miss handoff: dedupe against the in-flight set and append.
    void EnqueueVariantCompile(const InstancedVariantKey& key, bool isDepth);
    // Prewarm-worker (or inline) bodies: compile the SPIR-V, intern the pipeline,
    // queue the compiled unit as a pending publish. Workers never write live
    // cache nodes — the serial ApplyPendingVariantPublishes does. On the success
    // path the in-flight marker survives the worker (the serial apply erases it
    // after the insert, so a record miss never coexists with an absent marker);
    // an RAII scope guard clears it on every FAILURE exit — early return or a
    // throw mid-compile — so a key is never wedged.
    void RunColorVariantCompile(const VariantCompileRequest& req);
    void RunDepthVariantCompile(const VariantCompileRequest& req);
    // Clear a key's in-flight marker. Called by the Run* scope guard on failure
    // exits and by the submit-failure path.
    void ReleaseVariantCompile(const InstancedVariantKey& key, bool isDepth);
    // Puts the compiles of `pending` from index `first` back in the queue, so that no in-flight marker
    // stays without a queued compile. Serial drain thread.
    void RequeueRemainder(const std::vector<PendingVariantCompile>& pending, size_t first);

    // All inputs RunColorVariantCompile builds a colour variant from: the compile cache key, the base
    // pipeline it copies, and the colour key with no material. Equal inputs build the same interned
    // pipeline, so a material can use the variant that another material published.
    struct ColorVariantInputs
    {
        ShaderCacheKey CacheKey;
        GraphicsPipelineId BaseGraphicsPipelineId{};
        InstancedVariantKey PassKey{};
        bool operator==(const ColorVariantInputs&) const = default;
    };
    struct ColorVariantInputsHash
    {
        size_t operator()(const ColorVariantInputs& inputs) const noexcept;
    };
    // A published colour variant. CompileEpoch is the compile cache's invalidation epoch before
    // its compile started. A different epoch means that the unit can contain SPIR-V from before an edit.
    struct PublishedColorVariant
    {
        VariantServeUnit Unit;
        uint64_t CompileEpoch = 0;
    };
    ColorVariantInputs MakeColorVariantInputs(const ShaderCacheKey& cacheKey, GraphicsPipelineId basePipelineId,
                                              const InstancedVariantKey& key) const;

    // Serial apply checks the GUID and registration generation before it uses Key.material.
    // Other materials can reuse a color unit with a valid base pipeline and a current epoch.
    struct PendingVariantPublish
    {
        InstancedVariantKey Key;
        GraphicsPipelineId PipelineId{};
        uint32_t MaterialVersion = 0;
        std::vector<DescriptorSetLayoutId> SetLayouts;
        std::shared_ptr<ShaderMeta> VariantMeta;
        GUID MaterialGuid;
        uint64_t RegistrationGeneration = 0;
        bool IsDepth = false;
        ColorVariantInputs Inputs{};
        uint64_t CompileEpoch = 0;
    };
    PendingVariantPublish MakeColorPublish(const VariantCompileRequest& req, const SharedShaderVariant& variant,
                                           uint64_t compileEpoch) const;
    bool TryQueuePublishedColorVariant(PendingVariantPublish& publish);
    void QueueVariantPublish(PendingVariantPublish&& publish);

    // A colour miss with no entry and no compile in flight. Uses the published variant whose
    // inputs are equal and whose compile epoch is current, in this call. Otherwise it queues a
    // compile and returns null. Record workers; the new node does not move other nodes.
    const InstancedVariantEntry* AdoptOrEnqueueColorVariant(const Material& material,
                                                            const InstancedVariantKey& key);

    // Double-checked insert/republish used by the serial apply: another publish
    // (or a since-bumped material version) may have landed first, so keep one
    // node per key under the exclusive lock. Serial-window only — record
    // threads read entry fields and hold stale-serve pointers without the lock.
    void InsertVariantEntry(VariantCacheMap& cache, const InstancedVariantKey& key,
                            GraphicsPipelineId pipelineId, uint32_t materialVersion,
                            std::vector<DescriptorSetLayoutId> setLayouts,
                            std::shared_ptr<ShaderMeta> meta);

    // Debug-only ownership check: a cold insert must hold the exclusive lock.
    // Replaces the old single-writer tripwire — A2.4-D6 makes multi-thread
    // inserts legal, so the invariant is "written under m_CacheMutex", not
    // "written from one thread". A no-op in release.
    void AssertInsertLockHeld() const noexcept;

    MaterialSystem* m_Materials = nullptr;

    // Per-frame (material index, pass class) -> served generation; see
    // BeginServeFrame / ServedGeneration. Written from the record workers by
    // ResolveWarmPipeline, grown only on the serial frame-begin thread.
    ServedGenerationTable m_ServedGenerations;

    // A2.4-D6 record-cache thread-safety. The three variant maps are read by up
    // to N record workers concurrently and cold-inserted rarely. Lookups take a
    // shared_lock (on an L1 miss); the cold insert takes a unique_lock. A
    // per-thread L1 (below) fronts each map so steady-state hits never touch the
    // mutex — the exact pattern the device PipelineCache ships.
    mutable std::shared_mutex m_CacheMutex;

    // Hands out the epoch values that stamp L1 slots. Strictly increasing and
    // never reused for the process lifetime, so an epoch identifies one cache
    // instance in one state. An address cannot: the allocator reissues a dead
    // cache's address, and the slots that cache filled hold pointers into map
    // nodes it has already freed.
    static uint64_t NextCacheEpoch() noexcept;

    // Redrawn whenever an eviction erases map nodes, which retires slots that
    // may hold pointers into now-erased nodes (the maps are unordered_map, so
    // surviving-node pointers stay valid — only erased nodes must be retired),
    // and drawn once at construction so no slot an earlier cache left behind
    // can validate against this one.
    std::atomic<uint64_t> m_CacheEpoch;
#if GE_DEBUG_INSTRUMENTATION
    // Set true inside the unique_lock scope of a cold insert; AssertInsertLockHeld
    // reads it. Serialized by the exclusive lock, so no atomic needed.
    bool m_InsertLockHeldDebug = false;
#endif

    // Fixed-size per-thread L1 in front of each map (256 slots, power-of-two).
    // Slot struct definitions live below SharedDepthPipelineKey (they name it).
    static constexpr size_t kVariantL1Slots = 256;

    VariantCacheMap m_InstancedVariantCache;
    // Depth-only twin: same key/value types, stores depth-only pipelines (no
    // fragment shader) compiled with passKeywords (GE_INSTANCED).
    VariantCacheMap m_DepthInstancedVariantCache;
    // The published color variants by their inputs, guarded by m_CacheMutex. The serial apply writes a row for
    // each color publish whose compile epoch is current, and erases the rows of an earlier epoch when it applies
    // a publish.
    FastHashMap<ColorVariantInputs, PublishedColorVariant, ColorVariantInputsHash> m_PublishedColorVariants;

    // Cross-thread eviction handoff (see EnqueueEviction).
    mutable std::mutex m_PendingVariantCacheEvictionsMutex;
    std::vector<const Material*> m_PendingVariantCacheEvictions;

    // Record threads queue cold misses. The serial drain and compile workers queue completed units.
    // A key stays in flight until serial apply inserts its entry or the request fails.
    // m_PendingVariantMutex guards both queues and both in-flight sets.
    mutable std::mutex m_PendingVariantMutex;
    std::vector<PendingVariantCompile> m_PendingVariantCompiles;
    std::vector<PendingVariantPublish> m_PendingVariantPublishes;
    // Fired by the serial publish apply, after the unit is in the cache.
    // Event::Invoke copies the subscriber list under its own lock and calls
    // outside it, so a subscription arriving mid-init never races the fire.
    void FireVariantPublished(const GUID& guid) const { VariantPublished.Invoke(guid); }
    // Guarded by m_PendingVariantMutex. Record workers insert a key on a cold miss;
    // the serial drain, publish apply, purge, and a failed compile erase it.
    FastHashSet<InstancedVariantKey, InstancedVariantKeyHash> m_ColorCompilesInFlight;
    FastHashSet<InstancedVariantKey, InstancedVariantKeyHash> m_DepthCompilesInFlight;
    // Scene-warmed colour variants still compiling, with the pass formats to build at the publish (WarmColorVariant).
    // The publish removes an entry; the entry of a failed compile stays until the purge of its material.
    FastHashMap<InstancedVariantKey, std::vector<Rendering::PipelineFormatKey>, InstancedVariantKeyHash>
        m_WarmColorFormats;
    // Scene-warmed prepass variants still compiling, with the pass formats to build at publish.
    // The publish removes an entry; a failed compile's entry stays until the material is purged.
    FastHashMap<InstancedVariantKey, std::vector<Rendering::PipelineFormatKey>, InstancedVariantKeyHash>
        m_WarmDepthFormats;
    // The twin rule SetTwinRule holds, and the rule the serial frame begin last applied (MakeTwinKey reads it).
    // Main thread.
    TwinRule m_TwinRule;
    TwinRule m_AppliedTwinRule;
    // The pass formats each colour key was built for: from the scene warm and from the builds a draw asked for.
    // Serial frame-begin thread; purged with the material. The twin rule warms the twins for these formats.
    FlatMap<InstancedVariantKey, std::vector<Rendering::PipelineFormatKey>> m_ColorKeyFormats;

    // Diagnostic count of variant compiles the async publish-gate path ran (the
    // work that used to block the record thread on a cold miss). Bumped on the
    // worker/inline compile path; read for diagnostics like the cache-size getters.
    std::atomic<uint64_t> m_AsyncVariantCompilesTotal{0};

    // Draws served across a switched view shading term (ServeAcrossSwitchedShadingTerms), counted by the record
    // threads of the frame in flight; SubmitPendingVariantCompiles closes the frame into the last-frame count.
    std::atomic<uint32_t> m_DrawsOnEarlierShadingVariant{0};
    uint32_t m_DrawsOnEarlierShadingVariantLastFrame = 0;
    // GetUnservedColorServeCount.
    std::atomic<uint64_t> m_UnservedColorServes{0};
    // When the current run of frames with such draws began; the line at its end reports the run's length.
    std::chrono::steady_clock::time_point m_EarlierShadingVariantSince{};
    // Closes the frame's count and logs the start and the end of a run of frames with such draws.
    void CloseEarlierShadingVariantFrame();

    // Occurrence count for the dual-cold serve line (neither the current nor
    // the previous pipeline warm for the active pass). The line is
    // rate-limited to powers of two of this count.
    std::atomic<uint64_t> m_ColdServeLogCount{0};

    // The materials whose draws found a backend pipeline cold, keyed by the
    // device's combined (pipeline id, format key) (materials share interned
    // pipelines). The build itself, its single flight and its failure memory
    // belong to the device; this records only who waits, for
    // HasPipelineBuildsInFlight, which asks the device whether each build is
    // still pending. A key leaves when a request finds it settled, at the
    // per-frame prune once its build settles or its materials are purged, or at
    // a device rebuild. Generation counts the Pending requests recorded on the
    // key, so the prune never drops a wait a request re-recorded while the
    // prune was asking the device.
    struct ConcreteWarmWait
    {
        GraphicsPipelineId Id{};
        Rendering::PipelineFormatKey FormatKey{};
        std::vector<const Material*> Materials;
        std::vector<InstancedVariantKey> ColorKeys;
        uint64_t Generation = 0;
    };
    mutable std::mutex m_ConcreteWarmMutex;
    FastHashMap<uint64_t, ConcreteWarmWait> m_ConcreteWarmWaits;
    // Each colour key a draw first asked a backend build for, with the pass format, since the last prune. Guarded
    // by m_ConcreteWarmMutex; the prune hands them to m_ColorKeyFormats and to the twin rule.
    std::vector<std::pair<InstancedVariantKey, Rendering::PipelineFormatKey>> m_ColorBuildsAsked;

    // Scratch for the serial scene poll. Only GUIDs in the caller's wait set survive the call.
    struct SceneBuildCheck
    {
        const Material* Owner;
        GraphicsPipelineId Id;
        Rendering::PipelineFormatKey Formats;
    };
    FastHashMap<const Material*, GUID> m_SceneCandidates;
    std::vector<SceneBuildCheck> m_SceneBuildChecks;

    // The shader.variant category and gate; null until ReportLoadingWork and after StopReportingLoadingWork.
    struct LoadReport;
    std::shared_ptr<LoadReport> m_LoadReport;

    // Lazy-loaded SPV + reflected variant for the shared depth-only shader,
    // one per SharedDepthForm.
    struct SharedDepthVariantEntry
    {
        std::shared_ptr<SharedShaderVariant> Variant;
        std::vector<DescriptorSetLayoutId> InternedSetLayoutIds;
        bool LoadAttempted = false;
    };
    SharedDepthVariantEntry m_SharedDepthVariants[static_cast<size_t>(SharedDepthForm::Count)];

    // Cardinality at steady state ~= buckets x sidedness x {prepass-noBias, shadow-bias}.
    struct SharedDepthPipelineKey
    {
        VertexAttributeFlags VertexFlags;
        PrimitiveTopology Topology = PrimitiveTopology::TriangleList;
        CullModeFlags CullMode = CullModeFlagBits::Back;
        bool DepthBiasEnable;
        // Pancaking is per-pass raster state, so it keys the PSO exactly as the
        // bias does — the directional cascades clamp and nothing else does.
        bool DepthClampEnable = false;
        // Front face keys the shared depth PSO too — a mirrored single-sided
        // caster's shadow/prepass draw needs the flipped winding.
        FrontFace Winding = FrontFace::CounterClockwise;

        bool operator==(const SharedDepthPipelineKey&) const noexcept = default;
    };
    struct SharedDepthPipelineKeyHash
    {
        size_t operator()(const SharedDepthPipelineKey& key) const noexcept;
    };
    // Not a FlatMap here: a depth draw that misses its L1 slot looks it up, so a change of its container needs a
    // frame-time measurement.
    std::unordered_map<SharedDepthPipelineKey, GraphicsPipelineId, SharedDepthPipelineKeyHash>
        m_SharedDepthPipelines;

    // Per-thread L1 slots (see kVariantL1Slots). thread_local, so they are
    // shared by every cache instance the thread touches and outlive the one
    // that filled them; the stamped epoch is what makes a slot this cache's and
    // this state's. Mirrors PipelineCache.cpp's tls_L1. The instanced slot
    // caches a pointer into the map node (unordered_map node pointers are
    // stable); the shared-depth slot caches the small pipeline id by value.
    // Zero is never issued as an epoch, so a zeroed slot never validates.
    struct InstancedL1Slot
    {
        InstancedVariantKey Key{};
        const InstancedVariantEntry* Entry = nullptr;
        uint64_t Epoch = 0;
    };
    struct SharedDepthL1Slot
    {
        SharedDepthPipelineKey Key{};
        GraphicsPipelineId Value{};
        uint64_t Epoch = 0;
    };

    // Decomposes every member of InstancedVariantKey through a structured binding so adding or removing a field
    // fails to compile. Both operator<=> and InstancedVariantKeyHash read this single field list.
    static constexpr auto InstancedVariantKeyFields(const InstancedVariantKey& key) noexcept
    {
        const auto& [materialPointer, vertexFlags, sampleCount, passKeywords, topology, cullMode, winding,
                     depthBiasEnable, depthClampEnable, depthTest] = key;
        return std::tie(materialPointer, vertexFlags, sampleCount, passKeywords, topology, cullMode, winding,
                        depthBiasEnable, depthClampEnable, depthTest);
    }

    // Decomposes every member of SharedDepthPipelineKey through a structured binding so adding or removing a field
    // fails to compile. SharedDepthPipelineKeyHash reads this single field list.
    static constexpr auto SharedDepthPipelineKeyFields(const SharedDepthPipelineKey& key) noexcept
    {
        const auto& [vertexFlags, topology, cullMode, depthBiasEnable, depthClampEnable, winding] = key;
        return std::tie(vertexFlags, topology, cullMode, depthBiasEnable, depthClampEnable, winding);
    }

    template <typename Tuple, size_t... Indices>
    static constexpr std::strong_ordering CompareVariantKeyFields(const Tuple& left, const Tuple& right,
                                                                  std::index_sequence<Indices...>) noexcept
    {
        std::strong_ordering result = std::strong_ordering::equal;
        return (((result = std::compare_three_way{}(std::get<Indices>(left), std::get<Indices>(right))) ==
                 std::strong_ordering::equal) &&
                ...)
                   ? std::strong_ordering::equal
                   : result;
    }

    template <typename Field>
    static uint64_t VariantKeyFieldHash(const Field& value) noexcept
    {
        if constexpr (std::is_pointer_v<Field>)
            return Hashing::HashPointer(value);
        else if constexpr (std::is_same_v<Field, bool>)
        {
            const uint8_t normalizedFlag = value ? 1u : 0u;
            return Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, normalizedFlag);
        }
        else if constexpr (std::is_enum_v<Field>)
        {
            const auto underlyingValue = static_cast<std::underlying_type_t<Field>>(value);
            return Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, underlyingValue);
        }
        else if constexpr (std::is_integral_v<Field>)
            return Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, value);
        else
        {
            static_assert(std::has_unique_object_representations_v<Field>,
                          "Add an explicit hash conversion for a key field with padding or custom representation");
            return Hashing::Fnv1a64Value(Hashing::kFnv1a64OffsetBasis, value);
        }
    }

    template <typename Tuple, size_t... Indices>
    static uint64_t CombineVariantKeyFields(const Tuple& fields, std::index_sequence<Indices...>) noexcept
    {
        uint64_t hash = 0;
        ((hash = Hashing::HashCombine(hash, VariantKeyFieldHash(std::get<Indices>(fields)))), ...);
        return hash;
    }
};

inline std::strong_ordering PipelineVariantCache::InstancedVariantKey::operator<=>(
    const InstancedVariantKey& other) const noexcept
{
    const auto left = PipelineVariantCache::InstancedVariantKeyFields(*this);
    const auto right = PipelineVariantCache::InstancedVariantKeyFields(other);
    return PipelineVariantCache::CompareVariantKeyFields(
        left, right, std::make_index_sequence<std::tuple_size_v<decltype(left)>>{});
}

inline size_t PipelineVariantCache::InstancedVariantKeyHash::operator()(
    const InstancedVariantKey& key) const noexcept
{
    const auto fields = PipelineVariantCache::InstancedVariantKeyFields(key);
    return static_cast<size_t>(PipelineVariantCache::CombineVariantKeyFields(
        fields, std::make_index_sequence<std::tuple_size_v<decltype(fields)>>{}));
}

inline size_t PipelineVariantCache::SharedDepthPipelineKeyHash::operator()(
    const SharedDepthPipelineKey& key) const noexcept
{
    const auto fields = PipelineVariantCache::SharedDepthPipelineKeyFields(key);
    return static_cast<size_t>(PipelineVariantCache::CombineVariantKeyFields(
        fields, std::make_index_sequence<std::tuple_size_v<decltype(fields)>>{}));
}

} // namespace GameEngine::Engine::Renderer
