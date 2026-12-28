#pragma once

#include "Assets/RenderPipelineAsset.h"
#include "Engine/Rendering/KeptViewNames.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Types/FlatMap.h"
#include "Types/ScopedSubscription.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/Device.h"

namespace GameEngine::Rendering
{
struct ShaderMeta;
}

// Explicit imports from the Rendering module (CodingStyle: no namespace-scope using-directives in headers).
namespace GameEngine::Engine::Renderer
{
namespace PassPhase = ::GameEngine::Rendering::PassPhase;
namespace RenderGraph = ::GameEngine::Rendering::RenderGraph;
using ::GameEngine::Rendering::GraphicsPipelineId;
using ::GameEngine::Rendering::IDevice;
using ::GameEngine::Rendering::ViewDesc;
using ::GameEngine::Rendering::ViewId;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Engine::Renderer::Pipeline
{
enum class PipelineIssueSeverity : uint8_t
{
    Info = 0,
    Warning = 1,
    Error = 2
};

// What an issue is about, for a reader that acts on the kind rather than the wording.
enum class PipelineIssueCode : uint8_t
{
    General,
    // A pass names a type no registered node factory provides; a native module that registers it
    // may not have loaded yet.
    UnknownPassType,
    // A pass left out while the project's scripts build (an Info issue of a compile with
    // UnknownPassTypes::PendingScripts): its type is one the scripts may register. It joins once
    // the type registers.
    PendingScriptPass,
    // A registered pass left out with a waiting script pass because it reads a resource that pass
    // may write and no kept pass before it writes (an Info issue of a PendingScripts compile).
    PendingScriptReader,
    // The pipeline's output comes from a pass left out while the scripts build, so the rest of the
    // pipeline draws nothing (an Info issue of a PendingScripts compile).
    PendingScriptOutput,
    // A pass that feeds the depth prepass is listed after it, so the compile declares it above the prepass
    // (a Warning). PipelineCompileReport logs it once per graph.
    DepthPrepassFeederMoved,
    // A resource reference that no declaration, engine name or pass's publish provides (an Error).
    UnresolvedResource,
    // A pass reads a declared resource that no pass writes, so it reads memory nothing wrote (an Error).
    UnwrittenResource,
};

// Copies the reflection of shader package `package` into `out` and returns true, or returns false
// when it has none for that package.
using ShaderMetaLookup = std::function<bool(const std::string& package, Rendering::ShaderMeta& out)>;

// What a compile does with a pass whose type no registered factory provides.
enum class UnknownPassTypes : uint8_t
{
    // The pass is an error and the blueprint is refused.
    Refused,
    // The project's scripts are still building and may register the type: the pass is left out
    // and listed as a PendingScriptPass issue, and the rest of the graph compiles.
    PendingScripts,
};

struct PipelineIssue
{
    PipelineIssueSeverity severity = PipelineIssueSeverity::Error;
    std::string message;
    std::string nodeId; // optional
    PipelineIssueCode code = PipelineIssueCode::General;
};

// Parsed, validated pipeline description used at runtime.
// This is intentionally light: node-specific schema is handled by node implementations.
struct RenderPipelineBlueprint
{
    uint32_t schemaVersion = 0;
    std::string pipelineName;
    std::string sourcePath; // for diagnostics

    // Schema v2: passes-only. Internally these map 1:1 to "pipeline nodes" (types registered in RenderPipelineNodeRegistry).
    struct Pass
    {
        std::string id;
        std::string type;
        bool enabled = true;
        bool perView = false;
        // Compact JSON of the pass object for pass-specific parsing.
        std::string passJson;

        int32_t phase = Rendering::PassPhase::kDefault;
        std::vector<GameEngine::StringId> tags;
        std::vector<GameEngine::StringId> afterTags;
    };

    struct Output
    {
        std::string name;        // e.g. "FinalColor"
        std::string resourceRef; // e.g. "View.Resolve" or "SceneColor"
    };

    // Resource descriptions are kept as compact JSON and interpreted by the pipeline instance.
    // This allows schema evolution without rewriting the asset layer repeatedly.
    struct Resource
    {
        std::string name;
        std::string resourceJson;
    };

    std::vector<Pass> passes;
    std::vector<Resource> resources;
    std::vector<Output> outputs;

    // Top-level numeric constants seeded into the buffer-size expression
    // evaluator scope BEFORE per-resource `variables`, so a size expression can
    // reference e.g. clusterTileSize once instead of repeating the literal across
    // every cluster-grid buffer. Reserved names (renderWidth/renderHeight) are
    // rejected at compile; a resource-local variable of the same name shadows the
    // constant (compile Warning). Scoped to buffer-size expressions this slice —
    // dispatch and uniformWrites stay blueprint-ignorant until Compile bakes
    // resolved values into passJson (a later slice).
    FastHashMap<std::string, double> constants;

    // Resource a pass declared as its "colorResolveTarget" (the post-MSAA scene
    // color the FX chain samples, e.g. "SceneColor"). When MSAA is off there is
    // nothing to resolve, so the scene must render straight into this target.
    std::string worldColorResolveTargetRef;

    // Hash of the blueprint inputs (used for change detection).
    uint64_t contentHash = 0;

    std::vector<PipelineIssue> issues;
    bool HasErrors() const
    {
        for (const auto& i : issues)
        {
            if (i.severity == PipelineIssueSeverity::Error)
                return true;
        }
        return false;
    }
};

class RenderPipelineCompiler
{
  public:
    // A pass may merge a shaderSourceOverrides.spirv/wgsl object into its
    // declaration; a null override omits that pass. Resolve before validation
    // so bindings and passes follow the cooked shader representation.
    // `unknownPassTypes` decides whether a pass of an unregistered type refuses the blueprint or
    // waits for the project's scripts; a blueprint with waiting passes hashes differently from the
    // same source compiled with them, so the full graph replaces it once its types register.
    // `preloadedMeta` serves a package's reflection without a file read; a package it does not
    // serve is read from disk. A compile reads each package once, however many passes name it.
    RenderPipelineBlueprint Compile(const GameEngine::RenderPipelineAsset& asset,
                                    const RenderPipelineNodeRegistry& registry,
                                    Rendering::ShaderSourceKind sourceKind = Rendering::ShaderSourceKind::SpirV,
                                    UnknownPassTypes unknownPassTypes = UnknownPassTypes::Refused,
                                    const ShaderMetaLookup& preloadedMeta = {}) const;

    // The distinct shaderPkg paths of the asset's passes after the shaderSourceOverrides of
    // `sourceKind` resolve, in pass order. Empty when the asset does not parse.
    static std::vector<std::string> ShaderPackagesOf(const GameEngine::RenderPipelineAsset& asset,
                                                     Rendering::ShaderSourceKind sourceKind);
};

// Runtime instance bound to a RenderServices. Owns node instances; drives
// them through the RenderGraph declaration path (Declare) each frame.
class RenderPipelineInstance
{
  public:
    RenderPipelineInstance(Engine::Renderer::RenderServices& rs,
                           const RenderPipelineNodeRegistry& registry);
    ~RenderPipelineInstance();

    RenderPipelineInstance(const RenderPipelineInstance&) = delete;
    RenderPipelineInstance& operator=(const RenderPipelineInstance&) = delete;

    // Replace the active blueprint. Node instances are rebuilt on the next
    // Declare() call (m_BlueprintDirty drives EnsureNodeInstances).
    void SetBlueprint(RenderPipelineBlueprint blueprint);
    const RenderPipelineBlueprint& GetBlueprint() const { return m_Blueprint; }

    // ── RenderGraph declaration path. Declare walks the blueprint passes in array
    // order (declaration order IS the ordering — no tags, no RunAfterTag) and
    // rebuilds the per-frame blackboard from scratch; per-view nodes run for
    // each entry in `targets` whose view has a nonzero pipeline mask. Declare
    // copies `views` first: a node can add or release a view while it runs. ──
    void Declare(Rendering::RenderGraph::RGFrame& frame, std::span<const ViewTargetsRG> targets,
                 std::span<const Rendering::ViewDesc> views, float deltaTimeSeconds = 0.0f);
    // Resolve a pipeline output (e.g. "FinalColor") against the CURRENT
    // frame's blackboard. Invalid when the producing node didn't declare.
    Rendering::RenderGraph::RGTexture GetOutputRG(Rendering::ViewId viewId,
                                          const std::string& outputName) const;
    // The frame blackboard, identity-guarded: null unless `frame` is the one
    // Declare last ran against (a dead frame's ids must never be consumed).
    const PipelineFrameResources* FrameResourcesFor(const Rendering::RenderGraph::RGFrame* frame) const;
    // Frame-boundary ABA hardening: a recycled RGFrame at the same address
    // must not satisfy the identity guard before this epoch's Declare runs.
    // Called by RenderServices::BeginWorldDrawFrame.
    void ResetFrameBlackboard() { m_FrameResources.Frame = nullptr; }

    // Late declares: queued by nodes during the node loop, drained AFTER it
    // (before the spine marks outputs). For terminal overlays that must
    // attach the chain's FINAL output — declared in-node their write would
    // order BEFORE the world/post-FX writes, since declaration order IS the
    // ordering and phase is only a tiebreak.
    using DeferredDeclareFn =
        std::function<void(Rendering::RenderGraph::RGFrame&, RenderPipelineInstance&)>;
    void DeferDeclare(DeferredDeclareFn fn) { m_DeferredDeclares.push_back(std::move(fn)); }

    Engine::Renderer::RenderServices& GetRenderServices() const { return m_Rs; }

    // The view's ExposureHistory buffer for a texture holding scene colour stored at the frame's
    // pre-exposure P (PipelineFrameResources::PreExposedTextures), by render graph resource id in the
    // frame Declare last ran. Invalid for any other texture, and when the view resolved no
    // ExposureHistory.
    Rendering::RenderGraph::RGBuffer FindPreExposureSource(uint32_t textureResourceId) const;

  private:
    friend struct ViewDeclare;
    friend struct ViewPipelinesAhead;
    // Tests read the kept pass names (Tests/RenderPipelineTestAccess.h).
    friend struct RenderPipelineTestAccess;

    // Imports and publishes Names::View::BloomSampleDelta, a pool texture of the single-sample resolve's
    // size and format. Nothing is created when `resolve` is invalid or multisampled.
    void DeclareBloomSampleDelta(Rendering::RenderGraph::RGFrame& frame, Rendering::ViewId viewId,
                                 Rendering::RenderGraph::RGTexture resolve);
    // True when a view with `samples`-sample colour declares the bloom sample delta: MSAA with bloom on.
    bool DeclaresBloomSampleDelta(const Rendering::ViewDesc& view, uint32_t samples) const;

    // A paused view (ViewDesc::worldPaused) runs only the nodes that declare for it (uploads): one
    // pass clears its single-sample target to the view's clear colour, and every pipeline output of
    // the view names that target.
    void DeclarePausedView(Rendering::RenderGraph::RGFrame& frame, const Rendering::ViewDesc& view,
                           const ViewTargetsRG& vt);
    // A hidden view (ViewDesc::worldHidden) declares as a live view. After the late declares, its live
    // FinalColor stays a graph output, one pass clears a pool target of the FinalColor's format to the
    // view's clear colour, and every pipeline output of the view names that target.
    void DeclareHiddenView(Rendering::RenderGraph::RGFrame& frame, const Rendering::ViewDesc& view);
    // The view clear passes that keep a name in m_PassNames.
    enum class ViewClearPass : uint32_t
    {
        Hidden,
        Paused
    };
    // The state word of a view clear pass's name: "WorldHidden" or "WorldPaused".
    static const char* ViewClearPassState(ViewClearPass pass);
    // The first word of a view clear pass name's key: above every 32-bit node index, so it never equals a node's.
    static uint64_t ViewClearPassKey(ViewClearPass pass);
    // The kept name "Pipeline.<pipeline>.<state>.View<id>" of a view's clear pass; its key never equals a node's.
    const std::string& ViewClearPassName(ViewClearPass pass, Rendering::ViewId viewId);
    // The kept name "<prefix><viewId><suffix>" of a view's resource (ViewDeclare::ViewName). The reference stays
    // valid across later calls, until ReleaseView erases the view's names or SetBlueprint empties the table.
    const std::string& KeptViewName(Rendering::ViewId viewId, std::string_view prefix, std::string_view suffix);
    // One pass that clears `target` to `clear`.
    static void AddViewClearPass(Rendering::RenderGraph::RGFrame& frame, const std::string& name,
                                 Rendering::RenderGraph::RGTexture target, const ColorLinear& clear);
    // A paused view records the keywords its world pass would draw with now, and the formats if it
    // never drew, so the scene warm builds its pipelines during the pause.
    void RecordPausedViewWarmKeys(Rendering::RenderGraph::RGFrame& frame, const Rendering::ViewDesc& view,
                                  const ViewTargetsRG& vt);
    // Every enabled per-view node of the view asks for the pipelines of the view's next record.
    void RequestPipelinesAhead(const Rendering::RenderGraph::RGFrame& frame, const Rendering::ViewDesc& view,
                               const ViewTargetsRG& vt);
    // A view that draws its world asks for its nodes' pipelines (RequestPipelinesAhead) when its
    // nodes declare a set of passes that they did not ask for before, so that the records find them
    // pending or built. Only when the device hands requests to its pipeline build dispatcher.
    void RequestPipelinesOfNewPassSets(const Rendering::RenderGraph::RGFrame& frame,
                                       std::span<const ViewTargetsRG> targets,
                                       std::span<const Rendering::ViewDesc> views);
    // The enabled nodes that the internal-resolution split reads. Without a RenderScaleUpscale node, a view
    // without TAA does not split. Without a DepthResolve node, which publishes the single-sample
    // View.DepthResolved, a multisampled view does not split.
    struct RenderScaleSplitNodes
    {
        bool HasRenderScaleUpscale = false;
        bool HasDepthResolve = false;
    };
    RenderScaleSplitNodes FindRenderScaleSplitNodes() const;
    // The extent at which a view's live frame draws the world, read from its targets. Split* is the
    // internal-resolution split's extent, equal to Width and Height when the view does not split.
    // MsaaBlocker says why a multisampled view cannot split, and is null when it can.
    struct ViewRasterExtent
    {
        uint32_t Samples = 1;
        uint32_t Width = 0;
        uint32_t Height = 0;
        float Scale = 1.0f;
        bool CrossingAvailable = false;
        const char* MsaaBlocker = nullptr;
        bool SplitEligible = false;
        uint32_t SplitWidth = 0;
        uint32_t SplitHeight = 0;
    };
    ViewRasterExtent FindViewRasterExtent(const Rendering::RenderGraph::RGFrame& frame, const Rendering::ViewDesc& view,
                                          const ViewTargetsRG& vt, const RenderScaleSplitNodes& splitNodes) const;
    static uint32_t ScaledEvenExtent(uint32_t extent, float scale);
    // The colour attachment that `ref` names in the live frame of the view that `vt` targets: a view
    // target after the MSAA-off collapse in Declare, or a blueprint texture. No format for any other ref.
    Rendering::RenderGraph::RGAttachmentKeyInput LiveColorTargetInput(const Rendering::RenderGraph::RGFrame& frame,
                                                                      const ViewTargetsRG& vt,
                                                                      std::string_view ref) const;
    // The format key of the world pass of the view that `vt` targets, from its colour and depth
    // targets. Empty without a colour target or for a formatless one.
    std::optional<Rendering::PipelineFormatKey> WorldColorTargetsFormatKey(const Rendering::RenderGraph::RGFrame& frame,
                                                                           const ViewTargetsRG& vt) const;
    // RenderGraph path: rg-free node (re)instantiation on blueprint dirty (the
    // EnsureBuilt branch is old-graph-coupled via node->Disable(rg); a
    // Declare-driven instance owns no old-graph passes to disable).
    void EnsureNodeInstances();
    // Blackboard lookups (per-view first, then frame scope).
    Rendering::RenderGraph::RGTexture TableTexture(Rendering::ViewId viewId, std::string_view name) const;
    // Says once, naming the view, the blueprint and the reader, that a pass read View.DepthResolved on a
    // multisampled view and got nothing.
    void WarnOnceOfAnUnresolvedDepthRead(Rendering::RenderGraph::RGFrame& frame, const Rendering::ViewDesc& view,
                                         Rendering::RenderGraph::RGTexture viewDepth, const char* reader);
    PipelineBufferBindingRG TableBuffer(Rendering::ViewId viewId, std::string_view name) const;
    // Lazy base-name materialization for the Declare path (the EnsureBuilt
    // path prebuilds names on blueprint apply; Declare grows them on demand).
    const std::string& DeclarePassName(uint32_t nodeIdx, Rendering::ViewId viewId,
                                       const char* suffix);
    // RenderGraph lazy materialization from cached blueprint descriptions: pool-backed
    // imports (physicals exist at declaration — the binding-table contract),
    // cached in the blackboard so repeats return the same id (never two
    // descs for one pool name in a frame). Size expressions evaluate against
    // the view's render extent — the SAME numbers dispatch sizing uses.
    // Upload-memory blueprint buffers are NOT materialized (they dissolve
    // into AllocUpload by their owning node, which publishes the binding).
    // outputW/outputH: the display extent for "extent.basis": "output"
    // resources (the crossing's output); 0 = no separate display extent
    // (basis falls back to the render extent). "resolve" resources take the
    // extent View.Resolve has in the view's table at first import.
    Rendering::RenderGraph::RGTexture MaterializeTexture(Rendering::RenderGraph::RGFrame& frame,
                                                 Rendering::ViewId viewId,
                                                 std::string_view name, uint32_t renderW,
                                                 uint32_t renderH, uint32_t outputW = 0,
                                                 uint32_t outputH = 0);
    PipelineBufferBindingRG MaterializeBuffer(Rendering::RenderGraph::RGFrame& frame,
                                              Rendering::ViewId viewId, std::string_view name,
                                              uint32_t renderWidth, uint32_t renderHeight);
    struct KeptBufferDescription;
    struct ResourceDescription;
    KeptBufferDescription DescribeBuffer(const ResourceDescription& resource, Rendering::ViewId viewId,
                                         std::string_view name, uint32_t renderWidth, uint32_t renderHeight) const;
    // Erases the released view's kept buffer descriptions, names and buffer copy records
    // (ViewRegistry::RegisterViewReleased).
    void ReleaseView(Rendering::ViewId viewId);
    // A "perFrameCopies" buffer: this frame's copy, which starts as the previous frame's contents.
    PipelineBufferBindingRG MaterializeBufferCopies(Rendering::RenderGraph::RGFrame& frame, Rendering::ViewId scopeView,
                                                    std::string_view name, const std::string& poolName,
                                                    Rendering::BufferDesc desc);
    static void DeclareBufferCarry(Rendering::RenderGraph::RGFrame& frame,
                                   Rendering::RenderGraph::RGBuffer previous,
                                   Rendering::RenderGraph::RGBuffer current, size_t sizeBytes,
                                   const char* passName);
    const ResourceDescription* FindResourceDescription(std::string_view name) const;
    // The colour attachment of a blueprint texture. No format for a null or non-texture description.
    static Rendering::RenderGraph::RGAttachmentKeyInput DescribedColorInput(const ResourceDescription* description);

    // Dynamic resolution: feed the last resolved frame's GPU cost to the
    // controller and let it move the render scale. No-op outside Dynamic mode.
    void TickDynamicResolution(Rendering::RenderGraph::RGFrame& frame, float deltaTimeSeconds);

    Engine::Renderer::RenderServices& m_Rs;
    const RenderPipelineNodeRegistry& m_Registry;

    RenderPipelineBlueprint m_Blueprint{};
    // Descriptions belong to this blueprint generation, keyed by its resource names.
    // SetBlueprint rebuilds them, including cached refusals of invalid descriptions.
    FastHashMap<std::string, std::unique_ptr<ResourceDescription>, StringHash, std::equal_to<>> m_ResourceDescriptions;
    // The device rebuild generation of the last Declare. Nodes cache device handles (samplers,
    // pipeline state, node-owned buffers) that a rebuild destroys, so a new generation makes them again.
    uint64_t m_DeviceRebuildGeneration = 0;
    bool m_BlueprintDirty = false;
    bool m_WarnedDrsArmedProfiler = false;
    bool m_WarnedRenderScaleUnderMsaa = false;
    bool m_WarnedMsaaWithoutDepthResolve = false;
    // Applied render/output extent ratio from the last Declare, and whether any
    // view is TAA-eligible at all (i.e. the render-scale lever is connected).
    float m_DrsLastAppliedScale = 1.0f;
    bool m_DrsAnyViewEligible = false;
    // The frame (RGProfilingResolveStats::Frame) whose GPU cost dynamic resolution took last.
    // The instance belongs to one frame stream, so the frame numbers it sees are that stream's.
    std::optional<uint64_t> m_DrsSampledFrame;

    // Node instances keyed by node id
    FlatMap<std::string, std::unique_ptr<IRenderPipelineNode>> m_Nodes;
    // The CPU profiler scope of each blueprint pass's declare, "Declare.<node id>", in blueprint order. The names
    // live for the life of the process: the profiler keeps a frame's rows after a rebuild frees the blueprint.
    std::vector<const char*> m_NodeDeclareScopes;

    // Outputs cached as name -> resourceRef string
    FlatMap<std::string, std::string> m_Outputs;

    // The blueprint index of the first enabled pass that writes a resource, by the resource's name.
    FlatMap<std::string, size_t> m_FirstWriters;
    // True when an enabled pass ahead of the blueprint's pass `pass` writes `name`.
    bool IsWrittenBefore(const std::string& name, size_t pass) const;

    // The first enabled WorldRender pass with a node: its own keywords (nullopt = none), whether an
    // enabled pass ahead of it publishes HeightFogParams, whether one publishes View.GTAO, and
    // whether an enabled DepthPrepass runs ahead of it. A paused view's warm keys read all four.
    std::optional<Rendering::MaterialKeyword> m_WorldRenderPassKeywords;
    bool m_HeightFogParamsBeforeWorldRender = false;
    bool m_GtaoBeforeWorldRender = false;
    bool m_DepthPrepassBeforeWorldRender = false;

    // RenderGraph path: the per-frame blackboard (reset at the top of every Declare).
    PipelineFrameResources m_FrameResources;
    // The buffer descriptions of this blueprint generation. SetBlueprint empties the table.
    FastHashMap<PipelineFrameResources::Key, KeptBufferDescription, PipelineFrameResources::KeyHash>
        m_BufferDescriptions;
    // The pool names of this blueprint generation's textures, built at the first declare of each texture and keyed by
    // the texture's scope view (0 for a frame texture) and the StringId of its name. SetBlueprint clears the table;
    // ReleaseView erases a view's names, so the table holds only live views.
    KeptViewNames m_TexturePoolNames;
    // The kept view names (KeptViewName), keyed by the view and the StringIds of the prefix and the suffix. SetBlueprint
    // clears the table, because a blueprint can change a node's prefix; ReleaseView erases a view's names.
    KeptViewNames m_ViewNames;

    // The copy a view's buffer used in the last frame that declared it, and the names built once
    // when the buffer is first declared: each copy's pool name and the two passes' names.
    // A "perFrameCopies" buffer has IDevice::GetFrameRingDepth() copies, CopyCount.
    // ReleaseView erases a view's records.
    struct BufferCopiesState
    {
        Rendering::ViewId ViewId = 0; // 0 for a frame-scope buffer
        std::array<std::string, Rendering::IDevice::kMaxFrameRingDepth> CopyNames;
        uint32_t CopyCount = 0;
        std::string CarryPassName;
        std::string ZeroInitPassName;
        uint64_t Frame = 0;
        uint32_t Current = 0;
        uint32_t Previous = 0;
        bool HasFrame = false;
        bool HasPrevious = false;
    };
    // Keyed by the buffer's pool name. Not a KeptViewNames: the names are fields of the record beside the copy
    // rotation state, and a separate name table would need a second erase.
    FlatMap<std::string, BufferCopiesState> m_BufferCopies;

    // Late declares queued during the current Declare's node loop (cleared
    // with the blackboard at the top of every Declare).
    std::vector<DeferredDeclareFn> m_DeferredDeclares;
    // The views of the current Declare, copied at its start. Adding or releasing a view moves the view
    // registry's list but not this copy, so PipelineDeclareContext::Views and view reads stay valid.
    std::vector<Rendering::ViewDesc> m_DeclareViews;
    // The views the current Declare declares the per-view nodes for (ViewDeclare::DeclaredViews).
    std::vector<Rendering::ViewId> m_DeclaredViews;
    // Per entry of the current Declare's targets: the signature of the target formats and of the passes
    // that each node declares for the view. Written in Declare, read by RequestPipelinesOfNewPassSets.
    std::vector<uint64_t> m_DeclaredPassSets;
    // Per view that draws its world: the pass-set signatures whose pipelines the nodes asked for.
    // Cleared with the node instances.
    FlatMap<Rendering::ViewId, std::vector<uint64_t>> m_RequestedPassSets;

    // The pass names of DeclarePassName and ViewClearPassName, keyed by the view, the node index or the clear pass's key,
    // and the StringId of the suffix, so a name does not change with the order or the subset of views that EnsureNodes
    // gets. The node instances of a new blueprint clear the table; ReleaseView erases a view's names.
    KeptViewNames m_PassNames;

    // Last, so that it unregisters before the tables it erases are destroyed.
    ScopedSubscription m_ViewReleased;
};

} // namespace GameEngine::Engine::Renderer::Pipeline
