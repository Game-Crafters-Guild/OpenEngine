#pragma once

#include "AssetCore/GUID.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/FrameBufferAllocator.h"
#include "Rendering/Core/ImmutableBlockBuffer.h"
#include "Rendering/Core/RetiredBufferQueue.h"
#include "Engine/Rendering/SkinnedPoseChoice.h"
#include "Types/StampedIdSet.h"
#include "Types/Types.h"

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine { namespace Rendering { class CommandList; class IDevice; } }
namespace GameEngine { namespace Animation { struct SkeletonData; struct AnimChannel; struct AnimKeyframe; class AnimationClip; } }

namespace GameEngine { namespace Engine { namespace Renderer {

// GPU-side skeleton header. Packed std430 — 128 bytes per entry.
// The bones are the skeleton's joint closure (SkeletonData::JointClosure) in
// its level order, so a parent precedes its children and level L holds bones
// [levelOffsets[L], levelOffsets[L + 1]).
// Offsets are element-index offsets into the flat skeleton data SSBO
// (uint32 elements; floats reinterpret via uintBitsToFloat in GLSL).
struct GPUSkeletonHeader {
    uint32 boneCount;               // joint closure bones, at most GPUAnimationDataStore::kMaxBones
    uint32 skinJointCount;
    uint32 levelCount;
    uint32 parentsOffset;           // index into data SSBO (int32 per bone: parent bone, -1 for a root)
    uint32 restTRSOffset;           // index into data SSBO (float: t3+r4+s3 = 10 per bone)
    uint32 restLocalMatOffset;      // index into data SSBO (float: 16 per bone, col-major)
    uint32 inverseBindOffset;       // index into data SSBO (float: 16 per joint, col-major)
    uint32 jointBonesOffset;        // index into data SSBO (uint32 per joint: its bone, UINT32_MAX for none)
    uint32 levelOffsetsOffset;      // index into data SSBO (uint32, levelCount + 1 entries)
    uint32 boneNodesOffset;         // index into data SSBO (uint32 per bone: its skeleton node, which
                                    // indexes the clip's per-node channel table)
    uint32 _pad0[2];
    float  meshRootInverse[16];     // pre-computed column-major inverse of MeshRootWorld
    uint32 _pad1[4];
};
static_assert(sizeof(GPUSkeletonHeader) == 128, "GPUSkeletonHeader must be 128 bytes for clean GPU indexing");

// GPU-side clip header. Packed std430 — 64 bytes per entry.
struct GPUClipHeader {
    float  duration;
    uint32 channelCount;
    uint32 channelDescOffset;       // index into clip data SSBO
    uint32 keyframeDataOffset;      // index into clip data SSBO
    uint32 boneChannelStartOffset;  // index into clip data SSBO (uint32 per bone)
    uint32 boneChannelCountOffset;  // index into clip data SSBO (uint32 per bone)
    uint32 boneCount;               // skeleton bone count (for channel lookup sizing)
    uint32 _pad[9];
};
static_assert(sizeof(GPUClipHeader) == 64, "GPUClipHeader must be 64 bytes");

// GPU-side channel descriptor. 16 bytes.
struct GPUChannelDesc {
    uint32 boneIndex;
    uint32 pathAndInterp;           // low 2 bits = path (0=T,1=R,2=S), bits 2-3 = the channel's GPUKeyInterp
    uint32 keyframeOffset;          // relative to clip's keyframeDataOffset
    uint32 keyframeCount;
};
static_assert(sizeof(GPUChannelDesc) == 16, "GPUChannelDesc must be 16 bytes");

// A packed key is kGPUKeyWords words (7 x vec4): time, translation, rotation (xyzw), scale, in and out tangents,
// in and out weights, then the GPUKeyInterp of the segment that starts at the key. animation_skinning.comp reads
// the same layout (kKeyWords, kKeySegmentInterpWord).
inline constexpr uint32 kGPUKeyWords = 28;
inline constexpr uint32 kGPUKeySegmentInterpWord = 27;

// The interpolation codes of a packed key and of GPUChannelDesc::pathAndInterp.
enum class GPUKeyInterp : uint32
{
    Step = 0,
    Linear = 1,
    Cubic = 2,
};

/// Appends `key` of `channel` as kGPUKeyWords words. The last word is the key's own segment interpolation, else
/// the channel's.
void AppendGPUKey(const Animation::AnimChannel& channel, const Animation::AnimKeyframe& key, std::vector<uint32>& out);

// Four std430 words per dispatched pose. Matches AnimInstance in animation_skinning.comp.
struct GPUAnimInstance {
    uint32 skeletonGPUIndex;        // index into skeleton header buffer
    uint32 clipGPUIndex;            // index into clip header buffer
    float  time;                    // current playback time
    uint32 atlasOutputOffset;       // offset into the palette atlas in bones
};
static_assert(sizeof(GPUAnimInstance) == 16, "GPUAnimInstance must be 16 bytes");

// Manages persistent GPU SSBOs for skeleton and clip data, plus per-frame
// animation instance accumulation for the compute skinning pass.
class GPUAnimationDataStore {
public:
    // The skinning kernel's limits (animation_skinning.comp names the same
    // two): one workgroup holds a world matrix per joint-closure bone in
    // shared memory and walks the hierarchy one level per barrier.
    static constexpr uint32 kMaxBones = 256;
    static constexpr uint32 kMaxHierarchyLevels = 64;

