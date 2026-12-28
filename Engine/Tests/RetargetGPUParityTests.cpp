// GPU parity test for the fused retarget_full.comp pipeline.
//
// For each scenario, builds a CPU reference (RetargetNode::Evaluate +
// BuildPoseToSkinMatrices), then runs RetargetFullPass (retarget_full.comp) on
// a real Vulkan device and reads back the SkinPaletteAtlas. Compares the
// resulting mat4s component-wise within tolerance. The upload tests also count
// what a frame writes to the clip and rig buffers.
//
// Tolerance: 1e-4 per matrix element. fp32 normalized quaternion chains
// over 7-deep humanoid hold this comfortably; failures here indicate a
// real math bug.
//
// Skips at runtime when no Vulkan device is available (headless CI bots) or
// when retarget_full.comp.spv is missing from the staged shader cache.

#include <gtest/gtest.h>

#include "Animation/AnimationClip.h"
#include "Animation/AnimationPose.h"
#include "Animation/QuaternionMath.h"
#include "Animation/EvaluationContext.h"
#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/PoseStack.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonData.h"

#include "AssetCore/GUID.h"
#include "Engine/Rendering/BonePaletteLayout.h"
#include "Engine/Rendering/RetargetFullPass.h"
#include "Engine/Rendering/RetargetGPUDataStore.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "SharedHeadlessDevice.h"
#include "Types/StringId.h"

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
#include "BufferWriteCountingDevice.h"
#include "TestEnvVar.h"
#endif

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;
namespace AAnim = GameEngine::Animation;
namespace RG = GameEngine::Rendering::RenderGraph;

// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

class RetargetGPUParityTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        DeviceDesc dd{};
        dd.applicationName = "RetargetGPUParityTest";
        dd.preferredAPI = GraphicsAPI::Vulkan;
        dd.enableDebugLayer = true;

        m_Device = CreateTestDevice(dd);
        if (!m_Device)
            return;

        m_ShaderSpirv = LoadShader("retarget_full.comp.spv");
    }

    void TearDown() override
    {
        m_DataStore.Shutdown();
        if (m_Device) m_Device->Shutdown();
        m_Device.reset();
    }

    // The skeleton ids that key the fixture's uploads. Its skeletons are not in the SkeletonStore.
    static constexpr uint32_t kSourceSkeletonId = 1;
    static constexpr uint32_t kTargetSkeletonId = 2;

    bool HasDevice() const { return m_Device != nullptr; }
    bool HasShader() const { return !m_ShaderSpirv.empty(); }

    // -- Skeleton + clip + rig fixtures ----------------------------------

    // Build a 3-bone chain with identity rest. Returns owning SkeletonData.
    static AAnim::SkeletonData MakeChainSkeleton(uint32_t boneCount)
    {
        AAnim::SkeletonData s{};
        s.BoneCount = boneCount;
        s.SkinJointCount = boneCount;
        s.JointNodes.resize(boneCount);
        s.Parent.resize(boneCount, -1);
        s.RestTranslation.assign(boneCount * 3, 0.0f);
        s.RestRotation.assign(boneCount * 4, 0.0f);
        s.RestScale.assign(boneCount * 3, 1.0f);
        s.RestLocalMatrix.assign(boneCount * 16, 0.0f);
        s.BindPose.assign(boneCount * 16, 0.0f);
        s.InverseBind.assign(boneCount * 16, 0.0f);
        for (uint32_t b = 0; b < boneCount; ++b)
        {
            s.JointNodes[b] = b;
            s.Parent[b] = (b == 0) ? -1 : static_cast<int32_t>(b - 1);
            // Bone offset Y=1 from parent.
            if (b > 0) s.RestTranslation[b * 3 + 1] = 1.0f;
            // Identity rest rotation (xyzw).
            s.RestRotation[b * 4 + 3] = 1.0f;
            // Identity rest matrix + bind pose + inverse-bind.
            for (int i = 0; i < 16; ++i)
            {
                s.RestLocalMatrix[b * 16 + i] = (i % 5 == 0) ? 1.0f : 0.0f;
                s.BindPose[b * 16 + i]        = (i % 5 == 0) ? 1.0f : 0.0f;
                s.InverseBind[b * 16 + i]     = (i % 5 == 0) ? 1.0f : 0.0f;
            }
        }
        s.MeshRootWorld = Mathematics::Matrix4x4::Identity();
        s.SkeletonRootWorld = Mathematics::Matrix4x4::Identity();
        s.ComputeTopologicalSort();
        return s;
    }

    // Set bone b's rest rotation (xyzw).
    static void SetRestRotation(AAnim::SkeletonData& s, uint32_t b,
                                  const Mathematics::Quaternion& q)
    {
        const auto& g = q.GetGLM();
        s.RestRotation[b * 4 + 0] = g.x;
        s.RestRotation[b * 4 + 1] = g.y;
        s.RestRotation[b * 4 + 2] = g.z;
        s.RestRotation[b * 4 + 3] = g.w;
        // Update the rest local matrix to match.
        glm::mat4 m = glm::mat4_cast(g);
        if (b > 0) m[3].y = 1.0f;
        std::memcpy(&s.RestLocalMatrix[b * 16], glm::value_ptr(m), 64);
    }

    // Set the rest rotation and rest scale of one bone, then rebuild the bind pose
    // and inverse bind of the chain from the rest pose. The child offsets stay at
    // Y=1 in the scaled space of the parent.
    static void SetScaledRest(AAnim::SkeletonData& s, uint32_t boneIndex, const Mathematics::Quaternion& rotation,
                              const Mathematics::Vector3& scale)
    {
        SetRestRotation(s, boneIndex, rotation);
        s.RestScale[boneIndex * 3 + 0] = scale.x;
        s.RestScale[boneIndex * 3 + 1] = scale.y;
        s.RestScale[boneIndex * 3 + 2] = scale.z;
        glm::mat4 world(1.0f);
        for (uint32_t b = 0; b < s.BoneCount; ++b)
        {
            const glm::vec3 t(s.RestTranslation[b * 3 + 0], s.RestTranslation[b * 3 + 1], s.RestTranslation[b * 3 + 2]);
            const glm::quat r(s.RestRotation[b * 4 + 3], s.RestRotation[b * 4 + 0], s.RestRotation[b * 4 + 1],
                              s.RestRotation[b * 4 + 2]);
            const glm::vec3 sc(s.RestScale[b * 3 + 0], s.RestScale[b * 3 + 1], s.RestScale[b * 3 + 2]);
            const glm::mat4 local =
                glm::translate(glm::mat4(1.0f), t) * glm::mat4_cast(r) * glm::scale(glm::mat4(1.0f), sc);
            std::memcpy(&s.RestLocalMatrix[b * 16], glm::value_ptr(local), 64);
            world = world * local;
            const glm::mat4 inverseBind = glm::inverse(world);
            std::memcpy(&s.BindPose[b * 16], glm::value_ptr(world), 64);
            std::memcpy(&s.InverseBind[b * 16], glm::value_ptr(inverseBind), 64);
        }
    }

    // Build a single-channel rotation animation clip on bone `boneIdx`.
    // AnimationClip is non-copyable; return by unique_ptr.
    static std::unique_ptr<AAnim::AnimationClip> MakeRotationClip(uint32_t boneIdx,
                                                                    const Mathematics::Quaternion& q0,
                                                                    const Mathematics::Quaternion& q1,
                                                                    float duration)
    {
        auto clip = std::make_unique<AAnim::AnimationClip>(
            GUID::Generate(), std::filesystem::path("Synthetic://ParityTest"));
        AAnim::AnimChannel ch{};
        ch.boneIndex = boneIdx;
        ch.path = AAnim::AnimPath::Rotation;
        ch.interp = AAnim::AnimInterp::Linear;

        AAnim::AnimKeyframe k0{};
        k0.time = 0.0f;
        const auto& g0 = q0.GetGLM();
        k0.rotation[0] = g0.x; k0.rotation[1] = g0.y; k0.rotation[2] = g0.z; k0.rotation[3] = g0.w;
        k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;

        AAnim::AnimKeyframe k1{};
        k1.time = duration;
        const auto& g1 = q1.GetGLM();
        k1.rotation[0] = g1.x; k1.rotation[1] = g1.y; k1.rotation[2] = g1.z; k1.rotation[3] = g1.w;
        k1.scale[0] = k1.scale[1] = k1.scale[2] = 1.0f;

        ch.keys = {k0, k1};
        clip->SetChannelsAndDurationForTest({ch}, duration);
        return clip;
    }

    // MakeRotationClip plus a translation channel of the hips (bone `hipBoneIdx`) from hip0 to hip1.
    static std::unique_ptr<AAnim::AnimationClip> MakeRotationAndHipClip(uint32_t boneIdx,
                                                                        const Mathematics::Quaternion& q0,
                                                                        const Mathematics::Quaternion& q1,
                                                                        const glm::vec3& hip0,
                                                                        const glm::vec3& hip1,
                                                                        float duration,
                                                                        uint32_t hipBoneIdx = 0)
    {
        auto clip = MakeRotationClip(boneIdx, q0, q1, duration);
        std::vector<AAnim::AnimChannel> channels = clip->GetChannels();
        AAnim::AnimChannel hip{};
        hip.boneIndex = hipBoneIdx;
        hip.path = AAnim::AnimPath::Translation;
        hip.interp = AAnim::AnimInterp::Linear;
        AAnim::AnimKeyframe k0{};
        k0.time = 0.0f;
        k0.translation[0] = hip0.x; k0.translation[1] = hip0.y; k0.translation[2] = hip0.z;
        k0.rotation[3] = 1.0f;
        k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
        AAnim::AnimKeyframe k1 = k0;
        k1.time = duration;
        k1.translation[0] = hip1.x; k1.translation[1] = hip1.y; k1.translation[2] = hip1.z;
        hip.keys = {k0, k1};
        channels.push_back(hip);
        clip->SetChannelsAndDurationForTest(channels, duration);
        return clip;
    }

    // Build a minimal HumanoidRig that maps bones 0..N-1 to canonical
    // {Hips, Spine, Head, ...}, with retargetPose Q. canonical[i] gives the
    // HumanBone enum for bone i; Q[i] gives its RetargetPoseRotation.
    static std::unique_ptr<AAnim::HumanoidRig> MakeRig(
        const std::vector<AAnim::HumanBone>& canonical,
        const std::vector<Mathematics::Quaternion>& Q)
    {
        auto rig = std::make_unique<AAnim::HumanoidRig>(GUID::Generate(), std::filesystem::path{});
        auto& bm = rig->BoneMapMutable();
        bm.resize(canonical.size());
        for (size_t i = 0; i < canonical.size(); ++i)
        {
            bm[i].Canonical = canonical[i];
            bm[i].SourceBoneName = "";  // empty -> use CachedSourceIndex
            bm[i].CachedSourceIndex = static_cast<uint32_t>(i);
            bm[i].RetargetPoseRotation = Q[i];
        }
        AAnim::HumanoidChain spine{};
        spine.Kind = AAnim::ChainKind::Spine;
        spine.IncludeBones = {AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head};
        rig->ChainsMutable() = { spine };
        rig->ProportionsMutable().HipHeight = 1.0f;
        return rig;
    }

    static std::unique_ptr<AAnim::RetargetMap> MakeMap()
    {
        auto map = std::make_unique<AAnim::RetargetMap>(GUID::Generate(), std::filesystem::path{});
        AAnim::ChainPairing p{};
        p.Kind = AAnim::ChainKind::Spine;
        p.FK.RotationMode = AAnim::FKRotationMode::OneToOne;
        p.FK.RotationAlpha = 1.0f;
        map->ChainMapMutable().push_back(p);
        return map;
    }

    // -- CPU reference -------------------------------------------------

    // An animator crossfade: the clip blended from, its time, and the weight
    // of the current clip (AnimatorRef::PrevClipIndex, the outgoing clip time, Playback::BlendAlpha).
    struct BlendFrom
    {
        const AAnim::AnimationClip* Clip = nullptr;
        float Time = 0.0f;
        float Alpha = 0.0f;
    };

    // Sample a clip's rotation channels onto the source skeleton's rest pose.
    static AAnim::AnimationPose SampleReferencePose(const AAnim::SkeletonData& srcSkel,
                                                    const AAnim::AnimationClip& clip,
                                                    float clipTime)
    {
        AAnim::AnimationPose srcPose;
        srcPose.Resize(srcSkel.BoneCount);
        // Default: use rest rotations.
        for (uint32_t b = 0; b < srcSkel.BoneCount; ++b)
        {
            srcPose.Rotations[b] = Mathematics::Quaternion(glm::quat(
                srcSkel.RestRotation[b * 4 + 3],
                srcSkel.RestRotation[b * 4 + 0],
                srcSkel.RestRotation[b * 4 + 1],
                srcSkel.RestRotation[b * 4 + 2]));
            srcPose.Positions[b] = Mathematics::Vector3(
                srcSkel.RestTranslation[b * 3 + 0],
                srcSkel.RestTranslation[b * 3 + 1],
                srcSkel.RestTranslation[b * 3 + 2]);
            srcPose.Scales[b] = Mathematics::Vector3(1, 1, 1);
        }
        // Override animated channels.
        for (const auto& ch : clip.GetChannels())
        {
            if (ch.boneIndex >= srcSkel.BoneCount) continue;
            if (ch.path != AAnim::AnimPath::Rotation) continue;
            // Linear slerp between bracketing keys.
            const auto& keys = ch.keys;
            if (keys.empty()) continue;
            Mathematics::Quaternion q;
            if (clipTime <= keys.front().time)
                q = Mathematics::Quaternion(glm::quat(keys.front().rotation[3], keys.front().rotation[0],
                                                       keys.front().rotation[1], keys.front().rotation[2]));
            else if (clipTime >= keys.back().time)
                q = Mathematics::Quaternion(glm::quat(keys.back().rotation[3], keys.back().rotation[0],
                                                       keys.back().rotation[1], keys.back().rotation[2]));
            else
            {
                size_t hi = 0;
                while (hi < keys.size() && keys[hi].time <= clipTime)
                    ++hi;
                size_t lo = hi - 1;
                const auto& k0 = keys[lo];
                const auto& k1 = keys[hi];
                const float dt = std::max(1e-6f, k1.time - k0.time);
                const float a = std::clamp((clipTime - k0.time) / dt, 0.0f, 1.0f);
                glm::quat q0(k0.rotation[3], k0.rotation[0], k0.rotation[1], k0.rotation[2]);
                glm::quat q1(k1.rotation[3], k1.rotation[0], k1.rotation[1], k1.rotation[2]);
                if (glm::dot(q0, q1) < 0.0f) q1 = -q1;
                q = Mathematics::Quaternion(glm::normalize(glm::mix(q0, q1, a)));
            }
            srcPose.Rotations[ch.boneIndex] = q;
        }
        // Translation channels: linear between bracketing keys, clamped at the ends.
        for (const auto& ch : clip.GetChannels())
        {
            if (ch.boneIndex >= srcSkel.BoneCount || ch.path != AAnim::AnimPath::Translation || ch.keys.empty())
                continue;
            const auto& keys = ch.keys;
            const auto at = [](const AAnim::AnimKeyframe& k)
            { return glm::vec3(k.translation[0], k.translation[1], k.translation[2]); };
            glm::vec3 t;
            if (clipTime <= keys.front().time)
                t = at(keys.front());
            else if (clipTime >= keys.back().time)
                t = at(keys.back());
            else
            {
                size_t hi = 0;
                while (hi < keys.size() && keys[hi].time <= clipTime)
                    ++hi;
                const auto& k0 = keys[hi - 1];
                const auto& k1 = keys[hi];
                const float a = std::clamp((clipTime - k0.time) / std::max(1e-6f, k1.time - k0.time), 0.0f, 1.0f);
                t = glm::mix(at(k0), at(k1), a);
            }
            srcPose.Positions[ch.boneIndex] = Mathematics::Vector3(t.x, t.y, t.z);
        }
        return srcPose;
    }

    // Run the CPU pipeline end-to-end: sample clip (blended from `blend`'s
    // clip during a crossfade, as HumanoidRetargetSystem blends with
    // BlendLocalPoses), evaluate RetargetNode, build skin matrices. Returns
    // the atlas as a flat vector of floats (16 per joint, column-major mat4).
    std::vector<float> ComputeCPUReference(
        AAnim::SkeletonData& srcSkel,
        AAnim::SkeletonData& tgtSkel,
        const AAnim::HumanoidRig& srcRig,
        const AAnim::HumanoidRig& tgtRig,
        const AAnim::RetargetMap& map,
        const AAnim::AnimationClip& clip,
        float clipTime,
        const BlendFrom* blend = nullptr)
    {
        AAnim::AnimationPose srcPose = SampleReferencePose(srcSkel, clip, clipTime);
        if (blend)
        {
            const AAnim::AnimationPose prevPose = SampleReferencePose(srcSkel, *blend->Clip, blend->Time);
            const float w = std::clamp(blend->Alpha, 0.0f, 1.0f);
            for (uint32_t b = 0; b < srcSkel.BoneCount; ++b)
            {
                srcPose.Rotations[b] = Mathematics::Quaternion(
                    glm::slerp(prevPose.Rotations[b].GetGLM(), srcPose.Rotations[b].GetGLM(), w));
                const auto& p = prevPose.Positions[b];
                const auto& c = srcPose.Positions[b];
                const glm::vec3 t = glm::mix(glm::vec3(p.x, p.y, p.z), glm::vec3(c.x, c.y, c.z), w);
                srcPose.Positions[b] = Mathematics::Vector3(t.x, t.y, t.z);
            }
        }

        // RetargetNode evaluate.
        struct StaticPose : public AAnim::AnimGraphNode {
            AAnim::AnimationPose Pose;
            void Evaluate(AAnim::EvaluationContext&, AAnim::AnimationPose& out) override { out = Pose; }
        };
        StaticPose source;
        source.Pose = srcPose;

        AAnim::RetargetNode node;
        node.Configure(&source, &srcRig, &tgtRig, &map);
        EXPECT_TRUE(node.Build(srcSkel, tgtSkel));

        AAnim::PoseStack stack;
        stack.Reserve(8);
        AAnim::EvaluationContext ctx{};
        ctx.SourceSkeleton = &srcSkel;
        ctx.TargetSkeleton = &tgtSkel;
        ctx.ScratchStack = &stack;
        AAnim::AnimationPose tgtLocalPose;
        node.Evaluate(ctx, tgtLocalPose);

        // Build skin matrices.
        std::vector<float> outAtlas;
        AAnim::PoseSampleWorkspace ws;
        ws.Pose.assign(tgtSkel.BoneCount, AAnim::PoseSampleWorkspace::TRS{});
        for (uint32_t b = 0; b < tgtSkel.BoneCount && b < tgtLocalPose.BoneCount; ++b)
        {
            ws.Pose[b].t = glm::vec3(tgtLocalPose.Positions[b].x,
                                      tgtLocalPose.Positions[b].y,
                                      tgtLocalPose.Positions[b].z);
            ws.Pose[b].r = tgtLocalPose.Rotations[b].GetGLM();
            ws.Pose[b].s = glm::vec3(tgtLocalPose.Scales[b].x,
                                      tgtLocalPose.Scales[b].y,
                                      tgtLocalPose.Scales[b].z);
        }
        ws.ChangedTranslation.assign(tgtSkel.BoneCount, 1u);
        ws.ChangedRotation.assign(tgtSkel.BoneCount, 1u);
        ws.ChangedScale.assign(tgtSkel.BoneCount, 1u);
        AAnim::BuildPoseToSkinMatrices(tgtSkel, nullptr, &outAtlas, ws);
        return outAtlas;
    }

    // -- GPU dispatch ---------------------------------------------------

    std::vector<float> DispatchGPU(
        AAnim::SkeletonData& srcSkel,
        AAnim::SkeletonData& tgtSkel,
        const AAnim::HumanoidRig& srcRig,
        const AAnim::HumanoidRig& tgtRig,
        const AAnim::RetargetMap& map,
        const AAnim::AnimationClip& clip,
        float clipTime,
        uint32_t skinJointCount,
        const BlendFrom* blend = nullptr,
        uint32_t sourceSkeletonId = kSourceSkeletonId)
    {
        m_DataStore.Initialize(m_Device.get());
        m_DataStore.BeginFrame(0);

        // Build a CPU RetargetNode to source the GPU export from.
        struct StaticPose : public AAnim::AnimGraphNode {
            AAnim::AnimationPose Pose;
            void Evaluate(AAnim::EvaluationContext&, AAnim::AnimationPose& out) override { out = Pose; }
        };
        StaticPose source;
        source.Pose.Resize(srcSkel.BoneCount);
        for (uint32_t b = 0; b < srcSkel.BoneCount; ++b)
            source.Pose.Rotations[b] = Mathematics::Quaternion::Identity();

        AAnim::RetargetNode node;
        node.Configure(&source, &srcRig, &tgtRig, &map);
        EXPECT_TRUE(node.Build(srcSkel, tgtSkel));

        // Asset-load uploads.
        const RetargetRigPairKey pair{map.GetGUID(), sourceSkeletonId, 1, kTargetSkeletonId, 1};
        uint32_t rigPairIdx = m_DataStore.EnsureRigPairUploaded(pair, node, tgtSkel, skinJointCount);
        uint32_t clipIdx    = m_DataStore.EnsureClipUploaded(clip.GetGUID(), clip, sourceSkeletonId, 1, srcSkel);
        EXPECT_NE(rigPairIdx, kRetargetInvalidIndex);
        EXPECT_NE(clipIdx,    kRetargetInvalidIndex);

        // One character at palette offset 0.
        std::vector<GPURetargetCharacterParams> chars(1);
        chars[0].rigPairHeaderIdx = rigPairIdx;
        chars[0].clipHeaderIdx = clipIdx;
        chars[0].clipTime = clipTime;
        chars[0].paletteOffset = 0;
        chars[0].paletteJointCount = skinJointCount;
        if (blend)
        {
            chars[0].prevClipHeaderIdx =
                m_DataStore.EnsureClipUploaded(blend->Clip->GetGUID(), *blend->Clip, sourceSkeletonId, 1, srcSkel);
            EXPECT_NE(chars[0].prevClipHeaderIdx, kRetargetInvalidIndex);
            chars[0].prevClipTime = blend->Time;
            chars[0].blendAlpha = blend->Alpha;
        }
        const std::vector<float> packed = DispatchCharacters(chars, skinJointCount, {});
        using namespace GameEngine::Engine::Renderer::BonePaletteLayout;
        std::vector<float> result(skinJointCount * 16);
        for (uint32_t j = 0; j < skinJointCount; ++j)
        {
            UnpackRowsToMat4(packed.data() + j * kFloatsPerBone,
                             result.data() + j * 16);
        }
        return result;
    }

    // Runs RetargetFullPass for `chars` over an atlas of `atlasBones` bones that starts as
    // `initialRows` (packed mat3x4 rows; zeros when empty), and returns the atlas rows it reads back.
    std::vector<float> DispatchCharacters(const std::vector<GPURetargetCharacterParams>& chars, uint32_t atlasBones,
                                          const std::vector<float>& initialRows)
    {
        m_DataStore.AppendCharacterParams(chars);

        // Atlas readback buffer. Storage layout is mat3x4 (3 vec4 rows per
        // bone = 48 bytes), see Engine/Include/Engine/Rendering/
        // BonePaletteLayout.h.
        using namespace GameEngine::Engine::Renderer::BonePaletteLayout;
        const size_t atlasBytes = static_cast<size_t>(atlasBones) * kFloatsPerBone * sizeof(float);
        BufferDesc atlasDesc{};
        atlasDesc.size = atlasBytes;
        atlasDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc | BufferUsage::TransferDst);
        atlasDesc.memoryUsage = BufferMemoryUsage::Readback;
        atlasDesc.flags = BufferCreateFlags::PersistentlyMapped;
        atlasDesc.debugName = "RetargetParityAtlas";
        BufferHandle atlasBuf = m_Device->CreateBuffer(atlasDesc);
        EXPECT_TRUE(atlasBuf.IsValid());
        std::vector<float> initial = initialRows;
        initial.resize(atlasBones * kFloatsPerBone, 0.0f);
        m_Device->UpdateBuffer(atlasBuf, 0, atlasBytes, initial.data());

        RetargetFullPass pass;
        pass.SetComputeShader(m_ShaderSpirv);
        pass.SetDataStore(&m_DataStore);
        {
            constexpr uint32_t kUploadRingFrames = 2;
            constexpr uint64_t kUploadRingBytes = 64 * 1024;
            RG::RGResourcePool persistent(m_Device.get());
            RG::RGTransientPool transient(m_Device.get());
            RG::RGUploadRing upload(m_Device.get(), kUploadRingFrames, kUploadRingBytes);
            RG::RGFrame frame(m_Device.get(), &persistent, &transient, &upload);
            frame.BeginFrame(0);
            pass.Declare(frame, frame.ImportExternalBuffer("SkinPaletteAtlas", atlasBuf, atlasBytes));
            EXPECT_EQ(frame.Graph().PassCount(), 1u) << "RetargetFullPass declared no pass";
            frame.Execute();
            m_Device->WaitForIdle();
        }

        std::vector<float> packed(atlasBones * kFloatsPerBone);
        void* mapped = m_Device->MapBuffer(atlasBuf);
        if (mapped) std::memcpy(packed.data(), mapped, atlasBytes);
        m_Device->UnmapBuffer(atlasBuf);

        m_Device->DestroyBuffer(atlasBuf);
        return packed;
    }

    // One crossfade dispatch against the CPU reference `expected`. The data store keeps the
    // first upload under a GUID, so each test dispatches once.
    void ExpectCrossfade(const AAnim::AnimationClip& current, float currentTime, const BlendFrom& blend,
                         const std::vector<float>* expected = nullptr)
    {
        auto srcSkel = MakeChainSkeleton(3);
        auto tgtSkel = MakeChainSkeleton(3);
        const std::vector<AAnim::HumanBone> canon = {
            AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head };
        const std::vector<Mathematics::Quaternion> Q(3, Mathematics::Quaternion::Identity());
        auto srcRig = MakeRig(canon, Q);
        auto tgtRig = MakeRig(canon, Q);
        auto map = MakeMap();
        const auto cpu = expected ? *expected
                                  : ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, current,
                                                        currentTime, &blend);
        const auto gpu = DispatchGPU(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, current, currentTime, 3, &blend);
        ExpectAtlasMatches(cpu, gpu);
    }

    // The CPU atlas for one clip alone, on the same chain ExpectCrossfade uses.
    std::vector<float> SingleClipReference(const AAnim::AnimationClip& clip, float clipTime)
    {
        auto srcSkel = MakeChainSkeleton(3);
        auto tgtSkel = MakeChainSkeleton(3);
        const std::vector<AAnim::HumanBone> canon = {
            AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head };
        const std::vector<Mathematics::Quaternion> Q(3, Mathematics::Quaternion::Identity());
        auto srcRig = MakeRig(canon, Q);
        auto tgtRig = MakeRig(canon, Q);
        auto map = MakeMap();
        return ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, clip, clipTime);
    }

    // Plays `clip` on two four-bone chains of root, hips, spine and head, whose hips rest 1 m above the root, and
    // expects the CPU atlas on the GPU with the hips at that height.
    void ExpectHipsAtTheirRestHeight(const AAnim::AnimationClip& clip)
    {
        constexpr uint32_t kHipBone = 1;
        auto srcSkel = MakeChainSkeleton(4);
        auto tgtSkel = MakeChainSkeleton(4);
        SetScaledRest(srcSkel, 0, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
        SetScaledRest(tgtSkel, 0, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
        const std::vector<AAnim::HumanBone> canon = {AAnim::HumanBone::None, AAnim::HumanBone::Hips,
                                                     AAnim::HumanBone::Spine, AAnim::HumanBone::Head};
        auto rig = MakeRig(canon, std::vector<Mathematics::Quaternion>(4, Mathematics::Quaternion::Identity()));
        auto map = MakeMap();

        const auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *rig, *rig, *map, clip, 0.5f);
        const auto gpu = DispatchGPU(srcSkel, tgtSkel, *rig, *rig, *map, clip, 0.5f, 4);
        ExpectAtlasMatches(cpu, gpu);

        // The skin matrix times the bind pose is the hips' model-space transform.
        ASSERT_EQ(gpu.size(), 4u * 16u);
        const glm::mat4 skin = glm::make_mat4(&gpu[kHipBone * 16]);
        const glm::mat4 bind = glm::make_mat4(&tgtSkel.BindPose[kHipBone * 16]);
        EXPECT_NEAR(glm::vec3(skin * bind[3]).y, 1.0f, 1e-4f);
    }

    // -- Comparison ----------------------------------------------------

    void ExpectAtlasMatches(const std::vector<float>& cpu,
                             const std::vector<float>& gpu,
                             float tol = 1e-4f)
    {
        ASSERT_EQ(cpu.size(), gpu.size()) << "atlas float-count mismatch";
        for (size_t i = 0; i < cpu.size(); ++i)
        {
            ASSERT_TRUE(std::isfinite(gpu[i])) << "gpu[" << i << "] not finite";
            ASSERT_TRUE(std::isfinite(cpu[i])) << "cpu[" << i << "] not finite";
            EXPECT_NEAR(gpu[i], cpu[i], tol)
                << "atlas[" << i << "] cpu=" << cpu[i] << " gpu=" << gpu[i];
        }
    }

    static std::vector<uint8_t> LoadShader(const char* name)
    {
        namespace fs = std::filesystem;
        std::vector<std::string> searchPaths = {
            "Assets/Shaders/" + std::string(name),
            "../Assets/Shaders/" + std::string(name),
        };
#ifdef RENDERING_SOURCE_DIR
        searchPaths.push_back(std::string(RENDERING_SOURCE_DIR) + "/Shaders/" + name);
#endif
#ifdef GE_BINARY_DIR
        // Compiled .spv lives in the build dir's Shaders/ subdir (preset-agnostic).
        searchPaths.push_back(std::string(GE_BINARY_DIR) + "/Shaders/" + name);
#endif
        for (const auto& p : searchPaths)
        {
            auto bytes = Utils::ReadFile(p);
            if (!bytes.empty()) return bytes;
        }
        return {};
    }

    std::unique_ptr<IDevice> m_Device;
    std::vector<uint8_t> m_ShaderSpirv;
    RetargetGPUDataStore m_DataStore;
};

