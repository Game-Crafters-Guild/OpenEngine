#pragma once

#include "ECS/Systems.h"
#include "ECS/Entity.h"
#include "Types/Types.h"
#include "AssetCore/GUID.h"
#include "Assets/AnimationClip.h"
#include "Components/Animation/AnimatorRef.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/ClipChannelBonesTable.h"

#include "AssetCore/AssetReloadInvalidator.h"
#include <array>
#include <atomic>
#include <memory>
#include <utility>
#include <vector>

namespace GameEngine {
namespace Engine::Renderer {

class RenderServices;
class ClipStore;
// SkeletonData is provided by SkeletonStore.h via the Animation module shim.

// Collects animated entities per frame and dispatches animation work to the GPU
// compute skinning pipeline when the shader is loaded. Falls back to CPU
// sampling until the compute pass is ready (first few frames, or missing SPIR-V).
class AnimationSystem : public ECS::ISystem {
public:
    // In edit mode it runs only while an editor clip preview lets it (SystemManager::SetAllowedInEditMode).
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    explicit AnimationSystem(RenderServices* rs) : m_RenderServices(rs) {}
    const char* GetName() const override { return "AnimationSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

    // Per-(skeletonId, clipIndex) GPU-safety predicate. Returns true when
    // the skeleton's joint closure fits the kernel's bone and level limits
    // (GPUAnimationDataStore::FitsKernelLimits; a skeleton over either logs
    // one warning naming its model) and SkeletonData::BoneOfChannel gives
    // each transform channel its stored bone. Public so test hooks can probe
    // routing decisions deterministically. `clip` is the clip at clipIndex.
    bool IsClipSkeletonGPUSafe(uint32 skeletonId, uint32 clipIndex,
                               const SkeletonData& skeleton, const AnimationClip* clip);

private:
    RenderServices* m_RenderServices;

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

    std::vector<WorkItem> m_WorkItems;
    std::vector<WorkItem> m_CompactedWorkItems;
    // (runtime id, work item index) pairs, sorted each frame to keep one item per runtime.
    // Kept between frames so the sort and its list ask for no memory once warm.
    std::vector<std::pair<uint32, size_t>> m_ItemsByRuntimeId;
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

    // Cross-rig clips play through HumanoidRetargetSystem, which runs right after this system in the Animation wave and
    // samples, retargets and primes the GPU for entities with a HumanoidRetargeterComponent; this system samples
    // same-rig clips only.

    // Same-rig decisions and failed bootstrap attempts. Successful components
    // stay entity-owned so Play restore can bootstrap them again.
    std::shared_ptr<std::atomic<bool>> m_BootstrapContentDirty = std::make_shared<std::atomic<bool>>(false);
    std::array<AssetReloadInvalidator, 5> m_BootstrapWatchers;
    uint64 m_BootstrapSourceVersion = 0;
    uint64 m_BootstrapWorldId = 0;
    uint64 m_BootstrapWorldReset = 0;
    bool m_BootstrapWatching = false;
    FastHashSet<uint64> m_BootstrapAttempted;
    // Map files at a pair path that were refused. Each logs one error and is not read again until
    // m_BootstrapAttempted clears.
    FastHashSet<GUID> m_RefusedRetargetMaps;
};

// Test hooks: enable unit tests to inject a parsed clip without filesystem/cgltf
namespace TestHooks {
    bool SetClipCacheForTest(const GUID& guid, SharedPtr<AnimationClip> clip);
    void ClearClipCacheForTest();
    // CPU sampling path for tests without ECS or GPU device.
    void SampleByRefsForTest(Components::AnimatorRef& animRef, uint32 skeletonId, float32 deltaTime);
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
