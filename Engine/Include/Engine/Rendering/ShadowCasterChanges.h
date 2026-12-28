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

// What changed a caster. The counters read it, and a moved row that may deform (Transform) makes its cascades take
// the sway.
enum class ShadowCasterChangeSource : uint8_t
{
    Transform, // A written row changed a caster input: its placement, mesh, material, flags or another field.
    Pose,      // A skin pose changed: the row stays the same.
    Presence,  // The caster appeared or vanished, or changed outside its row (a new mesh upload).
    Count,
};

// The caster changes of one class that one advance of a world can name. More of them read as unbounded for that class:
// so many changes are a bulk change (a scene load writes every row). A change takes 40 bytes, so the lists of a world
// stay under 2 MB each.
inline constexpr uint32_t kMaxCasterChangesPerClass = 16384;

// The storage that the lists of the store and of the render extraction reserve at their setup. A frame with more
// changes grows a list by the vector's geometric rule, up to about kMaxCasterChangesPerClass for each class; the list
// keeps the storage.
inline constexpr size_t kReservedCasterChanges = 1024;

// The bits that name what passed kMaxCasterChangesPerClass.
enum CasterChangeOverflow : uint32_t
{
    kCasterOverflowStatic = 1u << 0,
    kCasterOverflowDynamic = 1u << 1,
    kCasterOverflowPosed = 1u << 2, // With kCasterOverflowDynamic: the change that passed the ceiling is a pose.
};

// The displacement bound of a change that has no known bound.
inline constexpr float kUnknownCasterDisplacement = -1.0f;

// A sphere enclosing BOTH the previous and current caster reach (CasterReachRadius), centered at an exact
// world position. A departing caster must invalidate the map that still contains its old shadow.
struct ShadowCasterChangeSphere
{
    Mathematics::WorldPosition Center{};
    float Radius = 0.0f;
    // Dynamic when each row of the change that casts is dynamic: no static layer held the caster.
    ShadowCasterClass Class = ShadowCasterClass::Static;
    ShadowCasterChangeSource Source = ShadowCasterChangeSource::Transform;
    // The largest distance in meters that a point of the rigid caster moved, or kUnknownCasterDisplacement.
    float DisplacementBound = kUnknownCasterDisplacement;
    // Set when a row of the change has a depth material-dependent material: each material that moves its own
    // vertices is one, so a clear flag proves that the caster does not deform.
    bool MayDeform = false;
};

/// Static when a row of the change that casts is a static caster: a caster that
/// enters or leaves the static set changes what a static layer holds.
ShadowCasterClass ChangedCasterClass(const Rendering::GPUInstance& previous,
                                     const Rendering::GPUInstance& current);

/// The radius around the row's bounding center that the caster can draw to: its bounds widened by the material's
/// deformation margin and the skinned pose reach (DeformedCullRadius), times kCullMarginConservative for a skinned row,
/// as the view margin of the camera's and the first cascade's frustum test widens it.
float CasterReachRadius(const Rendering::GPUInstance& row, std::span<const float> deformationMargins);

/// The sphere that holds the reach (CasterReachRadius) of a caster's previous and current rows; both centers compose
/// against the current row's sector. Its class is ChangedCasterClass. `source` is the caller's: Presence needs
/// SameCasterRow of both rows, and only Transform carries a displacement bound.
ShadowCasterChangeSphere EnclosingCasterSphere(const Rendering::GPUInstance& previous,
                                               const Rendering::GPUInstance& current, ShadowCasterChangeSource source,
                                               std::span<const float> deformationMargins);

/// True when both rows give every shadow reader the same input (the depth passes, the shadow culling, the caster
/// sphere): transform, normal matrix, sector, bounds, mesh, material, flags, LOD bias, palette offset, layers and
/// custom0. The previous transform and the runtime id are not compared.
bool SameCasterRow(const Rendering::GPUInstance& a, const Rendering::GPUInstance& b);

/// For a producer that writes GPU scene rows outside the extraction: appends the change
/// that writing `current` over `previous` makes (null `previous`: a new row). It appends
/// nothing when SameCasterRow holds for both rows.
void AppendCasterRowChange(const Rendering::GPUInstance* previous, const Rendering::GPUInstance& current,
                           std::span<const float> deformationMargins,
                           std::vector<ShadowCasterChangeSphere>& changes);

// What one change to a world's shadow casters can have changed.
enum class ShadowCasterChangeScope : uint8_t
{
    Bounded,           // The spheres enclose every changed caster.
    Unbounded,         // Any caster can have changed: every light and cascade refreshes.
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
    /// The frames in a row with no overflow that end an overflow episode of a world. An episode logs one line for each
    /// class.
    static constexpr uint32_t kOverflowEpisodeFrames = 64;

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
    /// True when the world's advance holds a skin pose change that AttributeSkinPoseChange can still name.
    bool HasUnnamedSkinPoseChange(uint64 worldId) const;
    /// The CasterChangeOverflow bits of what passed kMaxCasterChangesPerClass in an advance since the last call.
    uint32_t TakeSphereOverflow(uint64 worldId);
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
        uint32_t SphereOverflow = 0; // Outlives the advance: TakeSphereOverflow clears it.
        uint32_t LoggedOverflow = 0; // The class bits that logged their line in this overflow episode.
        uint32_t FramesSinceOverflow = 0; // The CloseAll calls since the last overflow.
        std::vector<ShadowCasterChangeSphere> Spheres;
    };
    // Opens the world's advance for this frame when it is closed.
    WorldAdvance& Open(uint64 worldId);
    // Records that `sphere` passed the ceiling of its class, and logs the first overflow of an episode.
    static void MarkOverflow(WorldAdvance& changes, const ShadowCasterChangeSphere& sphere);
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