// ---------------------------------------------------------------------------
// Scenario 1 — same-rig animated.
// Source skel == target skel (3-bone chain identity-rest), clip animates
// bone 1 from identity to a 30° X-axis rotation. CPU and GPU should produce
// identical skin matrices.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, SameRigAnimated)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    auto srcSkel = MakeChainSkeleton(3);
    auto tgtSkel = MakeChainSkeleton(3);

    const std::vector<AAnim::HumanBone> canon = {
        AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head };
    const std::vector<Mathematics::Quaternion> Q(3, Mathematics::Quaternion::Identity());
    auto srcRig = MakeRig(canon, Q);
    auto tgtRig = MakeRig(canon, Q);
    auto map = MakeMap();

    // 30° rotation around X for bone 1 at t=duration.
    const glm::quat q0 = glm::quat(1, 0, 0, 0);
    const glm::quat q1 = glm::angleAxis(glm::radians(30.0f), glm::vec3(1, 0, 0));
    auto clip = MakeRotationClip(1, Mathematics::Quaternion(q0), Mathematics::Quaternion(q1), 1.0f);

    const float t = 0.5f;
    auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, t);
    auto gpu = DispatchGPU(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, t, /*skinJointCount=*/3);

    ExpectAtlasMatches(cpu, gpu);
}

