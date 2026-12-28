#pragma once

#include "SceneView/SceneViewGizmos.h"
#include "SceneView/SceneViewTools.h"
#include "Terrain/TerrainBrush/TerrainBrushSettings.h"
#include "Terrain/TerrainBrush/TerrainBrushPointerHold.h"
#include "Terrain/TerrainBrush/TerrainHandZoneStroke.h"
#include "Terrain/TerrainBrush/TerrainHandZones.h"
#include "UndoRedo/HeldGesture.h"

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Mathematics/Vector3.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace GameEngine {

class SceneViewController;

namespace Editor { class UndoRedoService; class EditorChangeNotifications; }

namespace Editor::SceneTools {

// One step of a stroke's lifecycle, independent of what produced the surface point.
// The viewport maps pointer down/move/up onto these; automation drives them directly.
enum class TerrainStrokePhase : uint8_t
{
    Begin,    // open the stroke (undo boundary) and apply its first dab
    Continue, // apply another dab into the open stroke
    End,      // commit the stroke, recording its single undo entry
};

// Where the next stroke goes. Zone is the hand zone a stroke on a planar terrain writes; it is invalid when
// that stroke makes a new zone, and on a planet.
struct TerrainStrokeTarget
{
    TerrainStrokeSurface Surface = TerrainStrokeSurface::HandZone;
    ECS::EntityHandle Zone{};
};

// Ring cursor tessellated to the terrain hit, oriented to the surface normal. It shows only while the pointer is
// on the view's ground, where a press strokes.
class TerrainBrushCursorGizmo : public IGizmo
{
public:
    void Render(GizmoRenderContext& context) override;

    Mathematics::WorldPosition Center{};
    Mathematics::Vector3 Normal{0.0f, 1.0f, 0.0f};
    float Radius = 8.0f;
    TerrainBrushMode Mode = TerrainBrushMode::Raise;
    bool Active = false;
    // True while a press or the held button paints nothing: the ring draws dashed.
    bool Dimmed = false;
};

// Terrain sculpt/paint brush. Strokes never touch the heightfield: on a planar terrain they write hand
// zones, TerrainSculptZone ("Hand Sculpt") and TerrainPaintZone ("Hand Paint (<material>)") entities under
// the terrain (TerrainHandZoneStroke), so every edit is non-destructive, movable and undoable. On a
// planet they write the planet's height page layer.
class TerrainBrushTool : public ISceneTool
{
public:
    explicit TerrainBrushTool(SceneViewController& owner);

    const char* GetName() const override { return "TerrainBrushTool"; }
    void OnActivated() override;
    void OnDeactivated() override;
    void OnPointerEvent(const ScenePointerEvent& event) override;
    // A press off the view or on a control over it strokes nothing: the ring hides until the pointer is on the ground.
    void OnPointerLeft() override { m_Cursor.Active = false; }
    // The ring shows where a press strokes, so it draws also while the view hides its transform gizmos.
    bool DrawsWhileTransformGizmosHide() const override { return true; }
    bool OnKeyEvent(const SceneKeyEvent& event) override;
    void OnFrame(std::chrono::steady_clock::time_point now) override;
    void GatherGizmos(GizmoCollector& collector) override;

    void SetUndoRedoService(Editor::UndoRedoService* undo) { m_UndoRedo = undo; }
    void SetChangeNotifications(Editor::EditorChangeNotifications* notifications)
    {
        m_ChangeNotifications = notifications;
    }

    // The brush state every Scene View's brush strokes with: one state for the editor, so a radius
    // or a material set in one view is the one the next view strokes with. The keys, the brush bar
    // and automation all change it here.
    static TerrainBrushSettings& GetSettings() { return s_Settings; }

    // Runs one stroke phase at an exact surface point, on the planet or planar model of the active terrain: the
    // body the pointer path and automation share. `seconds` is how long the brush rested on the point.
    // Returns whether Begin opened the stroke, Continue took the point, or End recorded an undo entry.
    bool ApplyStrokePhase(TerrainStrokePhase phase, const Mathematics::WorldPosition& surfacePoint, float seconds);

    // Resolve an exact world target onto the active terrain's surface with no camera:
    // a planar terrain is probed straight down the target's XZ column, a planet inward
    // along the direction from the planet center. Runs the SAME picks the pointer path
    // uses, so an automated stroke lands where a viewport stroke would. False when no
    // terrain surface lies under the target.
    bool ProbeSurfaceAt(const Mathematics::WorldPosition& worldTarget, Mathematics::WorldPosition& outHit,
                        Mathematics::Vector3& outNormal);

    // True while a stroke is open (pointer held, or an automated stroke not yet ended).
    bool IsStroking() const { return m_IsStroking; }

    // The terrain the next stroke lands on: the terrain under the pointer or the last probe,
    // else the active terrain. The brush bar names its zone.
    ECS::EntityHandle TargetTerrain() const;

    // What the next stroke at the brush ring writes: the planet when the active terrain is a planet, nothing where
    // TargetTerrain is in a subscene and no zone takes the stroke, else the hand zone of TargetTerrain. The brush bar
    // reads it every frame: the terrain's hand zones are gathered again only when the world's structure changes.
    TerrainStrokeTarget NextStrokeTarget() const;

    // Fills `out` with the hand zones of TargetTerrain that a stroke of the brush's mode and material can be pinned
    // to, in the Hierarchy's order, then the pinned zone when it is on another terrain: the bar's target list. Empty on
    // a planet.
    void ListTargetChoices(std::vector<ECS::EntityHandle>& out) const;

    // The zone the current or last planar stroke wrote into: the handle an automated stroke reports so a
    // caller can check that the payload changed. Invalid entity and null GUID until a planar stroke has run.
    ECS::EntityHandle GetActiveZone() const { return m_ActiveZone; }
    const GUID& GetActivePayload() const { return m_ActivePayload; }

private:
    // Resolve an exact ray against the planar terrains; the terrain it hits becomes the pointed terrain. A hit on a
    // terrain that the Scene View does not let a user pick is no hit.
    bool RaycastTerrain(const Mathematics::WorldRay& ray, Mathematics::WorldPosition& outHit,
                        Mathematics::Vector3& outNormal);

    // Resolve the pointer ray of `event` against whichever surface the active terrain draws.
    bool RaycastSurface(const ScenePointerEvent& event, Mathematics::WorldPosition& outHit,
                        Mathematics::Vector3& outNormal);

    // The planet stroke's undo boundary. Begin starts the planet layer's page capture; End copies the
    // changed pages as they are now and pushes one PlanetSculptStrokeCommand. End returns whether an
    // entry was pushed (false: nothing written, no undo service, or no stroke open).
    void BeginSphereStroke();
    bool EndSphereStroke();
    // An undo or redo while a planet stroke is held: records the stroke and ends the hold, so no dab lands after the
    // recorded step. The next press starts a new stroke.
    void EndHeldSphereStroke();

    // The active planet's sphere: its radius, its center (the planet entity's exact world position) and its entity.
    struct PlanetSphere
    {
        float Radius = 0.0f;
        Mathematics::WorldPosition Center{};
        ECS::EntityHandle Entity{};
    };
    // When the active terrain is a planet, the brush adds dabs to the planet's height page
    // layer (TerrainService::ApplyPlanetSculptDab) instead of a planar zone. Returns the planet's
    // sphere via outPlanet when a spherical terrain is active.
    bool IsSphericalPlanet(PlanetSphere& outPlanet) const;
    // What the next stroke writes, by the same test ApplyStrokePhase routes a stroke by.
    TerrainStrokeSurface StrokeSurface() const;
    // Ray vs the drawn ground of `planet`, by the pick's solve (Scene::SolvePlanetWorldHit); with no drawn
    // planet, vs its reference sphere. The first ground ahead of the ray, also from inside the sphere. A planet that the
    // Scene View does not let a user pick is no hit.
    bool RaycastPlanet(const Mathematics::WorldRay& ray, const PlanetSphere& planet, Mathematics::WorldPosition& outHit,
                       Mathematics::Vector3& outNormal);
    // True when the Scene View lets a user pick `terrain`. A refusal (a terrain locked in the Hierarchy) is kept for
    // the press's notice until the next pointer pick.
    bool IsPickable(ECS::EntityHandle terrain);
    // Drive one planet sculpt dab at surface direction `hitDir` (unit) with footprint from
    // the current brush radius / planetRadius, for a brush that rested `seconds` there.
    // Raise/Lower only (paint on the planet is v2).
    void ApplySphereDab(const Mathematics::Vector3& hitDir, float planetRadius, float seconds);
    // The active planet's terrain entity, the level-0 samples a face side of its height pages and
    // their level-0 texel in meters; false when no terrain is active or its pages cannot stream.
    bool ResolvePlanetLayer(ECS::EntityHandle& outPlanet, uint32& outFaceSamples, float32& outTexel) const;

    // A dab of the brush's mode, material and radius at the ring.
    HandZoneDab DabAtRing() const;
    // The hand zones of `kind` under `terrain`, gathered again only when the world's structure changes.
    const std::vector<ECS::EntityHandle>& ZoneList(ECS::EntityHandle terrain, HandZoneKind kind) const;
    // Ends a pin of another world or handle run (a scene load), or whose zone is gone or does not serve the brush's
    // mode and material. Runs each frame; a pin that the ring cannot reach, also on another terrain, stays, and the
    // bar says so.
    void KeepPinToTerrain();
    // True while a press here paints nothing (the pinned zone cannot take the ring's dab, also on another terrain, or
    // no save of the open scene keeps the stroke), or while the held button holds a stroke that an undo or a redo
    // ended. The ring draws dashed then.
    bool PaintsNothing() const;

    // The planar stroke's open, its dab on `terrain` at `surfacePoint` and its close, through TerrainHandZoneStroke.
    void BeginZoneStroke(const Mathematics::WorldPosition& hit, float seconds);
    bool DabZoneStroke(ECS::EntityHandle terrain, const Mathematics::WorldPosition& surfacePoint, float seconds);
    bool EndZoneStroke();

    SceneViewController& m_Owner;
    TerrainBrushCursorGizmo m_Cursor;

    static inline TerrainBrushSettings s_Settings;

    // The pointer stroke: each frame's dabs along the drag, for the time held.
    TerrainBrushPointerHold m_Hold;
    std::vector<HeldDab> m_FrameDabs; // the dabs of the frame, kept to reuse its storage

    // Not owned.
    Editor::UndoRedoService* m_UndoRedo = nullptr;
    Editor::EditorChangeNotifications* m_ChangeNotifications = nullptr;

    // Stroke state.
    bool m_IsStroking = false;
    bool m_SphereStroking = false; // a planet stroke's capture is open (undo boundary open)
    ECS::EntityHandle m_SphereStrokePlanet{}; // the terrain entity of the planet the open stroke captures
    Editor::HeldGesture m_SphereGesture;      // open while a planet stroke is: an undo or redo ends the stroke first
    bool m_StrokeEndedByHistory = false;      // an undo or redo ended the planet stroke; false at a press or release
    std::optional<TerrainHandZoneStroke> m_ZoneStroke; // the open planar stroke
    ECS::EntityHandle m_ActiveZone{};
    GUID m_ActivePayload{};
    ECS::EntityHandle m_PointedTerrain{};
    bool m_PickMetLockedTerrain = false; // the last pointer pick stopped at a terrain locked in the Hierarchy
    // The surface at the last frame: the keys read it, so a key press does not query the world.
    TerrainStrokeSurface m_Surface = TerrainStrokeSurface::HandZone;

    // NextStrokeTarget's hand zones of one terrain and kind, and the world state they were gathered at.
    struct ZoneListKey
    {
        const ECS::World* World = nullptr;
        uint64_t WorldId = 0;
        uint64_t ResetGeneration = 0;
        std::size_t StructureVersion = 0;
        ECS::EntityHandle Terrain{};
        HandZoneKind Kind = HandZoneKind::Sculpt;
        bool operator==(const ZoneListKey&) const = default;
    };
    mutable ZoneListKey m_ZoneListKey;
    mutable bool m_ZoneListValid = false;
    mutable std::vector<ECS::EntityHandle> m_ZoneList;
};

} // namespace Editor::SceneTools
} // namespace GameEngine
