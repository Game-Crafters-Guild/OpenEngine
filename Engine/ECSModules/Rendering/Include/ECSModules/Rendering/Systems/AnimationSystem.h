#pragma once

#include "ECS/Systems.h"
#include "ECS/Entity.h"
#include "Types/Types.h"
#include "AssetCore/GUID.h"
#include "Assets/AnimationClip.h"
#include "Components/Animation/AnimatorRef.h"
#include "Engine/Rendering/AnimationEventDispatch.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/ClipChannelBonesTable.h"
#include "Engine/Rendering/ClipMorphTargetsTable.h"
#include "Engine/Rendering/PairRetargetMaps.h"
#include "ECSModules/Rendering/Systems/InstanceMorphGroups.h"

#include "AssetCore/AssetReloadInvalidator.h"
#include <array>
#include <atomic>
#include <memory>
#include <utility>
#include <vector>

namespace GameEngine {
namespace Components {
struct MeshRenderer;
struct MorphTargetWeights;
struct SkeletonRef;
}
namespace Engine::Renderer {

class RenderServices;
class ClipStore;
class WorldPlayback;
// SkeletonData is provided by SkeletonStore.h via the Animation module shim.

// Collects animated entities per frame and dispatches animation work to the GPU
// compute skinning pipeline when the shader is loaded. Falls back to CPU
// sampling until the compute pass is ready (first few frames, or missing SPIR-V).
class AnimationSystem : public ECS::ISystem {
public:
    // In edit mode it runs only while an editor clip preview lets it (SystemManager::SetAllowedInEditMode).
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    // The humanoid retarget system of the same world gets the same `pairMaps`.
    explicit AnimationSystem(RenderServices* rs,
                             std::shared_ptr<PairRetargetMaps> pairMaps = std::make_shared<PairRetargetMaps>())
        : m_RenderServices(rs), m_PairMaps(std::move(pairMaps))
    {
    }
    const char* GetName() const override { return "AnimationSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;
    // The morph targets that this system bound for mesh `meshId` of model `model` and clip `clipIndex`; null if none.
    const ClipMorphTargets* MorphTargetsForTest(const GUID& model, uint32 meshId, uint32 clipIndex) const
    {
        return m_MorphTargets.Find(model, meshId, clipIndex);
    }

    // Per-(skeletonId, clipIndex) GPU-safety predicate. Returns true when
    // the skeleton's joint closure fits the kernel's bone and level limits
    // (GPUAnimationDataStore::FitsKernelLimits; a skeleton over either logs
    // one warning naming its model) and SkeletonData::BoneOfChannel gives
    // each transform channel its stored bone. Public so test hooks can probe
    // routing decisions deterministically. `clip` is the clip at clipIndex.
    bool IsClipSkeletonGPUSafe(uint32 skeletonId, uint32 clipIndex,
                               const SkeletonData& skeleton, const AnimationClip* clip);

    /// The runtimes whose pose this system sampled on the CPU, summed over all updates. The difference of two reads
    /// is the count between them. Safe to read on any thread.
    uint64 GetCPUPoseSampleCount() const { return m_CPUPoseSampleCount.load(std::memory_order_relaxed); }

private:
    RenderServices* m_RenderServices;
    std::atomic<uint64> m_CPUPoseSampleCount{0};

    struct WorkItem {
        uint32 SkeletonId;
        uint32 RuntimeId;
        uint32 ClipIndex;
        float32 Time;
        const SkeletonData* CachedSkeleton;
        ECS::EntityHandle Entity; // for cross-rig bootstrap: AddComponent<HumanoidRetargeterComponent>
        uint32 PrevClipIndex = 0;
        float32 PrevTime = 0.0f;
        float32 BlendAlpha = 1.0f;
    };

    // Separate the presence of a clip (including a retargeted or unresolved one) from the
    // last row that can actually pose this runtime. The clip is held only during the update.
    struct FrameRuntime
    {
        bool Played = false;
        SharedPtr<AnimationClip> Clip;
        uint32 ClipIndex = 0; // The ClipStore index of Clip.
        WorkItem Last{};
        ClipEventOwnerCache EventOwner;
    };
    FastHashMap<uint32, FrameRuntime> m_FrameRuntimes;
    std::vector<WorkItem> m_WorkItems;
    // A row that plays a clip on this frame: its part in the world's playback and what its work item needs. Kept
    // between frames; cleared at the end of each update, so it holds no clip between frames.
    struct PlayingRow
    {
        uint32 Part = 0;
        ECS::EntityHandle Entity;
        uint32 SkeletonId = 0;
        uint32 RuntimeId = 0;
        const SkeletonData* Skeleton = nullptr;
        SharedPtr<AnimationClip> Clip;
        uint32 ClipIndex = 0;
        const Components::MeshRenderer* MeshRenderer = nullptr;
        const Components::MorphTargetWeights* Morph = nullptr;
        const Components::Animator* Animator = nullptr;
        const Components::Parent* Parent = nullptr;
    };
    std::vector<PlayingRow> m_PlayingRows;

    // Brings the part of one animated row up to its AnimatorRef and lists the row when it plays a clip.
    void CollectRow(WorldPlayback& playback, ECS::EntityHandle entity,
                    const Components::AnimatorRef& anim, const Components::SkeletonRef& sref,
                    const Components::MeshRenderer* meshRenderer, const Components::MorphTargetWeights* morph,
                    const Components::Animator* animator, const Components::Parent* parent, bool retargeted);
    // Reads the times and steps of a listed row after the clocks advanced, fires its events and sets its runtime's
    // work item.
    void PlayRow(ECS::World& world, WorldPlayback& playback, PlayingRow& row);
    // The morph parts of each instance runtime that carry no SkeletonRef. Each work item applies its clip to them.
    InstanceMorphGroups m_MorphGroups;
    PoseSampleWorkspace m_Workspace; // CPU fallback (used until compute shader loads)
    PoseSampleWorkspace m_BlendFrom; // outgoing clip locals during a crossfade

    // Last frame's palette inputs, one entry per work item in runtime id order. Equal lists mean
    // equal palettes, so the palette change notice rises only when an entry differs.
    // Times compare as raw float bits: a paused animator gives equal inputs.
    struct PaletteInputs
    {
        uint32 RuntimeId = 0;
        uint32 SkeletonId = 0;
        uint32 ClipIndex = 0;
        uint32 TimeBits = 0;
        uint32 PrevClipIndex = 0;
        uint32 PrevTimeBits = 0;
        uint32 BlendAlphaBits = 0;
        bool operator==(const PaletteInputs&) const = default;
    };
    std::vector<PaletteInputs> m_LastPaletteInputs;

    // Cache of (skeletonId, clipIndex) -> "the GPU compute path produces
    // the correct pose for this pair" — i.e. the skeleton fits the kernel's
    // limits and SkeletonData::BoneOfChannel gives each transform channel its
    // stored bone. Mismatches force the CPU sample path (which
    // honours name resolution + drop-on-miss). An entry holds the skeleton's
    // write stamp and the clip's channels stamp it read before it judged the
    // pair; an entry whose stamps differ from the current ones is judged again.
    struct GPUSafeEntry
    {
        uint64 SkeletonStamp = 0;
        uint64 ClipStamp = 0;
        bool Safe = false;
    };
    FastHashMap<uint64, GPUSafeEntry> m_GPUSafeCache;

    // The bone of each channel of each pair that this system samples on the CPU, bound once a pair.
    ClipChannelBonesTable m_ChannelBones;
    // The morph target of each morph weight channel of each (model, mesh, clip) that this system plays, bound once.
    ClipMorphTargetsTable m_MorphTargets;

    // Cross-rig clips play through HumanoidRetargetSystem, which runs right after this system in the Animation wave and
    // samples, retargets and primes the GPU for entities with a HumanoidRetargeterComponent; this system samples
    // same-rig clips only.

    // Same-rig decisions and failed bootstrap attempts. Successful components
    // stay entity-owned, so Play restore adds them again from m_BootstrapRouted.
    std::shared_ptr<std::atomic<bool>> m_BootstrapContentDirty = std::make_shared<std::atomic<bool>>(false);
    std::array<AssetReloadInvalidator, 4> m_BootstrapWatchers;
    uint64 m_BootstrapSourceVersion = 0;
    uint64 m_BootstrapWorldId = 0;
    uint64 m_BootstrapWorldReset = 0;
    bool m_BootstrapWatching = false;
    FastHashSet<uint64> m_BootstrapAttempted;
    // The answer for each pair that a bootstrap retargets, so that a later character of the pair gets its component
    // with no rig lookup, profile read or load. Cleared with m_BootstrapAttempted.
    struct RoutedPair
    {
        GUID Map;
        uint32 SourceSkeletonId = 0;
    };
    FastHashMap<uint64, RoutedPair> m_BootstrapRouted;
    // The retarget map of each model pair, shared with the humanoid retarget system. Never null.
    std::shared_ptr<PairRetargetMaps> m_PairMaps;
    uint64 m_BootstrapMapChanges = 0; // PairRetargetMaps::ForgetChangedFiles at the last update
};

// Test hooks: enable unit tests to inject a parsed clip without filesystem/cgltf
namespace TestHooks {
    bool SetClipCacheForTest(const GUID& guid, SharedPtr<AnimationClip> clip);
    void ClearClipCacheForTest();
    // CPU sampling of `animRef` at its anchors, for tests without ECS or GPU device.
    void SampleByRefsForTest(const Components::AnimatorRef& animRef, uint32 skeletonId);
    // Runtime ID most recently created/used by SampleByRefsForTest. Lets tests
    // inspect the sampled pose via SkeletonStore::GetRuntime(). Returns 0 if
    // SampleByRefsForTest has not yet run.
    uint32 GetLastTestRuntimeId();
    // Probe AnimationSystem::IsClipSkeletonGPUSafe without touching the ECS
    // dispatcher — the gate's per-(skel,clip) decision is what tests need to
    // verify. Constructs an internal AnimationSystem on demand; returns true
    // when the skeleton fits the kernel's limits and SkeletonData::BoneOfChannel
    // gives each transform channel its stored bone.
    bool IsClipSkeletonGPUSafeForTest(uint32 skeletonId, uint32 clipIndex);
}

} } // namespace GameEngine::Engine::Renderer
