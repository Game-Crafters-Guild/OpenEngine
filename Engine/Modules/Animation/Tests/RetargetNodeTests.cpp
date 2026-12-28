#include <gtest/gtest.h>

#include "Animation/AnimationPose.h"
#include "Animation/EvaluationContext.h"
#include "Animation/HumanBone.h"
#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/PoseStack.h"
#include "Animation/QuaternionMath.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Animation/Skeleton/SkeletonProfile.h"

#include "AssetCore/GUID.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Memory/AllocationCountScope.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <array>
#include <filesystem>
#include <string>
#include <tuple>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Animation;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;

namespace
{

constexpr float kSameRigToleranceDeg = 1e-3f; // 1 milli-degree per bone
constexpr float kCrossRigToleranceDeg = 0.01f;
constexpr float kCrossValidationToleranceDeg = 1e-3f; // 1 milli-degree

float DegBetween(const Quaternion& a, const Quaternion& b)
{
    return AngleBetweenDegrees(a, b);
}

Quaternion AxisAngleDeg(const Vector3& axis, float deg)
{
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    return Quaternion::FromAxisAngle(axis, deg * kDegToRad);
}

// Trivial source-pose provider: copies a stored pose into outPose on
// Evaluate.
class StaticPoseNode : public AnimGraphNode
{
public:
    AnimationPose Pose;
    void Evaluate(EvaluationContext& /*ctx*/, AnimationPose& outPose) override
    {
        outPose = Pose;
    }
};

// Construct a tiny SkeletonData with N bones, parents 0,1,2... (each
// bone parented to the previous), rest local rotation per bone provided
// in restRot, rest local translation each (1,0,0) so the chain extends
// along X.
SkeletonData MakeChain(const std::vector<Quaternion>& restRot)
{
    const uint32_t bones = static_cast<uint32_t>(restRot.size());
    SkeletonData s;
    s.BoneCount = bones;
    s.Parent.resize(bones);
    s.RestTranslation.resize(bones * 3, 0.0f);
    s.RestRotation.resize(bones * 4, 0.0f);
    s.RestScale.resize(bones * 3, 1.0f);
    s.RestLocalMatrix.resize(bones * 16, 0.0f);
    s.BoneNames.resize(bones);
    for (uint32_t i = 0; i < bones; ++i)
    {
        s.Parent[i] = (i == 0) ? -1 : static_cast<int32>(i - 1);
        // Each bone offset by (1,0,0) along its parent's X.
        if (i > 0)
        {
            s.RestTranslation[i * 3 + 0] = 1.0f;
        }
        const glm::quat& q = restRot[i].GetGLM();
        s.RestRotation[i * 4 + 0] = q.x;
        s.RestRotation[i * 4 + 1] = q.y;
        s.RestRotation[i * 4 + 2] = q.z;
        s.RestRotation[i * 4 + 3] = q.w;
        s.RestScale[i * 3 + 0] = 1.0f;
        s.RestScale[i * 3 + 1] = 1.0f;
        s.RestScale[i * 3 + 2] = 1.0f;
        // identity rest local matrix is fine for these tests
        s.RestLocalMatrix[i * 16 + 0]  = 1.0f;
        s.RestLocalMatrix[i * 16 + 5]  = 1.0f;
        s.RestLocalMatrix[i * 16 + 10] = 1.0f;
        s.RestLocalMatrix[i * 16 + 15] = 1.0f;
        s.BoneNames[i] = "bone" + std::to_string(i);
    }
    s.BuildBoneNameLookup();
    return s;
}

// Populate an existing rig in place. Returns nothing — caller owns the rig
// (HumanoidRig inherits Asset which is non-copyable / non-movable).
void PopulateRig(HumanoidRig& rig,
                 const std::vector<HumanBone>& canonical,
                 const std::vector<Quaternion>& retargetQ,
                 const std::vector<HumanoidChain>& chains,
                 HumanBone translationBone = HumanBone::Hips,
                 float hipHeight = 1.0f)
{
    auto& bm = rig.BoneMapMutable();
    bm.clear();
    for (size_t i = 0; i < canonical.size(); ++i)
    {
        if (canonical[i] == HumanBone::None) continue;
        HumanoidBoneMapping m;
        m.Canonical = canonical[i];
        m.SourceBoneName = "bone" + std::to_string(i);
        m.CachedSourceIndex = static_cast<uint32_t>(i);
        m.RetargetPoseRotation = retargetQ[i];
        bm.push_back(m);
    }
    rig.ChainsMutable() = chains;
    auto& tb = rig.TranslationBonesMutable();
    tb.clear();
    tb.push_back(translationBone);
    rig.ProportionsMutable().HipHeight = hipHeight;
}

// The hips as retarget_full.comp writes them from the export: up the exported source
// ancestors with the clip's local rotations and rest scales, then the exported target map.
Vector3 ExportedHips(const RetargetNode::GPUExport& exported, const AnimationPose& clip, Vector3 hips)
{
    for (size_t i = 0; i < exported.HipSourceAncestors.size(); ++i)
    {
        const Vector3& scale = exported.HipSourceAncestorScales[i];
        hips = clip.Rotations[exported.HipSourceAncestors[i]].Normalized().Rotate(
            Vector3(hips.x * scale.x, hips.y * scale.y, hips.z * scale.z));
    }
    return exported.HipModelToTargetParents.Transform(hips);
}

// The model-space linear part (rotation and scale) of the parent of `bone`, with the
// clip's local rotations and the skeleton's rest scales.
glm::mat3 ParentModelLinear(const SkeletonData& skel, const AnimationPose& clip, uint32_t bone)
{
    std::vector<uint32_t> ancestors;
    for (int32 a = skel.Parent[bone]; a >= 0; a = skel.Parent[static_cast<size_t>(a)])
        ancestors.push_back(static_cast<uint32_t>(a));
    glm::mat4 world(1.0f);
    for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it)
    {
        const glm::vec3 scale(skel.RestScale[*it * 3 + 0], skel.RestScale[*it * 3 + 1], skel.RestScale[*it * 3 + 2]);
        world = world * glm::mat4_cast(clip.Rotations[*it].GetGLM()) * glm::scale(glm::mat4(1.0f), scale);
    }
    return glm::mat3(world);
}

EvaluationContext MakeCtx(PoseStack& stack)
{
    EvaluationContext ctx;
    ctx.ScratchStack = &stack;
    ctx.DeltaTime = 0.0f;
    return ctx;
}

// Reference: Formulation B runtime decode from Appendix B (Phase 3 form).
// qSrcDelta[b] = inverse(srcRetargetPose[b]) * srcLocalPose[b]
// where srcRetargetPose[b] = RetargetPoseRotation[b] * bind_src[b].
// Parent-shift is identity in Phase 3 / Phase 11 (see RetargetNode::Build
// comment); the simple form is correct when the runtime always writes parents
// at their retarget pose, which the retarget pipeline guarantees.
Quaternion FormulationB_qSrcDelta(const SkeletonData& skel,
                                  const HumanoidRig& rig,
                                  const AnimationPose& clipKeys,
                                  uint32_t boneIdx)
{
    auto getCanonical = [&](uint32_t b) -> HumanBone
    {
        for (const auto& m : rig.BoneMap())
            if (m.CachedSourceIndex == b) return m.Canonical;
        return HumanBone::None;
    };
    auto getRetargetQ = [&](uint32_t b) -> Quaternion
    {
        for (const auto& m : rig.BoneMap())
            if (m.CachedSourceIndex == b) return m.RetargetPoseRotation;
        return Quaternion::Identity();
    };
    auto restRot = [&](uint32_t b) -> Quaternion
    {
        if (skel.RestRotation.size() < (b + 1) * 4) return Quaternion::Identity();
        const float* rp = &skel.RestRotation[b * 4];
        return Quaternion(glm::quat(rp[3], rp[0], rp[1], rp[2]));
    };

    if (getCanonical(boneIdx) == HumanBone::None)
        return clipKeys.Rotations[boneIdx];

    const Quaternion bind_src = restRot(boneIdx);
    const Quaternion srcRetarget = (getRetargetQ(boneIdx) * bind_src).Normalized();

    return (Inverse(srcRetarget) * clipKeys.Rotations[boneIdx]).Normalized();
}

} // namespace

// ===== Tests =====

// Same-rig identity: source rig == target rig, retarget pose identity, clip
// plays its rest pose -> output rotations match the rest pose.
TEST(RetargetNodeTests, SameRig_RestPose_IdentityWithinTolerance)
{
    // 3-bone chain: hips, spine, head. All identity rest.
    std::vector<Quaternion> rest = {
        Quaternion::Identity(),
        Quaternion::Identity(),
        Quaternion::Identity()
    };
    SkeletonData skel = MakeChain(rest);
    HumanoidChain spineChain;
    spineChain.Kind = ChainKind::Spine;
    spineChain.Start = HumanBone::Hips;
    spineChain.End = HumanBone::Head;
    spineChain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};

    std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};
    std::vector<Quaternion> retargetQ(3, Quaternion::Identity());
    HumanoidRig rig(GUID(), std::filesystem::path("test://rig.humanoidrig.json"));
    PopulateRig(rig, canon, retargetQ, {spineChain});

    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    {
        ChainPairing p;
        p.Kind = ChainKind::Spine;
        p.FK.RotationMode = FKRotationMode::OneToOne;
        p.FK.RotationAlpha = 1.0f;
        map.ChainMapMutable().push_back(p);
    }

    StaticPoseNode source;
    source.Pose.Resize(3);
    for (uint32_t b = 0; b < 3; ++b) source.Pose.Rotations[b] = Quaternion::Identity();

    RetargetNode node;
    node.Configure(&source, &rig, &rig, &map);
    ASSERT_TRUE(node.Build(skel, skel));

    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);

    AnimationPose out;
    node.Evaluate(ctx, out);

    ASSERT_EQ(out.BoneCount, 3u);
    for (uint32_t b = 0; b < 3; ++b)
        EXPECT_LT(DegBetween(out.Rotations[b], Quaternion::Identity()), kSameRigToleranceDeg);
}

// Same-rig clip plays a non-identity pose: target reproduces it within
// 1e-4° per bone.
TEST(RetargetNodeTests, SameRig_PerturbedClip_ReproducesSource)
{
    std::vector<Quaternion> rest = {
        Quaternion::Identity(),
        Quaternion::Identity(),
        Quaternion::Identity()
    };
    SkeletonData skel = MakeChain(rest);
    HumanoidChain spineChain;
    spineChain.Kind = ChainKind::Spine;
    spineChain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};

    std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};
    std::vector<Quaternion> retargetQ(3, Quaternion::Identity());
    HumanoidRig rig(GUID(), std::filesystem::path("test://rig.humanoidrig.json"));
    PopulateRig(rig, canon, retargetQ, {spineChain});

    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p;
    p.Kind = ChainKind::Spine;
    p.FK.RotationMode = FKRotationMode::OneToOne;
    p.FK.RotationAlpha = 1.0f;
    map.ChainMapMutable().push_back(p);

    // Clip: each bone rotated 10°, 20°, 30° on Y.
    StaticPoseNode source;
    source.Pose.Resize(3);
    source.Pose.Rotations[0] = AxisAngleDeg({0,1,0}, 10.0f);
    source.Pose.Rotations[1] = AxisAngleDeg({0,1,0}, 20.0f);
    source.Pose.Rotations[2] = AxisAngleDeg({0,1,0}, 30.0f);

    RetargetNode node;
    node.Configure(&source, &rig, &rig, &map);
    ASSERT_TRUE(node.Build(skel, skel));

    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    node.Evaluate(ctx, out);

    ASSERT_EQ(out.BoneCount, 3u);
    for (uint32_t b = 0; b < 3; ++b)
        EXPECT_LT(DegBetween(out.Rotations[b], source.Pose.Rotations[b]), kSameRigToleranceDeg);
}

