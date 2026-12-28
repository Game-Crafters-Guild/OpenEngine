#pragma once

#include "Animation/Skeleton/SkeletonData.h"
#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/SkinPalette.h"
#include "Types/GrowOnlyVector.h"
#include "Types/Types.h"
#include <atomic>
#include <mutex>
#include <vector>
#include <memory>

namespace GameEngine { namespace Animation { struct PoseSampleWorkspace; } }

namespace GameEngine { namespace Engine { namespace Renderer {

// Phase 0b shim: SkeletonData was moved to GameEngine::Animation. The legacy
// alias keeps every existing callsite (`Engine::Renderer::SkeletonData`)
// compiling unchanged. New code should use `GameEngine::Animation::SkeletonData`.
using SkeletonData = ::GameEngine::Animation::SkeletonData;

// Reconstruction identity of one model instance, shared by its submeshes and
// helper nodes. Empty ModelGuid denotes an explicitly assigned procedural rig.
// Set during construction, before publishing SkeletonRefs; not scene data.
struct SkeletonRuntimeSource {
    GUID ModelGuid{};
    ECS::EntityHandle InstanceOwner{};
    uint64 WorldId = 0;
    uint64 WorldGeneration = 0;
    bool operator==(const SkeletonRuntimeSource&) const = default;
};

// What a runtime holds. A Skin runtime holds a skin palette that a skinned mesh draws. A Pose runtime holds only the pose
// of a model that draws no skinned mesh: no palette, no atlas slot and no upload. Both hold watched bones.
enum class SkeletonRuntimeKind : uint8 { Skin, Pose };

// A bone of a runtime that a BoneSocket follows: a node index of the runtime's skeleton.
struct WatchedBone {
    uint32 Bone = 0;
};

// Per-entity runtime skinning state. Each model instance (entity or group of
// submesh entities) gets its own copy of the bone palette and atlas offset so
// multiple instances of the same skeleton can animate independently.
struct SkeletonRuntimeState {
    SkeletonRuntimeSource Source;
    SkinPalette CompactSkinMatrices; // SkinJointCount matrices; empty for Pose
    // Offset (in bone-slot units; 1 slot = 3 vec4 rows in the mat3x4
    // packed atlas — see Engine/Include/Engine/Rendering/
    // BonePaletteLayout.h) into the SkinPaletteAtlas SSBO.
    // Producer: SkinningUploadSystem (CPU eval) or
    // HumanoidRetargetSystem / AnimationSystem (GPU eval reserves the slot).
    // Consumer: RenderExtractionSystem copies into GPUInstance::skinPaletteOffset.
    // Historically named AtlasPaletteOffsetMat4s when each bone occupied
    // a full mat4; the unit semantics (1 slot per bone) are preserved
    // across the layout change.
    // Publish through SetAtlasPaletteOffset so the previous-frame rollover
    // below cannot miss a producer.
    uint32 AtlasPaletteOffsetBones = 0;

    // Where this runtime's palette sat in LAST frame's atlas. Consumed by the
    // TAA skinned motion-vector pass, which needs both endpoints of the pose
    // to compute per-vertex motion. Meaningful only while
    // PrevAtlasPaletteValid is set: a runtime that did not publish an offset
    // last frame (spawn frame, animation just started, allocation failed) has
    // no previous pose, and extraction then reports the explicit
    // RenderServices::kNoPreviousSkinPalette so the consumer evaluates both
    // endpoints at the current pose — zero pose motion, never garbage.
    uint32 PrevAtlasPaletteOffsetBones = 0;
    bool PrevAtlasPaletteValid = false;

    // Set by SetAtlasPaletteOffset; cleared by SkeletonStore::RollPaletteOffsets at the top of the next frame.
    // Extraction draws no mesh from the palette of a runtime while this is false.
    bool AtlasPaletteWrittenThisFrame = false;

    // The bones that the BoneSockets of this runtime follow and the joints of its swing chains and their shapes: one
    // entry per distinct bone, in ascending bone order. BoneSocketResolveSystem is the only writer; it rebuilds the
    // list and never counts it.
    std::vector<WatchedBone> WatchedBones;
    // Parallel to WatchedBones: the drawn frame of each bone in mesh space, inverse(MeshRootWorld) * World[b].
    // The bind frame until a producer copies the drawn pose.
    std::vector<Mathematics::Matrix4x4> WatchedBoneInMesh;
    // 0 while WatchedBoneInMesh holds bind frames; else it rises at each write of the drawn pose (CopyWatchedBones, and
    // SwingChainSystem when it swings the frames).
    uint64 WatchedFrame = 0;
    // The skeleton that the bone indices of WatchedBones belong to; 0 when nothing is watched.
    uint32 WatchedSkeletonId = 0;
    // The entity in whose space WatchedBoneInMesh is: the skinned mesh on this runtime, else the instance root. None
    // when nothing is watched.
    ECS::EntityHandle WatchedSpace{};