    // EnsureSkeletonUploaded's answer for a skeleton the kernel cannot take.
    static constexpr uint32 kNotUploaded = UINT32_MAX;

    // True when the skeleton's joint closure fits kMaxBones and
    // kMaxHierarchyLevels; a skeleton over either animates on the CPU path.
    static bool FitsKernelLimits(const GameEngine::Animation::SkeletonData& skeleton);

    bool Initialize(GameEngine::Rendering::IDevice* device);
    void Shutdown();

    // Call after an in-place device rebuild, which freed every buffer of the store. The indices that
    // the store gave out stay valid: the next FlushUploads writes each skeleton and clip again to its place.
    void ReprovisionAfterDeviceRebuild();

    // Call once per frame before any AnimationSystem::Update runs.
    // frameIndex selects which double-buffer slot to use for the instance ring. When the old packs of edited clips
    // pass the live packs (ImmutableBlockBuffer::IsWorthClearing), it clears every clip; each packs again at its next use.
    void BeginFrame(uint32_t frameIndex);

    // Packs a skeleton or clip at its first use, for the frame's FlushUploads. Returns its GPU header index (0-based).
    // EnsureSkeletonUploaded returns kNotUploaded for a missing skeleton, one
    // without a computed joint closure, or one over the kernel's limits.
    // Contract: never called concurrently. Callers are AnimationSystem::Update
    // in the animation wave (on a JobSystem worker when the wave runs its
    // systems in parallel) and the model thumbnail's AnimationSystem on the
    // main thread inside Render(); the wave is joined before Render() starts,
    // so the two run one after the other. No mutex guards the packed data — do
    // not invoke from View().Parallel(...) or any other concurrent path, or you
    // will race with FlushUploads and the used-bytes accessors that
    // AnimationComputePass calls during render-graph execute.
    uint32 EnsureSkeletonUploaded(uint32 skeletonId);
    // `clip` is ClipStore's clip at `clipIndex`. A new keys stamp (AnimationClip::GetKeysStamp) packs the clip in new
    // blocks at a new header index; the old blocks stay for the frames that name them.
    uint32 EnsureClipUploaded(uint32 clipIndex, const GameEngine::Animation::AnimationClip& clip);

    // Writes the skeletons and clips that were packed since the last call, one write for each buffer.
    // AnimationComputePass calls it on its command list before it binds the buffers.
    void FlushUploads(GameEngine::Rendering::CommandList& commands);