// Cross-rig 5° X-tilt source bind, identity-bind target. Source plays its
// authored bind (clip = tilt5). Phase 25.2 semantics: target preserves the
// SOURCE'S authored visual, not target's bind visual. So target's resulting
// world rotation matches source's authored world (= tilt5 at bone 0, tilt10
// at bone 1, tilt15 at bone 2 — chained 5° tilts), and target's local
// rotation per bone is tilt5 (the per-bone delta that builds those world
// rotations on a chain whose bind is identity).
//
// The bake Q sets the rig's CANONICAL T-pose to identity world (Q = inv(bind)
// at every bone). At runtime, source clip is read in source's AUTHORED frame
// (no Q applied to clip locals); the world-space delta from source's
// canonical bind to source's authored clip carries the bind offset onto
// target. With matching canonical Q (here both rigs reduce to canonical
// T-pose at bind), target's pose is source's authored visual.
TEST(RetargetNodeTests, CrossRig_5DegXTilt_TargetPreservesSourceAuthoredVisual)
{
    const Quaternion tilt5 = AxisAngleDeg({1,0,0}, 5.0f);

    // Source rig: bones tilted 5° on X.
    std::vector<Quaternion> srcRest = {tilt5, tilt5, tilt5};
    SkeletonData srcSkel = MakeChain(srcRest);

    // Target rig: identity bind.
    std::vector<Quaternion> tgtRest = {
        Quaternion::Identity(),
        Quaternion::Identity(),
        Quaternion::Identity()
    };
    SkeletonData tgtSkel = MakeChain(tgtRest);

    HumanoidChain spineChain;
    spineChain.Kind = ChainKind::Spine;
    spineChain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};

    std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};
    // Source RetargetPoseRotation: Q s.t. Q * bind_src = identity (canonical
    // T-pose at bind). Under the chain-aware bake, parent-canonical is
    // identity at every bone, so per-bone Q = inv(bind_src) suffices.
    std::vector<Quaternion> srcRetargetQ(3, Inverse(tilt5));
    // Target RetargetPoseRotation: identity (already canonical T-pose at bind).
    std::vector<Quaternion> tgtRetargetQ(3, Quaternion::Identity());

    HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcRig.humanoidrig.json"));
    PopulateRig(srcRig, canon, srcRetargetQ, {spineChain});
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtRig.humanoidrig.json"));
    PopulateRig(tgtRig, canon, tgtRetargetQ, {spineChain});

    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p;
    p.Kind = ChainKind::Spine;
    p.FK.RotationMode = FKRotationMode::OneToOne;
    p.FK.RotationAlpha = 1.0f;
    map.ChainMapMutable().push_back(p);

    // Source plays its authored bind: clip locals = tilt5 (= source bind).
    StaticPoseNode source;
    source.Pose.Resize(3);
    for (uint32_t b = 0; b < 3; ++b)
        source.Pose.Rotations[b] = tilt5;

    RetargetNode node;
    node.Configure(&source, &srcRig, &tgtRig, &map);
    ASSERT_TRUE(node.Build(srcSkel, tgtSkel));

    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    node.Evaluate(ctx, out);

    ASSERT_EQ(out.BoneCount, 3u);
    // Target locals match source's authored bind (tilt5 per bone): the
    // per-bone delta that produces source's authored world chain (5°, 10°,
    // 15°) on a target rig with identity bind. This is the cross-rig
    // "preserve source visual" guarantee at the bind frame.
    for (uint32_t b = 0; b < 3; ++b)
    {
        const float err = DegBetween(out.Rotations[b], tilt5);
        EXPECT_LT(err, kCrossRigToleranceDeg)
            << "bone " << b << " err=" << err << " deg";
    }
}

// A source that keys nothing: every bone at the rest of the skeleton that the context names, as a clip player gives.
class RestOfContextNode : public AnimGraphNode
{
public:
    uint32_t Bones = 0;
    void Evaluate(EvaluationContext& ctx, AnimationPose& outPose) override
    {
        outPose.Resize(Bones);
        for (uint32_t b = 0; b < Bones; ++b)
        {
            const float* r = ctx.TargetSkeleton ? &ctx.TargetSkeleton->RestRotation[b * 4u] : nullptr;
            outPose.Rotations[b] = r ? Quaternion(r[3], r[0], r[1], r[2]) : Quaternion::Identity();
        }
    }
};

// The retarget's source is played on the source skeleton: a source bone that no key moves stands at the source's rest,
// so the target shows the source's rest (5 degrees per bone), not the target's rest taken as a source pose. A node that
// cannot evaluate gives the target's rest in every bone.
TEST(RetargetNodeTests, TheSourceIsPlayedOnTheSourceSkeleton)
{
    const Quaternion tilt5 = AxisAngleDeg({1, 0, 0}, 5.0f);
    const SkeletonData srcSkel = MakeChain({tilt5, tilt5, tilt5});
    const SkeletonData tgtSkel = MakeChain(std::vector<Quaternion>(3, Quaternion::Identity()));
    HumanoidChain spineChain;
    spineChain.Kind = ChainKind::Spine;
    spineChain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};
    const std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};
    HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcRig.humanoidrig.json"));
    PopulateRig(srcRig, canon, std::vector<Quaternion>(3, Inverse(tilt5)), {spineChain});
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtRig.humanoidrig.json"));
    PopulateRig(tgtRig, canon, std::vector<Quaternion>(3, Quaternion::Identity()), {spineChain});
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing pairing;
    pairing.Kind = ChainKind::Spine;
    pairing.FK.RotationMode = FKRotationMode::OneToOne;
    pairing.FK.RotationAlpha = 1.0f;
    map.ChainMapMutable().push_back(pairing);
    RestOfContextNode source;
    source.Bones = 3;
    RetargetNode node;
    node.Configure(&source, &srcRig, &tgtRig, &map);
    ASSERT_TRUE(node.Build(srcSkel, tgtSkel));

    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    ctx.SourceSkeleton = &srcSkel;
    ctx.TargetSkeleton = &tgtSkel;
    AnimationPose out;
    node.Evaluate(ctx, out);
    ASSERT_EQ(out.BoneCount, 3u);
    for (uint32_t b = 0; b < 3; ++b)
        EXPECT_LT(DegBetween(out.Rotations[b], tilt5), kCrossRigToleranceDeg) << "bone " << b;
    EXPECT_EQ(ctx.TargetSkeleton, &tgtSkel);

    ctx.ScratchStack = nullptr;
    for (uint32_t b = 0; b < 3; ++b)
        out.Positions[b] = Vector3(7.0f, 7.0f, 7.0f);
    node.Evaluate(ctx, out);
    ASSERT_EQ(out.BoneCount, 3u);
    EXPECT_FLOAT_EQ(out.Positions[0].x, 0.0f);
    EXPECT_FLOAT_EQ(out.Positions[1].x, 1.0f);
    EXPECT_FLOAT_EQ(out.Positions[1].y, 0.0f);
}

// Determinism: two evaluations on identical inputs produce bit-exact poses.
TEST(RetargetNodeTests, Deterministic_BitExactAcrossRuns)
{
    std::vector<Quaternion> rest = {
        Quaternion::Identity(),
        Quaternion::Identity(),
        Quaternion::Identity()
    };
    SkeletonData skel = MakeChain(rest);
    HumanoidChain spineChain;
    spineChain.Kind = ChainKind::Spine;
    spineChain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};

    std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};
    std::vector<Quaternion> retargetQ(3, Quaternion::Identity());
    HumanoidRig rig(GUID(), std::filesystem::path("test://rig.humanoidrig.json"));
    PopulateRig(rig, canon, retargetQ, {spineChain});
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p; p.Kind = ChainKind::Spine; p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);

    StaticPoseNode source;
    source.Pose.Resize(3);
    source.Pose.Rotations[0] = AxisAngleDeg({0,1,0}, 17.0f);
    source.Pose.Rotations[1] = AxisAngleDeg({1,0,0}, 23.0f);
    source.Pose.Rotations[2] = AxisAngleDeg({0,0,1}, 41.0f);

    RetargetNode node;
    node.Configure(&source, &rig, &rig, &map);
    ASSERT_TRUE(node.Build(skel, skel));

    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);

    AnimationPose first, second;
    node.Evaluate(ctx, first);
    node.Evaluate(ctx, second);

    ASSERT_EQ(first.BoneCount, second.BoneCount);
    for (uint32_t b = 0; b < first.BoneCount; ++b)
    {
        const glm::quat& a = first.Rotations[b].GetGLM();
        const glm::quat& c = second.Rotations[b].GetGLM();
        EXPECT_EQ(a.w, c.w);
        EXPECT_EQ(a.x, c.x);
        EXPECT_EQ(a.y, c.y);
        EXPECT_EQ(a.z, c.z);
    }
}

// Allocation gate: zero allocs per Evaluate after warm-up.
TEST(RetargetNodeTests, ZeroAllocationsAfterWarmup)
{
    std::vector<Quaternion> rest = {
        Quaternion::Identity(),
        Quaternion::Identity(),
        Quaternion::Identity()
    };
    SkeletonData skel = MakeChain(rest);
    HumanoidChain spineChain;
    spineChain.Kind = ChainKind::Spine;
    spineChain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};

    std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};
    std::vector<Quaternion> retargetQ(3, Quaternion::Identity());
    HumanoidRig rig(GUID(), std::filesystem::path("test://rig.humanoidrig.json"));
    PopulateRig(rig, canon, retargetQ, {spineChain});
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p; p.Kind = ChainKind::Spine; p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);

    StaticPoseNode source;
    source.Pose.Resize(3);
    source.Pose.Rotations[0] = AxisAngleDeg({0,1,0}, 5.0f);
    source.Pose.Rotations[1] = AxisAngleDeg({0,1,0}, 10.0f);
    source.Pose.Rotations[2] = AxisAngleDeg({0,1,0}, 15.0f);

    RetargetNode node;
    node.Configure(&source, &rig, &rig, &map);
    ASSERT_TRUE(node.Build(skel, skel));

    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);

    AnimationPose out;
    out.Resize(3); // warm-up
    node.Evaluate(ctx, out); // warm-up

    GameEngine::Memory::AllocationCountScope allocations(GameEngine::Memory::CountWindow::ThisThread);
    node.Evaluate(ctx, out);
    EXPECT_EQ(allocations.Count(), 0u);
}

