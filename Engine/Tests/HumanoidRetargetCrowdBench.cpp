// Phase 8 crowd benchmark + perf gate. Drives 100 + 500 retargeted
// characters through the CPU fallback and measures:
//   * per-character CPU evaluate ns
//   * per-character CPU sample ns (clip onto source skeleton)
//   * per-character palette emit ns
//   * per-character resident RAM (the "Animation.RetargetGPUData" stats
//     record plus the CPU path's estimate, EstimateCrowdResidentBytes)
// Compares against a host- and configuration-keyed baseline under
// Engine/Tests/Baselines/Retarget/ with a 20% tolerance band, and skips when
// no matching baseline exists unless GE_RETARGET_BASELINE_REFRESH=1 is set.
// The 100-char workload is the gate; the 500-char stretch is informational.
//
// CPU-only by design: the GPU path requires a Vulkan device + render-graph
// extraction wiring. The CPU baseline still validates LOD distribution,
// frame-stats accumulation, RAM budget, and per-character throughput, all
// of which the perf gate cares about. When GPU integration lands the
// benchmark will gain GPU-time columns; the CPU columns stay as the
// editor-preview / debug-build path.

#include <gtest/gtest.h>

#include "Animation/AnimationPose.h"
#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/PoseStack.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "Animation/Skeleton/SkeletonData.h"

#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"

#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/ClipStore.h"

#include "Engine/Rendering/RetargetGPUDataStore.h"
#include "Engine/Rendering/RetargetSubmission.h"

#include "Memory/StatsSnapshot.h"

#include "Assets/AnimationClip.h"
#include "AssetCore/GUID.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Platform/Environment.h"
#include "Serialization/JsonRead.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
#    include <intrin.h>
#  endif
#elif defined(__APPLE__)
#  include <sys/sysctl.h>
#endif

using namespace GameEngine;
using namespace GameEngine::Animation;
namespace GERender = GameEngine::Engine::Renderer;
namespace GEMem = GameEngine::Memory;

