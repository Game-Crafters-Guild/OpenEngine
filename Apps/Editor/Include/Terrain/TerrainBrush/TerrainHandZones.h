#pragma once

#include "ECS/ECS.h"
#include "Mathematics/WorldPosition.h"
#include "Mathematics/YawRotation.h"
#include "TerrainECS/TerrainZoneAuthoring.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
class GUID;
} // namespace GameEngine

namespace GameEngine::Editor::SceneTools
{

/// The kind of hand zone a Terrain Brush stroke writes.
enum class HandZoneKind : uint8_t
{
    Sculpt, ///< A TerrainSculptZone, named "Hand Sculpt": Raise and Lower write it.
    Paint,  ///< A TerrainPaintZone, named "Hand Paint (<material>)": Paint writes it.
};

/// One brush dab as the hand zone rules see it: what it writes, and the circle it covers in world meters. The
/// center is exact (double).
struct HandZoneDab
{
    HandZoneKind Kind = HandZoneKind::Sculpt;
    uint32_t PaintLayer = 0; ///< The material role a Paint dab paints. A Sculpt dab ignores it.
    float64 X = 0.0;
    float64 Z = 0.0;
    float Radius = 0.0f;
};

/// A hand zone's rectangle in world meters, read from its world transform as the bake reads it: the exact center,
/// the turn (TerrainECS::ExtractYaw) and the half-extents with the transform's XZ scale applied.
struct HandZoneRect
{
    float64 CenterX = 0.0;
    float64 CenterZ = 0.0;
    float Yaw = 0.0f; ///< Radians; a positive yaw sends +Z toward +X.
    Mathematics::YawRotation Turn;
    float HalfX = 0.0f;
    float HalfZ = 0.0f;
    float ScaleX = 1.0f;
    float ScaleZ = 1.0f;
};

/// The hand zones of a world's terrains: the zone entities the Terrain Brush makes as children of the
/// terrain a dab lands on. A zone holds one kind, and a Hand Paint one material. A zone has a bound
/// (Bound), so strokes in one place build one zone and a stroke far from it starts the next zone. Main thread.
class TerrainHandZones
{
public:
    static constexpr const char* kSculptName = "Hand Sculpt";
    static constexpr const char* kPaintName = "Hand Paint";

    explicit TerrainHandZones(ECS::World& world) : m_World(world) {}

    /// The bound of a hand zone that a brush of `radius` meters writes: the engine's default
    /// ZoneAuthoringSettings (a 64 m half-extent at 2 texels a meter), with the half-extent raised only
    /// as far as one dab of `radius` needs, so a dab always fits in one zone.
    static TerrainECS::ZoneAuthoringSettings Bound(float radius);

    /// The frame the 32-bit footprint math (TerrainECS::FitZoneToDab, GrowZoneToDab) works in for `dab`: the origin
    /// of the dab's sector, a point of the footprint's texel lattice, and the world origin near it.
    static Mathematics::WorldPosition FrameOf(const HandZoneDab& dab);

    /// The children of `terrain` that hold a zone of `kind`, of any material.
    std::vector<ECS::EntityHandle> ZonesOf(ECS::EntityHandle terrain, HandZoneKind kind) const;

    /// The zone of `terrain` that `dab` writes; invalid when the dab makes a new zone. In order: none when
    /// `newZoneRequested`; the `pinned` zone; the first zone in `selection`; the zone of `zones` that holds the
    /// dab; the zone of `zones` nearest to the dab that can grow to hold it inside Bound; none. A zone counts
    /// only when CanTake. Of two equal zones, the one the Hierarchy lists last wins.
    ECS::EntityHandle StrokeTarget(ECS::EntityHandle terrain, std::span<const ECS::EntityHandle> zones,
                                   ECS::EntityHandle pinned, std::span<const ECS::EntityHandle> selection,
                                   const HandZoneDab& dab, bool newZoneRequested) const;

    /// True when `zone` is a child of `terrain` that holds a zone of the dab's kind and, for Paint, its material.
    /// The dab's place is not read: CanTake adds it.
    bool Serves(ECS::EntityHandle terrain, ECS::EntityHandle zone, const HandZoneDab& dab) const;