// Cross-rig chain count mismatch: 3-bone source spine, 5-bone target spine.
// World-space retarget transports each canonically-mapped bone independently;
// target bones 3+ that have no canonical match on the source side stay at
// their bind local rotation. This supersedes the legacy Mode B (arc-length
// resample) and Mode D (world-arc slerp) semantics, which produced
// artificially-smoothed rotations along the target chain regardless of
// which bones actually animated on the source side.
TEST(RetargetNodeTests, CrossRig_3SrcTo5TgtSpine_WorldSpaceCanonicalMap)
{
    std::vector<Quaternion> srcRest(3, Quaternion::Identity());
    SkeletonData srcSkel = MakeChain(srcRest);
    std::vector<Quaternion> tgtRest(5, Quaternion::Identity());
    SkeletonData tgtSkel = MakeChain(tgtRest);

    HumanoidChain srcSpine;
    srcSpine.Kind = ChainKind::Spine;
    srcSpine.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    HumanoidChain tgtSpine;
    tgtSpine.Kind = ChainKind::Spine;
    tgtSpine.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest,
                              HumanBone::UpperChest, HumanBone::Neck};

    std::vector<HumanBone> srcCanon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    std::vector<HumanBone> tgtCanon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest,
                                       HumanBone::UpperChest, HumanBone::Neck};
    HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcRig.humanoidrig.json"));
    PopulateRig(srcRig, srcCanon, std::vector<Quaternion>(3, Quaternion::Identity()), {srcSpine});
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtRig.humanoidrig.json"));
    PopulateRig(tgtRig, tgtCanon, std::vector<Quaternion>(5, Quaternion::Identity()), {tgtSpine});

    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p;
    p.Kind = ChainKind::Spine;
    p.FK.RotationMode = FKRotationMode::OneToOne;
    p.FK.RotationAlpha = 1.0f;
    map.ChainMapMutable().push_back(p);

    StaticPoseNode source;
    source.Pose.Resize(3);
    source.Pose.Rotations[0] = AxisAngleDeg({0,1,0},  0.0f);
    source.Pose.Rotations[1] = AxisAngleDeg({0,1,0}, 30.0f);
    source.Pose.Rotations[2] = AxisAngleDeg({0,1,0}, 60.0f);

    RetargetNode node;
    node.Configure(&source, &srcRig, &tgtRig, &map);
    ASSERT_TRUE(node.Build(srcSkel, tgtSkel));

    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    node.Evaluate(ctx, out);

    // World-space retarget on identity-bind rigs reproduces source local
    // rotations one-to-one for matched canonicals: target_world == source_world,
    // and parent walks match because both rigs have identity bind world.
    EXPECT_LT(DegBetween(out.Rotations[0], source.Pose.Rotations[0]), 0.1f) << "Hips";
    EXPECT_LT(DegBetween(out.Rotations[1], source.Pose.Rotations[1]), 0.1f) << "Spine";
    EXPECT_LT(DegBetween(out.Rotations[2], source.Pose.Rotations[2]), 0.1f) << "Chest";
    // Unmapped canonicals stay at bind (identity) — the source side has no
    // bone to drive them.
    EXPECT_LT(DegBetween(out.Rotations[3], Quaternion::Identity()), 0.1f) << "UpperChest unmapped";
    EXPECT_LT(DegBetween(out.Rotations[4], Quaternion::Identity()), 0.1f) << "Neck unmapped";
}

// Antipode test: feed a "spinning" clip with quaternions that cross
// hemispheres on consecutive frames; consecutive output deltas stay <= 1.0
// dot magnitude (no antipode pop).
TEST(RetargetNodeTests, Antipode_NoPopOnHemisphereCross)
{
    std::vector<Quaternion> rest = {
        Quaternion::Identity(),
        Quaternion::Identity(),
        Quaternion::Identity()
    };
    SkeletonData skel = MakeChain(rest);
    HumanoidChain spineChain;
    spineChain.Kind = ChainKind::Spine;
    spineChain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    HumanoidRig rig(GUID(), std::filesystem::path("test://rig.humanoidrig.json"));
    PopulateRig(rig, canon, std::vector<Quaternion>(3, Quaternion::Identity()),
                              {spineChain});
    // Mode B forces a slerp at every Evaluate; antipode flips would surface
    // on hemisphere-crossing source rotations.
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p;
    p.Kind = ChainKind::Spine;
    p.FK.RotationMode = FKRotationMode::Transport;
    p.FK.RotationAlpha = 1.0f;
    map.ChainMapMutable().push_back(p);

    StaticPoseNode source;
    source.Pose.Resize(3);

    RetargetNode node;
    node.Configure(&source, &rig, &rig, &map);
    ASSERT_TRUE(node.Build(skel, skel));

    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;

    Quaternion prev = Quaternion::Identity();
    bool first = true;
    // Walk a 360° spin in 32 steps: angles 0, 22.5, 45, ..., 337.5. The
    // quaternion crosses hemispheres at 180°.
    for (int frame = 0; frame < 32; ++frame)
    {
        const float angle = static_cast<float>(frame) * 11.25f;
        for (uint32_t b = 0; b < 3; ++b)
            source.Pose.Rotations[b] = AxisAngleDeg({0,1,0}, angle);
        node.Evaluate(ctx, out);
        if (!first)
        {
            // Per-frame world-rotation delta should be small (~11.25°).
            for (uint32_t b = 0; b < 3; ++b)
            {
                const float deg = AngleBetweenDegrees(out.Rotations[b], prev);
                EXPECT_LT(deg, 25.0f) << "antipode pop at frame " << frame << " bone " << b;
            }
        }
        prev = out.Rotations[0];
        first = false;
    }
}

// Cross-profile placeholder test: Phase 3 treats axis frames as identity.
// When source and target reference the SAME profile (the dominant case),
// the "cross-profile" math reduces to same-rig. Documented limitation: a
// Phase 4+ ticket will wire CanonicalAxisFrame into SkeletonProfile.
TEST(RetargetNodeTests, CrossProfile_SameProfileFallback_Identity)
{
    std::vector<Quaternion> rest(3, Quaternion::Identity());
    SkeletonData skel = MakeChain(rest);
    HumanoidChain chain;
    chain.Kind = ChainKind::Spine;
    chain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    HumanoidRig rig(GUID(), std::filesystem::path("test://rig.humanoidrig.json"));
    PopulateRig(rig, canon, std::vector<Quaternion>(3, Quaternion::Identity()),
                              {chain});

    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p; p.Kind = ChainKind::Spine; p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);

    StaticPoseNode source;
    source.Pose.Resize(3);
    source.Pose.Rotations[0] = AxisAngleDeg({0,1,0}, 13.0f);
    source.Pose.Rotations[1] = AxisAngleDeg({1,0,0}, 7.0f);
    source.Pose.Rotations[2] = AxisAngleDeg({0,0,1}, -19.0f);

    RetargetNode node;
    node.Configure(&source, &rig, &rig, &map);
    ASSERT_TRUE(node.Build(skel, skel));

    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    node.Evaluate(ctx, out);

    for (uint32_t b = 0; b < 3; ++b)
        EXPECT_LT(DegBetween(out.Rotations[b], source.Pose.Rotations[b]),
                  kSameRigToleranceDeg);
}

// Stage 3 translation: hip translation scales by hip-height ratio; non-
// translation bones lock to target retarget pose's position.
TEST(RetargetNodeTests, Stage3_TranslationScales_HipHeightRatio)
{
    std::vector<Quaternion> rest(3, Quaternion::Identity());
    SkeletonData srcSkel = MakeChain(rest);
    SkeletonData tgtSkel = MakeChain(rest);
    HumanoidChain chain;
    chain.Kind = ChainKind::Spine;
    chain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};

    // Source hip height = 1.0; target hip height = 1.5.
    HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcRig.humanoidrig.json"));
    PopulateRig(srcRig, canon, std::vector<Quaternion>(3, Quaternion::Identity()),
                                  {chain}, HumanBone::Hips, 1.0f);
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtRig.humanoidrig.json"));
    PopulateRig(tgtRig, canon, std::vector<Quaternion>(3, Quaternion::Identity()),
                                  {chain}, HumanBone::Hips, 1.5f);
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p; p.Kind = ChainKind::Spine; p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);

    StaticPoseNode source;
    source.Pose.Resize(3);
    source.Pose.Positions[0] = Vector3(0.2f, 1.1f, 0.3f); // hip world translation
    source.Pose.Positions[1] = Vector3(0.0f, 0.5f, 0.0f); // spine offset (not translated)
    source.Pose.Positions[2] = Vector3(0.0f, 0.5f, 0.0f);

    RetargetNode node;
    node.Configure(&source, &srcRig, &tgtRig, &map);
    ASSERT_TRUE(node.Build(srcSkel, tgtSkel));

    PoseStack stack; stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    node.Evaluate(ctx, out);

    ASSERT_EQ(out.BoneCount, 3u);
    // Hip: scaled by 1.5.
    EXPECT_NEAR(out.Positions[0].x, 0.2f * 1.5f, 1e-5f);
    EXPECT_NEAR(out.Positions[0].y, 1.1f * 1.5f, 1e-5f);
    EXPECT_NEAR(out.Positions[0].z, 0.3f * 1.5f, 1e-5f);
    // Spine: forced to target rest translation (1,0,0) per MakeChain layout.
    EXPECT_NEAR(out.Positions[1].x, 1.0f, 1e-5f);
    EXPECT_NEAR(out.Positions[1].y, 0.0f, 1e-5f);
    EXPECT_NEAR(out.Positions[1].z, 0.0f, 1e-5f);
}

// The travel of the target's root bone is the travel of the source bone that gives it its translation, scaled as that
// translation. A target bone that keeps its rest translation has no travel.
TEST(RetargetNodeTests, RootTravel_FollowsTheSourceBoneOfTheTargetsRoot)
{
    // The clip's rig has a root above the hips; the character's hips are its first bone.
    const SkeletonData srcSkel = MakeChain(std::vector<Quaternion>(4, Quaternion::Identity()));
    const SkeletonData tgtSkel = MakeChain(std::vector<Quaternion>(3, Quaternion::Identity()));
    HumanoidChain chain;
    chain.Kind = ChainKind::Spine;
    chain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcRig.humanoidrig.json"));
    PopulateRig(srcRig, {HumanBone::None, HumanBone::Hips, HumanBone::Spine, HumanBone::Chest},
                std::vector<Quaternion>(4, Quaternion::Identity()), {chain}, HumanBone::Hips, 1.0f);
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtRig.humanoidrig.json"));
    PopulateRig(tgtRig, {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest},
                std::vector<Quaternion>(3, Quaternion::Identity()), {chain}, HumanBone::Hips, 1.5f);
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p; p.Kind = ChainKind::Spine; p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);

    // Its pose travels by 2 m when the graph asks for the travel of the hips.
    struct TravellingHips : AnimGraphNode
    {
        void Evaluate(EvaluationContext& ctx, AnimationPose& outPose) override
        {
            outPose.Resize(4);
            outPose.RootTravel = Vector3(ctx.RootBone == 1u ? 2.0f : 0.0f, 0.0f, 0.0f);
        }
    } source;
    RetargetNode node;
    node.Configure(&source, &srcRig, &tgtRig, &map);
    ASSERT_TRUE(node.Build(srcSkel, tgtSkel));

    PoseStack stack; stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    ctx.RootBone = 0u;
    node.Evaluate(ctx, out);
    EXPECT_NEAR(out.RootTravel.x, 2.0f * 1.5f, 1e-5f);
    EXPECT_EQ(ctx.RootBone, 0u);

    ctx.RootBone = 1u;
    node.Evaluate(ctx, out);
    EXPECT_EQ(out.RootTravel.x, 0.0f);
}

