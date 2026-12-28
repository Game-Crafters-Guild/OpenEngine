// AnimationUnitCostBench writes the AnimationBench models into a temporary folder, loads them and prints one line for
// each unit cost (U-s, U-r, U-b, U-c; README.md names each). A run times kOperations operations, so median_ms is also the
// median cost of one operation in microseconds. Only a Release build gives numbers.

#include "AnimationBenchContent.h"

#include "Animation/AnimGraphNode.h"
#include "Animation/AnimationPose.h"
#include "Animation/BoneMask.h"
#include "Animation/EvaluationContext.h"
#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Nodes/LayeredBlendNode.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/PoseStack.h"
#include "Animation/RetargetMap.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "BuildInfo/BuildCommit.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Logger/Logger.h"
#include "StagedTestPaths.h"
#include "TestStatistics.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numeric>
#include <string>
#include <vector>

#ifndef GE_BUILD_CONFIG
#define GE_BUILD_CONFIG "Unknown"
#endif

namespace
{

using namespace GameEngine;
namespace Anim = GameEngine::Animation;
namespace Renderer = GameEngine::Engine::Renderer;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kOperations = 1000;
constexpr std::uint32_t kWarmupRuns = 20;
constexpr std::uint32_t kRuns = 200;
// Each operation samples or evaluates at its own clip time, stepping through the clip.
constexpr float kTimeStepSeconds = 0.0137f;
// The editor assets that a model's load reads its humanoid profile from, staged beside this executable.
constexpr std::string_view kStagedEditorAssets = "Fixtures/AnimationBench/EditorAssets";

struct Timing
{
    double MedianMs = 0.0;
    double MeanMs = 0.0;
    double P99Ms = 0.0;
};

// Times kRuns runs of kOperations calls of `operation(index)`, after kWarmupRuns runs that are not timed.
template <typename Operation>
Timing TimeRuns(const Operation& operation)
{
    std::vector<double> runMs;
    runMs.reserve(kRuns);
    std::uint32_t index = 0;
    for (std::uint32_t run = 0; run < kWarmupRuns + kRuns; ++run)
    {
        const Clock::time_point begin = Clock::now();
        for (std::uint32_t call = 0; call < kOperations; ++call)
            operation(index++);
        const Clock::time_point end = Clock::now();
        if (run >= kWarmupRuns)
            runMs.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
    }
    const double mean = std::accumulate(runMs.begin(), runMs.end(), 0.0) / static_cast<double>(runMs.size());
    const double median = TestUtils::Median(runMs);
    std::sort(runMs.begin(), runMs.end());
    return {median, mean, runMs[(runMs.size() * 99) / 100]};
}

void PrintUnit(const char* unit, std::uint32_t bones, std::size_t channels, const Timing& timing)
{
    std::printf("sha=%s config=%s unit=%s bones=%u channels=%zu ops=%u runs=%u warmup=%u median_ms=%.4f mean_ms=%.4f "
                "p99_ms=%.4f\n",
                BuildInfo::kBuildCommit, GE_BUILD_CONFIG, unit, bones, channels, kOperations, kRuns, kWarmupRuns,
                timing.MedianMs, timing.MeanMs, timing.P99Ms);
}

float ClipTime(std::uint32_t index, float duration)
{
    return std::fmod(static_cast<float>(index) * kTimeStepSeconds, duration);
}

// A node that gives a pose the caller holds: the input of the retarget and of the masked blend.
class HeldPose final : public Anim::AnimGraphNode
{
  public:
    explicit HeldPose(const Anim::AnimationPose& pose) : m_Pose(pose) {}
    void Evaluate(Anim::EvaluationContext&, Anim::AnimationPose& outPose) override { outPose.CopyFrom(m_Pose); }