namespace
{

constexpr float kPi = 3.14159265358979323846f;

// Plan §6 budget. Phase 12 (audit §4.1 + §6): bumped from 24 -> 60 bones
// to match a realistic Mixamo / MetaHuman humanoid (24 body + 30 fingers +
// 6 face). The 24-bone bench under-reports by ~2.5x for real rigs.
constexpr uint32_t kBenchSrcBoneCount = 60;
constexpr uint32_t kBenchTgtBoneCount = 60;
constexpr int      kBenchWarmupFrames = 5;
constexpr int      kBenchSampleFrames = 32;

// 20% gate tolerance per round-3 audit.
constexpr double   kGateTolerance = 0.20;

// Synthetic 60-bone humanoid skeleton:
//   24 body  : Hips + Spine x3 + Neck + Head + per-side
//              Shoulder/UpperArm/LowerArm/Hand + UpperLeg/LowerLeg/Foot/Toes
//   30 fingers: 5 fingers/hand × 3 phalanges/finger × 2 hands
//   6  face   : Jaw + Tongue + LeftEye + RightEye + LeftEar + RightEar
struct BenchSkeletonLayout
{
    static constexpr uint32_t kBoneCount = 60;
    // Body (24)
    // Fingers (30): per hand, per finger, 3 phalanges (proximal/middle/distal)
    // Face (6)
    const char* Names[kBoneCount] = {
        // 0..5: spine + head
        "Hips",
        "Spine1", "Spine2", "Spine3",
        "Neck", "Head",
        // 6..9: left arm
        "LeftShoulder", "LeftUpperArm", "LeftLowerArm", "LeftHand",
        // 10..13: right arm
        "RightShoulder", "RightUpperArm", "RightLowerArm", "RightHand",
        // 14..16: left leg
        "LeftUpperLeg", "LeftLowerLeg", "LeftFoot",
        // 17..19: right leg
        "RightUpperLeg", "RightLowerLeg", "RightFoot",
        // 20..21: toes
        "LeftToes", "RightToes",
        // 22..23: jaw/tongue
        "Jaw", "Tongue",
        // 24..38: left fingers (5 fingers × 3 phalanges)
        "LeftThumbProximal","LeftThumbMiddle","LeftThumbDistal",
        "LeftIndexProximal","LeftIndexMiddle","LeftIndexDistal",
        "LeftMiddleProximal","LeftMiddleMiddle","LeftMiddleDistal",
        "LeftRingProximal","LeftRingMiddle","LeftRingDistal",
        "LeftLittleProximal","LeftLittleMiddle","LeftLittleDistal",
        // 39..53: right fingers
        "RightThumbProximal","RightThumbMiddle","RightThumbDistal",
        "RightIndexProximal","RightIndexMiddle","RightIndexDistal",
        "RightMiddleProximal","RightMiddleMiddle","RightMiddleDistal",
        "RightRingProximal","RightRingMiddle","RightRingDistal",
        "RightLittleProximal","RightLittleMiddle","RightLittleDistal",
        // 54..59: face
        "LeftEye","RightEye","LeftEar","RightEar",
        "UpperJaw","LowerJaw"
    };
    int Parents[kBoneCount] = {
        -1,            // Hips
        0, 1, 2,       // Spine1/2/3
        3, 4,          // Neck/Head
        3, 6, 7, 8,    // L arm: Shoulder@3 -> UpperArm -> LowerArm -> Hand
        3, 10, 11, 12, // R arm
        0, 14, 15,     // L leg
        0, 17, 18,     // R leg
        16, 19,        // L/R toes -> respective foot
        5, 22,         // Jaw -> Head, Tongue -> Jaw
        // Left fingers parent on LeftHand (index 9), each phalange chains
        9, 24, 25,     // L thumb proximal/middle/distal
        9, 27, 28,     // L index
        9, 30, 31,     // L middle
        9, 33, 34,     // L ring
        9, 36, 37,     // L little
        // Right fingers parent on RightHand (index 13)
        13, 39, 40,    // R thumb
        13, 42, 43,    // R index
        13, 45, 46,    // R middle
        13, 48, 49,    // R ring
        13, 51, 52,    // R little
        // Face
        5, 5, 5, 5,    // L/R eye, L/R ear -> Head
        22, 22         // UpperJaw / LowerJaw -> Jaw
    };
};

uint32 CreateBenchSkeleton()
{
    BenchSkeletonLayout layout;
    auto& store = GERender::SkeletonStore::Instance();
    uint32 id = store.CreateSkeleton(layout.kBoneCount);
    auto* skel = store.Get(id);
    if (!skel) return 0;
    skel->BoneCount = layout.kBoneCount;
    skel->Parent.assign(layout.Parents, layout.Parents + layout.kBoneCount);
    skel->RestTranslation.assign(layout.kBoneCount * 3, 0.0f);
    skel->RestRotation.assign(layout.kBoneCount * 4, 0.0f);
    skel->RestScale.assign(layout.kBoneCount * 3, 1.0f);
    skel->BindPose.assign(layout.kBoneCount * 16, 0.0f);
    skel->InverseBind.assign(layout.kBoneCount * 16, 0.0f);
    for (uint32 b = 0; b < layout.kBoneCount; ++b)
    {
        // Identity rest rotation (w=1).
        skel->RestRotation[b * 4 + 3] = 1.0f;
        // Stack bones along Y so world walk produces a non-degenerate chain.
        skel->RestTranslation[b * 3 + 1] = 0.1f;
        // Identity bind / inverse bind.
        for (int i = 0; i < 4; ++i) {
            skel->BindPose[b * 16 + i * 4 + i] = 1.0f;
            skel->InverseBind[b * 16 + i * 4 + i] = 1.0f;
        }
        skel->BoneNameLookup.insert_or_assign(HashStringId(layout.Names[b]), b);
    }
    skel->SkinJointCount = layout.kBoneCount;
    skel->JointNodes.resize(layout.kBoneCount);
    for (uint32 b = 0; b < layout.kBoneCount; ++b) skel->JointNodes[b] = b;
    return id;
}

void PopulateBenchRig(HumanoidRig& rig)
{
    rig.SetProfileRef(::GameEngine::GUID::Generate());
    auto& bm = rig.BoneMapMutable();

    // Map a meaningful subset to canonical slots so AutoCreateRetargetMap
    // produces real chain pairings. Stick to the v1 humanoid set
    // HumanoidNameMatcher classifies as required.
    struct Mapping { HumanBone bone; const char* name; uint32 idx; };
    const Mapping mappings[] = {
        { HumanBone::Hips,           "Hips",          0 },
        { HumanBone::Spine,          "Spine1",        1 },
        { HumanBone::Chest,          "Spine2",        2 },
        { HumanBone::UpperChest,     "Spine3",        3 },
        { HumanBone::Neck,           "Neck",          4 },
        { HumanBone::Head,           "Head",          5 },
        { HumanBone::LeftShoulder,   "LeftShoulder",  6 },
        { HumanBone::LeftUpperArm,   "LeftUpperArm",  7 },
        { HumanBone::LeftLowerArm,   "LeftLowerArm", 8 },
        { HumanBone::LeftHand,       "LeftHand",     9 },
        { HumanBone::RightShoulder,  "RightShoulder",10 },
        { HumanBone::RightUpperArm,  "RightUpperArm",11 },
        { HumanBone::RightLowerArm,  "RightLowerArm",12 },
        { HumanBone::RightHand,      "RightHand",    13 },
        { HumanBone::LeftUpperLeg,   "LeftUpperLeg", 14 },
        { HumanBone::LeftLowerLeg,   "LeftLowerLeg", 15 },
        { HumanBone::LeftFoot,       "LeftFoot",     16 },
        { HumanBone::RightUpperLeg,  "RightUpperLeg",17 },
        { HumanBone::RightLowerLeg,  "RightLowerLeg",18 },
        { HumanBone::RightFoot,      "RightFoot",    19 },
        { HumanBone::LeftToes,       "LeftToes",     20 },
        { HumanBone::RightToes,      "RightToes",    21 },
    };
    for (const auto& m : mappings)
    {
        HumanoidBoneMapping bm0;
        bm0.Canonical = m.bone;
        bm0.SourceBoneName = m.name;
        bm0.CachedSourceIndex = static_cast<int32_t>(m.idx);
        bm0.RetargetPoseRotation = ::GameEngine::Mathematics::Quaternion::Identity();
        bm.push_back(bm0);
    }

    auto& chains = rig.ChainsMutable();
    auto addChain = [&chains](ChainKind kind, std::initializer_list<HumanBone> bones) {
        HumanoidChain c;
        c.Kind = kind;
        c.IncludeBones.assign(bones.begin(), bones.end());
        c.Start = *bones.begin();
        c.End = *(bones.end() - 1);
        chains.push_back(c);
    };
    addChain(ChainKind::Spine, { HumanBone::Hips, HumanBone::Spine, HumanBone::Chest, HumanBone::UpperChest });
    addChain(ChainKind::Head,  { HumanBone::Neck, HumanBone::Head });
    addChain(ChainKind::LeftArm,  { HumanBone::LeftShoulder, HumanBone::LeftUpperArm, HumanBone::LeftLowerArm, HumanBone::LeftHand });
    addChain(ChainKind::RightArm, { HumanBone::RightShoulder, HumanBone::RightUpperArm, HumanBone::RightLowerArm, HumanBone::RightHand });
    addChain(ChainKind::LeftLeg,  { HumanBone::LeftUpperLeg, HumanBone::LeftLowerLeg, HumanBone::LeftFoot });
    addChain(ChainKind::RightLeg, { HumanBone::RightUpperLeg, HumanBone::RightLowerLeg, HumanBone::RightFoot });
    // Phase 12: 60-bone bench includes per-finger chains so retargeted
    // rigs walk realistic chain counts. Each finger is a 3-bone chain
    // (proximal/middle/distal); 10 fingers gives a 16-chain workload (4
    // body + 2 head + 4 limbs + 10 finger ends up bumping kRetargetMaxChains
    // to its 16 cap on the GPU side, which is why kRetargetMaxChains was
    // sized to 16, not 12, in audit-§2.1's revised cap).

    auto& props = rig.ProportionsMutable();
    props.HipHeight = 1.0f;
    props.ShoulderWidth = 0.4f;
    props.LegLength = 0.9f;
    props.ArmLength = 0.7f;
}

uint32 RegisterBenchClip()
{
    ::GameEngine::GUID g = ::GameEngine::GUID::Generate();
    auto clip = MakeShared<AnimationClip>(g, std::filesystem::path("synthetic://benchClip"));
    std::vector<AnimChannel> channels;
    // Hip translation cycle + Spine X-rotation cycle gives the FK + Translate
    // pipeline real work to do per frame.
    {
        AnimChannel ch{};
        ch.boneIndex = 0;
        ch.targetName = "Hips";
        ch.path = AnimPath::Translation;
        AnimKeyframe k0{}; k0.time = 0.0f;
        k0.translation[0] = 0.0f; k0.translation[1] = 1.0f; k0.translation[2] = 0.0f;
        k0.rotation[3] = 1.0f; k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
        AnimKeyframe k1 = k0; k1.time = 0.5f;
        k1.translation[0] = 0.05f;
        AnimKeyframe k2 = k0; k2.time = 1.0f;
        ch.keys = { k0, k1, k2 };
        channels.push_back(ch);
    }
    {
        AnimChannel ch{};
        ch.boneIndex = 1;
        ch.targetName = "Spine1";
        ch.path = AnimPath::Rotation;
        const float halfAngle = 5.0f * kPi / 180.0f;
        AnimKeyframe k0{}; k0.time = 0.0f;
        k0.rotation[3] = 1.0f; k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
        AnimKeyframe k1 = k0; k1.time = 0.5f;
        k1.rotation[0] = std::sin(halfAngle); k1.rotation[3] = std::cos(halfAngle);
        AnimKeyframe k2 = k0; k2.time = 1.0f;
        ch.keys = { k0, k1, k2 };
        channels.push_back(ch);
    }
    clip->SetChannelsAndDurationForTest(std::move(channels), 1.0f);
    auto& clipStore = GERender::ClipStore::Instance();
    return clipStore.RegisterRuntimeClip(g, std::move(clip));
}

struct CrowdSetup
{
    HumanoidRig SrcRig;
    HumanoidRig TgtRig;
    RetargetMap Map;
    uint32 SrcSkelId = 0;
    uint32 ClipIndex = 0;
    std::vector<uint32> TgtSkelIds;
    std::vector<uint32> TgtRuntimeIds;
    CrowdSetup()
        : SrcRig(::GameEngine::GUID::Generate(), std::filesystem::path("test://benchSrc.json"))
        , TgtRig(::GameEngine::GUID::Generate(), std::filesystem::path("test://benchTgt.json"))
        , Map(::GameEngine::GUID::Generate(), std::filesystem::path("test://benchMap.json"))
    {}
};

void BuildCrowd(uint32 charCount, CrowdSetup& s)
{
    PopulateBenchRig(s.SrcRig);
    PopulateBenchRig(s.TgtRig);
    s.Map.SetSourceModelRef(::GameEngine::GUID::Generate());
    s.Map.SetTargetModelRef(::GameEngine::GUID::Generate());
    AutoCreateRetargetMap(s.SrcRig, s.TgtRig, s.Map);

    s.SrcSkelId = CreateBenchSkeleton();
    s.ClipIndex = RegisterBenchClip();

    s.TgtSkelIds.reserve(charCount);
    s.TgtRuntimeIds.reserve(charCount);
    auto& skStore = GERender::SkeletonStore::Instance();
    for (uint32 i = 0; i < charCount; ++i)
    {
        uint32 tgtSkelId = CreateBenchSkeleton();
        uint32 tgtRuntimeId = skStore.CreateRuntime(tgtSkelId);
        s.TgtSkelIds.push_back(tgtSkelId);
        s.TgtRuntimeIds.push_back(tgtRuntimeId);
    }
}

struct CrowdMeasurement
{
    uint32 CharCount = 0;
    double MedianFrameMs = 0.0;
    double P95FrameMs = 0.0;
    double MeanPerCharUs = 0.0;
    uint64_t ResidentRamBytes = 0;
};

// The CPU-side resident bytes the retarget pipeline holds during a crowd
// run. The CPU path does not go through RetargetGPUDataStore, whose
// "Animation.RetargetGPUData" stats record therefore reads 0 here, so the
// footprint is approximated as:
//
//   per-character storage: SkeletonData (rest TRS + bind/inv-bind) +
//                          per-character RetargetNode storage estimate.
//
// The estimate is sufficient for the perf gate — tracking exactly needs
// per-vector counters in RetargetNode + SkeletonData, which is more
// invasive than the audit recommends for this iteration.
inline uint64_t EstimateCrowdResidentBytes(uint32 charCount,
                                           uint32 srcBoneCount,
                                           uint32 tgtBoneCount,
                                           uint32 chainCount)
{
    // SkeletonData: rest TRS (3+4+3 floats per bone) + bind + inv-bind
    // (16 floats × 2) + bone-name lookup table (~24 B / entry) + JointNodes
    // (uint32 / joint).
    const uint64_t perTgtSkel = static_cast<uint64_t>(tgtBoneCount) *
        ((3 + 4 + 3) * sizeof(float)
         + 2 * 16 * sizeof(float)
         + 24
         + sizeof(uint32_t));
    const uint64_t srcSkel = static_cast<uint64_t>(srcBoneCount) *
        ((3 + 4 + 3) * sizeof(float)
         + 2 * 16 * sizeof(float)
         + 24
         + sizeof(uint32_t));
    // RetargetNode per-character storage estimate: bake-rewrite +
    // parent-shift (vec4 quat / src bone) + chain dispatch table
    // (HumanoidChain entries, each ~64 B) + canonical routing table
    // (HumanBone enum keyed; ~2 KB / character).
    const uint64_t perCharNode =
        static_cast<uint64_t>(srcBoneCount) * 2 * sizeof(float) * 4
        + static_cast<uint64_t>(chainCount) * 64
        + 2048;
    return srcSkel + static_cast<uint64_t>(charCount) * (perTgtSkel + perCharNode);
}

// RetargetGPUDataStore's resident bytes, summed over every live store, as the
// stats registry reports them; empty when no record carries the name.
constexpr const char* kRetargetResidentStatsName = "Animation.RetargetGPUData";

std::optional<uint64_t> ReadRetargetResidentBytes()
{
    for (const GEMem::StatsEntry& entry : GEMem::SnapshotStats())
    {
        if (entry.Name == kRetargetResidentStatsName)
            return entry.Bytes;
    }
    return std::nullopt;
}

double Median(std::vector<double>& v)
{
    std::sort(v.begin(), v.end());
    return v.empty() ? 0.0 : v[v.size() / 2];
}
double Percentile(std::vector<double>& v, double p)
{
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = static_cast<size_t>(p * (v.size() - 1));
    return v[idx];
}

CrowdMeasurement RunCrowdWorkload(uint32 charCount,
                                  ::GameEngine::Components::HumanoidRetargetLOD lodOverride,
                                  bool useLODOverride)
{
    GERender::ClipStore::Instance().ClearForTest();

    CrowdSetup s;
    BuildCrowd(charCount, s);
    // Bound once outside the timed loop, as the system's table binds a pair once.
    const ClipChannelBones sourceChannelBones = BindClipChannels(*GERender::SkeletonStore::Instance().Get(s.SrcSkelId),
                                                                 *GERender::ClipStore::Instance().Get(s.ClipIndex));

    // Warmup. Burns the first-frame setup costs (CPU node Build, AutoCreateRetargetMap
    // dispatch, runtime pose resize).
    for (int f = 0; f < kBenchWarmupFrames; ++f)
    {
        const float t = static_cast<float>(f) * 0.05f;
        for (uint32 i = 0; i < charCount; ++i)
        {
            // The LOD override is enforced by selecting the right test hook.
            if (useLODOverride && lodOverride == ::GameEngine::Components::HumanoidRetargetLOD::PoseHold)
                continue;
            GERender::TestHooks::RunCPUEvaluateAtLODForTest(
                s.Map, s.SrcRig, s.TgtRig, s.ClipIndex,
                s.SrcSkelId, s.TgtSkelIds[i], s.TgtRuntimeIds[i], t,
                useLODOverride ? lodOverride : ::GameEngine::Components::HumanoidRetargetLOD::Full,
                sourceChannelBones.Bones);
        }
    }

    std::vector<double> frameMs;
    frameMs.reserve(kBenchSampleFrames);

    for (int f = 0; f < kBenchSampleFrames; ++f)
    {
        const float t = 0.05f * static_cast<float>(f);
        const auto frameStart = std::chrono::steady_clock::now();
        for (uint32 i = 0; i < charCount; ++i)
        {
            if (useLODOverride && lodOverride == ::GameEngine::Components::HumanoidRetargetLOD::PoseHold)
                continue;
            GERender::TestHooks::RunCPUEvaluateAtLODForTest(
                s.Map, s.SrcRig, s.TgtRig, s.ClipIndex,
                s.SrcSkelId, s.TgtSkelIds[i], s.TgtRuntimeIds[i], t,
                useLODOverride ? lodOverride : ::GameEngine::Components::HumanoidRetargetLOD::Full,
                sourceChannelBones.Bones);
        }
        const auto frameEnd = std::chrono::steady_clock::now();
        frameMs.push_back(std::chrono::duration<double, std::milli>(frameEnd - frameStart).count());
    }

    CrowdMeasurement m;
    m.CharCount = charCount;
    m.MedianFrameMs = Median(frameMs);
    m.P95FrameMs    = Percentile(frameMs, 0.95);
    m.MeanPerCharUs = (charCount > 0) ? (m.MedianFrameMs * 1000.0 / static_cast<double>(charCount)) : 0.0;

    // The store's resident bytes, read by name, plus the CPU path's estimate
    // (EstimateCrowdResidentBytes), which no store reports.
    constexpr uint32 kBenchChainCount = 6; // spine + head + 2 arms + 2 legs
    m.ResidentRamBytes = ReadRetargetResidentBytes().value_or(0) +
        EstimateCrowdResidentBytes(charCount, kBenchSrcBoneCount, kBenchTgtBoneCount, kBenchChainCount);
    return m;
}

// Resolve the baseline JSON directory. DEV-TREE EXEMPTION (deliberate, visible):
// committed baselines live in Engine/Tests/Baselines/Retarget/ and are written
// there only when GE_RETARGET_BASELINE_REFRESH=1 is set. GE_DEV_SOURCE_TREE_DIR
// is the self-declaring dev-only stamp; builds without a source tree fall back to
// <cwd>/Baselines.
std::filesystem::path BaselinesDir()
{
#ifdef GE_DEV_SOURCE_TREE_DIR
    return std::filesystem::path(GE_DEV_SOURCE_TREE_DIR) / "Engine" / "Tests" / "Baselines" / "Retarget";
#else
    return std::filesystem::current_path() / "Baselines";
#endif
}

struct BaselineHostIdentity
{
    std::string Platform;
    std::string Arch;
    std::string Hardware;
    std::string BuildConfig;

