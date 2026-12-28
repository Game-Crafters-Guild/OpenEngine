#pragma once

#include "Engine/Rendering/RenderServices.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Particles/Rendering/ParticleDrawSort.h"
#include "Particles/Rendering/ParticleRenderData.h"
#include "Rendering/ParticleDraw/ParticleRecords.h"
#include "Rendering/ParticleRunRegroup.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/RadixSort.h"
#include "Types/Types.h"

#include <array>
#include <span>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine::Particles
{
struct ParticleEmitterState;

/// A view that draws the frame's particles: a copy of all that the build reads of it.
struct ParticleDrawView
{
    Rendering::ViewId Id = 0;
    Rendering::RenderLayerMask Layers;
    /// The view's render origin sector. The view culls, thins and sorts the records in its frame, as the vertex
    /// stage places them.
    Mathematics::Vector3Int Sector{};
    std::array<Mathematics::Vector4, 6> Planes{};
    Mathematics::Matrix4x4 ViewRel;
    Mathematics::Matrix4x4 ViewProjRel;
    Mathematics::Vector3 Eye{};
    /// How far a record's screen rectangle grows on each side, in NDC units.
    Mathematics::Vector2 RectMargin{};
};

/// An emitter of the frame.
struct ParticleDrawEmitter
{
    /// The simulation's state of the emitter. The build reads it and no other part of the engine writes it meanwhile.
    const ParticleEmitterState* State = nullptr;
    /// The build of this frame writes it.
    ParticleKeptRecords* Kept = nullptr;
    /// Records of one mesh and one class can share a draw.
    uint64 DrawClass = 0;
    ParticleDrawSource Source;
};

/// The input of one build, which reads the engine through nothing else. The storage is reused from frame to frame.
struct ParticleDrawFrame
{
    std::vector<ParticleDrawView> Views;
    /// In entity handle order: the emitters before the record budget's end build their records.
    std::vector<ParticleDrawEmitter> Emitters;
    uint32 RecordBudget = 0;
    /// Whether each view gets a copy of its records in draw order. Without it, a view reads them through its order.
    bool ViewsReadOwnRecords = false;
};

/// Builds a frame's particle records and the draws of each view. It runs on any thread: it reads its input and the
/// particles, and touches no device, registry, asset or world.
class ParticleDrawBuild
{
  public:
    /// What one view draws.
    struct ViewDraws
    {
        /// The records that the view draws, in draw order.
        std::vector<uint32> Order;
        /// The records of Order themselves, when the frame asks for them (ParticleDrawFrame::ViewsReadOwnRecords).
        std::vector<ParticleRenderData> Records;
        /// The view's draws: ranges of Order.
        ParticleRunRegroup Runs;
        /// Whether the view draws a record of an emitter whose particles moved since the last frame.
        bool SeesMotion = false;
    };

    /// What the last build did: the fields of ParticleExtractionStats with the same names.
    struct BuildCounts
    {
        uint32 ViewsCulled = 0;
        uint32 EmittersBuilt = 0;
        uint32 EmittersDrawn = 0;
        uint32 RecordsKept = 0;
        uint32 RecordsDrawn = 0;
        uint32 SortCompares = 0;
        uint32 RegroupLookups = 0;
    };

    /// Builds `frame` on the calling thread and on the workers of `pool`, as many as the work is worth. Null: on the
    /// calling thread alone. The result is the same bit for bit.
    void Build(const ParticleDrawFrame& frame, JobSystem::WorkStealingThreadPool* pool);
    /// Forgets the last build: no record, no light and no count.
    void Clear();

    /// The records of every emitter that a view can see, in emitter order.
    std::span<const ParticleRenderData> Records() const { return {m_Records.data(), m_RecordCount}; }
    const ParticleDrawItem& Item(uint32 record) const { return m_Items[record]; }
    /// The point lights of the particles, whether a view sees them or not.
    std::span<const Engine::Renderer::ExtractedLight> Lights() const { return m_Lights; }
    /// The draws of `view`, an index in ParticleDrawFrame::Views. Valid only when the build has records.
    const ViewDraws& DrawsOf(size_t view) const { return m_Views[view].Draws; }
    const BuildCounts& Counts() const { return m_Counts; }

  private:
    // The part of an emitter in the frame: its range of records, and what the frame does with them.
    struct EmitterPlan
    {
        uint32 First = 0;
        uint32 Count = 0;
        // The particles moved since the last frame.
        bool Moving = false;
        // A view of the frame can see a record of the emitter.
        bool Built = false;
        // The kept records are the ones that the emitter builds now.
        bool MatchesKept = false;
        bool CopiesKept = false;
    };

    // A view while the build works on it.
    struct ViewWork
    {
        // The records that the view draws. Each emitter writes its own at the start of its range of records;
        // FinishView moves them together and sorts them.
        std::vector<KeyedIndex> Visible;
        std::vector<KeyedIndex> SortScratch;
        // How many records of each emitter the view draws, by emitter index.
        std::vector<uint32> VisibleOf;
        // The run key of each record in sorted order.
        std::vector<ParticleRunKey> RunKeys;
        uint32 SortCompares = 0;
        ViewDraws Draws;
    };

    static EmitterPlan MeasureEmitter(const ParticleDrawFrame& frame, const ParticleDrawEmitter& emitter);
    void PlaceRecords(const ParticleDrawFrame& frame);
    void CollectLights(const ParticleEmitterState& state);
    void BuildEmitter(const ParticleDrawFrame& frame, uint32 emitterIndex);
    void CullEmitter(const ParticleDrawFrame& frame, uint32 emitterIndex, uint32 viewIndex);
    void FinishView(const ParticleDrawFrame& frame, uint32 viewIndex);
    Mathematics::Rect RecordScreenRect(uint32 record, const ParticleDrawView& view) const;
    void CountViews(const ParticleDrawFrame& frame);

    // By record index. They keep the size of the largest frame: a frame's records are the first m_RecordCount.
    std::vector<ParticleRenderData> m_Records;
    std::vector<ParticleDrawItem> m_Items;
    std::vector<ParticleDrawTie> m_Ties;
    uint32 m_RecordCount = 0;
    // By emitter index.
    std::vector<EmitterPlan> m_Plans;
    std::vector<ViewWork> m_Views;
    std::vector<Engine::Renderer::ExtractedLight> m_Lights;
    BuildCounts m_Counts;
};

} // namespace GameEngine::Particles