// Each rig is root -> hips -> spine -> chest. The rig's hip height is in model space, so it
// includes the root's rest scale. The hips' model-space place scales by the ratio of the model
// hip heights, so the root's scale applies once and a turned target root keeps the direction.
TEST(RetargetNodeTests, Stage3_ScaledRoots_HipTranslationScalesOnce)
{
    struct RootCase
    {
        float SourceRootScale;
        Vector3 TargetRootScale;
        Quaternion TargetRootRotation;
        float TargetRootUpScale; // The target root's scale on the axis that model up maps to.
    };
    const RootCase cases[] = {
        {1.0f, {2.0f, 2.0f, 2.0f}, Quaternion::Identity(), 2.0f},
        {1.0f, {100.0f, 100.0f, 100.0f}, AxisAngleDeg({1, 0, 0}, -90.0f), 100.0f},
        {100.0f, {1.0f, 1.0f, 1.0f}, Quaternion::Identity(), 1.0f},
        {100.0f, {100.0f, 100.0f, 100.0f}, AxisAngleDeg({1, 0, 0}, -90.0f), 100.0f},
        {1.0f, {1.0f, 1.0f, 100.0f}, AxisAngleDeg({1, 0, 0}, -90.0f), 100.0f},
    };
    constexpr float kSourceHipLocalHeight = 1.0f;
    constexpr float kTargetHipLocalHeight = 1.5f;

    HumanoidChain chain;
    chain.Kind = ChainKind::Spine;
    chain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    const std::vector<HumanBone> canon = {HumanBone::None, HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    const std::vector<Quaternion> retargetQ(4, Quaternion::Identity());
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p; p.Kind = ChainKind::Spine; p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);

    for (const RootCase& rootCase : cases)
    {
        SCOPED_TRACE(testing::Message() << "source root scale " << rootCase.SourceRootScale
                                        << ", target root scale (" << rootCase.TargetRootScale.x << ", "
                                        << rootCase.TargetRootScale.y << ", " << rootCase.TargetRootScale.z << ")");
        SkeletonData srcSkel = MakeChain(std::vector<Quaternion>(4, Quaternion::Identity()));
        SkeletonData tgtSkel = MakeChain({rootCase.TargetRootRotation, Quaternion::Identity(),
                                          Quaternion::Identity(), Quaternion::Identity()});
        for (uint32_t axis = 0; axis < 3; ++axis)
            srcSkel.RestScale[axis] = rootCase.SourceRootScale;
        tgtSkel.RestScale[0] = rootCase.TargetRootScale.x;
        tgtSkel.RestScale[1] = rootCase.TargetRootScale.y;
        tgtSkel.RestScale[2] = rootCase.TargetRootScale.z;

        HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcRig.humanoidrig.json"));
        PopulateRig(srcRig, canon, retargetQ, {chain}, HumanBone::Hips,
                    kSourceHipLocalHeight * rootCase.SourceRootScale);
        HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtRig.humanoidrig.json"));
        PopulateRig(tgtRig, canon, retargetQ, {chain}, HumanBone::Hips,
                    kTargetHipLocalHeight * rootCase.TargetRootUpScale);

        StaticPoseNode source;
        source.Pose.Resize(4);
        source.Pose.Positions[1] = Vector3(0.2f, 1.1f, 0.3f);

        RetargetNode node;
        node.Configure(&source, &srcRig, &tgtRig, &map);
        ASSERT_TRUE(node.Build(srcSkel, tgtSkel));

        PoseStack stack; stack.Reserve(8);
        EvaluationContext ctx = MakeCtx(stack);
        AnimationPose out;
        node.Evaluate(ctx, out);

        ASSERT_EQ(out.BoneCount, 4u);
        // In model space the hips move as the source hips times the model hip height ratio.
        const Vector3 scaledLocal(out.Positions[1].x * rootCase.TargetRootScale.x,
                                  out.Positions[1].y * rootCase.TargetRootScale.y,
                                  out.Positions[1].z * rootCase.TargetRootScale.z);
        const Vector3 placed = rootCase.TargetRootRotation.Rotate(scaledLocal);
        const float modelRatio = kTargetHipLocalHeight * rootCase.TargetRootUpScale;
        EXPECT_NEAR(placed.x / modelRatio, 0.2f / kSourceHipLocalHeight, 1e-5f);
        EXPECT_NEAR(placed.y / modelRatio, 1.1f / kSourceHipLocalHeight, 1e-5f);
        EXPECT_NEAR(placed.z / modelRatio, 0.3f / kSourceHipLocalHeight, 1e-5f);
    }
}

// Each rig is root -> hips -> spine -> chest; the hips' translation is local to the root.
// A root that rests turned (a quarter turn on X) or scaled (0.01, a centimeter file) on
// either rig does not change where the target hips stand in model space.
TEST(RetargetNodeTests, Stage3_TurnedRoots_HipsKeepTheirModelHeight)
{
    struct Root
    {
        Quaternion Turn;
        float Scale;
    };
    const Root upright{Quaternion::Identity(), 1.0f};
    const Root turned{AxisAngleDeg({1, 0, 0}, -90.0f), 1.0f};
    const Root centimeter{Quaternion::Identity(), 0.01f};
    const Root turnedCentimeter{AxisAngleDeg({1, 0, 0}, 90.0f), 0.01f};
    const std::pair<Root, Root> sourceAndTarget[] = {
        {upright, turned}, {turned, upright}, {centimeter, turned}, {turnedCentimeter, upright}, {turned, turnedCentimeter},
    };
    // Source hips in source model space at three clip times: sway, bob and forward travel.
    const Vector3 samples[] = {{0.02f, 0.92f, 0.0f}, {0.05f, 0.95f, 0.3f}, {-0.03f, 0.89f, 0.6f}};
    constexpr float kHipHeight = 0.92f;

    HumanoidChain chain;
    chain.Kind = ChainKind::Spine;
    chain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    const std::vector<HumanBone> canon = {HumanBone::None, HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    const std::vector<Quaternion> retargetQ(4, Quaternion::Identity());
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p; p.Kind = ChainKind::Spine; p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);
    HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcRig.humanoidrig.json"));
    PopulateRig(srcRig, canon, retargetQ, {chain}, HumanBone::Hips, kHipHeight);
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtRig.humanoidrig.json"));
    PopulateRig(tgtRig, canon, retargetQ, {chain}, HumanBone::Hips, kHipHeight);

    // The hips rest with the inverse turn, so both rigs stand alike in model space.
    const auto makeRig = [](const Root& root) {
        SkeletonData skel = MakeChain({root.Turn, Inverse(root.Turn), Quaternion::Identity(), Quaternion::Identity()});
        for (uint32_t axis = 0; axis < 3; ++axis)
            skel.RestScale[axis] = root.Scale;
        return skel;
    };

    for (size_t pairIndex = 0; pairIndex < std::size(sourceAndTarget); ++pairIndex)
    {
        const Root& sourceRoot = sourceAndTarget[pairIndex].first;
        const Root& targetRoot = sourceAndTarget[pairIndex].second;
        const SkeletonData srcSkel = makeRig(sourceRoot);
        const SkeletonData tgtSkel = makeRig(targetRoot);
        StaticPoseNode source;
        source.Pose.Resize(4);
        // The clip holds the root and the hips at their rest.
        source.Pose.Rotations[0] = sourceRoot.Turn;
        source.Pose.Rotations[1] = Inverse(sourceRoot.Turn);
        RetargetNode node;
        node.Configure(&source, &srcRig, &tgtRig, &map);
        ASSERT_TRUE(node.Build(srcSkel, tgtSkel));

        for (const Vector3& sample : samples)
        {
            SCOPED_TRACE(testing::Message() << "pair " << pairIndex << ", sample height " << sample.y);
            source.Pose.Positions[1] = Inverse(sourceRoot.Turn).Rotate(sample * (1.0f / sourceRoot.Scale));
            // The source measures the travel of the hips in its model space, which is the target's: the target's
            // turned or scaled root adds nothing to it.
            source.Pose.RootTravel = sample;
            PoseStack stack; stack.Reserve(8);
            EvaluationContext ctx = MakeCtx(stack);
            ctx.RootBone = 1u;
            AnimationPose out;
            node.Evaluate(ctx, out);

            ASSERT_EQ(out.BoneCount, 4u);
            const Vector3 placed = targetRoot.Turn.Rotate(out.Positions[1] * targetRoot.Scale);
            EXPECT_NEAR(placed.x, sample.x, 1e-5f);
            EXPECT_NEAR(placed.y, sample.y, 1e-5f);
            EXPECT_NEAR(placed.z, sample.z, 1e-5f);
            EXPECT_NEAR(out.RootTravel.x, sample.x, 1e-5f);
            EXPECT_NEAR(out.RootTravel.y, sample.y, 1e-5f);
            EXPECT_NEAR(out.RootTravel.z, sample.z, 1e-5f);

            // The graphics-card path writes the hips from the export.
            RetargetNode::GPUExport exported;
            node.ExportForGPU(exported);
            const Vector3 gpuHips = ExportedHips(exported, source.Pose, source.Pose.Positions[1]);
            EXPECT_FLOAT_EQ(gpuHips.x, out.Positions[1].x);
            EXPECT_FLOAT_EQ(gpuHips.y, out.Positions[1].y);
            EXPECT_FLOAT_EQ(gpuHips.z, out.Positions[1].z);
        }
    }
}

