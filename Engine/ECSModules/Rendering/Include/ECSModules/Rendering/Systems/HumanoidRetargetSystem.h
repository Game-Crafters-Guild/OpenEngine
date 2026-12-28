#pragma once

#include "ECS/Systems.h"
#include "AssetCore/GUID.h"
#include "Animation/AnimationPose.h"
#include "Animation/PoseStack.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/ClipChannelBonesTable.h"
#include "Engine/Rendering/ClipMorphTargetsTable.h"
#include "Engine/Rendering/PairRetargetMaps.h"
#include "ECSModules/Rendering/Systems/InstanceMorphGroups.h"
#include "Engine/Rendering/RetargetBindings.h"
#include "Engine/Rendering/RetargetGPUDataStore.h"
#include "Engine/Rendering/RetargetSourceResolver.h"
#include "Types/Types.h"

#include <memory>
#include <span>
#include <vector>

namespace GameEngine
{

class AssetManager;

namespace Animation
{
class AnimationClip;
class HumanoidRig;
class RetargetMap;
}

namespace Components
{
struct MeshRenderer;
struct MorphTargetWeights;
} // namespace Components

namespace Engine::Renderer
{
class RenderServices;
class WorldPlayback;
struct PartPlayback;
class RetargetGPUDataStore;
struct HumanoidRetargetSystemTestAccess;
}
}

namespace GameEngine { namespace Engine::Renderer {

// Phase 6 ECS bridge. One per-frame iteration over entities carrying a
// HumanoidRetargeterComponent + SkeletonRef; resolves RetargetMap +
// HumanoidRigs, reserves a per-character GPU slot in RetargetGPUDataStore,
// samples the source clip, and either:
//   * GPU path (default): uploads the source-pose snapshot. Render graph
//     passes (encode -> FK -> translate -> world-pose -> IK goal -> IK
//     solve -> op stack -> pose-to-palette) then run on this slot during
//     the rendering wave, writing skin matrices straight into the
//     SkinPaletteAtlas — no CPU pose round-trip.
//   * CPU fallback (r.RetargetCPU=1 / GE_RETARGET_CPU=1, or no GPU device):
//     runs Phase 3 RetargetNode and writes the result to
//     SkeletonRuntimeState::CompactSkinMatrices via BuildPoseToSkinMatrices.
//     SkinningUploadSystem then ships the matrices to the atlas.
//
// Same-rig sampling stays in AnimationSystem. Entities that also carry
// AnimatorRef treat it as the clip / time / blend source of truth; this
// system samples and retargets. AnimationSystem skips those entities.
class HumanoidRetargetSystem : public ECS::ISystem
{
public:
    // The animation system of the same world gets the same `pairMaps`.
    explicit HumanoidRetargetSystem(RenderServices* renderServices,
                                    std::shared_ptr<PairRetargetMaps> pairMaps = std::make_shared<PairRetargetMaps>());
    ~HumanoidRetargetSystem();

    const char* GetName() const override { return "HumanoidRetargetSystem"; }
    void Update(ECS::World& world, float32 deltaTime) override;

    // Test seam: read the LOD level the most recent Update() applied for a
    // given target runtimeId. Returns Full when no entry exists. Used by the
    // perf gate test to verify LOD overrides actually take effect.
    ::GameEngine::Components::HumanoidRetargetLOD GetLastLODForRuntime(uint32 runtimeId) const;

    /// The morph targets this system bound for the triple, or null when it bound none.
    const ClipMorphTargets* MorphTargetsForTest(const GUID& model, uint32 meshId, uint32 clipIndex) const
    {
        return m_MorphTargets.Find(model, meshId, clipIndex);
    }

private:
    // The tests read the rig a character uses through HumanoidRetargetSystemTestAccess.
    friend struct HumanoidRetargetSystemTestAccess;

    // Everything a character's skin palette is a function of. Time and blend
    // alpha are raw float bits: exact equality, no epsilons, so a paused
    // character produces an identical record every frame. Clip and PrevClip
    // are the identities of the sampled clip objects, compared and never
    // dereferenced: a re-import replaces a ClipStore slot under the same
    // index, and the replacement is built while the slot still holds the
    // previous clip, so one replacement never shares the previous clip's
    // address. Two replacements of one slot between two updates can: the
    // second may reuse the first clip's freed address and compare equal.
    struct PaletteInputs
    {
        uint32 RuntimeId = 0;
        uint32 TargetSkeletonId = 0;
        uint32 SourceSkeletonId = 0;
        uint32 BuildGeneration = 0;
        ::GameEngine::GUID MapGUID;
        const Animation::AnimationClip* Clip = nullptr;
        uint32 ClipIndex = 0;
        uint32 TimeBits = 0;
        const Animation::AnimationClip* PrevClip = nullptr;
        uint32 PrevClipIndex = 0;
        uint32 PrevTimeBits = 0;
        uint32 BlendAlphaBits = 0;
        ::GameEngine::Components::HumanoidRetargetLOD LOD =
            ::GameEngine::Components::HumanoidRetargetLOD::Full;