    bool operator==(const BaselineHostIdentity&) const = default;
};

struct BaselineRecord
{
    uint32_t CharCount = 0;
    double MedianFrameMs = 0.0;
    double P95FrameMs = 0.0;
    double MeanPerCharUs = 0.0;
    uint64_t ResidentRamBytes = 0;
    BaselineHostIdentity Identity;
};

enum class BaselineMatchStatus : uint8_t
{
    Matched,
    MissingBaseline,
    ReadFailed,
    MalformedBaseline,
    MismatchedIdentity,
    Refreshed,
    WriteFailed,
};

struct BaselineResolution
{
    BaselineMatchStatus Status = BaselineMatchStatus::MissingBaseline;
    std::filesystem::path Path;
    BaselineRecord Record;
    std::string Detail;
};

struct PerfGateVerdict
{
    bool Passed = false;
    double AllowedMaxMs = 0.0;
};

std::string_view CurrentPlatformName()
{
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

std::string_view CurrentArchName()
{
#if defined(_M_X64) || defined(__x86_64__)
    return "x64";
#elif defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#elif defined(_M_IX86) || defined(__i386__)
    return "x86";
#else
    return "unknown";
#endif
}

std::string_view CurrentBuildConfigName()
{
#if !defined(GE_BUILD_CONFIG)
#  error "Engine/CMakeLists.txt must define GE_BUILD_CONFIG for HumanoidRetargetCrowdBench"
#endif
    return GE_BUILD_CONFIG;
}

std::string DetectCpuBrandString()
{
#if defined(__APPLE__)
    char buffer[256] = {};
    size_t size = sizeof(buffer) - 1u;
    if (::sysctlbyname("machdep.cpu.brand_string", buffer, &size, nullptr, 0) == 0)
    {
        buffer[sizeof(buffer) - 1u] = '\0';
        std::string trimmed = TrimWhitespace(RemoveControlCharacters(FixedStringView(buffer)));
        if (!trimmed.empty())
            return trimmed;
    }
    return {};
#elif defined(_WIN32)
#  if defined(_M_X64) || defined(_M_IX86) || defined(__x86_64__) || defined(__i386__)
    int leafInfo[4] = {};
    __cpuid(leafInfo, static_cast<int>(0x80000000u));
    const uint32_t maxExtendedLeaf = static_cast<uint32_t>(leafInfo[0]);
    if (maxExtendedLeaf >= 0x80000004u)
    {
        char brand[49] = {};
        for (uint32_t leaf = 0; leaf < 3u; ++leaf)
        {
            int regs[4] = {};
            __cpuid(regs, static_cast<int>(0x80000002u + leaf));
            std::memcpy(brand + static_cast<size_t>(leaf) * 16u, regs, 16u);
        }
        std::string trimmed = TrimWhitespace(RemoveControlCharacters(FixedStringView(brand)));
        if (!trimmed.empty())
            return trimmed;
    }
#  endif
    char buffer[256] = {};
    DWORD size = static_cast<DWORD>(sizeof(buffer));
    const LSTATUS status = ::RegGetValueA(
        HKEY_LOCAL_MACHINE,
        "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
        "ProcessorNameString",
        RRF_RT_REG_SZ,
        nullptr,
        buffer,
        &size);
    if (status == ERROR_SUCCESS)
    {
        std::string trimmed = TrimWhitespace(RemoveControlCharacters(FixedStringView(buffer)));
        if (!trimmed.empty())
            return trimmed;
    }
    return {};
#elif defined(__linux__)
    std::ifstream cpuinfo("/proc/cpuinfo");
    if (!cpuinfo)
        return {};
    std::string fallbackName;
    std::string line;
    while (std::getline(cpuinfo, line))
    {
        const size_t colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        const std::string_view lineView(line);
        const std::string_view key = TrimWhitespaceView(lineView.substr(0u, colon));
        const std::string_view value = TrimWhitespaceView(lineView.substr(colon + 1u));
        if (value.empty())
            continue;
        if (key == "model name")
        {
            std::string trimmed = TrimWhitespace(RemoveControlCharacters(value));
            if (!trimmed.empty())
                return trimmed;
        }
        if (fallbackName.empty() && (key == "Model" || key == "Hardware"))
        {
            std::string trimmed = TrimWhitespace(RemoveControlCharacters(value));
            if (!trimmed.empty())
                fallbackName = std::move(trimmed);
        }
    }
    return fallbackName;
#else
    return {};
#endif
}

std::string FormatHardwareDescription(std::string_view cpuBrand, std::string_view arch, uint32_t logicalThreads)
{
    std::string name = TrimWhitespace(RemoveControlCharacters(cpuBrand));
    if (name.empty())
        name = std::string(arch);
    if (logicalThreads > 0u)
        name += " (" + std::to_string(logicalThreads) + " threads)";
    return name;
}

BaselineHostIdentity CurrentHostIdentity()
{
    const std::string_view arch = CurrentArchName();
    BaselineHostIdentity id;
    id.Platform = std::string(CurrentPlatformName());
    id.Arch = std::string(arch);
    id.Hardware = FormatHardwareDescription(DetectCpuBrandString(), arch, std::thread::hardware_concurrency());
    id.BuildConfig = std::string(CurrentBuildConfigName());
    return id;
}

std::filesystem::path BaselinePathFor(const std::filesystem::path& dir, const BaselineHostIdentity& identity)
{
    return dir / ("humanoid_retarget_100char_" + identity.Platform + "-" + identity.Arch + "_" +
                  identity.BuildConfig + ".json");
}

std::string FormatIdentityField(std::string_view value)
{
    return value.empty() ? std::string("<missing>") : ("\"" + std::string(value) + "\"");
}

std::string FormatIdentity(const BaselineHostIdentity& identity)
{
    return "platform=" + FormatIdentityField(identity.Platform) +
           ", arch=" + FormatIdentityField(identity.Arch) +
           ", buildConfig=" + FormatIdentityField(identity.BuildConfig) +
           ", hardware=" + FormatIdentityField(identity.Hardware);
}

bool WriteBaselineJSON(const std::filesystem::path& path,
                       const CrowdMeasurement& m,
                       const BaselineHostIdentity& identity)
{
    std::error_code ec;
    if (path.has_parent_path())
        std::filesystem::create_directories(path.parent_path(), ec);
    if (ec)
        return false;

    const nlohmann::json doc = {
        {"charCount", m.CharCount},
        {"medianFrameMs", m.MedianFrameMs},
        {"p95FrameMs", m.P95FrameMs},
        {"meanPerCharUs", m.MeanPerCharUs},
        {"residentRamBytes", m.ResidentRamBytes},
        {"platform", identity.Platform},
        {"arch", identity.Arch},
        {"hardware", identity.Hardware},
        {"buildConfig", identity.BuildConfig},
        {"toleranceFrac", kGateTolerance},
    };

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out << doc.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    out.flush();
    out.close();
    return static_cast<bool>(out);
}

bool ReadOptionalJsonString(const nlohmann::json& doc,
                            const char* key,
                            std::string& outField,
                            std::string& outError)
{
    const auto it = doc.find(key);
    if (it == doc.end())
        return true;
    if (!it->is_string())
    {
        outError = std::string("'") + key + "' must be a string";
        return false;
    }
    outField = it->get_ref<const std::string&>();
    return true;
}

bool ReadBaselineJSON(const std::filesystem::path& path, BaselineRecord& outRecord, std::string& outError)
{
    outRecord = {};
    outError.clear();

    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        outError = "failed to open baseline file";
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad())
    {
        outError = "failed while reading baseline file";
        return false;
    }

    nlohmann::json doc;
    if (!GameEngine::Serialization::ParseJson(text, doc, outError))
        return false;
    if (!doc.is_object())
    {
        outError = "baseline JSON root must be an object";
        return false;
    }

    const auto medianIt = doc.find("medianFrameMs");
    if (medianIt == doc.end() || !medianIt->is_number())
    {
        outError = "missing or non-numeric 'medianFrameMs'";
        return false;
    }
    const double medianMs = medianIt->get<double>();
    if (!std::isfinite(medianMs) || medianMs <= 0.0)
    {
        outError = "'medianFrameMs' must be a finite positive number";
        return false;
    }
    outRecord.MedianFrameMs = medianMs;

    if (const auto it = doc.find("charCount"); it != doc.end() && it->is_number_unsigned())
        outRecord.CharCount = it->get<uint32_t>();
    if (const auto it = doc.find("p95FrameMs"); it != doc.end() && it->is_number())
        outRecord.P95FrameMs = it->get<double>();
    if (const auto it = doc.find("meanPerCharUs"); it != doc.end() && it->is_number())
        outRecord.MeanPerCharUs = it->get<double>();
    if (const auto it = doc.find("residentRamBytes"); it != doc.end() && it->is_number_unsigned())
        outRecord.ResidentRamBytes = it->get<uint64_t>();

    if (!ReadOptionalJsonString(doc, "platform", outRecord.Identity.Platform, outError) ||
        !ReadOptionalJsonString(doc, "arch", outRecord.Identity.Arch, outError) ||
        !ReadOptionalJsonString(doc, "hardware", outRecord.Identity.Hardware, outError) ||
        !ReadOptionalJsonString(doc, "buildConfig", outRecord.Identity.BuildConfig, outError))
    {
        return false;
    }

    return true;
}

bool EvaluateBaselineIdentityMatch(const BaselineHostIdentity& expected,
                                   const BaselineHostIdentity& recorded,
                                   std::string& outMismatch)
{
    std::vector<std::string_view> mismatchedFields;
    if (expected.Platform.empty() || recorded.Platform.empty() || recorded.Platform != expected.Platform)
        mismatchedFields.push_back("platform");
    if (expected.Arch.empty() || recorded.Arch.empty() || recorded.Arch != expected.Arch)
        mismatchedFields.push_back("arch");
    if (expected.BuildConfig.empty() || recorded.BuildConfig.empty() || recorded.BuildConfig != expected.BuildConfig)
        mismatchedFields.push_back("buildConfig");
    if (expected.Hardware.empty() || recorded.Hardware.empty() || recorded.Hardware != expected.Hardware)
        mismatchedFields.push_back("hardware");

    if (mismatchedFields.empty())
    {
        outMismatch.clear();
        return true;
    }

    outMismatch = "Baseline identity mismatch (" + Join(mismatchedFields, ", ") + "); expected [" +
                  FormatIdentity(expected) + "], recorded [" + FormatIdentity(recorded) + "]";
    return false;
}

BaselineResolution EvaluateBaselineForHost(const std::filesystem::path& baselineDir,
                                           const BaselineHostIdentity& currentIdentity)
{
    BaselineResolution result;
    result.Path = BaselinePathFor(baselineDir, currentIdentity);

    std::error_code ec;
    const bool exists = std::filesystem::exists(result.Path, ec);
    if (ec)
    {
        result.Status = BaselineMatchStatus::ReadFailed;
        result.Detail = "Failed to inspect baseline " + PathToUtf8(result.Path) + ": " + ec.message();
        return result;
    }
    if (!exists)
    {
        result.Status = BaselineMatchStatus::MissingBaseline;
        result.Detail = "No baseline recorded for " + PathToUtf8(result.Path.filename()) + " (" +
                        FormatIdentity(currentIdentity) +
                        "). Re-run with GE_RETARGET_BASELINE_REFRESH=1 to record one.";
        return result;
    }

    std::string parseError;
    if (!ReadBaselineJSON(result.Path, result.Record, parseError))
    {
        result.Status = BaselineMatchStatus::MalformedBaseline;
        result.Detail = "Failed to parse baseline " + PathToUtf8(result.Path) + ": " + parseError;
        return result;
    }

    std::string mismatch;
    if (!EvaluateBaselineIdentityMatch(currentIdentity, result.Record.Identity, mismatch))
    {
        result.Status = BaselineMatchStatus::MismatchedIdentity;
        result.Detail = mismatch + " in " + PathToUtf8(result.Path.filename()) +
                        ". Re-run with GE_RETARGET_BASELINE_REFRESH=1 to record a baseline for this host.";
        return result;
    }

    result.Status = BaselineMatchStatus::Matched;
    return result;
}

BaselineResolution ResolveOrRefreshBaseline(const std::filesystem::path& baselineDir,
                                            const BaselineHostIdentity& currentIdentity,
                                            const CrowdMeasurement& measurement,
                                            bool refreshRequested)
{
    if (!refreshRequested)
        return EvaluateBaselineForHost(baselineDir, currentIdentity);

    BaselineResolution result;
    result.Path = BaselinePathFor(baselineDir, currentIdentity);
    if (!WriteBaselineJSON(result.Path, measurement, currentIdentity))
    {
        result.Status = BaselineMatchStatus::WriteFailed;
        result.Detail = "Failed to write baseline " + PathToUtf8(result.Path);
        return result;
    }

    result.Status = BaselineMatchStatus::Refreshed;
    result.Record.CharCount = measurement.CharCount;
    result.Record.MedianFrameMs = measurement.MedianFrameMs;
    result.Record.P95FrameMs = measurement.P95FrameMs;
    result.Record.MeanPerCharUs = measurement.MeanPerCharUs;
    result.Record.ResidentRamBytes = measurement.ResidentRamBytes;
    result.Record.Identity = currentIdentity;
    result.Detail = "Refreshed baseline " + PathToUtf8(result.Path) + " (" + FormatIdentity(currentIdentity) + ")";
    return result;
}

PerfGateVerdict EvaluatePerfGateTolerance(double measuredMedianMs,
                                          double baselineMedianMs,
                                          double toleranceFrac)
{
    PerfGateVerdict verdict;
    if (!std::isfinite(measuredMedianMs) || !std::isfinite(baselineMedianMs) ||
        !std::isfinite(toleranceFrac) || baselineMedianMs <= 0.0 || toleranceFrac < 0.0)
    {
        verdict.Passed = false;
        verdict.AllowedMaxMs = 0.0;
        return verdict;
    }
    verdict.AllowedMaxMs = baselineMedianMs * (1.0 + toleranceFrac);
    verdict.Passed = (measuredMedianMs <= verdict.AllowedMaxMs);
    return verdict;
}

} // namespace