// ---------------------------------------------------------------------------
// Scenario 2 — cross-rig synthetic 5° X-tilt.
// Source rig bones tilted 5° on X at bind; target rig identity bind.
// Clip plays the source's authored bind. Phase 25.3 semantics:
// target's authored visual matches the source's tilted bind chain (tilt5
// per bone in the chain). Verifies BindCorrection is correctly applied
// on GPU.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, CrossRigSyntheticTilt)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    const Mathematics::Quaternion tilt5(glm::angleAxis(glm::radians(5.0f), glm::vec3(1, 0, 0)));

    auto srcSkel = MakeChainSkeleton(3);
    auto tgtSkel = MakeChainSkeleton(3);
    // Source bones: 5° X-tilt rest.
    for (uint32_t b = 0; b < 3; ++b) SetRestRotation(srcSkel, b, tilt5);

    const std::vector<AAnim::HumanBone> canon = {
        AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head };
    // Source RetargetPoseRotation = inv(tilt5) so canonical bind = identity.
    const std::vector<Mathematics::Quaternion> srcQ(3, AAnim::Inverse(tilt5));
    const std::vector<Mathematics::Quaternion> tgtQ(3, Mathematics::Quaternion::Identity());
    auto srcRig = MakeRig(canon, srcQ);
    auto tgtRig = MakeRig(canon, tgtQ);
    auto map = MakeMap();

    // Clip plays source's authored bind (tilt5) on every bone.
    auto clip = MakeRotationClip(1, tilt5, tilt5, 1.0f);

    auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f);
    auto gpu = DispatchGPU(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f, 3);

    ExpectAtlasMatches(cpu, gpu);
}

// ---------------------------------------------------------------------------
// Scenario 3 — short-clip fallback.
// Skeleton has 3 bones, clip animates bone 0 only. Bones 1 and 2 should
// fall back to rest rotation. Verifies the GPU shader's "rest fallback for
// non-animated bones" matches the CPU's behavior.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, ShortClipRestFallback)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    auto srcSkel = MakeChainSkeleton(3);
    auto tgtSkel = MakeChainSkeleton(3);

    const std::vector<AAnim::HumanBone> canon = {
        AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head };
    const std::vector<Mathematics::Quaternion> Q(3, Mathematics::Quaternion::Identity());
    auto srcRig = MakeRig(canon, Q);
    auto tgtRig = MakeRig(canon, Q);
    auto map = MakeMap();

    // Clip animates only bone 0.
    auto clip = MakeRotationClip(0,
        Mathematics::Quaternion::Identity(),
        Mathematics::Quaternion(glm::angleAxis(glm::radians(45.0f), glm::vec3(0, 1, 0))),
        1.0f);

    auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 1.0f);
    auto gpu = DispatchGPU(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 1.0f, 3);

    ExpectAtlasMatches(cpu, gpu);
}

// ---------------------------------------------------------------------------
// Scenario 3b — scaled root.
// The target root has the rest pose of an FBX centimeter rig: scale 100 and
// -90° on X. The inverse bind includes the scale, so the skin matrices keep
// full size only when the kernel composes the rest scale, as the CPU path does.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, ScaledRootSkinsAtFullSize)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    const Mathematics::Quaternion centimeterRoot(glm::angleAxis(glm::radians(-90.0f), glm::vec3(1, 0, 0)));

    auto srcSkel = MakeChainSkeleton(3);
    auto tgtSkel = MakeChainSkeleton(3);
    SetScaledRest(tgtSkel, 0, centimeterRoot, Mathematics::Vector3(100.0f, 100.0f, 100.0f));

    const std::vector<AAnim::HumanBone> canon = {
        AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head };
    const std::vector<Mathematics::Quaternion> Q(3, Mathematics::Quaternion::Identity());
    auto srcRig = MakeRig(canon, Q);
    auto tgtRig = MakeRig(canon, Q);
    auto map = MakeMap();

    auto clip = MakeRotationClip(1,
        Mathematics::Quaternion::Identity(),
        Mathematics::Quaternion(glm::angleAxis(glm::radians(30.0f), glm::vec3(1, 0, 0))),
        1.0f);

    auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f);
    auto gpu = DispatchGPU(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f, 3);

    ExpectAtlasMatches(cpu, gpu);
}

// ---------------------------------------------------------------------------
// Scenario 3c — non-uniform scale under a rotated parent.
// The target root turns 90° on Z with rest scale (2, 1, 0.5), and the spine has
// rest scale (1, 2, 0.5). The clip turns the spine on X, so the spine's world
// transform has a shear. Only a full affine product matches the CPU palette.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, NonUniformScaleUnderRotatedParentMatchesCpu)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    auto srcSkel = MakeChainSkeleton(3);
    auto tgtSkel = MakeChainSkeleton(3);
    SetScaledRest(tgtSkel, 0, Mathematics::Quaternion(glm::angleAxis(glm::radians(90.0f), glm::vec3(0, 0, 1))),
                  Mathematics::Vector3(2.0f, 1.0f, 0.5f));
    SetScaledRest(tgtSkel, 1, Mathematics::Quaternion::Identity(), Mathematics::Vector3(1.0f, 2.0f, 0.5f));

    const std::vector<AAnim::HumanBone> canon = {
        AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head };
    const std::vector<Mathematics::Quaternion> Q(3, Mathematics::Quaternion::Identity());
    auto srcRig = MakeRig(canon, Q);
    auto tgtRig = MakeRig(canon, Q);
    auto map = MakeMap();

    auto clip = MakeRotationClip(1,
        Mathematics::Quaternion::Identity(),
        Mathematics::Quaternion(glm::angleAxis(glm::radians(30.0f), glm::vec3(1, 0, 0))),
        1.0f);

    auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f);
    auto gpu = DispatchGPU(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f, 3);

    ExpectAtlasMatches(cpu, gpu);
}