        bool operator==(const PaletteInputs&) const = default;
    };

    // Per-character cached state. Keyed by SkeletonRef::runtimeId so two
    // submeshes sharing one runtime collapse to one entry.
    struct CharacterEntry
    {
        // The binding of each source whose clips the character played: the clip that plays, the clip that a fade
        // leaves when its source differs, and the sources before them up to the bound.
        RetargetBindings Bindings;
        uint32 TargetSkeletonId = 0;
        uint32 TargetRuntimeId  = 0;
        // The allocation identity of the runtime (SkeletonStore::GetRuntimeGeneration). A runtime id is reused by
        // another body; an entry whose generation is not the live one belongs to a body that left.
        uint64 RuntimeGeneration = 0;
        // Phase 8: most-recently-applied LOD level. Used for transitions
        // (PoseHold -> Full forces a full evaluate this frame to refresh the
        // cached pose) and exposed for tests.
        ::GameEngine::Components::HumanoidRetargetLOD LastLOD =
            ::GameEngine::Components::HumanoidRetargetLOD::Full;

        // Phase 12 (audit §1.1): hoisted per-frame scratch. The pre-Phase-12
        // path constructed PoseStack + AnimationPose inside the parallel
        // ECS lambda each frame — 6,000 allocs/sec at 100 chars × 60 Hz.
        // Both objects are owned per-character-entry so concurrent ticks
        // on different characters don't collide; both reuse their internal
        // storage across frames once warmed up. OutLocalPose holds the blend
        // of a fade between two sources.
        Animation::PoseStack ScratchStack;
        Animation::AnimationPose OutLocalPose;

        // GE_RETARGET_DIAG=1 one-shot guard: one first-evaluation line for each character, not one for each frame.
        bool DiagEvalLogged  = false;

        // The dispatch of the last GPU frame, or none when the CPU drew the last frame. At PoseHold, while a binding
        // cannot evaluate (its map file loads) and while a clip's model does not resolve, the character draws this
        // pose again.
        GPURetargetCharacterParams HeldGpuParams{};
        bool HasHeldGpuParams = false;
        // What the held dispatch packs again after a clear of the store's blocks: the ClipStore indices of its clip
        // and of its fade's outgoing clip, their source skeleton, its rig pair, and the generation its header indices
        // name.
        uint32 HeldClipIndex = 0;
        uint32 HeldPrevClipIndex = 0;
        uint32 HeldSourceSkeletonId = 0;
        RetargetRigPairKey HeldRigPair{};
        uint32 HeldClipGeneration = 0;

        // The inputs of the last evaluated pose. PoseHold reports these, so
        // a held character keeps its record while its clip time advances.
        PaletteInputs EvaluatedInputs;

        // The index in m_FaceRows of the character's last face row, valid in the update FaceRowUpdate.
        uint64 FaceRowUpdate = 0;
        uint32 FaceRow = 0;
    };

    // Draws the last drawn pose of a character again: on the GPU path the last dispatch in a new atlas slot, on the
    // CPU path the palette that the runtime holds. Called at PoseHold, while a binding cannot evaluate and while a
    // clip's animation model does not resolve.
    void HoldLastPose(CharacterEntry& entry, uint32 runtimeId);
    // Packs the held clips again at the store's clip generation and points the held dispatch at them. False when the
    // clip or its source skeleton is gone, when no binding has the held map and rig content, or when it packs nothing.
    bool PackHeldClipsAgain(CharacterEntry& entry);
    // The GPU rig pair that a built binding packs: its map, the two skeletons with their write stamps, the map's
    // build stamp and the content of its two rigs.
    static RetargetRigPairKey RigPairKey(const RetargetBindings::Binding& binding, uint32 sourceSkeletonId,
                                         uint32 targetSkeletonId);

    // Brings the playback part of one character up to its AnimatorRef, or to the retargeter's own playback fields
    // when it has none, and returns the part's index; kNoCharacterPart when it plays no clip.
    uint32 BindCharacterPart(ECS::World& world, WorldPlayback& playback, ECS::EntityHandle entity,
                             Components::HumanoidRetargeterComponent& rc);
    // Fires the clip events that the steps of a character's part crossed in this update.
    void CollectCharacterEvents(ECS::World& world, const WorldPlayback& playback, ECS::EntityHandle entity,
                                const PartPlayback& part, bool blending);
    static constexpr uint32 kNoCharacterPart = UINT32_MAX;
    // The part of each row of this update, in query order. Kept between updates.
    std::vector<uint32> m_CharacterParts;