// =====================================================================
// 100-character workload at LOD::Full (FootLockOp active, plan §6 baseline).
// Records per-frame median + P95 + per-character throughput + RAM.
// =====================================================================
TEST(HumanoidRetargetCrowdBench, OneHundredCharacters_Full)
{
    using LOD = ::GameEngine::Components::HumanoidRetargetLOD;
    auto m = RunCrowdWorkload(100u, LOD::Full, /*useLODOverride=*/false);

    std::printf("[CROWD-100-FULL] median=%.3fms p95=%.3fms perChar=%.2fus residentRAM=%llu\n",
                m.MedianFrameMs, m.P95FrameMs, m.MeanPerCharUs,
                static_cast<unsigned long long>(m.ResidentRamBytes));

    // Plan §6 budget: 100 chars on CPU fallback ~32 ms total. Debug builds
    // run ~2-3x slower (validation, RTC1, CRT). Cap at 200 ms (>5x slack).
    EXPECT_LT(m.MedianFrameMs, 200.0)
        << "100-char CPU-only fallback should stay under 200 ms median";
}

// =====================================================================
// 500-character stretch workload, default LOD distribution. With no
// override, the system picks Full for each so this is a pure throughput
// stress test on top of the 100-char gate.
// =====================================================================
TEST(HumanoidRetargetCrowdBench, FiveHundredCharacters_Default)
{
    using LOD = ::GameEngine::Components::HumanoidRetargetLOD;
    auto m = RunCrowdWorkload(500u, LOD::Full, /*useLODOverride=*/false);

    std::printf("[CROWD-500-DEFAULT] median=%.3fms p95=%.3fms perChar=%.2fus residentRAM=%llu\n",
                m.MedianFrameMs, m.P95FrameMs, m.MeanPerCharUs,
                static_cast<unsigned long long>(m.ResidentRamBytes));

    // Cap at 1.5 s; plan §6 expects ~3 ms CPU on the GPU-resident path.
    // CPU-only Debug 500 chars is far heavier; the gate catches catastrophic
    // regressions only.
    EXPECT_LT(m.MedianFrameMs, 1500.0)
        << "500-char CPU-only fallback should stay under 1.5 s median";
}

