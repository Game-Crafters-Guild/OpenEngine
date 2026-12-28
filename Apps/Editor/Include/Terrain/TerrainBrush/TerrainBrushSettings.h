#pragma once

#include "ECS/ECS.h"

#include <cstdint>

namespace GameEngine::Editor::SceneTools
{

/// What a Terrain Brush stroke writes into its hand zone.
enum class TerrainBrushMode : uint8_t
{
    Raise, ///< Hand Sculpt: adds height.
    Lower, ///< Hand Sculpt: removes height.
    Paint, ///< Hand Paint: paints the brush's material.
};

/// What a stroke writes: the hand zones under a planar terrain, or the height page layer of a planet.
enum class TerrainStrokeSurface : uint8_t
{
    HandZone,
    Planet,         ///< Takes Raise and Lower only.
    Subscene,       ///< The flat terrain of a subscene where no zone takes the stroke: a press paints nothing.
    SubscenePlanet, ///< The planet of a subscene that has no sculpt file: a press paints nothing.
};

/// True for a planet, also for one that takes no stroke.
constexpr bool IsPlanetSurface(TerrainStrokeSurface surface)
{
    return surface == TerrainStrokeSurface::Planet || surface == TerrainStrokeSurface::SubscenePlanet;
}

/// The Terrain Brush's mode, radius, strength and Paint material, the request for a new hand zone and the pinned
/// zone. The brush's keys and the brush bar change this one state, so a key press and the bar's control always agree.
class TerrainBrushSettings
{
public:
    static constexpr char kRaiseKey = '1';
    static constexpr char kLowerKey = '2';
    static constexpr char kPaintKey = '3';
    static constexpr char kSmallerKey = '[';
    static constexpr char kLargerKey = ']';
    static constexpr char kWeakerKey = '-';
    static constexpr char kStrongerKey = '=';

    /// The brush radius in meters.
    static constexpr float kDefaultRadius = 8.0f;
    static constexpr float kMinRadius = 1.0f;
    static constexpr float kMaxRadius = 256.0f;
    static constexpr float kRadiusStep = 1.0f;

    /// The Raise and Lower strength: the meters a second the brush center rises or falls while the brush is held.
    static constexpr float kDefaultSculptStrength = 6.0f;
    static constexpr float kMinSculptStrength = 0.1f;
    static constexpr float kMaxSculptStrength = 64.0f;
    static constexpr float kSculptStrengthStep = 0.5f;

    /// The Paint strength: the opacity, from 0 to 1, that a stroke paints at the brush center.
    static constexpr float kDefaultPaintOpacity = 1.0f;
    static constexpr float kMinPaintOpacity = 0.05f;
    static constexpr float kMaxPaintOpacity = 1.0f;
    static constexpr float kPaintOpacityStep = 0.1f;

    /// The material role Paint paints when nothing chose one: role 2, Dirt on a terrain with no material library.
    static constexpr uint32_t kDefaultPaintLayer = 2;

    TerrainBrushMode GetMode() const { return m_Mode; }
    /// Sets the mode. A change between a sculpt mode and Paint drops a pending request for a new zone: the
    /// request was for a zone of the other kind.
    void SetMode(TerrainBrushMode mode);
    /// True for Raise and Lower, the modes that write a Hand Sculpt zone.
    bool IsSculpt() const { return m_Mode != TerrainBrushMode::Paint; }

    float GetRadius() const { return m_Radius; }
    /// Sets the radius in meters, clamped to [kMinRadius, kMaxRadius].
    void SetRadius(float meters);
    /// Moves the radius by `steps` of kRadiusStep; a negative count makes the brush smaller.
    void StepRadius(int steps);

    /// The strength of the mode in use: meters a second for Raise and Lower, an opacity for Paint.
    float GetStrength() const { return IsSculpt() ? m_SculptStrength : m_PaintOpacity; }
    /// Sets the strength of the mode in use, clamped to that mode's range.
    void SetStrength(float strength);
    /// Moves the strength of the mode in use by `steps` of that mode's step.
    void StepStrength(int steps);

    /// The height in meters a sculpt dab adds or removes at the brush center when the brush rests
    /// `seconds` on one place.
    float SculptHeight(float seconds) const { return m_SculptStrength * seconds; }
    /// The opacity a Paint stroke paints at the brush center.
    float GetPaintOpacity() const { return m_PaintOpacity; }

    /// The terrain material role a Paint stroke paints: the splat channel a Hand Paint writes.
    uint32_t GetPaintLayer() const { return m_PaintLayer; }
    /// Sets the material role, clamped to the terrain's roles: the bake indexes a fixed set of channels.
    void SetPaintLayer(uint32_t layer);

    /// Applies one of the brush keys (the k...Key constants) for a stroke on `surface`. Returns false for any
    /// other key, and for the key of a mode that does nothing on `surface`, which then changes nothing.
    bool ApplyKey(uint32_t keyCode, TerrainStrokeSurface surface);

    /// Changes a mode that does nothing on `surface` to Raise: on a planet, Paint becomes Raise.
    void KeepToSurface(TerrainStrokeSurface surface);

    /// Makes the next stroke start a new hand zone of the mode's kind instead of writing a zone the terrain has.
    void RequestNewZone() { m_NewZoneRequested = true; }
    bool IsNewZoneRequested() const { return m_NewZoneRequested; }
    /// Drops the request: the stroke that made the zone spent it, or the user cancelled it.
    void ClearNewZoneRequest() { m_NewZoneRequested = false; }

    /// Pins `zone` of the handle run `run`, a hand zone of the mode's kind (for Paint, of the paint layer): every
    /// stroke writes only it, and paints nothing where it cannot take the dab. A change to a mode or a paint layer the
    /// zone does not serve ends the pin. Editor state, not saved with the scene.
    void PinZone(ECS::EntityHandle zone, ECS::EntityHandleRun run);
    /// The pinned zone when it belongs to `run`; invalid while the brush picks by position (Auto), and for a pin of
    /// another world or an earlier run of its world (a scene load).
    ECS::EntityHandle GetPinnedZone(ECS::EntityHandleRun run) const;
    /// True while a pin is set, whatever run it belongs to.
    bool HasPin() const { return m_PinnedZone.IsValid(); }
    /// Ends the pin: the brush picks its zone by position again.
    void ClearPin() { m_PinnedZone = {}; }

private:
    TerrainBrushMode m_Mode = TerrainBrushMode::Raise;
    float m_Radius = kDefaultRadius;
    float m_SculptStrength = kDefaultSculptStrength;
    float m_PaintOpacity = kDefaultPaintOpacity;
    uint32_t m_PaintLayer = kDefaultPaintLayer;
    bool m_NewZoneRequested = false;
    ECS::EntityHandle m_PinnedZone{};
    ECS::EntityHandleRun m_PinnedRun;
    // What the pinned zone serves: a Hand Paint of m_PinnedLayer, or a Hand Sculpt.
    bool m_PinnedPaint = false;
    uint32_t m_PinnedLayer = 0;
};

} // namespace GameEngine::Editor::SceneTools
