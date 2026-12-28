#pragma once

#include "AssetCore/AssetReloadInvalidator.h"
#include "AssetCore/GUID.h"
#include "Rendering/Core/FrameBufferAllocator.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/ImmutableBlockBuffer.h"
#include "Rendering/Core/RetiredBufferQueue.h"
#include "Types/StampedIdSet.h"
#include "Types/Types.h"

#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

namespace GameEngine { namespace Rendering { class CommandList; class IDevice; } }
namespace GameEngine { class AssetEventDispatcher; }
namespace GameEngine { namespace Animation {
    class AnimationClip;
    class HumanoidRig;
    class RetargetMap;
    class RetargetNode;
    struct SkeletonData;
} }

namespace GameEngine { namespace Engine { namespace Renderer {

// Hard cap on bones per skeleton. Sized to fit the LDS budget of the fused
// retarget_full.comp (about 24 KB / workgroup: six 256-bone vec4 arrays).
// MetaHuman ~150 bones; humanoid rigs all fit comfortably. EnsureRigPairUploaded refuses a larger pair, and the CPU
// retargets its characters.
constexpr uint32_t kRetargetMaxBones = 256;

// Sentinel for "no parent" / "no canonical mapping" / "a bone without a source bone"
// in the GPU-side flat uint32 arrays. Mirrors the shader's `0xFFFFFFFFu`
// branch in retarget_full.comp.
constexpr uint32_t kRetargetInvalidIndex = 0xFFFFFFFFu;

// Uniform clip sample rate used by the GPU retargeting pipeline. 30 Hz is
// the chosen rate — humanoid locomotion is faithful at this rate, and
// pre-baked uniform samples eliminate keyframe binary search on the GPU.
constexpr float kRetargetClipSampleRate = 30.0f;

// Per-clip header entry in clipBuf. Packed std430. 32 bytes.
//
// Sample-major layout: per uniform-time sample s, the stream contains
//   boneCount rotation vec4s (in bone-rec order)
//   followed by transCount translation vec4s (in bone-rec order, indexed
//   via GPURetargetClipBoneRec::transSlot)
// Stride per sample = boneCount + transCount vec4. The shader reads bone b's
// rotation at sample s as `clip[firstSampleVec4 + s * stride + boneSlot]`,
// translation (if transSlot != kRetargetInvalidIndex) at
// `clip[firstSampleVec4 + s * stride + boneCount + transSlot]`.
struct GPURetargetClipHeader {
    uint32_t firstSampleVec4;       // offset into clipBuf where the sample stream starts
    uint32_t sampleCount;           // duration_seconds * kRetargetClipSampleRate + 1
    uint32_t boneCount;             // bones with rotation channels (size of per-sample rot block)
    float    duration;              // seconds
    uint32_t firstBoneVec4;         // offset into clipBuf of the per-bone records (boneCount entries)
    uint32_t transCount;            // bones with translation channels (size of per-sample trans block)
    uint32_t _pad0;
    uint32_t _pad1;
};
static_assert(sizeof(GPURetargetClipHeader) == 32, "GPURetargetClipHeader must be 32 bytes");

// Per-bone channel record, one per animated bone in a clip. 16 bytes.
//   boneIndex   — index in the source skeleton this bone targets
//   boneSlot    — position of this bone's rotation in the per-sample rot block
//   transSlot   — position of this bone's translation in the per-sample trans
//                 block, or kRetargetInvalidIndex if the clip has no
//                 translation channel for this bone (the common case for
//                 every bone except the hip)
struct GPURetargetClipBoneRec {
    uint32_t boneIndex;
    uint32_t boneSlot;
    uint32_t transSlot;
    uint32_t _pad;
};
static_assert(sizeof(GPURetargetClipBoneRec) == 16, "GPURetargetClipBoneRec must be 16 bytes");

// Per-rig-pair header in rigBuf. Packed std430. 96 bytes. Offsets are in
// vec4 units into rigBuf's flat data section. The shader fetches via
// `rigData[offset + idx]` patterns.
struct GPURigPairHeader {
    uint32_t srcBoneCount;
    uint32_t tgtBoneCount;
    uint32_t skinJointCount;

    // Source skeleton metadata.
    uint32_t srcParentIndices;          // 1 packed uint32 per src bone (4 bones / vec4)
    uint32_t srcDepthSortedTopo;        // 1 packed uint32 per src bone (parent-before-child)
    uint32_t srcRestRot;                // vec4 per src bone (rest local rotation; clip-shorter-than-skel fallback)