// ---------------------------------------------------------------------------
// Scenario 4 — animator crossfade.
// Mid-blend, the CPU path slerps the outgoing clip's pose into the current
// one before retargeting; the GPU path must produce the same palette. The two
// clips animate different bones, so each side of the blend falls back to rest
// for the other's bone.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, CrossfadeBlendsThePreviousClip)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    auto srcSkel = MakeChainSkeleton(3);
    auto tgtSkel = MakeChainSkeleton(3);

    const std::vector<AAnim::HumanBone> canon = {
        AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head };
    const std::vector<Mathematics::Quaternion> Q(3, Mathematics::Quaternion::Identity());
    auto srcRig = MakeRig(canon, Q);
    auto tgtRig = MakeRig(canon, Q);
    auto map = MakeMap();

    auto current = MakeRotationClip(1, Mathematics::Quaternion::Identity(),
        Mathematics::Quaternion(glm::angleAxis(glm::radians(60.0f), glm::vec3(1, 0, 0))), 1.0f);
    auto previous = MakeRotationClip(2, Mathematics::Quaternion::Identity(),
        Mathematics::Quaternion(glm::angleAxis(glm::radians(80.0f), glm::vec3(0, 1, 0))), 1.0f);
    // Both clips are sampled at their midpoint, where this reference's key nlerp equals the
    // upload's key slerp; the blend weight is off-center so the blend's own slerp is tested.
    const BlendFrom blend{previous.get(), 0.5f, 0.3f};

    auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *current, 0.5f, &blend);
    auto gpu = DispatchGPU(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *current, 0.5f, 3, &blend);

    ExpectAtlasMatches(cpu, gpu);
}

// ---------------------------------------------------------------------------
// Crossfade rules, one dispatch per test. Each pins one rule of the kernel's
// blend against the CPU reference, which blends as BlendLocalPoses does.
// Sample times sit on exact keys or clip midpoints, where the reference's key
// nlerp equals the upload's key slerp.
// ---------------------------------------------------------------------------

namespace
{
Mathematics::Quaternion AboutX(float degrees)
{
    return Mathematics::Quaternion(glm::angleAxis(glm::radians(degrees), glm::vec3(1, 0, 0)));
}

} // namespace

TEST_F(RetargetGPUParityTest, CrossfadeSamplesThePreviousClipAtItsOwnTime)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";
    auto current = MakeRotationClip(1, Mathematics::Quaternion::Identity(), AboutX(60.0f), 1.0f);
    auto previous = MakeRotationClip(2, Mathematics::Quaternion::Identity(), AboutX(-70.0f), 1.0f);
    ExpectCrossfade(*current, 0.5f, BlendFrom{previous.get(), 1.0f, 0.3f});
}

TEST_F(RetargetGPUParityTest, CrossfadeTakesTheShortArc)
{
    // 220 and 30 degrees about X on the same bone: the two quaternions' dot is negative.
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";
    ASSERT_LT(glm::dot(AboutX(30.0f).GetGLM(), AboutX(220.0f).GetGLM()), 0.0f);
    auto current = MakeRotationClip(1, AboutX(30.0f), AboutX(30.0f), 1.0f);
    auto previous = MakeRotationClip(1, AboutX(220.0f), AboutX(220.0f), 1.0f);
    ExpectCrossfade(*current, 0.5f, BlendFrom{previous.get(), 0.5f, 0.4f});
}

TEST_F(RetargetGPUParityTest, CrossfadeAtFullWeightIsTheCurrentClipAlone)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";
    auto current = MakeRotationClip(1, Mathematics::Quaternion::Identity(), AboutX(60.0f), 1.0f);
    auto previous = MakeRotationClip(2, Mathematics::Quaternion::Identity(), AboutX(-70.0f), 1.0f);
    const auto currentAlone = SingleClipReference(*current, 0.5f);
    ExpectCrossfade(*current, 0.5f, BlendFrom{previous.get(), 1.0f, 1.0f}, &currentAlone);
}

TEST_F(RetargetGPUParityTest, CrossfadeAtZeroWeightIsThePreviousClipAlone)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";
    auto current = MakeRotationClip(1, Mathematics::Quaternion::Identity(), AboutX(60.0f), 1.0f);
    auto previous = MakeRotationClip(2, Mathematics::Quaternion::Identity(), AboutX(-70.0f), 1.0f);
    const auto previousAlone = SingleClipReference(*previous, 1.0f);
    ExpectCrossfade(*current, 0.5f, BlendFrom{previous.get(), 1.0f, 0.0f}, &previousAlone);
}

TEST_F(RetargetGPUParityTest, CrossfadeBlendsTheHipTranslation)
{
    // Both clips carry a hip translation, blended by the crossfade weight.
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";
    auto current = MakeRotationAndHipClip(1, Mathematics::Quaternion::Identity(), AboutX(60.0f),
                                          glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 1.0f, 2.0f), 1.0f);
    auto previous = MakeRotationAndHipClip(2, Mathematics::Quaternion::Identity(), AboutX(-70.0f),
                                           glm::vec3(1.0f, 0.5f, 0.0f), glm::vec3(1.0f, 0.5f, 0.0f), 1.0f);
    ExpectCrossfade(*current, 0.5f, BlendFrom{previous.get(), 1.0f, 0.3f});
}

TEST_F(RetargetGPUParityTest, CrossfadeBelowZeroWeightClampsLikeTheCpu)
{
    // A weight below 0 given straight to both paths: BlendLocalPoses clamps the weight for rotations and
    // translations alike.
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";
    auto current = MakeRotationAndHipClip(1, Mathematics::Quaternion::Identity(), AboutX(60.0f),
                                          glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 1.0f, 2.0f), 1.0f);
    auto previous = MakeRotationAndHipClip(2, Mathematics::Quaternion::Identity(), AboutX(-70.0f),
                                           glm::vec3(1.0f, 0.5f, 0.0f), glm::vec3(1.0f, 0.5f, 0.0f), 1.0f);
    ExpectCrossfade(*current, 0.5f, BlendFrom{previous.get(), 1.0f, -0.5f});
}

TEST_F(RetargetGPUParityTest, CrossfadeAboveFullWeightClampsLikeTheCpu)
{
    // A weight above 1 given straight to both paths clamps as on the CPU.
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";
    auto current = MakeRotationAndHipClip(1, Mathematics::Quaternion::Identity(), AboutX(60.0f),
                                          glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 1.0f, 2.0f), 1.0f);
    auto previous = MakeRotationAndHipClip(2, Mathematics::Quaternion::Identity(), AboutX(-70.0f),
                                           glm::vec3(1.0f, 0.5f, 0.0f), glm::vec3(1.0f, 0.5f, 0.0f), 1.0f);
    ExpectCrossfade(*current, 0.5f, BlendFrom{previous.get(), 1.0f, 1.5f});
}

// ---------------------------------------------------------------------------
// Scenario 5 — hips under a scaled root.
// The target root has rest scale 2 and is the parent of the hips, so the hips
// rest 2 m above the ground. The clip holds the source hips at their rest
// height, so the target hips must stay at 2 m on both paths.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, HipsUnderScaledRootKeepTheirRestHeight)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    constexpr float kRootScale = 2.0f;
    constexpr uint32_t kTargetHipBone = 1;
    auto srcSkel = MakeChainSkeleton(3);
    auto tgtSkel = MakeChainSkeleton(4);
    SetScaledRest(tgtSkel, 0, Mathematics::Quaternion::Identity(),
                  Mathematics::Vector3(kRootScale, kRootScale, kRootScale));

    auto srcRig = MakeRig({AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head},
                          std::vector<Mathematics::Quaternion>(3, Mathematics::Quaternion::Identity()));
    auto tgtRig = MakeRig({AAnim::HumanBone::None, AAnim::HumanBone::Hips, AAnim::HumanBone::Spine,
                           AAnim::HumanBone::Head},
                          std::vector<Mathematics::Quaternion>(4, Mathematics::Quaternion::Identity()));
    tgtRig->ProportionsMutable().HipHeight = kRootScale;
    auto map = MakeMap();

    auto clip = MakeRotationAndHipClip(1, Mathematics::Quaternion::Identity(), AboutX(30.0f),
                                       glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f), 1.0f);

    auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f);
    auto gpu = DispatchGPU(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f, 4);
    ExpectAtlasMatches(cpu, gpu);

    // The skin matrix times the bind pose is the hips' model-space transform.
    const glm::mat4 skin = glm::make_mat4(&gpu[kTargetHipBone * 16]);
    const glm::mat4 bind = glm::make_mat4(&tgtSkel.BindPose[kTargetHipBone * 16]);
    const glm::vec3 hips(skin * bind[3]);
    EXPECT_NEAR(hips.y, kRootScale, 1e-4f);
}

// ---------------------------------------------------------------------------
// Scenario 5c — a clip without a translation channel for the hips.
// The CPU path plays the clip on the source skeleton, so the hips stand at
// their rest translation. The GPU must not drop them to the root, both when
// the clip has no translation channel at all and when another bone has one.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, AClipWithoutTranslationsLeavesTheHipsAtTheirRestHeight)
{
    if (!HasDevice())
        GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader())
        GTEST_SKIP() << "retarget_full.comp.spv not found";

    const auto clip = MakeRotationClip(2, Mathematics::Quaternion::Identity(), AboutX(30.0f), 1.0f);
    ExpectHipsAtTheirRestHeight(*clip);
}

