#pragma once

#include "Terrain/TerrainBrush/TerrainHandZones.h"
#include "Terrain/TerrainBrush/TerrainZoneStrokeCommand.h"
#include "UndoRedo/HeldGesture.h"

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
/// that zone, or nothing. An undo or redo while the stroke is open records the stroke first; the stroke then writes
/// nothing more. Main thread.
class TerrainHandZoneStroke
{
public:
    TerrainHandZoneStroke(ECS::World& world, TerrainECS::TerrainService& service, UndoRedoService* undo,
                          EditorChangeNotifications* notifications);
    // The undo service holds a pointer to the open stroke (its held gesture).
    TerrainHandZoneStroke(const TerrainHandZoneStroke&) = delete;
    TerrainHandZoneStroke& operator=(const TerrainHandZoneStroke&) = delete;

    /// Ends the settings' pin when it belongs to another handle run, or when its zone is gone, is not under a terrain,
    /// or does not serve the kind and material of `ring`. The terrain under the brush does not end the pin: a press
    /// there paints nothing. The brush tool runs it each frame.
    static void KeepPinToTerrain(ECS::World& world, const HandZoneDab& ring, TerrainBrushSettings& settings);

    /// True when `settings` pin a zone that cannot take `dab` on `terrain`: the zone is not on `terrain`, or cannot
    /// grow to hold the dab. A press or a pinned stroke's dab there paints nothing. False with no pin, and while a
    /// new zone is requested. The stroke's dabs and the brush ring both use it.
    static bool PinRefuses(ECS::World& world, ECS::EntityHandle terrain, const HandZoneDab& dab,
                           const TerrainBrushSettings& settings);

    /// Opens the stroke on `terrain` and lands its first dab at `hit`. A pinned zone that serves the dab takes the
    /// whole stroke, in reach or not; else the stroke goes where StrokeTarget picks with `selection`. On the terrain of
    /// a subscene a dab that no zone takes is not written, and the Scene View shows a notice that names the scene to
    /// open. False without a terrain, for a new zone there, or when the file of the picked zone does not read.
    bool Begin(ECS::EntityHandle terrain, std::span<const ECS::EntityHandle> selection,
               const Mathematics::WorldPosition& hit, TerrainBrushSettings& settings, float seconds);

    /// Lands one more dab of the open stroke at `hit` on `terrain`, for a brush that rested `seconds` there. An Auto
    /// dab goes into a zone of `terrain`. While `settings` pin the stroke's zone, a dab out of its reach or on another
    /// terrain is not written. The Scene View shows the out-of-reach notice when the stroke leaves reach, and again
    /// while it is held there.
    void Dab(ECS::EntityHandle terrain, const Mathematics::WorldPosition& hit, const TerrainBrushSettings& settings,
             float seconds);

    /// Records the stroke's undo entry. False when no entry was recorded (no undo service, the zone is gone, the
    /// stroke wrote nothing, or an undo or redo recorded it already). When the last dab was out of reach and
    /// `settings` still pin the stroke's zone, the out-of-reach notice shows again for its full time, so its button is
    /// there after the release.
    bool End(const TerrainBrushSettings& settings);

    /// True from Begin until End, or until an undo or a redo closed the held stroke.
    bool IsOpen() const { return m_Open; }

    /// The zone the last dab wrote, and its payload. Invalid while a pinned stroke has written nothing.
    ECS::EntityHandle GetActiveZone() const { return m_Zone; }
    const GUID& GetActivePayload() const { return m_Payload; }

private:
    // True while `settings` pin the zone the stroke is pinned to and the zone exists. A mode or material change, or a
    // delete of the zone, ends the pin.
    bool IsPinnedBy(const TerrainBrushSettings& settings) const;
    // Closes the stroke and records its undo entry: later dabs write nothing. False when no entry was recorded.
    bool Close();
    // True when a stroke with no pin paints `dab` on `terrain`: into a zone that takes it, or into a new one.
    bool AutoPaints(ECS::EntityHandle terrain, const HandZoneDab& dab) const;
    // At a dab on `terrain` that rested `seconds` and that is not written, where `autoPaints` is AutoPaints: shows
    // ShowWhyNothingIsPainted when the stroke leaves reach or the text changes, and again each time a share of the
    // notice's duration has passed, so the notice stays while the stroke is held there.
    void ShowNoticeOutOfReach(ECS::EntityHandle terrain, bool autoPaints, float seconds);
    // The notice for the last dab that was not written: the pinned zone does not reach it, or the terrain is in a
    // subscene and no save of the open scene keeps the stroke.
    void ShowWhyNothingIsPainted() const;
    // Makes `zone` the zone the next dabs write, with a resident payload, as the stroke found it. The zones of the open
    // scene that name the payload of a subscene's `zone` first take a copy of it, in the stroke's undo entry.
    // A zone whose file is there and does not read is not used, because a save would write over it: no zone takes the dab.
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
    // Open while the stroke is: an undo or redo closes the stroke through it first.
    HeldGesture m_Gesture;
    // True after the stroke changed a second zone: the zones' commands collect in one undo compound.
    bool m_CompoundOpen = false;
    // The pinned zone that takes the stroke; invalid for a stroke that goes where Auto picks.
    ECS::EntityHandle m_Pinned{};
    // True when no zone took the last dab: a pinned dab out of reach, or a dab on the terrain of a subscene. The notice
    // shows when this turns true.
    bool m_LastDabOutOfReach = false;
    // The terrain under the last dab that no zone took: the notice speaks of it.
    ECS::EntityHandle m_OutOfReachTerrain{};
    // AutoPaints for that dab: the notice offers to end the pin, and not the subscene's scene.
    bool m_AutoPaintsThere = false;
    // The dabs' held seconds since the notice last showed, while the stroke stays out of reach.
    float m_SecondsSinceNotice = 0.0f;

    // The last zone whose file did not read. The next dabs there do not read it again.
    ECS::EntityHandle m_UnreadZone{};

    // The zone the dabs write now; invalid while no zone takes them.
    ECS::EntityHandle m_Zone{};
    GUID m_Payload{};
    bool m_CreatedZone = false;
    // The zone lies along the world axes and a save keeps a larger extent; m_Footprint is its extent.
    bool m_Growable = false;
    // The frame m_Footprint and the texel mapping are in (TerrainHandZones::FrameOf).
    Mathematics::WorldPosition m_Frame{};
    TerrainECS::ZoneFootprint m_Footprint{};
    ZoneStrokeState m_Before;            // the zone as the stroke found it, for the undo of a stroke on it
};

} // namespace GameEngine::Editor::SceneTools
