#pragma once

#include "Animation/HumanBone.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Components/HierarchyQueries.h"
#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "ECS/SwapGenerationGuard.h"
#include "ECS/Systems.h"
#include "Types/Types.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Components { enum class BoneSocketState : uint8; }

namespace GameEngine { namespace Engine::Renderer {

struct BoneSocketResolution;
struct BoneSocketResolutions;
struct SwingResolution;
struct BoneSocketResolveSystemTestAccess;

/// Subscribes `world` to the Parent, Animator and SkeletonRef add and remove windows that BoneSocketResolveSystem
/// reads; the skeleton resolver reads the Animator windows too. Call it for a world whose lifecycle swap the engine tick
/// drives; a world without them resolves every socket when the count of those rows changes, or when a SkeletonRef or
/// Parent is written. The resolver reads no write of an Animator: only its add and remove windows and its row count.
void EnableBoneSocketLifecycleEvents(ECS::World& world);

/// Finds the character and the bone of each BoneSocket, and the joints of each SwingChain and SwingShape, into
/// `resolutions`, and sets each runtime's WatchedBones to the bones that its watched sockets name and the joints of its
/// bound chains and of their shapes, before the animation producers run. It writes BoneSocketStatus, SwingChainStatus
/// and SwingShapeStatus only on a change of state, and logs each change to a state that needs a fix.
class BoneSocketResolveSystem : public ECS::ISystem
{
public:
    /// The character of a socket: the entity whose SkeletonRef poses the socket's bone, and the character's root, which
    /// the socket's texts name (the model's root when the socket sits under a root of several skinned meshes).
    struct Character
    {
        ECS::EntityHandle Skinned;
        ECS::EntityHandle Root;
    };

    /// A humanoid slot that a character's rig maps, and the bone of the character's skeleton that it maps to.
    struct SlotBone
    {
        Animation::HumanBone Slot = Animation::HumanBone::None;
        uint32 Bone = 0;
    };

    /// For NoPose: what keeps the character's model from giving a pose.
    enum class ModelProblem : uint8
    {
        None,         ///< The model still loads, or the model is not the cause.
        FailedToLoad, ///< The model failed to load.
        NotInProject, ///< The project has no model with the id that the character names.
    };

    /// The text of a socket's state and, for a state that needs a fix, the fix.
    struct StateText
    {
        /// The log line: it names the socket, and for a key the closest keys.
        std::string Text;
        /// The notice in the socket's own inspector. For a state to fix: the same state and fix in the words of the
        /// inspector, without the socket's name, and "bone" where the log line says "key". For Attached: the log line.
        std::string Notice;
        /// For NoBone: the one key closest to the socket's BoneName (SkeletonData::FindClosestBoneKeys). When the name
        /// states a side, a bone whose name states the other side is never offered: a change of side is not a typo fix.
        /// Empty when no key is close, and on a tie, which the text names.
        std::string ClosestBoneKey;
        /// True when the state ends by itself: the model of the character is still loading.
        bool IsWaiting = false;
        /// For NoPose: the model problem that the text names.
        ModelProblem Problem = ModelProblem::None;
    };

    explicit BoneSocketResolveSystem(std::shared_ptr<BoneSocketResolutions> resolutions);
    ~BoneSocketResolveSystem() override;
    const char* GetName() const override { return "BoneSocketResolve"; }
    void Update(ECS::World& world, float32 deltaTime) override;

    /// The character that the resolve pass finds for a socket on `socket`; both handles are invalid when no parent of
    /// `socket` draws a skinned mesh.
    static Character FindCharacter(ECS::World& world, ECS::EntityHandle socket);

    /// The slots that the humanoid rig of `skinned` maps to a bone of its skeleton, in slot order. Empty while the rig
    /// loads and for a character with no humanoid rig.
    static std::vector<SlotBone> MappedSlots(ECS::World& world, ECS::EntityHandle skinned);

    /// The text of `state` for the socket on `socket`, with the fix for NoCharacter, NoBone and NoPose: the line that
    /// the log writes on a change to that state, and the line that the socket's inspector shows. Empty for Pending.
    static StateText DescribeState(ECS::World& world, ECS::EntityHandle socket, Components::BoneSocketState state);

private:
    // The tests count the socket resolutions through BoneSocketResolveSystemTestAccess.
    friend struct BoneSocketResolveSystemTestAccess;

