#pragma once

#include "ECS/ModuleRegistration.h"
#include "Engine/Rendering/Pipeline/PipelineFrameResources.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Types/FlatMap.h"

#include <functional>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Explicit imports from the Rendering module (CodingStyle: no namespace-scope using-directives in headers).
namespace GameEngine::Engine::Renderer
{
namespace RenderGraph = ::GameEngine::Rendering::RenderGraph;
using ::GameEngine::Rendering::GraphicsPipelineId;
using ::GameEngine::Rendering::IDevice;
using ::GameEngine::Rendering::ViewDesc;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Engine::Renderer
{
class RenderServices;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Engine::Renderer::Pipeline
{

class RenderPipelineInstance;

// ── RenderGraph declaration path ──

// Frame-scope context for IRenderPipelineNode::Declare.
struct PipelineDeclareContext
{
    Engine::Renderer::RenderServices& Services;
    Rendering::RenderGraph::RGFrame& Frame;
    // The pipeline's copy of the frame's views: an add or a release of a view does not move it.
    std::span<const Rendering::ViewDesc> Views;
    float DeltaTimeSeconds = 0.0f;
};

// Per-view declaration scope. Targets arrive as frame-local RGTexture VALUES
// with the pre-pass redirects already applied (MSAA-off color collapse onto
// the pipeline's resolve target); resource refs resolve through the frame
// blackboard. Built fresh per (node, view) each frame — nothing here may be
// stored across frames.
struct ViewDeclare
{
    ViewDeclare(Rendering::RenderGraph::RGFrame& frame, const Rendering::ViewDesc& view,
                Engine::Renderer::RenderServices& services, const char* nodeId)
        : Frame(frame), View(view), Services(services), NodeId(nodeId)
    {
    }

    Rendering::RenderGraph::RGFrame& Frame;
    // Copy of the declaring view: clear config, camera, layer mask, and world id.
    // ViewDeclare owns this copy, so adding or releasing a view in ViewRegistry leaves View valid.
    const Rendering::ViewDesc View;
    Engine::Renderer::RenderServices& Services;
    const char* NodeId = "";

    // Pre-resolved view-target VALUES (redirects applied by the pre-pass).
    Rendering::RenderGraph::RGTexture ViewColor{};
    Rendering::RenderGraph::RGTexture ViewDepth{};         // EFFECTIVE (prepass override published)
    Rendering::RenderGraph::RGTexture ViewResolve{};
    // The MSAA resolve's second output for bloom (Names::View::BloomSampleDelta); invalid = none.
    Rendering::RenderGraph::RGTexture ViewBloomSampleDelta{};
    // One sample: ViewDepth until a DepthResolve node publishes. None under MSAA until a DepthResolve node publishes.
    Rendering::RenderGraph::RGTexture ViewDepthResolved{};
    // Names::View::OccluderDepthResolved, or ViewDepthResolved where nothing published it (no
    // DepthResolve yet, so no non-occluding heads are in the view depth either).
    Rendering::RenderGraph::RGTexture ViewOccluderDepthResolved{};
    bool ResolveFromPipeline = false;
    // THE extent for buffer-size expressions AND dispatch sizing — both must
    // derive from the same numbers (cluster-grid agreement invariant). Under
    // an active internal-resolution split this is the INTERNAL (reduced)
    // extent the world half rasters at.
    uint32_t RenderWidth = 0;
    uint32_t RenderHeight = 0;
    // Display extent of the caller's targets. Equals Render* except under an
    // active split; the crossing (TemporalAA or RenderScaleUpscale) upscales
    // from Render* to Output*.
    uint32_t OutputWidth = 0;
    uint32_t OutputHeight = 0;
    // Split-active only: the caller's display-resolution color/depth (invalid
    // at scale 1.0). See Names::View::OutputColor/OutputDepth.
    Rendering::RenderGraph::RGTexture ViewOutputColor{};
    Rendering::RenderGraph::RGTexture ViewOutputDepth{};
    // True if this pipeline contains a TransmissiveRender node. The world pass only peels glass into
    // the dedicated transmissive pass when one exists; otherwise glass renders inline (env-cube
    // fallback) so it never vanishes on pipelines/previews that lack the node.
    bool PipelineHasTransmissivePass = false;
    // True if this pipeline contains a SortedTransparent node (the relocated drain). The world pass
    // only BUILDS the sorted set — and the opaque peel only drops order-dependent Blend batches —
    // when one exists; otherwise the build is skipped, the set stays inactive, and Blend rides the
    // batched path so it never vanishes on pipelines/previews that lack the node.
    bool PipelineHasSortedTransparentPass = false;

    // Blackboard access. Resolvers return invalid entries for unknown refs;
    // publication overwrites (a node republishing "View.Depth" redirects every
    // LATER node in blueprint order — declaration order is the only ordering).
    Rendering::RenderGraph::RGTexture ResolveTexture(std::string_view ref) const;
    PipelineBufferBindingRG ResolveBuffer(std::string_view ref) const;
    void PublishTexture(std::string_view name, Rendering::RenderGraph::RGTexture t);
    void PublishBuffer(std::string_view name, const PipelineBufferBindingRG& b);
    // Publishes `b` for `viewId`, a view this node draws that runs no pipeline of its own (a planar mirror):
    // that view's passes bind it as they bind a view's own published buffers.
    void PublishBufferForView(Rendering::ViewId viewId, std::string_view name, const PipelineBufferBindingRG& b);
    // Records that `t` holds this view's scene colour stored at its pre-exposure P, for a texture
    // the node creates itself (a temporal history, a scene grab): readers of absolute values, such
    // as the editor's resource capture, then divide it by P. Blueprint textures say so in the
    // render graph ("preExposed").
    void MarkPreExposed(Rendering::RenderGraph::RGTexture t);
    // Whether `t` holds this view's scene colour at its pre-exposure P (declared "preExposed" by
    // the render graph, the view's colour target, or marked by a node), for a node whose own
    // textures hold what another texture holds.
    bool IsPreExposed(Rendering::RenderGraph::RGTexture t) const;

    // Queue a declaration to run AFTER the node loop (terminal overlays that
    // must attach the chain's FINAL output). Drained by Declare before the
    // spine marks outputs.
    void DeferDeclare(
        std::function<void(Rendering::RenderGraph::RGFrame&, RenderPipelineInstance&)> fn) const;

    // Stable framework pass name (same cache the old BuildForView used — MCP
    // and perf-CSV name contracts depend on identical names across the cutover).
    const std::string& PassName(const char* suffix = "") const;

    /// The view's kept resource name `<prefix><view id><suffix>`, built at its first use. The reference stays valid
    /// until the view is released or the blueprint changes. Only a declare that the pipeline made can ask (asserted).
    const std::string& ViewName(std::string_view prefix, std::string_view suffix = {}) const;

    /// The views this graph declares the per-view nodes for this frame, in declaration order: each is
    /// rendered by the pipeline and not paused. A node that does once-per-frame work for every view of
    /// its graph (the CBT terrain's cull) reads them here. Empty outside a pipeline Declare.
    std::span<const Rendering::ViewId> DeclaredViews() const;

  private:
    friend class RenderPipelineInstance;
    RenderPipelineInstance* m_Instance = nullptr;
    uint32_t m_NodeIdx = 0;
};

// What a node knows ahead of the record about a pipeline of the view's next frames.
enum class PipelineNeed : uint8_t
{
    NotNeeded, // The view's state rules the pass out.
    NotKnown,  // The frame decides, for example by its cascades. The request holds no load: a frame that needs
               // the pipeline before its build ends waits for it.
    Needed,    // The pass runs, or one of the variants that are asked for together does.
};

// The scope of IRenderPipelineNode::RequestPipelinesAhead: one view, paused (ViewDesc::worldPaused)
// or live. Built fresh per view for each request.
struct ViewPipelinesAhead
{
    Engine::Renderer::RenderServices& Services;
    const Rendering::ViewDesc& View;
    // The extent at which the view's live frame draws the world (ViewDeclare::RenderWidth and
    // ViewDeclare::RenderHeight).
    uint32_t RenderWidth = 0;
    uint32_t RenderHeight = 0;

    // True when the view's cull reserves its phase-B occlusion slice once the view draws its world: it
    // has a camera, layers once unpaused, an occlusion strategy, and the GPU scene has instances.
    bool ReservesOcclusionSliceOnceUnpaused() const;

    // The format key of a pass whose one attachment is the colour texture `ref`, as the view's live
    // frame declares it: View.Color, View.Resolve or a blueprint texture. Empty for any other ref and
    // for a texture with no declared format.
    std::optional<Rendering::PipelineFormatKey> SingleColorTargetKey(std::string_view ref) const;

    // The format key of a pass that draws into the view's colour and depth targets as the world pass
    // does, after the MSAA-off collapse into the resolve target. Empty for a formatless target.
    std::optional<Rendering::PipelineFormatKey> WorldColorTargetsKey() const;

    // The sample count of the view's depth target as the live frame declares it (View.Depth); 1 without one.
    uint32_t DepthSampleCount() const;

    // Asks the device for the pipeline at the priority of `need`: a needed one holds a load, one that is
    // not known to be needed builds behind all load work. An invalid id asks for nothing.
    void RequestGraphics(Rendering::GraphicsPipelineId id, const Rendering::PipelineFormatKey& key,
                         PipelineNeed need) const;
    void RequestCompute(Rendering::ComputePipelineId id, PipelineNeed need) const;

    // True when the view's live frame published or materialized the buffer `name` in its declare. For a
    // paused view, whose hook runs before its nodes declare: when a pass ahead of the node's writes it.
    bool PublishesBuffer(std::string_view name) const;

    // PublishesBuffer for the texture `name`.
    bool PublishesTexture(std::string_view name) const;

    // Asks for the pipeline of the MSAA colour resolve (Rendering::Passes::AddMsaaColorResolvePassRG) at
    // the key of its targets when the view's live frame can resolve View.Color into View.Resolve.
    void RequestMsaaColorResolvePipeline() const;

  private:
    friend class RenderPipelineInstance;
    ViewPipelinesAhead(Engine::Renderer::RenderServices& services, const Rendering::ViewDesc& view, uint32_t renderWidth,
                       uint32_t renderHeight, const Rendering::RenderGraph::RGFrame& frame, const ViewTargetsRG& targets,
                       const RenderPipelineInstance& instance)
        : Services(services), View(view), RenderWidth(renderWidth), RenderHeight(renderHeight), m_Frame(frame),
          m_Targets(targets), m_Instance(instance)
    {
    }
    const Rendering::RenderGraph::RGFrame& m_Frame;
    const ViewTargetsRG& m_Targets;
    const RenderPipelineInstance& m_Instance;
    // The blueprint index of the pass whose node is asked.
    size_t m_Pass = 0;
};

// Base interface for pipeline nodes (pass generators).
// Nodes should create persistent RenderGraph passes via RenderPipelineInstance helpers
// and avoid per-frame pass recreation.
class IRenderPipelineNode
{
  public:
    virtual ~IRenderPipelineNode() = default;

    virtual const char* GetTypeName() const = 0;

    // Called once when the node is instantiated from a blueprint.
    // `nodeJson` is the full node JSON object serialized as a compact string.
    virtual bool Initialize(std::string nodeId, std::string nodeJson, std::string* outError) = 0;

    // RenderGraph declaration path: declare this frame's passes/resources. The
    // frame-scope hook runs once per frame in blueprint order; DeclareForView
    // runs per active view.
    virtual void Declare(RenderPipelineInstance& /*instance*/, const PipelineDeclareContext& /*ctx*/)
    {
    }
    virtual void DeclareForView(ViewDeclare& /*d*/) {}

    // True for a node whose DeclareForView does work that must land while the view draws no
    // world (uploads, deferred destroys) and draws nothing into the view's targets. Such a node
    // runs for a paused view (ViewDesc::worldPaused) too, and reads only Services, Frame and View.
    virtual bool DeclaresForPausedView() const { return false; }

    // Runs for each paused view of a per-view node every paused frame, and for a live view when its
    // passes change, only on a device that builds requests off the calling thread. The node asks the
    // device (IDevice::Request*Pipeline) for the pipelines its passes bind in the view's next record.
    virtual void RequestPipelinesAhead(const ViewPipelinesAhead& /*ahead*/) {}

    // Whether this node wants PostProcessVolume settings applied to its push
    // constants via shader reflection. Set by "ppOverrides": true in the node JSON.
    bool WantsPPOverrides() const { return m_PPOverrides; }

  protected:
    bool m_PPOverrides = false;
};

using RenderPipelineNodeFactory = std::function<std::unique_ptr<IRenderPipelineNode>()>;

// A reference map whose entries a node writes when its access map marks them
// (ParsePipelineBindingAccess). A Write usage, or an object value (a fill such
// as "uniformWrites"), writes the entry's resource and does not read it.
struct RenderPipelineWriteAccessKeys
{
    // The reference map, for example "buffers".
    std::string RefMapKey;
    // The access maps, in order: the node reads only the first one the pass holds.
    std::vector<std::string> AccessMapKeys;
    // True when the node declares a ReadWrite usage as a write; else as a read only.
    bool ReadWriteWrites = false;
};

// The JSON keys through which a node type references and publishes pipeline
// resources. Blueprint validation resolves every reference against the builtin
// view names, the declared resources and the names passes publish. A type that
// registers no fields gets no reference checks, and the compiler counts it as
// writing every resource name its JSON holds: its writes are unknown.
struct RenderPipelineNodeResourceFields
{
    // Keys whose string value names one resource.
    std::vector<std::string> RefKeys;
    // Keys whose object value maps binding names to resources.
    std::vector<std::string> RefMapKeys;
    // Key whose value must name one of the pass's own "inputs" keys.
    std::string InputKey;
    // {jsonKey, defaultName}: the key's value is published, or defaultName when
    // the key is absent (an empty default publishes only when the key is set).
    std::vector<std::pair<std::string, std::string>> PublishKeys;
    // Names the node publishes regardless of its JSON. Every pass of the type publishes them, so
    // several passes may publish one: the duplicate-publish warning counts each name once per type.
    std::vector<std::string> StaticPublishNames;
    // The reference-map entries the node writes, by their access maps.
    std::vector<RenderPipelineWriteAccessKeys> WriteAccessKeys;
};

// The kind of program a node type draws or dispatches with when a pass names it in "shaderPkg".
enum class RenderPipelineProgramKind : uint8_t
{
    // The compiler checks no program for the type, also when a pass of a project type names one.
    None,
    // A program with a vertex stage and a fragment stage.
    VertexAndFragment,
    // A program with a compute stage.
    Compute,
};

struct RenderPipelineNodeTypeInfo
{
    std::string type;
    RenderPipelineNodeFactory factory;
    bool perView = false;
    RenderPipelineNodeResourceFields ResourceFields;
    // The node declares work the camera depth prepass consumes: a forward
    // producer's prepass head and the buffers it reads, or the upload that
    // producer's compute samples. The pipeline compiler declares such a pass
    // ahead of the first DepthPrepass wherever the blueprint lists it (a
    // Warning when it moves one), since the prepass declares its reads of
    // those buffers when it is declared.
    bool FeedsDepthPrepass = false;
    // The kind of program a pass of the type names in its "shaderPkg". Not None: the pass must name one,
    // and the compiler refuses a program that does not have the stages of this kind.
    RenderPipelineProgramKind ProgramKind = RenderPipelineProgramKind::None;
    // Owning module + load generation (C12, ECS/ModuleRegistration.h): empty
    // for engine/static registrations. The factory callable's code lives in the
    // owning module's image, so the reload reconcile / abort purge / unload
    // quiesce ledger select entries by this stamp like the other stamped
    // registries (components, field tables, schemas, plugins, schedule).
    ECS::ModuleRegistrationStamp Module;
};

class RenderPipelineNodeRegistry
{
  public:
    // First registration of a type wins — except a re-registration from a
    // NEWER load generation of the owning module (a reload replay), which
    // replaces the entry in place so the factory comes from the newest mapped
    // image.
    bool Register(const std::string& type, RenderPipelineNodeFactory factory, bool perView,
                  RenderPipelineNodeResourceFields resourceFields = {}, bool feedsDepthPrepass = false,
                  RenderPipelineProgramKind programKind = RenderPipelineProgramKind::None);
    // The pointer stays valid until the next Register, RetireSupersededModuleNodes or PurgeModuleNodes.
    const RenderPipelineNodeTypeInfo* Find(const std::string& type) const;
    std::vector<std::string> GetRegisteredTypes() const;

    // C12 reload reconcile: drop entries still stamped with an OLDER
    // generation of `moduleId` — types the newest load's replay stopped
    // registering (re-declared types were already re-owned in place by
    // Register). Returns the number retired.
    std::size_t RetireSupersededModuleNodes(std::string_view moduleId, std::uint64_t currentGeneration);

    // C12 module purge: drop entries stamped with exactly
    // {moduleId, generation}, for an aborted load or a module that leaves. An entry a
    // failed load re-owned from an older generation is dropped too (drop over
    // dangle — same trade-off as the component registry's abort purge).
    std::size_t PurgeModuleNodes(std::string_view moduleId, std::uint64_t generation);

    // C12 unload quiesce ledger: entries still attributed to an OLDER
    // generation of `moduleId`. Non-zero blocks unmapping the superseded image
    // (the factory would dispatch into dead code).
    std::size_t CountSupersededModuleNodes(std::string_view moduleId,
                                           std::uint64_t currentGeneration) const;

    // Whether any entry is attributed to `moduleId` (any generation). The
    // reload reconcile uses this to decide if live pipeline instances hold
    // node objects built by this module's factories and must be rebuilt.
    bool HasModuleNodes(std::string_view moduleId) const;

  private:
    FlatMap<std::string, RenderPipelineNodeTypeInfo> m_Types;
};

} // namespace GameEngine::Engine::Renderer::Pipeline