    /// Fills `out` with the zones of `zones` that Serves the dab on `terrain`, in the order the Hierarchy lists them.
    /// A valid `pinned` zone of another terrain comes last, so a list of `terrain` still names the pin.
    void ListServing(ECS::EntityHandle terrain, std::span<const ECS::EntityHandle> zones, ECS::EntityHandle pinned,
                     const HandZoneDab& dab, std::vector<ECS::EntityHandle>& out) const;

    /// True when `zone` is a child of `terrain` of the dab's kind (for Paint, of the dab's material) that
    /// takes the whole of `dab`: the zone holds the dab, or it lies along the world axes and can grow to
    /// hold the dab inside Bound. A zone that came with a subscene never grows, because no save of the open scene
    /// writes its extents, and it takes a dab only when SaveKeepsStroke is true for its data. A zone of the open scene
    /// takes a dab on the terrain of a subscene as on each other terrain.
    bool CanTake(ECS::EntityHandle terrain, ECS::EntityHandle zone, const HandZoneDab& dab) const;

    /// Drops the answer about a prefab that CanTake keeps. A change of the prefab does not change the open world, so
    /// each stroke starts with a new answer. Main thread only.
    static void ForgetPrefabAnswer();

    /// True when `zone` is an entity of a prefab instance and names the payload of its prefab: each instance and the
    /// prefab's file show that payload.
    bool HoldsPrefabPayload(ECS::EntityHandle zone) const;

    /// True when a stroke on `zone` must first give it a payload of its own: a prefab or another zone of the scene,
    /// such as its duplicate, names the payload too, or its file belongs to a package and not to the scene. False for a
    /// zone of a subscene: a save writes the payload that it names, and not a new reference.
    bool SharesPayload(ECS::EntityHandle zone) const;

    /// The rectangle of `zone`, the one the bake samples its payload over. False when `zone` holds no hand zone
    /// or has no world transform.
    bool ReadRect(ECS::EntityHandle zone, HandZoneRect& outRect) const;

    /// The footprint of `zone` in meters from `frame`. False when the zone is turned or scaled in X and Z,
    /// so its payload does not lie along the world axes and the brush cannot grow it.
    bool AxisAlignedFootprint(ECS::EntityHandle zone, const Mathematics::WorldPosition& frame,
                              TerrainECS::ZoneFootprint& outFootprint) const;

    /// The name a zone of `kind` takes before any number: "Hand Sculpt", or "Hand Paint (<materialName>)".
    static std::string KindName(HandZoneKind kind, std::string_view materialName);

    /// The name that the brush's texts give the terrain of a zone when that terrain has no Name.
    static constexpr std::string_view kUnnamedTerrainName = "another terrain";

    /// The name of a new zone of `kind` on `terrain`: "Hand Sculpt", or "Hand Paint (<materialName>)". When a
    /// child of the terrain has that name, MakeNumberedName adds a number to the whole name: "Hand Sculpt (1)",
    /// "Hand Paint (Dirt) (1)", "Hand Paint (2) (1)". A name that is too long for a Name is cut in front of the number.
    std::string NewZoneName(ECS::EntityHandle terrain, HandZoneKind kind, std::string_view materialName) const;

    /// Makes a zone of `kind` as the last child of `terrain`, over `footprint` (meters from `frame`, along the
    /// world axes whatever the terrain's rotation and scale) at the height `surfaceY`, holding the payload
    /// `payload`. A Paint zone paints the material role `paintLayer`, named `materialName`. Returns the zone.
    ECS::EntityHandle Create(ECS::EntityHandle terrain, HandZoneKind kind, const TerrainECS::ZoneFootprint& footprint,
                             const Mathematics::WorldPosition& frame, float64 surfaceY, const GUID& payload,
                             uint32_t paintLayer, std::string_view materialName);

    /// Moves `zone`'s center to the exact world point (`centerX`, `centerZ`), keeping its height, its world
    /// rotation and its parent.
    void MoveCenter(ECS::EntityHandle zone, float64 centerX, float64 centerZ);

    /// True when `entity` holds a zone of `kind`.
    bool HoldsZone(ECS::EntityHandle entity, HandZoneKind kind) const;

private:
    // The distance in meters from the dab's center to `zone`'s rectangle; 0 inside it.
    float DistanceTo(ECS::EntityHandle zone, const HandZoneDab& dab) const;

    ECS::World& m_World;
};

} // namespace GameEngine::Editor::SceneTools