// Two upright rigs: the hips take the source translation times the hip height ratio, to the bit.
TEST(RetargetNodeTests, Stage3_UprightRoots_HipTranslationKeepsItsBits)
{
    const SkeletonData srcSkel = MakeChain(std::vector<Quaternion>(4, Quaternion::Identity()));
    const SkeletonData tgtSkel = MakeChain(std::vector<Quaternion>(4, Quaternion::Identity()));
    HumanoidChain chain;
    chain.Kind = ChainKind::Spine;
    chain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    const std::vector<HumanBone> canon = {HumanBone::None, HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    const std::vector<Quaternion> retargetQ(4, Quaternion::Identity());
    constexpr float kSourceHipHeight = 0.92f;
    constexpr float kTargetHipHeight = 1.15f;
    HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcRig.humanoidrig.json"));
    PopulateRig(srcRig, canon, retargetQ, {chain}, HumanBone::Hips, kSourceHipHeight);
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtRig.humanoidrig.json"));
    PopulateRig(tgtRig, canon, retargetQ, {chain}, HumanBone::Hips, kTargetHipHeight);
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p; p.Kind = ChainKind::Spine; p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);

    StaticPoseNode source;
    source.Pose.Resize(4);
    const Vector3 hips(0.05f, 0.95f, -0.3f);
    source.Pose.Positions[1] = hips;
    RetargetNode node;
    node.Configure(&source, &srcRig, &tgtRig, &map);
    ASSERT_TRUE(node.Build(srcSkel, tgtSkel));

    PoseStack stack; stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    node.Evaluate(ctx, out);

    ASSERT_EQ(out.BoneCount, 4u);
    const Vector3 expected = hips * (kTargetHipHeight / kSourceHipHeight);
    EXPECT_EQ(out.Positions[1].x, expected.x);
    EXPECT_EQ(out.Positions[1].y, expected.y);
    EXPECT_EQ(out.Positions[1].z, expected.z);
}

namespace
{

// Retarget one clip pose between two rigs that map `canon` (a spine chain of Hips, Spine
// and Chest) with equal hip heights; the target rig lists `translationBones`. Writes the
// graphics-card export to `exported` when it is not null.
AnimationPose RetargetPose(const SkeletonData& srcSkel, const SkeletonData& tgtSkel, const std::vector<HumanBone>& canon,
                           const AnimationPose& clip, const std::vector<HumanBone>& translationBones,
                           RetargetNode::GPUExport* exported = nullptr)
{
    HumanoidChain chain;
    chain.Kind = ChainKind::Spine;
    chain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Chest};
    const std::vector<Quaternion> retargetQ(canon.size(), Quaternion::Identity());
    HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcRig.humanoidrig.json"));
    PopulateRig(srcRig, canon, retargetQ, {chain}, HumanBone::Hips, 1.0f);
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtRig.humanoidrig.json"));
    PopulateRig(tgtRig, canon, retargetQ, {chain}, HumanBone::Hips, 1.0f);
    tgtRig.TranslationBonesMutable() = translationBones;
    RetargetMap map(GUID(), std::filesystem::path("test://map.retargetmap.json"));
    ChainPairing p;
    p.Kind = ChainKind::Spine;
    p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);

    StaticPoseNode source;
    source.Pose = clip;
    RetargetNode node;
    node.Configure(&source, &srcRig, &tgtRig, &map);
    EXPECT_TRUE(node.Build(srcSkel, tgtSkel));
    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    node.Evaluate(ctx, out);
    if (exported)
        node.ExportForGPU(*exported);
    return out;
}

void ExpectNearVector(const Vector3& actual, const Vector3& expected)
{
    EXPECT_NEAR(actual.x, expected.x, 1e-5f);
    EXPECT_NEAR(actual.y, expected.y, 1e-5f);
    EXPECT_NEAR(actual.z, expected.z, 1e-5f);
}

} // namespace

// Each bone in TranslationBones goes through its own parents. The source hips rest upright
// under a root turned a quarter on X, so the spine's offset is model-aligned on both rigs.
TEST(RetargetNodeTests, Stage3_TranslationBones_EachBoneTakesItsOwnParents)
{
    const Quaternion turn = AxisAngleDeg({1, 0, 0}, -90.0f);
    const SkeletonData srcSkel = MakeChain({turn, Inverse(turn), Quaternion::Identity(), Quaternion::Identity()});
    const SkeletonData tgtSkel = MakeChain(std::vector<Quaternion>(4, Quaternion::Identity()));
    AnimationPose clip;
    clip.Resize(4);
    clip.Rotations[0] = turn;
    clip.Rotations[1] = Inverse(turn);
    const Vector3 hipsModel(0.02f, 0.92f, 0.1f);
    const Vector3 spine(0.01f, 0.1f, 0.03f);
    clip.Positions[1] = Inverse(turn).Rotate(hipsModel);
    clip.Positions[2] = spine;

    const AnimationPose out =
        RetargetPose(srcSkel, tgtSkel, {HumanBone::None, HumanBone::Hips, HumanBone::Spine, HumanBone::Chest}, clip,
                     {HumanBone::Hips, HumanBone::Spine});

    ASSERT_EQ(out.BoneCount, 4u);
    ExpectNearVector(out.Positions[1], hipsModel);
    ExpectNearVector(out.Positions[2], spine);
}

// A target rig that does not list the hips in TranslationBones keeps them at their rest place
// on both paths: the processor writes the rest, and the export names no target hips to move.
TEST(RetargetNodeTests, Stage3_HipsNotListed_KeepTheirRestPlaceOnBothPaths)
{
    const SkeletonData srcSkel = MakeChain(std::vector<Quaternion>(4, Quaternion::Identity()));
    const SkeletonData tgtSkel = MakeChain(std::vector<Quaternion>(4, Quaternion::Identity()));
    AnimationPose clip;
    clip.Resize(4);
    clip.Positions[1] = Vector3(0.3f, 1.4f, 0.2f);

    RetargetNode::GPUExport exported;
    const AnimationPose out = RetargetPose(
        srcSkel, tgtSkel, {HumanBone::None, HumanBone::Hips, HumanBone::Spine, HumanBone::Chest}, clip, {}, &exported);

    ASSERT_EQ(out.BoneCount, 4u);
    ExpectNearVector(out.Positions[1], Vector3(tgtSkel.RestTranslation[3], tgtSkel.RestTranslation[4], tgtSkel.RestTranslation[5]));
    EXPECT_EQ(exported.TargetHipBoneIndex, ~0u);
}

// The source hips sit under two ancestors with different turns; the top one has a non-uniform
// scale, and the clip turns the lower one away from its rest. The target hips take the model
// place that the source's own transform chain gives.
TEST(RetargetNodeTests, Stage3_TwoTurnedSourceAncestors_HipsTakeTheirModelPlace)
{
    const std::vector<Quaternion> rest = {AxisAngleDeg({1, 0, 0}, -90.0f), AxisAngleDeg({0, 1, 0}, 90.0f),
                                          Quaternion::Identity(), Quaternion::Identity(), Quaternion::Identity()};
    SkeletonData srcSkel = MakeChain(rest);
    srcSkel.RestScale[0] = 1.0f;
    srcSkel.RestScale[1] = 2.0f;
    srcSkel.RestScale[2] = 0.5f;
    // The target hips sit under two ancestors that rest with different turns.
    const std::vector<Quaternion> targetRest = {AxisAngleDeg({0, 0, 1}, 60.0f), AxisAngleDeg({1, 0, 0}, 45.0f),
                                                Quaternion::Identity(), Quaternion::Identity(), Quaternion::Identity()};
    const SkeletonData tgtSkel = MakeChain(targetRest);
    AnimationPose targetRestPose;
    targetRestPose.Resize(5);
    targetRestPose.Rotations = targetRest;
    AnimationPose clip;
    clip.Resize(5);
    for (uint32_t b = 0; b < 5; ++b)
        clip.Rotations[b] = rest[b];
    clip.Rotations[1] = AxisAngleDeg({0, 0, 1}, 30.0f) * rest[1];
    const Vector3 hips(0.1f, 0.4f, 0.7f);
    clip.Positions[2] = hips;

    const AnimationPose out = RetargetPose(
        srcSkel, tgtSkel, {HumanBone::None, HumanBone::None, HumanBone::Hips, HumanBone::Spine, HumanBone::Chest}, clip,
        {HumanBone::Hips});

    ASSERT_EQ(out.BoneCount, 5u);
    const glm::vec3 model = ParentModelLinear(srcSkel, clip, 2) * glm::vec3(hips);
    ExpectNearVector(out.Positions[2], Vector3(glm::inverse(ParentModelLinear(tgtSkel, targetRestPose, 2)) * model));
}

// The clip, not the rest, turns the source root: a root that rests turned and that the clip
// keys upright, and a root that rests upright and that the clip turns. The hips keep their model place.
TEST(RetargetNodeTests, Stage3_ClipTurnsTheSourceRoot_HipsKeepTheirModelPlace)
{
    struct RootCase
    {
        Quaternion Rest;
        Quaternion Clip;
    };
    const Quaternion quarter = AxisAngleDeg({1, 0, 0}, -90.0f);
    const RootCase cases[] = {{quarter, Quaternion::Identity()}, {Quaternion::Identity(), quarter}};
    const Vector3 hipsModel(0.02f, 0.92f, 0.1f);
    const SkeletonData tgtSkel = MakeChain(std::vector<Quaternion>(4, Quaternion::Identity()));

    for (size_t caseIndex = 0; caseIndex < std::size(cases); ++caseIndex)
    {
        SCOPED_TRACE(testing::Message() << "case " << caseIndex);
        const RootCase& rootCase = cases[caseIndex];
        const SkeletonData srcSkel =
            MakeChain({rootCase.Rest, Inverse(rootCase.Rest), Quaternion::Identity(), Quaternion::Identity()});
        AnimationPose clip;
        clip.Resize(4);
        clip.Rotations[0] = rootCase.Clip;
        clip.Rotations[1] = Inverse(rootCase.Clip);
        clip.Positions[1] = Inverse(rootCase.Clip).Rotate(hipsModel);

        const AnimationPose out = RetargetPose(
            srcSkel, tgtSkel, {HumanBone::None, HumanBone::Hips, HumanBone::Spine, HumanBone::Chest}, clip, {HumanBone::Hips});

        ASSERT_EQ(out.BoneCount, 4u);
        ExpectNearVector(out.Positions[1], hipsModel);
    }
}