TEST_F(RetargetGPUParityTest, AClipThatMovesAnotherBoneLeavesTheHipsAtTheirRestHeight)
{
    if (!HasDevice())
        GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader())
        GTEST_SKIP() << "retarget_full.comp.spv not found";

    // The hips have turn keys only; the spine has place keys.
    const auto clip = MakeRotationAndHipClip(1, Mathematics::Quaternion::Identity(), AboutX(20.0f),
                                             glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.1f, 1.0f, 0.0f), 1.0f, 2);
    ExpectHipsAtTheirRestHeight(*clip);
}

TEST_F(RetargetGPUParityTest, AClipThatDoesNotKeyTheHipsLeavesThemAtTheirRestHeight)
{
    if (!HasDevice())
        GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader())
        GTEST_SKIP() << "retarget_full.comp.spv not found";

    // The hips have no channel; the spine has turn and place keys.
    const auto clip = MakeRotationAndHipClip(2, Mathematics::Quaternion::Identity(), AboutX(20.0f),
                                             glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.1f, 1.0f, 0.0f), 1.0f, 2);
    ExpectHipsAtTheirRestHeight(*clip);
}

// ---------------------------------------------------------------------------
// Scenario 5d — a bone that the clip moves but does not turn.
// The spine rests turned 20 degrees and has place keys only. The CPU path
// keeps its rest turn; the GPU upload must not give it an identity turn.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, ABoneWithPlaceKeysOnlyKeepsItsRestTurn)
{
    if (!HasDevice())
        GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader())
        GTEST_SKIP() << "retarget_full.comp.spv not found";

    auto skeleton = MakeChainSkeleton(3);
    SetScaledRest(skeleton, 1, AboutX(20.0f), Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    auto target = skeleton;
    const std::vector<AAnim::HumanBone> canon = {AAnim::HumanBone::Hips, AAnim::HumanBone::Spine,
                                                 AAnim::HumanBone::Head};
    auto rig = MakeRig(canon, std::vector<Mathematics::Quaternion>(3, Mathematics::Quaternion::Identity()));
    auto map = MakeMap();
    // The hips turn at their rest; the spine has place keys only.
    const auto clip = MakeRotationAndHipClip(0, Mathematics::Quaternion::Identity(), Mathematics::Quaternion::Identity(),
                                             glm::vec3(0.0f, 1.0f, 0.0f), glm::vec3(0.0f, 1.2f, 0.0f), 1.0f, 1);

    const auto cpu = ComputeCPUReference(skeleton, target, *rig, *rig, *map, *clip, 0.5f);
    const auto gpu = DispatchGPU(skeleton, target, *rig, *rig, *map, *clip, 0.5f, 3);
    ExpectAtlasMatches(cpu, gpu);
}

// ---------------------------------------------------------------------------
// Scenario 5e — a lid outside both maps under the head.
// The lids have one name and rest on other axes. The clip turns the source
// lid 30 degrees; the target lid makes that turn in model space on both paths.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, ALidUnderTheHeadTurnsAsOnTheCpu)
{
    if (!HasDevice())
        GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader())
        GTEST_SKIP() << "retarget_full.comp.spv not found";

    constexpr uint32_t kLid = 3;
    const Mathematics::Quaternion sourceLidRest(glm::angleAxis(glm::radians(90.0f), glm::vec3(0, 1, 0)));
    const Mathematics::Quaternion targetLidRest(glm::angleAxis(glm::radians(40.0f), glm::vec3(0, 0, 1)));
    auto srcSkel = MakeChainSkeleton(4);
    auto tgtSkel = MakeChainSkeleton(4);
    SetScaledRest(srcSkel, kLid, sourceLidRest, Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    SetScaledRest(tgtSkel, kLid, targetLidRest, Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    for (AAnim::SkeletonData* skeleton : {&srcSkel, &tgtSkel})
    {
        skeleton->BoneNames = {"Hips", "Spine", "Head", "lid"};
        skeleton->BuildBoneNameLookup();
    }
    auto rig = MakeRig({AAnim::HumanBone::Hips, AAnim::HumanBone::Spine, AAnim::HumanBone::Head, AAnim::HumanBone::None},
                       std::vector<Mathematics::Quaternion>(4, Mathematics::Quaternion::Identity()));
    auto map = MakeMap();
    const glm::quat turn = AboutX(30.0f).GetGLM();
    auto clip = MakeRotationClip(kLid, sourceLidRest, Mathematics::Quaternion(sourceLidRest.GetGLM() * turn), 1.0f);

    const auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *rig, *rig, *map, *clip, 1.0f);
    const auto gpu = DispatchGPU(srcSkel, tgtSkel, *rig, *rig, *map, *clip, 1.0f, 4);
    ExpectAtlasMatches(cpu, gpu);

    // The parents rest unturned, so the source lid turns by rest * turn * inverse(rest) in model space.
    ASSERT_EQ(gpu.size(), 4u * 16u);
    const glm::mat4 skin = glm::make_mat4(&gpu[kLid * 16]);
    const glm::mat4 bind = glm::make_mat4(&tgtSkel.BindPose[kLid * 16]);
    const glm::quat model = glm::quat_cast(glm::mat3(skin * bind));
    const glm::quat expected = sourceLidRest.GetGLM() * turn * glm::inverse(sourceLidRest.GetGLM()) * targetLidRest.GetGLM();
    EXPECT_NEAR(std::abs(glm::dot(glm::normalize(model), expected)), 1.0f, 1e-5f);
}

// ---------------------------------------------------------------------------
// Scenario 5b — turned bones above the hips that the clip turns.
// The source hips sit under two ancestors: a root that rests turned with a
// non-uniform scale, and a bone that rests turned on another axis, which the
// clip turns further. The target root rests turned on a third axis. The hips'
// translation goes up the source ancestors as the clip turns them and down the
// target root's rest, so the shader must read the exported map in the CPU's order.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, HipsUnderTurnedBonesThatTheClipTurnsMatchTheCpu)
{
    if (!HasDevice())
        GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader())
        GTEST_SKIP() << "retarget_full.comp.spv not found";

    constexpr uint32_t kHipBone = 2;
    const Mathematics::Quaternion lowerRest(glm::angleAxis(glm::radians(50.0f), glm::vec3(0, 1, 0)));
    auto srcSkel = MakeChainSkeleton(5);
    auto tgtSkel = MakeChainSkeleton(5);
    SetScaledRest(srcSkel, 0, AboutX(-90.0f), Mathematics::Vector3(1.0f, 2.0f, 0.5f));
    SetScaledRest(srcSkel, 1, lowerRest, Mathematics::Vector3(1.0f, 1.0f, 1.0f));
    SetScaledRest(tgtSkel, 0, Mathematics::Quaternion(glm::angleAxis(glm::radians(60.0f), glm::vec3(0, 0, 1))),
                  Mathematics::Vector3(1.0f, 1.0f, 1.0f));

    const std::vector<AAnim::HumanBone> canon = {AAnim::HumanBone::None, AAnim::HumanBone::None, AAnim::HumanBone::Hips,
                                                 AAnim::HumanBone::Spine, AAnim::HumanBone::Head};
    const std::vector<Mathematics::Quaternion> Q(5, Mathematics::Quaternion::Identity());
    auto srcRig = MakeRig(canon, Q);
    auto tgtRig = MakeRig(canon, Q);
    auto map = MakeMap();

    // The clip turns the lower source ancestor 40 degrees about X from its rest and moves the hips.
    auto clip = MakeRotationAndHipClip(1, lowerRest, Mathematics::Quaternion(AboutX(40.0f).GetGLM() * lowerRest.GetGLM()),
                                       glm::vec3(0.1f, 0.9f, 0.2f), glm::vec3(0.15f, 1.0f, 0.3f), 1.0f, kHipBone);

    auto cpu = ComputeCPUReference(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f);
    // A plain pair goes first, so the pair under test lies in a later block and its offsets do not start at zero.
    auto plain = MakeChainSkeleton(5);
    DispatchGPU(plain, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f, 5, nullptr, kSourceSkeletonId + 10);
    auto gpu = DispatchGPU(srcSkel, tgtSkel, *srcRig, *tgtRig, *map, *clip, 0.5f, 5);
    ExpectAtlasMatches(cpu, gpu);
}

// ---------------------------------------------------------------------------
// Scenario 6 — one map, two source skeletons.
// A character plays a clip of source A under a map, then one of source B,
// whose Spine rests 60 degrees turned and whose rig turns it back. The upload
// for B is its own rig pair, so the GPU matches the CPU reference of B.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, OneMapWithTwoSourceSkeletonsUploadsARigPairForEach)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    const std::vector<AAnim::HumanBone> canon = {AAnim::HumanBone::Hips, AAnim::HumanBone::Spine,
                                                 AAnim::HumanBone::Head};
    const Mathematics::Quaternion spineRest(glm::angleAxis(glm::radians(60.0f), glm::vec3(0, 0, 1)));
    auto sourceA = MakeChainSkeleton(3);
    auto sourceB = MakeChainSkeleton(3);
    SetRestRotation(sourceB, 1, spineRest);
    auto target = MakeChainSkeleton(3);
    auto rigA = MakeRig(canon, std::vector<Mathematics::Quaternion>(3, Mathematics::Quaternion::Identity()));
    auto rigB = MakeRig(canon, {Mathematics::Quaternion::Identity(), AAnim::Inverse(spineRest),
                                Mathematics::Quaternion::Identity()});
    auto targetRig = MakeRig(canon, std::vector<Mathematics::Quaternion>(3, Mathematics::Quaternion::Identity()));
    auto map = MakeMap();
    auto clipA = MakeRotationClip(1, Mathematics::Quaternion::Identity(), AboutX(30.0f), 1.0f);
    auto clipB = MakeRotationClip(1, spineRest, spineRest * AboutX(30.0f), 1.0f);

    DispatchGPU(sourceA, target, *rigA, *targetRig, *map, *clipA, 0.5f, 3, nullptr, kSourceSkeletonId);
    const auto cpu = ComputeCPUReference(sourceB, target, *rigB, *targetRig, *map, *clipB, 0.5f);
    const auto gpu = DispatchGPU(sourceB, target, *rigB, *targetRig, *map, *clipB, 0.5f, 3, nullptr,
                                 kSourceSkeletonId + 10);
    ExpectAtlasMatches(cpu, gpu);
}