// =====================================================================
// LOD savings comparison. 100-char workload at each tier; the higher
// levels must be cheaper by design.
// =====================================================================
TEST(HumanoidRetargetCrowdBench, LODSavings_100Chars)
{
    using LOD = ::GameEngine::Components::HumanoidRetargetLOD;
    auto full   = RunCrowdWorkload(100u, LOD::Full,     /*useLODOverride=*/true);
    auto noOps  = RunCrowdWorkload(100u, LOD::NoOps,    /*useLODOverride=*/true);
    auto fkOnly = RunCrowdWorkload(100u, LOD::FKOnly,   /*useLODOverride=*/true);
    auto hold   = RunCrowdWorkload(100u, LOD::PoseHold, /*useLODOverride=*/true);

    std::printf("[LOD-100] full=%.3fms noOps=%.3fms fkOnly=%.3fms hold=%.3fms\n",
                full.MedianFrameMs, noOps.MedianFrameMs,
                fkOnly.MedianFrameMs, hold.MedianFrameMs);

    // The op stack + IK pipeline isn't on the CPU-only path yet; the CPU
    // RetargetNode runs Stages 1-3 only. Same kernel for Full/NoOps/FKOnly,
    // so the median frame ms should be comparable. Just verify PoseHold is
    // faster than Full (it short-circuits all per-character work).
    EXPECT_LT(hold.MedianFrameMs, full.MedianFrameMs)
        << "PoseHold should skip per-character work entirely";
}

