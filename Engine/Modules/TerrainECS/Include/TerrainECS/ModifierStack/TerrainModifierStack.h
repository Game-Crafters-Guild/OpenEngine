#pragma once

#include "Components/Terrain/TerrainModifierVolume.h"
#include "ECS/ECS.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::TerrainECS
{

/// The place of one modifier in the bake order (ResolvedModifier::Order). Lower Priority applies first; of two
/// equal priorities, a tagged entity first, then the lower tag hash, then the lower entity handle.
struct TerrainBakeOrderKey
{
    /// The Priority of the modifier's volume or zone: higher applies later.
    float32 Priority = 0.0f;
    /// True when the entity has a SceneEntityTag (a saved scene gives every entity one).
    bool HasSceneId = false;
    /// The FNV-1a 64 hash of the SceneEntityTag text; 0 without a tag.
    uint64 SceneIdHash = 0;
    /// The modifier's entity.
    ECS::EntityHandle Entity;
};

/// What one entry of a terrain's modifier stack is.
enum class TerrainModifierStackKind : uint8
{
    Volume,     ///< a TerrainModifierVolume with its effects
    HandSculpt, ///< a TerrainSculptZone: brush strokes that move the ground
    HandPaint,  ///< a TerrainPaintZone: brush strokes that paint a material
    HandColor,  ///< a TerrainColorZone: brush strokes that color the ground
};

/// Why the bake skips an entry whose switch is on (TerrainModifierStackEntry::Skip).
enum class TerrainModifierSkip : uint8
{
    None,                ///< the bake applies the entry
    BaseElsewhere,       ///< its only effect is a Generated noise, and another volume's Generated noise is the base
    BaseUnused,          ///< its only effect is a Generated noise, and the terrain takes no base from it
    SplineOff,           ///< the volume's shape is a spline, and its Spline component is switched off
    StampOnWholeTerrain, ///< a Global volume whose only effect is a Stamp: a stamp needs a footprint
    NoEffect,            ///< the volume has no effect that is switched on
};

/// One modifier that reaches a terrain (CollectTerrainModifierStack).
struct TerrainModifierStackEntry
{
    ECS::EntityHandle Entity{};
    TerrainModifierStackKind Kind = TerrainModifierStackKind::Volume;
    /// The volume's shape. A hand entry has none and keeps the default.
    Components::TerrainVolumeShape Shape = Components::TerrainVolumeShape::Circle;
    /// The component whose switch turns the entry on and off: the volume or the zone.
    ECS::ComponentTypeId Component = 0;
    /// The switch of Component. An entity that is switched off has no effect either; the entry does not say so.
    bool Enabled = true;
    /// True for the base: the scene's Generated noise (FindGeneratedNoiseVolume) on a terrain with a Flat base. The
    /// bake applies it first. The other effects of its volume are a second entry at the volume's place.
    bool BaseRelief = false;
    /// Why the bake skips the entry while its switch is on; None when the bake applies it or the switch is off.
    TerrainModifierSkip Skip = TerrainModifierSkip::None;
    /// The effects the bake applies, in stack order (StackOrder). The base holds its noise alone. On a planet, only
    /// the effects its bake applies; on a Global volume, no Stamp. A skipped entry holds the effect the bake skips,
    /// or none. Empty for a hand entry.
    std::vector<ECS::ComponentTypeId> Effects;
};

/// The modifiers that reach `terrain` by the bake's reach rules, in the order the bake applies them (the first
/// applies first). A switched-off modifier keeps the place it takes when on. `out` is replaced; it is empty when
/// `terrain` holds no Terrain component.
void CollectTerrainModifierStack(ECS::World& world, ECS::EntityHandle terrain,
                                 std::vector<TerrainModifierStackEntry>& out);

} // namespace GameEngine::TerrainECS