// The packed atlas rows of `bones` bones, each element `value`.
std::vector<float> FilledRows(uint32_t bones, float value)
{
    return std::vector<float>(bones * GameEngine::Engine::Renderer::BonePaletteLayout::kFloatsPerBone, value);
}

// ---------------------------------------------------------------------------
// Scenario 7 — two targets under one map, then a CPU palette.
// Characters with 60 and 3 skin joints take slots in that order; a palette
// that the CPU uploads follows them. The dispatch leaves its rows unchanged.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, TwoTargetsOfOneMapLeaveTheNextPaletteUnchanged)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    using namespace GameEngine::Engine::Renderer::BonePaletteLayout;
    constexpr uint32_t kWide = 60;
    constexpr uint32_t kNarrow = 3;
    constexpr float kUploaded = 7.0f;
    const std::vector<AAnim::HumanBone> canon = {AAnim::HumanBone::Hips, AAnim::HumanBone::Spine,
                                                 AAnim::HumanBone::Head};
    auto source = MakeChainSkeleton(3);
    auto wide = MakeChainSkeleton(kWide);
    auto narrow = MakeChainSkeleton(kNarrow);
    auto rig = MakeRig(canon, std::vector<Mathematics::Quaternion>(3, Mathematics::Quaternion::Identity()));
    auto map = MakeMap();
    auto clip = MakeRotationClip(1, Mathematics::Quaternion::Identity(), AboutX(30.0f), 1.0f);

    m_DataStore.Initialize(m_Device.get());
    m_DataStore.BeginFrame(0);
    const auto upload = [&](AAnim::SkeletonData& target, uint32_t targetId, uint32_t joints)
    {
        AAnim::RetargetNode node;
        node.Configure(nullptr, rig.get(), rig.get(), map.get());
        EXPECT_TRUE(node.Build(source, target));
        return m_DataStore.EnsureRigPairUploaded({map->GetGUID(), kSourceSkeletonId, 1, targetId, 1}, node, target,
                                                 joints);
    };
    const uint32_t clipIdx = m_DataStore.EnsureClipUploaded(clip->GetGUID(), *clip, kSourceSkeletonId, 1, source);
    std::vector<GPURetargetCharacterParams> chars(2);
    chars[0].rigPairHeaderIdx = upload(wide, 2, kWide);
    chars[0].paletteOffset = 0;
    chars[0].paletteJointCount = kWide;
    chars[1].rigPairHeaderIdx = upload(narrow, 3, kNarrow);
    chars[1].paletteOffset = kWide;
    chars[1].paletteJointCount = kNarrow;
    for (auto& character : chars)
    {
        ASSERT_NE(character.rigPairHeaderIdx, kRetargetInvalidIndex);
        character.clipHeaderIdx = clipIdx;
        character.clipTime = 0.5f;
    }

    std::vector<float> initial = FilledRows(kWide + kNarrow, 0.0f);
    const std::vector<float> uploaded = FilledRows(kNarrow, kUploaded);
    initial.insert(initial.end(), uploaded.begin(), uploaded.end());
    const std::vector<float> rows = DispatchCharacters(chars, kWide + 2 * kNarrow, initial);
    const std::vector<float> after(rows.begin() + (kWide + kNarrow) * kFloatsPerBone, rows.end());
    EXPECT_EQ(after, uploaded) << "a dispatch wrote into the palette after the two characters";
}

// ---------------------------------------------------------------------------
// Scenario 8 — a rig pair with more joints than the slot.
// The kernel writes no more rows than the character's slot holds, so the
// slot after it keeps its rows.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, ACharacterWritesNoRowPastItsSlot)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    using namespace GameEngine::Engine::Renderer::BonePaletteLayout;
    constexpr uint32_t kRigJoints = 6;
    constexpr uint32_t kSlotJoints = 3;
    constexpr float kNeighbor = 7.0f;
    const std::vector<AAnim::HumanBone> canon = {AAnim::HumanBone::Hips, AAnim::HumanBone::Spine,
                                                 AAnim::HumanBone::Head};
    auto source = MakeChainSkeleton(3);
    auto target = MakeChainSkeleton(kRigJoints);
    auto rig = MakeRig(canon, std::vector<Mathematics::Quaternion>(3, Mathematics::Quaternion::Identity()));
    auto map = MakeMap();
    auto clip = MakeRotationClip(1, Mathematics::Quaternion::Identity(), AboutX(30.0f), 1.0f);

    m_DataStore.Initialize(m_Device.get());
    m_DataStore.BeginFrame(0);
    AAnim::RetargetNode node;
    node.Configure(nullptr, rig.get(), rig.get(), map.get());
    ASSERT_TRUE(node.Build(source, target));
    std::vector<GPURetargetCharacterParams> chars(1);
    chars[0].rigPairHeaderIdx = m_DataStore.EnsureRigPairUploaded(
        {map->GetGUID(), kSourceSkeletonId, 1, kTargetSkeletonId, 1}, node, target, kRigJoints);
    chars[0].clipHeaderIdx = m_DataStore.EnsureClipUploaded(clip->GetGUID(), *clip, kSourceSkeletonId, 1, source);
    chars[0].clipTime = 0.5f;
    chars[0].paletteOffset = 0;
    chars[0].paletteJointCount = kSlotJoints;
    ASSERT_NE(chars[0].rigPairHeaderIdx, kRetargetInvalidIndex);

    std::vector<float> initial = FilledRows(kSlotJoints, 0.0f);
    const std::vector<float> neighbor = FilledRows(kRigJoints - kSlotJoints, kNeighbor);
    initial.insert(initial.end(), neighbor.begin(), neighbor.end());
    const std::vector<float> rows = DispatchCharacters(chars, kRigJoints, initial);
    const std::vector<float> after(rows.begin() + kSlotJoints * kFloatsPerBone, rows.end());
    EXPECT_EQ(after, neighbor) << "the dispatch wrote past the character's slot";
    EXPECT_NE(std::vector<float>(rows.begin(), rows.begin() + kSlotJoints * kFloatsPerBone),
              FilledRows(kSlotJoints, 0.0f))
        << "premise: the dispatch writes the character's own slot";
}

// ---------------------------------------------------------------------------
// Scenario 9 — a channel whose stored bone is not the bone of its name.
// The source skeleton names its bones; the clip's channel is named Spine
// but stores index 2. The GPU drives the Spine, as the CPU sampler binds
// the channel by its name, so it matches a clip stored at the Spine.
// ---------------------------------------------------------------------------

TEST_F(RetargetGPUParityTest, AChannelDrivesTheBoneOfItsNameAsOnTheCpu)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    const std::vector<AAnim::HumanBone> canon = {AAnim::HumanBone::Hips, AAnim::HumanBone::Spine,
                                                 AAnim::HumanBone::Head};
    auto source = MakeChainSkeleton(3);
    source.BoneNames = {"Hips", "Spine", "Head"};
    source.BuildBoneNameLookup();
    auto target = MakeChainSkeleton(3);
    auto rig = MakeRig(canon, std::vector<Mathematics::Quaternion>(3, Mathematics::Quaternion::Identity()));
    auto map = MakeMap();
    auto atSpine = MakeRotationClip(1, Mathematics::Quaternion::Identity(), AboutX(30.0f), 1.0f);
    auto named = MakeRotationClip(2, Mathematics::Quaternion::Identity(), AboutX(30.0f), 1.0f);
    std::vector<AAnim::AnimChannel> channels = named->GetChannels();
    channels[0].targetName = "Spine";
    channels[0].targetNameId = HashStringId("Spine");
    named->SetChannelsAndDurationForTest(channels, 1.0f);

    const auto cpu = ComputeCPUReference(source, target, *rig, *rig, *map, *atSpine, 0.5f);
    const auto gpu = DispatchGPU(source, target, *rig, *rig, *map, *named, 0.5f, 3);
    ExpectAtlasMatches(cpu, gpu);
}

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN

// Frames of retargeted bodies on a device that counts what the CPU writes to each buffer. The validation layer is on.
// Each body has a map, a target skeleton and a clip of its own, so it adds one rig pair and one clip.
class RetargetGPUUploadTest : public RetargetGPUParityTest
{
protected:
    static constexpr const char* kClipBuffer = "RetargetClipBuf";
    static constexpr const char* kRigBuffer = "RetargetRigBuf";

    struct Body
    {
        std::unique_ptr<AAnim::RetargetMap> Map;
        std::unique_ptr<AAnim::AnimationClip> Clip;
        AAnim::SkeletonData Target;
        float ClipTime = 0.0f;
    };