    // Target skeleton metadata.
    uint32_t tgtParentIndices;
    uint32_t tgtDepthSortedTopo;
    uint32_t tgtBindLocal;              // vec4 per tgt bone (AUTHORED bind local rotation, NOT retarget pose)
    uint32_t tgtRestPos;                // vec4 (xyz, 1) per tgt bone (rest local translation)

    // Per-target-bone routing (RetargetNode's mapped and followed bones) — SoA, two parallel arrays.
    uint32_t tgtSrcIdx;         // 1 packed uint32 per tgt bone (kRetargetInvalidIndex: keeps its bind local)
    uint32_t tgtBindCorrection; // vec4 per tgt bone (BindCorrection quat; identity without a source)

    // Translation retargeting.
    uint32_t srcHipBoneIndex;
    uint32_t tgtHipBoneIndex;
    // 3 vec4: the columns of the hips' model-to-target-parents map (xyz; w of the first = source
    // ancestor count bits), then 1 vec4 per source ancestor of the hips, parent first (rest scale xyz, bone index bits).
    uint32_t hipTranslationMap;
    uint32_t translationTgtBones;       // packed uint32 list (4 / vec4)
    uint32_t translationTgtBoneCount;

    // Skinning (consumed by the fused shader's pose-to-palette phase).
    uint32_t tgtInverseBind;            // 4 vec4 per tgt bone (mat4 column-major)
    uint32_t tgtJointNodes;             // 1 packed uint32 per skin joint (joint -> tgt bone)
    uint32_t tgtMeshRootInverse;        // 4 vec4 (single mat4)

    // vec4 (xyz, 1) per tgt bone (rest local scale). An FBX centimeter rig keeps
    // scale 100 on its root, and the inverse binds include that scale.
    uint32_t tgtRestScale;
    // The source hips' rest translation. The kernel uses it when the clip has no translation channel for the hips,
    // as the CPU path plays such a clip with the hips at the source's rest.
    float srcHipRestPos[3];
};
static_assert(sizeof(GPURigPairHeader) == 96, "GPURigPairHeader must be 96 bytes");

// Per-character per-frame parameter block. Written by the CPU side once per
// frame for every active retargeted character; uploaded as a single contiguous
// memcpy. 32 bytes.
struct GPURetargetCharacterParams {
    uint32_t rigPairHeaderIdx;          // index into rigBuf's header table
    uint32_t clipHeaderIdx;             // index into clipBuf's header table
    float    clipTime;                  // seconds since clip start
    uint32_t paletteOffset;             // mat4 offset into SkinPaletteAtlas
    // The clip an animator crossfade blends from (AnimatorRef::PrevClipIndex),
    // or kRetargetInvalidIndex when the character is not blending. The source
    // pose is slerp(prev, current, blendAlpha) per bone, as the CPU path's
    // BlendLocalPoses computes it.
    uint32_t prevClipHeaderIdx = kRetargetInvalidIndex;
    float    prevClipTime = 0.0f;       // seconds since the previous clip's start
    float    blendAlpha = 0.0f;         // weight of the current clip; the kernel clamps it to [0, 1]
    // The joints that the character's atlas slot holds. The kernel writes no more rows than this, so a rig pair
    // with more skin joints cannot write into the next slot.
    uint32_t paletteJointCount = 0;
};

// The identity of one uploaded rig pair: the map with its build stamp (RetargetMap::BuildStamp), and the source and
// target skeletons with the write stamp of each (SkeletonStore::GetSkeletonWriteStamp), and the content of the two
// rigs. A pair with another skeleton is another upload; a new stamp or rig content uploads again.
struct RetargetRigPairKey
{
    GUID Map;
    uint32_t SourceSkeletonId = 0;
    uint64_t SourceStamp = 0;
    uint32_t TargetSkeletonId = 0;
    uint64_t TargetStamp = 0;
    uint64_t MapStamp = 0;
    // RetargetBindings::Binding::RigsHash: equal for every rig object with equal values, so all systems agree.
    uint64_t RigsHash = 0;
};
static_assert(sizeof(GPURetargetCharacterParams) == 32, "GPURetargetCharacterParams must be 32 bytes");

// Owns the persistent GPU SSBOs that feed retarget_full.comp:
//   - clipBuf : [GPURetargetClipHeader[N_clips]] [GPURetargetClipBoneRec[N_bones]] [vec4 samples[]]
//                A block per (clip, source skeleton) pair and keys stamp; packed at its first use. BeginFrame
//                clears every block once the old blocks pass the live ones, and raises GetClipGeneration.
//   - rigBuf  : [GPURigPairHeader[N_rigs]] [vec4 data[]]
//                A block per (map, source skeleton, target skeleton) triple and their stamps; packed at its first
//                use. BeginFrame clears every block once the old blocks pass the live ones, and raises GetClipGeneration.
//   - charsBuf: GPURetargetCharacterParams[active_chars]
//                Mutable per frame; allocated from a FrameBufferAllocator ring
//                (one slot per frame in flight) so frame N+1 never overwrites
//                a slot an earlier in-flight frame still reads.
//
// All three buffers are host-visible SSBOs that grow as needed. The atlas (where
// the fused shader writes its mat4s) is the global SkinPaletteAtlas owned by
// PerFrameWritePool; this store does not allocate it.
//
// Lifecycle:
//   Initialize(device)               at engine boot
//   EnsureClipUploaded(...)          per frame: a hash lookup, packs the clip at first use
//   EnsureRigPairUploaded(...)       per frame: a hash lookup, packs the pair at first use
//   AppendCharacterParams(span)      per-frame add of charsBuf entries
//   BeginFrame(frame)                advances charsBuf ring slot; clears chars + dispatch guard
//   FlushUploads(commands)           RetargetFullPass: writes the clips and pairs that are new
//   FlushIfDirty()                   RetargetFullPass: writes the frame's charsBuf entries
//   GetClip/Rig/CharsBuffer()        bound by RetargetFullPass (chars at GetCharsOffset())
//   Shutdown()                       teardown
class RetargetGPUDataStore {
public:
    // Takes this store's bytes out of the process-wide stats record, so a store
    // destroyed without Shutdown leaves no count behind.
    ~RetargetGPUDataStore();