    // A runtime whose watches this system wrote at the last rebuild.
    struct WatchedRuntime
    {
        uint32 RuntimeId = 0;
        uint64 Generation = 0;
        // The skeleton write stamp of the watched frames.
        uint64 SkeletonWriteStamp = 0;
    };

    // Which sockets an update resolves: none, the ones in m_Marked, or every socket.
    enum class ResolveScope : uint8
    {
        None,
        Marked,
        All
    };

    void DropBookkeeping();
    // Clears the watch of each runtime in m_WatchedRuntimes, unless its slot now holds another runtime.
    void ReleaseWatches();
    // Marks the sockets whose inputs changed since the last update. `setChanged` is set when sockets join or leave.
    ResolveScope MarkSocketsToResolve(ECS::World& world, bool& setChanged);
    // Adds to m_Seeds each entity whose Parent or Animator was added or removed since the last update, and to
    // m_SkeletonRefSeeds each such entity of SkeletonRef, destroyed entities included. False when the windows cannot
    // name them, so every socket resolves.
    bool CollectSeedsFromWindows(ECS::World& world);
    // Adds the new sockets to the table, marked, and drops the sockets that left the socket query.
    bool SyncSocketSet(ECS::World& world);
    // Marks `socket` seen in m_Seen, or adds it to the table, marked and seen. True when the socket is new.
    bool RecordQueriedSocket(ECS::EntityHandle socket);
    // Adds each entity of m_SkeletonRefSeeds to m_Seeds, and every ancestor of it that holds a SkeletonRef or an
    // Animator: the character search of a socket below any of them reads a pose subtree that holds the entity.
    void SeedTheCharactersAboveSkeletonRefSeeds(ECS::World& world);
    void RebuildSocketIndex();
    // Marks the sockets whose BoneSocket was written: their offsets or selectors.
    void MarkEditedSockets(ECS::World& world);
    // Marks the sockets at or below an entity of m_Seeds, the Attached sockets whose skinned entity is there, and the
    // sockets that are not Attached.
    void MarkSocketsReachedFromSeeds(ECS::World& world);
    void MarkUnattachedSockets();
    // Marks the Attached sockets whose watch rule now gives another answer: a socket that the model factory made on a
    // skinned model watches its bone only while it carries something.
    void MarkSocketsWhoseWatchChanged(ECS::World& world);
    // Marks the Attached sockets whose holder, skinned entity or runtime is not alive, or whose skeleton has new
    // content.
    void MarkSocketsWhoseCharacterIsGoneOrReloaded(const ECS::World& world);
    BoneSocketResolution ResolveSocket(ECS::World& world, ECS::EntityHandle socket);
    // True when a marked socket resolves to another result.
    bool ResolveMarked(ECS::World& world);
    void ResolveAll(ECS::World& world);
    bool RetryUnresolved(ECS::World& world);
    // True when the last rebuild wrote the watch of `group`'s runtime from the same skeleton content: the frames of
    // the watch stay valid.
    bool KeepsWatchedFrames(const BoneSocketResolution& group, uint32 watchedSkeletonId) const;
    void RebuildWatches();
    // Adds the socket to m_EndedWaits when `before` waited for its model and `after` keeps NoPose with no wait: the
    // state does not change, so only this tells WriteStatuses to log the fix.
    void NoteEndedWait(const BoneSocketResolution& before, const BoneSocketResolution& after);
    void WriteStatuses(ECS::World& world);
    bool ResolveSwing(ECS::World& world);
    bool SwingNeedsResolve(ECS::World& world, size_t chainCount);
    bool AnySwingResolutionIsStale(const ECS::World& world) const;
    bool FindSwingCharacter(ECS::World& world, SwingResolution& resolution);
    void FindSwingMeshes(ECS::World& world, ECS::EntityHandle holder, uint32 skeletonId);
    SwingResolution ResolveChain(ECS::World& world, ECS::EntityHandle chain);
    SwingResolution ResolveShape(ECS::World& world, ECS::EntityHandle shape);
    void AppendSwingRequests(std::vector<BoneSocketResolution>& requests);
    void WriteSwingStatuses(ECS::World& world);
    void LogSharedJoint(ECS::World& world, const SwingResolution& chain);