    void SetUp() override
    {
        auto device = std::make_unique<GameEngine::Tests::BufferWriteCountingDevice>();
        DeviceDesc desc{};
        desc.applicationName = "RetargetGPUUploadTest";
        desc.preferredAPI = GraphicsAPI::Vulkan;
        desc.enableDebugLayer = true;
        desc.enableSwapchain = false;
        if (!device->Initialize(desc))
            return;
        m_Counting = device.get();
        m_Device = std::move(device);
        m_Device->ResetValidationStats();
        m_ShaderSpirv = LoadShader("retarget_full.comp.spv");
        ASSERT_TRUE(m_DataStore.Initialize(m_Device.get()));
        const std::vector<AAnim::HumanBone> canon = {AAnim::HumanBone::Hips, AAnim::HumanBone::Spine,
                                                     AAnim::HumanBone::Head};
        m_Rig = MakeRig(canon, std::vector<Mathematics::Quaternion>(3, Mathematics::Quaternion::Identity()));
    }

    void TearDown() override
    {
        const ValidationStats validation = m_Device ? m_Device->GetValidationStats() : ValidationStats{};
        for (const auto& message : validation.Vuids)
            EXPECT_FALSE(message.IsError) << message.Vuid << ": " << message.FirstMessage;
        RetargetGPUParityTest::TearDown();
    }

    // A body whose clip turns the spine by `degrees` and lifts the hip over `seconds`, at the middle of the clip.
    static Body MakeBody(float degrees, float seconds, uint32_t joints)
    {
        const glm::quat turned = glm::angleAxis(glm::radians(degrees), glm::vec3(1, 0, 0));
        Body body;
        body.Map = MakeMap();
        body.Clip = MakeRotationAndHipClip(1, Mathematics::Quaternion::Identity(), Mathematics::Quaternion(turned),
                                           glm::vec3(0.0f), glm::vec3(0.0f, degrees * 0.1f, 0.0f), seconds);
        body.Target = MakeChainSkeleton(joints);
        body.ClipTime = seconds * 0.5f;
        return body;
    }

    // One frame of all bodies. Returns how many palettes differ from the CPU reference.
    uint32_t WrongPalettesOfAFrame(std::vector<Body>& bodies)
    {
        using namespace GameEngine::Engine::Renderer::BonePaletteLayout;
        m_Counting->ClearWrites();
        m_DataStore.BeginFrame(m_Frame++);
        std::vector<GPURetargetCharacterParams> chars;
        uint32_t atlasBones = 0;
        for (uint32_t index = 0; index < bodies.size(); ++index)
        {
            Body& body = bodies[index];
            AAnim::RetargetNode node;
            node.Configure(nullptr, m_Rig.get(), m_Rig.get(), body.Map.get());
            EXPECT_TRUE(node.Build(m_Source, body.Target));
            const uint32_t joints = body.Target.BoneCount;
            GPURetargetCharacterParams character{};
            character.rigPairHeaderIdx = m_DataStore.EnsureRigPairUploaded(
                {body.Map->GetGUID(), kSourceSkeletonId, 1, kTargetSkeletonId + index, 1}, node, body.Target, joints);
            character.clipHeaderIdx =
                m_DataStore.EnsureClipUploaded(body.Clip->GetGUID(), *body.Clip, kSourceSkeletonId, 1, m_Source);
            character.clipTime = body.ClipTime;
            character.paletteOffset = atlasBones;
            character.paletteJointCount = joints;
            chars.push_back(character);
            atlasBones += joints;
        }

        const std::vector<float> rows = DispatchCharacters(chars, atlasBones, {});
        uint32_t wrong = 0;
        for (uint32_t index = 0; index < bodies.size(); ++index)
        {
            Body& body = bodies[index];
            const std::vector<float> expected =
                ComputeCPUReference(m_Source, body.Target, *m_Rig, *m_Rig, *body.Map, *body.Clip, body.ClipTime);
            bool right = true;
            for (uint32_t joint = 0; joint < body.Target.BoneCount; ++joint)
            {
                float actual[16];
                UnpackRowsToMat4(rows.data() + (chars[index].paletteOffset + joint) * kFloatsPerBone, actual);
                for (uint32_t element = 0; element < 16; ++element)
                    right &= std::fabs(actual[element] - expected[joint * 16 + element]) <= kTolerance;
            }
            wrong += right ? 0u : 1u;
        }
        return wrong;
    }

    void ExpectWrites(const char* buffer, uint32_t calls, size_t bytes) const
    {
        const auto writes = m_Counting->WritesTo(buffer);
        std::printf("[frame-count] frame %u: %s %u writes, %zu bytes\n", m_Frame, buffer, writes.Calls, writes.Bytes);
        EXPECT_EQ(writes.Calls, calls) << buffer;
        EXPECT_EQ(writes.Bytes, bytes) << buffer;
    }

    // The chains reach 60 units from the root, where one step of a float is 4e-6 and the kernel composes 60 joints.
    static constexpr float kTolerance = 5e-4f;

    // The validation layer also checks the barriers of the copy into a grown buffer. It reads the shader accesses only
    // with ordinary descriptor sets.
    GameEngine::Testing::ScopedEnvVar m_SyncValidation{"GE_VK_SYNC_VALIDATION", "1"};
    GameEngine::Testing::ScopedEnvVar m_NoValidationAssert{"GE_VK_VALIDATION_ASSERT", "0"};
    GameEngine::Testing::ScopedEnvVar m_OrdinarySets{"GE_VK_USE_DESCRIPTOR_BUFFER", "0"};
    GameEngine::Testing::ScopedEnvVar m_ShaderAccesses{"VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC", "1"};
    GameEngine::Tests::BufferWriteCountingDevice* m_Counting = nullptr;
    AAnim::SkeletonData m_Source = MakeChainSkeleton(3);
    std::unique_ptr<AAnim::HumanoidRig> m_Rig;
    uint32_t m_Frame = 0;
};

// Ten rig pairs and ten clips that start in one frame are one write to each buffer. One pair and one clip more write
// their own bytes, and a frame with nothing new writes no byte.
TEST_F(RetargetGPUUploadTest, AFrameWritesTheClipAndRigBuffersOnceAndOnlyWhatIsNew)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    std::vector<Body> bodies;
    for (uint32_t index = 0; index < 10; ++index)
        bodies.push_back(MakeBody(5.0f + static_cast<float>(index), 1.0f, 3));
    EXPECT_EQ(WrongPalettesOfAFrame(bodies), 0u);
    ExpectWrites(kClipBuffer, 1, m_DataStore.GetClipUsedBytes());
    ExpectWrites(kRigBuffer, 1, m_DataStore.GetRigUsedBytes());

    const size_t earlierClips = m_DataStore.GetClipUsedBytes();
    const size_t earlierRigs = m_DataStore.GetRigUsedBytes();
    bodies.push_back(MakeBody(-20.0f, 1.0f, 3));
    EXPECT_EQ(WrongPalettesOfAFrame(bodies), 0u);
    ExpectWrites(kClipBuffer, 1, m_DataStore.GetClipUsedBytes() - earlierClips);
    ExpectWrites(kRigBuffer, 1, m_DataStore.GetRigUsedBytes() - earlierRigs);

    EXPECT_EQ(WrongPalettesOfAFrame(bodies), 0u);
    ExpectWrites(kClipBuffer, 0, 0);
    ExpectWrites(kRigBuffer, 0, 0);
}

// Bodies with a long clip join a running scene in each of three frames, so the clip buffer grows in each and the rig
// buffer grows too. Every pose stays right, and the CPU writes the new clip and the new rig pairs only.
TEST_F(RetargetGPUUploadTest, EveryRetargetedPoseStaysRightWhileTheBuffersGrow)
{
    if (!HasDevice()) GTEST_SKIP() << "No Vulkan device available";
    if (!HasShader()) GTEST_SKIP() << "retarget_full.comp.spv not found";

    std::vector<Body> bodies;
    bodies.push_back(MakeBody(30.0f, 1.0f, 3));
    EXPECT_EQ(WrongPalettesOfAFrame(bodies), 0u);
    const BufferHandle firstRigs = m_DataStore.GetRigBuffer();

    for (float seconds : {200.0f, 400.0f, 800.0f})
    {
        const BufferHandle replaced = m_DataStore.GetClipBuffer();
        const size_t earlierClips = m_DataStore.GetClipUsedBytes();
        const size_t earlierRigs = m_DataStore.GetRigUsedBytes();
        bodies.push_back(MakeBody(seconds * 0.05f, seconds, 60));
        for (uint32_t index = 0; index < 3; ++index)
            bodies.push_back(MakeBody(-7.0f * static_cast<float>(index + 1), 1.0f, 60));

        EXPECT_EQ(WrongPalettesOfAFrame(bodies), 0u) << seconds << " s";
        ASSERT_NE(m_DataStore.GetClipBuffer(), replaced) << "premise: the clip of " << seconds << " s does not fit";
        ExpectWrites(kClipBuffer, 1, m_DataStore.GetClipUsedBytes() - earlierClips);
        ExpectWrites(kRigBuffer, 1, m_DataStore.GetRigUsedBytes() - earlierRigs);
        EXPECT_FALSE(m_Counting->WasDestroyed(replaced)) << "the frame still reads the buffer that it replaced";
    }
    EXPECT_NE(m_DataStore.GetRigBuffer(), firstRigs) << "premise: the rig pairs do not fit the first buffer";
    EXPECT_EQ(WrongPalettesOfAFrame(bodies), 0u);
}

#endif