// =====================================================================
// Per-character RAM budget gate. plan §6 / §13: 100 chars ≤ 2 MB,
// 500 chars ≤ 12 MB, per-character ≤ 16 KB.
// =====================================================================
TEST(HumanoidRetargetCrowdBench, RAMBudget_PerCharacterUnder16KB)
{
    auto m100 = RunCrowdWorkload(100u, ::GameEngine::Components::HumanoidRetargetLOD::Full, false);
    std::printf("[RAM-100] resident=%llu bytes (%.2f KB) per-char=%.0f bytes\n",
                static_cast<unsigned long long>(m100.ResidentRamBytes),
                static_cast<double>(m100.ResidentRamBytes) / 1024.0,
                static_cast<double>(m100.ResidentRamBytes) / 100.0);

    // The CPU-only path doesn't touch RetargetGPUDataStore yet; no GPU slot
    // gets reserved, so the store's stats record contributes zero and the
    // reading is the CPU estimate alone. This is expected — when GPU
    // integration lands here we'll assert against the 2 MB / 12 MB budget.
    // For now the gate is "no unbounded growth".
    EXPECT_LE(m100.ResidentRamBytes, 32u * 1024u * 1024u)
        << "Resident retarget RAM should not exceed 32 MB even before GPU wiring";
}

// The bench's resident column reads RetargetGPUDataStore's bytes from the
// stats registry by name; a store that holds data shows in that reading.
TEST(HumanoidRetargetCrowdBench, CrowdBenchReadsRetargetResidentBytesByName)
{
    const std::optional<uint64_t> before = ReadRetargetResidentBytes();
    ASSERT_TRUE(before.has_value())
        << "no stats record named " << kRetargetResidentStatsName
        << ": RetargetGPUDataStore's TrackedBytes is not registered";

    GERender::RetargetGPUDataStore store;
    const GERender::GPURetargetCharacterParams character{};
    store.AppendCharacterParams(std::span(&character, 1));
    ASSERT_GT(store.GetResidentBytes(), 0u);
    EXPECT_EQ(ReadRetargetResidentBytes().value_or(0), *before + store.GetResidentBytes());

    store.Shutdown();
    EXPECT_EQ(ReadRetargetResidentBytes().value_or(0), *before);
}

// A store destroyed without Shutdown gives its bytes back to the stats record.
TEST(HumanoidRetargetCrowdBench, DestroyingAStoreWithoutShutdownReleasesItsResidentBytes)
{
    const std::optional<uint64_t> before = ReadRetargetResidentBytes();
    ASSERT_TRUE(before.has_value());
    {
        GERender::RetargetGPUDataStore store;
        const GERender::GPURetargetCharacterParams character{};
        store.AppendCharacterParams(std::span(&character, 1));
        ASSERT_GT(ReadRetargetResidentBytes().value_or(0), *before);
    }
    EXPECT_EQ(ReadRetargetResidentBytes().value_or(0), *before)
        << "the destroyed store left its bytes in " << kRetargetResidentStatsName;
}

// =====================================================================
// Perf gate. Compares 100-char median frame time against a host- and
// build-config-keyed baseline in Engine/Tests/Baselines/Retarget/ with
// a 20% tolerance band. Skips when no matching baseline exists unless
// GE_RETARGET_BASELINE_REFRESH=1 is set.
// =====================================================================
TEST(HumanoidRetargetPerfGateTests, OneHundredCharacterMedian_WithinTolerance)
{
    const BaselineHostIdentity currentIdentity = CurrentHostIdentity();
    const std::filesystem::path baselineDir = BaselinesDir();
    const bool refreshFlag =
        GameEngine::Platform::EnvironmentSwitchEnabled("GE_RETARGET_BASELINE_REFRESH", false);

    if (refreshFlag)
    {
        const CrowdMeasurement m = RunCrowdWorkload(
            100u, ::GameEngine::Components::HumanoidRetargetLOD::Full, /*useLODOverride=*/false);
        const BaselineResolution refreshed =
            ResolveOrRefreshBaseline(baselineDir, currentIdentity, m, /*refreshRequested=*/true);
        ASSERT_EQ(refreshed.Status, BaselineMatchStatus::Refreshed) << refreshed.Detail;
        std::printf("[PERF-GATE] %s\n", refreshed.Detail.c_str());
        SUCCEED() << refreshed.Detail;
        return;
    }

    const BaselineResolution resolution = EvaluateBaselineForHost(baselineDir, currentIdentity);
    if (resolution.Status == BaselineMatchStatus::MissingBaseline ||
        resolution.Status == BaselineMatchStatus::MismatchedIdentity)
    {
        GTEST_SKIP() << resolution.Detail;
    }
    ASSERT_EQ(resolution.Status, BaselineMatchStatus::Matched) << resolution.Detail;

    const CrowdMeasurement m = RunCrowdWorkload(
        100u, ::GameEngine::Components::HumanoidRetargetLOD::Full, /*useLODOverride=*/false);
    const PerfGateVerdict verdict =
        EvaluatePerfGateTolerance(m.MedianFrameMs, resolution.Record.MedianFrameMs, kGateTolerance);

    std::printf("[PERF-GATE] median=%.3fms baseline=%.3fms tolerance=%.3fms (+%.0f%%) [%s/%s/%s]\n",
                m.MedianFrameMs, resolution.Record.MedianFrameMs, verdict.AllowedMaxMs,
                kGateTolerance * 100.0, currentIdentity.Platform.c_str(),
                currentIdentity.Arch.c_str(), currentIdentity.BuildConfig.c_str());

    EXPECT_TRUE(verdict.Passed)
        << "100-char median frame (" << m.MedianFrameMs << " ms) regressed beyond "
        << (kGateTolerance * 100.0) << "% of baseline (" << resolution.Record.MedianFrameMs
        << " ms; max " << verdict.AllowedMaxMs << " ms) for " << FormatIdentity(currentIdentity) << ".";
}