    bool Initialize(GameEngine::Rendering::IDevice* device);
    void Shutdown();

    // Call after an in-place device rebuild, which freed every buffer of the store. The header indices
    // stay valid: the next FlushUploads writes each clip and rig pair again to its place.
    void ReprovisionAfterDeviceRebuild();

    void BeginFrame(uint32_t frameIndex);

    // Per-frame multi-view dispatch dedup (Scene + Game + thumbnails). The
    // render-graph builder in each view calls into BuildPasses; this guard
    // ensures the compute work happens only once per frame.
    bool IsDispatchScheduledThisFrame() const { return m_DispatchScheduledThisFrame; }
    void MarkDispatchScheduledThisFrame() { m_DispatchScheduledThisFrame = true; }

    // -- Uploads at first use -------------------------------------------

    // Pre-bakes the clip's per-bone channels into uniform 30 Hz samples and
    // appends them to clipBuf, once for each source skeleton the clip plays on.
    // Each channel drives the bone that has its name on `sourceSkeleton`
    // (Animation::BindClipChannels), the rule of the CPU sampler; a channel
    // with no bone is left out, and of two channels on one bone the later one
    // wins. Packs a new block after a write of the skeleton (`sourceStamp`) or
    // of the clip's keys (AnimationClip::GetKeysStamp). The old block stays.
    //
    // Returns the clip header index, or kRetargetInvalidIndex on failure
    // (null clip, no animated bones, etc.).
    uint32_t EnsureClipUploaded(const GUID& guid, const Animation::AnimationClip& clip, uint32_t sourceSkeletonId,
                                uint64_t sourceStamp, const Animation::SkeletonData& sourceSkeleton);

    // Serializes the rig pair (canonical Q values, BindCorrection, parent
    // indices, depth-sorted topo, inverse-bind matrices, ...) into rigBuf,
    // once for each key. A key whose stamps changed uploads again and
    // replaces its entry. The caller passes a fully-configured node whose
    // Build() returned true for the key's two skeletons.
    //
    // Returns the rig pair header index, or kRetargetInvalidIndex on failure.
    uint32_t EnsureRigPairUploaded(const RetargetRigPairKey& key,
                                   const Animation::RetargetNode& built,
                                   const Animation::SkeletonData& tgtSkel,
                                   uint32_t skinJointCount);

    // Lookups that upload nothing. Return kRetargetInvalidIndex when not uploaded.
    uint32_t ResolveClipIdx(const GUID& guid, uint32_t sourceSkeletonId) const;
    uint32_t ResolveRigPairIdx(const RetargetRigPairKey& key) const;