    // Set by AnimationSystem when it asks the resolver to check a Pose runtime on which no clip plays; cleared when a
    // clip plays on it again. So one stop asks once.
    bool NoClipReported = false;

    // The one way to publish a palette offset. Stamping and assignment are
    // fused so a new producer cannot silently opt out of motion vectors.
    void SetAtlasPaletteOffset(uint32 offsetInBones)
    {
        AtlasPaletteOffsetBones = offsetInBones;
        AtlasPaletteWrittenThisFrame = true;
    }
};

// Simple singleton store for skeletons used by lightweight ECS components (Option 2).
class SkeletonStore {
public:
    /// Marks an active system tick. A rewrite of an existing skeleton asserts while a scope is active.
    class SystemTickScope {
    public:
        explicit SystemTickScope(SkeletonStore& store);
        ~SystemTickScope();
        SystemTickScope(const SystemTickScope&) = delete;
        SystemTickScope& operator=(const SystemTickScope&) = delete;

    private:
        SkeletonStore& m_Store;
    };

    static SkeletonStore& Instance();

    // Create a skeleton entry with a given bone count; returns skeletonId (index+1).
    // It uses an id that was given back first, with a new write stamp. ID 0 is reserved for invalid.
    uint32 CreateSkeleton(uint32 boneCount);

    // Lock-free on any thread beside CreateSkeleton and CreateRuntime. Rewriting an existing skeleton
    // (EnsureSizes, ReplaceSkeleton, SkeletonWritten) must run outside SystemTickScope.
    SkeletonData* Get(uint32 skeletonId);
    const SkeletonData* Get(uint32 skeletonId) const;
    uint32 GetCount() const;

    void EnsureSizes(uint32 skeletonId, uint32 boneCount);

    /// Copies `sourceSkeletonId` into `destinationSkeletonId` under the write lock, resizes live runtimes
    /// of `destinationSkeletonId` to identity palettes, clears their palette history and their watched bones,
    /// and advances the write stamp. Returns false when either id is zero, equal, or missing. Call outside
    /// SystemTickScope.
    bool ReplaceSkeleton(uint32 destinationSkeletonId, uint32 sourceSkeletonId);

    /// Call after an in-place write to a skeleton outside SystemTickScope. Resizes live runtimes of
    /// `skeletonId` to identity palettes, clears their palette history and their watched bones, sets a new
    /// write stamp, and triggers a fresh sum on the next GetLivePaletteBoneCount.
    void SkeletonWritten(uint32 skeletonId);

    // Differs after each write of the skeleton (ReplaceSkeleton, SkeletonWritten, and an EnsureSizes that
    // changes the bone count). A cache stores the stamp read before reading the skeleton. 0 for no skeleton.
    uint64 GetSkeletonWriteStamp(uint32 skeletonId) const;

    /// Call when a new object of `model` has parsed its bones into `parsedSkeletonId`, which nobody has read yet.
    /// Returns a kept skeleton of the model that no live object owns and whose bones are equal: then
    /// `parsedSkeletonId` goes back to the store. Else returns `parsedSkeletonId`. Writes no skeleton; any thread.
    uint32 KeepModelSkeleton(const GUID& model, uint32 parsedSkeletonId);
    /// Call when an object of `model` ends. The store keeps its skeleton for a later read with equal bones.
    void ReleaseModelSkeleton(const GUID& model, uint32 skeletonId);
    /// Gives back the parsed copy of a reload of `model` after its adoption, so CreateSkeleton uses it again with a new
    /// write stamp. Returns false and keeps it when it is a kept skeleton of `model`.
    bool ReturnUnseenSkeleton(const GUID& model, uint32 skeletonId);

    // --- Per-instance runtime allocation ---
    // Each model instance gets its own runtime so that multiple instances of
    // the same skeleton animate independently. One instance is often several
    // entities (submeshes and imported bone nodes all carry a SkeletonRef
    // naming the same runtime), so runtimes are reference counted.
    //
    // Every live SkeletonRef with runtimeId != 0 holds one reference: whoever writes one takes it, whoever destroys or re-keys one drops it.
    // The last drop retires the slot; ReclaimRetiredRuntimes() reuses it, so a live sibling never loses its runtime.