namespace
{

// Known-answer fixture: one skeleton (spine, both arms, a middle finger and a
// thumb on each hand) whose bone frames are turned away from the bones, so a
// wrong roll shows. Its T-pose rest has the arms along X and the palms down.
enum HandBone : uint32
{
    kHHips, kHSpine, kHChest,
    kHLShoulder, kHLUpperArm, kHLLowerArm, kHLHand, kHLMiddle, kHLThumb,
    kHRShoulder, kHRUpperArm, kHRLowerArm, kHRHand, kHRMiddle, kHRThumb,
    kHBoneCount
};
constexpr int32 kHParent[kHBoneCount] = {-1, 0, 1, 2, 3, 4, 5, 6, 6, 2, 9, 10, 11, 12, 12};
constexpr HumanBone kHCanonical[kHBoneCount] = {
    HumanBone::Hips, HumanBone::Spine, HumanBone::Chest,
    HumanBone::LeftShoulder, HumanBone::LeftUpperArm, HumanBone::LeftLowerArm, HumanBone::LeftHand,
    HumanBone::LeftMiddleProximal, HumanBone::LeftThumbProximal,
    HumanBone::RightShoulder, HumanBone::RightUpperArm, HumanBone::RightLowerArm, HumanBone::RightHand,
    HumanBone::RightMiddleProximal, HumanBone::RightThumbProximal};
// The thumb's base is forward (+Z) of the hand and below it, so no axis holds it.
const glm::vec3 kHTPosePosition[kHBoneCount] = {
    {0.0f, 1.0f, 0.0f}, {0.0f, 1.1f, 0.0f}, {0.0f, 1.3f, 0.0f},
    {-0.05f, 1.45f, 0.0f}, {-0.18f, 1.45f, 0.0f}, {-0.48f, 1.45f, 0.0f}, {-0.73f, 1.45f, 0.0f},
    {-0.83f, 1.45f, 0.0f}, {-0.76f, 1.43f, 0.04f},
    {0.05f, 1.45f, 0.0f}, {0.18f, 1.45f, 0.0f}, {0.48f, 1.45f, 0.0f}, {0.73f, 1.45f, 0.0f},
    {0.83f, 1.45f, 0.0f}, {0.76f, 1.43f, 0.04f}};
// The finger rows with their sides swapped, as a name matcher can map them.
constexpr HumanBone kHOtherSide[kHBoneCount] = {
    HumanBone::None, HumanBone::None, HumanBone::None, HumanBone::None, HumanBone::None, HumanBone::None, HumanBone::None,
    HumanBone::RightMiddleProximal, HumanBone::RightThumbProximal,
    HumanBone::None, HumanBone::None, HumanBone::None, HumanBone::None,
    HumanBone::LeftMiddleProximal, HumanBone::LeftThumbProximal};

// How a rig maps the finger bones.
enum class FingerRows
{
    Unmapped,
    OwnSide,
    OtherSide,
    Matched, // every row from the name matcher over the skeleton
    ThumbOnly, // own side, thumbs only: no finger base turns the hand
    LeftOnly, // own side, the left hand's digits only: no finger base turns the right hand
    FingerBaseOnly, // own side, finger bases only: no thumb rolls the hand
};

// Bone names as some file importers write them: the importer gives the
// second hand's digits a `_1` suffix.
const std::vector<std::string> kHClipNames = {
    "Hips", "Spine_01", "Spine_02", "Clavicle_L", "Shoulder_L", "Elbow_L", "Hand_L", "Finger_01", "Thumb_01",
    "Clavicle_R", "Shoulder_R", "Elbow_R", "Hand_R", "Finger_01_1", "Thumb_01_1"};
// Bone names of a character whose hands repeat digit names: both hands' digits have one name.
const std::vector<std::string> kHCharacterNames = {
    "Hips", "Spine_01", "Spine_02", "Clavicle_L", "Shoulder_L", "Elbow_L", "Hand_L", "Finger_01", "Thumb_01",
    "Clavicle_R", "Shoulder_R", "Elbow_R", "Hand_R", "Finger_01", "Thumb_01"};
const glm::vec3 kHProfileForward[kHBoneCount] = {
    {0, 0, 1}, {0, 1, 0}, {0, 1, 0}, {-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}, {-1, 0, 0}, {}, {},
    {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {1, 0, 0}, {}, {}};

// A turn of one bone's rest, as an axis in the T-pose world and an angle.
struct WristTurn
{
    uint32 Bone;
    glm::vec3 Axis;
    float Degrees;
};

glm::quat HandFixtureWorldRotation(uint32 b)
{
    const float i = static_cast<float>(b);
    return glm::angleAxis(glm::radians(25.0f + 17.0f * i),
                          glm::normalize(glm::vec3(1.0f + static_cast<float>(b % 3), 2.0f - static_cast<float>(b % 2), 0.5f + i)));
}

// The T-pose skeleton with each listed turn applied to its bone's local rest.
// Bone b is named names[b], or "H<b>" when names is empty.
SkeletonData MakeHandSkeleton(const std::vector<WristTurn>& turns, const std::vector<std::string>& names = {})
{
    SkeletonData s;
    for (uint32 b = 0; b < kHBoneCount; ++b)
    {
        const int32 p = kHParent[b];
        const glm::quat parentWorld = p < 0 ? glm::quat(1.0f, 0.0f, 0.0f, 0.0f) : HandFixtureWorldRotation(static_cast<uint32>(p));
        const glm::vec3 parentPos = p < 0 ? glm::vec3(0.0f) : kHTPosePosition[p];
        glm::quat local = glm::inverse(parentWorld) * HandFixtureWorldRotation(b);
        for (const WristTurn& turn : turns)
            if (turn.Bone == b)
                local = local * glm::angleAxis(glm::radians(turn.Degrees),
                                               glm::inverse(HandFixtureWorldRotation(b)) * glm::normalize(turn.Axis));
        const glm::vec3 t = glm::inverse(parentWorld) * (kHTPosePosition[b] - parentPos);
        s.BoneNames.push_back(names.empty() ? "H" + std::to_string(b) : names[b]);
        s.Parent.push_back(p);
        s.RestTranslation.insert(s.RestTranslation.end(), {t.x, t.y, t.z});
        s.RestRotation.insert(s.RestRotation.end(), {local.x, local.y, local.z, local.w});
        s.RestScale.insert(s.RestScale.end(), {1.0f, 1.0f, 1.0f});
        s.RestLocalMatrix.insert(s.RestLocalMatrix.end(),
                                 {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                  0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f});
    }
    s.BoneCount = kHBoneCount;
    s.BuildBoneNameLookup();
    return s;
}

// Bakes the rig through the importer's bake. The profile holds no finger bones,
// as the engine's standard profile does not.
void BakeHandRig(const SkeletonData& skel, HumanoidRig& rig, FingerRows fingerRows)
{
    SkeletonProfile profile(GUID(), std::filesystem::path("test://HumanoidStandard.profile.json"));
    std::vector<ProfileBone> bones;
    auto& bm = rig.BoneMapMutable();
    for (uint32 b = 0; b < kHBoneCount; ++b)
    {
        const bool finger = glm::length(kHProfileForward[b]) == 0.0f;
        if (!finger)
        {
            ProfileBone pb;
            pb.Bone = kHCanonical[b];
            pb.Parent = kHParent[b] < 0 ? HumanBone::None : kHCanonical[kHParent[b]];
            pb.LocalForward = Vector3(kHProfileForward[b].x, kHProfileForward[b].y, kHProfileForward[b].z);
            bones.push_back(pb);
        }
        if ((finger && fingerRows == FingerRows::Unmapped) || fingerRows == FingerRows::Matched) continue;
        if (fingerRows == FingerRows::ThumbOnly && (b == kHLMiddle || b == kHRMiddle)) continue;
        if (fingerRows == FingerRows::LeftOnly && (b == kHRMiddle || b == kHRThumb)) continue;
        if (fingerRows == FingerRows::FingerBaseOnly && (b == kHLThumb || b == kHRThumb)) continue;
        HumanoidBoneMapping m;
        m.Canonical = finger && fingerRows == FingerRows::OtherSide ? kHOtherSide[b] : kHCanonical[b];
        m.SourceBoneName = skel.BoneNames[b];
        m.CachedSourceIndex = b;
        bm.push_back(m);
    }
    profile.SetBonesForTest(std::move(bones));
    profile.SetNameForTest("HumanoidStandard");
    if (fingerRows == FingerRows::Matched)
        for (const auto& m : HumanoidNameMatcher().MatchSkeleton(skel.BoneNames, skel.Parent, profile).Mappings)
            bm.push_back({m.Canonical, m.SourceBoneName, m.CachedSourceIndex, Quaternion::Identity(), m.SourceBoneOccurrence});
    using HB = HumanBone;
    rig.ChainsMutable() = {
        {ChainKind::Spine, HB::Hips, HB::Chest, {HB::Hips, HB::Spine, HB::Chest}},
        {ChainKind::LeftArm, HB::LeftShoulder, HB::LeftHand, {HB::LeftShoulder, HB::LeftUpperArm, HB::LeftLowerArm, HB::LeftHand}},
        {ChainKind::RightArm, HB::RightShoulder, HB::RightHand, {HB::RightShoulder, HB::RightUpperArm, HB::RightLowerArm, HB::RightHand}}};
    rig.TranslationBonesMutable() = {HumanBone::Hips};
    rig.ProportionsMutable().HipHeight = 1.0f;
    BakeRetargetPoseFromAPose(skel, profile, rig);
}

std::vector<glm::quat> HandFixtureWorld(const std::vector<glm::quat>& local)
{
    std::vector<glm::quat> world(local.size());
    for (uint32 b = 0; b < kHBoneCount; ++b)
        world[b] = kHParent[b] < 0 ? local[b] : world[kHParent[b]] * local[b];
    return world;
}

// Plays a clip authored on src onto tgt through two rigs of one skeleton. Returns,
// per bone, the angle between its world rotation on tgt and on src.
std::vector<float> PlayHandClipErrorDeg(const SkeletonData& src, const HumanoidRig& srcRig, const SkeletonData& tgt, const HumanoidRig& tgtRig)
{
    RetargetMap map(GUID(), std::filesystem::path("test://h.retargetmap.json"));
    for (ChainKind kind : {ChainKind::Spine, ChainKind::LeftArm, ChainKind::RightArm})
    {
        ChainPairing p;
        p.Kind = kind;
        p.FK.RotationMode = FKRotationMode::OneToOne;
        p.FK.RotationAlpha = 1.0f;
        map.ChainMapMutable().push_back(p);
    }

    // The clip: every bone turned off its rest by a fixed, bone-specific rotation.
    StaticPoseNode source;
    source.Pose.Resize(kHBoneCount);
    std::vector<glm::quat> srcLocal(kHBoneCount);
    for (uint32 b = 0; b < kHBoneCount; ++b)
    {
        const float* r = &src.RestRotation[b * 4];
        const float i = static_cast<float>(b);
        srcLocal[b] = glm::quat(r[3], r[0], r[1], r[2])
                    * glm::angleAxis(glm::radians(10.0f + 3.0f * i), glm::normalize(glm::vec3(0.3f + i, 1.0f, -0.7f)));
        source.Pose.Rotations[b] = Quaternion(srcLocal[b]);
        source.Pose.Positions[b] = Vector3(src.RestTranslation[b * 3], src.RestTranslation[b * 3 + 1], src.RestTranslation[b * 3 + 2]);
    }

    RetargetNode node;
    node.Configure(&source, &srcRig, &tgtRig, &map);
    if (!node.Build(src, tgt)) return std::vector<float>(kHBoneCount, 180.0f);
    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    node.Evaluate(ctx, out);
    std::vector<glm::quat> tgtLocal(kHBoneCount);
    for (uint32 b = 0; b < kHBoneCount; ++b)
        tgtLocal[b] = out.Rotations[b].GetGLM();
    const auto srcWorld = HandFixtureWorld(srcLocal);
    const auto tgtWorld = HandFixtureWorld(tgtLocal);
    std::vector<float> error(kHBoneCount);
    for (uint32 b = 0; b < kHBoneCount; ++b)
        error[b] = DegBetween(Quaternion(srcWorld[b]), Quaternion(tgtWorld[b]));
    return error;
}

// PlayHandClipErrorDeg with each rig baked through BakeHandRig.
std::vector<float> HandWorldErrorDeg(const SkeletonData& src, FingerRows srcRows, const SkeletonData& tgt, FingerRows tgtRows)
{
    HumanoidRig srcRig(GUID(), std::filesystem::path("test://h-src.humanoidrig.json"));
    BakeHandRig(src, srcRig, srcRows);
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://h-tgt.humanoidrig.json"));
    BakeHandRig(tgt, tgtRig, tgtRows);
    return PlayHandClipErrorDeg(src, srcRig, tgt, tgtRig);
}

// Wrist bends of the posed rests: a flexion, and a flexion with a twist about the hand.
const std::vector<std::vector<WristTurn>> kWristBends = {
    {{kHLHand, {0.2f, 0.3f, 1.0f}, 40.0f}, {kHRHand, {-0.2f, 0.3f, 1.0f}, -40.0f}},
    {{kHLHand, {1.0f, 0.0f, 0.0f}, 35.0f}, {kHLHand, {0.0f, 0.3f, 1.0f}, 30.0f},
     {kHRHand, {1.0f, 0.0f, 0.0f}, 35.0f}, {kHRHand, {0.0f, 0.3f, -1.0f}, 30.0f}}};

} // namespace

// Known answer: one skeleton authored twice, with rests that differ only by a bend
// at each wrist. A clip played across must give each hand the world rotation it
// has on the clip's own skeleton, roll included; the arm bones are already exact.
// The finger rows may carry the other side's names, as a name matcher can map them.
TEST(RetargetNodeTests, KnownAnswer_WristBentRest_HandTurnsAsTheClip)
{
    const SkeletonData straight = MakeHandSkeleton({});
    for (size_t c = 0; c < kWristBends.size(); ++c)
    {
        const SkeletonData bent = MakeHandSkeleton(kWristBends[c]);
        for (const auto& [src, tgt, name] : {std::tuple{&bent, &straight, "bent clip on straight rig"},
                                             std::tuple{&straight, &bent, "straight clip on bent rig"}})
        {
            for (const FingerRows rows : {FingerRows::OwnSide, FingerRows::OtherSide})
            {
                const std::vector<float> error = HandWorldErrorDeg(*src, rows, *tgt, FingerRows::OwnSide);
                for (uint32 b : {kHLUpperArm, kHLLowerArm, kHRUpperArm, kHRLowerArm})
                    EXPECT_LT(error[b], 0.01f) << "case " << c << ", " << name << ", bone " << b;
                EXPECT_LT(error[kHLHand], 1.0f) << "case " << c << ", " << name << ", left hand";
                EXPECT_LT(error[kHRHand], 1.0f) << "case " << c << ", " << name << ", right hand";
            }
        }
    }
}

// Known answer: one rest under the two rigs the name matcher builds from the
// two ways above to name the digits. Both rigs map both hands, so every bone
// takes the clip's world rotation.
TEST(RetargetNodeTests, KnownAnswer_MatchedDigitNames_EveryBoneAsTheClip)
{
    for (const auto& turns : {std::vector<WristTurn>{}, kWristBends[1]})
    {
        const SkeletonData clip = MakeHandSkeleton(turns, kHClipNames);
        const SkeletonData character = MakeHandSkeleton(turns, kHCharacterNames);
        for (const auto& [src, tgt, name] : {std::tuple{&clip, &character, "clip on character"},
                                             std::tuple{&character, &clip, "character on clip"}})
        {
            const std::vector<float> error = HandWorldErrorDeg(*src, FingerRows::Matched, *tgt, FingerRows::Matched);
            for (uint32 b = 0; b < kHBoneCount; ++b)
                EXPECT_LT(error[b], 0.01f) << name << ", bone " << b;
        }
    }
}

// Known answer: one rest played onto the same rest, where only one rig of the
// pair maps the fingers. The hands must stay where the clip has them.
TEST(RetargetNodeTests, KnownAnswer_SameRest_FingersOnOneRigOnly_HandTurnsAsTheClip)
{
    for (const auto& turns : {std::vector<WristTurn>{}, kWristBends[1]})
    {
        const SkeletonData skel = MakeHandSkeleton(turns);
        for (const bool clipHasFingers : {true, false})
        {
            const FingerRows clipRows = clipHasFingers ? FingerRows::OwnSide : FingerRows::Unmapped;
            const FingerRows characterRows = clipHasFingers ? FingerRows::Unmapped : FingerRows::OwnSide;
            const std::vector<float> error = HandWorldErrorDeg(skel, clipRows, skel, characterRows);
            EXPECT_LT(error[kHLHand], 1.0f) << "left hand, clip has fingers " << clipHasFingers;
            EXPECT_LT(error[kHRHand], 1.0f) << "right hand, clip has fingers " << clipHasFingers;
        }
    }
}

// Known answer: both rigs map the thumbs, only one maps a finger base. That
// rig's hand keeps the forearm's correction, and its thumb rows must follow the clip.
TEST(RetargetNodeTests, KnownAnswer_SameRest_HandKeepsForearmCorrection_ThumbTurnsAsTheClip)
{
    for (const auto& turns : {std::vector<WristTurn>{}, kWristBends[1]})
    {
        const SkeletonData skel = MakeHandSkeleton(turns);
        for (const bool clipHasFingerBase : {true, false})
        {
            const FingerRows clipRows = clipHasFingerBase ? FingerRows::OwnSide : FingerRows::ThumbOnly;
            const FingerRows characterRows = clipHasFingerBase ? FingerRows::ThumbOnly : FingerRows::OwnSide;
            const std::vector<float> error = HandWorldErrorDeg(skel, clipRows, skel, characterRows);
            for (uint32 b : {kHLHand, kHLThumb, kHRHand, kHRThumb})
                EXPECT_LT(error[b], 1.0f) << "bone " << b << ", clip has a finger base " << clipHasFingerBase;
        }
    }
}

// A clip with no fingers: a thumb that only the character maps keeps its bind
// pose under its hand, also when that hand falls back to the forearm's correction.
TEST(RetargetNodeTests, KnownAnswer_SameRest_ClipWithoutFingers_ThumbKeepsItsBindUnderTheHand)
{
    for (const auto& turns : {std::vector<WristTurn>{}, kWristBends[1]})
    {
        const SkeletonData skel = MakeHandSkeleton(turns);
        const std::vector<float> fellBack = HandWorldErrorDeg(skel, FingerRows::Unmapped, skel, FingerRows::OwnSide);
        const std::vector<float> notTurned = HandWorldErrorDeg(skel, FingerRows::Unmapped, skel, FingerRows::ThumbOnly);
        for (uint32 b : {kHLHand, kHLThumb, kHRHand, kHRThumb})
            EXPECT_NEAR(fellBack[b], notTurned[b], 0.01f) << "bone " << b;
    }
}

// Known answer: rests that differ by a bend at each wrist, and one rig that maps
// the left hand's digits only. The left hand turns as the clip. The right hand
// keeps its forearm's correction, as when its other rig maps no digits at all.
TEST(RetargetNodeTests, KnownAnswer_WristBentRest_FingersUnderOneHandOnly_EachHandByItsOwnRule)
{
    const SkeletonData straight = MakeHandSkeleton({});
    for (size_t c = 0; c < kWristBends.size(); ++c)
    {
        const SkeletonData bent = MakeHandSkeleton(kWristBends[c]);
        for (const bool clipHasOneHand : {true, false})
        {
            const FingerRows clipRows = clipHasOneHand ? FingerRows::LeftOnly : FingerRows::OwnSide;
            const FingerRows characterRows = clipHasOneHand ? FingerRows::OwnSide : FingerRows::LeftOnly;
            const std::vector<float> mixed = HandWorldErrorDeg(straight, clipRows, bent, characterRows);
            const std::vector<float> fellBack = HandWorldErrorDeg(straight,
                                                                  clipHasOneHand ? FingerRows::Unmapped : clipRows,
                                                                  bent,
                                                                  clipHasOneHand ? characterRows : FingerRows::Unmapped);
            EXPECT_LT(mixed[kHLHand], 1.0f) << "case " << c << ", clip has one hand " << clipHasOneHand;
            EXPECT_GT(fellBack[kHRHand], 5.0f) << "case " << c << ", clip has one hand " << clipHasOneHand;
            EXPECT_NEAR(mixed[kHRHand], fellBack[kHRHand], 0.01f) << "case " << c << ", clip has one hand " << clipHasOneHand;
        }
    }
}

// Known answer: a rig retargeted onto itself gives the clip back.
TEST(RetargetNodeTests, KnownAnswer_WristBentRest_OntoItselfUnchanged)
{
    for (const auto& turns : {std::vector<WristTurn>{}, kWristBends[1]})
    {
        const SkeletonData skel = MakeHandSkeleton(turns);
        const std::vector<float> error = HandWorldErrorDeg(skel, FingerRows::OwnSide, skel, FingerRows::OwnSide);
        for (uint32 b = 0; b < kHBoneCount; ++b)
            EXPECT_LT(error[b], 0.01f) << "bone " << b;
    }
}

// Known answer: rests that differ by a bend at each wrist; the character maps no digits and
// its hand rows were baked from a clip frame that holds each hand in the T-pose. Those rows keep
// their rotation beside a clip whose hands the bake turned by their fingers: each hand turns as the clip.
TEST(RetargetNodeTests, KnownAnswer_WristBentRest_HandRowsBakedFromAClipFrame_KeepTheirRotation)
{
    const SkeletonData straight = MakeHandSkeleton({});
    for (size_t c = 0; c < kWristBends.size(); ++c)
    {
        const SkeletonData bent = MakeHandSkeleton(kWristBends[c]);
        HumanoidRig clipRig(GUID(), std::filesystem::path("test://h-src.humanoidrig.json"));
        BakeHandRig(straight, clipRig, FingerRows::OwnSide);
        HumanoidRig tPoseFrame(GUID(), std::filesystem::path("test://h-frame.humanoidrig.json"));
        BakeHandRig(bent, tPoseFrame, FingerRows::OwnSide);
        HumanoidRig character(GUID(), std::filesystem::path("test://h-tgt.humanoidrig.json"));
        BakeHandRig(bent, character, FingerRows::Unmapped);
        for (auto& row : character.BoneMapMutable())
        {
            if (row.Canonical != HumanBone::LeftHand && row.Canonical != HumanBone::RightHand) continue;
            for (const auto& frameRow : tPoseFrame.BoneMap())
                if (frameRow.Canonical == row.Canonical) row.RetargetPoseRotation = frameRow.RetargetPoseRotation;
            row.HandTurnSource = HandTurn::AsWritten; // as BakeRetargetPoseFromClipFrame leaves it
        }
        const std::vector<float> error = PlayHandClipErrorDeg(straight, clipRig, bent, character);
        EXPECT_LT(error[kHLHand], 1.0f) << "case " << c << ", left hand";
        EXPECT_LT(error[kHRHand], 1.0f) << "case " << c << ", right hand";
    }
}

// Known answer: both rigs map the finger bases and one maps the thumbs, on the
// twisted wrist bend. Neither hand rolls by its thumb: on one rest the hands turn
// as the clip, and across two rests each hand equals the pair without thumbs, within 0.01 degrees.
TEST(RetargetNodeTests, KnownAnswer_TwistedWrist_ThumbsOnOneRigOnly_NeitherRollsByTheThumb)
{
    const SkeletonData straight = MakeHandSkeleton({});
    const SkeletonData twisted = MakeHandSkeleton(kWristBends[1]);
    const std::vector<float> noThumbs = HandWorldErrorDeg(straight, FingerRows::FingerBaseOnly, twisted, FingerRows::FingerBaseOnly);
    for (const bool clipHasThumbs : {true, false})
    {
        const FingerRows clipRows = clipHasThumbs ? FingerRows::OwnSide : FingerRows::FingerBaseOnly;
        const FingerRows characterRows = clipHasThumbs ? FingerRows::FingerBaseOnly : FingerRows::OwnSide;
        const std::vector<float> sameRest = HandWorldErrorDeg(twisted, clipRows, twisted, characterRows);
        const std::vector<float> mixed = HandWorldErrorDeg(straight, clipRows, twisted, characterRows);
        for (uint32 b : {kHLHand, kHRHand})
        {
            EXPECT_LT(sameRest[b], 0.01f) << "bone " << b << ", clip has thumbs " << clipHasThumbs;
            EXPECT_NEAR(mixed[b], noThumbs[b], 0.01f) << "bone " << b << ", clip has thumbs " << clipHasThumbs;
        }
    }
}

// Known answer: a thumb base at the hand, or 1e-6 across from it, gives no roll. Each hand
// records fingers, and its rotation is the one baked without thumbs.
TEST(RetargetNodeTests, KnownAnswer_ThumbBaseAtTheHand_HandRecordsFingersWithoutRoll)
{
    HumanoidRig noThumbs(GUID(), std::filesystem::path("test://h-nothumbs.humanoidrig.json"));
    BakeHandRig(MakeHandSkeleton({}), noThumbs, FingerRows::FingerBaseOnly);
    for (const float across : {0.0f, 1e-6f})
    {
        SkeletonData skel = MakeHandSkeleton({});
        for (uint32 b : {kHLThumb, kHRThumb})
        {
            const glm::vec3 t = glm::inverse(HandFixtureWorldRotation(static_cast<uint32>(kHParent[b]))) * glm::vec3(0.0f, 0.0f, across);
            skel.RestTranslation[3 * b] = t.x;
            skel.RestTranslation[3 * b + 1] = t.y;
            skel.RestTranslation[3 * b + 2] = t.z;
        }
        HumanoidRig rig(GUID(), std::filesystem::path("test://h-thumbathand.humanoidrig.json"));
        BakeHandRig(skel, rig, FingerRows::OwnSide);
        for (size_t i = 0; i < rig.BoneMap().size(); ++i)
        {
            const HumanoidBoneMapping& row = rig.BoneMap()[i];
            if (row.Canonical != HumanBone::LeftHand && row.Canonical != HumanBone::RightHand) continue;
            EXPECT_EQ(row.HandTurnSource, HandTurn::Fingers) << "across " << across;
            for (const HumanoidBoneMapping& ref : noThumbs.BoneMap())
                if (ref.Canonical == row.Canonical)
                    EXPECT_NEAR(std::abs(glm::dot(row.RetargetPoseRotation.GetGLM(), ref.RetargetPoseRotation.GetGLM())), 1.0f, 1e-6f)
                        << "across " << across;
        }
    }
}

namespace
{

// Bones of the face fixture: the mapped hips, spine and head, a lid and a cloth bone outside the map.
constexpr uint32 kFaceHead = 2;
constexpr uint32 kFaceLid = 3;
constexpr uint32 kFaceCloth = 4;

// Hips, spine and head in a chain with rest `headRest` on the head; a bone "lid" under `lidParent` with rest `lidRest`,
// and a bone "cloth" under the hips. The mapped bones have the names that PopulateRig gives their rows.
SkeletonData MakeFaceSkeleton(const Quaternion& headRest, uint32 lidParent, const Quaternion& lidRest)
{
    SkeletonData s = MakeChain({Quaternion::Identity(), Quaternion::Identity(), headRest, lidRest, Quaternion::Identity()});
    s.Parent[kFaceLid] = static_cast<int32>(lidParent);
    s.Parent[kFaceCloth] = 0;
    s.RestTranslation[kFaceLid * 3 + 1] = 0.05f;
    s.BoneNames[kFaceLid] = "lid";
    s.BoneNames[kFaceCloth] = "cloth";
    s.BuildBoneNameLookup();
    s.ComputeTopologicalSort();
    return s;
}

// The model-space rotation of `bone` in `pose` on `skel`.
Quaternion ModelRotation(const SkeletonData& skel, const AnimationPose& pose, uint32 bone)
{
    Quaternion world = pose.Rotations[bone];
    for (int32 a = skel.Parent[bone]; a >= 0; a = skel.Parent[static_cast<size_t>(a)])
        world = pose.Rotations[static_cast<size_t>(a)] * world;
    return world.Normalized();
}

// The rest pose of `skel`, with `turn` after the rest of `bone`.
AnimationPose RestPoseWithTurn(const SkeletonData& skel, uint32 bone, const Quaternion& turn)
{
    AnimationPose pose;
    pose.Resize(skel.BoneCount);
    for (uint32 b = 0; b < skel.BoneCount; ++b)
    {
        const float* r = &skel.RestRotation[b * 4];
        pose.Rotations[b] = Quaternion(glm::quat(r[3], r[0], r[1], r[2]));
    }
    pose.Rotations[bone] = (pose.Rotations[bone] * turn).Normalized();
    return pose;
}

// Retargets `clip` from `srcSkel` to `tgtSkel`, both mapping hips, spine and head with no retarget rotation.
AnimationPose RetargetFace(const SkeletonData& srcSkel, const SkeletonData& tgtSkel, const AnimationPose& clip)
{
    HumanoidChain chain;
    chain.Kind = ChainKind::Spine;
    chain.IncludeBones = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};
    const std::vector<HumanBone> canon = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head};
    const std::vector<Quaternion> retargetQ(canon.size(), Quaternion::Identity());
    HumanoidRig srcRig(GUID(), std::filesystem::path("test://srcFace.humanoidrig.json"));
    PopulateRig(srcRig, canon, retargetQ, {chain});
    HumanoidRig tgtRig(GUID(), std::filesystem::path("test://tgtFace.humanoidrig.json"));
    PopulateRig(tgtRig, canon, retargetQ, {chain});
    RetargetMap map(GUID(), std::filesystem::path("test://face.retargetmap.json"));
    ChainPairing p;
    p.Kind = ChainKind::Spine;
    p.FK.RotationMode = FKRotationMode::OneToOne;
    map.ChainMapMutable().push_back(p);