    // Drop the id→header map so the next Ensure* packs again at a new index. The old clip packs count as dead.
    // EnsureSkeletonUploaded also checks SkeletonStore::GetSkeletonWriteStamp.
    void InvalidateSkeleton(uint32 skeletonId);
    void InvalidateAllClips();
    // Counts the packs of the clip asset `clip` as dead: a frame start that passes the bound gives them back. Items
    // of this frame can still name them. Call it when the clip leaves memory.
    void ReleaseClip(const GUID& clip);

    /// Queue a pose. When a runtime submits again this frame, replace any earlier write to the same range.
    void AddInstance(const GPUAnimInstance& inst, uint32 runtimeId = 0);
    uint32 GetInstanceCount() const { return static_cast<uint32>(m_FrameInstances.size()); }

    /// Bodies submitted by all worlds this frame, including each reader of a shared pose.
    uint32 GetSubmittedBodyCount() const { return GetInstanceCount() + m_MergedBodyCount; }

    // The most bodies one frame holds on this device, summed over every world.
    // AnimationSystem routes the bodies past it to the CPU path. 0 before Initialize.
    uint32 GetMaxInstanceCount() const { return m_MaxInstanceCount; }

    // Write this frame's records that the pose choice writes to the instance ring and return how many it wrote,
    // from the offset GetInstanceBufferOffset names. The ring grows to hold them, up to GetMaxInstanceCount.
    // Call once per frame after all worlds have been processed; bind and dispatch only the returned count.
    uint32 FlushInstances();
    // Write the records that FlushInstances left out to a new range of the instance ring, for a dispatch after
    // a late SkinnedPoseChoice::RequireEveryPose. Returns how many it wrote, from GetInstanceBufferOffset.
    uint32 FlushSkippedInstances();

    /// Which of this frame's records the dispatch writes (SkinnedPoseChoice).
    SkinnedPoseChoice& GetPoseChoice() { return m_PoseChoice; }
    const SkinnedPoseChoice& GetPoseChoice() const { return m_PoseChoice; }
    /// This frame's records so far, in submission order.
    std::span<const GPUAnimInstance> GetInstances() const { return m_FrameInstances; }
    /// The records of the newest frame whose dispatch ran, and how many of them the dispatches wrote.
    uint32 GetLastFlushRecordCount() const { return m_LastFlushRecordCount; }
    uint32 GetLastFlushWrittenCount() const { return m_LastFlushWrittenCount; }

    // GPU-handled runtime tracking (for SkinningUploadSystem skip).
    void MarkGPUHandled(uint32 runtimeId, bool sharesPose = false);
    bool IsGPUHandled(uint32 runtimeId) const;

    // Buffer accessors for compute pass binding.
    GameEngine::Rendering::BufferHandle GetSkeletonHeaderBuffer() const;
    GameEngine::Rendering::BufferHandle GetSkeletonDataBuffer() const;
    GameEngine::Rendering::BufferHandle GetClipHeaderBuffer() const;
    GameEngine::Rendering::BufferHandle GetClipDataBuffer() const;
    GameEngine::Rendering::BufferHandle GetInstanceBuffer() const;
    size_t GetInstanceBufferOffset() const { return m_InstanceBufferOffset; }

    // Byte counts populated on the GPU side: the compute pass binds these ranges, not the whole allocation.
    size_t GetSkeletonHeaderUsedBytes() const { return m_SkelHeaders.SizeBytes(); }
    size_t GetSkeletonDataUsedBytes()   const { return m_SkelData.SizeBytes(); }
    size_t GetClipHeaderUsedBytes()     const { return m_ClipHeaders.SizeBytes(); }
    size_t GetClipDataUsedBytes()       const { return m_ClipData.SizeBytes(); }

    // The clip headers and the clip data, as FlushUploads writes them. A header's offsets count from the start of the data.
    const GameEngine::Rendering::ImmutableBlockBuffer& GetClipHeadersForTest() const { return m_ClipHeaders; }
    const GameEngine::Rendering::ImmutableBlockBuffer& GetClipDataForTest() const { return m_ClipData; }

private:
    GameEngine::Rendering::IDevice* m_Device = nullptr;

