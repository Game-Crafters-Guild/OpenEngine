#include "Engine/Rendering/RetargetBindings.h"

#include "Animation/EvaluationContext.h"
#include "Animation/Nodes/RetargetNode.h"
#include "Animation/PoseStack.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "HumanoidRetargetDetail.h"
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <string>

namespace GameEngine::Engine::Renderer
{

namespace AAnim = ::GameEngine::Animation;

namespace
{

// True when `rig` is one of the rigs that a drain dropped. The addresses are compared, never read.
bool IsDropped(std::span<const AAnim::HumanoidRig* const> dropped, const AAnim::HumanoidRig* rig)
{
    return rig && std::find(dropped.begin(), dropped.end(), rig) != dropped.end();
}

} // namespace

RetargetBindings::Binding::Binding() = default;
RetargetBindings::Binding::~Binding() = default;
RetargetBindings::Binding::Binding(Binding&&) noexcept = default;
RetargetBindings::Binding& RetargetBindings::Binding::operator=(Binding&&) noexcept = default;

RetargetBindings::Binding& RetargetBindings::Acquire(const ::GameEngine::GUID& componentMap,
                                                     const RetargetSourceResolver::ClipSource& source, uint64 frame)
{
    if (frame != m_Frame)
    {
        // A new frame drops the idle bindings beyond the bound, the one used least recently first.
        m_Frame = frame;
        size_t idleCount = 0;
        for (Binding* oldest = LeastRecentlyUsedIdle(frame, idleCount); idleCount > kRetainedSources;
             oldest = LeastRecentlyUsedIdle(frame, idleCount))
            m_Bindings.erase(m_Bindings.begin() + (oldest - m_Bindings.data()));
    }
    for (Binding& binding : m_Bindings)
        if (binding.IsFor(componentMap, source))
        {
            binding.LastUseFrame = frame;
            return binding;
        }

    size_t idleCount = 0;
    Binding* replaced = LeastRecentlyUsedIdle(frame, idleCount);
    if (idleCount >= kRetainedSources)
        *replaced = Binding{};
    else
    {
        m_Bindings.reserve(kRetainedSources);
        replaced = &m_Bindings.emplace_back();
    }
    // The key lets a later Acquire find this binding while Prepare cannot choose its map yet.
    replaced->ComponentMap = componentMap;
    replaced->SourceModel = source.Model;
    replaced->SourceSkeletonId = source.SkeletonId;
    replaced->LastUseFrame = frame;
    return *replaced;
}

RetargetBindings::Binding* RetargetBindings::LeastRecentlyUsedIdle(uint64 frame, size_t& idleCount)
{
    Binding* oldest = nullptr;
    idleCount = 0;
    for (Binding& binding : m_Bindings)
    {
        if (!IsIdle(binding, frame))
            continue;
        ++idleCount;
        if (!oldest || binding.LastUseFrame < oldest->LastUseFrame)
            oldest = &binding;
    }
    return oldest;
}

bool RetargetBindings::Prepare(Binding& binding, RetargetSourceResolver& resolver,
                               const ::GameEngine::GUID& componentMap,
                               const RetargetSourceResolver::ClipSource& source,
                               const AAnim::SkeletonData& sourceSkeleton, const AAnim::SkeletonData& targetSkeleton,
                               uint32 targetSkeletonId, uint32 runtimeId)
{
    if (binding.MapGUID.IsNull() || binding.ComponentMap != componentMap || binding.SourceModel != source.Model)
    {
        const ::GameEngine::GUID map =
            resolver.ChooseMap(componentMap, source.Model, sourceSkeleton, targetSkeleton, *this, runtimeId);
        if (map.IsNull())
            return false;
        if (map != binding.MapGUID)
        {
            binding.MapGUID = map;
            binding.Map = nullptr;
            binding.SourceRig = nullptr;
            binding.TargetRig = nullptr;
            binding.Dirty = true;
        }
        binding.ComponentMap = componentMap;
        binding.SourceModel = source.Model;
    }
    if (!binding.Map)
    {
        binding.Map = resolver.ResolveMap(binding.MapGUID);
        if (!binding.Map)
        {
            // A map that left memory is chosen again at the next update.
            binding.MapGUID = {};
            return false;
        }
    }
    // Rigs resolve again on every update while either is missing: a model that loads late publishes its rig then.
    if (!binding.SourceRig)
        binding.SourceRig = resolver.ResolveModelRig(binding.Map->SourceModelRef());
    if (!binding.TargetRig)
        binding.TargetRig = resolver.ResolveModelRig(binding.Map->TargetModelRef());
    if (!binding.SourceRig || !binding.TargetRig)
    {
        if (IsRetargetDiagEnabled())
        {
            static thread_local FastHashSet<uint32> s_LoggedRigFail;
            if (s_LoggedRigFail.insert(runtimeId).second)
                Logger::Log::Warning("[RetargetDiag] rt={} rig resolve failed src={} tgt={}", runtimeId,
                                     binding.SourceRig ? "OK" : "NULL", binding.TargetRig ? "OK" : "NULL");
        }
        return false;
    }
    if (binding.SourceSkeletonId != source.SkeletonId)
    {
        binding.SourceSkeletonId = source.SkeletonId;
        binding.Dirty = true;
    }
    if (!binding.Built || binding.Dirty)
    {
        // The source provider is bound for each evaluation; Build sets up the bake rewrite and the chain tables.
        if (!binding.Node)
            binding.Node = std::make_unique<AAnim::RetargetNode>();
        binding.Node->Configure(/*source=*/nullptr, binding.SourceRig, binding.TargetRig, binding.Map.get());
        binding.Built = binding.Node->Build(sourceSkeleton, targetSkeleton);
        binding.RigsHash = Hashing::HashCombine(binding.SourceRig->ContentHash(), binding.TargetRig->ContentHash());
        binding.Dirty = false;
        ++m_BuildGeneration;
        m_DiagBuildLogged = false;
    }
    if (IsRetargetDiagEnabled() && !m_DiagBuildLogged)
    {
        m_DiagBuildLogged = true;
        if (!binding.Built)
            Logger::Log::Warning("[RetargetDiag] rt={} BUILD FAILED: srcSkelId={} (bones={}) tgtSkelId={} (bones={})",
                                 runtimeId, source.SkeletonId, sourceSkeleton.BoneCount, targetSkeletonId,
                                 targetSkeleton.BoneCount);
        else
        {
            const size_t chainCount = binding.Node->ChainCount();
            std::string chainSummary;
            for (size_t c = 0; c < chainCount && c < 8; ++c)
            {
                if (!chainSummary.empty()) chainSummary += ", ";
                chainSummary += "src=";
                chainSummary += std::to_string(binding.Node->ChainSourceBoneCount(c));
                chainSummary += "/tgt=";
                chainSummary += std::to_string(binding.Node->ChainTargetBoneCount(c));
            }
            Logger::Log::Info("[RetargetDiag] rt={} BUILT: srcSkelId={} (bones={}) tgtSkelId={} (bones={}) chains={} [{}]",
                              runtimeId, source.SkeletonId, sourceSkeleton.BoneCount, targetSkeletonId,
                              targetSkeleton.BoneCount, chainCount, chainSummary);
        }
    }
    return binding.Built;
}

void RetargetBindings::Evaluate(Binding& binding, const AAnim::PoseSampleWorkspace& sample,
                                const AAnim::SkeletonData& sourceSkeleton, const AAnim::SkeletonData& targetSkeleton,
                                float32 deltaTime, AAnim::AnimationPose& sourcePose, AAnim::PoseStack& scratch)
{
    // The caller's sourcePose serves every evaluation in turn, so the CPU path asks for no heap memory once warmed up.
    WorkspaceToAnimationPose(sample, sourceSkeleton.BoneCount, sourcePose);
    StoredPoseProvider provider(sourcePose);

    scratch.Reserve(std::max(sourceSkeleton.BoneCount, targetSkeleton.BoneCount));

    AAnim::EvaluationContext ctx;
    ctx.SourceSkeleton = &sourceSkeleton;
    ctx.TargetSkeleton = &targetSkeleton;
    ctx.ScratchStack = &scratch;
    ctx.DeltaTime = deltaTime;

    binding.OutLocalPose.Resize(targetSkeleton.BoneCount);
    // SetSourceProvider rebinds only the pointer and keeps the build; Configure would reset it.
    binding.Node->SetSourceProvider(&provider);
    binding.Node->Evaluate(ctx, binding.OutLocalPose);
    binding.Node->SetSourceProvider(nullptr);
}

void RetargetBindings::Invalidate(std::span<const AAnim::HumanoidRig* const> droppedRigs,
                                  std::span<const ::GameEngine::GUID> droppedMaps)
{
    for (Binding& binding : m_Bindings)
    {
        const bool mapDropped = !binding.MapGUID.IsNull() &&
                                std::find(droppedMaps.begin(), droppedMaps.end(), binding.MapGUID) != droppedMaps.end();
        if (mapDropped)
            binding.Map = nullptr;
        if (mapDropped || IsDropped(droppedRigs, binding.SourceRig) || IsDropped(droppedRigs, binding.TargetRig))
        {
            binding.SourceRig = nullptr;
            binding.TargetRig = nullptr;
            binding.Dirty = true;
        }
    }
}

void RetargetBindings::InvalidateAll()
{
    for (Binding& binding : m_Bindings)
    {
        binding.SourceRig = nullptr;
        binding.TargetRig = nullptr;
        binding.Dirty = true;
    }
}

} // namespace GameEngine::Engine::Renderer