    // Drop the uploads of a clip, for every source skeleton, or of a map, for
    // every skeleton pair. Frees the entries but doesn't shrink the buffer.
    // Called when an asset is unloaded; idempotent if already absent.
    void ReleaseClip(const GUID& guid);
    void ReleaseRigPair(const GUID& mapGuid);

    // Subscribe to asset unload/reload events so the upload tables drop their
    // GUID -> headerIdx entries when the underlying asset goes away. Without
    // this, an editor session that hot-reloads many .retargetmap / clip assets
    // accumulates dead entries indefinitely. The lifetime is owned by the
    // store; detach happens automatically on Shutdown / destruction via the
    // AssetReloadInvalidator dtors.
    //
    // Idempotent: re-attaching to the same dispatcher resets the previous
    // subscription. Pass nullptr or skip the call entirely in headless test
    // paths that don't construct an AssetManager.
    void AttachAssetEvents(AssetEventDispatcher& dispatcher);

    // -- Per-frame writes ------------------------------------------------

    // Append per-frame character params. Multiple HumanoidRetargetSystem
    // instances (one per ticked world: main scene + each thumbnail world)
    // each contribute their own characters; the data store aggregates them
    // additively so all worlds share a single GPU dispatch. m_Chars is
    // cleared in BeginFrame so each frame starts empty.
    //
    // Pre-Tier-1 there was only a single ticking system instance and the
    // call replaced the array; that broke when multi-world ticking was
    // introduced because the second SetCharacterParams call would wipe
    // the first. AppendCharacterParams is the multi-instance-safe API.
    void AppendCharacterParams(std::span<const GPURetargetCharacterParams> params);

    // -- Buffer accessors ------------------------------------------------

    GameEngine::Rendering::BufferHandle GetClipBuffer()  const { return m_ClipData.GetBuffer(); }
    GameEngine::Rendering::BufferHandle GetRigBuffer()   const { return m_RigData.GetBuffer(); }
    GameEngine::Rendering::BufferHandle GetCharsBuffer() const;
    size_t GetCharsOffset() const { return m_CharsOffset; }

    // Used-byte ranges per buffer. Required when binding storage buffers in
    // a descriptor set: this engine's UpdateStorageBufferBinding treats
    // range=0 as "empty bind" rather than VK_WHOLE_SIZE, so callers must
    // supply explicit sizes.
    size_t GetClipUsedBytes()  const { return m_ClipData.SizeBytes(); }
    // Raised by each clear of the clip or rig blocks. A header index of an older generation names other words.
    uint32_t GetClipGeneration() const { return m_ClipGeneration; }
    size_t GetRigUsedBytes()   const { return m_RigData.SizeBytes(); }
    size_t GetCharsUsedBytes() const { return m_Chars.size()    * sizeof(GPURetargetCharacterParams); }

    uint32_t GetActiveCharacterCount() const { return m_ActiveCharCount; }

    // True when the GPU retarget dispatch writes the atlas slot of `rtId` this frame, so SkinningUploadSystem skips its CPU upload.
    // HumanoidRetargetSystem registers the runtime; a registration ends at the next BeginFrame.
    bool IsRetargetGPUHandled(uint32_t rtId) const { return m_HandledRuntimes.Contains(rtId); }
    void RegisterHandledRuntime(uint32_t rtId) { m_HandledRuntimes.Insert(rtId); }

    // Writes the clips and rig pairs that were packed since the last call, one write for each buffer.
    // RetargetFullPass calls it on its command list before it binds the buffers.
    void FlushUploads(GameEngine::Rendering::CommandList& commands);

    // Writes the frame's character params to the ring. RetargetFullPass calls
    // it once per frame before the dispatch. Safe to call multiple times.
    void FlushIfDirty();

    // Aggregate resident-RAM accounting (CPU mirrors + device-side capacity).
    uint64_t GetResidentBytes() const { return m_ResidentBytes; }

    // -- Test seams ------------------------------------------------------

    // The packed words of the newest rig pair, its GPURigPairHeader first, as FlushUploads writes them.
    std::span<const uint32_t> GetNewestRigPairForTest() const
    {
        const auto& newest = m_RigData.GetBlocks().back();
        return newest.Words;
    }

