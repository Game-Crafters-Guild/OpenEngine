#pragma once

// RenderGraph public per-frame layer: typed handles, lambda-scoped pass declaration,
// and the single Execute() driver over the proven core (RGGraph) + pools.
//
//   RGFrame frame(device, &persistentPool, &transientPool, &uploadRing);
//   frame.BeginFrame(frameIndex);
//   RGTexture color = frame.CreateTexture("SceneColor", desc);
//   frame.AddPass("World", Phase,
//       [&](RGPassBuilder& p) { p.AttachColor(0, color, {.Load = RGLoadOp::Clear}); },
//       [=](RGContext& ctx) { /* record draws */ });
//   frame.MarkOutput(color);
//   frame.Execute();
//
// Footguns removed by construction: no enable/disable/invalidate (don't declare
// what shouldn't run), typed RGTexture/RGBuffer (wrong-kind misuse is a compile
// error), split read/write enums, accesses declared inside the owning pass's
// builder, ONE upload ring instead of per-resource perFrame copies. Execute
// lambdas are placement-new'd into the frame arena (never std::function) and
// MUST capture by value — they run after declaration returns.
//
// Single-threaded declaration; command recording (RGContext::Cmd) lands with
// the backend wiring increment (null until then).

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/QueryPool.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrameStamp.h"
#include "Rendering/Core/RenderGraph/RGGraph.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGStateMap.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Core/WitnessSchedule.h"
#include "Types/Color.h"
#include "Types/FunctionRef.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace GameEngine::Rendering::RenderGraph
{

class RGFrame;

// ── Typed frame-local handles (dense per-frame ids underneath) ──────────────
struct RGTexture
{
    RGResourceId Id = kInvalidId;
    bool IsValid() const { return Id != kInvalidId; }
};
struct RGBuffer
{
    RGResourceId Id = kInvalidId;
    bool IsValid() const { return Id != kInvalidId; }
};
// A ray-query acceleration structure (a TLAS slot): ordered and waited on like any
// resource, never transitioned (RGResourceKind::AccelerationStructure).
struct RGAccelerationStructure
{
    RGResourceId Id = kInvalidId;
    bool IsValid() const { return Id != kInvalidId; }
};
struct RGPass
{
    RGPassId Id = kInvalidId;
    bool IsValid() const { return Id != kInvalidId; }
};

// ── Split read/write access enums (read-vs-write misuse = compile error) ────
enum class RGTextureRead : uint8_t
{
    Sampled,        // default (fragment-stage consumer on graphics passes)
    SampledCompute, // sampled by a compute dispatch recorded in a GRAPHICS pass
    SampledVertex,  // sampled from the vertex stage onward (vertex-displacement fields)
    Storage,
    CopySrc
};
enum class RGBufferRead : uint8_t
{
    Storage, // default
    Uniform,
    Indirect,
    Index,
    Vertex,
    CopySrc
};
enum class RGTextureWrite : uint8_t
{
    Storage, // default (attachments go through Attach*)
    CopyDst
};
enum class RGBufferWrite : uint8_t
{
    Storage, // default
    CopyDst
};

// ── Attachment ops ──────────────────────────────────────────────────────────
enum class RGLoadOp : uint8_t
{
    Load,
    Clear,
    DontCare
};
enum class RGStoreOp : uint8_t
{
    Store,
    DontCare,
    // Preserve the contents, write nothing. What a read-only attachment does:
    // Store would be an attachment WRITE the graph's access model never saw
    // (the pass declared a read), and DontCare would discard live contents.
    // Set by AttachDepth for RGDepthAccess::ReadOnly. Never valid on an
    // attachment the pass writes — the write voids the preservation guarantee
    // and the contents become undefined — and every attach helper asserts it.
    None
};
struct RGClearValue
{
    // All zero, alpha too: a color clear that sets no value relies on it.
    ColorLinear Color{0.0f, 0.0f, 0.0f, 0.0f};
    float Depth = ReverseZ::kClearFar;
    uint32_t Stencil = 0;
};
struct RGAttachmentOps
{
    RGLoadOp Load = RGLoadOp::Load;
    RGStoreOp Store = RGStoreOp::Store;
    RGClearValue Clear{};
    // The pass writes every pixel of a one-mip, one-layer color target and loads none. AttachColor
    // then lets the graph cull an earlier write to the target that no pass reads in between.
    bool WritesEveryPixel = false;
};

// Readable at call sites where a bare bool would not be ("what's true?").
enum class RGDepthAccess : uint8_t
{
    ReadWrite, // depth test + write (a Load additionally derives the test's read)
    ReadOnly   // bound read-only (DepthReadOnly layout; pairs with sampling)
};

constexpr uint32_t kMaxColorAttachments = 8;
static_assert(kMaxColorAttachments <= PipelineFormatKey::kMaxColors,
              "the pipeline format key's color array must cover every attachable slot");

// Recorded attachment binding (consumed by the recording increment; exposed for
// tests/MCP).
struct RGAttachmentRec
{
    RGPassId Pass = kInvalidId;
    uint32_t Slot = 0;
    RGResourceId Tex = kInvalidId;
    RGResourceId Resolve = kInvalidId; // MSAA resolve target, if any
    RGAttachmentOps Ops{};
    bool IsDepth = false;
    bool ReadOnly = false; // depth read-only attach
    RGRange Range = RGRange::All();
};

// ── Pass declaration scope ──────────────────────────────────────────────────
class RGPassBuilder
{
  public:
    void Read(RGTexture t, RGTextureRead access = RGTextureRead::Sampled,
              RGRange range = RGRange::All());
    void Read(RGBuffer b, RGBufferRead access = RGBufferRead::Storage);
    void Write(RGTexture t, RGTextureWrite access = RGTextureWrite::Storage,
               RGRange range = RGRange::All());
    void Write(RGBuffer b, RGBufferWrite access = RGBufferWrite::Storage);
    // A pass that traverses the structure with ray queries reads it; the pass
    // that records its build writes it.
    void Read(RGAccelerationStructure as);
    void Write(RGAccelerationStructure as);

    // Each attached texture must state the attachment's usage: RenderTarget for a color or color resolve
    // target, DepthStencil for a depth target. Without it one error names the pass, and
    // the pass is not declared: Compile culls it. An outside import attaches: the graph does not know its usage.
    void AttachColor(uint32_t slot, RGTexture t, const RGAttachmentOps& ops = {},
                     RGRange range = RGRange::All());
    void AttachColorResolve(uint32_t slot, RGTexture msaa, RGTexture resolve,
                            const RGAttachmentOps& ops = {});
    // A ReadOnly attach declares a DepthRead and nothing else, so the recorded
    // store op is forced to RGStoreOp::None whatever `ops.Store` says: a store
    // is an attachment write, and one the graph did not model leaves the next
    // writer's barrier without it in its source scope (WAW on the depth image).
    void AttachDepth(RGTexture t, const RGAttachmentOps& ops = {},
                     RGDepthAccess access = RGDepthAccess::ReadWrite,
                     RGRange range = RGRange::All());

    // Survive cull without an in-graph consumer (output read by the CPU /
    // outside the graph: readback rings, letterbox-style terminal draws).
    void PreventCulling();

    // A compute pass whose GPU work scales with resolution or scene size, or takes 0.2 ms or more, asks for
    // the compute queue. A compute pass that does not ask runs on the graphics queue.
    // See RGGraph::RequestAsyncCompute.
    void RequestAsyncCompute();

    // This pass's exec is self-contained: it sets its own viewport, scissor and binds and
    // takes no state from an earlier pass. When the host connects record workers
    // (RGFrame::SetRecordParallel), the pass records into its own primary command list on a
    // job worker, and the list is submitted at the pass's place in the schedule. Only a raster
    // pass with attachments can record on a worker; every other pass records inline.
    // `draws` is about how many draws the exec records, as the declaration knows it: a pass of fewer
    // than RGFrame::kMinWorkerPassDraws records inline.
    void AllowRecordOnWorker(uint32_t draws);

    /// This frame the pass records only its barriers. An idle pass writes nothing: an import keeps its contents, a
    /// transient is undefined, and no access may write every pixel. The key does not hold it, so idle and due frames
    /// reuse one plan. Decide it at declaration (RGSpreadBake), never from GPU or worker state.
    void Idle();

    /// Reserves this pass's commit of a content key into `b` (RGContext::CommitContentKey). The pass declares its
    /// Write of `b` first, and `b` is an ImportPersistentBuffer import; anything else asserts and reserves nothing.
    void CommitsContentKey(RGBuffer b);

  private:
    friend class RGFrame;
    // False, with one error, when the texture's usage lacks `required`; the pass is then refused.
    bool AcceptsAttachment(RGResourceId texture, TextureUsage required);

    RGFrame* m_Frame = nullptr;
    RGPassId m_Pass = kInvalidId;
};

// ── Execute-time context ────────────────────────────────────────────────────
// Cmd is non-null inside exec lambdas; record draws/dispatches directly on it
// (no forwarding wrappers — the full CommandList surface is the API). Bindless:
// the global descriptor set is bound by pass code AFTER SetPipeline*
// (`Cmd->BindDescriptorSet(set, handle, pipe)`) — binds route through the bind
// point the pipeline established, so compute needs its own bind.
class RGContext
{
  public:
    CommandList* Cmd = nullptr;

    TextureHandle GetTexture(RGTexture t) const;
    BufferHandle GetBuffer(RGBuffer b) const;
    RGPassId CurrentPass() const { return m_Pass; }
    IDevice* GetDevice() const;

    /// A view of one mip of a POOL-IMPORTED texture: every layer, or only `layer` for a pass that declares one.
    /// Ask per use and keep no handle across frames; invalid for a transient or external texture.
    /// The handle dies with the image (a desc-change realloc, an idle age-out); a named layer asserts a view.
    TextureViewHandle GetOrCreatePooledMipView(RGTexture t, uint32_t mip,
                                               uint32_t layer = RGResourcePool::kEveryLayer) const;

    // Pipeline variants keyed by this pass's attachment formats + sample count
    // (the device-owned PipelineCache does the caching; RenderGraph only derives the
    // key — lazily, memoized per pass). Compute variants need no key.
    PipelineFormatKey BuildCurrentFormatKey() const;
    uint32_t GetCurrentSampleCount() const;
    PipelineHandle GetOrCreatePipelineVariant(GraphicsPipelineId id) const;
    PipelineHandle GetOrCreatePipelineVariant(ComputePipelineId id) const;
    // Resolve the variant and bind it (logs and leaves state untouched when the
    // variant can't be built). Bind BEFORE SetConstants — push-constant stage
    // flags come from the bound pipeline's layout.
    void SetPipelineAuto(GraphicsPipelineId id) const;
    void SetPipelineAuto(ComputePipelineId id) const;

    /// Commits the content key of `b` behind the record's write of `b`, for a commit that the pass reserved with
    /// RGPassBuilder::CommitsContentKey (else asserts and does nothing). The pool takes it once the frame executes;
    /// a pass that records no commit leaves the buffer's key as it was. Safe on a record worker: it writes only this
    /// pass's slot.
    void CommitContentKey(RGBuffer b, uint64_t key) const;

    // Starts the producer `scope` (a static name with no dot, as DrawProducerRegistry::ScopeNames holds) up to
    // the next call or the pass end; nullptr ends it. With pipeline statistics on, each scope gets a profiler
    // row (RGFrame::RGScopeTiming); in every other frame the call is one branch and records no command.
    void SetProfilerScope(const char* scope)
    {
        if (m_ProfilerScopesArmed)
            SetArmedProfilerScope(scope);
    }

  private:
    friend class RGFrame;
    void SetArmedProfilerScope(const char* scope);

    RGFrame* m_Frame = nullptr;
    // True while the pass being recorded inline has a statistics query (RGFrame::ArmProfilerScopes).
    bool m_ProfilerScopesArmed = false;
    RGPassId m_Pass = kInvalidId;
    uint32_t m_AttFirst = 0; // this pass's range in RGFrame::m_Attachments
    uint32_t m_AttCount = 0;
    mutable PipelineFormatKey m_CachedKey{};
    mutable bool m_KeyDirty = true;
};

// ── Recording rules (pure; pinned by unit tests) ────────────────────────────
// Minimal queue-valid scope recorded in place of a scope that names another
// queue's stages. Two users, one rule: a cross-queue consumer barrier's SOURCE
// (the producer's stages are not valid masks on the consuming queue; ordering
// and availability come from the submission plan's timeline-semaphore wait),
// and an export barrier's DESTINATION when it records on a non-graphics tail
// (the contract consumer is next frame's graphics sampling, ordered by
// cross-frame sync). Outputs are engine PipelineStageMask/ResourceAccessMask
// bits.
void CrossQueueConsumerSrcScope(RGQueue consumerQueue, uint64_t& outStageMask,
                                uint64_t& outAccessMask);

// Pure core of the pipeline format-key derivation (device-free, unit-testable
// incl. the swapchain fallback the headless harness can't reach). Inputs are
// the pass's attachments with formats already resolved; out-of-range color
// slots are skipped (release-safe — mirrors the old context's clamp). The
// fallback applies ONLY when the pass binds no attachments at all.
struct RGAttachmentKeyInput
{
    uint32_t Slot = 0;
    bool IsDepth = false;
    TextureFormat Format{};
    uint32_t SampleCount = 1;
};
PipelineFormatKey DeriveFormatKey(const RGAttachmentKeyInput* atts, uint32_t count,
                                  TextureFormat swapchainFallback);

// ── Declaration rules (pure; pinned by unit tests) ──────────────────────────
// The backbuffer belongs to the graphics queue. The device owns its present
// choreography: the acquire wait is injected into the first GRAPHICS submit and
// the PRESENT_SRC transition is recorded there, so a pass that declares the
// backbuffer on compute or transfer runs unordered against the acquire — it may
// write an image the presentation engine has not released yet. The
// swapchain-recreate drain likewise reasons about which queues can reference
// swapchain-derived objects. Moving the final blit onto compute therefore means
// moving the acquire wait with it, not just changing the pass's queue.
// Returns the first offending pass, or kInvalidId when the graph is clean
// (including a kInvalidId backbuffer — headless declares none).
RGPassId FindNonGraphicsBackbufferAccess(const RGGraph& graph, RGResourceId backbuffer);

// ── The per-frame graph front end ───────────────────────────────────────────
class RGFrame
{
  public:
    // Transients idle longer than this are evicted; a hidden view's pooled
    // persistents age out after kPersistentMaxIdleFrames (~5 s at 60 fps).
    static constexpr uint64_t kTransientMaxIdleFrames = 8;
    static constexpr uint64_t kPersistentMaxIdleFrames = 300;

    // A pass on a worker costs its submission a job and two more command lists: its own, and the inline list
    // after it. A pass of fewer draws than this records inline for less.
    // Measured in Release on a large scene: 64 saves the frame's thread more than 256, for under 0.03 ms of GPU time.
    static constexpr uint32_t kMinWorkerPassDraws = 64;
    // Fewer worker passes than this in a submission record inline: the calling thread joins the fork, so a
    // worker gains nothing on a lone pass.
    static constexpr uint32_t kMinWorkerPasses = 2;

    // The pools may be SHARED across frame streams (multi-window); the upload
    // ring may NOT — BeginFrame rotates/rewinds it, so each RGFrame needs its
    // own ring or declaration-time allocs get stomped (see RGUploadRing.h).
    RGFrame(IDevice* device, RGResourcePool* persistentPool, RGTransientPool* transientPool,
            RGUploadRing* uploadRing);
    ~RGFrame();
    RGFrame(const RGFrame&) = delete;
    RGFrame& operator=(const RGFrame&) = delete;

    // Logical→physical queue remap. Same-physical runs collapse into one
    // submission recorded and submitted on that physical family; cross-queue
    // semaphores/QFOT scope rewrites only apply across PHYSICAL queues.
    // A new RGFrame is collapsed (kSingleQueueMap): one graphics submission per
    // frame. MakeWindowRGFrame, the editor's and the Player's frame stream, sets
    // kIdentityQueueMap when the device has a separate compute family, unless
    // GE_ASYNC_COMPUTE is off. Tests that pin true-async shapes set identity explicitly.
    void SetPhysicalQueueMap(const uint8_t physicalOfLogical[3]);

    /// True when the frame stream maps compute to a separate queue, even on frames with no compute submission.
    bool AsyncComputeEnabled() const
    {
        return m_PhysicalQueueOf[static_cast<uint8_t>(RGQueue::Compute)] !=
               m_PhysicalQueueOf[static_cast<uint8_t>(RGQueue::Graphics)];
    }

    // All logical queues aliased onto the graphics family (a new RGFrame's map).
    static constexpr uint8_t kSingleQueueMap[3] = {0, 0, 0};
    // True async: each logical queue on its own family (MakeWindowRGFrame's map when compute has a separate family).
    static constexpr uint8_t kIdentityQueueMap[3] = {0, 1, 2};

    void BeginFrame(uint64_t frameIndex);

    // Retires recorded CPU callbacks and every kept compiled plan before their code or owners go (the
    // retirement boundary of a module reload). Caller thread, outside Execute. Waits for submitted work;
    // Execute is inert until passes are declared again. Keeps the frame index, the pools and the ring.
    void DiscardRecordedPasses();

    // Transient (this frame only; realized from the transient pool AFTER cull —
    // a culled pass's resources are never allocated).
    RGTexture CreateTexture(const char* name, const TextureDesc& desc);
    RGBuffer CreateBuffer(const char* name, const BufferDesc& desc);

    // Cross-frame persistence from the pool (history, hi-Z, shadow atlas…),
    // imported at its tracked state, written back after Execute. Names are a
    // global keyspace: namespace per view ("SceneView.TAA.History").
    // Same-frame re-import of one name (same physical) returns the SAME
    // resource id — producer and consumer arms may both import without
    // coordinating. A desc CHANGE mid-frame is a misuse the dedup cannot
    // catch: the pool reallocs, the new physical misses the by-physical
    // scan, and a SECOND id is minted over the new physical (split hazard
    // state). Re-import a name only with the desc it was imported with.
    // The physical may carry more usage than `desc` states: the pool folds in
    // the transfer usage earlier frames derived from their declared copies of
    // this name (the same rule a transient gets in-frame), so an importer
    // never restates a copy in its desc.
    // outNeedsFreshInit (optional) reports that the physical is fresh — first
    // use, desc-change realloc (resize), the usage-widening realloc a copy or
    // RequireTransferUsage triggers, idle age-out of a hidden view, or a device
    // rebuild — so nothing this consumer previously wrote survives in it.
    // Pool memory is never zeroed and is recycled from evicted entries, so a
    // consumer that trusts prior contents (TAA / SSSR history) MUST treat true
    // as "history absent" rather than blending against undefined memory. The
    // arm persists across declared-but-abandoned frames; only an EXECUTED frame
    // that declared MarkPersistentTextureInitialized discharges it.
    RGTexture ImportPersistentTexture(const char* name, const TextureDesc& desc,
                                      bool* outNeedsFreshInit = nullptr);

    // Declare that this frame (re)writes the imported texture's full contents,
    // discharging its freshness arm once the frame actually executes. The
    // texture counterpart of AddBufferZeroInit: history owners call it for the
    // target they write each frame.
    void MarkPersistentTextureInitialized(RGTexture t);

    /// The content key of this frame's ImportPersistentBuffer import: what the buffer holds, as the last pass that
    /// committed a key into it named it (RGPassBuilder::CommitsContentKey, RGContext::CommitContentKey). 0 for a
    /// fresh buffer (first use, realloc, age-out, device rebuild), for an import whose creation failed and for a
    /// resource that is not a pool import.
    uint64_t PersistentBufferContentKey(RGBuffer b) const;

    // Transfer usage the texture's physical must carry beyond what this
    // frame's declared copies derive: for a copy the graph cannot see when the
    // physical is realized — a graph-external consumer capturing this texture
    // in a LATER frame (a pipeline output read back by a screenshot). A
    // transient realizes with it this frame. A pool import's physical already
    // exists by the time anything can call this, so the pool carries the
    // requirement into the texture's next materialization — one realloc,
    // then a stable desc — which is why an output policy states it every
    // frame rather than a capture stating it once. An external import has no
    // pool to carry it and stays as its owner declared it.
    void RequireTransferUsage(RGTexture t, TextureUsage usage);
    // outNeedsZeroInit (optional) reports that the physical is fresh (first use
    // or desc-change realloc) and no EXECUTED frame has zero-filled it yet.
    // Pool memory is never zero-initialized and can be recycled from an
    // evicted entry — a consumer that trusts prior contents (cross-frame
    // history state) must AddBufferZeroInit whenever this reports true. The
    // arm persists across declared-but-abandoned frames; Execute discharges it
    // only for fills that actually recorded.
    RGBuffer ImportPersistentBuffer(const char* name, const BufferDesc& desc,
                                    bool* outNeedsZeroInit = nullptr);

    // Zero-fill of an imported buffer, as a declared CopyDst transfer write.
    // The pool's zero-init primitive: schedule it whenever the import reports
    // needs-zero-init so recycled pool memory can never leak stale contents
    // into a reader; the pool's arm is cleared only when a frame that declared
    // the fill executes. The buffer's usage must include TransferDst; the fill
    // covers the size rounded DOWN to 4 bytes (vkCmdFillBuffer granularity).
    void AddBufferZeroInit(RGBuffer b, const char* passName);

    // Externally-owned physical (swapchain image, UI-owned target). The caller
    // supplies the texture's CURRENT state truthfully. When `format` is Unknown,
    // import queries the device's texture format and stores it on the descriptor.
    // Typed deliberately — a positional mips/layers argument cannot land in the
    // format slot.
    // External imports DEDUP BY PHYSICAL HANDLE within a frame: re-importing
    // the same handle returns the SAME resource (first import's declaration
    // wins; a conflicting redeclaration logs in debug). Two ids for one
    // physical would mean two independent hazard states — a silent race.
    RGTexture ImportExternalTexture(const char* name, TextureHandle handle,
                                    ResourceState currentState,
                                    TextureFormat format = TextureFormat{}, uint32_t mips = 1,
                                    uint32_t layers = 1);
    // Externally-owned buffer (PerFrameWritePool atlas slots, GPUScene
    // buffers, draw-stream slots). Buffers carry no layout; the first touch
    // still gets the cross-frame execution dependency. Same dedup rule.
    // sizeBytes is the physical's size when the caller knows it; the graph
    // never needs it for scheduling, but a reader that does (readback, bounds
    // reporting) has no other way to learn it. Zero = unknown, as before.
    RGBuffer ImportExternalBuffer(const char* name, BufferHandle handle, uint64_t sizeBytes = 0);
    // An external buffer that stands for buffers the graph does not track (the draw stream's ordering
    // sentinel). Its barriers record as global memory barriers, so they also order the untracked buffers.
    // Same dedup rule; one handle is a proxy or a plain import, never both.
    RGBuffer ImportOrderingProxy(const char* name, BufferHandle handle);
    // A backend-owned TLAS slot. Same dedup rule, keyed by the slot, so the
    // builder and every reader that import it land on one resource.
    RGAccelerationStructure ImportAccelerationStructure(const char* name, TlasSlotHandle slot);

    // Import the device's currently-acquired swapchain image and mark it as
    // the frame's output sink. Call between IDevice::BeginFrame (which
    // acquires) and Execute. The DEVICE owns the present choreography — the
    // acquire-binary wait is injected into the first graphics QueueSubmit and
    // Present() records the PRESENT_SRC transition + present-ready signal —
    // so the graph only renders into it. Imported at a discarding state:
    // swapchain content never survives frames, so the first write must Clear
    // or DontCare, never Load. Invalid handle (headless / not acquired)
    // returns an invalid RGTexture and declares nothing.
    RGTexture ImportBackbuffer(const char* name = "Backbuffer");

    // True when t is this frame's imported backbuffer. Output policies that
    // stamp a sampling export layout (MarkOutput at ShaderReadOnly) must skip
    // it — the device presents it and owns its final PRESENT_SRC transition.
    bool IsBackbuffer(RGTexture t) const
    {
        return m_Backbuffer.IsValid() && t.Id == m_Backbuffer.Id;
    }

    // External sinks anchor culling (presented / sampled by the UI / read back).
    void MarkOutput(RGTexture t) { m_Graph.MarkExternal(t.Id); }
    void MarkOutput(RGBuffer b) { m_Graph.MarkExternal(b.Id); }
    // Output with a contractual final layout (replaces the old ExportTexture):
    // one trailing transition after the last access; the pool write-back then
    // carries it, so a UI sampling the pooled physical next frame sees
    // ShaderReadOnly without a graph-external transition.
    void MarkOutput(RGTexture t, RGImageLayout finalLayout)
    {
        m_Graph.MarkExternal(t.Id);
        m_Graph.SetExportLayout(t.Id, finalLayout);
    }

    // Explicit execution-order edge: `after` schedules after `before`. No
    // barrier, no keep-alive — see RGGraph::AddOrderingEdge. For passes whose
    // work has an order the graph can't see from declared accesses (e.g.
    // compute sims with manual barriers feeding a later consumer).
    void AddOrderingEdge(RGPass before, RGPass after)
    {
        m_Graph.AddOrderingEdge(before.Id, after.Id);
    }

    // `count` default-initialized elements in the graph's arena (0 gives an empty span); write each before reading it.
    // The array lives until the graph's next BeginFrame: a pass's execute closure may capture the span by value, and
    // nothing holds it across frames. The arena runs no destructor.
    template <class T>
        requires std::is_trivially_destructible_v<T>
    std::span<T> AllocateArrayForOverwrite(size_t count)
    {
        return m_Graph.Arena().AllocateArrayForOverwrite<T>(count);
    }

    // CPU-written per-frame data: sub-allocate from the single upload ring.
    RGUploadRing::Alloc AllocUpload(uint64_t size, uint64_t align = 256)
    {
        return m_UploadRing->Allocate(size, align);
    }
    template <class T>
    struct TypedUpload
    {
        T* Ptr = nullptr;
        BufferHandle Buffer{};
        uint64_t Offset = 0;
        bool Valid() const { return Ptr != nullptr; }
    };
    template <class T>
    TypedUpload<T> AllocUpload()
    {
        static_assert(std::is_trivially_copyable_v<T>, "upload data must be trivially copyable");
        const RGUploadRing::Alloc a = m_UploadRing->Allocate(sizeof(T), alignof(T) > 256 ? alignof(T) : 256);
        return TypedUpload<T>{static_cast<T*>(a.Ptr), a.Buffer, a.Offset};
    }

    // Declare a pass. `setup` runs IMMEDIATELY (by-ref captures fine); `exec`
    // is stored — placement-new'd into the frame arena — and runs inside
    // Execute() in scheduled order. `exec` MUST capture by value.
    template <class SetupFn, class ExecFn>
    RGPass AddPass(const char* name, int32_t phase, SetupFn&& setup, ExecFn&& exec)
    {
        return AddPassImpl(name, phase, RGQueue::Graphics, std::forward<SetupFn>(setup),
                           std::forward<ExecFn>(exec));
    }
    // A compute pass runs on the compute queue only when it asks for it (RGPassBuilder::RequestAsyncCompute)
    // and graphics work runs beside it; else it runs on graphics.
    template <class SetupFn, class ExecFn>
    RGPass AddComputePass(const char* name, int32_t phase, SetupFn&& setup, ExecFn&& exec)
    {
        return AddPassImpl(name, phase, RGQueue::Compute, std::forward<SetupFn>(setup),
                           std::forward<ExecFn>(exec));
    }

    // cull → schedule → realize → barriers → submission plan → pass lambdas → pool write-back and
    // maintenance. A declaration equal to a kept one skips cull, schedule, barriers and the submission
    // structure, and binds this frame's physicals and timeline values to the kept plan.
    void Execute();

    // DebugFast only: the reused frames that the RGFrame's WitnessSchedule names compile again and assert,
    // naming the first pass that differs from the kept plan. SetPlanWitnessEveryFrame(true) checks every
    // reused frame (tests).
    void SetPlanWitnessEveryFrame(bool everyFrame) { m_PlanWitnessEveryFrame = everyFrame; }

    // The fork-join that records the AllowRecordOnWorker passes of one submission on job workers.
    // It runs body(i) for every i in [0, count), each on one thread, and joins before it returns.
    // The body lives only until then: keep no copy. Type-erased so that this module does not depend
    // on the job system (the engine's ConnectRecordWorkers sets it). Unset: every pass records
    // inline. A device without RenderingDeviceCapabilities::supportsPassRecordingOnWorkers and a
    // frame with pipeline statistics on also record every pass inline. A throw of a body leaves
    // Execute, so the hook rethrows it on the calling thread after the join.
    using RecordParallelFn = std::function<void(uint32_t count, FunctionRef<void(uint32_t)> body)>;
    void SetRecordParallel(RecordParallelFn fn) { m_RecordParallel = std::move(fn); }

    // Drain THIS graph's submitted GPU work (waits its queue timelines to the
    // last signaled values). For engine-owned external texture re-spec — NOT
    // device-wide WaitForIdle (MoltenVK multi-window drawable recycling).
    void WaitForPendingWork();

    // Completion token for this graph's last submitted work on `queue`
    // (replaces the old GetSubmissionToken — readback consumers poll
    // QueryGpuSyncToken or block WaitGpuSyncToken; no device stall).
    // Invalid when nothing has been submitted there, which reads as
    // GpuSyncStatus::Unknown — never as completion.
    IDevice::GpuSyncToken SubmissionToken(RGQueue queue = RGQueue::Graphics) const;

    // Recording statistics for the last Execute() (tests + MCP).
    struct FrameStats
    {
        // CompiledPlans is 1 when Execute compiled; PlanReuses is 1 when it reused a kept plan (a DebugFast
        // witness frame compiles too, and counts as a reuse). On a reuse, CompileMs is the lookup and restore,
        // and ScheduleMs and GenerateBarriersMs are 0. RetainedPlanBytes is the kept plans' CPU memory.
        uint32_t CompiledPlans = 0;
        uint32_t PlanReuses = 0;
        uint64_t RetainedPlanBytes = 0;
        uint32_t SubmissionsMade = 0;
        uint32_t BarrierBatchesEmitted = 0;
        uint32_t BarriersEmitted = 0;
        uint32_t BarriersHoisted = 0; // BottomOfPipe-sourced, batched once at submission front
        uint32_t RenderPassesBegun = 0;
        uint32_t IdlePasses = 0;   // passes that recorded only their barriers (RGPassBuilder::Idle)
        uint32_t WorkerPasses = 0; // passes recorded through the fork-join, including work by the calling thread

        // A2 STEP-0 render-thread CPU brackets, wall-ms for the last Execute()
        // (reset with the rest of FrameStats in BeginFrame). The RG phases are
        // the pre-record serial floor; QueueSubmit + BarrierEmit are the record
        // floor A2.4 cannot remove (neither lands in RGPassTiming::CpuMs, which
        // times only the per-pass exec interior). get_render_stats stitches
        // these with the RenderServices sort/bucketer brackets + extraction.
        double CompileMs = 0.0;            // RGGraph::Compile (cull + resource lifetime), or the plan reuse
        double ScheduleMs = 0.0;           // RGGraph::Schedule
        double GenerateBarriersMs = 0.0;   // RGGraph::GenerateBarriers (barrier COMPUTE)
        double BuildSubmissionPlanMs = 0.0; // RGGraph::BuildSubmissionPlan
        double RecordAndSubmitMs = 0.0; // wall time including workers, barriers and queue submission
        double QueueSubmitMs = 0.0;        // Σ IDevice::QueueSubmit across submissions
        double BarrierEmitMs = 0.0;        // Σ vkCmd*Barrier recording (hoist + per-pass + export)
    };
    const FrameStats& Stats() const { return m_Stats; }

    // Why a pass row has, or has no, pipeline-statistics counters.
    enum class RGPassStatisticsState : uint8_t
    {
        Off,           // the counters were not on when the pass was recorded
        Measured,      // RGPassTiming::Statistics holds the pass's counters
        Unsupported,   // the device has no pipeline-statistics queries
        NotGraphicsQueue, // the pass ran on a queue without graphics
        QueriesUsedUp, // the frame's pipeline-statistics queries were all taken
        NotReady       // the query had no result when the frame slot returned
    };

    // Per-pass GPU profiling. Results resolve when the device frame slot returns, FramesInFlight frames later.
    // Call RGFrame::BeginFrame after IDevice::BeginFrame: the query pool reads the slot's results there.
    // A wrong order gives ReadFailures and NotReady counters, never a stall.
    struct RGPassTiming
    {
        // Row names are stable identifiers that scripts read: the pass name; a scope row (RGScopeTiming) is
        // "<pass name>.<scope name>" with a PascalCase scope name and no dot, e.g. "RenderEntities[Scene View#2].Grass".
        // Copied at write time: graph names reset every frame, and results resolve FramesInFlight frames later.
        char Name[64] = {};
        // The per-frame dense RGPassId — stable ONLY within its frame (joins
        // against same-frame pass data; cross-frame consumers key on Name).
        uint32_t PassId = kInvalidId;
        int32_t Phase = 0;
        // The queue that ran the pass: the physical queue of its submission. It can differ from the
        // declared queue (RGGraph::PassQueue): PlaceQueues moves a compute run to graphics, and a map
        // without a separate compute queue runs every pass on graphics.
        RGQueue Queue = RGQueue::Graphics;
        double CpuMs = 0.0; // record-side wall time of the pass bracket
        // GPU wall time from the pass's first command to its last, 0 until resolved or on a read failure. It can
        // hold work that another queue runs at the same time, so it is not the pass's own cost. Under EncoderSpan
        // (TimingSemantics()) it is an upper bound that other passes can share; per-pass values do not sum.
        double GpuSpanMs = 0.0;
        uint32_t BeginQuery = ~0u;
        uint32_t EndQuery = ~0u;
        // The GPU work units the two timestamps were sampled at. Passes with
        // an equal pair read one measurement (SpanShared). Both
        // IQueryPool::kInvalidTimestampUnit under PipelinePoint semantics.
        uint32_t BeginUnit = IQueryPool::kInvalidTimestampUnit;
        uint32_t EndUnit = IQueryPool::kInvalidTimestampUnit;
        // This span is the same measurement as another pass's this frame.
        bool SpanShared = false;
        // Pipeline-statistics query of the pass bracket (~0u when none was begun).
        uint32_t StatisticsQuery = ~0u;
        RGPassStatisticsState StatisticsState = RGPassStatisticsState::Off;
        PipelineStatistics Statistics;
        // This pass's span is the one counted in
        // RGProfilingResolveStats::DistinctSpanGpuMs. Summing GpuSpanMs over
        // the passes with this set is the ONLY correct way for a consumer to
        // total a frame: the fold in ResolveProfiling is the single source of
        // that decision, so a second de-duplication rule cannot disagree with
        // the payload's total.
        bool SpanCounted = false;
        // False when this pass ran on a queue family that cannot write timestamps.
        bool QueueSupportsTimestamps = true;
    };
    // The draws of one producer inside one pass, in a frame with pipeline statistics on. The
    // pass row's counters include the scope's counters. A scope span is not counted in
    // RGProfilingResolveStats: its pass span holds it.
    struct RGScopeTiming
    {
        static constexpr uint32_t kNameCapacity = 96;
        char Name[kNameCapacity] = {}; // "<pass name>.<scope name>"
        uint32_t PassRow = ~0u;        // index of the pass row in RGProfilingSnapshot::Passes
        double CpuMs = 0.0;
        // Sum over the scope's command ranges in the pass. Like a pass span, it is GPU wall time and can
        // hold work that another queue runs at the same time.
        double GpuSpanMs = 0.0;
        uint32_t BeginQuery = ~0u;
        uint32_t EndQuery = ~0u;
        uint32_t StatisticsQuery = ~0u;
        RGPassStatisticsState StatisticsState = RGPassStatisticsState::Off;
        PipelineStatistics Statistics;
    };
    // Why a feature did not declare a pass that it declares in other frames.
    enum class RGSkippedPassState : uint8_t
    {
        Cached,      // the pass's target still holds the content from an earlier frame
        Deferred,    // the frame's budget moved the pass to a later frame
        MissingInput // an input of the pass (an imported target, the frame's data) was not there this frame
    };
    // A pass row with a state and no span or counters (RGFrame::NoteSkippedPass).
    struct RGSkippedPass
    {
        char Name[sizeof(RGPassTiming::Name)] = {};
        RGSkippedPassState State = RGSkippedPassState::Cached;
    };
    struct RGProfilingResolveStats
    {
        uint32_t InvalidQueryIndices = 0; // pool cap exceeded at write time
        uint32_t ReadFailures = 0;        // result unavailable at resolve
        // Raw timestamp pairs where end < begin when the backend has no span-tick
        // accounting of its own. Discarded.
        uint32_t NonMonotonic = 0;
        uint32_t ResolvedPasses = 0;
        // Passes whose span duplicates a measurement another pass already
        // reported, so ResolvedPasses - SharedSpanPasses == distinct spans.
        // (RGPassTiming::SpanShared flags every member of such a group,
        // including the one counted here.)
        uint32_t SharedSpanPasses = 0;
        // Σ over DISTINCT measurements, not over passes — a shared span counts
        // once. Under EncoderSpan the distinct spans still overlap each other on
        // the GPU, so this is an upper bound on the frame's GPU cost, never a
        // busy total.
        double DistinctSpanGpuMs = 0.0;
        // FrameIndex() of the frame that recorded these passes. A resolve of an empty slot keeps the
        // last stats, so a reader that takes each frame once compares this value. Profiling off
        // resets it to 0.
        uint64_t Frame = 0;
    };
    // CONSTRAINT: one profiled RGFrame per device frame stream. The pending
    // ring keys on the GLOBAL device frame index, which multi-window editors
    // advance once per window — a second profiled graph (or window) on the
    // same device cross-attributes/loses timings. Inherited from the old
    // graph verbatim; the real fix (the pool exposing per-collection
    // generations) is a 2c-6/2e device-layer item.
    void SetProfilingEnabled(bool enabled); // forced off when GE_ENABLE_GPU_PROFILING=0
    bool ProfilingEnabled() const { return m_ProfilingEnabled; }
    // Per-pass pipeline-statistics counters on the profiled rows; off by default. A frame
    // with them on records every pass inline, so it is not a timing frame. They need
    // profiling on, and disabling profiling turns them off.
    void SetPipelineStatisticsEnabled(bool enabled); // forced off when GE_ENABLE_GPU_PROFILING=0
    bool PipelineStatisticsEnabled() const { return m_PipelineStatisticsEnabled; }
    // False when the device's query pool cannot record pipeline statistics.
    bool PipelineStatisticsSupported() const;
    // What a GpuSpanMs interval measures on this device. A property of the
    // device's query pool, so it is the same answer before the first resolve
    // and while disarmed.
    TimestampSemantics TimingSemantics() const;
    // The resolve stats alone, for a per-frame reader (dynamic resolution) that needs no rows.
    RGProfilingResolveStats LastResolveStats() const;
    // The pass rows, the scope rows, the skipped passes and the resolve stats of one resolved
    // frame, copied in one lock (readers on other threads).
    struct RGProfilingSnapshot
    {
        std::vector<RGPassTiming> Passes; // in scheduled submission order (the order passes ran)
        std::vector<RGScopeTiming> Scopes; // in record order; each pass's scopes are contiguous
        std::vector<RGSkippedPass> Skipped; // in declare order
        RGProfilingResolveStats ResolveStats; // ResolveStats.Frame is the frame that recorded the rows
    };
    RGProfilingSnapshot LastFrameProfiling() const;
    // A feature that skips a pass this frame names it, so the profiled frame reports the pass
    // with its state. Call at declaration. With profiling off the call records nothing.
    void NoteSkippedPass(const char* name, RGSkippedPassState state);
    // GPU timestamp resolve for one pending slot. `qp` may be null: browser
    // WebGPU has no encoder writeTimestamp, so CPU-only rows keep GpuSpanMs = 0
    // and expected ~0u query indices are not counted as InvalidQueryIndices
    // (that stat is "pool cap exceeded at write time"). DRS ignores samples
    // unless ResolvedPasses > 0, so CPU-only must not fake a GPU sample.
    // Not static: the work-unit fold uses the m_ScratchSpan* members.
    RGProfilingResolveStats ResolvePassGpuTimestamps(std::vector<RGPassTiming>& pend,
                                                     IQueryPool* qp);

    // Introspection (tests + MCP).
    IDevice* Device() const { return m_Device; }
    const RGGraph& Graph() const { return m_Graph; }
    // Resolve a resource declared this frame by its exact name, KIND-CHECKED:
    // a name that names a buffer never returns a valid RGTexture (and vice
    // versa), so a caller cannot mint a typed handle over the wrong kind — the
    // silent type confusion the typed handles exist to prevent. Invalid when
    // the name was not declared this frame. Names are not unique by
    // construction (per-view namespacing is a convention, not a rule); the
    // FIRST declaration wins, and a caller that must disambiguate enumerates
    // Graph() itself. Linear scan — declaration-scope diagnostics only, never
    // a per-pass path.
    RGTexture FindTexture(const char* name) const;
    RGBuffer FindBuffer(const char* name) const;
    // The index passed to the last BeginFrame. RGFrame pointers are stream
    // identity but frames are re-begun every app frame (and mid-app-frame by
    // passive RenderSingle paths) — callers caching per-frame state must key
    // on (RGFrame*, FrameIndex) so a stale incarnation never validates.
    uint64_t FrameIndex() const { return m_FrameIndex; }
    // How many times this frame stream has been executed with at least one
    // live pass — recorded and submitted — since construction. Declare-side
    // state that may only become a later frame's history once its own frame
    // was submitted (the per-view temporal sample) stamps this when it stores
    // and compares on its next declare: a value that has not moved means the
    // frame it stored in was declared and then abandoned before Execute, or
    // every pass of it was culled, and nothing it described reached a pixel.
    uint64_t SubmittedFrameCount() const { return m_SubmittedFrameCount; }
    const std::vector<RGAttachmentRec>& Attachments() const { return m_Attachments; }
    // True when pass `p` of this frame's declaration is idle (RGPassBuilder::Idle).
    bool IsPassIdle(RGPassId p) const { return p < m_PassIdle.size() && m_PassIdle[p] != 0; }
    // The exact RenderPassDesc the recording loop hands the backend for a
    // contiguous attachment range — the RECORDING-level test seam (the
    // declaration-level Attachments() recs cannot prove a sub-range view
    // actually reaches the device; the per-layer cascade contract depends
    // on it).
    void BuildRenderPassDesc(uint32_t attFirst, uint32_t attCount, RenderPassDesc& out) const;
    TextureHandle PhysicalTexture(RGTexture t) const
    {
        return TextureHandle(PhysicalOf(t.Id));
    }
    BufferHandle PhysicalBuffer(RGBuffer b) const { return BufferHandle(PhysicalOf(b.Id)); }

  private:
    void ResetRecording();
    // Reuses the kept plan of an equal declaration and returns true, or compiles nothing and returns
    // false. Sets PlanReuses and says whether this frame is a witness frame.
    bool ReusePlan(bool& outWitness);
    // Keeps a fresh plan, or compares a witness frame's compile with the reused plan.
    void KeepOrCheckPlan(bool reused);
    bool m_PlanWitnessEveryFrame = false;
    WitnessSchedule m_PlanWitness{WitnessSchedule::NextSeed()};
    friend class RGPassBuilder;
    friend class RGContext;
    friend struct RGFrameTestAccess;

    template <class SetupFn, class ExecFn>
    RGPass AddPassImpl(const char* name, int32_t phase, RGQueue queue, SetupFn&& setup,
                       ExecFn&& exec)
    {
        RGPassDesc d;
        d.Name = name;
        d.Phase = phase;
        d.Queue = queue;
        const RGPassId id = m_Graph.AddPass(d);
        RGPassBuilder b;
        b.m_Frame = this;
        b.m_Pass = id;
        m_DeclaringPassRefused = false;
        setup(b);
        if (m_DeclaringPassRefused)
            DiscardRefusedPass(id);
        // Decision (b): templated placement-new into the frame arena — the
        // concrete closure type, never std::function (no per-pass heap).
        using F = std::decay_t<ExecFn>;
        F* fn = m_Graph.Arena().New<F>(std::forward<ExecFn>(exec));
        m_Exec.push_back(ExecThunk{&InvokeThunk<F>, fn});
        return RGPass{id};
    }

    template <class F>
    static void InvokeThunk(void* fn, RGContext& ctx)
    {
        (*static_cast<F*>(fn))(ctx);
    }

    // Removes what a refused pass declared, so Compile culls it and its execute step never runs.
    void DiscardRefusedPass(RGPassId pass);
    // Set by RGPassBuilder when an attach of the pass in setup is refused.
    bool m_DeclaringPassRefused = false;

    uint64_t PhysicalOf(RGResourceId id) const
    {
        // Loud in release too: a transient queried before Execute's
        // realization (or a culled/stale id) returns a null handle with an
        // error log instead of silently handing out garbage. Imports and
        // pool resources have physicals from declaration; TRANSIENTS only
        // after Execute realizes them.
        if (id >= m_HasPhysical.size() || !m_HasPhysical[id])
            return MissingPhysical(id);
        return m_Physical[id];
    }
    void SetPhysical(RGResourceId id, uint64_t raw)
    {
        if (m_Physical.size() <= id)
        {
            m_Physical.resize(id + 1, 0);
            m_HasPhysical.resize(id + 1, 0);
        }
        m_Graph.SetCrossFramePhysical(id, raw);
        m_Physical[id] = raw;
        m_HasPhysical[id] = 1;
    }
    // False for a pool import whose creation failed: its handle is null, and the pool keeps the entry of the old
    // physical, which this frame does not touch. So Execute writes nothing of it back.
    bool HasPhysicalHandle(RGResourceId id) const { return id < m_Physical.size() && m_Physical[id] != 0; }
    // Cold error path for PhysicalOf (asserts in debug, logs in release).
    uint64_t MissingPhysical(RGResourceId id) const;

    struct ExecThunk
    {
        void (*Invoke)(void*, RGContext&);
        void* Fn;
    };
    struct PendingTex
    {
        RGResourceId Id;
        TextureDesc Desc;
    };
    struct PendingBuf
    {
        RGResourceId Id;
        BufferDesc Desc;
    };
    struct RequiredTransferUsage
    {
        RGResourceId Id;
        uint32_t Usage;
    };
    struct ImportRec
    {
        RGResourceId Id;
        RGResourceKind Kind;
        bool PoolBacked; // false = external (no write-back)
    };
    // Dedup scan by physical handle within one kind (linear — imports are few
    // per frame). One physical = one resource = one hazard state.
    const ImportRec* FindImport(uint64_t physical, RGResourceKind kind) const;
    // The shared body of ImportExternalBuffer and ImportOrderingProxy.
    RGBuffer ImportBuffer(const char* name, BufferHandle handle, uint64_t sizeBytes, bool orderingProxy);

    // ── Command recording / submission (RGRecord.cpp) ──
    void RecordAndSubmit();
    CommandList* GetOrCreateCommandList(uint8_t physicalQueue);
    void EnsureTimeline(uint8_t physicalQueue);
    void ResolveProfiling(); // drains the returning slot's pending timings (RGRecord.cpp)
    // Begins the pass's pipeline-statistics query when the device and the queue allow one.
    void BeginPassStatistics(IQueryPool& queryPool, CommandList* commandList, uint8_t physicalQueue, RGPassTiming& timing);
    // Profiler scopes of the pass being recorded inline (RGContext::SetProfilerScope). Vulkan
    // allows one active pipeline-statistics query, so a scope ends the pass's query and the pass
    // continues in a new segment query when the scope ends.
    void ArmProfilerScopes(IQueryPool& queryPool, CommandList* commandList, uint32_t passRow);
    void SetProfilerScope(const char* scope, const CommandList* commandList);
    void FinishProfilerScopes();
    void CloseProfilerScope();
    void ResolveProfilerScopes(IQueryPool* qp);

    // Record on workers (RGRecord.cpp). MarkRecordOnWorker is the RGPassBuilder::AllowRecordOnWorker
    // seam. A submission's worker passes record before the frame thread records the submission
    // and are submitted with it, so a destroy during their recording still retires against the
    // submission that reads it (VulkanDevice deferred-destroy tags).
    void MarkRecordOnWorker(RGPassId p, uint32_t draws);
    bool MayRecordOnWorker(RGPassId p) const
    {
        return p < m_PassRecordsOnWorker.size() && m_PassRecordsOnWorker[p] != 0;
    }
    // The RGPassBuilder::Idle seam.
    void MarkIdle(RGPassId p);
    // Fills m_ScratchWorkerPasses with the submission's passes that record on a worker and
    // returns their count; 0 when the submission records inline.
    uint32_t CollectWorkerPasses(const RGSubmission& sub);
    // Pushes the profiling rows of the submission's passes in scheduled order and reserves their
    // timestamps, so the indices are the ones that inline recording would write.
    void ReservePassRows(const RGSubmission& sub, IQueryPool* queryPool, bool queueHasTimestamps,
                         CommandList* familyOf);
    // Records worker pass `index` of m_ScratchWorkerPasses into its own command list. Runs on a
    // job worker.
    void RecordWorkerPass(uint32_t index, uint8_t physicalQueue, IQueryPool* queryPool);
    // Notes the layouts that a pass's color and resolve attachments are in when it begins `desc`.
    void NoteAttachmentLayouts(uint32_t attFirst, uint32_t attCount, const RenderPassDesc& desc,
                               std::vector<ResourceBarrier>& out) const;
    // Begins inline list `segment` (1 or more) of a submission, the list after a worker pass. It
    // continues the layout record of `previous`, the inline list before it.
    CommandList* BeginInlineSegment(uint8_t physicalQueue, uint32_t segment, const CommandList& previous);
    // Records the pass barriers in m_ScratchPassBarriers and notes m_ScratchRelocatedBarriers.
    void RecordPassBarriers(CommandList& commands);

    IDevice* m_Device = nullptr;
    RGResourcePool* m_PersistentPool = nullptr;
    RGTransientPool* m_TransientPool = nullptr;
    RGUploadRing* m_UploadRing = nullptr;
    uint64_t m_FrameIndex = 0;
    uint64_t m_SubmittedFrameCount = 0;

    RGGraph m_Graph;
    std::vector<ExecThunk> m_Exec; // indexed by pass id
    std::vector<PendingTex> m_PendingTex;
    std::vector<PendingBuf> m_PendingBuf;
    std::vector<ImportRec> m_Imports;
    // Pool buffers whose zero-fill pass this frame declared; Execute clears
    // their pool arm (MarkBufferZeroFilled) — an abandoned frame leaves the
    // arm set so the next importer re-schedules the fill.
    std::vector<RGResourceId> m_ZeroInitBufferIds;
    std::vector<RGResourceId> m_InitializedTextureIds;
    // One slot for each commit a pass reserved (RGPassBuilder::CommitsContentKey). Appended only at the declare,
    // so a record writes its own slot with no lock; Execute hands each committed key to the pool by the
    // zero-fill's rule. BeginFrame clears it and keeps its capacity.
    struct ContentKeySlot
    {
        RGPassId Pass = kInvalidId;
        RGResourceId Buffer = kInvalidId;
        uint64_t Key = 0;
        bool Committed = false;
    };
    std::vector<ContentKeySlot> m_ContentKeySlots;
    // True for this frame's ImportPersistentBuffer import of `id`.
    bool IsPersistentBufferImport(RGResourceId id) const;
    // RequireTransferUsage's statements for this frame, joined to the derived
    // transfer usage at Execute: transients realize with it, pool imports
    // carry it to their next materialization.
    std::vector<RequiredTransferUsage> m_RequiredTransferUsage;
    std::vector<RGAttachmentRec> m_Attachments;
    std::vector<uint64_t> m_Physical; // raw device handle per resource id
    std::vector<uint8_t> m_HasPhysical;
    RGTexture m_Backbuffer{}; // this frame's ImportBackbuffer result (IsBackbuffer)

    // The value each physical queue's timeline has signaled so far (0 before its first submit).
    void ReadCompletedTimelineValues(uint64_t (&outValues)[kQueueCount]) const;

    // Recording state (persistent CLs per logical queue; Begin() re-acquires a
    // fresh buffer per submission) + per-physical-queue timeline semaphores.
    std::unique_ptr<CommandList> m_CmdLists[kQueueCount];
    // Device rebuild generation this frame's cross-frame GPU state (cached command
    // lists + the persistent resource pool) was last valid under (Q6 slice 4). A
    // mismatch in BeginFrame means an in-place rebuild freed the command pools and
    // every pooled texture/buffer; both caches are dropped so fresh resources bind
    // to the rebuilt device.
    uint64_t m_DeviceRebuildGen = 0;
    SemaphoreHandle m_QueueTimelines[kQueueCount]{};
    bool m_TimelineCreated[kQueueCount] = {false, false, false};
    uint64_t m_LastSignaled[kQueueCount] = {0, 0, 0}; // per physical queue (WaitForPendingWork)
    uint8_t m_PhysicalQueueOf[3] = {0, 0, 0}; // kSingleQueueMap until SetPhysicalQueueMap
    FrameStats m_Stats;
    // Profiling state. m_ProfilingCurrent is record-thread-only; pending slots
    // are keyed by the DEVICE frame index (the query pool's latency ring);
    // latest/stats are published under the mutex for cross-thread readers.
    bool m_ProfilingEnabled = false;
    bool m_PipelineStatisticsEnabled = false;
    // A pass's pipeline-statistics query that began after one of its scopes ended.
    struct RGStatisticsSegment
    {
        uint32_t PassRow = ~0u;
        uint32_t Query = ~0u; // ~0u when the frame's queries were used up
    };
    struct RGProfilingPending
    {
        std::vector<RGPassTiming> Passes;
        std::vector<RGScopeTiming> Scopes;
        std::vector<RGStatisticsSegment> Segments;
        std::vector<RGSkippedPass> Skipped;
        uint64_t Frame = 0; // FrameIndex() of the frame that recorded the rows
    };
    void AddProfilerRemainderRows(RGProfilingPending& pending);
    // The scope state of the pass being recorded. Armed only for an inline pass with a
    // statistics query. A frame with statistics on records every pass inline, so no worker writes it.
    struct RGScopeRecordState
    {
        bool Armed = false;
        IQueryPool* QueryPool = nullptr;
        CommandList* Commands = nullptr;
        uint32_t PassRow = ~0u;
        uint32_t SegmentQuery = ~0u; // the pass's open statistics query
        const char* OpenScope = nullptr;
        std::chrono::steady_clock::time_point OpenScopeCpuBegin{};
    };
    std::vector<RGPassTiming> m_ProfilingCurrent;
    std::vector<RGScopeTiming> m_ProfilingScopesCurrent;
    std::vector<RGStatisticsSegment> m_ProfilingSegmentsCurrent;
    std::vector<RGSkippedPass> m_ProfilingSkippedCurrent; // written at declaration
    RGScopeRecordState m_ScopeRecord;
    std::vector<RGProfilingPending> m_ProfilingPendingBySlot;
    std::vector<RGPassTiming> m_ProfilingLatest;
    std::vector<RGScopeTiming> m_ProfilingScopesLatest;
    std::vector<RGSkippedPass> m_ProfilingSkippedLatest;
    RGProfilingResolveStats m_LastResolveStats;
    bool m_LoggedFirstGpuResolve = false;
    // Work-unit ranges already counted this resolve, and the widest-first visit
    // order over them (keeps the fold allocation-free).
    std::vector<uint64_t> m_ScratchSpanUnits;
    std::vector<uint32_t> m_ScratchSpanOrder;
    mutable std::mutex m_ProfilingMutex;
    // Recording scratch (capacity retained across frames).
    std::vector<ResourceBarrier> m_ScratchHoist;
    std::vector<ResourceBarrier> m_ScratchPassBarriers;
    std::vector<ResourceBarrier> m_ScratchRelocatedBarriers; // this pass's, placed on another submission
    std::vector<std::pair<uint32_t, uint32_t>> m_ScratchAttRange; // per pass (first,count)
    std::vector<const RGBarrierBatch*> m_ScratchBatchOfSched;
    std::vector<CommandList*> m_ScratchSubmitLists;
    std::vector<std::pair<SemaphoreHandle, uint64_t>> m_ScratchWaits;
    std::vector<std::pair<SemaphoreHandle, uint64_t>> m_ScratchSignals;
    // Transfer usage each resource's physical must carry, indexed by resource id (Execute).
    std::vector<uint32_t> m_ScratchTransferUsage;
    // Per pass id: 1 when the pass declares an indirect read (sets RenderPassDesc::mayDrawIndirectCount).
    std::vector<uint8_t> m_ScratchPassReadsIndirect;

    // ── Record on workers ──
    // Set by the host; empty: every pass records inline.
    RecordParallelFn m_RecordParallel;
    uint32_t m_MinWorkerPassDraws = kMinWorkerPassDraws;
    uint32_t m_MinWorkerPasses = kMinWorkerPasses;
    // Per pass id: 1 when the pass may record on a worker (AllowRecordOnWorker; reset each frame).
    std::vector<uint8_t> m_PassRecordsOnWorker;
    // Per pass id: 1 when the pass is idle this frame (RGPassBuilder::Idle; reset each frame).
    std::vector<uint8_t> m_PassIdle;
    // A pass of the current submission that records on a worker.
    struct RGWorkerPass
    {
        RGPassId Pass = kInvalidId;
        uint32_t Row = ~0u; // its m_ProfilingCurrent row; ~0u when profiling is off
    };
    std::vector<RGWorkerPass> m_ScratchWorkerPasses;
    // Per pass id: 1 when the pass records on a worker in the current submission.
    std::vector<uint8_t> m_ScratchRecordsOnWorker;
    // One per worker pass of a submission, kept across submissions and frames. Any thread can
    // record a list: Begin takes a buffer of the calling thread's pool.
    struct RGWorkerRecord
    {
        std::unique_ptr<CommandList> Commands;
        // The attachment layouts the pass begins in, noted on Commands before it begins rendering.
        std::vector<ResourceBarrier> AttachmentLayouts;
    };
    std::vector<RGWorkerRecord> m_WorkerRecords;
    // The inline lists of a submission after its first (m_CmdLists), per physical queue: one
    // after each worker pass that inline work follows.
    std::vector<std::unique_ptr<CommandList>> m_InlineSegments[kQueueCount];
};

} // namespace GameEngine::Rendering::RenderGraph
