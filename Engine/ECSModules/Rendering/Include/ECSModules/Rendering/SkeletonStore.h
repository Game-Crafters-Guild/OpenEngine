#pragma once

#include "Animation/Skeleton/SkeletonData.h"
#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Types/GrowOnlyVector.h"
#include "Types/Types.h"
#include <atomic>
#include <mutex>
#include <vector>
#include <memory>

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

// Per-entity runtime skinning state. Each model instance (entity or group of
// submesh entities) gets its own copy of the bone palette and atlas offset so
// multiple instances of the same skeleton can animate independently.
struct SkeletonRuntimeState {
    SkeletonRuntimeSource Source;
    std::vector<float> CompactSkinMatrices;     // size = SkinJointCount * 16 (model-relative, column-major)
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

    // Set by SetAtlasPaletteOffset; consumed and cleared by
    // SkeletonStore::RollPaletteOffsets at the top of the next frame.
    bool AtlasPaletteWrittenThisFrame = false;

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
    static SkeletonStore& Instance();

    // Create a skeleton entry with a given bone count; returns skeletonId (index+1).
    // ID 0 is reserved for invalid.
    uint32 CreateSkeleton(uint32 boneCount);

    // Lock-free on any thread, also while another thread creates a skeleton or a runtime. The fields of
    // a skeleton are not synchronized: EnsureSizes and a model reload write them while readers can run.
    SkeletonData* Get(uint32 skeletonId);
    const SkeletonData* Get(uint32 skeletonId) const;
    uint32 GetCount() const;

    void EnsureSizes(uint32 skeletonId, uint32 boneCount);

    // Call after a write to the fields of a skeleton. Sets a new write stamp for the skeleton, and the next
    // GetLivePaletteBoneCount sums the runtimes again.
    void SkeletonWritten(uint32 skeletonId);

    // Differs after each write of the skeleton: SkeletonWritten and an EnsureSizes that changes the bone count set it.
    // A cache of a value made from the skeleton keeps the stamp it read before it read the skeleton. 0 for no skeleton.
    uint64 GetSkeletonWriteStamp(uint32 skeletonId) const;

    // --- Per-instance runtime allocation ---
    // Each model instance gets its own runtime so that multiple instances of
    // the same skeleton animate independently. One instance is often several
    // entities (submeshes and imported bone nodes all carry a SkeletonRef
    // naming the same runtime), so runtimes are reference counted.
    //
    // Every live SkeletonRef with runtimeId != 0 holds one reference: whoever writes one takes it, whoever destroys or re-keys one drops it.
    // The last drop retires the slot; ReclaimRetiredRuntimes() reuses it, so a live sibling never loses its runtime.

    // Allocate a runtime sized to the skeleton's joint count and return its
    // runtimeId (1-based; 0 = invalid) holding ONE reference owned by the
    // caller. Hand that reference to a SkeletonRef, or release it.
    uint32 CreateRuntime(uint32 skeletonId);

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

    // Monotonic count of CreateRuntime calls (new or free-list reuse). The
    // skinning visibility gate reads this to detect spawn frames: a just-
    // created runtime's GPU visibility word is one frame stale, so the gate
    // must not trust it that frame.
    uint64 GetRuntimeCreateEpoch() const
    {
        return m_RuntimeCreateEpoch.load(std::memory_order_relaxed);
    }

    // Look up a per-entity runtime by runtimeId. Lock-free on any thread beside CreateRuntime and
    // ReleaseRuntime; call ReclaimRetiredRuntimes only when no reader holds a returned pointer.
    SkeletonRuntimeState* GetRuntime(uint32 runtimeId);
    const SkeletonRuntimeState* GetRuntime(uint32 runtimeId) const;

    // Which skeleton does this runtime belong to? Lock-free.
    uint32 GetRuntimeSkeletonId(uint32 runtimeId) const;

    // High-water mark of allocated runtime slots (1-based; iterate 1..count).
    // Slots may be freed; combine with GetRuntimeSkeletonId(id) != 0 to skip
    // freed entries. Lock-free.
    size_t GetRuntimeHighWaterMark() const;

    // Sum of the skin joint counts of the live runtimes: the most palette bones
    // one frame's producers can write into the atlas. Sums again only after a
    // CreateRuntime, a retiring ReleaseRuntime or a SkeletonWritten; call from one thread.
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

private:
    SkeletonStore() = default;

    // Held by every writer: Create, Retain, Release, EnsureSizes. Readers take no lock: the vectors' At is
    // safe beside an append, because a GrowOnlyVector never replaces its block table.
    std::mutex m_WriteMutex;

    struct SkeletonEntry {
        explicit SkeletonEntry(SkeletonData data) : Data(std::move(data)) {}
        SkeletonData Data;
        std::atomic<uint64> WriteStamp{1}; // incremented with release order after each write of Data
    };
    GrowOnlyVector<SkeletonEntry> m_Skeletons;          // index = id-1

    // Per-entity runtime state, decoupled from SkeletonData.
    struct RuntimeEntry {
        std::atomic<uint32> SkeletonId{0}; // 0 when free or retired; release-stored last on fill
        // Live SkeletonRef count. Mutated under m_WriteMutex; atomic for lock-free readers.
        std::atomic<uint32> RefCount{0};
        // Allocation identity. Mutated under m_WriteMutex; atomic for lock-free GetRuntimeGeneration.
        std::atomic<uint64> Generation{0};
        SkeletonRuntimeState State;
    };
    GrowOnlyVector<RuntimeEntry> m_Runtimes;            // index = runtimeId-1
    std::vector<uint32> m_FreeRuntimeIds;               // reclaimed runtimeIds available for reuse
    std::vector<uint32> m_RetiredRuntimeIds;            // released runtimeIds awaiting ReclaimRetiredRuntimes
    std::atomic<size_t> m_RetiredRuntimeCount{0};       // fast-path check for ReclaimRetiredRuntimes
    std::atomic<uint64> m_RuntimeCreateEpoch{0};        // see GetRuntimeCreateEpoch()
    std::atomic<uint64> m_PaletteBonesEpoch{1};         // bumped by create, retiring release and SkeletonWritten
    uint64 m_SummedPaletteBonesEpoch = 0;               // epoch of m_SummedPaletteBones
    size_t m_SummedPaletteBones = 0;
};

}}} // namespace GameEngine::Engine::Renderer