    StaticPoseNode source;
    source.Pose = clip;
    RetargetNode node;
    node.Configure(&source, &srcRig, &tgtRig, &map);
    EXPECT_TRUE(node.Build(srcSkel, tgtSkel));
    PoseStack stack;
    stack.Reserve(8);
    EvaluationContext ctx = MakeCtx(stack);
    AnimationPose out;
    node.Evaluate(ctx, out);
    return out;
}

} // namespace

// A lid outside both maps turns with the source lid of its name under the same head. The two lids and the two heads
// rest on other axes, so the lid makes the source's turn in model space, not its local values.
TEST(RetargetNodeTests, FaceBone_LidWithOtherAxes_MakesTheSameTurnInModelSpace)
{
    const SkeletonData srcSkel = MakeFaceSkeleton(AxisAngleDeg({1, 0, 0}, 10.0f), kFaceHead, AxisAngleDeg({0, 1, 0}, 90.0f));
    const SkeletonData tgtSkel = MakeFaceSkeleton(Quaternion::Identity(), kFaceHead, AxisAngleDeg({0, 0, 1}, 40.0f));
    const AnimationPose clip = RestPoseWithTurn(srcSkel, kFaceLid, AxisAngleDeg({1, 0, 0}, 30.0f));
    const AnimationPose srcRest = RestPoseWithTurn(srcSkel, kFaceLid, Quaternion::Identity());
    const AnimationPose tgtRest = RestPoseWithTurn(tgtSkel, kFaceLid, Quaternion::Identity());

    const AnimationPose out = RetargetFace(srcSkel, tgtSkel, clip);

    ASSERT_EQ(out.BoneCount, 5u);
    const Quaternion sourceTurn =
        (ModelRotation(srcSkel, clip, kFaceLid) * Inverse(ModelRotation(srcSkel, srcRest, kFaceLid))).Normalized();
    const Quaternion expected = (sourceTurn * ModelRotation(tgtSkel, tgtRest, kFaceLid)).Normalized();
    EXPECT_LT(DegBetween(ModelRotation(tgtSkel, out, kFaceLid), expected), kCrossRigToleranceDeg);
    EXPECT_GT(DegBetween(out.Rotations[kFaceLid], tgtRest.Rotations[kFaceLid]), 1.0f);
}

