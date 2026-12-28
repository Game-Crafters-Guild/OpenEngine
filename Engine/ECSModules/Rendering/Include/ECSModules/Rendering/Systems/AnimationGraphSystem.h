#pragma once

#include "Animation/AnimationPose.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Animation/RootMotion.h"
#include "Components/HierarchyQueries.h"
#include "ECS/Entity.h"
#include "ECS/Systems.h"
#include "Types/Types.h"

#include <cstddef>
#include <optional>
#include <vector>

namespace GameEngine::Components {
struct Animator;
}

namespace GameEngine { namespace Engine::Renderer {

class RenderServices;

// Instantiates per-Animator pose-graph players from .animgraph assets,
// applies pending StringId param stamps, Evaluate()s into an AnimationPose,
// optionally extracts root motion into CharacterController / Transform, and
// writes CompactSkinMatrices so SkinningUpload consumes them. Sets
// AnimatorRef.ClipIndex = 0 so AnimationSystem skips the same entities, and
// AnimatorRef.PosedByGraph while the graph poses them.
class AnimationGraphSystem : public ECS::ISystem
{
public:
    // A graph that plays in edit mode moves its entity by root motion, and a save writes the moved position.
    static constexpr ECS::SystemRunsIn RunsIn = ECS::SystemRunsIn::PlayOnly;

    explicit AnimationGraphSystem(RenderServices* rs = nullptr) : m_RenderServices(rs) {}
    const char* GetName() const override { return "AnimationGraph"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    RenderServices* m_RenderServices = nullptr;
    Animation::AnimationPose m_Pose;
    Animation::PoseSampleWorkspace m_Workspace;
    // The walk of each Graph Animator's subtree reads this index, so it asks no memory per frame.
    Components::ParentRelationIndex m_ParentIndex;
    std::vector<ECS::EntityHandle> m_Subtree;
    // The entities that LeaveOutOtherCharacters took out of m_Subtree. Kept between updates for its memory.
    FastHashSet<uint64> m_OtherCharacters;
    FastHashSet<uint32> m_WrittenRuntimes;
    // One entity of each chunk in which this update wrote an Animator: the one batch stamp of Animator. Kept between
    // updates.
    std::vector<ECS::EntityHandle> m_WrittenChunks;

    // The rest of the bones above bone 0 of a skeleton of the SkeletonStore, made once for each write of it.
    struct RootRest
    {
        // SkeletonStore::GetSkeletonWriteStamp of the skeleton when Rest was made.
        uint64 WriteStamp = 0;
        std::optional<Animation::ParentRest> Rest;
    };
    // By skeleton id. The store never gives an id to another skeleton, and a write in place gives a new stamp.
    FastHashMap<uint32, RootRest> m_RootRests;

    // The rest above bone 0 of the skeleton `skeletonId`, made again after each write of the skeleton.
    std::optional<Animation::ParentRest> RootRestOf(uint32 skeletonId, const Animation::SkeletonData& skeleton);

    // Takes the input of one Animator, evaluates its graph and writes its skin palettes. True when it wrote the
    // Animator.
    bool UpdateAnimator(ECS::World& world, ECS::EntityHandle rootEntity, const Components::Animator& animator,
                        float32 deltaTime);

    // Ends the pose of each part that no graph poses any more: the graph or its Animator is gone, not active or
    // stopped, or the part left the character. Its runtime shows the bind pose until a clip poses it. A part that is
    // switched off keeps its mark, as a clip stays on it: one that comes on after this system waits for its pose.
    void ReleaseLostParts(ECS::World& world);

    // The parts with AnimatorRef::PosedByGraph: those that this update and the last one posed, in query order, and
    // those that are switched off. The sorted copy serves an update that finds a difference.
    std::vector<ECS::EntityHandle> m_FramePosedParts;
    std::vector<ECS::EntityHandle> m_LastPosedParts;
    std::vector<ECS::EntityHandle> m_SwitchedOffParts;
    std::vector<ECS::EntityHandle> m_SortedPosedParts;
    std::size_t m_StructuralVersion = 0; // of the last update that looked for lost parts

    // A skin palette written this update: the runtime, its skeleton and the
    // slot of the pose it was built from. The palette is a function of the
    // skeleton and that pose alone. The pose stands in for the graph's inputs
    // because graph nodes carry state no input record sees: a state machine
    // takes a zero-duration transition whose conditions hold even with a zero
    // delta time, so a paused graph can change pose with unchanged parameters.
    struct PaletteInputs
    {
        uint32 RuntimeId = 0;
        uint32 SkeletonId = 0;
        uint32 PoseSlot = 0;

        bool operator==(const PaletteInputs&) const = default;
    };

    // True when this update's records or the bits of any pose they name differ
    // from the previous update's.
    bool PaletteInputsChanged() const;

    // Palette records of this update, in query order, and of the previous
    // one. Any difference (a pose changed in any bit, a character joined or
    // left) means palette content can differ and is reported to
    // RenderServices; an identical set is not, so a still scene with a graph
    // character at rest lets the depth-derived passes settle. Only the first
    // m_FramePoseCount and m_LastPoseCount poses are live; the rest keep their
    // allocations for the next update.
    std::vector<PaletteInputs> m_FramePaletteInputs;
    std::vector<PaletteInputs> m_LastPaletteInputs;
    std::vector<Animation::AnimationPose> m_FramePoses;
    std::vector<Animation::AnimationPose> m_LastPoses;
    uint32 m_FramePoseCount = 0;
    uint32 m_LastPoseCount = 0;
};

} } // namespace GameEngine::Engine::Renderer
