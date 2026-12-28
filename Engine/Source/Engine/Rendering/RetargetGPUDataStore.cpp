#include "Engine/Rendering/RetargetGPUDataStore.h"

#include "Animation/AnimationClip.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "AssetCore/AssetEvents.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Memory/TrackedBytes.h"
#include "Rendering/Core/Device.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

namespace GameEngine { namespace Engine { namespace Renderer {

namespace
{

// Initial per-slot character ring size (256 characters = 8 KB) and upper bound
// (65,535 characters = 2 MiB, matching the one-workgroup-per-character dispatch ceiling).
constexpr size_t kCharsRingInitialBytes = 256u * sizeof(GPURetargetCharacterParams);
constexpr uint32_t kMostCharsPerFrame = 65535u;

uint32_t MostCharsPerFrame(const GameEngine::Rendering::RenderingDeviceCapabilities& caps)
{
    uint64_t most = kMostCharsPerFrame;
    if (caps.maxStorageBufferBindingSize != 0)
        most = std::min<uint64_t>(most, caps.maxStorageBufferBindingSize / sizeof(GPURetargetCharacterParams));
    return static_cast<uint32_t>(std::min<uint64_t>(most, caps.maxComputeWorkGroupCountX));
}

size_t CharsBufferAlignment(const GameEngine::Rendering::RenderingDeviceCapabilities& caps)
{
    const size_t minAlign =
        std::max<size_t>(sizeof(GPURetargetCharacterParams), caps.minStorageBufferOffsetAlignment);
    return std::bit_ceil(minAlign);
}

// The resident bytes of every live store, summed: each store reports its own changes.
Memory::TrackedBytes s_ResidentBytes{"Animation.RetargetGPUData", Memory::Residency::Gpu};

// GUID -> 64-bit hash key for the per-asset upload tables. GUID is 128 bits;
// folding to 64 with a multiplicative mix is collision-safe for our cardinality
// (a few hundred clips and rig-pairs at most).
uint64_t PackGuid(const GUID& g)
{
    const auto& bytes = g.GetData();
    uint64_t lo = 0, hi = 0;
    std::memcpy(&lo, bytes.data(), 8);
    std::memcpy(&hi, bytes.data() + 8, 8);
    return lo ^ (hi * 0x9E3779B97F4A7C15ull);
}

// Reinterpret a float as its IEEE-754 uint32 bits.
inline uint32_t FloatBits(float v)
{
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof(float));
    return bits;
}

using UploadBlock = GameEngine::Rendering::ImmutableBlockBuffer::Block;

// The place in the buffer, in vec4 units (the shader's std430 vec4[] view), of the next word of `block`.
// A block starts at a vec4, because every block before it ends at one.
inline uint32_t NextVec4(const UploadBlock& block)
{
    return block.NextWord() / 4;
}

// Append a vec4 (4 floats) to a block. Returns the OFFSET in vec4 units of
// the slot just written.
inline uint32_t PushVec4(UploadBlock& block, float x, float y, float z, float w)
{
    const uint32_t vec4Off = NextVec4(block);
    block.Words.push_back(FloatBits(x));
    block.Words.push_back(FloatBits(y));
    block.Words.push_back(FloatBits(z));
    block.Words.push_back(FloatBits(w));
    return vec4Off;
}

inline uint32_t PushQuat(UploadBlock& block, const Mathematics::Quaternion& q)
{
    const auto& g = q.GetGLM();
    return PushVec4(block, g.x, g.y, g.z, g.w);
}

inline uint32_t PushVec3AsVec4(UploadBlock& block, const Mathematics::Vector3& v)
{
    return PushVec4(block, v.x, v.y, v.z, 1.0f);
}

// Pack N uint32s into a vec4-aligned block with 4 lanes per vec4. Returns
// the vec4 offset of the first 4-pack. Trailing partial pack is zero-padded.
// Shader access: `floatBitsToUint(rig.data[off + (i >> 2u)][i & 3u])`.
template <typename Iter>
inline uint32_t PushU32Packed(UploadBlock& block, Iter begin, Iter end)
{
    const uint32_t firstVec4 = NextVec4(block);
    for (auto it = begin; it != end; ++it) block.Words.push_back(static_cast<uint32_t>(*it));
    while (block.Words.size() % 4 != 0) block.Words.push_back(0);
    return firstVec4;
}

// The turn a rotation channel gives at `time`, from the sampler of the CPU path (SampleBoneChannel). Identity for a
// channel with no keys.
Mathematics::Quaternion SampleRotation(const Animation::AnimChannel& ch, float time)
{
    PoseSampleWorkspace::TRS local;
    SampleBoneChannel(ch, time, local);
    return Mathematics::Quaternion(local.r);
}

// The rest rotation of `bone`: the turn of a bone that the clip moves but does not turn, as on the CPU path.
// Identity when the skeleton has no rest rotation for the bone.
Mathematics::Quaternion RestRotation(const Animation::SkeletonData& skeleton, uint32_t bone)
{
    if (skeleton.RestRotation.size() < (static_cast<size_t>(bone) + 1) * 4u)
        return Mathematics::Quaternion::Identity();
    const float* r = &skeleton.RestRotation[static_cast<size_t>(bone) * 4u];
    return Mathematics::Quaternion(glm::quat(r[3], r[0], r[1], r[2]));
}

Mathematics::Vector3 SampleTranslation(const Animation::AnimChannel& ch, float time)
{
    PoseSampleWorkspace::TRS local;
    SampleBoneChannel(ch, time, local);
    return Mathematics::Vector3(local.t.x, local.t.y, local.t.z);
}

} // namespace

bool RetargetGPUDataStore::Initialize(GameEngine::Rendering::IDevice* device)
{
    if (!device) return false;
    m_Device = device;

    // The clip and rig buffers start at their first upload.
    m_CharsOffset = 0;
    m_CharsFlushed = false;

    if (m_CharsAllocator.IsInitialized())
        m_CharsAllocator.Shutdown();

    const auto& caps = device->GetCapabilities();
    const uint32_t slotCount = std::clamp(
        device->GetFramesInFlight(), 1u, GameEngine::Rendering::FrameBufferAllocator::kMaxRingSlots);
    const uint32_t maxChars = std::max<uint32_t>(1u, MostCharsPerFrame(caps));
    const size_t maxBytes = static_cast<size_t>(maxChars) * sizeof(GPURetargetCharacterParams);
    const size_t initialBytes = std::min(kCharsRingInitialBytes, maxBytes);
    const size_t align = CharsBufferAlignment(caps);

    if (!m_CharsAllocator.Initialize(device, initialBytes, GameEngine::Rendering::BufferUsage::Storage, slotCount,
                                     align, "RetargetChars", maxBytes))
    {
        m_Device = nullptr;
        UpdateResidentBytes();
        return false;
    }

    UpdateResidentBytes();
    return true;
}

void RetargetGPUDataStore::ReprovisionAfterDeviceRebuild()
{
    if (!m_Device)
        return;

    m_ClipData.ForgetBuffer();
    m_RigData.ForgetBuffer();
    m_RetiredBuffers.Forget();
    m_CharsAllocator.ReprovisionAfterDeviceRebuild();
    m_CharsOffset = 0;
    m_CharsFlushed = false;
    m_CharsDirty = !m_Chars.empty();
    FlushIfDirty();
}

RetargetGPUDataStore::~RetargetGPUDataStore()
{
    s_ResidentBytes.Subtract(m_ResidentBytes);
}

void RetargetGPUDataStore::Shutdown()
{
    // Detach asset-event subscriptions before tearing buffers / tables down so
    // a late-arriving event from another thread doesn't reach into a half-
    // shutdown state.
    m_ClipUnloadWatcher.Reset();
    m_MapUnloadWatcher.Reset();

    m_CharsAllocator.Shutdown();
    m_ClipData.Clear(m_RetiredBuffers);
    ++m_ClipGeneration;
    m_RigData.Clear(m_RetiredBuffers);
    if (m_Device)
        m_RetiredBuffers.DestroyAll(*m_Device);
    m_Chars.clear();
    m_ClipUploads.clear();
    m_RigPairUploads.clear();
    m_CharsOffset = 0;
    m_CharsFlushed = false;
    m_CharsDirty = false;
    m_ActiveCharCount = 0;
    m_DispatchScheduledThisFrame = false;
    m_Device = nullptr;
    UpdateResidentBytes();
}

void RetargetGPUDataStore::BeginFrame(uint32_t frameIndex)
{
    if (m_Device)
        m_RetiredBuffers.Tick(*m_Device);
    if (m_CharsAllocator.IsInitialized())
        m_CharsAllocator.BeginFrame(frameIndex);
    m_CharsOffset = 0;
    m_CharsFlushed = false;
    m_DispatchScheduledThisFrame = false;
    m_HandledRuntimes.Clear();

    // Drain queued asset-unload releases (AttachAssetEvents callbacks).
    // Swap-and-process so the release calls run outside the queue lock — the
    // dispatcher callback only takes m_PendingReleaseMutex, never the table
    // mutex (the data-store tables aren't locked; they're single-threaded
    // owned by this frame-start site + the system update wave).
    std::vector<GUID> clipReleases;
    std::vector<GUID> mapReleases;
    {
        std::lock_guard<std::mutex> lk(m_PendingReleaseMutex);
        clipReleases.swap(m_PendingClipReleases);
        mapReleases.swap(m_PendingMapReleases);
    }
    for (const auto& g : clipReleases) ReleaseClip(g);
    for (const auto& g : mapReleases)  ReleaseRigPair(g);

    // No character of this frame names a block yet, and frames in flight keep the retired buffers. A held pose names
    // an older generation and packs its clips and rig pair again (HumanoidRetargetSystem::HoldLastPose).
    const bool clearClips = m_ClipData.IsWorthClearing();
    const bool clearRigs = m_RigData.IsWorthClearing();
    if (clearClips)
    {
        m_ClipData.Clear(m_RetiredBuffers);
        m_ClipUploads.clear();
    }
    if (clearRigs)
    {
        m_RigData.Clear(m_RetiredBuffers);
        m_RigPairUploads.clear();
    }
    if (clearClips || clearRigs)
    {
        ++m_ClipGeneration;
        UpdateResidentBytes();
    }

    // Clear per-frame character params so each ticked HumanoidRetargetSystem
    // instance (main scene + each thumbnail world) starts from an empty list
    // and contributes additively via AppendCharacterParams. Without this
    // clear, the previous frame's characters would leak forward; without
    // additive semantics on the append, the second instance would wipe the
    // first (the staggering bug observed when both scene and thumbnail
    // animate the same skeleton).
    m_Chars.clear();
    m_ActiveCharCount = 0;
    m_CharsDirty = true;
}

uint64_t RetargetGPUDataStore::UploadKeyHash::operator()(const UploadKey& key) const
{
    return Hashing::HashCombine(key.Asset, (static_cast<uint64_t>(key.FirstSkeletonId) << 32) | key.SecondSkeletonId);
}

uint32_t RetargetGPUDataStore::EnsureClipUploaded(const GUID& guid, const Animation::AnimationClip& clip,
                                                  uint32_t sourceSkeletonId, uint64_t sourceStamp,
                                                  const Animation::SkeletonData& sourceSkeleton)
{
    const UploadKey key{PackGuid(guid), sourceSkeletonId, 0};
    const uint64_t clipStamp = clip.GetKeysStamp();
    const auto found = m_ClipUploads.find(key);
    if (found != m_ClipUploads.end() && found->second.FirstStamp == sourceStamp &&
        found->second.SecondStamp == clipStamp)
        return found->second.HeaderIdx;
    if (found != m_ClipUploads.end())
    {
        // The old block stays until a clear: a frame in flight or a held pose can name it.
        m_ClipData.CountDead(found->second.Words);
        m_ClipUploads.erase(found);
    }

    const auto& channels = clip.GetChannels();
    if (channels.empty()) return kRetargetInvalidIndex;

    // Group channels by the source bone that has their name, as the CPU
    // sampler binds them; stash the rotation + translation channels each
    // bone has. Of two channels on one bone the later one wins, as on the CPU.
    struct BoneChannels {
        const Animation::AnimChannel* rot = nullptr;
        const Animation::AnimChannel* trans = nullptr;
    };
    const Animation::ClipChannelBones bound = Animation::BindClipChannels(sourceSkeleton, clip);
    FlatMap<uint32_t, BoneChannels> byBone;
    for (size_t channelIndex = 0; channelIndex < channels.size(); ++channelIndex)
    {
        const uint32_t bone = bound.Bones[channelIndex];
        if (bone == UINT32_MAX)
            continue;
        const auto& ch = channels[channelIndex];
        // Scale channels are ignored for retarget — humanoid animation never
        // uses them at runtime; the rest scale carries through unchanged.
        if (ch.path == Animation::AnimPath::Rotation) byBone.GetOrInsert(bone).rot = &ch;
        else if (ch.path == Animation::AnimPath::Translation) byBone.GetOrInsert(bone).trans = &ch;
    }
    if (byBone.Empty()) return kRetargetInvalidIndex;

    const float duration = std::max(1.0f / kRetargetClipSampleRate, clip.GetDuration());
    const uint32_t sampleCount = std::max<uint32_t>(2u,
        static_cast<uint32_t>(std::ceil(duration * kRetargetClipSampleRate)) + 1u);

    // Layout: [GPURetargetClipHeader (8 uints)] [GPURetargetClipBoneRec[N] (4 uints each)]
    //         [vec4 sample stream: rot+trans interleaved per sample, all bones contiguous]
    //
    // The shader treats the ENTIRE clip buffer as a vec4[] flat array;
    // offsets stored in headers/records are vec4 indices.

    // Reserve header.
    constexpr uint32_t kHeaderVec4Size = sizeof(GPURetargetClipHeader) / 16; // 32B = 2 vec4
    constexpr uint32_t kBoneRecVec4Size = sizeof(GPURetargetClipBoneRec) / 16; // 16B = 1 vec4
    static_assert(sizeof(GPURetargetClipHeader) == 32 && sizeof(GPURetargetClipBoneRec) == 16);

    UploadBlock block = m_ClipData.BeginBlock();
    const uint32_t headerVec4Off = NextVec4(block);
    const uint32_t boneCount = static_cast<uint32_t>(byBone.Size());

    // SAMPLE-MAJOR layout: all rotations for sample 0 across bones,
    // then all translations for sample 0 (hip-only — see channelMask), then
    // sample 1, ..., for cache-friendly parallel sampling. The shader's
    // Phase 1b loop has each thread handle a different bone at the same
    // clipTime; sample-major puts those reads on adjacent vec4 slots so
    // a single warp's reads coalesce into one cache line.
    //
    // Layout per sample stride:
    //   [bone0.rot, bone1.rot, ..., boneN-1.rot]                   (N vec4)
    //   [hipBone.trans] only if any bone has translation channel    (0 or 1 vec4)
    // Total per sample = N + transBoneCount vec4. Since only the hip
    // typically has translation, transBoneCount is 0 or 1 in practice.
    //
    // bone-rec carries (boneIndex, slotIndexWithinSampleStride) where the
    // slot index is the bone's position in the per-sample rotation block,
    // and channelMask carries whether that bone also writes a translation
    // slot in this clip's translation block.

    // FlatMap iterates in key order, so the bones are in ascending index order.
    std::vector<uint32_t> boneIndices;
    boneIndices.reserve(boneCount);
    for (const auto& entry : byBone) boneIndices.push_back(entry.first);

    // Identify translation bones (subset of boneIndices). Per the v3 plan
    // (§5 retarget_full.comp Phase 3) only the hip's translation is
    // consumed, but we keep the layout flexible: any bone whose channel
    // pair has a translation channel gets a slot.
    std::vector<uint32_t> transBoneIndices; // boneIdx values that have trans channel
    transBoneIndices.reserve(boneCount);
    for (uint32_t bi : boneIndices)
        if (byBone.Find(bi)->trans) transBoneIndices.push_back(bi);
    const uint32_t transCount = static_cast<uint32_t>(transBoneIndices.size());

    const uint32_t sampleStrideVec4 = boneCount + transCount;
    const uint32_t firstSampleVec4Block = headerVec4Off + kHeaderVec4Size + boneCount * kBoneRecVec4Size;

    block.Words.reserve((kHeaderVec4Size + boneCount * kBoneRecVec4Size + sampleStrideVec4 * sampleCount) * 4);

    // Header. Backfilled after — for now reserve the slot.
    GPURetargetClipHeader hdr{};
    hdr.firstSampleVec4 = firstSampleVec4Block;
    hdr.sampleCount     = sampleCount;
    hdr.boneCount       = boneCount;
    hdr.duration        = duration;
    hdr.firstBoneVec4   = headerVec4Off + kHeaderVec4Size;
    hdr.transCount      = transCount;
    for (uint32_t i = 0; i < kHeaderVec4Size * 4; ++i) block.Words.push_back(0);

    // Bone records. boneSlot identifies the bone's position in the
    // per-sample rotation block; transSlot points into the translation
    // block (kRetargetInvalidIndex if no translation channel for this bone).
    FlatMap<uint32_t, uint32_t> transSlotByBone;
    transSlotByBone.Reserve(transCount);
    for (uint32_t i = 0; i < transCount; ++i)
        transSlotByBone.InsertOrAssign(transBoneIndices[i], i);
    for (uint32_t bi = 0; bi < boneCount; ++bi)
    {
        const uint32_t boneIdx = boneIndices[bi];
        GPURetargetClipBoneRec rec{};
        rec.boneIndex   = boneIdx;
        rec.boneSlot    = bi;
        const uint32_t* transSlot = transSlotByBone.Find(boneIdx);
        rec.transSlot   = transSlot ? *transSlot : kRetargetInvalidIndex;
        for (uint32_t i = 0; i < kBoneRecVec4Size * 4; ++i)
            block.Words.push_back(reinterpret_cast<const uint32_t*>(&rec)[i]);
    }

    // Sample stream — sample-major. For each uniform-time sample s:
    //   write boneCount rotation vec4s in boneIndices[] order,
    //   followed by transCount translation vec4s in transBoneIndices[] order.
    for (uint32_t s = 0; s < sampleCount; ++s)
    {
        // The kernel reads sample s at s / (sampleCount - 1) of the duration (clipSampleAt in retarget_full.comp).
        const float t = duration * static_cast<float>(s) / static_cast<float>(sampleCount - 1u);
        for (uint32_t bi = 0; bi < boneCount; ++bi)
        {
            const auto& chans = *byBone.Find(boneIndices[bi]);
            const Mathematics::Quaternion rot =
                chans.rot ? SampleRotation(*chans.rot, t) : RestRotation(sourceSkeleton, boneIndices[bi]);
            PushQuat(block, rot);
        }
        for (uint32_t ti = 0; ti < transCount; ++ti)
        {
            const auto& chans = *byBone.Find(transBoneIndices[ti]);
            const Mathematics::Vector3 trans =
                chans.trans ? SampleTranslation(*chans.trans, t) : Mathematics::Vector3(0,0,0);
            PushVec3AsVec4(block, trans);
        }
    }

    // Backfill the header into the reserved slot.
    std::memcpy(block.Words.data(), &hdr, sizeof(hdr));
    const uint32_t words = static_cast<uint32_t>(block.Words.size());
    m_ClipData.Append(std::move(block));

    // Index returned to the caller is the vec4 offset of the header in
    // clipBuf — the shader fetches the header struct via two vec4 loads at
    // [clipHeaderIdx + 0] and [clipHeaderIdx + 1].
    m_ClipUploads[key] = Upload{headerVec4Off, sourceStamp, clipStamp, words};
    UpdateResidentBytes();
    return headerVec4Off;
}

uint32_t RetargetGPUDataStore::EnsureRigPairUploaded(const RetargetRigPairKey& pair,
                                                     const Animation::RetargetNode& built,
                                                     const Animation::SkeletonData& tgtSkel,
                                                     uint32_t skinJointCount)
{
    const UploadKey key{PackGuid(pair.Map), pair.SourceSkeletonId, pair.TargetSkeletonId};
    const auto found = m_RigPairUploads.find(key);
    if (found != m_RigPairUploads.end() && found->second.FirstStamp == pair.SourceStamp &&
        found->second.SecondStamp == pair.TargetStamp && found->second.MapStamp == pair.MapStamp &&
        found->second.RigsHash == pair.RigsHash)
        return found->second.HeaderIdx;
    if (found != m_RigPairUploads.end())
    {
        // The old block stays until a clear: a frame in flight or a held pose can name it.
        m_RigData.CountDead(found->second.Words);
        m_RigPairUploads.erase(found);
    }

    Animation::RetargetNode::GPUExport ex;
    built.ExportForGPU(ex);
    if (ex.SourceBoneCount == 0 || ex.TargetBoneCount == 0) return kRetargetInvalidIndex;
    // The kernel holds at most kRetargetMaxBones bones a skeleton. A larger pair is refused once, with one line, and
    // the refusal is kept under the pair's stamps: its characters are evaluated on the CPU.
    if (ex.SourceBoneCount > kRetargetMaxBones || ex.TargetBoneCount > kRetargetMaxBones)
    {
        Logger::Log::Warning("[RetargetGPUDataStore] the rig pair of map {} has {} source and {} target bones, more "
                             "than the {} that the GPU retarget holds: its characters are retargeted on the CPU",
                             pair.Map.ToString(), ex.SourceBoneCount, ex.TargetBoneCount, kRetargetMaxBones);
        m_RigPairUploads[key] = Upload{kRetargetInvalidIndex, pair.SourceStamp, pair.TargetStamp, 0, pair.MapStamp,
                                       pair.RigsHash};
        return kRetargetInvalidIndex;
    }

    // Header reservation. GPURigPairHeader is 96 bytes = 6 vec4. We push it
    // last (after data is written and we know all the offsets), so reserve
    // the slot first by inserting placeholder zeros.
    constexpr uint32_t kHeaderVec4Size = sizeof(GPURigPairHeader) / 16;
    static_assert(sizeof(GPURigPairHeader) == 96);
    UploadBlock block = m_RigData.BeginBlock();
    const uint32_t headerVec4Off = NextVec4(block);
    for (uint32_t i = 0; i < kHeaderVec4Size * 4; ++i) block.Words.push_back(0);

    GPURigPairHeader hdr{};
    hdr.srcBoneCount   = ex.SourceBoneCount;
    hdr.tgtBoneCount   = ex.TargetBoneCount;
    hdr.skinJointCount = skinJointCount;

    // Helper: convert int32 (with -1 = no parent) to packed uint (with
    // kRetargetInvalidIndex sentinel).
    auto sentinelize = [](int32 v) -> uint32_t {
        return (v < 0) ? kRetargetInvalidIndex : static_cast<uint32_t>(v);
    };

    // Source skeleton.
    {
        std::vector<uint32_t> packedParents;
        packedParents.reserve(ex.SourceBoneCount);
        for (int32 p : ex.SourceParent) packedParents.push_back(sentinelize(p));
        hdr.srcParentIndices = PushU32Packed(block, packedParents.begin(), packedParents.end());
        hdr.srcDepthSortedTopo = PushU32Packed(block, ex.SourceTopo.begin(), ex.SourceTopo.end());
        const uint32_t restRotOff = NextVec4(block);
        for (const auto& q : ex.SourceRestRot) PushQuat(block, q);
        hdr.srcRestRot = restRotOff;
    }

    // Target skeleton.
    {
        std::vector<uint32_t> packedParents;
        packedParents.reserve(ex.TargetBoneCount);
        for (int32 p : ex.TargetParent) packedParents.push_back(sentinelize(p));
        hdr.tgtParentIndices = PushU32Packed(block, packedParents.begin(), packedParents.end());
        hdr.tgtDepthSortedTopo = PushU32Packed(block, ex.TargetTopo.begin(), ex.TargetTopo.end());

        const uint32_t bindLocalOff = NextVec4(block);
        for (const auto& q : ex.TargetBindLocal) PushQuat(block, q);
        hdr.tgtBindLocal = bindLocalOff;

        const uint32_t restPosOff = NextVec4(block);
        for (const auto& v : ex.TargetRestPos) PushVec3AsVec4(block, v);
        hdr.tgtRestPos = restPosOff;

        const uint32_t restScaleOff = NextVec4(block);
        for (const auto& v : ex.TargetRestScale) PushVec3AsVec4(block, v);
        hdr.tgtRestScale = restScaleOff;
    }

    // Per-target-bone routing: mapped and followed bones.
    hdr.tgtSrcIdx = PushU32Packed(block, ex.TargetSourceIdx.begin(), ex.TargetSourceIdx.end());
    {
        const uint32_t bindCorrOff = NextVec4(block);
        for (const auto& q : ex.TargetBindCorrection) PushQuat(block, q);
        hdr.tgtBindCorrection = bindCorrOff;
    }

    // Translation.
    hdr.srcHipBoneIndex = (ex.SourceHipBoneIndex == ~0u) ? kRetargetInvalidIndex : ex.SourceHipBoneIndex;
    hdr.tgtHipBoneIndex = (ex.TargetHipBoneIndex == ~0u) ? kRetargetInvalidIndex : ex.TargetHipBoneIndex;
    hdr.srcHipRestPos[0] = ex.SourceHipRestPos.x;
    hdr.srcHipRestPos[1] = ex.SourceHipRestPos.y;
    hdr.srcHipRestPos[2] = ex.SourceHipRestPos.z;
    {
        const uint32_t hipMapOff = NextVec4(block);
        const uint32_t ancestorCount = static_cast<uint32_t>(ex.HipSourceAncestors.size());
        for (int column = 0; column < 3; ++column)
        {
            const glm::vec3& c = ex.HipModelToTargetParents[column];
            PushVec4(block, c.x, c.y, c.z, column == 0 ? std::bit_cast<float>(ancestorCount) : 0.0f);
        }
        for (uint32_t i = 0; i < ancestorCount; ++i)
        {
            const Mathematics::Vector3& scale = ex.HipSourceAncestorScales[i];
            PushVec4(block, scale.x, scale.y, scale.z, std::bit_cast<float>(ex.HipSourceAncestors[i]));
        }
        hdr.hipTranslationMap = hipMapOff;
    }
    hdr.translationTgtBones     = ex.TranslationTargetBones.empty()
        ? 0u
        : PushU32Packed(block, ex.TranslationTargetBones.begin(), ex.TranslationTargetBones.end());
    hdr.translationTgtBoneCount = static_cast<uint32_t>(ex.TranslationTargetBones.size());

    // Skinning data sourced directly from SkeletonData (no recomputation).

    // Inverse-bind matrices: SkeletonData carries them precomputed per bone.
    // Falls back to identity ONLY in debug paths (synthetic skeletons used in
    // unit tests); production rigs always populate this.
    {
        const uint32_t invBindOff = NextVec4(block);
        const size_t expectedFloats = static_cast<size_t>(ex.TargetBoneCount) * 16;
        if (tgtSkel.InverseBind.size() >= expectedFloats)
        {
            for (uint32_t b = 0; b < ex.TargetBoneCount; ++b)
            {
                const float* p = tgtSkel.InverseBind.data() + b * 16;
                for (int i = 0; i < 16; i += 4)
                    PushVec4(block, p[i], p[i + 1], p[i + 2], p[i + 3]);
            }
        }
        else
        {
            Logger::Log::Warning("[RetargetGPUDataStore] tgtSkel.InverseBind missing for rig pair "
                                  "(expected {} floats, got {}). Producing identity skinning matrices — "
                                  "renderer output will be wrong.",
                                  expectedFloats, tgtSkel.InverseBind.size());
            for (uint32_t b = 0; b < ex.TargetBoneCount; ++b)
            {
                PushVec4(block, 1, 0, 0, 0);
                PushVec4(block, 0, 1, 0, 0);
                PushVec4(block, 0, 0, 1, 0);
                PushVec4(block, 0, 0, 0, 1);
            }
        }
        hdr.tgtInverseBind = invBindOff;
    }

    // Joint-node table: skin-joint -> tgt-skeleton-bone.
    //
    // FBX-imported skeletons sometimes leave JointNodes empty + SkinJointCount=0;
    // their CPU BuildPoseToSkinMatrices falls back to "joint j == bone j"
    // identity mapping. Mirror that here when caller passes skinJointCount
    // == BoneCount but JointNodes is empty.
    if (tgtSkel.JointNodes.empty() && skinJointCount == tgtSkel.BoneCount)
    {
        std::vector<uint32_t> identityMap(skinJointCount);
        for (uint32_t j = 0; j < skinJointCount; ++j) identityMap[j] = j;
        hdr.tgtJointNodes = PushU32Packed(block, identityMap.begin(), identityMap.end());
    }
    else if (tgtSkel.JointNodes.size() == skinJointCount)
    {
        hdr.tgtJointNodes = PushU32Packed(block, tgtSkel.JointNodes.begin(), tgtSkel.JointNodes.end());
    }
    else
    {
        Logger::Log::Error("[RetargetGPUDataStore] JointNodes size mismatch: tgtSkel has {} entries, "
                            "caller passed skinJointCount={} (BoneCount={}). GPU upload aborted.",
                            tgtSkel.JointNodes.size(), skinJointCount, tgtSkel.BoneCount);
        return kRetargetInvalidIndex;
    }

    // Mesh root inverse: invert SkeletonData's MeshRootWorld at upload time.
    // An FBX mesh node at a non-identity world transform needs it to skin in
    // place; glTF and .blend keep MeshRootWorld at identity.
    {
        const uint32_t mriOff = NextVec4(block);
        const glm::mat4 mri = glm::inverse(tgtSkel.MeshRootWorld.GetGLM());
        const float* p = reinterpret_cast<const float*>(&mri);
        for (int i = 0; i < 16; i += 4)
            PushVec4(block, p[i], p[i + 1], p[i + 2], p[i + 3]);
        hdr.tgtMeshRootInverse = mriOff;
    }

    // Backfill the header into the reserved slot.
    std::memcpy(block.Words.data(), &hdr, sizeof(hdr));
    const uint32_t words = static_cast<uint32_t>(block.Words.size());
    m_RigData.Append(std::move(block));

    m_RigPairUploads[key] = Upload{headerVec4Off, pair.SourceStamp, pair.TargetStamp, words, pair.MapStamp,
                                   pair.RigsHash};
    UpdateResidentBytes();
    return headerVec4Off;
}

uint32_t RetargetGPUDataStore::ResolveClipIdx(const GUID& guid, uint32_t sourceSkeletonId) const
{
    const auto it = m_ClipUploads.find(UploadKey{PackGuid(guid), sourceSkeletonId, 0});
    return (it != m_ClipUploads.end()) ? it->second.HeaderIdx : kRetargetInvalidIndex;
}

uint32_t RetargetGPUDataStore::ResolveRigPairIdx(const RetargetRigPairKey& pair) const
{
    const auto it = m_RigPairUploads.find(UploadKey{PackGuid(pair.Map), pair.SourceSkeletonId, pair.TargetSkeletonId});
    return (it != m_RigPairUploads.end()) ? it->second.HeaderIdx : kRetargetInvalidIndex;
}

void RetargetGPUDataStore::ReleaseClip(const GUID& guid)
{
    // The clip's blocks count as dead and stay until a clear of the clip data.
    const uint64_t asset = PackGuid(guid);
    std::erase_if(m_ClipUploads, [this, asset](const auto& entry) {
        if (entry.first.Asset != asset)
            return false;
        m_ClipData.CountDead(entry.second.Words);
        return true;
    });
}

void RetargetGPUDataStore::ReleaseRigPair(const GUID& mapGuid)
{
    const uint64_t asset = PackGuid(mapGuid);
    std::erase_if(m_RigPairUploads, [this, asset](const auto& entry) {
        if (entry.first.Asset != asset)
            return false;
        m_RigData.CountDead(entry.second.Words);
        return true;
    });
}

void RetargetGPUDataStore::AttachAssetEvents(AssetEventDispatcher& dispatcher)
{
    // Idempotent — replaces any previous subscription. The Reset() inside the
    // assignment-from-rvalue path of AssetReloadInvalidator handles cleanup of
    // the prior callback handle, so calling this twice (e.g. after a hot-
    // reload of AssetManager itself) doesn't accumulate dispatcher slots.
    //
    // AssetEventDispatcher fires synchronously on whoever called DispatchEvent
    // (typically the asset thread). The system thread mutates the same
    // GUID->headerIdx tables via EnsureClipUploaded / EnsureRigPairUploaded.
    // Direct mutation from the callback would race; instead, the callback only
    // queues the GUID and BeginFrame drains the queue from the single-threaded
    // frame-start site. Mirrors the deferred-queue pattern at
    // HumanoidRetargetSystem.cpp:323-337.
    m_ClipUnloadWatcher = AssetReloadInvalidator(
        dispatcher, AssetType::Animation,
        [this](const GUID& guid) {
            std::lock_guard<std::mutex> lk(m_PendingReleaseMutex);
            m_PendingClipReleases.push_back(guid);
        });

    m_MapUnloadWatcher = AssetReloadInvalidator(
        dispatcher, AssetType::RetargetMap,
        [this](const GUID& guid) {
            std::lock_guard<std::mutex> lk(m_PendingReleaseMutex);
            m_PendingMapReleases.push_back(guid);
        });
}

void RetargetGPUDataStore::AppendCharacterParams(std::span<const GPURetargetCharacterParams> params)
{
    m_Chars.insert(m_Chars.end(), params.begin(), params.end());
    m_ActiveCharCount = static_cast<uint32_t>(m_Chars.size());
    m_CharsDirty = true;
    UpdateResidentBytes();
}

GameEngine::Rendering::BufferHandle RetargetGPUDataStore::GetCharsBuffer() const
{
    if (!m_CharsAllocator.IsInitialized() || !m_CharsFlushed)
        return {};
    return m_CharsAllocator.GetCurrentBuffer();
}

void RetargetGPUDataStore::FlushUploads(GameEngine::Rendering::CommandList& commands)
{
    if (!m_Device)
        return;
    m_ClipData.Flush(*m_Device, commands, m_RetiredBuffers);
    m_RigData.Flush(*m_Device, commands, m_RetiredBuffers);
    UpdateResidentBytes();
}

void RetargetGPUDataStore::FlushIfDirty()
{
    if (!m_Device) return;

    if (m_CharsDirty)
    {
        const size_t bytes = m_Chars.size() * sizeof(GPURetargetCharacterParams);
        if (bytes > 0 && m_CharsAllocator.IsInitialized())
        {
            m_CharsAllocator.Reserve(bytes);
            const auto alloc = m_CharsAllocator.Allocate(bytes);
            if (alloc.IsValid())
            {
                std::memcpy(alloc.ptr, m_Chars.data(), alloc.size);
                m_CharsOffset = alloc.offset;
                m_CharsFlushed = true;
            }
            else
            {
                Logger::Log::Warning(
                    "[RetargetGPUDataStore] Failed to allocate {} bytes in RetargetChars ring.", bytes);
                m_CharsOffset = 0;
                m_CharsFlushed = false;
            }
        }
        else
        {
            m_CharsOffset = 0;
            m_CharsFlushed = false;
        }
        m_CharsDirty = false;
    }

    UpdateResidentBytes();
}

void RetargetGPUDataStore::UpdateResidentBytes()
{
    const uint64_t cpuBytes =
        m_ClipData.SizeBytes()
      + m_RigData.SizeBytes()
      + m_Chars.size() * sizeof(GPURetargetCharacterParams);
    const uint64_t charsDevBytes =
        static_cast<uint64_t>(m_CharsAllocator.GetCapacity()) * m_CharsAllocator.GetSlotCount();
    const uint64_t devBytes =
        static_cast<uint64_t>(m_ClipData.CapacityBytes()) +
        static_cast<uint64_t>(m_RigData.CapacityBytes()) +
        charsDevBytes;
    const uint64_t newBytes = std::max(cpuBytes, devBytes);

    if (newBytes > m_ResidentBytes)
        s_ResidentBytes.Add(newBytes - m_ResidentBytes);
    else if (newBytes < m_ResidentBytes)
        s_ResidentBytes.Subtract(m_ResidentBytes - newBytes);
    m_ResidentBytes = newBytes;
}

}}} // namespace GameEngine::Engine::Renderer