// A bone of the same name under another mapped bone keeps its rest: the source lid hangs from the spine.
TEST(RetargetNodeTests, FaceBone_SameNameUnderAnotherAnchor_KeepsItsRest)
{
    const SkeletonData srcSkel = MakeFaceSkeleton(Quaternion::Identity(), 1, Quaternion::Identity());
    const SkeletonData tgtSkel = MakeFaceSkeleton(Quaternion::Identity(), kFaceHead, Quaternion::Identity());
    const AnimationPose clip = RestPoseWithTurn(srcSkel, kFaceLid, AxisAngleDeg({1, 0, 0}, 30.0f));

    const AnimationPose out = RetargetFace(srcSkel, tgtSkel, clip);

    ASSERT_EQ(out.BoneCount, 5u);
    EXPECT_LT(DegBetween(out.Rotations[kFaceLid], Quaternion::Identity()), kSameRigToleranceDeg);
}

// A bone under the hips keeps its rest although both rigs have it: only bones under the head, the jaw and the eyes
// follow by default.
TEST(RetargetNodeTests, FaceBone_BoneUnderTheHips_KeepsItsRest)
{
    const SkeletonData srcSkel = MakeFaceSkeleton(Quaternion::Identity(), kFaceHead, Quaternion::Identity());
    const SkeletonData tgtSkel = MakeFaceSkeleton(Quaternion::Identity(), kFaceHead, Quaternion::Identity());
    const AnimationPose clip = RestPoseWithTurn(srcSkel, kFaceCloth, AxisAngleDeg({1, 0, 0}, 30.0f));

    const AnimationPose out = RetargetFace(srcSkel, tgtSkel, clip);

    ASSERT_EQ(out.BoneCount, 5u);
    EXPECT_LT(DegBetween(out.Rotations[kFaceCloth], Quaternion::Identity()), kSameRigToleranceDeg);
}
