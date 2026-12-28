#pragma once

#include "Types/StampedIdSet.h"
#include "Types/Types.h"

#include <cstdint>
#include <span>

namespace GameEngine { namespace Rendering {
class GPUCullingPipeline;
class GPUScene;
}}

namespace GameEngine { namespace Engine { namespace Renderer {

struct GPUAnimInstance;

/// Which GPU pose records (one atlas palette range each, by offset in bones) the skinning dispatch writes this frame:
/// the ranges inside the planes of a color slice, those that a shadow slice can draw, and every record submitted after
/// the choice. A reader of every range (a ray-traced scene) holds RequireEveryPose. The sets are dense over offsets.
class SkinnedPoseChoice
{
  public:
    /// Chooses over `records` (submitted so far): keeps the range of each skinned row of `scene` that this frame's cull
    /// slices reach, by the frustum_culling.comp sphere test on the CPU. Call it after the frame's culls are submitted
    /// and before a palette reader declares. A warm frame asks for no memory.
    void KeepPosesOfCulledRows(std::span<const GPUAnimInstance> records, const Rendering::GPUScene& scene,
                               const Rendering::GPUCullingPipeline& culling);

    /// True when no record writes the range at `offset` in this frame's palette ring: its pose is not current.
    bool IsSkippedThisFrame(uint32 offset) const;
    /// True when the last frame's palette ring holds no pose at `offset`: no previous pose exists there.
    bool WasSkippedLastFrame(uint32 offset) const;

    /// A reader of every pose of this frame and the next one. Returns true when this frame's dispatch already ran
    /// without some records: the caller then declares one dispatch of those records before its reads
    /// (GPUAnimationDataStore::FlushSkippedInstances). It returns true once a frame.
    [[nodiscard]] bool RequireEveryPose();

  private:
    // The store owns the frame's records and their dispatch: only it begins a frame and reports a flush.
    friend class GPUAnimationDataStore;
    friend struct SkinnedPoseChoiceTestAccess;

    // Main thread, at frame start. The choice of the frame that ends stays readable through WasSkippedLastFrame.
    void BeginFrame();
    // True when the dispatch writes record `recordIndex`, whose range is at `offset`.
    bool Writes(uint32 recordIndex, uint32 offset) const;
    // True when the choice left record `recordIndex` out, whatever a later RequireEveryPose says.
    bool WasLeftOut(uint32 recordIndex, uint32 offset) const;
    // The dispatch of this frame wrote its records. `skipped` is how many it left out.
    void MarkFlushed(uint32 skipped);
    // The records that the dispatch left out are written too.
    void MarkSkippedWritten();
    // The number of records that the choice of this frame covers: records [0, count) of the frame.
    uint32 GetChosenRecordCount() const { return Current().Active ? Current().RecordCount : 0u; }

    // Starts the choice over `records`, the records submitted so far. Returns false and chooses nothing while a
    // reader of every pose holds RequireEveryPose from this frame or the last one: then the dispatch writes all.
    bool Begin(std::span<const GPUAnimInstance> records);
    // True when a record that the choice covers writes the range at `offset` and no Keep named it yet.
    bool IsUndecided(uint32 offset) const;
    // The dispatch writes the range at `offset` this frame.
    void Keep(uint32 offset);

    struct FrameChoice
    {
        StampedIdSet Recorded;
        StampedIdSet Kept;
        uint32 RecordCount = 0;
        bool Active = false;
        // Every range of the frame holds its current pose: a reader of every pose came before the dispatch,
        // or the late dispatch wrote the skipped records.
        bool EveryPoseWritten = false;
    };
    static constexpr uint64 kNoFrame = ~uint64{0};

    FrameChoice& Current() { return m_Frames[m_Current]; }
    const FrameChoice& Current() const { return m_Frames[m_Current]; }
    const FrameChoice& Last() const { return m_Frames[m_Current ^ 1u]; }
    bool EveryPoseRequiredThisFrame() const { return m_EveryPoseFrame == m_FrameNumber; }
    static bool Skips(const FrameChoice& frame, uint32 offset);

    FrameChoice m_Frames[2];
    uint32 m_Current = 0;
    uint64 m_FrameNumber = 0;
    uint64 m_EveryPoseFrame = kNoFrame;
    bool m_Flushed = false;
    bool m_LateDispatchDeclared = false;
    uint32 m_SkippedAtFlush = 0;
};

}}} // namespace GameEngine::Engine::Renderer