    // Allocate a runtime of `kind` and return its runtimeId (1-based; 0 = invalid) holding ONE reference owned by
    // the caller. A Skin runtime starts with an identity palette of the skeleton's joint count; a Pose runtime starts
    // with no palette. Hand that reference to a SkeletonRef, or release it.
    uint32 CreateRuntime(uint32 skeletonId, SkeletonRuntimeKind kind = SkeletonRuntimeKind::Skin);

    // Take an additional reference. Returns false only when runtimeId names no
    // live runtime at all. It cannot distinguish the runtime a caller meant
    // from a different one already reissued into the same slot, so it is not a
    // validity test for a stored id: a caller that must survive a window in
    // which the slot could be recycled takes its reference BEFORE the window
    // opens rather than testing the id afterwards.
    bool RetainRuntime(uint32 runtimeId);

    /// Drops one reference; the last one retires the slot, which keeps its state until ReclaimRetiredRuntimes.
    /// A non-zero expectedGeneration must match the live slot's generation.
    /// Returns false when the id names no live runtime or the generation does not match.
    bool ReleaseRuntime(uint32 runtimeId, uint64 expectedGeneration = 0);

    /// Frees palette memory for retired slots and moves their ids to the free list.
    /// Call at a frame boundary when no lock-free reader is active.
    void ReclaimRetiredRuntimes();

    // Live reference count; 0 for a free or out-of-range slot. Lock-free.
    uint32 GetRuntimeRefCount(uint32 runtimeId) const;

    // Allocation identity, unlike the recyclable slot index. Zero means absent.
    // Model-backed SkeletonRefs retain this stamp so stale snapshots cannot
    // release a different instance that was issued the same numeric runtimeId.
    uint64 GetRuntimeGeneration(uint32 runtimeId) const;

    // Monotonic count of CreateRuntime calls, including reuse of a free runtime id.
    uint64 GetRuntimeCreateEpoch() const
    {
        return m_RuntimeCreateEpoch.load(std::memory_order_relaxed);
    }

    // Asks the skeleton resolver to check again which model instances need a runtime: a clip plays on an instance
    // with no runtime, or no clip plays on a Pose runtime. BindChangedSkinnedMeshAnimation resolves at the next frame
    // start when the count of requests moved. Lock-free.
    void RequestRuntimeDemandCheck() { m_RuntimeDemandRequests.fetch_add(1, std::memory_order_relaxed); }
    uint64 GetRuntimeDemandRequests() const { return m_RuntimeDemandRequests.load(std::memory_order_relaxed); }

    // Look up a per-entity runtime by runtimeId. Lock-free on any thread beside CreateRuntime and
    // ReleaseRuntime; call ReclaimRetiredRuntimes only when no reader holds a returned pointer.
    SkeletonRuntimeState* GetRuntime(uint32 runtimeId);
    const SkeletonRuntimeState* GetRuntime(uint32 runtimeId) const;

    // Which skeleton does this runtime belong to? Lock-free.
    uint32 GetRuntimeSkeletonId(uint32 runtimeId) const;

    // The kind that CreateRuntime gave the runtime; Skin for an id that names no live runtime. Lock-free.
    SkeletonRuntimeKind GetRuntimeKind(uint32 runtimeId) const;

    // The matrices of the runtime's palette for one write, under a new version (SkinPalette::Write): null for a Pose
    // runtime and for an id that names no live runtime. Lock-free.
    std::vector<float>* WriteRuntimePalette(uint32 runtimeId);

    // High-water mark of allocated runtime slots (1-based; iterate 1..count).
    // Slots may be freed; combine with GetRuntimeSkeletonId(id) != 0 to skip
    // freed entries. Lock-free.
    size_t GetRuntimeHighWaterMark() const;

    // Sum of the skin joint counts of the live Skin runtimes: the most palette bones
    // one frame's producers can write into the atlas. Sums again only after a
    // CreateRuntime, a retiring ReleaseRuntime, ReplaceSkeleton or SkeletonWritten; call from one thread.
    size_t GetLivePaletteBoneCount();

    // Age this frame's palette offsets into the previous-frame fields. Call
    // once per frame from the render loop, after the atlas has begun its new
    // frame and BEFORE any producer publishes an offset: at that instant
    // AtlasPaletteOffsetBones still names last frame's atlas slot, which is
    // exactly what the TAA skinned motion-vector pass needs.
    //
    // A runtime that published no offset last frame gets PrevAtlasPaletteValid
    // cleared, so its consumer is told there is no history instead of being
    // pointed at a slot another runtime now owns.
    void RollPaletteOffsets();