    // The block that holds the clip header at vec4 `headerVec4`, or null. The header's offsets count from the start
    // of the buffer, the block's words from its FirstWord.
    const GameEngine::Rendering::ImmutableBlockBuffer::Block* GetClipBlockForTest(uint32_t headerVec4) const
    {
        const uint32_t word = headerVec4 * 4u;
        for (const auto& block : m_ClipData.GetBlocks())
            if (word >= block.FirstWord && word < block.NextWord())
                return &block;
        return nullptr;
    }

private:
    // Recomputes m_ResidentBytes and reports the change to the process-wide
    // "Animation.RetargetGPUData" stats record (Memory::TrackedBytes).
    void UpdateResidentBytes();

    GameEngine::Rendering::IDevice* m_Device = nullptr;

    // An upload's key: a packed asset GUID and one or two skeleton ids.
    struct UploadKey
    {
        uint64_t Asset = 0;
        uint32_t FirstSkeletonId = 0;
        uint32_t SecondSkeletonId = 0;
        bool operator==(const UploadKey&) const = default;
    };
    struct UploadKeyHash
    {
        uint64_t operator()(const UploadKey& key) const;
    };
    // A header index and the stamps of the inputs it was made from.
    struct Upload
    {
        uint32_t HeaderIdx = 0;
        uint64_t FirstStamp = 0;
        uint64_t SecondStamp = 0;
        // The words of the block.
        uint32_t Words = 0;
        // The build stamp of the rig pair's map; 0 for a clip.
        uint64_t MapStamp = 0;
        // The content hash of the rig pair's two rigs; 0 for a clip.
        uint64_t RigsHash = 0;
    };

    // Clip data. One block per clip and source skeleton:
    // [GPURetargetClipHeader][GPURetargetClipBoneRec[]][vec4 samples[]]
    GameEngine::Rendering::ImmutableBlockBuffer m_ClipData{"RetargetClipBuf"};
    uint32_t m_ClipGeneration = 0;
    // (clip, source skeleton) -> header, with the skeleton's write stamp and the clip's keys stamp.
    FastHashMap<UploadKey, Upload, UploadKeyHash> m_ClipUploads;

    // Rig data (immutable per rig-pair). One block per pair: [GPURigPairHeader][vec4 data[]]
    GameEngine::Rendering::ImmutableBlockBuffer m_RigData{"RetargetRigBuf"};
    // (map, source skeleton, target skeleton) -> header, with the write stamps of the two skeletons.
    FastHashMap<UploadKey, Upload, UploadKeyHash> m_RigPairUploads;

    // The buffers that a growth of the two above replaced. BeginFrame counts their frames.
    GameEngine::Rendering::RetiredBufferQueue m_RetiredBuffers;

    // Per-frame character params ring (one slot per frame in flight). FlushIfDirty runs
    // in RetargetFullPass::RecordDispatch behind IDevice::BeginFrame's fence wait.
    GameEngine::Rendering::FrameBufferAllocator m_CharsAllocator;
    size_t m_CharsOffset = 0;
    bool m_CharsFlushed = false;
    std::vector<GPURetargetCharacterParams> m_Chars;
    bool m_CharsDirty = false;
    uint32_t m_ActiveCharCount = 0;

    // Multi-view dispatch dedup.
    bool m_DispatchScheduledThisFrame = false;

    // Runtime ids whose atlas slots the GPU retarget dispatch owns this frame. Read by
    // SkinningUploadSystem's gate. BeginFrame clears the set in constant time.
    StampedIdSet m_HandledRuntimes;

    uint64_t m_ResidentBytes = 0;

    // Asset-event subscriptions. Wired by AttachAssetEvents to drop upload-
    // table entries when the underlying clip / retarget map is unloaded or
    // destroyed. RAII teardown — Shutdown / dtor releases the subscription.
    AssetReloadInvalidator m_ClipUnloadWatcher;
    AssetReloadInvalidator m_MapUnloadWatcher;

    // Pending releases queued by the dispatcher callbacks. AssetEventDispatcher
    // fires synchronously on whoever calls DispatchEvent (typically the asset
    // thread); EnsureClipUploaded / EnsureRigPairUploaded mutate the same
    // GUID->headerIdx tables from the system thread. Mirrors the pattern in
    // HumanoidRetargetSystem's reload watcher: the callback only pushes a GUID
    // under m_PendingReleaseMutex, and BeginFrame drains the queue from the
    // single-threaded site that already mutates these tables.
    std::mutex m_PendingReleaseMutex;
    std::vector<GUID> m_PendingClipReleases;
    std::vector<GUID> m_PendingMapReleases;
};

}}} // namespace GameEngine::Engine::Renderer