    // A row whose body this update evaluates and whose clip drives shapes: its own weights, or the morph parts of its
    // runtime, follow the clip at the row's clip time.
    struct FaceRow
    {
        ECS::EntityHandle Entity;
        uint32 RuntimeId = 0;
        uint32 ClipIndex = 0;
        SharedPtr<Animation::AnimationClip> Clip;
        float32 Time = 0.0f;
        const Components::MeshRenderer* MeshRenderer = nullptr;
        const Components::MorphTargetWeights* Morph = nullptr;
        bool MovesParts = false; // the last face row of its runtime in this update
    };
    // Writes the weights of the face rows of this update, after the query: the face of each row, and the morph parts
    // of each runtime once, from the runtime's last row. AnimationSystem runs in an earlier wave and writes the morph
    // parts from the clip of a runtime's part that plays on its own skeleton, so where both clips drive one shape of
    // one part, the retargeted clip wins.
    void ApplyFaceRows(ECS::World& world);
    std::vector<FaceRow> m_FaceRows;
    // The morph targets that each clip drives on each mesh, bound as AnimationSystem binds them.
    ClipMorphTargetsTable m_MorphTargets;
    // The morph parts without a SkeletonRef of each runtime.
    InstanceMorphGroups m_MorphGroups;

    // Drain hot-reload events from the watcher. Called once at the top of
    // Update(), BEFORE the per-character iteration so no entry processes
    // a torn pointer mid-frame.
    void DrainHotReloadEvents();

    RenderServices*            m_RenderServices = nullptr;
    AssetManager*              m_AssetManager   = nullptr;
    RetargetGPUDataStore*      m_GPUStore       = nullptr;

    // The clip sources, the maps and the rigs of every character, and the asset events that drop them.
    RetargetSourceResolver     m_Resolver;
    // Counts the updates. A binding keeps the count of the update that used it last.
    uint64                     m_UpdateCount = 0;

    // Per-runtimeId character entries. Keyed by target runtimeId because
    // that's the stable identity (mesh root); entities with multiple
    // submeshes share one entry.
    // An insert or an erase moves entries: hold a reference to an entry only inside one character's update.
    FastHashMap<uint32, CharacterEntry> m_Characters;

    // Source-clip sample workspaces and pose, shared by all characters. Update walks the characters in sequence
    // (q.Each), so one copy serves all; a parallel walk needs one copy per worker.
    PoseSampleWorkspace m_SourceSampleWorkspace;
    PoseSampleWorkspace m_BlendFromWorkspace;
    PoseSampleWorkspace m_TargetPoseWorkspace;
    Animation::AnimationPose m_SourcePose;
    // The target pose of the direct side of a fade whose other side is retargeted.
    Animation::AnimationPose m_DirectPose;
    // The bone of each channel of each pair sampled on the CPU, bound once a pair, and whether a clip plays directly
    // on a target skeleton.
    ClipChannelBonesTable m_ChannelBones;

    // Per-frame collector for GPU character params, reused across frames.
    std::vector<GPURetargetCharacterParams> m_GpuCharParams;

    // Palette input records of the characters that produced a pose this
    // update, in query order, and of the previous update. Any difference
    // (an input changed, a character joined or left) means palette content
    // can differ and is reported to RenderServices; an identical set is
    // not, so a still scene with paused characters lets the depth-derived
    // passes settle.
    std::vector<PaletteInputs> m_FramePaletteInputs;
    std::vector<PaletteInputs> m_LastPaletteInputs;

    bool m_FirstFrameLogged = false;

    // One-shot guard: ensures we wire the GPU store's asset-unload watchers
    // exactly once after both the AssetManager and the GPU store are live.
    // The store keeps GUID -> headerIdx maps that grow unbounded without an
    // unload subscription; wiring it here (rather than at store init) avoids
    // a layering dependency from the rendering subsystem onto AssetManager.
    bool m_GPUStoreAssetEventsAttached = false;
};

// Test hooks: same shape as AnimationSystem's. Run a single CPU evaluation
// for an entity-equivalent inputs without spinning up a full world.
namespace TestHooks
{
    // Run a single CPU retarget evaluation that mirrors what
    // HumanoidRetargetSystem::Update() would do for one character on the
    // CPU fallback path. Writes CompactSkinMatrices into the target
    // runtime. Returns false if the inputs can't be resolved.
    //
    // map / sourceRig / targetRig must be live for the call. sourceClip is
    // sampled at clipTime onto a freshly created source SkeletonData
    // populated from sourceRig.
    bool RunCPUEvaluateForTest(const Animation::RetargetMap& map,
                               const Animation::HumanoidRig& sourceRig,
                               const Animation::HumanoidRig& targetRig,
                               uint32 sourceClipIndex,
                               uint32 sourceSkeletonId,
                               uint32 targetSkeletonId,
                               uint32 targetRuntimeId,
                               float32 clipTime);

    // LOD-aware variant: lodLevel selects which stages run, and PoseHold does no work. The caller binds the source
    // clip's channel bones (BindClipChannels) once, as the system's table does, so a loop over frames binds once.
    bool RunCPUEvaluateAtLODForTest(const Animation::RetargetMap& map,
                                    const Animation::HumanoidRig& sourceRig,
                                    const Animation::HumanoidRig& targetRig,
                                    uint32 sourceClipIndex,
                                    uint32 sourceSkeletonId,
                                    uint32 targetSkeletonId,
                                    uint32 targetRuntimeId,
                                    float32 clipTime,
                                    ::GameEngine::Components::HumanoidRetargetLOD lodLevel,
                                    std::span<const uint32> sourceChannelBones);
}

} } // namespace GameEngine::Engine::Renderer