    struct UploadedSkeleton
    {
        uint32 GpuIndex = 0;
        uint64 WriteStamp = 0;
    };

    // Skeletons: one GPUSkeletonHeader each, and their flat packed data (ints and floats as uint32).
    GameEngine::Rendering::ImmutableBlockBuffer m_SkelHeaders{"GPUAnimSkelHeaders"};
    GameEngine::Rendering::ImmutableBlockBuffer m_SkelData{"GPUAnimSkelData"};
    FastHashMap<uint32, UploadedSkeleton> m_SkelIdToGPU;    // skeletonId → GPU header index + write stamp

    // Clips: one GPUClipHeader each, and their flat packed channels + keyframes.
    GameEngine::Rendering::ImmutableBlockBuffer m_ClipHeaders{"GPUAnimClipHeaders"};
    GameEngine::Rendering::ImmutableBlockBuffer m_ClipData{"GPUAnimClipData"};
    // A clip's header index, the keys stamp of its pack, the pack's data words and the clip's asset GUID.
    struct UploadedClip
    {
        uint32 GpuIndex = 0;
        uint64 KeysStamp = 0;
        uint32 DataWords = 0;
        GUID Clip;
    };
    FastHashMap<uint32, UploadedClip> m_ClipIdToGPU;   // clipIndex → its pack

    // The buffers that a growth of the four above replaced. BeginFrame counts their frames.
    GameEngine::Rendering::RetiredBufferQueue m_RetiredBuffers;

    std::array<GameEngine::Rendering::ImmutableBlockBuffer*, 4> UploadBuffers()
    {
        return {&m_SkelHeaders, &m_SkelData, &m_ClipHeaders, &m_ClipData};
    }

    // Per-frame instance buffer, one ring per frame in flight. BeginFrame claims the
    // slot in the update phase but FlushInstances — the only writer — runs from
    // AnimationComputePass::RecordDispatch, inside a render-graph execute lambda and so
    // behind IDevice::BeginFrame's fence wait. That phase, not the depth, is what keeps
    // the write off a slot a frame in flight still reads; a ring this shallow filled in
    // the update phase would race (FrameBufferAllocator::BeginFrame states the rule).
    GameEngine::Rendering::FrameBufferAllocator m_InstanceAllocator;
    std::vector<GPUAnimInstance> m_FrameInstances;
    size_t m_InstanceBufferOffset = 0;
    uint32 m_MaxInstanceCount = 0;
    uint32 m_MergedBodyCount = 0;
    SkinnedPoseChoice m_PoseChoice;
    uint32 m_LastFlushRecordCount = 0;
    uint32 m_LastFlushWrittenCount = 0;
    // Copies to a new range of the ring the records that the dispatch writes (`skipped` false), or the records
    // that it left out (`skipped` true), up to the ring's and the device's limit. Returns how many it copied.
    uint32 CopyRecordsToRing(bool skipped);
    // True when CopyRecordsToRing with the same `skipped` copies record `index` of this frame.
    bool CopiesRecord(size_t index, bool skipped) const;

    // Runtime ids that are GPU-handled this frame. BeginFrame clears the set in constant time,
    // so no frame refills a container.
    StampedIdSet m_GPUHandledRuntimeIds;

    // Tracks whether the compute pass has been scheduled this frame.
    // With multiple views (SceneView, GameView, thumbnails), each BuildFrameGraph
    // would otherwise schedule a redundant dispatch writing the same atlas data.
    bool m_DispatchScheduledThisFrame = false;

public:
    bool IsDispatchScheduledThisFrame() const { return m_DispatchScheduledThisFrame; }
    void MarkDispatchScheduledThisFrame() { m_DispatchScheduledThisFrame = true; }
};

}}} // namespace GameEngine::Engine::Renderer
