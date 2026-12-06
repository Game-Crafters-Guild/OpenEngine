#pragma once

#include "Mathematics/WorldPosition.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <cstddef>
#include <cstdint>
#include <atomic>
#include <memory>
#include <span>
#include <vector>

namespace GameEngine::Rendering
{
struct GPUInstance;
}

namespace GameEngine::Engine::Renderer
{

// Which caster set a change touched. A static caster can be kept in a cascade's
// static layer; a dynamic caster (kInstanceFlagShadowDynamic) is drawn every frame.
enum class ShadowCasterClass : uint8_t
{
    Static,
    Dynamic,
};

// Bounds enclosing BOTH the previous and current caster bounds, centered at an exact
// world position. A departing caster must invalidate the map that still contains its old shadow.
struct ShadowCasterChangeSphere
{
    Mathematics::WorldPosition Center{};
    float Radius = 0.0f;
    // Dynamic when each row of the change that casts is dynamic: no static layer held the caster.
    ShadowCasterClass Class = ShadowCasterClass::Static;
};

/// Static when a row of the change that casts is a static caster: a caster that
/// enters or leaves the static set changes what a static layer holds.
ShadowCasterClass ChangedCasterClass(const Rendering::GPUInstance& previous,
                                     const Rendering::GPUInstance& current);

/// The sphere that holds a caster's previous and current bounds, each radius widened
/// by `deformationMargins` (DeformedCullRadius), then scaled by `boundsScale`. Both
/// centers compose against the current row's sector. Its class is ChangedCasterClass.
ShadowCasterChangeSphere EnclosingCasterSphere(const Rendering::GPUInstance& previous,
                                               const Rendering::GPUInstance& current, float boundsScale,
                                               std::span<const float> deformationMargins);

/// For a producer that writes GPU scene rows outside the extraction: appends the change
/// that writing `current` over `previous` makes (null `previous`: a new row). It appends
/// nothing when both rows hold the same transform, bounds, mesh, material and flags.
void AppendCasterRowChange(const Rendering::GPUInstance* previous, const Rendering::GPUInstance& current,
                           std::span<const float> deformationMargins,
                           std::vector<ShadowCasterChangeSphere>& changes);

// What one change to a world's shadow casters can have changed.
enum class ShadowCasterChangeScope : uint8_t
{
    Bounded,           // The spheres enclose every changed caster.
    Unbounded,         // Any caster can have changed: every light and cascade refreshes.
    DynamicUnbounded,  // Dynamic casters changed beyond the spheres: static layers keep,
                       // every other consumer refreshes.
    VertexDeformation, // Only material vertex motion (vegetation sway): no caster moved,
                       // appeared or vanished. The spheres are empty; a consumer that
                       // cannot bound the drift treats it as Unbounded.
};

// The changes behind one version advance. All changes a world makes in one frame
// share one advance. Consumers that missed a version must invalidate
// conservatively. The span is borrowed until the next change.
struct ShadowCasterChangeSet
{
    uint64_t Version = 0;
    std::span<const ShadowCasterChangeSphere> Spheres{}; // Enclose the bounded changes.
    bool Unbounded = true;          // A change no sphere encloses: every light and cascade refreshes.
    bool VertexDeformation = false; // Material vertex motion with no sphere (see the scope).
    // With Unbounded: only dynamic casters changed beyond the spheres, so the
    // spheres still enclose every static change.
    bool StaticBounded = false;

    /// True when a static caster can have changed outside the spheres.
    bool StaticUnbounded() const { return Unbounded && !StaticBounded; }
};

class ShadowCasterChangeStage;

/// One world's caster version and the changes behind its latest advance. A frame has two
/// phases: the extraction wave posts (a producer beside others posts through its own stage),
/// then the frame thread joins the stages and reads. A read's span is valid until the next post.
class ShadowCasterChanges
{
  public:
    ShadowCasterChanges();
    ~ShadowCasterChanges();
    ShadowCasterChanges(const ShadowCasterChanges&) = delete;
    ShadowCasterChanges& operator=(const ShadowCasterChanges&) = delete;

    /// Adds a change to the world's open advance. The direct writers (the render extraction,
    /// the animation systems ordered before it, the frame thread) are one at a time; a
    /// producer beside them in the extraction wave posts through a stage instead.
    void Add(uint64 worldId, std::span<const ShadowCasterChangeSphere> changedCasterSpheres,
             ShadowCasterChangeScope scope);
    /// Adds a skin pose change that names no caster. It reads as unbounded until
    /// AttributeSkinPoseChange names the posed casters.
    void AddSkinPoseChange(uint64 worldId);
    /// An open advance that holds an unnamed pose change and that no reader has
    /// read takes `posedCasterSpheres` in its place; otherwise this does nothing.
    void AttributeSkinPoseChange(uint64 worldId,
                                 std::span<const ShadowCasterChangeSphere> posedCasterSpheres);
    /// A new stage for one producer, joined in creation order at every JoinStages. The
    /// returned pointer is the producer's handle: when the last copy is destroyed, the
    /// stage leaves the store and a change still staged in it is dropped.
    std::shared_ptr<ShadowCasterChangeStage> CreateStage();
    /// Moves every stage's changes into the store, in creation order, and empties
    /// the stages. The frame thread calls it after the extraction wave, before a read.
    void JoinStages();
    /// Joins the stages, then ends the advance of every world: the next change starts a new one.
    void CloseAll();
    /// The world's version. Reading it ends the advance to further changes.
    uint64_t ReadVersion(uint64 worldId) const;
    /// The world's version and the changes behind its latest advance. Reading
    /// them ends the advance to further changes.
    ShadowCasterChangeSet ReadChanges(uint64 worldId) const;
    /// The sum of every world's version. It is monotonic and ends no advance.
    uint64_t VersionSum() const;

  private:
    struct WorldAdvance
    {
        uint64_t Version = 0;
        bool Open = false; // The advance to Version still takes this frame's changes.
        mutable bool Read = false; // A reader read Version: a later change starts a new advance.
        bool Unbounded = true;
        bool StaticUnbounded = true;
        bool VertexDeformation = false;
        uint32_t StaticSpheres = 0;
        uint32_t DynamicSpheres = 0;
        // A skin pose changed and the extraction has not named the posed casters.
        bool SkinPoseUnattributed = false;
        std::vector<ShadowCasterChangeSphere> Spheres;
    };
    // An advance with more spheres of one class than this is unbounded for that class.
    static constexpr uint32_t kMaxSpheresPerClass = 128;
    // Opens the world's advance for this frame when it is closed.
    WorldAdvance& Open(uint64 worldId);
    // True when a stage holds a change of `worldId` that no join moved in yet.
    bool StagedChangeWaits(uint64 worldId) const;

    // Add without the writer check, for callers that hold it.
    void AddChange(uint64 worldId, std::span<const ShadowCasterChangeSphere> changedCasterSpheres,
                   ShadowCasterChangeScope scope);

    FlatMap<uint64, WorldAdvance> m_Worlds;
    // True while a direct write or a join runs: a second one at that time is a race.
    std::atomic<bool> m_Writing{false};
    std::vector<std::weak_ptr<ShadowCasterChangeStage>> m_Stages; // in creation order
    std::vector<ShadowCasterChangeSphere> m_JoinScratch; // one world's run during JoinStages
};

} // namespace GameEngine::Engine::Renderer
