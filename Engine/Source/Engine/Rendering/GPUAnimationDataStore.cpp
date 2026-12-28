#include "Engine/Rendering/GPUAnimationDataStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Assets/AnimationClip.h"
#include "Rendering/Core/Device.h"
#include "Logger/Logger.h"
#include "Types/GeometricReserve.h"

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <utility>

namespace GameEngine { namespace Engine { namespace Renderer {

using BufferHandle = GameEngine::Rendering::BufferHandle;
using BufferUsage  = GameEngine::Rendering::BufferUsage;
using ImmutableBlockBuffer = GameEngine::Rendering::ImmutableBlockBuffer;

// The instance ring starts small and grows in FlushInstances. The skeleton and clip buffers start at their
// first upload. This keeps about 20 MB of host-visible memory uncommitted at startup.
static constexpr size_t kInstanceRingInitial = 1024 * sizeof(GPUAnimInstance); // 16 KiB (1024 instances)

// The most instance records of one frame. The pass dispatches one workgroup per record, and every
// Vulkan and WebGPU device takes at least 65,535 workgroups in X, so one dispatch holds them all.
// The records in one frame occupy at most 1 MiB.
static constexpr uint32 kMostInstancesPerFrame = 65535;

// A joint that names no skeleton node, or a node outside the joint closure.
static constexpr uint32 kNoBone = UINT32_MAX;

// The most instance records of one frame on a device: kMostInstancesPerFrame, lowered to the records
// that one storage binding covers and to the workgroups that one dispatch takes. 0 states no binding limit.
static uint32 MostInstancesPerFrame(const GameEngine::Rendering::RenderingDeviceCapabilities& caps)
{
    uint64 most = kMostInstancesPerFrame;
    if (caps.maxStorageBufferBindingSize != 0)
        most = std::min<uint64>(most, caps.maxStorageBufferBindingSize / sizeof(GPUAnimInstance));
    return static_cast<uint32>(std::min<uint64>(most, caps.maxComputeWorkGroupCountX));
}

// One line per process when a flush writes fewer records than the frame holds.
static void WarnInstancesNotWrittenOnce(size_t written, size_t submitted)
{
    static std::atomic<bool> s_Warned{false};
    if (s_Warned.exchange(true, std::memory_order_relaxed))
        return;
    Logger::Log::Warning(
        "GPU animation wrote {} of the frame's {} instance records: the device did not give the instance ring "
        "more memory. The other bodies draw an unwritten palette this frame. Free GPU memory, or animate fewer "
        "bodies at once.",
        written, submitted);
}

// ----------------------------------------------------------------
// Lifecycle
// ----------------------------------------------------------------

bool GPUAnimationDataStore::Initialize(GameEngine::Rendering::IDevice* device)
{
    if (!device) return false;
    m_Device = device;

    // One ring slot per device frame-in-flight: the ring is rotated by the
    // device frame index (RenderingLoop BeginFrame), so fewer slots than the
    // device paces would hand a slot back to the CPU while the GPU still
    // reads it — a hardcoded 2 under 3-frame pacing put consecutive frames
    // on the same slot (0,1,0|0,1,0), tearing GPUAnimInstance records under
    // GPU-bound load.
    m_MaxInstanceCount = MostInstancesPerFrame(device->GetCapabilities());
    return m_InstanceAllocator.Initialize(device, kInstanceRingInitial, BufferUsage::Storage,
                                          device->GetFramesInFlight(), sizeof(GPUAnimInstance), "GPUAnimInstances",
                                          size_t{m_MaxInstanceCount} * sizeof(GPUAnimInstance));
}

void GPUAnimationDataStore::Shutdown()
{
    if (!m_Device) return;
    m_InstanceAllocator.Shutdown();
    for (ImmutableBlockBuffer* buffer : UploadBuffers())
        buffer->Clear(m_RetiredBuffers);
    m_SkelIdToGPU.clear();
    m_ClipIdToGPU.clear();
    m_RetiredBuffers.DestroyAll(*m_Device);
    m_Device = nullptr;
}

void GPUAnimationDataStore::ReprovisionAfterDeviceRebuild()
{
    if (!m_Device)
        return;

    for (ImmutableBlockBuffer* buffer : UploadBuffers())
        buffer->ForgetBuffer();
    m_RetiredBuffers.Forget();

    // The per-frame instance ring's backing buffers are dead too; re-create them so
    // the next BeginFrame/Allocate writes into live mapped memory.
    m_InstanceAllocator.ReprovisionAfterDeviceRebuild();
}

void GPUAnimationDataStore::BeginFrame(uint32_t frameIndex)
{
    m_FrameInstances.clear();
    m_MergedBodyCount = 0;
    m_GPUHandledRuntimeIds.Clear();
    m_PoseChoice.BeginFrame();
    if (m_Device)
        m_RetiredBuffers.Tick(*m_Device);
    // No item of this frame names a clip yet, and frames in flight keep the retired buffers.
    if (m_ClipHeaders.IsWorthClearing() || m_ClipData.IsWorthClearing())
    {
        m_ClipHeaders.Clear(m_RetiredBuffers);
        m_ClipData.Clear(m_RetiredBuffers);
        m_ClipIdToGPU.clear();
    }
    if (m_InstanceAllocator.IsInitialized())
        m_InstanceAllocator.BeginFrame(frameIndex);
    m_InstanceBufferOffset = 0;
    m_DispatchScheduledThisFrame = false;
}

// ----------------------------------------------------------------
// Buffer management
// ----------------------------------------------------------------

void GPUAnimationDataStore::FlushUploads(GameEngine::Rendering::CommandList& commands)
{
    if (!m_Device)
        return;
    for (ImmutableBlockBuffer* buffer : UploadBuffers())
        buffer->Flush(*m_Device, commands, m_RetiredBuffers);
}

// Appends one header record and returns its index in the buffer.
template <typename Header>
static uint32 AppendHeader(ImmutableBlockBuffer& headers, const Header& header)
{
    ImmutableBlockBuffer::Block block = headers.BeginBlock();
    block.Words.resize(sizeof(Header) / sizeof(uint32));
    std::memcpy(block.Words.data(), &header, sizeof(Header));
    const uint32 index = block.FirstWord / static_cast<uint32>(block.Words.size());
    headers.Append(std::move(block));
    return index;
}

// ----------------------------------------------------------------
// Skeleton upload
// ----------------------------------------------------------------

static void PackFloat(std::vector<uint32>& buf, float v)
{
    uint32 bits;
    std::memcpy(&bits, &v, sizeof(float));
    buf.push_back(bits);
}

static GPUKeyInterp ToGPUKeyInterp(AnimInterp interp)
{
    switch (interp)
    {
    case AnimInterp::Step:
        return GPUKeyInterp::Step;
    case AnimInterp::Linear:
        return GPUKeyInterp::Linear;
    case AnimInterp::CubicSpline:
        return GPUKeyInterp::Cubic;
    }
    return GPUKeyInterp::Linear;
}

void AppendGPUKey(const AnimChannel& channel, const AnimKeyframe& key, std::vector<uint32>& out)
{
    PackFloat(out, key.time);
    for (const float value : key.translation)
        PackFloat(out, value);
    for (const float value : key.rotation)
        PackFloat(out, value);
    for (const float value : key.scale)
        PackFloat(out, value);
    for (const float value : key.inTangent)
        PackFloat(out, value);
    for (const float value : key.outTangent)
        PackFloat(out, value);
    for (const float value : key.inWeight)
        PackFloat(out, value);
    for (const float value : key.outWeight)
        PackFloat(out, value);
    const AnimInterp segmentInterp = key.hasSegmentInterpOverride ? key.segmentInterp : channel.interp;
    out.push_back(static_cast<uint32>(ToGPUKeyInterp(segmentInterp)));
}

void GPUAnimationDataStore::InvalidateSkeleton(uint32 skeletonId)
{
    if (skeletonId == 0)
        return;
    m_SkelIdToGPU.erase(skeletonId);
}

void GPUAnimationDataStore::InvalidateAllClips()
{
    // Items of this frame can still name the old packs, so BeginFrame clears them.
    m_ClipHeaders.CountAllDead();
    m_ClipData.CountAllDead();
    m_ClipIdToGPU.clear();
}

void GPUAnimationDataStore::ReleaseClip(const GUID& clip)
{
    // Items of this frame can still name the packs, so BeginFrame clears them.
    std::erase_if(m_ClipIdToGPU, [this, &clip](const auto& entry) {
        if (entry.second.Clip != clip)
            return false;
        m_ClipHeaders.CountDead(sizeof(GPUClipHeader) / sizeof(uint32));
        m_ClipData.CountDead(entry.second.DataWords);
        return true;
    });
}

bool GPUAnimationDataStore::FitsKernelLimits(const SkeletonData& skeleton)
{
    return skeleton.JointClosure.size() <= kMaxBones
        && skeleton.JointClosureLevelCount() <= kMaxHierarchyLevels;
}

uint32 GPUAnimationDataStore::EnsureSkeletonUploaded(uint32 skeletonId)
{
    auto& skStore = SkeletonStore::Instance();
    const uint64 writeStamp = skStore.GetSkeletonWriteStamp(skeletonId);
    if (writeStamp == 0u)
        return kNotUploaded;

    auto cached = m_SkelIdToGPU.find(skeletonId);
    if (cached != m_SkelIdToGPU.end() && cached->second.WriteStamp == writeStamp)
        return cached->second.GpuIndex;

    const SkeletonData* skel = skStore.Get(skeletonId);
    if (!skel || skel->JointClosure.empty() || !FitsKernelLimits(*skel))
    {
        if (cached != m_SkelIdToGPU.end())
            m_SkelIdToGPU.erase(cached);
        return kNotUploaded;
    }

    const uint32 nodes = skel->BoneCount;
    const uint32 bones = static_cast<uint32>(skel->JointClosure.size());
    // FBX-imported skeletons commonly leave SkinJointCount==0 and JointNodes
    // empty; mirror the CPU BuildPoseToSkinMatrices fallback (joint j == bone j
    // identity, BoneCount palette entries) so the GPU shader writes a full
    // atlas instead of zero matrices. Same behavior as the
    // RetargetGPUDataStore fallback in commit 5a03eac6. The predicate matches
    // PoseToSkinMatrices.cpp:84 — fall back when the populated joint table
    // doesn't match its declared count, not just when both are zero.
    const bool jointTableValid = (skel->SkinJointCount > 0)
                              && (skel->JointNodes.size() == skel->SkinJointCount);
    const bool synthesizeJoints = !jointTableValid;
    const uint32 joints = synthesizeJoints ? nodes : skel->SkinJointCount;

    // The closure bone of each skeleton node; nodes outside the closure have none.
    std::vector<uint32> boneOfNode(nodes, kNoBone);
    for (uint32 bone = 0; bone < bones; ++bone)
        boneOfNode[skel->JointClosure[bone]] = bone;

    GPUSkeletonHeader hdr{};
    hdr.boneCount = bones;
    hdr.skinJointCount = joints;
    hdr.levelCount = skel->JointClosureLevelCount();

    // Pre-compute meshRootInverse (column-major).
    {
        const glm::mat4 inv = glm::inverse(skel->MeshRootWorld.GetGLM());
        std::memcpy(hdr.meshRootInverse, glm::value_ptr(inv), 16 * sizeof(float));
    }

    // Pack data in closure order: parents, restTRS, restLocalMat, boneNodes;
    // then per joint: jointBones, inverseBind; then levelOffsets.
    constexpr size_t kWordsPerBone = 1 + 10 + 16 + 1; // parent, rest TRS, rest matrix, node
    constexpr size_t kWordsPerJoint = 1 + 16;         // bone, inverse bind
    ImmutableBlockBuffer::Block data = m_SkelData.BeginBlock();
    data.Words.reserve(bones * kWordsPerBone + joints * kWordsPerJoint + skel->JointClosureLevelOffsets.size());

    // Parents (int32 as uint32 reinterpret). An ancestor of a closure bone is
    // itself in the closure, so every parent maps to a bone.
    hdr.parentsOffset = data.NextWord();
    for (uint32 bone = 0; bone < bones; ++bone)
    {
        const uint32 node = skel->JointClosure[bone];
        const int32 parentNode = (node < skel->Parent.size()) ? skel->Parent[node] : -1;
        const int32 parent = (parentNode >= 0 && static_cast<uint32>(parentNode) < nodes)
            ? static_cast<int32>(boneOfNode[static_cast<uint32>(parentNode)]) : -1;
        uint32 bits;
        std::memcpy(&bits, &parent, sizeof(int32));
        data.Words.push_back(bits);
    }

    // Rest TRS: 10 floats per bone (t3 + r4 + s3).
    hdr.restTRSOffset = data.NextWord();
    for (uint32 bone = 0; bone < bones; ++bone)
    {
        const size_t i = skel->JointClosure[bone];
        // Translation (3 floats).
        for (int c = 0; c < 3; ++c)
            PackFloat(data.Words, (i * 3 + c < skel->RestTranslation.size()) ? skel->RestTranslation[i * 3 + c] : 0.0f);
        // Rotation (4 floats: x,y,z,w).
        for (int c = 0; c < 4; ++c)
            PackFloat(data.Words, (i * 4 + c < skel->RestRotation.size()) ? skel->RestRotation[i * 4 + c] : (c == 3 ? 1.0f : 0.0f));
        // Scale (3 floats).
        for (int c = 0; c < 3; ++c)
            PackFloat(data.Words, (i * 3 + c < skel->RestScale.size()) ? skel->RestScale[i * 3 + c] : 1.0f);
    }

    // Rest local matrices (16 floats per bone, column-major).
    hdr.restLocalMatOffset = data.NextWord();
    for (uint32 bone = 0; bone < bones; ++bone)
    {
        for (int c = 0; c < 16; ++c)
        {
            size_t idx = static_cast<size_t>(skel->JointClosure[bone]) * 16 + c;
            PackFloat(data.Words, (idx < skel->RestLocalMatrix.size()) ? skel->RestLocalMatrix[idx] : ((c % 5 == 0) ? 1.0f : 0.0f));
        }
    }

    // Skeleton node per bone (uint32): the clip's channel table is per node.
    hdr.boneNodesOffset = data.NextWord();
    for (uint32 bone = 0; bone < bones; ++bone)
        data.Words.push_back(skel->JointClosure[bone]);

    // Joint nodes, in skin order. When synthesizing the joint mapping
    // (FBX fallback, see above), JointNodes is empty so the lookup falls
    // through to the identity j → j default.
    std::vector<uint32> jointNodes(joints);
    for (uint32 j = 0; j < joints; ++j)
        jointNodes[j] = (j < skel->JointNodes.size()) ? skel->JointNodes[j] : j;

    // Bone per joint (uint32), kNoBone for a joint that names no node.
    hdr.jointBonesOffset = data.NextWord();
    for (uint32 j = 0; j < joints; ++j)
        data.Words.push_back((jointNodes[j] < nodes) ? boneOfNode[jointNodes[j]] : kNoBone);

    // Inverse bind matrices (16 floats per joint, column-major).
    hdr.inverseBindOffset = data.NextWord();
    for (uint32 j = 0; j < joints; ++j)
    {
        for (int c = 0; c < 16; ++c)
        {
            size_t idx = static_cast<size_t>(jointNodes[j]) * 16 + c;
            PackFloat(data.Words, (idx < skel->InverseBind.size()) ? skel->InverseBind[idx] : ((c % 5 == 0) ? 1.0f : 0.0f));
        }
    }

    // Level offsets (uint32, levelCount + 1 entries).
    hdr.levelOffsetsOffset = data.NextWord();
    for (size_t i = 0; i < skel->JointClosureLevelOffsets.size(); ++i)
        data.Words.push_back(skel->JointClosureLevelOffsets[i]);

    m_SkelData.Append(std::move(data));
    const uint32 gpuIndex = AppendHeader(m_SkelHeaders, hdr);
    m_SkelIdToGPU[skeletonId] = {gpuIndex, writeStamp};
    return gpuIndex;
}

// ----------------------------------------------------------------
// Clip upload
// ----------------------------------------------------------------

// The per-bone tables take the size of the clip's largest stored bone index. Call this only
// for a clip that AnimationSystem::IsClipSkeletonGPUSafe accepted: it checks each index.
uint32 GPUAnimationDataStore::EnsureClipUploaded(uint32 clipIndex, const AnimationClip& clip)
{
    const uint64 keysStamp = clip.GetKeysStamp();
    auto it = m_ClipIdToGPU.find(clipIndex);
    if (it != m_ClipIdToGPU.end())
    {
        if (it->second.KeysStamp == keysStamp)
            return it->second.GpuIndex;
        m_ClipHeaders.CountDead(sizeof(GPUClipHeader) / sizeof(uint32));
        m_ClipData.CountDead(it->second.DataWords);
    }

    const auto& channels = clip.GetChannels();
    std::vector<const AnimChannel*> transformChannels;
    transformChannels.reserve(channels.size());
    size_t keyCount = 0;
    for (const auto& ch : channels)
    {
        if (ch.path == AnimPath::Translation || ch.path == AnimPath::Rotation || ch.path == AnimPath::Scale)
        {
            transformChannels.push_back(&ch);
            keyCount += ch.keys.size();
        }
    }

    // Determine boneCount from channels (max boneIndex + 1).
    uint32 boneCount = 0;
    for (const AnimChannel* ch : transformChannels)
        boneCount = std::max(boneCount, ch->boneIndex + 1);

    // Sort channels by boneIndex, then pack per-bone lookup indices.
    struct ChannelRef { uint32 channelIdx; uint32 boneIndex; };
    std::vector<ChannelRef> sorted;
    sorted.reserve(transformChannels.size());
    for (uint32 i = 0; i < transformChannels.size(); ++i)
        sorted.push_back({i, transformChannels[i]->boneIndex});
    std::sort(sorted.begin(), sorted.end(), [](const ChannelRef& a, const ChannelRef& b) {
        return a.boneIndex < b.boneIndex;
    });

    // Build per-bone channel start/count.
    std::vector<uint32> boneChannelStart(boneCount, 0);
    std::vector<uint32> boneChannelCount(boneCount, 0);
    for (uint32 i = 0; i < sorted.size(); ++i)
    {
        uint32 bone = sorted[i].boneIndex;
        if (bone < boneCount)
        {
            if (boneChannelCount[bone] == 0)
                boneChannelStart[bone] = i;
            boneChannelCount[bone]++;
        }
    }

    GPUClipHeader hdr{};
    hdr.duration = clip.GetDuration();
    hdr.channelCount = static_cast<uint32>(transformChannels.size());
    hdr.boneCount = boneCount;

    ImmutableBlockBuffer::Block data = m_ClipData.BeginBlock();
    data.Words.reserve(transformChannels.size() * (sizeof(GPUChannelDesc) / sizeof(uint32)) +
                       size_t{boneCount} * 2 + keyCount * kGPUKeyWords);

    // Pack channel descriptors (sorted by bone).
    hdr.channelDescOffset = data.NextWord();
    uint32 keyframeAccum = 0;
    for (uint32 si = 0; si < sorted.size(); ++si)
    {
        const AnimChannel& ch = *transformChannels[sorted[si].channelIdx];
        GPUChannelDesc desc{};
        desc.boneIndex = ch.boneIndex;
        uint32 pathBits = 0;
        if (ch.path == AnimPath::Translation) pathBits = 0;
        else if (ch.path == AnimPath::Rotation) pathBits = 1;
        else pathBits = 2; // Scale
        desc.pathAndInterp = pathBits | (static_cast<uint32>(ToGPUKeyInterp(ch.interp)) << 2);
        desc.keyframeOffset = keyframeAccum;
        desc.keyframeCount = static_cast<uint32>(ch.keys.size());
        keyframeAccum += desc.keyframeCount * kGPUKeyWords;

        // Pack as 4 uint32.
        data.Words.push_back(desc.boneIndex);
        data.Words.push_back(desc.pathAndInterp);
        data.Words.push_back(desc.keyframeOffset);
        data.Words.push_back(desc.keyframeCount);
    }

    // Pack per-bone channel start/count.
    hdr.boneChannelStartOffset = data.NextWord();
    for (uint32 b = 0; b < boneCount; ++b)
        data.Words.push_back(boneChannelStart[b]);

    hdr.boneChannelCountOffset = data.NextWord();
    for (uint32 b = 0; b < boneCount; ++b)
        data.Words.push_back(boneChannelCount[b]);

    // Pack keyframe data (sorted by bone, kGPUKeyWords words per keyframe).
    hdr.keyframeDataOffset = data.NextWord();
    for (uint32 si = 0; si < sorted.size(); ++si)
    {
        const AnimChannel& ch = *transformChannels[sorted[si].channelIdx];
        for (const auto& key : ch.keys)
            AppendGPUKey(ch, key, data.Words);
    }

    const uint32 dataWords = static_cast<uint32>(data.Words.size());
    m_ClipData.Append(std::move(data));
    const uint32 gpuIndex = AppendHeader(m_ClipHeaders, hdr);
    m_ClipIdToGPU[clipIndex] = {gpuIndex, keysStamp, dataWords, clip.GetGUID()};
    return gpuIndex;
}

// ----------------------------------------------------------------
// Per-frame instance management
// ----------------------------------------------------------------

void GPUAnimationDataStore::AddInstance(const GPUAnimInstance& inst, uint32 runtimeId)
{
    // The last reader of a shared pose can take its original range. Only one workgroup can write it.
    if (runtimeId != 0 && IsGPUHandled(runtimeId))
    {
        const auto earlier = std::ranges::find(m_FrameInstances, inst.atlasOutputOffset,
                                               &GPUAnimInstance::atlasOutputOffset);
        if (earlier != m_FrameInstances.end())
        {
            *earlier = inst;
            ++m_MergedBodyCount;
            return;
        }
    }
    m_FrameInstances.push_back(inst);
}

bool GPUAnimationDataStore::CopiesRecord(size_t index, bool skipped) const
{
    const uint32 offset = m_FrameInstances[index].atlasOutputOffset;
    const uint32 recordIndex = static_cast<uint32>(index);
    return skipped ? m_PoseChoice.WasLeftOut(recordIndex, offset) : m_PoseChoice.Writes(recordIndex, offset);
}

uint32 GPUAnimationDataStore::CopyRecordsToRing(bool skipped)
{
    const size_t submitted = m_FrameInstances.size();
    if (submitted == 0)
        return 0;

    // Size both buffers for the full crowd so a split needs no growth. The kept and the skipped records of a
    // frame sum to its crowd, so the dispatch of skipped records needs none either. If ring growth fails,
    // the prefix still contains the pose of every body whose own record would have fit.
    const size_t bodies = std::min(GetSubmittedBodyCount(), m_MaxInstanceCount);
    ReserveGeometric(m_FrameInstances, bodies);
    m_InstanceAllocator.Reserve(bodies * sizeof(GPUAnimInstance));
    size_t chosen = 0;
    for (size_t i = 0; i < submitted; ++i)
        chosen += CopiesRecord(i, skipped) ? 1u : 0u;
    if (chosen == 0)
        return 0;

    const size_t wanted = std::min<size_t>(chosen, m_MaxInstanceCount);
    size_t written = std::min(wanted, m_InstanceAllocator.GetCapacity() / sizeof(GPUAnimInstance));
    const auto alloc = m_InstanceAllocator.Allocate(written * sizeof(GPUAnimInstance), sizeof(GPUAnimInstance));
    if (alloc.ptr)
    {
        auto* out = static_cast<GPUAnimInstance*>(alloc.ptr);
        size_t copied = 0;
        for (size_t i = 0; i < submitted && copied < written; ++i)
            if (CopiesRecord(i, skipped))
                out[copied++] = m_FrameInstances[i];
        m_InstanceBufferOffset = alloc.offset;
    }
    else
    {
        written = 0;
    }
    if (written < chosen)
        WarnInstancesNotWrittenOnce(written, chosen);
    return static_cast<uint32>(written);
}

uint32 GPUAnimationDataStore::FlushInstances()
{
    const uint32 written = CopyRecordsToRing(false);
    uint32 leftOut = 0;
    const uint32 chosenRecords = std::min(m_PoseChoice.GetChosenRecordCount(), GetInstanceCount());
    for (uint32 i = 0; i < chosenRecords; ++i)
        leftOut += m_PoseChoice.Writes(i, m_FrameInstances[i].atlasOutputOffset) ? 0u : 1u;
    m_PoseChoice.MarkFlushed(leftOut);
    m_LastFlushRecordCount = GetInstanceCount();
    m_LastFlushWrittenCount = written;
    return written;
}

uint32 GPUAnimationDataStore::FlushSkippedInstances()
{
    const uint32 written = CopyRecordsToRing(true);
    m_PoseChoice.MarkSkippedWritten();
    m_LastFlushWrittenCount += written;
    return written;
}

void GPUAnimationDataStore::MarkGPUHandled(uint32 runtimeId, bool sharesPose)
{
    m_MergedBodyCount += sharesPose ? 1u : 0u;
    // Runtime ids are dense (SkeletonStore reuses freed ids), so the set grows to the
    // highest live id once and holds.
    m_GPUHandledRuntimeIds.Insert(runtimeId);
}

bool GPUAnimationDataStore::IsGPUHandled(uint32 runtimeId) const
{
    return m_GPUHandledRuntimeIds.Contains(runtimeId);
}

// ----------------------------------------------------------------
// Buffer accessors
// ----------------------------------------------------------------

BufferHandle GPUAnimationDataStore::GetSkeletonHeaderBuffer() const { return m_SkelHeaders.GetBuffer(); }
BufferHandle GPUAnimationDataStore::GetSkeletonDataBuffer() const   { return m_SkelData.GetBuffer(); }
BufferHandle GPUAnimationDataStore::GetClipHeaderBuffer() const     { return m_ClipHeaders.GetBuffer(); }
BufferHandle GPUAnimationDataStore::GetClipDataBuffer() const       { return m_ClipData.GetBuffer(); }
BufferHandle GPUAnimationDataStore::GetInstanceBuffer() const       { return m_InstanceAllocator.GetCurrentBuffer(); }

}}} // namespace GameEngine::Engine::Renderer