  private:
    const Anim::AnimationPose& m_Pose;
};

Anim::AnimationPose ToPose(const Renderer::PoseSampleWorkspace& sample)
{
    Anim::AnimationPose pose;
    pose.Resize(static_cast<std::uint32_t>(sample.Pose.size()));
    for (std::size_t bone = 0; bone < sample.Pose.size(); ++bone)
    {
        const auto& trs = sample.Pose[bone];
        pose.Positions[bone] = Mathematics::Vector3(trs.t.x, trs.t.y, trs.t.z);
        pose.Rotations[bone] = Mathematics::Quaternion(trs.r);
        pose.Scales[bone] = Mathematics::Vector3(trs.s.x, trs.s.y, trs.s.z);
    }
    return pose;
}

// One loaded character model: its skeleton, its humanoid rig and its first clip.
struct LoadedModel
{
    SharedPtr<ModelAsset> Model;
    const Anim::SkeletonData* Skeleton = nullptr;
    SharedPtr<AnimationClip> Clip;
};

bool Load(AssetManager& assets, const std::filesystem::path& path, LoadedModel& out)
{
    const GUID guid = assets.ResolveAssetGuid(path);
    if (guid.IsNull())
        return false;
    out.Model = std::dynamic_pointer_cast<ModelAsset>(assets.LoadAssetAsync(guid).get());
    if (!out.Model || out.Model->GetState() != AssetState::Loaded || out.Model->GetEmbeddedClipGuids().empty()
        || !out.Model->GetHumanoidRig())
        return false;
    out.Skeleton = Renderer::SkeletonStore::Instance().Get(out.Model->GetSkeletonId());
    auto& clips = Renderer::ClipStore::Instance();
    out.Clip = clips.Get(clips.GetIndexIfPresent(out.Model->GetEmbeddedClipGuids()[0]));
    return out.Skeleton != nullptr && out.Clip != nullptr;
}

Renderer::PoseSampleWorkspace Sample(const LoadedModel& model, float time)
{
    Renderer::PoseSampleWorkspace workspace;
    Renderer::SampleLocalAnimationPose(*model.Skeleton, model.Clip.get(),
                                       Anim::BindClipChannels(*model.Skeleton, *model.Clip).Bones, time, workspace);
    return workspace;
}

void MeasureClipSample(const LoadedModel& body)
{
    const Anim::ClipChannelBones bones = Anim::BindClipChannels(*body.Skeleton, *body.Clip);
    const float duration = body.Clip->GetDuration();
    Renderer::PoseSampleWorkspace workspace;
    const Timing timing = TimeRuns(
        [&](std::uint32_t index)
        {
            Renderer::SampleLocalAnimationPose(*body.Skeleton, body.Clip.get(), bones.Bones, ClipTime(index, duration),
                                               workspace);
        });
    PrintUnit("U-s", body.Skeleton->BoneCount, body.Clip->GetChannels().size(), timing);
}

bool MeasureRetarget(const LoadedModel& source, const LoadedModel& body)
{
    Anim::RetargetMap map(GUID::Generate(), "AnimationUnitCostBench.retargetmap.json");
    map.SetSourceModelRef(source.Model->GetGUID());
    map.SetTargetModelRef(body.Model->GetGUID());
    Anim::AutoCreateRetargetMap(*source.Model->GetHumanoidRig(), *body.Model->GetHumanoidRig(), map);
    const Anim::AnimationPose sourcePose = ToPose(Sample(source, 0.5f * source.Clip->GetDuration()));
    HeldPose provider(sourcePose);
    Anim::RetargetNode node;
    node.Configure(&provider, source.Model->GetHumanoidRig().get(), body.Model->GetHumanoidRig().get(), &map);
    if (!node.Build(*source.Skeleton, *body.Skeleton))
        return false;
    Anim::PoseStack scratch;
    scratch.Reserve(std::max(source.Skeleton->BoneCount, body.Skeleton->BoneCount));
    Anim::EvaluationContext context;
    context.SourceSkeleton = source.Skeleton;
    context.TargetSkeleton = body.Skeleton;
    context.ScratchStack = &scratch;
    Anim::AnimationPose target;
    target.Resize(body.Skeleton->BoneCount);
    const Timing timing = TimeRuns([&](std::uint32_t) { node.Evaluate(context, target); });
    PrintUnit("U-r", body.Skeleton->BoneCount, source.Clip->GetChannels().size(), timing);
    return true;
}

// U-c: the two held-pose copies that U-b's inputs make, alone. They are a cost of the bench, so the blend costs U-b
// minus U-c.
void MeasureHeldPoseCopies(const Anim::AnimationPose& basePose, const Anim::AnimationPose& overlayPose,
                           const LoadedModel& body)
{
    HeldPose base(basePose);
    HeldPose overlay(overlayPose);
    Anim::EvaluationContext context;
    context.TargetSkeleton = body.Skeleton;
    Anim::AnimationPose baseOut;
    Anim::AnimationPose overlayOut;
    baseOut.Resize(body.Skeleton->BoneCount);
    overlayOut.Resize(body.Skeleton->BoneCount);
    const Timing timing = TimeRuns(
        [&](std::uint32_t)
        {
            base.Evaluate(context, baseOut);
            overlay.Evaluate(context, overlayOut);
        });
    PrintUnit("U-c", body.Skeleton->BoneCount, body.Clip->GetChannels().size(), timing);
}

// The upper-body mask: the body's spine and every bone below it.
bool MeasureMaskedBlend(const LoadedModel& body)
{
    const std::uint32_t boneCount = body.Skeleton->BoneCount;
    const auto spine = std::find(body.Skeleton->BoneNames.begin(), body.Skeleton->BoneNames.end(), "Spine_01");
    if (spine == body.Skeleton->BoneNames.end())
        return false;
    const auto spineBone = static_cast<std::uint32_t>(spine - body.Skeleton->BoneNames.begin());
    const float duration = body.Clip->GetDuration();
    const Anim::AnimationPose basePose = ToPose(Sample(body, 0.25f * duration));
    const Anim::AnimationPose overlayPose = ToPose(Sample(body, 0.75f * duration));
    Anim::LayeredBlendNode blend;
    blend.SetBase(std::make_unique<HeldPose>(basePose));
    blend.SetOverlay(std::make_unique<HeldPose>(overlayPose));
    blend.SetMask(Anim::BoneMask::CreateFromBoneAndDescendants(spineBone, body.Skeleton->Parent, boneCount));
    blend.SetBlendWeight(1.0f);
    Anim::EvaluationContext context;
    context.TargetSkeleton = body.Skeleton;
    Anim::AnimationPose out;
    out.Resize(boneCount);
    const Timing timing = TimeRuns([&](std::uint32_t) { blend.Evaluate(context, out); });
    PrintUnit("U-b", boneCount, body.Clip->GetChannels().size(), timing);
    MeasureHeldPoseCopies(basePose, overlayPose, body);
    return true;
}

int Run()
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("AnimationUnitCostBench-" + GUID::Generate().ToCompactString());
    std::string error;
    if (!ForestBench::WriteGeneratedFiles(root, AnimationBench::GenerateCharacterModels(), error))
    {
        std::fprintf(stderr, "AnimationUnitCostBench: %s\n", error.c_str());
        return 1;
    }
    int result = 1;
    {
        AssetManager assets;
        if (assets.Initialize())
        {
            AssetSourceDesc project;
            project.Alias = std::string(kAssetSourceAliasProject);
            project.Root = root / "Assets";
            project.DerivedIdentity = true;
            project.Priority = 100;
            AssetSourceDesc editor;
            editor.Alias = std::string(kAssetSourceAliasEditor);
            editor.Root = TestPaths::ExecutableDirectory() / kStagedEditorAssets;
            editor.DerivedIdentity = true;
            editor.Priority = 50;
            LoadedModel body;
            LoadedModel source;
            if (assets.RegisterSource(project) && assets.RegisterSource(editor)
                && Load(assets, project.Root / AnimationBench::kBodyModel, body)
                && Load(assets, project.Root / AnimationBench::kSourceWalkModel, source))
            {
                MeasureClipSample(body);
                if (MeasureRetarget(source, body) && MeasureMaskedBlend(body))
                    result = 0;
            }
            assets.Shutdown();
        }
    }
    std::error_code removeError;
    std::filesystem::remove_all(root, removeError);
    if (result != 0)
        std::fprintf(stderr, "AnimationUnitCostBench: the bench's models did not load or retarget; the line of each "
                             "unit that ran is above\n");
    return result;
}

} // namespace

int main()
{
    Logger::Log::Initialize(Logger::Log::Config{});
    const int result = Run();
    Logger::Log::Shutdown();
    return result;
}