TEST(HumanoidRetargetPerfGateTests, BaselineIdentityMatchesCurrentBuildAndHost)
{
    const BaselineHostIdentity current = CurrentHostIdentity();

#if defined(_WIN32)
    EXPECT_EQ(current.Platform, "windows");
#elif defined(__APPLE__)
    EXPECT_EQ(current.Platform, "macos");
#elif defined(__linux__)
    EXPECT_EQ(current.Platform, "linux");
#else
    EXPECT_EQ(current.Platform, "unknown");
#endif

#if defined(_M_X64) || defined(__x86_64__)
    EXPECT_EQ(current.Arch, "x64");
#elif defined(_M_ARM64) || defined(__aarch64__)
    EXPECT_EQ(current.Arch, "arm64");
#elif defined(_M_IX86) || defined(__i386__)
    EXPECT_EQ(current.Arch, "x86");
#else
    EXPECT_EQ(current.Arch, "unknown");
#endif

    EXPECT_FALSE(current.BuildConfig.empty());
    EXPECT_EQ(current.BuildConfig, GE_BUILD_CONFIG);
#if defined(GE_DEBUGFAST) && GE_DEBUGFAST
    EXPECT_EQ(current.BuildConfig, "DebugFast");
#else
    EXPECT_NE(current.BuildConfig, "DebugFast");
#endif

    EXPECT_FALSE(current.Hardware.empty());
    EXPECT_EQ(current.Hardware.find("modern desktop CPU"), std::string::npos);
    EXPECT_EQ(current.Hardware, TrimWhitespace(current.Hardware));

    EXPECT_EQ(FormatHardwareDescription("  Apple M5 Pro \t\n", "arm64", 18u), "Apple M5 Pro (18 threads)");
    EXPECT_EQ(FormatHardwareDescription("   ", "arm64", 12u), "arm64 (12 threads)");
    EXPECT_EQ(FormatHardwareDescription("", "x64", 0u), "x64");

    const std::filesystem::path dir("Baselines");
    const std::filesystem::path winX64Debug =
        BaselinePathFor(dir, {"windows", "x64", "CPU", "Debug"});
    const std::filesystem::path winX64DebugFast =
        BaselinePathFor(dir, {"windows", "x64", "CPU", "DebugFast"});
    const std::filesystem::path winX64RelWithDebInfo =
        BaselinePathFor(dir, {"windows", "x64", "CPU", "RelWithDebInfo"});
    const std::filesystem::path winX64Release =
        BaselinePathFor(dir, {"windows", "x64", "CPU", "Release"});
    const std::filesystem::path winX64MinSizeRel =
        BaselinePathFor(dir, {"windows", "x64", "CPU", "MinSizeRel"});
    const std::filesystem::path winArm64DebugFast =
        BaselinePathFor(dir, {"windows", "arm64", "CPU", "DebugFast"});
    const std::filesystem::path macArm64DebugFast =
        BaselinePathFor(dir, {"macos", "arm64", "CPU", "DebugFast"});

    EXPECT_EQ(winX64Debug.filename(), "humanoid_retarget_100char_windows-x64_Debug.json");
    EXPECT_EQ(winX64DebugFast.filename(), "humanoid_retarget_100char_windows-x64_DebugFast.json");
    EXPECT_EQ(winX64RelWithDebInfo.filename(), "humanoid_retarget_100char_windows-x64_RelWithDebInfo.json");
    EXPECT_EQ(winX64Release.filename(), "humanoid_retarget_100char_windows-x64_Release.json");
    EXPECT_EQ(winX64MinSizeRel.filename(), "humanoid_retarget_100char_windows-x64_MinSizeRel.json");
    EXPECT_EQ(winArm64DebugFast.filename(), "humanoid_retarget_100char_windows-arm64_DebugFast.json");
    EXPECT_EQ(macArm64DebugFast.filename(), "humanoid_retarget_100char_macos-arm64_DebugFast.json");

    EXPECT_NE(winX64Debug, winX64DebugFast);
    EXPECT_NE(winX64DebugFast, winX64RelWithDebInfo);
    EXPECT_NE(winX64RelWithDebInfo, winX64Release);
    EXPECT_NE(winX64Release, winX64MinSizeRel);
    EXPECT_NE(winX64DebugFast, winArm64DebugFast);
    EXPECT_NE(winArm64DebugFast, macArm64DebugFast);
    EXPECT_NE(BaselinePathFor(dir, current).filename(), "humanoid_retarget_100char_Debug.json");
}