    /// Draws the runtime in its bind pose, as a new runtime draws, until a producer writes it again: the identity
    /// palette of a Skin runtime, published at once, and the bind frame of each watched bone (the rest frame on a Pose
    /// runtime; WatchedFrame 0). Called between two frames on the main thread, or by a system that poses runtimes,
    /// before SkinningUploadSystem. Nothing for an id that names no live runtime.
    void ShowBindPose(uint32 runtimeId);

private:
    SkeletonStore() = default;

    struct SkeletonEntry {
        explicit SkeletonEntry(SkeletonData data) : Data(std::move(data)) {}
        SkeletonData Data;
        std::atomic<uint64> WriteStamp{1}; // incremented with release order after each write of Data
    };

    SkeletonEntry* FindSkeletonEntry(uint32 skeletonId);
    const SkeletonEntry* FindSkeletonEntry(uint32 skeletonId) const;
    void FinishSkeletonWriteLocked(uint32 skeletonId, SkeletonEntry& entry);

    // Held by every writer: Create, Retain, Release, Reclaim, EnsureSizes, ReplaceSkeleton and SkeletonWritten.
    // Readers take no lock: the vectors' At is safe beside an append because GrowOnlyVector never moves blocks.
    std::mutex m_WriteMutex;

    GrowOnlyVector<SkeletonEntry> m_Skeletons;          // index = id-1
    std::vector<uint32> m_FreeSkeletonIds;              // ids that no reader names; CreateSkeleton takes them first

    // The kept skeletons of each model by its GUID: each one an object of the model had when it ended, and whether
    // a live object took it again. Under m_WriteMutex.
    struct ModelSkeleton {
        uint32 SkeletonId = 0;
        bool Owned = false;
    };
    FastHashMap<GUID, std::vector<ModelSkeleton>> m_ModelSkeletons;

    // Per-entity runtime state, decoupled from SkeletonData.
    struct RuntimeEntry {
        std::atomic<uint32> SkeletonId{0}; // 0 when free or retired; release-stored last on fill
        // Live SkeletonRef count. Mutated under m_WriteMutex; atomic for lock-free readers.
        std::atomic<uint32> RefCount{0};
        // Allocation identity. Mutated under m_WriteMutex; atomic for lock-free GetRuntimeGeneration.
        std::atomic<uint64> Generation{0};
        // Set by CreateRuntime under m_WriteMutex before SkeletonId; atomic for lock-free GetRuntimeKind.
        std::atomic<SkeletonRuntimeKind> Kind{SkeletonRuntimeKind::Skin};
        SkeletonRuntimeState State;
    };
    GrowOnlyVector<RuntimeEntry> m_Runtimes;            // index = runtimeId-1
    std::vector<uint32> m_FreeRuntimeIds;               // reclaimed runtimeIds available for reuse
    std::vector<uint32> m_RetiredRuntimeIds;            // released runtimeIds awaiting ReclaimRetiredRuntimes
    std::atomic<size_t> m_RetiredRuntimeCount{0};       // fast-path check for ReclaimRetiredRuntimes
    std::atomic<uint32> m_ActiveSystemTicks{0};         // live SystemTickScope count; 0 outside system ticks
    std::atomic<uint64> m_RuntimeCreateEpoch{0};        // see GetRuntimeCreateEpoch()
    std::atomic<uint64> m_RuntimeDemandRequests{0};     // see RequestRuntimeDemandCheck()
    std::atomic<uint64> m_PaletteBonesEpoch{1};         // bumped by create, retiring release and skeleton writes
    uint64 m_SummedPaletteBonesEpoch = 0;               // epoch of m_SummedPaletteBones
    size_t m_SummedPaletteBones = 0;
};

/// Sets WatchedBoneInMesh[i] = inverse(MeshRootWorld) * World[bone] from `workspace`, whose walk built the palette this
/// update, so WatchedBoneInMesh[i] * InverseBind[bone] is the bone's palette row, bit for bit. The one producer that
/// builds a runtime's palette calls it right after that build. A runtime with no watch is left alone.
void CopyWatchedBones(const SkeletonData& skeleton,
                      const Animation::PoseSampleWorkspace& workspace,
                      SkeletonRuntimeState& runtime);

}}} // namespace GameEngine::Engine::Renderer
