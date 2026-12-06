#pragma once

#include "Terrain/TerrainBrush/TerrainHandZones.h"
#include "Terrain/TerrainBrush/TerrainZoneStrokeCommand.h"

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Mathematics/WorldPosition.h"
#include "TerrainECS/TerrainZoneAuthoring.h"

#include <span>

namespace GameEngine::TerrainECS
{
class TerrainService;
}

namespace GameEngine::Editor
{
class EditorChangeNotifications;
class UndoRedoService;
} // namespace GameEngine::Editor

namespace GameEngine::Editor::SceneTools
{
class TerrainBrushSettings;

/// One Terrain Brush stroke on a planar terrain, one undo entry over every zone it wrote. Each dab goes into the zone
/// that TerrainHandZones::StrokeTarget names, or the next zone at an edge. A stroke with a pinned zone writes only
/// that zone, or nothing. Main thread.
class TerrainHandZoneStroke
{
public:
    TerrainHandZoneStroke(ECS::World& world, TerrainECS::TerrainService& service, UndoRedoService* undo,
                          EditorChangeNotifications* notifications);

    /// Ends the settings' pin when it belongs to another handle run, or when its zone does not serve `ring` on the
    /// terrain of `held`, the open stroke, or on `pointed`, the terrain under the brush, when no stroke is open. So a
    /// held stroke keeps its pin while the brush is over another terrain. The brush tool runs it each frame.
    static void KeepPinToTerrain(ECS::World& world, const TerrainHandZoneStroke* held, ECS::EntityHandle pointed,
                                 const HandZoneDab& ring, TerrainBrushSettings& settings);

    /// Opens the stroke on `terrain` and lands its first dab at `hit`. A pinned zone that serves the dab takes the
    /// whole stroke, in reach or not; else the stroke goes where StrokeTarget picks with `selection`. False when there
    /// is no terrain.
    bool Begin(ECS::EntityHandle terrain, std::span<const ECS::EntityHandle> selection,
               const Mathematics::WorldPosition& hit, TerrainBrushSettings& settings, float seconds);

    /// Lands one more dab of the open stroke at `hit` on `terrain`, for a brush that rested `seconds` there. While
    /// `settings` pin the stroke's zone, a dab out of its reach or on another terrain is not written. The Scene View
    /// shows the out-of-reach notice when the stroke leaves reach, and again while it is held there.
    void Dab(ECS::EntityHandle terrain, const Mathematics::WorldPosition& hit, const TerrainBrushSettings& settings,
             float seconds);

    /// Records the stroke's undo entry. False when no entry was recorded (no undo service, the zone is gone, or the
    /// stroke wrote nothing). When the last dab was out of reach and `settings` still pin the stroke's zone, the
    /// out-of-reach notice shows again for its full time, so its button is there after the release.
    bool End(const TerrainBrushSettings& settings);

    /// The zone the last dab wrote, and its payload. Invalid while a pinned stroke has written nothing.
    ECS::EntityHandle GetActiveZone() const { return m_Zone; }
    const GUID& GetActivePayload() const { return m_Payload; }

private:
    // True while `settings` pin the zone the stroke is pinned to and the zone exists. A mode or material change, or a
    // delete of the zone, ends the pin.
    bool IsPinnedBy(const TerrainBrushSettings& settings) const;
    // At a dab out of reach that rested `seconds`: shows the out-of-reach notice when the stroke leaves reach, and
    // again each time a share of the notice's duration has passed, so the notice stays while the stroke is held there.
    void ShowNoticeOutOfReach(float seconds);
    // Makes `zone` the zone the next dabs write, with a resident payload, as the stroke found it.
    void UseZone(ECS::EntityHandle zone, const HandZoneDab& dab);
    // Makes a new zone around `dab` at the height `surfaceY` and makes it the zone the next dabs write.
    void CreateZone(const HandZoneDab& dab, float64 surfaceY);
    // Before the stroke writes another zone: opens the stroke's undo compound, closes the current zone, if there is
    // one, and clears it.
    void LeaveZone();
    // Records the current zone's undo command, into the compound when one is open.
    void CloseZone();
    // Grows the current zone along the world axes to hold `dab` when it does not hold it yet.
    void GrowToHold(const HandZoneDab& dab);
    // Writes the dab's texels into the current zone's payload.
    void WriteTexels(const Mathematics::WorldPosition& hit, const TerrainBrushSettings& settings, float seconds);

    ECS::World& m_World;
    TerrainECS::TerrainService& m_Service;
    UndoRedoService* m_UndoRedo = nullptr;                    // not owned
    EditorChangeNotifications* m_Notifications = nullptr;     // not owned

    ECS::EntityHandle m_Terrain{};
    bool m_Open = false;
    // True after the stroke moved on to a second zone: the zones' commands collect in one undo compound.
    bool m_CompoundOpen = false;
    // The pinned zone that takes the stroke; invalid for a stroke that goes where Auto picks.
    ECS::EntityHandle m_Pinned{};
    // True when the last dab was a pinned dab out of reach. The notice shows when this turns true.
    bool m_LastDabOutOfReach = false;
    // The dabs' held seconds since the notice last showed, while the stroke stays out of reach.
    float m_SecondsSinceNotice = 0.0f;

    // The zone the dabs write now; invalid before a pinned stroke's first dab in reach.
    ECS::EntityHandle m_Zone{};
    GUID m_Payload{};
    bool m_CreatedZone = false;
    bool m_Growable = false;             // the zone lies along the world axes; m_Footprint is its extent
    // The frame m_Footprint and the texel mapping are in (TerrainHandZones::FrameOf).
    Mathematics::WorldPosition m_Frame{};
    TerrainECS::ZoneFootprint m_Footprint{};
    ZoneStrokeState m_Before;            // the zone as the stroke found it, for the undo of a stroke on it
};

} // namespace GameEngine::Editor::SceneTools