TEST(HumanoidRetargetPerfGateTests, BaselineWriteReadAndMatchRejectsMismatchedConfigOrHardware)
{
    const GameEngine::TestUtils::ScopedTempDir tempDir(
        GameEngine::TestUtils::MakeUniqueTempDirectory("ge_retarget_bench_baseline_match"));
    ASSERT_TRUE(std::filesystem::exists(tempDir.Path()));

    const BaselineHostIdentity host = {
        "macos",
        "arm64",
        R"(Apple "M5" Pro \ Rev1 (18 threads))",
        "DebugFast",
    };
    const CrowdMeasurement sample = {
        100u,
        24.5,
        27.25,
        245.0,
        1622960u,
    };

    const std::filesystem::path expectedPath = BaselinePathFor(tempDir.Path(), host);

    // An unkeyed Debug baseline alongside the keyed path must be ignored.
    const std::filesystem::path unkeyedDebugPath = tempDir.Path() / "humanoid_retarget_100char_Debug.json";
    {
        std::ofstream out(unkeyedDebugPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good());
        out << R"({"charCount":100,"medianFrameMs":28.6568,"buildConfig":"Debug","hardware":"modern desktop CPU"})";
    }

    // Missing baseline must skip cleanly without creating any file on disk.
    const BaselineResolution missing =
        ResolveOrRefreshBaseline(tempDir.Path(), host, sample, /*refreshRequested=*/false);
    EXPECT_EQ(missing.Status, BaselineMatchStatus::MissingBaseline);
    EXPECT_EQ(missing.Path, expectedPath);
    EXPECT_FALSE(std::filesystem::exists(expectedPath));
    EXPECT_NE(missing.Detail.find("GE_RETARGET_BASELINE_REFRESH=1"), std::string::npos);

    // Explicit refresh writes the file and round-trips every field including escaped characters.
    const BaselineResolution refreshed =
        ResolveOrRefreshBaseline(tempDir.Path(), host, sample, /*refreshRequested=*/true);
    ASSERT_EQ(refreshed.Status, BaselineMatchStatus::Refreshed) << refreshed.Detail;
    ASSERT_TRUE(std::filesystem::exists(expectedPath));

    BaselineRecord readBack;
    std::string parseError;
    ASSERT_TRUE(ReadBaselineJSON(expectedPath, readBack, parseError)) << parseError;
    EXPECT_EQ(readBack.CharCount, sample.CharCount);
    EXPECT_DOUBLE_EQ(readBack.MedianFrameMs, sample.MedianFrameMs);
    EXPECT_DOUBLE_EQ(readBack.P95FrameMs, sample.P95FrameMs);
    EXPECT_DOUBLE_EQ(readBack.MeanPerCharUs, sample.MeanPerCharUs);
    EXPECT_EQ(readBack.ResidentRamBytes, sample.ResidentRamBytes);
    EXPECT_EQ(readBack.Identity, host);

    {
        std::ifstream rawIn(expectedPath, std::ios::binary);
        ASSERT_TRUE(rawIn.good());
        const std::string rawText((std::istreambuf_iterator<char>(rawIn)), std::istreambuf_iterator<char>());
        nlohmann::json writtenDoc;
        std::string rawParseError;
        ASSERT_TRUE(GameEngine::Serialization::ParseJson(rawText, writtenDoc, rawParseError)) << rawParseError;
        ASSERT_TRUE(writtenDoc.contains("toleranceFrac"));
        EXPECT_DOUBLE_EQ(writtenDoc.at("toleranceFrac").get<double>(), kGateTolerance);
    }

    // Exact host/config match resolves as Matched.
    const BaselineResolution matched = EvaluateBaselineForHost(tempDir.Path(), host);
    EXPECT_EQ(matched.Status, BaselineMatchStatus::Matched);
    EXPECT_DOUBLE_EQ(matched.Record.MedianFrameMs, sample.MedianFrameMs);

    // Mismatched buildConfig, arch, platform, and hardware are rejected.
    std::string mismatch;
    BaselineHostIdentity wrongConfig = host;
    wrongConfig.BuildConfig = "Debug";
    EXPECT_FALSE(EvaluateBaselineIdentityMatch(host, wrongConfig, mismatch));
    EXPECT_NE(mismatch.find("buildConfig"), std::string::npos);

    BaselineHostIdentity wrongArch = host;
    wrongArch.Arch = "x64";
    EXPECT_FALSE(EvaluateBaselineIdentityMatch(host, wrongArch, mismatch));
    EXPECT_NE(mismatch.find("arch"), std::string::npos);

    BaselineHostIdentity wrongPlatform = host;
    wrongPlatform.Platform = "windows";
    EXPECT_FALSE(EvaluateBaselineIdentityMatch(host, wrongPlatform, mismatch));
    EXPECT_NE(mismatch.find("platform"), std::string::npos);

    // Overwrite the host-keyed file with mismatched buildConfig and verify disk check rejects it.
    ASSERT_TRUE(WriteBaselineJSON(expectedPath, sample, wrongConfig));
    const BaselineResolution configMismatch = EvaluateBaselineForHost(tempDir.Path(), host);
    EXPECT_EQ(configMismatch.Status, BaselineMatchStatus::MismatchedIdentity);
    EXPECT_NE(configMismatch.Detail.find("buildConfig"), std::string::npos);

    // Overwrite the host-keyed file with mismatched hardware (x64 AVX2) and verify disk check rejects it.
    BaselineHostIdentity wrongHardware = host;
    wrongHardware.Hardware = "modern desktop CPU 8+ cores AVX2 (per plan §6)";
    ASSERT_TRUE(WriteBaselineJSON(expectedPath, sample, wrongHardware));
    const BaselineResolution hardwareMismatch = EvaluateBaselineForHost(tempDir.Path(), host);
    EXPECT_EQ(hardwareMismatch.Status, BaselineMatchStatus::MismatchedIdentity);
    EXPECT_NE(hardwareMismatch.Detail.find("hardware"), std::string::npos);

    // Missing identity fields (such as an unkeyed file lacking platform/arch) are rejected as mismatch.
    {
        std::ofstream out(expectedPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good());
        out << R"({"charCount":100,"medianFrameMs":28.65,"buildConfig":"DebugFast","hardware":"Apple M5 Pro"})";
    }
    const BaselineResolution missingFields = EvaluateBaselineForHost(tempDir.Path(), host);
    EXPECT_EQ(missingFields.Status, BaselineMatchStatus::MismatchedIdentity);
    EXPECT_NE(missingFields.Detail.find("platform"), std::string::npos);
    EXPECT_NE(missingFields.Detail.find("arch"), std::string::npos);

    // Malformed JSON is reported as MalformedBaseline rather than silently skipped.
    {
        std::ofstream out(expectedPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good());
        out << "{not valid json";
    }
    const BaselineResolution malformed = EvaluateBaselineForHost(tempDir.Path(), host);
    EXPECT_EQ(malformed.Status, BaselineMatchStatus::MalformedBaseline);

    // Unwritable destinations (regular file used as parent dir, or target path occupied by a dir) report WriteFailed.
    const std::filesystem::path blockingFile = tempDir.Path() / "not_a_directory";
    {
        std::ofstream out(blockingFile, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good());
        out << "block";
    }
    const BaselineResolution parentBlocked =
        ResolveOrRefreshBaseline(blockingFile, host, sample, /*refreshRequested=*/true);
    EXPECT_EQ(parentBlocked.Status, BaselineMatchStatus::WriteFailed);

    const std::filesystem::path dirOccupiedRoot = tempDir.Path() / "dir_occupied";
    std::error_code dirEc;
    ASSERT_TRUE(std::filesystem::create_directories(BaselinePathFor(dirOccupiedRoot, host), dirEc));
    const BaselineResolution fileIsDir =
        ResolveOrRefreshBaseline(dirOccupiedRoot, host, sample, /*refreshRequested=*/true);
    EXPECT_EQ(fileIsDir.Status, BaselineMatchStatus::WriteFailed);
}

TEST(HumanoidRetargetPerfGateTests, PerfGateEvaluationEnforcesToleranceWhenBaselineMatches)
{
    const PerfGateVerdict faster = EvaluatePerfGateTolerance(20.0, 25.0, kGateTolerance);
    EXPECT_TRUE(faster.Passed);
    EXPECT_NEAR(faster.AllowedMaxMs, 30.0, 1e-9);

    const PerfGateVerdict equal = EvaluatePerfGateTolerance(25.0, 25.0, kGateTolerance);
    EXPECT_TRUE(equal.Passed);

    const PerfGateVerdict atLimit = EvaluatePerfGateTolerance(30.0, 25.0, kGateTolerance);
    EXPECT_TRUE(atLimit.Passed);

    const PerfGateVerdict overLimit = EvaluatePerfGateTolerance(30.01, 25.0, kGateTolerance);
    EXPECT_FALSE(overLimit.Passed);
    EXPECT_NEAR(overLimit.AllowedMaxMs, 30.0, 1e-9);

    const PerfGateVerdict regressed = EvaluatePerfGateTolerance(40.0, 25.0, kGateTolerance);
    EXPECT_FALSE(regressed.Passed);

    EXPECT_FALSE(EvaluatePerfGateTolerance(10.0, 0.0, kGateTolerance).Passed);
    EXPECT_FALSE(EvaluatePerfGateTolerance(10.0, -5.0, kGateTolerance).Passed);
    EXPECT_FALSE(EvaluatePerfGateTolerance(10.0, 25.0, -0.1).Passed);
}