    uint64 m_WorldId = 0;
    // World::GetLifecycleResetGeneration at the last update.
    uint64 m_ResetGeneration = 0;
    bool m_GatesValid = false;
    ECS::ChangeGate m_SocketGate;
    ECS::ChangeGate m_ParentGate;
    ECS::ChangeGate m_SkeletonRefGate;
    uint64 m_RuntimeCreateEpoch = 0;
    size_t m_SocketCount = 0;
    // The lifecycle windows of each swap; after a missed window every socket resolves.
    ECS::SwapGenerationGuard m_WindowGuard;
    // The counts of rows at the last update, for each type whose windows the world does not record.
    size_t m_ParentCount = 0;
    size_t m_SkeletonRefCount = 0;
    size_t m_AnimatorCount = 0;

    std::shared_ptr<BoneSocketResolutions> m_Resolutions;
    // The table of the update before the last resolve, to tell an edit that changes nothing from a change.
    std::vector<BoneSocketResolution> m_PreviousSockets;
    // Parallel to the table: 1 for each socket that this update resolves.
    std::vector<uint8> m_Marked;
    // Parallel to the table while SyncSocketSet runs: 1 for each socket that the socket query still holds.
    std::vector<uint8> m_Seen;
    // The table index of each socket.
    FastHashMap<ECS::EntityHandle, uint32, ECS::EntityHandleHash> m_SocketIndex;
    // The entities whose Parent, SkeletonRef or Animator changed since the last update, and every character
    // ancestor of each SkeletonRef seed.
    std::vector<ECS::EntityHandle> m_Seeds;
    // The entities whose SkeletonRef was added, removed or written since the last update.
    std::vector<ECS::EntityHandle> m_SkeletonRefSeeds;
    // The seeds and the entities at or below them.
    FastHashSet<ECS::EntityHandle, ECS::EntityHandleHash> m_Reached;
    std::vector<ECS::EntityHandle> m_Descendants;
    std::vector<WatchedRuntime> m_WatchedRuntimes;
    // A container root's skinned descendant is read from its pose subtree through this index.
    Components::ParentRelationIndex m_ParentIndex;
    std::vector<ECS::EntityHandle> m_Subtree;
    // A bind-frame fill: the bones it fills, their places in the runtime's frames, the frames, and the rest pose walk.
    std::vector<uint32> m_BindBones;
    std::vector<size_t> m_BindSlots;
    std::vector<Mathematics::Matrix4x4> m_BindFrames;
    Animation::PoseSampleWorkspace m_Workspace;
    std::vector<float> m_RestWorld;
    // The sockets whose wait for a model ended in this update with the state still NoPose.
    std::vector<ECS::EntityHandle> m_EndedWaits;
    // Socket resolutions since construction.
    uint64 m_ResolveCount = 0;

    // Swing chains and shapes: one Count of SwingChain a frame while a world has none.
    bool m_SwingGatesValid = false;
    // This update's lifecycle windows named an entity that gained or lost a Parent, a SkeletonRef or an Animator, or
    // could not name them. A wrapper between a chain and its character that leaves stamps no column the chains read.
    bool m_WindowsMovedAnEntity = false;
    // The pairs of chains whose shared joint this status write logged, so that a pair gets one line.
    std::vector<std::pair<ECS::EntityHandle, ECS::EntityHandle>> m_LoggedSharedJoints;
    ECS::ChangeGate m_ChainGate;
    ECS::ChangeGate m_ShapeGate;
    ECS::ChangeGate m_SwingParentGate;
    ECS::ChangeGate m_SwingSkeletonRefGate;
    size_t m_ChainCount = 0;
    size_t m_ShapeCount = 0;
    std::vector<SwingResolution> m_PreviousChains;
    std::vector<SwingResolution> m_PreviousShapes;
    std::vector<uint32> m_RunBones;
    // The Skin runtimes of a character's skeleton and an entity that holds each, as the swing finds its head runtime.
    std::vector<std::pair<uint32, ECS::EntityHandle>> m_SwingMeshes;
    // The other characters that LeaveOutOtherCharacters takes out of m_Subtree.
    FastHashSet<uint64> m_OtherCharacters;
    uint64 m_SwingResolveCount = 0;
};

} } // namespace GameEngine::Engine::Renderer
